#!/usr/bin/env python3
"""
rk3506-edge-lpos host-side self-test (stdlib only, offline, no board/ADB dependency).

Validates the new power-analysis functions, perfetto capture encoder aggregates,
and the offline Bridge wiring. Run:  python host/self_test.py
"""
import json
import sys
import threading
import time
import urllib.request
from pathlib import Path

HOST_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(HOST_DIR))

import power_analysis
import perfetto_capture
import server

FAILURES: list[str] = []


def check(name: str, cond: bool, detail: str = "") -> None:
    status = "PASS" if cond else "FAIL"
    print(f"[{status}] {name}" + (f" — {detail}" if detail else ""))
    if not cond:
        FAILURES.append(name)


def test_analysis_degrades_on_empty():
    a = power_analysis.analyze_telemetry()
    check("analysis empty -> zero samples", a["samples"] == 0)
    check("analysis empty -> no alerts", a["alerts"] == [])
    check("analysis empty -> rankings empty", a["top_procs"] == [] and a["top_wakeups"] == [])
    check("analysis empty -> energy 0", a["power"]["est_energy_mj"] == 0)
    csv = power_analysis.report_csv(a)
    check("analysis CSV has summary header", "section,metric,value" in csv)


def _make_history(n: int, pw_base: float, pw_slope: float, util: int = 30) -> list[dict]:
    pts = []
    for i in range(n):
        pts.append({
            "t": i * 1200,
            "freq": 600000 + 600000 * (util / 100),
            "uv": 898860,
            "temp": 38000,
            "m0_temp": 38800,
            "cores": 7,
            "util": util,
            "irq": 90,
            "pw": pw_base + pw_slope * i,
            "st": 0, "pr": 1, "wl": 0,
            "adc": [1791, 1793, 712, 696],
        })
    return pts


def test_analysis_metrics_and_alerts():
    history = _make_history(40, pw_base=150, pw_slope=12, util=20)
    sleeps = [
        {"seq": 1, "boot_ms": 12000, "duration_ms": 6000, "result": 0, "m0_before": 10, "m0_after": 11},
        {"seq": 2, "boot_ms": 24000, "duration_ms": 5000, "result": 1},
    ]
    bs = {"procs": [
        {"pid": 10, "comm": "alpha", "cpu_ms": 500, "cpu_pct": 2.0, "ctxt_switches": 100,
         "vm_rss_kb": 200, "energy_mj": 300.0, "share_pct": 60.0, "alive": True},
        {"pid": 20, "comm": "beta", "cpu_ms": 200, "cpu_pct": 1.0, "ctxt_switches": 80,
         "vm_rss_kb": 100, "energy_mj": 120.0, "share_pct": 40.0, "alive": True},
    ]}
    diag = {"top_wakeup_sources": [
        {"name": "mmc0", "delta_events_60s": 3, "total_time_ms": 5000, "ratio": 0.2},
    ], "top_irqs": [{"irq": "27", "name": "arch_timer", "rate_s": 80, "delta_60s": 4000}], "alerts": []}

    a = power_analysis.analyze_telemetry(history, sleeps, bs, diag, None)
    check("analysis avg power > 0", a["power"]["avg_mw"] > 0, f"avg={a['power']['avg_mw']}")
    check("analysis peak >= avg", a["power"]["peak_mw"] >= a["power"]["avg_mw"])
    check("analysis idle residency", 0 <= a["load"]["idle_residency_pct"] <= 100)
    check("analysis sleep success/failed", a["sleep"]["success"] == 1 and a["sleep"]["failed"] == 1)
    check("analysis proc ranking sorted by energy",
          a["top_procs"][0]["comm"] == "alpha" and a["top_procs"][0]["energy_mj"] == 300.0)
    check("analysis wakeup ranking merged", a["top_wakeups"][0]["name"] == "mmc0")
    check("analysis irqs carried", a["top_irqs"][0]["name"] == "arch_timer")
    check("analysis regression ratio > 1", a["regression"]["ratio"] >= 1.0,
          f"ratio={a['regression']['ratio']}")
    codes = {al["code"] for al in a["alerts"]}
    check("analysis suspend-fail alert present", "SUSPEND_FAIL" in codes)
    check("analysis regression alert present", "POWER_REGRESSION" in codes)
    rpt = power_analysis.report_json(a, None)
    check("report_json wraps analysis", rpt["analysis"]["samples"] == 40)
    csv = power_analysis.report_csv(a)
    check("CSV contains proc row", "alpha" in csv)
    check("CSV contains alert row", "SUSPEND_FAIL" in csv)


def _v330_snapshot() -> dict:
    return {
        "a7": {"temp_mc": 38000},
        "power": {
            "thermal_warm": True, "power_cap_max_khz": 1008000, "poll_period_ms": 1000,
            "sleep_fail_cnt": 1, "last_sleep_fail": "rcu_preempt",
            "wakeup": {"timer_wakes": 300, "ipc_wakes": 400, "signal_wakes": 2,
                       "timeout_wakes": 1, "total_ticks": 703},
            "doze": {"idle_windows": 5},
        },
        "evidence": {"available": True, "suspend_success": 13, "suspend_fail": 1,
                     "idle_frac_x1000": 983, "softirq_rate_s": 77, "top_freq_khz": 1608000,
                     "top_freq_residency_x1000": 33, "last_failed_dev": "mmc0",
                     "failed_wakeup_source": "rockchip_otg"},
        "guard": {"samples": 371, "power_ewma_mw": 212.5, "freq_streak": 1,
                  "susp_fail_streak": 1,
                  "alerts": [{"type": "SUSPEND_FAIL_SURGE", "severity": "CRITICAL",
                              "target": "suspend", "summary_zh": "深睡失败突增"}]},
        "observer": {"cur_interval_ms": 1000, "idle_dwell_ticks": 2, "wal_pending": 7,
                     "wal_syncs": 49, "bs_skipped_idle": 20, "sched_skipped_idle": 17},
    }


def test_analysis_v330_sections():
    a = power_analysis.analyze_telemetry([], [], {}, {}, _v330_snapshot())
    pd_ = a["powerd"]
    check("v3.30 powerd wakeup ticks", pd_["wakeup"]["total_ticks"] == 703)
    check("v3.30 powerd wakeup split",
          (pd_["wakeup"]["timer_wakes"], pd_["wakeup"]["ipc_wakes"],
           pd_["wakeup"]["signal_wakes"], pd_["wakeup"]["timeout_wakes"]) == (300, 400, 2, 1))
    check("v3.30 powerd thermal_warm", pd_["thermal_warm"] is True)
    check("v3.30 powerd cap", pd_["power_cap_max_khz"] == 1008000)
    check("v3.30 powerd poll period", pd_["poll_period_ms"] == 1000)
    check("v3.30 doze idle windows", pd_["doze_idle_windows"] == 5)
    ev = a["evidence"]
    check("v3.30 evidence idle frac pct", ev["idle_frac_pct"] == 98.3)
    check("v3.30 evidence top freq residency pct", ev["top_freq_residency_pct"] == 3.3)
    check("v3.30 evidence suspend fail", ev["suspend_fail"] == 1)
    check("v3.30 evidence last failed dev", ev["last_failed_dev"] == "mmc0")
    gd = a["guard"]
    check("v3.30 guard ewma", gd["power_ewma_mw"] == 212.5)
    check("v3.30 guard alert count", gd["alert_count"] == 1)
    ob = a["observer"]
    check("v3.30 observer wal", (ob["wal_pending"], ob["wal_syncs"]) == (7, 49))
    check("v3.30 observer skipped", (ob["bs_skipped_idle"], ob["sched_skipped_idle"]) == (20, 17))

    codes = {al["code"] for al in a["alerts"]}
    check("v3.30 thermal warm alert", "THERMAL_WARM" in codes)
    check("v3.30 evidence suspend fail alert", "SUSPEND_FAIL_EVIDENCE" in codes)
    guard_al = [al for al in a["alerts"] if al["code"] == "SUSPEND_FAIL_SURGE"]
    check("v3.30 guard alert passes through", len(guard_al) == 1)
    check("v3.30 guard alert severity critical", guard_al[0]["level"] == "critical")

    csv = power_analysis.report_csv(a)
    check("v3.30 CSV evidence idle", "evidence.idle_frac_pct" in csv)
    check("v3.30 CSV observer wal", "observer.wal_syncs" in csv)

    # Degrade when snapshot sections are absent.
    a2 = power_analysis.analyze_telemetry()
    check("v3.30 missing sections degrade", a2["powerd"]["wakeup"]["total_ticks"] == 0)
    check("v3.30 missing evidence idle", a2["evidence"]["idle_frac_pct"] == 0)
    check("v3.30 missing observer wal", a2["observer"]["wal_syncs"] == 0)


def test_extract_json_object():
    pretty = 'noise header\n{\n  "ok": true,\n  "procs": [{"comm": "x"}]\n}\n'
    obj = server._extract_json_object(pretty)
    check("extract pretty multi-line", obj is not None and obj["ok"] is True)
    prefixed = 'preamble\n{"ok":true,"n":1}\ntail'
    obj2 = server._extract_json_object(prefixed)
    check("extract prefixed substring", obj2 is not None and obj2["n"] == 1)
    str_braces = '{ "note": "a {b} c", "ok": true }'
    obj3 = server._extract_json_object(str_braces)
    check("extract braces inside string", obj3 is not None and obj3["ok"] is True)
    check("extract garbage -> None", server._extract_json_object("no json here") is None)
    check("extract empty -> None", server._extract_json_object("") is None)


def test_proxy_local_views():
    bridge = server.BoardBridge(adb_path="E:\\adb\\adb.exe", offline=True)
    bridge.snapshot = _v330_snapshot()
    for cmd, key in (("evidence", "evidence"), ("guard", "guard"), ("observer", "observer")):
        r = bridge.run_ctl_proxy(cmd, [])
        check(f"proxy local {cmd}", r["ok"] and key in r)
    r = bridge.run_ctl_proxy("powercap", ["get"])
    check("proxy powercap get", r["ok"] and r["power_cap_max_khz"] == 1008000)
    check("proxy powercap ignores bad arg", bridge.run_ctl_proxy("powercap", ["set", "1200000"])["ok"] is True)
    check("proxy rejects unknown", bridge.run_ctl_proxy("reboot", [])["ok"] is False)
    diag = bridge.run_ctl_proxy("diag", [])
    check("proxy passthrough degrades offline", diag["ok"] is False)


def test_perfetto_parser_and_encoder():
    ftrace = "\n".join([
        "<idle>-0  [000] d..1.  1457.222151: cpu_idle: state=1 cpu_id=0",
        "<idle>-0  [000] d..1.  1457.222160: cpu_idle: state=4294967295 cpu_id=0",
        "busy-1234 [001] d..1.  1457.222200: cpu_frequency: state=1200000 cpu_id=1",
        "busy-1234 [001] d..1.  1457.222300: sched_switch: prev_comm=busy-1234 prev_pid=1234 prev_prio=120 prev_state=R ==> next_comm=rcu_preempt next_pid=12 next_prio=120",
        "key-2000  [002] d..1.  1457.222400: wakeup_source_activate: wakeup0 state=0x1",
    ])
    per_cpu, rpm, sleeps, markers, stats = perfetto_capture.parse_ftrace_text(ftrace)
    check("ftrace parsed > 0 events", stats["parsed_lines"] >= 4, f"parsed={stats['parsed_lines']}")

    history = _make_history(20, pw_base=180, pw_slope=2, util=25)
    raw, meta = perfetto_capture.build_perfetto_protobuf(
        trace_text=ftrace, proc_text="", history_points=history,
        events=[], sleeps=[{"seq": 1, "boot_ms": 12000, "duration_ms": 6000, "result": 0}],
        m0_samples=[],
    )
    check("protobuf bytes nonempty", len(raw) > 0, f"bytes={len(raw)}")
    for agg in ("avg_power_mw", "peak_power_mw", "idle_residency_pct", "avg_freq_mhz",
                "freq_weighted_mhz", "deep_sleep_ratio_pct"):
        check(f"meta has {agg}", agg in meta)
    summary = perfetto_capture.summarize_perfetto_bytes(raw)
    check("summary decodes ftrace bundles", summary["ftrace_bundles"] >= 1)
    check("summary carries sched_switch", summary["events"]["sched_switch"] >= 1)
    check("summary carries wakeup sources", summary["top_wakeup_sources"] != [])


def test_offline_bridge_and_http():
    bridge = server.BoardBridge(adb_path="E:\\adb\\adb.exe", offline=True, poll_interval_s=0.2)
    snap = bridge._offline_snapshot(3)
    check("offline snapshot has a7", snap.get("a7", {}).get("power_mw_est") > 0)
    check("offline snapshot nests m0 under power", snap["power"]["m0"]["online"] is True)

    # Populate history manually then compute analysis via bridge.
    bridge.history = _make_history(20, pw_base=160, pw_slope=3, util=30)
    bridge.sleeps = [{"seq": 1, "boot_ms": 12000, "duration_ms": 5000, "result": 0}]
    analysis = bridge.get_analysis()
    check("bridge.get_analysis returns analysis", analysis["samples"] == 20)
    check("offline proxy rejects unknown cmd",
          bridge.run_ctl_proxy("reboot", [])["ok"] is False)

    bridge.start()
    try:
        srv = server.ThreadingHTTPServer(("127.0.0.1", 0), server.make_handler(bridge))
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        port = srv.server_address[1]
        time.sleep(0.4)

        def get(path: str) -> bytes:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}{path}", timeout=5) as r:
                return r.read()

        html = get("/").decode("utf-8", errors="replace")
        check("HTTP index.html served", "analysis-panel" in html)
        snap_env = json.loads(get("/api/snapshot").decode())
        check("HTTP snapshot online", snap_env["board_online"] is True)
        an = json.loads(get("/api/analysis").decode())
        check("HTTP analysis endpoint ok", an["ok"] and an["analysis"]["samples"] >= 20)
        rpt = json.loads(get("/api/report?format=json").decode())
        check("HTTP JSON report has analysis", "analysis" in rpt)
        csv = get("/api/report?format=csv").decode()
        check("HTTP CSV report has header", "section,metric,value" in csv)
        ctl = json.loads(get("/api/ctl?cmd=diag").decode())
        check("HTTP ctl proxy degrades offline", ctl["ok"] is False)
        srv.shutdown()
        srv.server_close()
    finally:
        bridge.stop()
        time.sleep(0.1)


def main() -> int:
    test_analysis_degrades_on_empty()
    test_analysis_metrics_and_alerts()
    test_analysis_v330_sections()
    test_extract_json_object()
    test_proxy_local_views()
    test_perfetto_parser_and_encoder()
    test_offline_bridge_and_http()
    print("\n" + ("ALL SELF-TESTS PASSED" if not FAILURES else f"FAILURES: {FAILURES}"))
    return 0 if not FAILURES else 1


if __name__ == "__main__":
    sys.exit(main())
