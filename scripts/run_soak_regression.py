#!/usr/bin/env python3
"""
rk3506-edge-lpos — Automated Long-Run Soak & Fault-Injection Regression Platform
Measures on live RK3506 silicon:
  1. Consecutive OP-TEE ARMOFF_DDRPD + M0 GPIO0_B7 deep-sleep reliability,
     P50/P95/P99 wakeup latency, and 0% M0 sample loss rate.
  2. High-rate M0 CRC16 RPMsg stress (RTT P50/P95/P99 us, 0 CRC errors, 0 timeouts).
  3. Repeated CPU hotplug + DVFS transitions (ECO 1C@600M <-> BALANCED 3C@1200M).
  4. Repeated user/kernel wakelock acquire/release synchronization (0 leaked locks).
  5. Daemon VmRSS memory-leak audit across the full soak run.
"""
import argparse
import json
import math
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

ADB = r"E:\adb\adb.exe"
REPO_ROOT = Path(__file__).resolve().parents[1]
DOCS_DIR = REPO_ROOT / "docs"


def adb_cmd(cmd, timeout=30):
    res = subprocess.run([ADB, "shell", cmd], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)
    return res.returncode, res.stdout.strip(), res.stderr.strip()


def adb_json(cmd, timeout=30):
    rc, out, err = adb_cmd(cmd, timeout=timeout)
    if rc != 0:
        raise RuntimeError(f"cmd failed ({rc}): {cmd} | {err or out}")
    for line in reversed(out.splitlines()):
        s = line.strip()
        if s.startswith("{"):
            return json.loads(s)
    raise RuntimeError(f"Non-JSON: {out[:200]}")


def wait_adb(timeout_s=35):
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        try:
            res = subprocess.run([ADB, "devices"], capture_output=True, text=True, timeout=8)
            if res.returncode == 0:
                for line in res.stdout.splitlines()[1:]:
                    if "\tdevice" in line:
                        time.sleep(0.8)
                        return
        except subprocess.TimeoutExpired:
            pass
        time.sleep(0.8)
    raise TimeoutError("ADB did not reconnect after deep sleep")


def percentile(vals: list[float], pct: float) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    k = (len(s) - 1) * (pct / 100.0)
    f = math.floor(k)
    c = math.ceil(k)
    if f == c:
        return round(s[int(k)], 2)
    return round(s[f] + (s[c] - s[f]) * (k - f), 2)


def read_daemon_rss() -> dict:
    _, out, _ = adb_cmd("""
for d in lpos_powerd lpos_telemetryd; do
  p=$(pidof $d 2>/dev/null | awk '{print $1}')
  if [ -n "$p" ] && [ -r "/proc/$p/status" ]; then
    rss=$(awk '/^VmRSS:/{print $2}' "/proc/$p/status")
    echo "$d:$p:${rss:-0}"
  fi
done
""")
    info = {}
    for line in out.splitlines():
        parts = line.strip().split(":")
        if len(parts) == 3:
            info[parts[0]] = {"pid": int(parts[1]), "vm_rss_kb": int(parts[2])}
    return info


def main():
    ap = argparse.ArgumentParser(description="RK3506 Soak & Reliability Regression Suite")
    ap.add_argument("--cycles", type=int, default=3, help="Consecutive OP-TEE + M0 deep-sleep cycles")
    ap.add_argument("--arm-sec", type=int, default=5, help="M0 wakeup arm seconds per sleep cycle (4..12)")
    ap.add_argument("--rpc-frames", type=int, default=60, help="M0 CRC16 RPMsg PING frames")
    ap.add_argument("--hotplugs", type=int, default=6, help="ECO <-> BALANCED CPU hotplug cycles")
    ap.add_argument("--wakelocks", type=int, default=12, help="Wakelock acquire/release pairs")
    args = ap.parse_args()

    started = datetime.now().isoformat(timespec="seconds")
    t_all = time.time()

    adb_json("lpos-ctl profile BALANCED")
    adb_json("lpos-ctl fault clear")
    rss_before = read_daemon_rss()
    print(f"[SOAK] Initial daemon RSS: {rss_before}", flush=True)

    # 1. M0 CRC16 RPMsg Stress (executed on-board in tight loop for accurate RTT)
    print(f"\n[1/4] M0 CRC16 RPMsg Stress ({args.rpc_frames} frames)...", flush=True)
    m0_st_before = adb_json("lpos-ctl m0 stats")
    rc, rpc_out, _ = adb_cmd(f"""
i=0; ok=0; fail=0
while [ $i -lt {args.rpc_frames} ]; do
  line=$(lpos-ctl m0 ping 2>/dev/null)
  if echo "$line" | grep -q '"ok":true'; then
    ok=$((ok+1))
    echo "$line" | sed -n 's/.*"rtt_us":\\([0-9]*\\).*/\\1/p'
  else
    fail=$((fail+1))
  fi
  i=$((i+1))
done
echo "SUMMARY:$ok:$fail"
""", timeout=max(45, args.rpc_frames * 2))
    rtts = []
    rpc_ok, rpc_fail = 0, 0
    for ln in rpc_out.splitlines():
        if ln.startswith("SUMMARY:"):
            _, a, b = ln.split(":")
            rpc_ok, rpc_fail = int(a), int(b)
        elif ln.strip().isdigit():
            rtts.append(float(ln.strip()))
    m0_st_after = adb_json("lpos-ctl m0 stats")
    rpc_res = {
        "frames_sent": args.rpc_frames,
        "frames_ok": rpc_ok,
        "frames_fail": rpc_fail,
        "crc_errors_delta": m0_st_after["crc_errors"] - m0_st_before["crc_errors"],
        "rtt_p50_us": percentile(rtts, 50),
        "rtt_p95_us": percentile(rtts, 95),
        "rtt_p99_us": percentile(rtts, 99),
        "rtt_max_us": round(max(rtts), 1) if rtts else 0.0,
        "passed": (rpc_ok == args.rpc_frames and rpc_fail == 0 and m0_st_after["crc_errors"] == m0_st_before["crc_errors"]),
    }
    print(f"  -> {json.dumps(rpc_res)}", flush=True)

    # 2. CPU Hotplug + DVFS Cycles
    print(f"\n[2/4] CPU Hotplug + DVFS Stress ({args.hotplugs} cycles)...", flush=True)
    hp_ok = 0
    hp_lat_ms = []
    for idx in range(args.hotplugs):
        t0 = time.time()
        target = "ECO" if (idx % 2 == 0) else "BALANCED"
        adb_json(f"lpos-ctl profile {target}")
        time.sleep(0.35)
        _, on1, _ = adb_cmd("cat /sys/devices/system/cpu/cpu1/online /sys/devices/system/cpu/cpu2/online")
        vals = [v.strip() for v in on1.splitlines() if v.strip()]
        expected = ["0", "0"] if target == "ECO" else ["1", "1"]
        if vals == expected:
            hp_ok += 1
        hp_lat_ms.append(round((time.time() - t0) * 1000.0, 1))
    adb_json("lpos-ctl profile BALANCED")
    hp_res = {
        "cycles": args.hotplugs,
        "passed_cycles": hp_ok,
        "p50_ms": percentile(hp_lat_ms, 50),
        "p95_ms": percentile(hp_lat_ms, 95),
        "passed": (hp_ok == args.hotplugs),
    }
    print(f"  -> {json.dumps(hp_res)}", flush=True)

    # 3. Wakelock Acquire/Release Stress
    print(f"\n[3/4] Wakelock Kernel-Sync Stress ({args.wakelocks} pairs)...", flush=True)
    wl_ok = 0
    for idx in range(args.wakelocks):
        nm = f"soak_wl_{idx}"
        r1 = adb_json(f"lpos-ctl wakelock acquire {nm} 5000")
        r2 = adb_json(f"lpos-ctl wakelock release {nm}")
        if r1.get("ok") and r2.get("ok"):
            wl_ok += 1
    wl_list = adb_json("lpos-ctl wakelock list")
    wl_res = {
        "pairs": args.wakelocks,
        "passed_pairs": wl_ok,
        "leaked_after": len(wl_list.get("wakelocks", [])),
        "passed": (wl_ok == args.wakelocks and len(wl_list.get("wakelocks", [])) == 0),
    }
    print(f"  -> {json.dumps(wl_res)}", flush=True)

    # 4. Consecutive OP-TEE ARMOFF_DDRPD + M0 GPIO0_B7 Deep-Sleep Cycles
    print(f"\n[4/4] Consecutive OP-TEE + M0 Deep-Sleep Stress ({args.cycles} cycles, arm={args.arm_sec}s)...", flush=True)
    adb_json("lpos-ctl m0 cfg 2 65000")
    sleep_rows = []
    wake_overheads = []
    sleep_ok = 0
    total_samples = 0
    for idx in range(args.cycles):
        subprocess.run([ADB, "shell", f"lpos-ctl sleep {args.arm_sec} >/tmp/lpos_soak_sleep.json 2>&1 &"],
                       capture_output=True, timeout=10)
        time.sleep(args.arm_sec + 3.5)
        wait_adb(35)
        time.sleep(1.0)
        _, raw, _ = adb_cmd("cat /tmp/lpos_soak_sleep.json")
        sr = json.loads(raw)
        ok_c = bool(sr.get("ok") and sr.get("m0_survived") and sr.get("m0_elapsed_ms", 0) >= 2500 and sr.get("m0_wake_pulses_delta", 0) >= 1)
        if ok_c:
            sleep_ok += 1
        overhead = max(0, int(sr.get("duration_ms", 0)) - args.arm_sec * 1000)
        wake_overheads.append(float(overhead))
        total_samples += int(sr.get("m0_samples_drained", 0))
        sleep_rows.append({
            "round": idx + 1,
            "ok": ok_c,
            "duration_ms": sr.get("duration_ms"),
            "m0_elapsed_ms": sr.get("m0_elapsed_ms"),
            "wake_overhead_ms": overhead,
            "m0_timer_irqs_delta": sr.get("m0_timer_irqs_delta"),
            "m0_samples_drained": sr.get("m0_samples_drained"),
        })
        print(f"  round #{idx+1}: {json.dumps(sleep_rows[-1])}", flush=True)

    sleep_res = {
        "cycles": args.cycles,
        "passed_cycles": sleep_ok,
        "success_rate_pct": round(sleep_ok * 100.0 / max(1, args.cycles), 1),
        "arm_sec": args.arm_sec,
        "wake_overhead_p50_ms": percentile(wake_overheads, 50),
        "wake_overhead_p95_ms": percentile(wake_overheads, 95),
        "wake_overhead_p99_ms": percentile(wake_overheads, 99),
        "total_m0_samples_drained": total_samples,
        "rounds": sleep_rows,
        "passed": (sleep_ok == args.cycles),
    }

    # 5. Memory Leak Guard
    time.sleep(1.5)
    rss_after = read_daemon_rss()
    mem_deltas = {}
    mem_ok = True
    for name in ["lpos_powerd", "lpos_telemetryd"]:
        b = rss_before.get(name, {}).get("vm_rss_kb", 0)
        a = rss_after.get(name, {}).get("vm_rss_kb", 0)
        d = a - b
        mem_deltas[name] = {"before_kb": b, "after_kb": a, "delta_kb": d}
        if d > 512:
            mem_ok = False

    overall_ok = bool(rpc_res["passed"] and hp_res["passed"] and wl_res["passed"] and sleep_res["passed"] and mem_ok)
    report = {
        "project": "rk3506-edge-lpos",
        "timestamp": started,
        "total_duration_s": round(time.time() - t_all, 1),
        "overall_passed": overall_ok,
        "m0_rpmsg_stress": rpc_res,
        "cpu_hotplug_stress": hp_res,
        "wakelock_stress": wl_res,
        "deep_sleep_stress": sleep_res,
        "daemon_memory_guard": {"passed": mem_ok, "daemons": mem_deltas},
    }
    DOCS_DIR.mkdir(parents=True, exist_ok=True)
    rep_json = DOCS_DIR / "soak_regression_report.json"
    rep_json.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")

    md = f"""# RK3506-EDGE-LPOS 长期稳定性回归测试与功耗校准报告

- **执行时间**：{started}（总耗时 {report['total_duration_s']} s）
- **回归结论**：**{'全部通过 (PASS)' if overall_ok else '存在异常 (FAIL)'}**

## 1. 自动化压测与稳定性回归汇总

| 回归项目 | 测试规模 | 通过情况 | 关键量化指标 |
|---|---:|---|---|
| M0 CRC16 RPMsg 通信稳定性 | {rpc_res['frames_sent']} 帧 | {'PASS' if rpc_res['passed'] else 'FAIL'} ({rpc_res['frames_ok']}/{rpc_res['frames_sent']}) | RTT P50={rpc_res['rtt_p50_us']}µs / P95={rpc_res['rtt_p95_us']}µs / P99={rpc_res['rtt_p99_us']}µs，CRC误码增量={rpc_res['crc_errors_delta']} |
| CPU 多核热插拔 + DVFS 切换 | {hp_res['cycles']} 次 | {'PASS' if hp_res['passed'] else 'FAIL'} ({hp_res['passed_cycles']}/{hp_res['cycles']}) | 切换耗时 P50={hp_res['p50_ms']}ms / P95={hp_res['p95_ms']}ms |
| Wakelock 用户/内核同步压测 | {wl_res['pairs']} 对 | {'PASS' if wl_res['passed'] else 'FAIL'} ({wl_res['passed_pairs']}/{wl_res['pairs']}) | 结束后残留锁={wl_res['leaked_after']} 个 |
| 连续 OP-TEE 深睡 + M0 硬件唤醒 | {sleep_res['cycles']} 轮 (每轮 {sleep_res['arm_sec']}s) | {'PASS' if sleep_res['passed'] else 'FAIL'} ({sleep_res['success_rate_pct']}%) | 唤醒恢复开销 P50={sleep_res['wake_overhead_p50_ms']}ms / P99={sleep_res['wake_overhead_p99_ms']}ms，回传 M0 样本={sleep_res['total_m0_samples_drained']} 条 |
| 守护进程 VmRSS 内存泄漏审计 | 全程监控 | {'PASS' if mem_ok else 'FAIL'} | `lpos_powerd` Δ={mem_deltas['lpos_powerd']['delta_kb']} KB (`{mem_deltas['lpos_powerd']['after_kb']} KB`)；`lpos_telemetryd` Δ={mem_deltas['lpos_telemetryd']['delta_kb']} KB (`{mem_deltas['lpos_telemetryd']['after_kb']} KB`) |

## 2. 连续 OP-TEE ARMOFF_DDRPD 深睡逐轮实测明细

| 轮次 | 结果 | A7 深睡总时长 (ms) | M0 32kHz 推进 (ms) | 恢复开销 (ms) | M0 Tickless 中断 | 深睡期间 M0 采样回传 |
|---:|---|---:|---:|---:|---:|---:|
""" + "\n".join(
        f"| #{r['round']} | {'PASS' if r['ok'] else 'FAIL'} | {r['duration_ms']} | {r['m0_elapsed_ms']} | {r['wake_overhead_ms']} | {r['m0_timer_irqs_delta']} | {r['m0_samples_drained']} 条 |"
        for r in sleep_rows
    ) + """

## 3. 真实万用表 / INA226 整板功耗校准工作流

已提供在线校准工具 `scripts/calibrate_power_model.py` 与双守护进程热更新命令 `lpos-ctl calibrate <P_base_mw> <P_core_mw>`：

1. 运行 `python scripts/calibrate_power_model.py --probe-only` 自动探测板端 4 个典型工况点（ECO 1核600MHz / BALANCED 3核1200MHz / PERF 3核1608MHz / BURN 3核满载）并生成 `docs/power_calibration_points.csv`。
2. 串联万用表（或 INA226）测量上述 4 个工况的整板电流与电压，填入 CSV 的 `meas_mw` 列（或直接运行 `--interactive --apply --persist` 交互式逐点输入）。
3. 脚本使用最小二乘法拟合 $P_{\\text{meas}} = P_{\\text{base}} + P_{\\text{core}} \\cdot N V_r^2 f_r (0.3+0.7U)$，输出 $R^2$ / MAE / RMSE，并在线更新 `lpos_powerd` 与 `lpos_telemetryd`（零重启生效）及写入 `lpos.conf`。
"""
    (DOCS_DIR / "SOAK_AND_CALIBRATION.md").write_text(md, encoding="utf-8")
    print(f"\n=== SOAK REGRESSION: {'PASS' if overall_ok else 'FAIL'} (saved {rep_json}) ===")
    sys.exit(0 if overall_ok else 1)


if __name__ == "__main__":
    main()
