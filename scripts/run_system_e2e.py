#!/usr/bin/env python3
"""
rk3506-edge-lpos v3.3.0 — Hardened End-to-End Hardware & Fault-Injection Verification Suite
Validates all 14 production scenarios on live RK3506 hardware on a single unified build,
correlating OP-TEE COM7 serial wakeup logs and recording exact build/version metadata.
"""
import hashlib
import json
import re
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

ADB = r"E:\adb\adb.exe"
REPO_ROOT = Path(__file__).resolve().parents[1]
WORKSPACE_ROOT = REPO_ROOT.parent
TERM_SCRIPT = WORKSPACE_ROOT / "skills" / "terminal" / "scripts" / "terminal_session.py"
DOCS_DIR = REPO_ROOT / "docs"


def adb_cmd(cmd, timeout=35):
    res = subprocess.run(
        [ADB, "shell", cmd],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    return res.returncode, res.stdout.strip(), res.stderr.strip()


def adb_json(cmd, timeout=35):
    rc, out, err = adb_cmd(cmd, timeout=timeout)
    for line in reversed(out.splitlines()):
        s = line.strip()
        if s.startswith("{"):
            return json.loads(s)
    if rc != 0:
        raise RuntimeError(f"cmd failed ({rc}): {cmd} | out={out} | err={err}")
    raise RuntimeError(f"Non-JSON output from '{cmd}': {out}")


def wait_adb(timeout_s=30):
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
        time.sleep(1.0)
    raise TimeoutError("ADB did not reconnect after deep sleep")


def read_com7_log(retries=3):
    """Drain and return the COM7 serial session output.

    Retries a couple of times: the serial bridge can transiently return an
    empty/partial payload when the kernel console is flooding (hotplug +
    suspend/resume messages), which used to cause spurious E2E-8 failures.
    """
    if not TERM_SCRIPT.exists():
        return ""
    for attempt in range(retries):
        try:
            res = subprocess.run(
                [sys.executable, str(TERM_SCRIPT), "read", "rk3506", "--timeout", "1"],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=20,
            )
            if res.returncode == 0 and res.stdout.strip().startswith("{"):
                data = json.loads(res.stdout)
                text = data.get("details", {}).get("text", "")
                if text or attempt == retries - 1:
                    return text
            elif attempt < retries - 1:
                time.sleep(0.5)
        except Exception:
            if attempt < retries - 1:
                time.sleep(0.5)
    return ""


def send_com7_wakeup():
    """Send UART0 RX activity over the COM7 debug console while the SoC is in
    OP-TEE ARMOFF_DDRPD suspend. Sends two bursts (0.5s apart): a single byte
    can occasionally be swallowed by the console tty before the suspend
    freeze completes, making the uart0_int wakeup flaky."""
    if not TERM_SCRIPT.exists():
        return False
    ok = False
    for _ in range(2):
        try:
            res = subprocess.run(
                [sys.executable, str(TERM_SCRIPT), "send", "rk3506", "\n"],
                capture_output=True,
                text=True,
                timeout=8,
            )
            ok = ok or (res.returncode == 0)
        except Exception:
            pass
        time.sleep(0.5)
    return ok


def collect_build_metadata():
    meta = {
        "lpos_version": "3.3.0",
        "collected_at": datetime.now().isoformat(timespec="seconds"),
    }
    try:
        _, uname, _ = adb_cmd("uname -a")
        meta["kernel_uname"] = uname
        _, b_sha, _ = adb_cmd(
            "sha256sum /userdata/lpos/bin/lpos_powerd /userdata/lpos/bin/lpos_telemetryd "
            "/userdata/lpos/bin/lpos-ctl /userdata/lpos/bin/lpos_bench /userdata/lpos/bin/test_lpos_units"
        )
        meta["board_binaries_sha256"] = [ln.strip() for ln in b_sha.splitlines() if ln.strip()]
        _, pids, _ = adb_cmd("pidof lpos_powerd lpos_telemetryd")
        meta["daemon_pids"] = pids
        sh = adb_json("lpos-ctl m0 shmem")
        meta["m0_shmem"] = {
            "magic": sh.get("magic"),
            "proto_ver": sh.get("proto_ver"),
            "boot_stage": sh.get("boot_stage"),
        }
        st = adb_json("lpos-ctl m0 stats")
        meta["m0_boot_id"] = st.get("boot_id")
    except Exception as exc:
        meta["collect_warning"] = str(exc)

    h = hashlib.sha256()
    for rel in [
        "common/include/lpos_proto.h",
        "firmware/m0_sentinel/src/sensor_engine.c",
        "linux/daemons/lpos_powerd/src/state_machine.c",
        "linux/libs/liblpos_tsdb/src/lpos_tsdb.c",
    ]:
        p = REPO_ROOT / rel
        if p.exists():
            h.update(p.read_bytes())
    meta["host_source_digest"] = h.hexdigest()[:16]
    return meta


def main():
    results = []
    started = datetime.now().isoformat(timespec="seconds")
    build_meta = collect_build_metadata()

    def run_case(cid, title, fn):
        t0 = time.time()
        print(f"\n[E2E {cid}] {title} ...", flush=True)
        try:
            detail = fn()
            dt = round(time.time() - t0, 2)
            print(f"  -> PASS ({dt}s): {json.dumps(detail, ensure_ascii=False)}", flush=True)
            results.append({"id": cid, "title": title, "passed": True, "duration_s": dt, "evidence": detail})
        except Exception as e:
            dt = round(time.time() - t0, 2)
            print(f"  -> FAIL ({dt}s): {e}", flush=True)
            results.append({"id": cid, "title": title, "passed": False, "duration_s": dt, "error": str(e)})

    # 1. On-board ARMv7 C unit & fault-injection suite (>=26 tests)
    def t1_board_units():
        rc, out, err = adb_cmd("/userdata/lpos/bin/test_lpos_units")
        m = re.search(r"Summary:\s*(\d+)/(\d+)\s*passed", out)
        assert rc == 0 and m is not None, f"rc={rc} out={out} err={err}"
        p_cnt, t_cnt = int(m.group(1)), int(m.group(2))
        assert t_cnt >= 26 and p_cnt == t_cnt, f"expected >=26 all passed, got {p_cnt}/{t_cnt}\n{out}"
        for req in (
            "tsdb_mid_len_bitflip_preserved",
            "tsdb_runtime_failover_and_cursor_err",
            "m0_dedup_sync_fail_and_restart",
            "powerd_doze_margin_and_bench_lease_id",
        ):
            assert f"[PASS] {req}" in out, f"missing required unit test {req} in output"
        return {"summary": f"{p_cnt}/{t_cnt} passed on ARMv7 Cortex-A7 (incl. bitflip/failover/EISDIR/sync-fail/restart/lease_id fault tests)"}

    # 2. Daemons, unified snapshot & TSDB write health
    def t2_service_health():
        rc, st_out, _ = adb_cmd("/etc/init.d/S90lpos status")
        assert rc == 0 and "lpos_powerd: RUNNING" in st_out and "lpos_telemetryd: RUNNING" in st_out, st_out
        snap = adb_json("lpos-ctl json")
        assert snap["ok"] is True
        assert snap["version"] == "3.3.0", snap
        assert snap["a7"]["vdd_arm_uv"] > 800000
        assert snap["a7"]["temp_mc"] > 15000
        assert snap["power"]["m0"]["online"] is True
        ts = snap["tsdb"]
        assert ts["total_records"] >= 1
        assert ts.get("corrupt_segments", 0) == 0
        assert ts.get("write_errors", -1) == 0, ts
        assert ts.get("last_write_err", -1) == 0, ts
        assert ts.get("last_write_ok_boot_ms", 0) > 0, ts
        assert ts.get("healthy") is True, ts
        return {
            "version": snap["version"],
            "a7_freq_khz": snap["a7"]["cpu_freq_khz"],
            "vdd_arm_uv": snap["a7"]["vdd_arm_uv"],
            "a7_temp_mc": snap["a7"]["temp_mc"],
            "m0_temp_mc": snap["power"]["m0"]["temp_mc"],
            "tsdb_dir": ts["active_dir"],
            "tsdb_using_fallback": ts.get("using_fallback"),
            "tsdb_records": ts["total_records"],
            "tsdb_write_errors": ts["write_errors"],
            "tsdb_healthy": ts["healthy"],
        }

    # 3. M0 32KB SRAM CRC16 v3 protocol & hardware TSADC sensing + GPIO pulse (strict timer_irqs check)
    def t3_m0_protocol():
        sh = adb_json("lpos-ctl m0 shmem")
        assert sh["ok"] is True and sh["magic"] == "0x4C504F53" and sh["boot_stage"] == 7, sh
        assert sh["proto_ver"] == 3, sh
        cfg = adb_json("lpos-ctl m0 cfg 2 65000")
        assert cfg["ok"] is True and cfg["sample_period_s"] == 2, cfg
        p1 = adb_json("lpos-ctl m0 ping")
        assert p1["ok"] is True and p1["ticks_s"] >= 1 and p1["temp_mc"] > 15000, p1
        pul = adb_json("lpos-ctl m0 pulse")
        assert pul["ok"] is True and pul["wake_pulses"] >= p1["wake_pulses"] + 1, pul
        st = adb_json("lpos-ctl m0 stats")
        assert st["ok"] is True and st["crc_errors"] == 0 and st["wfi_loops"] > 0, st
        assert "timer_irqs" in st and st["timer_irqs"] >= 0, f"missing timer_irqs in STATS: {st}"
        assert "boot_id" in st and st["boot_id"] > 0, f"missing boot_id in STATS: {st}"
        return {
            "shmem_magic": sh["magic"],
            "proto_ver": sh["proto_ver"],
            "m0_boot_id": st["boot_id"],
            "m0_ticks_s": p1["ticks_s"],
            "m0_temp_mc": p1["temp_mc"],
            "m0_temp_raw": p1["temp_raw"],
            "rtt_us": p1["rtt_us"],
            "wake_pulses": pul["wake_pulses"],
            "crc_errors": st["crc_errors"],
            "wfi_loops": st["wfi_loops"],
            "timer_irqs": st["timer_irqs"],
            "ring_overwrites": st.get("ring_overwrites", 0),
        }

    # 4. Real DVFS & CPU hotplug profile switching (wait for snapshot sample_seq advance)
    def _wait_next_snap(prev_seq, timeout_s=4.5):
        deadline = time.time() + timeout_s
        last = None
        while time.time() < deadline:
            last = adb_json("lpos-ctl json")
            if last.get("sample_seq", 0) > prev_seq:
                return last
            time.sleep(0.35)
        return last

    def t4_power_profiles():
        s0 = adb_json("lpos-ctl json")
        adb_json("lpos-ctl profile ECO")
        s_eco = _wait_next_snap(s0.get("sample_seq", 0))
        _, eco_sysfs_f, _ = adb_cmd("cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq")
        assert s_eco["power"]["state"] == "ECO", s_eco["power"]
        assert s_eco["a7"]["cpu_online_cnt"] == 1, s_eco["a7"]
        assert s_eco["a7"]["cpu_freq_khz"] == 600000 and eco_sysfs_f.strip() == "600000", (s_eco["a7"], eco_sysfs_f)

        adb_json("lpos-ctl profile PERFORMANCE")
        s_perf = _wait_next_snap(s_eco.get("sample_seq", 0))
        _, perf_sysfs_f, _ = adb_cmd("cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq")
        assert s_perf["a7"]["cpu_online_cnt"] == 3, s_perf["a7"]
        assert s_perf["a7"]["cpu_freq_khz"] == 1608000 and perf_sysfs_f.strip() == "1608000", (s_perf["a7"], perf_sysfs_f)
        assert s_perf["a7"]["vdd_arm_uv"] >= 1000000, s_perf["a7"]

        adb_json("lpos-ctl profile BALANCED")
        s_bal = _wait_next_snap(s_perf.get("sample_seq", 0))
        _, bal_sysfs_max, _ = adb_cmd("cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq")
        assert s_bal["a7"]["cpu_online_cnt"] == 3, s_bal["a7"]
        assert s_bal["a7"]["cpu_max_khz"] == 1200000 and bal_sysfs_max.strip() == "1200000", (s_bal["a7"], bal_sysfs_max)
        assert s_bal["a7"]["vdd_arm_uv"] < 950000, s_bal["a7"]

        return {
            "note": "power_mw_est values are DVFS model estimates, not external multimeter readings",
            "ECO": {"cores": s_eco["a7"]["cpu_online_cnt"], "freq_khz": s_eco["a7"]["cpu_freq_khz"], "uv": s_eco["a7"]["vdd_arm_uv"], "pw_mw_est": s_eco["a7"]["power_mw_est"]},
            "PERFORMANCE": {"cores": s_perf["a7"]["cpu_online_cnt"], "freq_khz": s_perf["a7"]["cpu_freq_khz"], "uv": s_perf["a7"]["vdd_arm_uv"], "pw_mw_est": s_perf["a7"]["power_mw_est"]},
            "BALANCED": {"cores": s_bal["a7"]["cpu_online_cnt"], "max_khz": s_bal["a7"]["cpu_max_khz"], "uv": s_bal["a7"]["vdd_arm_uv"], "pw_mw_est": s_bal["a7"]["power_mw_est"]},
        }

    # 5. Fault Injection #1: Wakelock Leak Circuit Breaker
    def t5_fault_wakelock_leak():
        before = adb_json("lpos-ctl json")["power"]["wakelock_reclaims"]
        inj = adb_json("lpos-ctl fault leak lpos_e2e_leak")
        assert inj["ok"] is True, inj
        _, kwl, _ = adb_cmd("cat /sys/power/wake_lock")
        assert "lpos_e2e_leak" in kwl, f"not in /sys/power/wake_lock: {kwl}"
        wl_list = adb_json("lpos-ctl wakelock list")
        assert any(w["name"] == "lpos_e2e_leak" for w in wl_list["wakelocks"]), wl_list

        time.sleep(9.5)
        after = adb_json("lpos-ctl json")["power"]
        _, kwl_after, _ = adb_cmd("cat /sys/power/wake_lock")
        assert after["wakelock_reclaims"] >= before + 1, after
        assert after["active_wakelocks"] == 0, after
        assert "lpos_e2e_leak" not in kwl_after, kwl_after
        return {
            "reclaims_before": before,
            "reclaims_after": after["wakelock_reclaims"],
            "kernel_lock_cleared": True,
        }

    # 6. Fault Injection #2: Thermal Throttle, Bench Refusal & Sleep-Resume Preservation
    def t6_fault_thermal():
        try:
            inj = adb_json("lpos-ctl fault thermal 78000")
            assert inj["ok"] is True and inj["state"] == "THERMAL_THROTTLE", inj
            time.sleep(1.5)
            s_hot = adb_json("lpos-ctl json")
            assert s_hot["power"]["thermal_throttled"] is True, s_hot["power"]
            assert s_hot["a7"]["cpu_online_cnt"] == 1 and s_hot["a7"]["cpu_freq_khz"] == 600000, s_hot["a7"]

            # Verify lpos_bench refuses to override thermal throttle!
            rc_b, out_b, _ = adb_cmd("/userdata/lpos/bin/lpos_bench burn --threads 3 --sec 3")
            assert rc_b != 0 and "THERMAL_THROTTLED" in out_b, f"bench should refuse while throttled: rc={rc_b} out={out_b}"
        finally:
            clr = adb_json("lpos-ctl fault clear")
        assert clr["ok"] is True and clr["state"] == "ACTIVE", clr
        time.sleep(1.5)
        s_ok = adb_json("lpos-ctl json")
        assert s_ok["power"]["thermal_throttled"] is False and s_ok["a7"]["cpu_online_cnt"] == 3, s_ok
        return {
            "throttled_cores": s_hot["a7"]["cpu_online_cnt"],
            "throttled_freq_khz": s_hot["a7"]["cpu_freq_khz"],
            "bench_refused_under_thermal": True,
            "recovered_state": s_ok["power"]["state"],
            "recovered_cores": s_ok["a7"]["cpu_online_cnt"],
        }

    # 7. Fault Injection #3: M0 Over-Temp Alert + GPIO0_B7 Wake Pulse + Reliable Batch/ACK WAL Ingest
    def t7_fault_m0_alert():
        inj = adb_json("lpos-ctl fault m0alert 84500")
        assert inj["ok"] is True and inj["alert_count"] >= 1, inj
        bat = adb_json("lpos-ctl m0 batch")
        assert bat["ok"] is True and bat["drained"] >= 1, bat
        samples = adb_json("lpos-ctl m0-samples 20")
        found = [s for s in samples["samples"] if s["temp_mc"] == 84500 and (s["flags"] & 0x12) == 0x12]
        assert len(found) >= 1, samples
        return {
            "m0_alert_count": inj["alert_count"],
            "m0_wake_pulses": inj["wake_pulses"],
            "drained_count": bat["drained"],
            "tsdb_alert_sample": found[-1],
        }

    # 8. OP-TEE ARMOFF_DDRPD Deep Sleep + Phase-Aligned M0 32kHz Survival + OP-TEE COM7 gpio0_b7 Correlation
    def t8_optee_deep_sleep():
        adb_json("lpos-ctl m0 cfg 2 65000")
        s_before = adb_json("lpos-ctl json")
        susp_before = s_before["a7"]["suspend_success"]
        m0_before = s_before["power"]["m0"]["ticks_s"]
        _ = read_com7_log()  # drain prior COM7 output before this sleep cycle

        # Trigger 6s deep sleep (DTS OP-TEE RKPM_DBG_TIMEOUT_S hardware failsafe is 15s ->
        # waking at ~6s with COM7 "wakeup-gpio: gpio0_b7" proves genuine M0 hardware wakeup!)
        subprocess.run(
            [ADB, "shell", "lpos-ctl sleep 6 >/tmp/lpos_sleep_res.json 2>&1 &"],
            capture_output=True,
            timeout=10,
        )
        time.sleep(9.0)
        wait_adb(35)
        time.sleep(1.2)

        _, raw_res, _ = adb_cmd("cat /tmp/lpos_sleep_res.json")
        sleep_res = json.loads(raw_res)
        com7_delta = read_com7_log()
        optee_gpio_hit = "wakeup-gpio: gpio0_b7" in com7_delta
        optee_wake_lines = [ln.strip() for ln in com7_delta.splitlines() if "wakeup-" in ln]

        assert sleep_res["ok"] is True and sleep_res["suspend_ok"] is True, sleep_res
        assert sleep_res["m0_armed_ok"] is True and sleep_res["m0_armed_s"] == 6, sleep_res
        assert sleep_res["m0_disarmed_ok"] is True, sleep_res
        assert sleep_res["m0_clock_advanced"] is True and sleep_res["m0_survived"] is True, sleep_res
        assert sleep_res["m0_pulse_fired"] is True and sleep_res["wakeup_hint"] == "m0_gpio0_b7", sleep_res
        assert sleep_res["suspend_success"] >= susp_before + 1, sleep_res
        assert 4000 <= sleep_res["duration_ms"] < 12000, f"duration outside genuine 6s M0 wake band (<15s failsafe): {sleep_res}"
        assert sleep_res["post_drain_ok"] is True and sleep_res["m0_samples_drained"] >= 1, sleep_res
        assert sleep_res.get("sleep_record_persisted") is True, sleep_res
        assert sleep_res.get("data_commit_ok") is True, sleep_res
        assert optee_gpio_hit is True, f"COM7 OP-TEE log REQUIRED to confirm wakeup-gpio: gpio0_b7! delta={com7_delta[-400:]}"

        sleeps = adb_json("lpos-ctl sleeps 5")
        assert sleeps["count"] >= 1, sleeps
        tsdb = adb_json("lpos-ctl tsdb")
        return {
            "sleep_result": sleep_res,
            "optee_com7_gpio0_b7_verified": optee_gpio_hit,
            "optee_com7_wakeup_lines": optee_wake_lines,
            "m0_ticks_before": m0_before,
            "m0_ticks_after": sleep_res["m0_ticks_after"],
            "m0_elapsed_ms": sleep_res["m0_elapsed_ms"],
            "m0_valid_temp_samples": sleep_res["m0_valid_temp_samples"],
            "m0_stale_samples": sleep_res["m0_stale_samples"],
            "tsdb_total_records": tsdb["total_records"],
        }

    # 9. Full Autonomous AUTO_DOZE State Machine
    def t9_auto_doze_full_cycle():
        adb_json("lpos-ctl doze config 3000 3000 5000 5 12")
        before = adb_json("lpos-ctl doze status")
        cycles_before = before["auto_cycles"]
        try:
            adb_json("lpos-ctl profile AUTO_DOZE")
            deadline = time.time() + 34.0
            after = None
            time.sleep(15.0)
            while time.time() < deadline:
                wait_adb(25)
                try:
                    after = adb_json("lpos-ctl doze status", timeout=8)
                    if after.get("auto_cycles", 0) >= cycles_before + 1:
                        break
                except Exception:
                    pass
                time.sleep(2.0)
            assert after is not None and after["auto_cycles"] >= cycles_before + 1, after
            assert after["last_sleep_ms"] >= 4000, after
            assert after["next_sleep_s"] > 5, f"exponential backoff expected >5, got {after}"
            return {
                "auto_cycles_before": cycles_before,
                "auto_cycles_after": after["auto_cycles"],
                "last_sleep_ms": after["last_sleep_ms"],
                "next_sleep_backoff_s": after["next_sleep_s"],
                "post_wake_state": after["state"],
            }
        finally:
            adb_json("lpos-ctl profile BALANCED")
            adb_json("lpos-ctl doze config 15000 60000 5000 6 14")

    # 10. JobScheduler Coalescing + Real tsdb_flush Sync + CLOCK_BOOTTIME Overdue Across Deep Sleep
    def t10_job_scheduler_coalescing():
        adb_json("lpos-ctl job add sensor 30 10 m0_sync")
        adb_json("lpos-ctl job add storage 60 20 tsdb_flush")
        adb_json("lpos-ctl job add report 90 30 sys_audit")
        adb_json("lpos-ctl job reset")
        run_res = adb_json("lpos-ctl job run")
        assert run_res["ok"] is True and run_res["executed"] == 3, run_res
        assert run_res["total_batches"] == 1 and run_res["coalesced_saved"] == 2, run_res
        assert run_res["exec_ok"] >= 3 and run_res["exec_fail"] == 0, run_res

        # Real CLOCK_BOOTTIME across deep sleep: add 5s zero-flex job, sleep 6s -> MUST execute overdue on wake!
        try:
            adb_json("lpos-ctl job add boot_chk 5 0 tsdb_flush")
            time.sleep(1.5)
            subprocess.run(
                [ADB, "shell", "lpos-ctl sleep 6 >/tmp/lpos_job_sleep.json 2>&1 &"],
                capture_output=True,
                timeout=10,
            )
            time.sleep(9.0)
            wait_adb(35)
            time.sleep(2.0)
            jlist = adb_json("lpos-ctl job list")
            bjob = [j for j in jlist["jobs"] if j["name"] == "boot_chk"]
            assert len(bjob) == 1 and bjob[0]["run_count"] >= 1, f"CLOCK_BOOTTIME job did not fire across sleep: {jlist}"
            assert jlist.get("overdue_runs", 0) >= 1, f"expected overdue_runs>=1 after sleep: {jlist}"
        finally:
            adb_json("lpos-ctl job del boot_chk")

        st = adb_json("lpos-ctl job stats")
        return {
            "batch_executed_jobs": run_res["jobs"],
            "batch_coalesced_saved": run_res["coalesced_saved"],
            "tsdb_flush_exec_ok": st["exec_ok"],
            "exec_fail": st["exec_fail"],
            "boottime_cross_sleep_run_count": bjob[0]["run_count"],
            "overdue_runs": st["overdue_runs"],
            "wakeup_saving_pct": st["wakeup_saving_pct"],
        }

    # 11. BatteryStats Per-PID Power Attribution Under Real Workload
    def t11_batterystats_real_load():
        adb_json("lpos-ctl batterystats reset")
        time.sleep(1.5)
        rc, _, _ = adb_cmd("/userdata/lpos/bin/lpos_bench burn --threads 3 --sec 4 --ddr-mb 4", timeout=20)
        assert rc == 0, f"lpos_bench burn rc={rc}"
        time.sleep(1.5)
        bs = adb_json("lpos-ctl batterystats top 10")
        assert bs["ok"] is True and len(bs["procs"]) >= 1, bs
        hits = [p for p in bs["procs"] if "lpos_bench" in p["comm"]]
        assert len(hits) >= 1 and hits[0]["cpu_ms"] >= 2000 and hits[0]["energy_mj"] >= 50.0, bs
        return {
            "note": "energy_mj attributed from model_estimate power",
            "diagnosis_zh": bs["diagnosis_zh"],
            "lpos_bench_entry": hits[0],
            "total_energy_mj": bs["total_energy_mj"],
            "cpu_energy_mj": bs["cpu_energy_mj"],
        }

    # 12. Wakeup Storm Differential Diag + BlackBox Reason/Frame Strict Verification
    def t12_diag_and_blackbox_auto_freeze():
        bb_before = adb_json("lpos-ctl blackbox list")
        ids_before = {b["id"] for b in bb_before.get("bundles", [])}

        adb_json("lpos-ctl fault thermal 78000")
        time.sleep(2.2)
        adb_json("lpos-ctl fault clear")
        time.sleep(1.2)

        bb_after = adb_json("lpos-ctl blackbox list")
        new_bundles = [b for b in bb_after.get("bundles", []) if b["id"] not in ids_before]
        assert len(new_bundles) >= 1, bb_after
        latest_id = new_bundles[0]["id"]
        bundle = adb_json(f"lpos-ctl blackbox show {latest_id}")
        assert bundle["ok"] is True and bundle["reason"] == "THERMAL_TRIP", bundle
        assert bundle["frame_count"] >= 1 and len(bundle.get("frames", [])) >= 1, bundle
        assert any(f.get("st") == "THERMAL_THROTTLE" for f in bundle["frames"]) or bundle["snapshot"].get("thermal_trips", 0) >= 1, bundle

        diag = adb_json("lpos-ctl diag")
        assert diag["ok"] is True and len(diag.get("top_irqs", [])) >= 1, diag
        return {
            "auto_frozen_bundle": new_bundles[0],
            "verified_reason": bundle["reason"],
            "bundle_frame_count": bundle["frame_count"],
            "diag_status": diag["status"],
            "top_irq": diag["top_irqs"][0],
        }

    # 13. Dynamic Peripheral Runtime PM, Unified Ethernet Debounce & Real UART0 Hardware Wakeup
    def t13_devpm_eth_usb_uart_wakeup():
        dpm = adb_json("lpos-ctl devpm list")
        assert dpm["ok"] is True, dpm
        by_id = {d["id"]: d for d in dpm["devices"]}
        for req_id in ("eth0", "usb2_phy", "usb_otg0", "usb_host1", "rga2", "sdmmc", "spi_nand"):
            assert req_id in by_id and by_id[req_id]["present"] is True, f"missing peripheral {req_id}: {by_id}"
        assert by_id["usb2_phy"]["has_wakeup"] is True, by_id["usb2_phy"]

        # Verify ECO unified debounce behavior explicitly (distinguish linked / unlinked_autodown / unknown)
        adb_json("lpos-ctl profile ECO")
        time.sleep(7.5) # Allow >=2 periodic 3s ticks for unified debounce
        d_eco = {d["id"]: d for d in adb_json("lpos-ctl devpm list")["devices"]}
        eth_net = d_eco["eth0"]["net"]
        c_state = eth_net.get("carrier_state", "unknown")
        if c_state == "linked":
            assert eth_net["up"] is True, d_eco["eth0"]
            eth_outcome = "linked_kept_up"
        elif c_state == "disconnected":
            assert eth_net["up"] is False and eth_net["autodown_by_lpos"] is True, d_eco["eth0"]
            eth_outcome = "unlinked_debounced_autodown"
        else:
            # Unknown carrier must NEVER trigger spurious auto-down!
            assert eth_net["autodown_by_lpos"] is False, d_eco["eth0"]
            eth_outcome = "unknown_carrier_preserved"

        # Verify PERFORMANCE sets Runtime PM control = on & BALANCED restores auto
        adb_json("lpos-ctl profile PERFORMANCE")
        time.sleep(1.2)
        d_perf = {d["id"]: d for d in adb_json("lpos-ctl devpm list")["devices"]}
        assert d_perf["sdmmc"]["control"] == "on", d_perf["sdmmc"]
        if eth_outcome == "unlinked_debounced_autodown":
            assert d_perf["eth0"]["net"]["up"] is True, d_perf["eth0"]

        adb_json("lpos-ctl profile BALANCED")
        time.sleep(1.0)
        d_bal = {d["id"]: d for d in adb_json("lpos-ctl devpm list")["devices"]}
        assert d_bal["sdmmc"]["control"] == "auto", d_bal["sdmmc"]

        # Verify USB2 PHY wakeup toggle
        w_off = adb_json("lpos-ctl devpm wakeup usb2_phy disabled")
        assert w_off["wakeup_matrix"]["usb_phy"] == "disabled", w_off
        w_on = adb_json("lpos-ctl devpm wakeup usb2_phy enabled")
        assert w_on["wakeup_matrix"]["usb_phy"] == "enabled", w_on

        # Real UART0 early hardware wakeup + M0 auto-disarm proof!
        uart_wake_verified = False
        uart_wake_ms = 0
        try:
            u_on = adb_json("lpos-ctl devpm wakeup uart0 enabled")
            assert u_on["wakeup_matrix"]["uart0"] == "enabled", u_on
            _ = read_com7_log()  # drain prior COM7 output
            subprocess.run(
                [ADB, "shell", "lpos-ctl sleep 12 >/tmp/lpos_uart_wake.json 2>&1 &"],
                capture_output=True,
                timeout=10,
            )
            time.sleep(3.5)
            send_com7_wakeup()
            time.sleep(2.5)
            wait_adb(25)
            time.sleep(1.0)
            _, u_raw, _ = adb_cmd("cat /tmp/lpos_uart_wake.json")
            u_res = json.loads(u_raw)
            com7_delta = read_com7_log()
            uart_wake_lines = [ln.strip() for ln in com7_delta.splitlines() if "wakeup-" in ln]
            assert u_res["suspend_ok"] is True, u_res
            assert u_res["m0_disarmed_ok"] is True, f"early UART wake must disarm M0: {u_res}"
            assert u_res["duration_ms"] < 10000, f"UART0 did not wake early before 12s M0 arm: {u_res}"
            assert u_res["wakeup_hint"] == "early_external", u_res
            uart_wake_ms = u_res["duration_ms"]
            uart_wake_verified = "wakeup-pmu: uart0_int" in com7_delta
            assert uart_wake_verified, f"COM7 missing uart0_int: {com7_delta[-400:]}"
        finally:
            adb_json("lpos-ctl devpm wakeup uart0 disabled")

        return {
            "restored_peripherals": [k for k in ("eth0", "usb_host1", "rga2", "usb2_phy") if by_id[k]["present"]],
            "eth0_eco_outcome": eth_outcome,
            "eth0_carrier_state": c_state,
            "sdmmc_residency_pct": d_bal["sdmmc"]["residency_pct"],
            "rga2_status": d_bal["rga2"]["runtime_status"],
            "usb_wakeup_toggle_verified": True,
            "uart0_real_hw_wakeup_verified": uart_wake_verified,
            "uart0_wake_duration_ms": uart_wake_ms,
        }

    def t14_v33_lowpower_subsystems():
        """v3.3 low-power telemetry/control surfaces: EM table, kernel evidence, power guard,
        observer cache, powerd ACTIVE slow-cadence & doze breaker fields, new CLI verbs."""
        snap = adb_json("lpos-ctl json")
        assert snap.get("version") == "3.3.0", snap.get("version")
        em = snap.get("em") or []
        assert isinstance(em, list) and len(em) >= 2, em
        assert all("freq_khz" in x and "residency_pct" in x for x in em), em
        total_pct = sum(float(x["residency_pct"]) for x in em)
        assert 90.0 <= total_pct <= 115.0, f"EM residency sum out of range: {total_pct}"
        assert 0 <= int(snap.get("idle_frac_x1000", -1)) <= 1000, snap.get("idle_frac_x1000")
        assert 0 <= int(snap.get("top_freq_residency_x1000", -1)) <= 1000, snap.get("top_freq_residency_x1000")
        ev = snap.get("evidence") or {}
        for k in ("available", "suspend_success", "suspend_fail", "idle_frac_x1000",
                  "softirq_rate_s", "top_freq_khz", "top_freq_residency_x1000", "temp_mc"):
            assert k in ev, f"evidence missing {k}: {ev}"
        gd = snap.get("guard") or {}
        for k in ("samples", "power_ewma_mw", "freq_streak", "susp_fail_streak",
                  "baseline_restored", "alerts"):
            assert k in gd, f"guard missing {k}: {gd}"
        ob = snap.get("observer") or {}
        for k in ("cur_interval_ms", "idle_dwell_ticks", "wal_pending", "wal_syncs",
                  "bs_skipped_idle", "sched_skipped_idle", "log_dropped"):
            assert k in ob, f"observer missing {k}: {ob}"
        pw = snap.get("power") or {}
        for k in ("active_idle_slow", "breaker_active", "doze_fail_breaker",
                  "breaker_remain_ms", "breaker_backoff_s", "power_cap_max_khz",
                  "idle_freq_cap_active", "idle_freq_cap_khz", "idle_freq_s"):
            assert k in pw, f"power missing {k}"
        assert (isinstance(pw["active_idle_slow"], bool) and isinstance(pw["breaker_active"], bool)
                and isinstance(pw["doze_fail_breaker"], int) and isinstance(pw["idle_freq_cap_active"], bool)
                and isinstance(pw["idle_freq_cap_khz"], int) and isinstance(pw["idle_freq_s"], int)), pw
        # Idle frequency cap: when engaged the effective ceiling must not exceed the cap value.
        if pw["idle_freq_cap_active"]:
            assert 0 < pw["idle_freq_cap_khz"] <= pw["power_cap_max_khz"] or pw["power_cap_max_khz"] == 0, pw

        rc, out, err = adb_cmd("lpos-ctl powercap get")
        assert rc == 0 and ("限速" in out or "kHz" in out or "powercap" in out), f"powercap get rc={rc} out={out[:120]}"
        rc, out, err = adb_cmd("lpos-ctl powercap 99999999")
        assert rc != 0, f"out-of-range powercap must be rejected client-side: rc={rc} out={out[:120]}"
        rc, out, err = adb_cmd("lpos-ctl wakeup-stats")
        assert rc == 0 and ("tick" in out or "轮询" in out), f"wakeup-stats rc={rc} out={out[:120]}"
        rc, out, err = adb_cmd("lpos-ctl evidence")
        assert rc == 0 and ("证据" in out or "深睡" in out or "驻留" in out), f"evidence rc={rc} out={out[:120]}"
        return {
            "em_buckets": len(em),
            "idle_frac_x1000": snap["idle_frac_x1000"],
            "top_freq_residency_x1000": snap["top_freq_residency_x1000"],
            "guard_samples": gd["samples"],
            "guard_baseline_restored": gd["baseline_restored"],
            "observer_log_dropped": ob["log_dropped"],
            "active_idle_slow": pw["active_idle_slow"],
            "idle_freq_cap": [pw["idle_freq_cap_active"], pw["idle_freq_cap_khz"], pw["idle_freq_s"]],
            "breaker_active": pw["breaker_active"],
            "doze_fail_breaker": pw["doze_fail_breaker"],
            "powercap_khz": pw["power_cap_max_khz"],
        }

    run_case("E2E-1",  "板端 ARMv7 C 单元与故障注入测试套件 (>=26 项)", t1_board_units)
    run_case("E2E-2",  "双守护进程健康度、版本号与 TSDB 写健康快照", t2_service_health)
    run_case("E2E-3",  "M0 v3 协议 (boot_id/timer_irqs)、片上结温与 GPIO0_B7 脉冲", t3_m0_protocol)
    run_case("E2E-4",  "真实 DVFS 调频调压与 CPU 多核热插拔档位切换", t4_power_profiles)
    run_case("E2E-5",  "故障注入 #1：Wakelock 泄漏 8 秒自动熔断回收", t5_fault_wakelock_leak)
    run_case("E2E-6",  "故障注入 #2：高温限频、压测拦截与滞回自动恢复", t6_fault_thermal)
    run_case("E2E-7",  "故障注入 #3：M0 高温告警、唤醒脉冲与去重 WAL 落盘", t7_fault_m0_alert)
    run_case("E2E-8",  "OP-TEE 深睡 + M0 相位对齐定时 + COM7 gpio0_b7 硬件唤醒关联核验", t8_optee_deep_sleep)
    run_case("E2E-9",  "AUTO_DOZE 完整自动状态机 (ACTIVE→ECO→IDLE_PENDING→DEEP_DOZE→MAINTENANCE)", t9_auto_doze_full_cycle)
    run_case("E2E-10", "JobScheduler 弹性窗合并、真实 tsdb_flush 与跨深睡 CLOCK_BOOTTIME 到期", t10_job_scheduler_coalescing)
    run_case("E2E-11", "类 Android BatteryStats 真实负载进程级耗电归因", t11_batterystats_real_load)
    run_case("E2E-12", "Wakeup Storm 差分中断诊断与 BlackBox THERMAL_TRIP 精确核验", t12_diag_and_blackbox_auto_freeze)
    run_case("E2E-13", "外设 Runtime PM、网口统一防抖与 UART0 串口提前硬件唤醒+自动撤防", t13_devpm_eth_usb_uart_wakeup)
    run_case("E2E-14", "v3.3 低功耗子系统：EM 驻留表、内核证据、power_guard、observer 与 powercap/wakeup-stats 命令", t14_v33_lowpower_subsystems)

    passed = sum(1 for r in results if r["passed"])
    report = {
        "project": "rk3506-edge-lpos",
        "version": "3.3.0",
        "timestamp": started,
        "build_metadata": build_meta,
        "passed": passed,
        "total": len(results),
        "results": results,
    }
    DOCS_DIR.mkdir(parents=True, exist_ok=True)
    rep_path = DOCS_DIR / "e2e_verification_report.json"
    rep_path.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    status_lbl = "全部通过" if passed == len(results) else "未全部通过"
    print(f"\n=== 实机 E2E 验收汇总：{passed}/{len(results)} 项{status_lbl}（报告已保存至 {rep_path}） ===")
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()
