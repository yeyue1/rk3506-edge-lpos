#!/usr/bin/env python3
"""
rk3506-edge-lpos — Automated Board Deployment Tool
1. Fetches compiled M0 SRAM firmware & ARMv7 binaries from rk3506-vm.
2. Installs /userdata/lpos/{bin,etc}, /usr/bin/lpos-ctl, /etc/init.d/S90lpos.
3. Optionally flashes /dev/mtd7 (amp_lpos_sram.img) and performs RK3506 safe
   PMU-reset reboot (sync -> clear 0xff90000c[2] -> COM7 FIQ reboot).
4. Verifies M0 LPOS shmem magic (0x4C504F53) and starts S90lpos daemons.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ADB = r"E:\adb\adb.exe"
REPO_ROOT = Path(__file__).resolve().parents[1]
WORKSPACE_ROOT = REPO_ROOT.parent
TERM_SCRIPT = WORKSPACE_ROOT / "skills" / "terminal" / "scripts" / "terminal_session.py"
VM_HOST = "rk3506-vm"
VM_OUT = "~/rk3506-edge-lpos/build_out"


def run(cmd, check=True, capture=True, timeout=60):
    print(f"[CMD] {' '.join(str(c) for c in cmd)}", flush=True)
    res = subprocess.run(
        cmd,
        capture_output=capture,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    if check and res.returncode != 0:
        print(f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}", file=sys.stderr)
        raise RuntimeError(f"Command failed ({res.returncode}): {cmd}")
    return res


def adb_shell(script, check=True, timeout=30):
    res = subprocess.run(
        [ADB, "shell", "sh", "-s"],
        input=script.replace("\r\n", "\n"),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    if check and res.returncode != 0:
        print(f"ADB STDOUT:\n{res.stdout}\nADB STDERR:\n{res.stderr}", file=sys.stderr)
        raise RuntimeError(f"ADB shell failed ({res.returncode})")
    return res.stdout


def wait_adb(timeout_s=45):
    print("[DEPLOY] Waiting for ADB device...", flush=True)
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        try:
            res = subprocess.run([ADB, "devices"], capture_output=True, text=True, timeout=8)
            if res.returncode == 0:
                for line in res.stdout.splitlines()[1:]:
                    if "\tdevice" in line:
                        time.sleep(1.0)
                        return True
        except subprocess.TimeoutExpired:
            pass
        time.sleep(1.5)
    raise TimeoutError("ADB device did not come online in time")


def serial_write(text):
    run([sys.executable, str(TERM_SCRIPT), "send", "--crlf", "rk3506", text.strip()], check=True, timeout=15)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-flash-m0", action="store_true", help="Skip /dev/mtd7 M0 flash & reboot")
    ap.add_argument("--flash-kernel", action="store_true", help="Also flash zboot_v2_sched.img to /dev/mtd4")
    args = ap.parse_args()

    stage = Path(tempfile.mkdtemp(prefix="lpos_deploy_"))
    local_out = REPO_ROOT / "build_out"
    (local_out / "arm").mkdir(parents=True, exist_ok=True)

    try:
        print("=== [1/5] Fetching build artifacts from rk3506-vm ===")
        artifacts = [
            ("amp_lpos_sram.img", stage / "amp_lpos_sram.img"),
            ("arm/lpos_powerd", stage / "lpos_powerd"),
            ("arm/lpos_telemetryd", stage / "lpos_telemetryd"),
            ("arm/lpos-ctl", stage / "lpos-ctl"),
            ("arm/lpos_bench", stage / "lpos_bench"),
            ("arm/test_lpos_units", stage / "test_lpos_units"),
        ]
        if args.flash_kernel:
            artifacts.append(("zboot_v2_sched.img", stage / "zboot_v2_sched.img"))
        for remote_rel, dst in artifacts:
            run(["scp", f"{VM_HOST}:{VM_OUT}/{remote_rel}", str(dst)], timeout=30)
            if remote_rel.startswith("arm/"):
                shutil.copy2(dst, local_out / remote_rel)
            else:
                shutil.copy2(dst, local_out / remote_rel)

        # Normalize LF for config & init script into pure-ASCII staging dir
        conf_dst = stage / "lpos.conf"
        init_dst = stage / "S90lpos"
        conf_dst.write_bytes((REPO_ROOT / "linux" / "config" / "lpos.conf").read_bytes().replace(b"\r\n", b"\n"))
        init_dst.write_bytes((REPO_ROOT / "linux" / "config" / "S90lpos").read_bytes().replace(b"\r\n", b"\n"))

        wait_adb(30)

        print("=== [2/5] Stopping existing daemons and pushing Linux binaries ===")
        adb_shell("""
[ -x /etc/init.d/S90lpos ] && /etc/init.d/S90lpos stop || true
killall lpos_powerd lpos_telemetryd powerd 2>/dev/null || true
mkdir -p /userdata/lpos/bin /userdata/lpos/etc /userdata/lpos/tsdb /userdata/lpos/log
""", check=False)

        for name in ["lpos_powerd", "lpos_telemetryd", "lpos-ctl", "lpos_bench", "test_lpos_units"]:
            run([ADB, "push", str(stage / name), f"/userdata/lpos/bin/{name}"], timeout=30)
        run([ADB, "push", str(conf_dst), "/userdata/lpos/etc/lpos.conf"], timeout=15)
        run([ADB, "push", str(init_dst), "/etc/init.d/S90lpos"], timeout=15)

        adb_shell("""
chmod 755 /userdata/lpos/bin/* /etc/init.d/S90lpos
ln -sf /userdata/lpos/bin/lpos-ctl /usr/bin/lpos-ctl
ln -sf /userdata/lpos/bin/lpos_bench /usr/bin/lpos-bench
sync
""")

        need_reboot = False
        if args.flash_kernel:
            print("=== [3a/5] Flashing Upgraded Linux 6.1 Kernel (PELT/SCHEDSTATS/UCLAMP/EM) to /dev/mtd4 ===")
            run([ADB, "push", str(stage / "zboot_v2_sched.img"), "/tmp/zboot_v2_sched.img"], timeout=45)
            out = adb_shell("""
set -e
ls -lh /tmp/zboot_v2_sched.img
flash_erase /dev/mtd4 0 0
nandwrite -p /dev/mtd4 /tmp/zboot_v2_sched.img
sync
""", timeout=60)
            print(out.strip())
            need_reboot = True

        if not args.no_flash_m0:
            print("=== [3b/5] Flashing M0 32KB SRAM Sentinel to /dev/mtd7 ===")
            run([ADB, "push", str(stage / "amp_lpos_sram.img"), "/tmp/amp_lpos_sram.img"], timeout=20)
            out = adb_shell("""
set -e
ls -lh /tmp/amp_lpos_sram.img
flash_erase /dev/mtd7 0 0
nandwrite -p /dev/mtd7 /tmp/amp_lpos_sram.img
sync
""")
            print(out.strip())
            need_reboot = True

        if need_reboot:
            print("=== [4/5] Safe PMU Reset-Edge Reboot (clear 0xff90000c[2] -> COM7 FIQ reboot) ===")
            adb_shell("sync; busybox devmem 0xff90000c 32 0x00040000", check=False, timeout=10)
            time.sleep(0.3)
            serial_write("fiq\r")
            time.sleep(0.6)
            serial_write("reboot\r")
            print("[DEPLOY] FIQ reboot sent on COM7; waiting for board reboot (~18s)...", flush=True)
            time.sleep(8.0)
            wait_adb(50)
        else:
            print("=== [3-4/5] Skipping flash & reboot ===")

        print("=== [5/5] Verifying M0 Shmem & Starting S90lpos Services ===")
        out = adb_shell("""
echo "--- M0 SHMEM (0x03b00000) ---"
busybox devmem 0x03b00000 32
busybox devmem 0x03b00008 32
ls -l /dev/ttyRPMSG* 2>&1 || true
echo "--- Starting S90lpos ---"
/etc/init.d/S90lpos restart
sleep 2
/etc/init.d/S90lpos status
echo "--- Live lpos-ctl status ---"
lpos-ctl status
""", timeout=30)
        print(out)
        if "0X4C504F53" not in out.upper():
            raise RuntimeError("M0 LPOS shmem magic 0x4C504F53 not found after reboot!")
        print("=== DEPLOYMENT SUCCEEDED ===")
    finally:
        shutil.rmtree(stage, ignore_errors=True)


if __name__ == "__main__":
    main()
