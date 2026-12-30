#!/usr/bin/env python3
"""
rk3506-edge-lpos — Host-side low-power analytics (pure stdlib, offline-testable).

All functions operate only on telemetry already collected by the host bridge
(history ring, sleep cycles, BatteryStats attribution, wakeup-storm diagnosis)
and the latest board snapshot. Missing fields degrade to defaults rather than
raising, so the console stays usable when the board exposes a reduced schema.

No third-party dependencies; Python 3.11 type annotations only.
"""
from __future__ import annotations

from typing import Any

# ---------------------------------------------------------------------------
# Tunable thresholds (conservative defaults; board may report lower/higher)
# ---------------------------------------------------------------------------
POWER_CRITICAL_MW = 400.0   # 整板估算功率超过此值 -> critical
POWER_WARN_MW = 260.0       # 超过此值 -> warn
IDLE_RESIDENCY_MIN_PCT = 15.0     # 空闲(util<10%)驻留占比下限
DEEP_SLEEP_MIN_PCT = 5.0   # 深睡时长占观测窗口下限
TEMP_HIGH_MC = 65_000      # A7 结温阈值 (mC)
REGRESSION_RATIO = 1.15     # 近期均值 / 基线均值 超过该倍数视为功耗回归
REGRESSION_MIN_SAMPLES = 8  # 回归判定所需最少样本数
SLEEP_RESULT_OK = 0


def _num(value: Any, default: float = 0.0) -> float:
    """Coerce a possibly-missing JSON value to float without raising."""
    try:
        if value is None:
            return default
        return float(value)
    except (TypeError, ValueError):
        return default


def _sorted_top(rows: list[dict[str, Any]], key: str, limit: int) -> list[dict[str, Any]]:
    valid = [r for r in rows if isinstance(r, dict)]
    valid.sort(key=lambda r: _num(r.get(key)), reverse=True)
    return valid[:limit]


def analyze_telemetry(
    history: list[dict[str, Any]] | None = None,
    sleeps: list[dict[str, Any]] | None = None,
    batterystats: dict[str, Any] | None = None,
    diag: dict[str, Any] | None = None,
    snapshot: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """
    Compute a low-power analysis report from buffered host telemetry.

    Returns a JSON-friendly dict. Every numeric field has a safe default and
    rankings/alerts are empty lists when the source data is absent.
    """
    pts = [p for p in (history or []) if isinstance(p, dict)]
    n = len(pts)

    # --- Time window (boot ms). Fall back to tick cadence when only one point.
    boot_ms = [int(_num(p.get("t"), 0)) for p in pts]
    boot_ms = [b for b in boot_ms if b > 0]
    if len(boot_ms) >= 2:
        window_ms = float(max(boot_ms) - min(boot_ms))
    else:
        window_ms = n * 1200.0  # ~1.2s poll cadence estimate
    window_s = round(window_ms / 1000.0, 2)

    # --- Power series (mW)
    pw = [_num(p.get("pw")) for p in pts]
    pw = [v for v in pw if v > 0]
    avg_pw = round(sum(pw) / len(pw), 1) if pw else 0.0
    peak_pw = round(max(pw), 1) if pw else 0.0
    min_pw = round(min(pw), 1) if pw else 0.0
    # mW * s = mJ (milli-joules)
    est_energy_mj = round(avg_pw * window_s, 1) if window_s > 0 else 0.0

    # --- Load / idle residency (util_x10 stored as util/10 percent)
    util_x10 = [_num(p.get("util")) for p in pts]
    util_pct = [v / 10.0 for v in util_x10]
    valid_util = [v for v in util_pct if v >= 0]
    avg_util = round(sum(valid_util) / len(valid_util), 1) if valid_util else 0.0
    idle_hits = sum(1 for v in valid_util if v < 10.0)
    idle_residency_pct = round(100.0 * idle_hits / len(valid_util), 1) if valid_util else 0.0

    # --- Frequency (kHz -> MHz)
    freq_khz = [_num(p.get("freq")) for p in pts]
    freq_khz = [v for v in freq_khz if v > 0]
    avg_freq_mhz = round(sum(freq_khz) / len(freq_khz) / 1000.0, 1) if freq_khz else 0.0
    max_freq_mhz = round(max(freq_khz) / 1000.0, 1) if freq_khz else 0.0

    # --- Deep sleep cycles
    cycles = [c for c in (sleeps or []) if isinstance(c, dict)]
    sleep_ok = [c for c in cycles if int(_num(c.get("result"))) == SLEEP_RESULT_OK]
    sleep_fail = [c for c in cycles if int(_num(c.get("result"))) != SLEEP_RESULT_OK]
    deep_sleep_ms = sum(int(_num(c.get("duration_ms"))) for c in sleep_ok)
    deep_sleep_ratio_pct = (
        round(100.0 * deep_sleep_ms / window_ms, 1) if window_ms > 0 else 0.0
    )
    avg_sleep_ms = round(deep_sleep_ms / len(sleep_ok), 1) if sleep_ok else 0.0

    # --- Power regression: first quarter vs last quarter of the power ring
    baseline_avg = recent_avg = regression_ratio = 0.0
    if len(pw) >= REGRESSION_MIN_SAMPLES:
        q = max(1, len(pw) // 4)
        baseline_avg = round(sum(pw[:q]) / q, 1)
        recent_avg = round(sum(pw[-q:]) / q, 1)
        if baseline_avg > 0:
            regression_ratio = round(recent_avg / baseline_avg, 3)

    # --- Process-level energy ranking (BatteryStats)
    procs_src = []
    if isinstance(batterystats, dict):
        procs_src = [p for p in batterystats.get("procs", []) if isinstance(p, dict)]
    top_procs: list[dict[str, Any]] = []
    for p in _sorted_top(procs_src, "energy_mj", 10):
        top_procs.append({
            "pid": int(_num(p.get("pid"))),
            "comm": str(p.get("comm", "")),
            "alive": bool(p.get("alive", True)),
            "cpu_ms": int(_num(p.get("cpu_ms"))),
            "cpu_pct": round(_num(p.get("cpu_pct")), 1),
            "ctxt_switches": int(_num(p.get("ctxt_switches"))),
            "vm_rss_kb": int(_num(p.get("vm_rss_kb"))),
            "energy_mj": round(_num(p.get("energy_mj")), 1),
            "share_pct": round(_num(p.get("share_pct")), 1),
        })

    # --- Wakeup-source ranking (merge diag differential view with audit snapshot)
    wakeup_rows: dict[str, dict[str, Any]] = {}
    diag_src = diag if isinstance(diag, dict) else {}
    for w in diag_src.get("top_wakeup_sources", []) or []:
        if not isinstance(w, dict):
            continue
        name = str(w.get("name", ""))
        wakeup_rows[name] = {
            "name": name,
            "delta_events_60s": int(_num(w.get("delta_events_60s"))),
            "delta_wakeups_60s": int(_num(w.get("delta_wakeups_60s"))),
            "total_time_ms": int(_num(w.get("total_time_ms"))),
            "ratio": round(_num(w.get("ratio")), 2),
            "max_time_ms": 0,
            "event_count": 0,
        }
    audit = snapshot or {}
    if isinstance(audit, dict):
        for w in audit.get("kernel_wakeup_sources", []) or []:
            if not isinstance(w, dict):
                continue
            name = str(w.get("name", ""))
            row = wakeup_rows.setdefault(name, {
                "name": name, "delta_events_60s": 0, "delta_wakeups_60s": 0,
                "total_time_ms": 0, "ratio": 0.0, "max_time_ms": 0, "event_count": 0,
            })
            row["total_time_ms"] = int(_num(w.get("total_time_ms"), row["total_time_ms"]))
            row["max_time_ms"] = int(_num(w.get("max_time_ms")))
            row["event_count"] = int(_num(w.get("event_count")))
    top_wakeups = _sorted_top(list(wakeup_rows.values()), "total_time_ms", 10)

    top_irqs: list[dict[str, Any]] = []
    for irq in (diag_src.get("top_irqs", []) or [])[:10]:
        if isinstance(irq, dict):
            top_irqs.append({
                "irq": str(irq.get("irq", "")),
                "name": str(irq.get("name", "")),
                "rate_s": int(_num(irq.get("rate_s"))),
                "delta_60s": int(_num(irq.get("delta_60s"))),
            })

    # --- Alerts (host-side derived; board-side diag alerts pass through)
    alerts: list[dict[str, Any]] = []

    def add_alert(level: str, code: str, message_zh: str, metric: Any) -> None:
        alerts.append({"level": level, "code": code, "message_zh": message_zh, "metric": metric})

    a7 = (snapshot or {}).get("a7", {}) if isinstance(snapshot, dict) else {}
    temp_mc = int(_num(a7.get("temp_mc")))

    # --- v3.3.0 powerd / telemetryd snapshot sections (degrade when absent) ---
    pwr = (snapshot or {}).get("power", {}) if isinstance(snapshot, dict) else {}
    if not isinstance(pwr, dict):
        pwr = {}
    wk = pwr.get("wakeup", {}) if isinstance(pwr.get("wakeup"), dict) else {}
    doze = pwr.get("doze", {}) if isinstance(pwr.get("doze"), dict) else {}
    ev = (snapshot or {}).get("evidence", {}) if isinstance(snapshot, dict) else {}
    if not isinstance(ev, dict):
        ev = {}
    gd = (snapshot or {}).get("guard", {}) if isinstance(snapshot, dict) else {}
    if not isinstance(gd, dict):
        gd = {}
    ob = (snapshot or {}).get("observer", {}) if isinstance(snapshot, dict) else {}
    if not isinstance(ob, dict):
        ob = {}

    powerd = {
        "thermal_warm": bool(pwr.get("thermal_warm", False)),
        "power_cap_max_khz": int(_num(pwr.get("power_cap_max_khz"))),
        "poll_period_ms": int(_num(pwr.get("poll_period_ms"))),
        "sleep_fail_cnt": int(_num(pwr.get("sleep_fail_cnt"))),
        "last_sleep_fail": str(pwr.get("last_sleep_fail") or ""),
        "wakeup": {
            "timer_wakes": int(_num(wk.get("timer_wakes"))),
            "ipc_wakes": int(_num(wk.get("ipc_wakes"))),
            "signal_wakes": int(_num(wk.get("signal_wakes"))),
            "timeout_wakes": int(_num(wk.get("timeout_wakes"))),
            "total_ticks": int(_num(wk.get("total_ticks"))),
        },
        "doze_idle_windows": int(_num(doze.get("idle_windows"))),
    }
    evidence = {
        "available": bool(ev.get("available", False)),
        "suspend_success": int(_num(ev.get("suspend_success"))),
        "suspend_fail": int(_num(ev.get("suspend_fail"))),
        "idle_frac_pct": round(_num(ev.get("idle_frac_x1000")) / 10.0, 1),
        "softirq_rate_s": int(_num(ev.get("softirq_rate_s"))),
        "top_freq_khz": int(_num(ev.get("top_freq_khz"))),
        "top_freq_residency_pct": round(_num(ev.get("top_freq_residency_x1000")) / 10.0, 1),
        "last_failed_dev": str(ev.get("last_failed_dev") or ""),
        "failed_wakeup_source": str(ev.get("failed_wakeup_source") or ""),
    }
    guard_alerts = [g for g in gd.get("alerts", []) if isinstance(g, dict)]
    guard = {
        "samples": int(_num(gd.get("samples"))),
        "power_ewma_mw": round(_num(gd.get("power_ewma_mw")), 1),
        "freq_streak": int(_num(gd.get("freq_streak"))),
        "susp_fail_streak": int(_num(gd.get("susp_fail_streak"))),
        "alert_count": len(guard_alerts),
    }
    observer = {
        "cur_interval_ms": int(_num(ob.get("cur_interval_ms"))),
        "idle_dwell_ticks": int(_num(ob.get("idle_dwell_ticks"))),
        "wal_pending": int(_num(ob.get("wal_pending"))),
        "wal_syncs": int(_num(ob.get("wal_syncs"))),
        "bs_skipped_idle": int(_num(ob.get("bs_skipped_idle"))),
        "sched_skipped_idle": int(_num(ob.get("sched_skipped_idle"))),
    }

    if temp_mc >= TEMP_HIGH_MC:
        add_alert("warn", "TEMP_HIGH", f"A7 结温 {temp_mc / 1000:.1f}°C 达到高温阈值", temp_mc)

    if pw and avg_pw >= POWER_CRITICAL_MW:
        add_alert("critical", "POWER_HIGH", f"整板平均功率 {avg_pw:.1f} mW 超过临界阈值", avg_pw)
    elif pw and avg_pw >= POWER_WARN_MW:
        add_alert("warn", "POWER_WARN", f"整板平均功率 {avg_pw:.1f} mW 偏高", avg_pw)

    if valid_util and idle_residency_pct < IDLE_RESIDENCY_MIN_PCT:
        add_alert(
            "warn", "LOW_IDLE_RESIDENCY",
            f"空闲驻留率仅 {idle_residency_pct:.1f}%（下限 {IDLE_RESIDENCY_MIN_PCT}%）",
            idle_residency_pct,
        )

    if cycles and deep_sleep_ratio_pct < DEEP_SLEEP_MIN_PCT:
        add_alert(
            "warn", "LOW_DEEP_SLEEP",
            f"深睡时长占比 {deep_sleep_ratio_pct:.1f}%（下限 {DEEP_SLEEP_MIN_PCT}%）",
            deep_sleep_ratio_pct,
        )

    if sleep_fail:
        add_alert("warn", "SUSPEND_FAIL", f"存在 {len(sleep_fail)} 次深睡调用失败", len(sleep_fail))

    if powerd["thermal_warm"]:
        add_alert("warn", "THERMAL_WARM", "powerd 报告处于热温区（thermal_warm），已准备降频", powerd["thermal_warm"])

    if evidence["suspend_fail"] > 0 or powerd["sleep_fail_cnt"] > 0:
        tail = ""
        if evidence["last_failed_dev"]:
            tail += f"；失败设备: {evidence['last_failed_dev']}"
        if evidence["failed_wakeup_source"]:
            tail += f"；失败唤醒源: {evidence['failed_wakeup_source']}"
        add_alert(
            "warn", "SUSPEND_FAIL_EVIDENCE",
            f"证据统计深睡失败 {evidence['suspend_fail']} 次（powerd 计数 {powerd['sleep_fail_cnt']}）{tail}",
            evidence["suspend_fail"],
        )

    # Board guard alerts (FREQ_STUCK_MAX / SUSPEND_FAIL_SURGE / POWER_REGRESSION) pass through.
    for g in guard_alerts:
        sev = str(g.get("severity", "")).lower()
        level = "critical" if sev == "critical" else ("warn" if sev in ("warn", "warning") else "info")
        alerts.append({
            "level": level,
            "code": str(g.get("type", "GUARD")),
            "message_zh": str(g.get("summary_zh", "")),
            "metric": g.get("target"),
            "target": str(g.get("target", "")),
        })

    if (
        regression_ratio > 0
        and baseline_avg > 0
        and recent_avg > 0
        and regression_ratio >= REGRESSION_RATIO
    ):
        add_alert(
            "warn", "POWER_REGRESSION",
            f"近期平均功率 {recent_avg:.1f} mW 较基线 {baseline_avg:.1f} mW 上升 "
            f"{(regression_ratio - 1) * 100:.0f}%",
            regression_ratio,
        )

    for a in diag_src.get("alerts", []) or []:
        if isinstance(a, dict):
            alerts.append({
                "level": str(a.get("severity", "warn")).lower() or "warn",
                "code": str(a.get("type", "DIAG")),
                "message_zh": str(a.get("summary_zh", "")),
                "metric": a.get("observed"),
                "suggestion_zh": str(a.get("suggestion_zh", "")),
            })

    level_rank = {"critical": 3, "warn": 2, "info": 1}
    alerts.sort(key=lambda a: level_rank.get(a.get("level", "info"), 0), reverse=True)

    return {
        "samples": n,
        "window_s": window_s,
        "power": {
            "avg_mw": avg_pw,
            "peak_mw": peak_pw,
            "min_mw": min_pw,
            "est_energy_mj": est_energy_mj,
        },
        "load": {
            "avg_util_pct": avg_util,
            "idle_residency_pct": idle_residency_pct,
        },
        "frequency": {
            "avg_mhz": avg_freq_mhz,
            "max_mhz": max_freq_mhz,
        },
        "sleep": {
            "cycles": len(cycles),
            "success": len(sleep_ok),
            "failed": len(sleep_fail),
            "deep_sleep_ms": deep_sleep_ms,
            "avg_duration_ms": avg_sleep_ms,
            "deep_sleep_ratio_pct": deep_sleep_ratio_pct,
        },
        "regression": {
            "baseline_avg_mw": baseline_avg,
            "recent_avg_mw": recent_avg,
            "ratio": regression_ratio,
        },
        "powerd": powerd,
        "evidence": evidence,
        "guard": guard,
        "observer": observer,
        "top_procs": top_procs,
        "top_wakeups": top_wakeups,
        "top_irqs": top_irqs,
        "alerts": alerts,
    }


def report_json(analysis: dict[str, Any], snapshot: dict[str, Any] | None = None) -> dict[str, Any]:
    """Wrap the analysis dict into a downloadable report envelope (append-only)."""
    snap = snapshot if isinstance(snapshot, dict) else {}
    return {
        "report": "rk3506-edge-lpos power analysis",
        "version": "3.3.0-host",
        "board": {
            "state": (snap.get("power", {}) or {}).get("state") if isinstance(snap.get("power"), dict) else None,
            "profile": (snap.get("power", {}) or {}).get("profile") if isinstance(snap.get("power"), dict) else None,
        },
        "analysis": analysis,
    }


def _csv_escape(text: Any) -> str:
    s = str(text if text is not None else "")
    if any(ch in s for ch in (",", "\"", "\n", "\r")):
        s = '"' + s.replace('"', '""') + '"'
    return s


def report_csv(analysis: dict[str, Any]) -> str:
    """Render the analysis as a plain CSV report (UTF-8, comma-separated)."""
    lines: list[str] = []
    lines.append("# rk3506-edge-lpos 功耗分析报告")
    lines.append("section,metric,value")

    p = analysis.get("power", {})
    lo = analysis.get("load", {})
    fr = analysis.get("frequency", {})
    sl = analysis.get("sleep", {})
    rg = analysis.get("regression", {})
    for label, val in (
        ("samples", analysis.get("samples")),
        ("window_s", analysis.get("window_s")),
        ("power.avg_mw", p.get("avg_mw")),
        ("power.peak_mw", p.get("peak_mw")),
        ("power.min_mw", p.get("min_mw")),
        ("power.est_energy_mj", p.get("est_energy_mj")),
        ("load.avg_util_pct", lo.get("avg_util_pct")),
        ("load.idle_residency_pct", lo.get("idle_residency_pct")),
        ("frequency.avg_mhz", fr.get("avg_mhz")),
        ("frequency.max_mhz", fr.get("max_mhz")),
        ("sleep.cycles", sl.get("cycles")),
        ("sleep.success", sl.get("success")),
        ("sleep.failed", sl.get("failed")),
        ("sleep.deep_sleep_ms", sl.get("deep_sleep_ms")),
        ("sleep.avg_duration_ms", sl.get("avg_duration_ms")),
        ("sleep.deep_sleep_ratio_pct", sl.get("deep_sleep_ratio_pct")),
        ("regression.baseline_avg_mw", rg.get("baseline_avg_mw")),
        ("regression.recent_avg_mw", rg.get("recent_avg_mw")),
        ("regression.ratio", rg.get("ratio")),
    ):
        lines.append(f"summary,{_csv_escape(label)},{_csv_escape(val)}")

    pd_ = analysis.get("powerd", {})
    ev_ = analysis.get("evidence", {})
    gd_ = analysis.get("guard", {})
    ob_ = analysis.get("observer", {})
    wk_ = pd_.get("wakeup", {})
    for label, val in (
        ("powerd.thermal_warm", pd_.get("thermal_warm")),
        ("powerd.power_cap_max_khz", pd_.get("power_cap_max_khz")),
        ("powerd.poll_period_ms", pd_.get("poll_period_ms")),
        ("powerd.sleep_fail_cnt", pd_.get("sleep_fail_cnt")),
        ("powerd.last_sleep_fail", pd_.get("last_sleep_fail")),
        ("powerd.wakeup.timer_wakes", wk_.get("timer_wakes")),
        ("powerd.wakeup.ipc_wakes", wk_.get("ipc_wakes")),
        ("powerd.wakeup.signal_wakes", wk_.get("signal_wakes")),
        ("powerd.wakeup.timeout_wakes", wk_.get("timeout_wakes")),
        ("powerd.wakeup.total_ticks", wk_.get("total_ticks")),
        ("powerd.doze_idle_windows", pd_.get("doze_idle_windows")),
        ("evidence.available", ev_.get("available")),
        ("evidence.suspend_success", ev_.get("suspend_success")),
        ("evidence.suspend_fail", ev_.get("suspend_fail")),
        ("evidence.idle_frac_pct", ev_.get("idle_frac_pct")),
        ("evidence.softirq_rate_s", ev_.get("softirq_rate_s")),
        ("evidence.top_freq_khz", ev_.get("top_freq_khz")),
        ("evidence.top_freq_residency_pct", ev_.get("top_freq_residency_pct")),
        ("guard.samples", gd_.get("samples")),
        ("guard.power_ewma_mw", gd_.get("power_ewma_mw")),
        ("guard.freq_streak", gd_.get("freq_streak")),
        ("guard.susp_fail_streak", gd_.get("susp_fail_streak")),
        ("guard.alert_count", gd_.get("alert_count")),
        ("observer.cur_interval_ms", ob_.get("cur_interval_ms")),
        ("observer.idle_dwell_ticks", ob_.get("idle_dwell_ticks")),
        ("observer.wal_pending", ob_.get("wal_pending")),
        ("observer.wal_syncs", ob_.get("wal_syncs")),
        ("observer.bs_skipped_idle", ob_.get("bs_skipped_idle")),
        ("observer.sched_skipped_idle", ob_.get("sched_skipped_idle")),
    ):
        lines.append(f"summary,{_csv_escape(label)},{_csv_escape(val)}")

    lines.append("")
    lines.append("top_proc,pid,comm,cpu_ms,cpu_pct,ctxt_switches,vm_rss_kb,energy_mj,share_pct,alive")
    for pr in analysis.get("top_procs", []):
        lines.append(
            "top_proc," + ",".join(_csv_escape(x) for x in (
                pr.get("pid"), pr.get("comm"), pr.get("cpu_ms"), pr.get("cpu_pct"),
                pr.get("ctxt_switches"), pr.get("vm_rss_kb"), pr.get("energy_mj"),
                pr.get("share_pct"), pr.get("alive"),
            ))
        )

    lines.append("")
    lines.append("top_wakeup,name,delta_events_60s,total_time_ms,event_count,max_time_ms,ratio")
    for w in analysis.get("top_wakeups", []):
        lines.append(
            "top_wakeup," + ",".join(_csv_escape(x) for x in (
                w.get("name"), w.get("delta_events_60s"), w.get("total_time_ms"),
                w.get("event_count"), w.get("max_time_ms"), w.get("ratio"),
            ))
        )

    lines.append("")
    lines.append("alert,level,code,message,metric")
    for a in analysis.get("alerts", []):
        lines.append(
            "alert," + ",".join(_csv_escape(x) for x in (
                a.get("level"), a.get("code"), a.get("message_zh"), a.get("metric"),
            ))
        )

    return "\n".join(lines) + "\n"
