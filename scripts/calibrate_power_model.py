#!/usr/bin/env python3
"""
rk3506-edge-lpos — Board Power Model Calibration Tool (Multimeter / INA226)

Fits the physical DVFS + static power model:
    P_meas (mW) = P_base + P_core * X
where
    X = N_cores * (V_arm / 0.9V)^2 * (f_cpu / 1.0GHz) * (0.30 + 0.70 * U_cpu)

Modes:
  1. --probe-only       Probe 4 real RK3506 operating points (ECO, BALANCED, PERF, BURN)
                        and write a ready-to-fill multimeter CSV template + baseline fit.
  2. --csv <file.csv>   Fit OLS regression from real multimeter / INA226 CSV measurements
                        (columns: label,cores,freq_khz,vdd_uv,util_x10,meas_mw) and optionally
                        push calibrated (P_base, P_core) live via `lpos-ctl calibrate`.
  3. --interactive      Step board through all 4 operating points live, prompt user for
                        multimeter V/mA readings, fit & apply calibration immediately.
"""
import argparse
import csv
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
CONF_PATH = REPO_ROOT / "linux" / "config" / "lpos.conf"


def adb_json(cmd, timeout=20):
    res = subprocess.run([ADB, "shell", cmd], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout)
    if res.returncode != 0:
        raise RuntimeError(res.stderr or res.stdout or f"adb rc={res.returncode}")
    for line in reversed(res.stdout.splitlines()):
        s = line.strip()
        if s.startswith("{"):
            return json.loads(s)
    raise RuntimeError(f"Non-JSON: {res.stdout[:200]}")


def compute_dvfs_factor(cores: int, freq_khz: int, vdd_uv: int, util_x10: int) -> float:
    v_ratio = (vdd_uv / 900000.0) if vdd_uv > 100000 else 1.0
    f_ratio = (freq_khz / 1000000.0) if freq_khz > 0 else 0.6
    u_frac = max(0.0, min(1.0, util_x10 / 1000.0))
    return max(1, cores) * (v_ratio ** 2) * f_ratio * (0.30 + 0.70 * u_frac)


def fit_ols(points: list[dict]) -> dict:
    xs = [compute_dvfs_factor(p["cores"], p["freq_khz"], p["vdd_uv"], p["util_x10"]) for p in points]
    ys = [float(p["meas_mw"]) for p in points]
    n = len(xs)
    if n < 2:
        raise ValueError("Need at least 2 distinct operating points for regression")
    mx = sum(xs) / n
    my = sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    sxy = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    if sxx < 1e-9:
        raise ValueError("Operating points have zero DVFS variance")
    p_core = sxy / sxx
    p_base = my - p_core * mx

    preds = [p_base + p_core * x for x in xs]
    errs = [pred - y for pred, y in zip(preds, ys)]
    mae = sum(abs(e) for e in errs) / n
    rmse = math.sqrt(sum(e ** 2 for e in errs) / n)
    sst = sum((y - my) ** 2 for y in ys)
    sse = sum(e ** 2 for e in errs)
    r2 = 1.0 - (sse / sst) if sst > 1e-9 else 1.0
    max_rel_pct = max((abs(e) / y * 100.0) for e, y in zip(errs, ys) if y > 0)

    rows = []
    for p, x, pred, e in zip(points, xs, preds, errs):
        rows.append({
            **p,
            "dvfs_x": round(x, 4),
            "pred_mw": round(pred, 2),
            "err_mw": round(e, 2),
            "rel_err_pct": round(abs(e) / p["meas_mw"] * 100.0, 2) if p["meas_mw"] > 0 else 0.0,
        })
    return {
        "p_base_mw": round(p_base, 2),
        "p_core_mw": round(p_core, 2),
        "p_base_int": max(10, int(round(p_base))),
        "p_core_int": max(5, int(round(p_core))),
        "r2": round(r2, 5),
        "mae_mw": round(mae, 2),
        "rmse_mw": round(rmse, 2),
        "max_rel_err_pct": round(max_rel_pct, 2),
        "points": rows,
    }


def probe_board_operating_points() -> list[dict]:
    pts = []
    # 1. ECO idle (1 core @ 600 MHz)
    adb_json("lpos-ctl profile ECO")
    time.sleep(2.2)
    s = adb_json("lpos-ctl json")["a7"]
    pts.append({"label": "ECO_1C_600M_IDLE", "cores": s["cpu_online_cnt"], "freq_khz": s["cpu_freq_khz"],
                "vdd_uv": s["vdd_arm_uv"], "util_x10": s["cpu_util_x10"], "model_est_mw": s["power_mw_est"]})

    # 2. BALANCED idle (3 cores @ <=1200 MHz)
    adb_json("lpos-ctl profile BALANCED")
    time.sleep(2.2)
    s = adb_json("lpos-ctl json")["a7"]
    pts.append({"label": "BALANCED_3C_1200M_IDLE", "cores": s["cpu_online_cnt"], "freq_khz": s["cpu_freq_khz"],
                "vdd_uv": s["vdd_arm_uv"], "util_x10": s["cpu_util_x10"], "model_est_mw": s["power_mw_est"]})

    # 3. PERFORMANCE idle (3 cores @ 1608 MHz)
    adb_json("lpos-ctl profile PERFORMANCE")
    time.sleep(2.2)
    s = adb_json("lpos-ctl json")["a7"]
    pts.append({"label": "PERF_3C_1608M_IDLE", "cores": s["cpu_online_cnt"], "freq_khz": s["cpu_freq_khz"],
                "vdd_uv": s["vdd_arm_uv"], "util_x10": s["cpu_util_x10"], "model_est_mw": s["power_mw_est"]})

    # 4. PERFORMANCE 100% 3-core NEON+DDR burn
    proc = subprocess.Popen([ADB, "shell", "/userdata/lpos/bin/lpos_bench burn --threads 3 --sec 5 --ddr-mb 4"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(2.6)
    s = adb_json("lpos-ctl json")["a7"]
    pts.append({"label": "PERF_3C_1608M_BURN", "cores": s["cpu_online_cnt"], "freq_khz": s["cpu_freq_khz"],
                "vdd_uv": s["vdd_arm_uv"], "util_x10": s["cpu_util_x10"], "model_est_mw": s["power_mw_est"]})
    proc.wait(timeout=15)

    # Restore BALANCED
    adb_json("lpos-ctl profile BALANCED")
    return pts


def apply_calibration(p_base: int, p_core: int, persist_conf: bool = False):
    res = adb_json(f"lpos-ctl calibrate {p_base} {p_core}")
    print(f"[CALIBRATE] Live daemons updated: {json.dumps(res)}")
    if persist_conf and CONF_PATH.is_file():
        lines = CONF_PATH.read_text(encoding="utf-8").splitlines()
        out = []
        for ln in lines:
            if ln.strip().startswith("power_base_mw"):
                out.append(f"power_base_mw     = {p_base}")
            elif ln.strip().startswith("power_core_mw"):
                out.append(f"power_core_mw     = {p_core}")
            else:
                out.append(ln)
        CONF_PATH.write_text("\n".join(out) + "\n", encoding="utf-8")
        print(f"[CALIBRATE] Persisted to {CONF_PATH}")


def main():
    ap = argparse.ArgumentParser(description="RK3506 Board Power Model Calibration Tool")
    ap.add_argument("--probe-only", action="store_true", help="Probe 4 live operating points and emit CSV template")
    ap.add_argument("--csv", type=str, help="Fit OLS calibration from measured multimeter/INA226 CSV")
    ap.add_argument("--interactive", action="store_true", help="Interactive step-by-step multimeter capture")
    ap.add_argument("--apply", action="store_true", help="Push fitted (P_base, P_core) to live daemons")
    ap.add_argument("--persist", action="store_true", help="Also persist coefficients into linux/config/lpos.conf")
    args = ap.parse_args()

    DOCS_DIR.mkdir(parents=True, exist_ok=True)
    tmpl_csv = DOCS_DIR / "power_calibration_points.csv"

    if args.csv:
        points = []
        with open(args.csv, "r", encoding="utf-8-sig") as f:
            for row in csv.DictReader(f):
                points.append({
                    "label": row["label"],
                    "cores": int(row["cores"]),
                    "freq_khz": int(row["freq_khz"]),
                    "vdd_uv": int(row["vdd_uv"]),
                    "util_x10": int(row["util_x10"]),
                    "meas_mw": float(row["meas_mw"]),
                })
        fit = fit_ols(points)
        print(json.dumps(fit, indent=2, ensure_ascii=False))
        (DOCS_DIR / "power_calibration_report.json").write_text(
            json.dumps({"timestamp": datetime.now().isoformat(timespec="seconds"), "source": args.csv, **fit},
                       indent=2, ensure_ascii=False), encoding="utf-8")
        if args.apply:
            apply_calibration(fit["p_base_int"], fit["p_core_int"], persist_conf=args.persist)
        return

    if args.interactive:
        pts = []
        for label, cmd, burn in [
            ("ECO_1C_600M_IDLE", "lpos-ctl profile ECO", False),
            ("BALANCED_3C_1200M_IDLE", "lpos-ctl profile BALANCED", False),
            ("PERF_3C_1608M_IDLE", "lpos-ctl profile PERFORMANCE", False),
            ("PERF_3C_1608M_BURN", "lpos-ctl profile PERFORMANCE", True),
        ]:
            adb_json(cmd)
            proc = None
            if burn:
                proc = subprocess.Popen([ADB, "shell", "/userdata/lpos/bin/lpos_bench burn --threads 3 --sec 15 --ddr-mb 4"],
                                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(2.5)
            s = adb_json("lpos-ctl json")["a7"]
            print(f"\n[{label}] cores={s['cpu_online_cnt']} freq={s['cpu_freq_khz']}kHz vdd={s['vdd_arm_uv']}uV util={s['cpu_util_x10']/10:.1f}%")
            val = input("请输入万用表实测整板功率 (mW)，或输入 'V mA' (例如 5.05 92.4): ").strip().split()
            meas_mw = float(val[0]) * float(val[1]) if len(val) == 2 else float(val[0])
            if proc:
                subprocess.run([ADB, "shell", "killall -TERM lpos_bench 2>/dev/null || true"], capture_output=True)
                proc.wait(timeout=10)
            pts.append({"label": label, "cores": s["cpu_online_cnt"], "freq_khz": s["cpu_freq_khz"],
                        "vdd_uv": s["vdd_arm_uv"], "util_x10": s["cpu_util_x10"], "meas_mw": round(meas_mw, 2)})
        adb_json("lpos-ctl profile BALANCED")
        fit = fit_ols(pts)
        print("\n=== 最小二乘校准结果 ===")
        print(json.dumps(fit, indent=2, ensure_ascii=False))
        (DOCS_DIR / "power_calibration_report.json").write_text(
            json.dumps({"timestamp": datetime.now().isoformat(timespec="seconds"), "source": "interactive_multimeter", **fit},
                       indent=2, ensure_ascii=False), encoding="utf-8")
        if args.apply:
            apply_calibration(fit["p_base_int"], fit["p_core_int"], persist_conf=args.persist)
        return

    # Default / --probe-only: sample real 4 hardware points and emit CSV + self-consistency baseline report
    pts = probe_board_operating_points()
    with open(tmpl_csv, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=["label", "cores", "freq_khz", "vdd_uv", "util_x10", "meas_mw"])
        w.writeheader()
        for p in pts:
            w.writerow({
                "label": p["label"], "cores": p["cores"], "freq_khz": p["freq_khz"],
                "vdd_uv": p["vdd_uv"], "util_x10": p["util_x10"], "meas_mw": p["model_est_mw"],
            })
    fit = fit_ols([{**p, "meas_mw": p["model_est_mw"]} for p in pts])
    rep = {
        "timestamp": datetime.now().isoformat(timespec="seconds"),
        "mode": "probe_template_baseline",
        "note": "Replace meas_mw in docs/power_calibration_points.csv with real multimeter/INA226 readings and run --csv docs/power_calibration_points.csv --apply --persist",
        "csv_template": str(tmpl_csv),
        **fit,
    }
    (DOCS_DIR / "power_calibration_report.json").write_text(json.dumps(rep, indent=2, ensure_ascii=False), encoding="utf-8")
    print(json.dumps(rep, indent=2, ensure_ascii=False))


if __name__ == "__main__":
    main()
