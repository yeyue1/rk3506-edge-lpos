#!/usr/bin/env python3
"""
rk3506-edge-lpos — Real Workload Stress & Linux Kernel Scheduler Benchmark Runner
Executes all 4 real hardware experiments on RK3506:
  1. Multi-Core NEON/VFP Thermal Burn + DDR3L Bandwidth Stress (burn)
  2. PELT 32ms Duty-Wave Tracking: schedutil (PELT) vs ondemand (pelt --compare)
  3. CFS nice-Weight Fairness & Loaded Wakeup Tail Latency P50/P95/P99 + ftrace (cfs)
  4. Linux UtilClamp (uclamp_min boost vs uclamp_max background cap) under schedutil (uclamp)
Saves complete raw JSON evidence to docs/scheduler_benchmark_report.json.
"""
import json
import subprocess
import sys
from datetime import datetime
from pathlib import Path

ADB = r"E:\adb\adb.exe"
REPO_ROOT = Path(__file__).resolve().parents[1]
OUT_PATH = REPO_ROOT / "docs" / "scheduler_benchmark_report.json"


def adb_json(cmd: str, timeout: int = 90) -> dict:
    res = subprocess.run(
        [ADB, "shell", cmd],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    if res.returncode != 0:
        raise RuntimeError(f"cmd failed ({res.returncode}): {cmd}\n{res.stdout}\n{res.stderr}")
    for line in reversed(res.stdout.splitlines()):
        s = line.strip()
        if s.startswith("{"):
            return json.loads(s)
    raise RuntimeError(f"Non-JSON output: {res.stdout[:300]}")


def main():
    report = {
        "project": "rk3506-edge-lpos",
        "timestamp": datetime.now().isoformat(timespec="seconds"),
        "experiments": {},
    }

    print("=== [0/5] 采集新内核 PELT + Energy Model 实时快照 ===", flush=True)
    snap = adb_json("lpos-ctl json", timeout=10)
    sc = snap["sched"]
    print(f"  sched_debug_ok={sc['sched_debug_ok']}, energy_model_ok={sc['energy_model_ok']}, uclamp_ok={sc['uclamp_ok']}")
    print(f"  CPUs PELT: {sc['cpus']}")
    print(f"  EM OPP states ({len(sc['em'])}): {[(e['freq_khz']//1000, e['power_mw'], e['cost']) for e in sc['em']]}")
    report["kernel_sched_snapshot"] = sc

    print("\n=== [1/5] 真实重负载压测：3 核 NEON/VFP 热烤机 + 8MB DDR3L 带宽压测 (12秒) ===", flush=True)
    r_burn = adb_json("/userdata/lpos/bin/lpos_bench burn --threads 3 --sec 12 --ddr-mb 8", timeout=45)
    print(f"  完成: {json.dumps(r_burn['summary'], ensure_ascii=False)}", flush=True)
    report["experiments"]["burn"] = r_burn

    print("\n=== [2/5] PELT 32ms 占空比方波实测：schedutil (PELT) vs ondemand 对比 ===", flush=True)
    r_pelt = adb_json("/userdata/lpos/bin/lpos_bench pelt --compare", timeout=60)
    for run in r_pelt["runs"]:
        print(f"  [{run['governor']}] energy={run['est_energy_mj']} mJ | stages={run['stages']}", flush=True)
    report["experiments"]["pelt"] = r_pelt

    print("\n=== [3/5] CFS 权重公平性 (nice -5/0/+10) + 满载 100Hz 唤醒尾延迟 (P50/P95/P99) + ftrace ===", flush=True)
    r_cfs = adb_json("/userdata/lpos/bin/lpos_bench cfs --sec 8", timeout=45)
    print(f"  空载延迟: {r_cfs['idle_latency']}", flush=True)
    print(f"  满载延迟: {r_cfs['loaded_latency']}", flush=True)
    print(f"  ftrace:   {r_cfs['ftrace']}", flush=True)
    print(f"  nice公平: {r_cfs['nice_fairness']}", flush=True)
    report["experiments"]["cfs"] = r_cfs

    print("\n=== [4/5] Linux UtilClamp (uclamp_min 提频保护 vs uclamp_max 后台封顶) 实测 ===", flush=True)
    r_uc = adb_json("/userdata/lpos/bin/lpos_bench uclamp", timeout=45)
    for ph in r_uc["phases"]:
        print(f"  {ph}", flush=True)
    report["experiments"]["uclamp"] = r_uc

    print("\n=== [5/5] Race-to-Idle 5档等工作量能效与能量延迟积 (EDP) 实测 ===", flush=True)
    r_race = adb_json("/userdata/lpos/bin/lpos_bench race", timeout=75)
    for pt in r_race["points"]:
        print(f"  [{pt['label']}] t={pt['time_ms']}ms | E_act={pt['active_mj']}mJ | E_win={pt['total_mj']}mJ | EDP={pt['edp']}", flush=True)
    report["experiments"]["race"] = r_race

    # Restore clean BALANCED profile
    adb_json("lpos-ctl profile BALANCED", timeout=10)

    OUT_PATH.parent.mkdir(parents=True, exist_ok=True)
    OUT_PATH.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"\n=== 全部 5 组真实重负载与调度器实验完成！报告已保存至 {OUT_PATH} ===", flush=True)


if __name__ == "__main__":
    main()
