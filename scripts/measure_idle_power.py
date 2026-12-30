#!/usr/bin/env python3
"""
rk3506-edge-lpos — Idle Power/Wakeup Baseline Measurement Tool.

Read-only, non-intrusive board measurement over a configurable window:
  * CPU jiffies (user/system/idle/iowait) from /proc/stat
  * Per-IRQ deltas from /proc/interrupts (top wakeup offenders)
  * Daemon (lpos_powerd / lpos_telemetryd) utime/stime and context switches
  * cpufreq time_in_state delta (if available)
  * suspend_stats and wakeup_sources snapshot

Usage:
  python scripts/measure_idle_power.py --sec 20 [--label before] [--out docs/idle_baseline_before.json]
"""
import argparse
import json
import re
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

ADB = r"E:\adb\adb.exe"
REPO_ROOT = Path(__file__).resolve().parents[1]

PROBE_SCRIPT = r"""
echo "@@STAT"
head -1 /proc/stat
echo "@@IRQ"
cat /proc/interrupts
echo "@@DAEMON"
for n in lpos_powerd lpos_telemetryd; do
  for p in $(pidof $n); do
    echo "$n $p"
    grep -E "voluntary_ctxt_switches|nonvoluntary_ctxt_switches" /proc/$p/status | tr '\n' ' '
    echo ""
    awk '{print "utime="$14" stime="$15}' /proc/$p/stat
  done
done
echo "@@TIS"
cat /sys/devices/system/cpu/cpu0/cpufreq/stats/time_in_state 2>/dev/null || true
echo "@@SUSPEND"
grep -E "^(success|fail|failed_)" /sys/kernel/debug/suspend_stats 2>/dev/null || true
echo "@@END"
"""


def adb_shell(script, timeout=30):
    res = subprocess.run([ADB, "shell", "sh", "-s"], input=script.replace("\r\n", "\n"),
                         capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)
    return res.stdout


def parse_probe(text):
    sections = {}
    cur = None
    for line in text.splitlines():
        if line.startswith("@@") and line.strip() != "@@END":
            cur = line.strip().lstrip("@")
            sections[cur] = []
        elif line.strip() == "@@END":
            cur = None
        elif cur:
            sections[cur].append(line)

    out = {"stat": {}, "irqs": {}, "daemons": {}, "time_in_state": {}, "suspend": {}}
    if sections.get("STAT"):
        parts = sections["STAT"][0].split()
        vals = [int(x) for x in parts[1:]]
        out["stat"] = {"user": vals[0], "nice": vals[1], "system": vals[2], "idle": vals[3],
                       "iowait": vals[4] if len(vals) > 4 else 0,
                       "irq": vals[5] if len(vals) > 5 else 0, "softirq": vals[6] if len(vals) > 6 else 0}
    for line in sections.get("IRQ", []):
        m = re.match(r"^\s*([A-Za-z0-9]+):\s+(.*)$", line)
        if not m:
            continue
        name = m.group(1)
        nums = [int(x) for x in m.group(2).split()[:3] if x.isdigit()]
        if nums:
            out["irqs"][name] = sum(nums)
    dlines = sections.get("DAEMON", [])
    i = 0
    while i < len(dlines):
        m = re.match(r"^(lpos_\w+)\s+(\d+)$", dlines[i].strip())
        if not m or i + 2 >= len(dlines):
            i += 1
            continue
        name = m.group(1)
        extra = dlines[i + 1]
        v = re.search(r"voluntary_ctxt_switches:\s*(\d+)", extra)
        nv = re.search(r"nonvoluntary_ctxt_switches:\s*(\d+)", extra)
        u = re.search(r"utime=(\d+)", dlines[i + 2])
        s = re.search(r"stime=(\d+)", dlines[i + 2])
        out["daemons"][name] = {
            "pid": int(m.group(2)),
            "voluntary_ctxt": int(v.group(1)) if v else 0,
            "nonvoluntary_ctxt": int(nv.group(1)) if nv else 0,
            "utime": int(u.group(1)) if u else 0,
            "stime": int(s.group(1)) if s else 0,
        }
        i += 3
    for line in sections.get("TIS", []):
        p = line.split()
        if len(p) == 2 and p[0].isdigit():
            out["time_in_state"][p[0]] = int(p[1])
    for line in sections.get("SUSPEND", []):
        if ":" in line:
            k, v = line.split(":", 1)
            out["suspend"][k.strip()] = int(v.strip()) if v.strip().isdigit() else v.strip()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sec", type=float, default=20.0)
    ap.add_argument("--label", default="current")
    ap.add_argument("--out", default="")
    ap.add_argument("--settle", type=float, default=1.0)
    args = ap.parse_args()

    time.sleep(args.settle)
    t0 = parse_probe(adb_shell(PROBE_SCRIPT))
    ts0 = time.time()
    time.sleep(args.sec)
    t1 = parse_probe(adb_shell(PROBE_SCRIPT))
    ts1 = time.time()
    dt = max(0.001, ts1 - ts0)

    tick = 100.0  # USER_HZ on ARM Linux
    def rate(v): return round(v / dt, 2)

    stat_d = {k: t1["stat"].get(k, 0) - t0["stat"].get(k, 0) for k in t0["stat"]}
    total = sum(stat_d.values()) or 1
    daemons = {}
    for name, d1 in t1["daemons"].items():
        d0 = t0["daemons"].get(name, d1)
        du = d1["utime"] - d0["utime"]
        ds = d1["stime"] - d0["stime"]
        daemons[name] = {
            "pid": d1["pid"],
            "utime_ticks": du, "stime_ticks": ds,
            "cpu_pct_of_one_core": round((du + ds) / tick / dt * 100.0, 2),
            "voluntary_ctxt_per_s": rate(d1["voluntary_ctxt"] - d0["voluntary_ctxt"]),
            "nonvoluntary_ctxt_per_s": rate(d1["nonvoluntary_ctxt"] - d0["nonvoluntary_ctxt"]),
        }
    irq_d = {}
    for k, v1 in t1["irqs"].items():
        d = v1 - t0["irqs"].get(k, v1)
        if d > 0:
            irq_d[k] = rate(d)
    irq_total_per_s = round(sum(irq_d.values()), 2)
    tis_d = {}
    for k, v1 in t1["time_in_state"].items():
        d = v1 - t0["time_in_state"].get(k, v1)
        if d >= 0:
            tis_d[k] = d
    susp_d = {k: (t1["suspend"].get(k, 0) - t0["suspend"].get(k, 0))
              for k in t1["suspend"] if isinstance(t1["suspend"].get(k), int)}

    report = {
        "label": args.label,
        "timestamp": datetime.now().isoformat(timespec="seconds"),
        "window_s": round(dt, 2),
        "cpu_pct": {
            "user": round(stat_d.get("user", 0) / total * 100, 2),
            "system": round(stat_d.get("system", 0) / total * 100, 2),
            "iowait": round(stat_d.get("iowait", 0) / total * 100, 2),
            "irq": round(stat_d.get("irq", 0) / total * 100, 2),
            "softirq": round(stat_d.get("softirq", 0) / total * 100, 2),
            "idle": round(stat_d.get("idle", 0) / total * 100, 2),
        },
        "irq_total_per_s": irq_total_per_s,
        "top_irqs_per_s": dict(sorted(irq_d.items(), key=lambda kv: -kv[1])[:10]),
        "daemons": daemons,
        "time_in_state_delta": tis_d,
        "suspend_stats_delta": susp_d,
    }
    print(json.dumps(report, indent=2, ensure_ascii=False))
    if args.out:
        p = Path(args.out)
        if not p.is_absolute():
            p = REPO_ROOT / args.out
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(json.dumps(report, indent=2, ensure_ascii=False), encoding="utf-8")
        print(f"[measure] saved -> {p}")


if __name__ == "__main__":
    main()