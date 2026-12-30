#!/usr/bin/env python3
"""
rk3506-edge-lpos — PC Host Web Observability & Control Console Server
Zero external pip dependencies (Python 3.11 stdlib only).
Bridges browser SSE/REST UI <-> RK3506 board via ADB lpos-ctl JSON IPC.
"""
import argparse
import json
import mimetypes
import os
import queue
import subprocess
import sys
import threading
import time
from datetime import datetime
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path, PurePosixPath
from typing import Any
from urllib.parse import parse_qs, urlparse

HOST_DIR = Path(__file__).resolve().parent
if str(HOST_DIR) not in sys.path:
    sys.path.insert(0, str(HOST_DIR))
import perfetto_capture
import power_analysis

WEB_DIR = HOST_DIR / "web"
TRACE_OUT_DIR = HOST_DIR.parent / "docs" / "traces"
DEFAULT_ADB = r"E:\adb\adb.exe"

# Read-only lpos-ctl commands exposed through the generic host control proxy.
# These all exist on the board; any board-side failure is reported gracefully.
CTL_PROXY_ALLOWLIST = {
    "status": [],
    "json": [],
    "history": ["N"],
    "events": ["N"],
    "sleeps": ["N"],
    "m0-samples": ["N"],
    "tsdb": ["stats"],
    "audit": [],
    "diag": [],
    "batterystats": ["top", "N"],
    "devpm": ["list"],
    "job": ["list"],
    # v3.3.0 read-only diagnostic commands added to lpos-ctl
    "power": [],
    "wakeup": [],
    "idle": ["N"],
    "top": ["N"],
    # v3.3.0 snapshot-derived read-only views (served locally, no ADB write)
    "powercap": ["get"],
    "evidence": [],
    "guard": [],
    "observer": [],
    "wakeup-stats": [],
}

# Snapshot-derived proxies answered from the held snapshot (no ADB round-trip).
LOCAL_PROXY = {"powercap", "evidence", "guard", "observer"}
# CLI commands that emit structured JSON on stdout; the rest are plain text.
JSON_CMDS = {"json", "history", "events", "sleeps", "m0-samples", "tsdb", "audit",
             "diag", "batterystats", "job", "power", "wakeup"}
TEXT_CMDS = {"status", "idle", "top", "wakeup-stats"}


def _extract_json_object(text: str) -> dict[str, Any] | None:
    """Best-effort extract a single JSON object from a CLI chunk.

    Handles: whole pretty/multi-line JSON, brace/quote-aware substring from the
    first '{' to its matching '}', and the legacy single-line object fallback.
    Returns None when no parseable object is present.
    """
    if not text:
        return None
    s = text.strip()
    if not s:
        return None
    try:
        v = json.loads(s)
        return v if isinstance(v, dict) else None
    except Exception:
        pass
    start = s.find("{")
    if start < 0:
        return None
    depth = 0
    in_str = False
    esc = False
    for i in range(start, len(s)):
        ch = s[i]
        if in_str:
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == '"':
                in_str = False
        else:
            if ch == '"':
                in_str = True
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    try:
                        v = json.loads(s[start:i + 1])
                        return v if isinstance(v, dict) else None
                    except Exception:
                        return None
    return None


class BoardBridge:
    def __init__(self, adb_path: str, poll_interval_s: float = 1.2, offline: bool = False):
        self.adb = adb_path
        self.poll_interval_s = poll_interval_s
        self.offline = offline
        self.lock = threading.Lock()
        self.adb_lock = threading.Lock()
        self.stop_evt = threading.Event()
        self.subscribers: list[queue.Queue] = []
        # TTL cache for the kernel wakeup-source audit (refreshed by poller / on demand)
        self.audit_cache: dict = {}
        self.audit_ts: float = 0.0
        self.audit_ttl_s = 8.0

        self.board_online = False
        self.planned_sleep_until = 0.0
        self.last_http_ts = time.time()
        self.last_error = ""
        self.last_update_ts = 0.0
        self.snapshot = None
        self.history: list[dict] = []
        self.events: list[dict] = []
        self.m0_samples: list[dict] = []
        self.sleeps: list[dict] = []
        self.audit = {"user_wakelocks": [], "kernel_wakeup_sources": []}
        self.batterystats = {"procs": [], "wakelock_blame": []}
        self.jobs = {"jobs": []}
        self.diag = {"status": "OK", "alerts": [], "top_irqs": [], "top_wakeup_sources": []}
        self.blackbox = {"bundles": []}
        self.devpm = {"devices": [], "wakeup_matrix": {}}
        self.bench = {"running": False, "mode": "", "started_ts": 0.0, "result": None, "error": ""}
        self.perfetto = {
            "capture_id": 0,
            "running": False,
            "mode": "",
            "duration_s": 0,
            "started_ts": 0.0,
            "filename": "",
            "summary": None,
            "error": "",
        }
        self.perfetto_bytes: bytes | None = None
        self.perfetto_bytes_id: int = 0
        self.perfetto_next_id: int = 0
        self._tick = 0

    def _run_adb(self, cmd: str, timeout: float = 6.0):
        if self.offline:
            raise RuntimeError("OFFLINE_MODE: 离线模拟模式，不访问板端 ADB")
        with self.adb_lock:
            try:
                res = subprocess.run(
                    [self.adb, "shell", cmd],
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    timeout=timeout,
                )
            except FileNotFoundError as e:
                raise RuntimeError(f"adb 可执行文件不可用: {e}") from e
            except subprocess.TimeoutExpired:
                raise RuntimeError(f"adb shell 超时 ({timeout}s): {cmd[:60]}")
            return res.returncode, res.stdout.strip(), res.stderr.strip()

    def run_json_cmd(self, cmd: str, timeout: float = 8.0):
        rc, out, err = self._run_adb(cmd, timeout=timeout)
        # Parse structured JSON even when lpos-ctl exits non-zero on {"ok":false,...}
        for line in reversed(out.splitlines()):
            s = line.strip()
            if s.startswith("{"):
                try:
                    return json.loads(s)
                except Exception:
                    break
        if rc != 0:
            raise RuntimeError(err or out or f"adb exit {rc}")
        raise RuntimeError(f"Non-JSON response: {out[:200]}")

    def trigger_deep_sleep_async(self, arm_sec: int = 15):
        sec = max(3, min(300, int(arm_sec)))
        with self.lock:
            self.planned_sleep_until = time.time() + sec + 15.0
        with self.adb_lock:
            subprocess.Popen(
                [self.adb, "shell", f"lpos-ctl sleep {sec} >/tmp/lpos_web_sleep.json 2>&1 &"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        return {"ok": True, "triggered": True, "arm_sec": sec}

    def start_benchmark_async(self, mode: str, args_str: str = ""):
        with self.lock:
            if self.bench["running"]:
                return {"ok": False, "error": f"压测正在运行中 ({self.bench['mode']})"}
            self.bench = {"running": True, "mode": mode, "started_ts": round(time.time(), 2), "result": None, "error": ""}

        def _worker():
            cmd = f"/userdata/lpos/bin/lpos_bench {mode} {args_str}".strip()
            try:
                res = subprocess.run(
                    [self.adb, "shell", cmd],
                    capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=90,
                )
                parsed = None
                for line in reversed(res.stdout.splitlines()):
                    s = line.strip()
                    if s.startswith("{"):
                        parsed = json.loads(s)
                        break
                with self.lock:
                    self.bench["running"] = False
                    if parsed and parsed.get("ok"):
                        self.bench["result"] = parsed
                        self.bench["error"] = ""
                    elif parsed:
                        err_txt = parsed.get("hint") or parsed.get("error") or f"exit {res.returncode}"
                        self.bench["error"] = str(err_txt)[:300]
                    else:
                        self.bench["error"] = (res.stderr or res.stdout or f"exit {res.returncode}")[:300]
            except Exception as e:
                with self.lock:
                    self.bench["running"] = False
                    self.bench["error"] = str(e)
            self._broadcast(self.get_state_envelope())

        threading.Thread(target=_worker, name=f"bench-{mode}", daemon=True).start()
        self._broadcast(self.get_state_envelope())
        return {"ok": True, "started": True, "mode": mode}

    def stop_benchmark(self):
        try:
            rc, out, err = self._run_adb(
                "killall -TERM lpos_bench 2>/dev/null || true; "
                "for i in 1 2 3 4 5 6 7 8 9 10; do "
                "  pidof lpos_bench >/dev/null 2>&1 || break; "
                "  sleep 0.3; "
                "  [ $i -eq 10 ] && killall -KILL lpos_bench 2>/dev/null || true; "
                "done; "
                "sleep 0.2; "
                "if pidof lpos_bench >/dev/null 2>&1; then echo STILL_RUNNING; exit 1; fi; "
                "lpos-ctl bench end >/dev/null 2>&1 || true; "
                "echo STOPPED",
                timeout=10.0,
            )
            if rc != 0 or "STOPPED" not in out:
                return {"ok": False, "stopped": False, "error": (err or out or f"exit {rc}")[:200]}
            return {"ok": True, "stopped": True}
        except Exception as e:
            return {"ok": False, "stopped": False, "error": str(e)[:200]}

    def start_perfetto_capture_async(self, mode: str = "full", duration_s: int = 10):
        m = "power" if str(mode).lower() == "power" else "full"
        dur = max(3, min(30, int(duration_s))) if m == "full" else max(5, min(120, int(duration_s)))
        with self.lock:
            if self.perfetto["running"]:
                return {"ok": False, "error": f"Perfetto 正在录制中 ({self.perfetto['mode']} {self.perfetto['duration_s']}s)"}
            self.perfetto_next_id += 1
            cid = self.perfetto_next_id
            # Invalidate prior capture bytes immediately so a failed run NEVER serves stale data!
            self.perfetto_bytes = None
            self.perfetto_bytes_id = 0
            self.perfetto = {
                "capture_id": cid,
                "running": True,
                "mode": m,
                "duration_s": dur,
                "started_ts": round(time.time(), 2),
                "filename": "",
                "summary": None,
                "error": "",
            }

        def _worker():
            fname = f"rk3506_{m}_{dur}s_{datetime.now().strftime('%Y%m%d_%H%M%S')}.perfetto-trace"
            out_path = TRACE_OUT_DIR / fname
            try:
                raw, summary = perfetto_capture.capture_live_perfetto(
                    adb_path=self.adb, mode=m, duration_s=dur, out_path=out_path
                )
                with self.lock:
                    if self.perfetto.get("capture_id") == cid:
                        self.perfetto_bytes = raw
                        self.perfetto_bytes_id = cid
                        self.perfetto["running"] = False
                        self.perfetto["filename"] = fname
                        self.perfetto["summary"] = summary
                        self.perfetto["error"] = ""
            except Exception as e:
                with self.lock:
                    if self.perfetto.get("capture_id") == cid:
                        self.perfetto_bytes = None
                        self.perfetto_bytes_id = 0
                        self.perfetto["running"] = False
                        self.perfetto["filename"] = ""
                        self.perfetto["summary"] = None
                        self.perfetto["error"] = str(e)[:300]
            self._broadcast(self.get_state_envelope())

        threading.Thread(target=_worker, name=f"perfetto-{m}-{cid}", daemon=True).start()
        self._broadcast(self.get_state_envelope())
        return {"ok": True, "started": True, "capture_id": cid, "mode": m, "duration_s": dur}

    def get_perfetto_binary(self) -> tuple[bytes, str]:
        with self.lock:
            cid = int(self.perfetto.get("capture_id", 0))
            if self.perfetto.get("running"):
                raise RuntimeError("CAPTURE_IN_PROGRESS")
            if cid > 0 and (self.perfetto.get("error") or self.perfetto_bytes is None or self.perfetto_bytes_id != cid):
                raise RuntimeError(self.perfetto.get("error") or "CAPTURE_FAILED_NO_ARTIFACT")
            if self.perfetto_bytes is not None and self.perfetto_bytes_id == cid and cid > 0:
                return self.perfetto_bytes, (self.perfetto.get("filename") or "rk3506_lpos.perfetto-trace")
            hist = list(self.history)
            evts = list(self.events)
            slps = list(self.sleeps)
            m0s = list(self.m0_samples)
        raw, _ = perfetto_capture.build_perfetto_protobuf(
            history_points=hist, events=evts, sleeps=slps, m0_samples=m0s
        )
        return raw, f"rk3506_telemetry_{datetime.now().strftime('%H%M%S')}.perfetto-trace"

    def subscribe(self) -> queue.Queue:
        q: queue.Queue = queue.Queue(maxsize=16)
        with self.lock:
            self.subscribers.append(q)
            self.last_http_ts = time.time()
        return q

    def touch_client(self):
        with self.lock:
            self.last_http_ts = time.time()

    def _fetch_secondary_batched(self):
        """Fetch all secondary tables in ONE single adb shell call (~9x fewer forks/wakeups!)."""
        sep = "===LPOS_SEC==="
        cmd = (
            f"lpos-ctl events 24; echo '{sep}M0'; "
            f"lpos-ctl m0-samples 24; echo '{sep}SL'; "
            f"lpos-ctl sleeps 12; echo '{sep}AU'; "
            f"lpos-ctl audit; echo '{sep}BS'; "
            f"lpos-ctl batterystats top 10; echo '{sep}JB'; "
            f"lpos-ctl job list; echo '{sep}DG'; "
            f"lpos-ctl diag; echo '{sep}BB'; "
            f"lpos-ctl blackbox list; echo '{sep}DP'; "
            f"lpos-ctl devpm list"
        )
        rc, out, _ = self._run_adb(cmd, timeout=8.0)
        if rc != 0 or not out:
            return
        chunks = out.split(sep)
        mapping = {
            "":   ("events", "events"),
            "M0": ("m0_samples", "samples"),
            "SL": ("sleeps", "cycles"),
            "AU": ("audit", None),
            "BS": ("batterystats", None),
            "JB": ("jobs", None),
            "DG": ("diag", None),
            "BB": ("blackbox", None),
            "DP": ("devpm", None),
        }
        for idx, raw in enumerate(chunks):
            tag = ""
            body = raw
            if idx > 0:
                nl = raw.find("\n")
                if nl < 0:
                    continue
                tag = raw[:nl].strip()
                body = raw[nl + 1:]
            if tag not in mapping:
                continue
            attr, list_key = mapping[tag]
            parsed = _extract_json_object(body)
            if parsed is None:
                # Legacy fallback: last single-line object (old single-line CLI).
                for line in reversed(body.splitlines()):
                    s = line.strip()
                    if s.startswith("{"):
                        try:
                            parsed = json.loads(s)
                        except Exception:
                            parsed = None
                        break
            if not parsed or not isinstance(parsed, dict) or not parsed.get("ok"):
                continue
            with self.lock:
                if list_key is not None:
                    if isinstance(parsed.get(list_key), list):
                        setattr(self, attr, parsed[list_key])
                else:
                    setattr(self, attr, parsed)
                if attr == "audit":
                    self.audit_cache = parsed
                    self.audit_ts = time.time()

    def unsubscribe(self, q: queue.Queue):
        with self.lock:
            if q in self.subscribers:
                self.subscribers.remove(q)

    def _broadcast(self, payload: dict):
        msg = f"data: {json.dumps(payload, separators=(',', ':'))}\n\n"
        with self.lock:
            dead = []
            for q in self.subscribers:
                try:
                    q.put_nowait(msg)
                except queue.Full:
                    try:
                        q.get_nowait()
                        q.put_nowait(msg)
                    except queue.Empty:
                        dead.append(q)
            for q in dead:
                self.subscribers.remove(q)

    def _offline_snapshot(self, tick: int) -> dict:
        """Synthetic telemetry for offline/self-test mode (no board interaction)."""
        import math
        t = tick * 1200
        util = 12 + int(10 * (math.sin(tick / 6.0) + 1))
        pw = 180 + int(60 * (math.sin(tick / 5.0) + 1))
        freq = 600000 + int(600000 * (util / 100.0))
        return {
            "ok": True,
            "version": "3.3.0-host",
            "boot_ms": t,
            "a7": {
                "cpu_freq_khz": freq, "cpu_min_khz": 600000, "cpu_max_khz": 1200000,
                "governor": "schedutil", "cpu_online_mask": 7, "cpu_online_cnt": 3,
                "cpu_util_x10": util, "vdd_arm_uv": 898860, "temp_mc": 38000 + tick,
                "irq_rate": 90, "clk_enabled": 82, "power_mw_est": pw,
                "suspend_success": 12, "suspend_fail": 0, "mem_total_kb": 109092,
                "mem_avail_kb": 83384,
                "saradc_mv": [1791, 1793, 712, 696, 0, 0, 0, 0],
                "saradc_raw": [1019, 1020, 405, 396, 0, 0, 0, 0],
            },
            "sched": {"sched_debug_ok": True, "energy_model_ok": True, "uclamp_ok": True,
                      "cpus": [{"id": i, "util_avg": util, "runnable_avg": 1, "load_avg": 1,
                                "util_est": 0, "nr_running": 0, "avg_wait_us": 5} for i in range(3)],
                      "em": []},
            "power": {"state": "ACTIVE", "profile": "BALANCED", "custom_gov": "",
                      "bench_active": False, "bench_mode": "", "active_wakelocks": 0,
                      "wakelock_reclaims": 0, "thermal_trips": 0, "thermal_throttled": False,
                      "sleep_cycles": 0, "doze": {}, "jobs": {},
                      "m0": {"online": True, "ticks_s": tick, "temp_mc": 38800, "temp_raw": 526,
                             "wake_pulses": 14, "ring_count": 48, "flags": 184, "rtt_us": 674,
                             "timer_irqs": 9467, "alert_count": 2, "crc_errors": 0}},
            "tsdb": {"active_dir": "/mnt/sdcard/lpos/tsdb", "segment_count": 8,
                     "total_records": 40234, "repairs_count": 0},
        }

    def _poll_loop(self):
        if not self.offline:
            try:
                subprocess.run([self.adb, "start-server"], capture_output=True, timeout=12.0)
            except Exception:
                pass
        while not self.stop_evt.is_set():
            # Pause ADB polling while Perfetto is recording (zero observer-effect wakeups!)
            with self.lock:
                pf_busy = self.perfetto["running"]
                has_viewers = (len(self.subscribers) > 0) or ((time.time() - self.last_http_ts) < 20.0)
                last_snap = self.snapshot
            if pf_busy:
                self.stop_evt.wait(0.8)
                continue
            if not has_viewers and last_snap is not None:
                self.stop_evt.wait(1.5)
                continue

            if self.offline:
                # Offline simulation: evolve synthetic telemetry, no ADB traffic.
                self._tick += 1
                snap = self._offline_snapshot(self._tick)
                now = time.time()
                a7 = snap.get("a7", {})
                pw = snap.get("power", {})
                pt = {
                    "t": snap.get("boot_ms", int(now * 1000)),
                    "freq": a7.get("cpu_freq_khz", 0),
                    "uv": a7.get("vdd_arm_uv", 0),
                    "temp": a7.get("temp_mc", 0),
                    "m0_temp": snap.get("power", {}).get("m0", {}).get("temp_mc", 0),
                    "cores": a7.get("cpu_online_mask", 1),
                    "util": a7.get("cpu_util_x10", 0),
                    "irq": a7.get("irq_rate", 0),
                    "pw": a7.get("power_mw_est", 0),
                    "st": pw.get("state_id", 0),
                    "pr": pw.get("profile_id", 1),
                    "wl": pw.get("active_wakelocks", 0),
                    "adc": a7.get("saradc_mv", [0, 0, 0, 0])[:4],
                }
                with self.lock:
                    self.board_online = True
                    self.last_error = ""
                    self.last_update_ts = now
                    self.snapshot = snap
                    if not self.history or self.history[-1].get("t") != pt["t"]:
                        self.history.append(pt)
                        if len(self.history) > 300:
                            self.history = self.history[-300:]
                self._broadcast(self.get_state_envelope())
                self.stop_evt.wait(self.poll_interval_s)
                continue

            wait_s = self.poll_interval_s
            try:
                snap = self.run_json_cmd("lpos-ctl json", timeout=8.0)
                now = time.time()
                self._tick += 1

                a7 = snap.get("a7", {})
                pw = snap.get("power", {})
                m0 = pw.get("m0", {})
                cur_state = pw.get("state", "")
                cur_prof = pw.get("profile", "")
                if cur_state in ("ECO", "IDLE_PENDING"):
                    wait_s = max(self.poll_interval_s, 3.0)
                pt = {
                    "t": snap.get("boot_ms", int(now * 1000)),
                    "freq": a7.get("cpu_freq_khz", 0),
                    "uv": a7.get("vdd_arm_uv", 0),
                    "temp": a7.get("temp_mc", 0),
                    "m0_temp": m0.get("temp_mc", 0),
                    "cores": a7.get("cpu_online_mask", 1),
                    "util": a7.get("cpu_util_x10", 0),
                    "irq": a7.get("irq_rate", 0),
                    "pw": a7.get("power_mw_est", 0),
                    "st": pw.get("state_id", 0),
                    "pr": pw.get("profile_id", 1),
                    "wl": pw.get("active_wakelocks", 0),
                    "adc": a7.get("saradc_mv", [0, 0, 0, 0])[:4],
                }

                with self.lock:
                    self.board_online = True
                    self.planned_sleep_until = 0.0
                    self.last_error = ""
                    self.last_update_ts = now
                    self.snapshot = snap
                    if not self.history or self.history[-1].get("t") != pt["t"]:
                        self.history.append(pt)
                        if len(self.history) > 300:
                            self.history = self.history[-300:]

                # Seed initial board history once
                if self._tick == 1 or len(self.history) <= 1:
                    try:
                        h = self.run_json_cmd("lpos-ctl history 120", timeout=4.5)
                        if h.get("ok") and isinstance(h.get("points"), list):
                            with self.lock:
                                self.history = h["points"][-300:]
                    except Exception:
                        pass

                # Refresh all secondary tables in ONE batched adb shell call every 4 ticks
                if self._tick == 1 or (self._tick % 4 == 1):
                    try:
                        self._fetch_secondary_batched()
                    except Exception:
                        pass

                # If AUTO_DOZE is in IDLE_PENDING, anticipate automatic deep sleep cleanly
                if cur_prof == "AUTO_DOZE" and cur_state == "IDLE_PENDING":
                    with self.lock:
                        self.planned_sleep_until = max(self.planned_sleep_until, time.time() + 25.0)

                self._broadcast(self.get_state_envelope())
            except Exception as e:
                with self.lock:
                    self.board_online = False
                    self.last_error = str(e)
                self._broadcast(self.get_state_envelope())

            self.stop_evt.wait(wait_s)

    def start(self):
        t = threading.Thread(target=self._poll_loop, name="adb-poller", daemon=True)
        t.start()

    def stop(self):
        self.stop_evt.set()

    def get_state_envelope(self) -> dict:
        with self.lock:
            in_planned_sleep = (not self.board_online) and (time.time() < self.planned_sleep_until)
            return {
                "board_online": self.board_online,
                "planned_sleep": in_planned_sleep,
                "last_error": self.last_error,
                "host_ts": round(time.time(), 3),
                "last_update_ts": round(self.last_update_ts, 3),
                "snapshot": self.snapshot,
                "events": self.events[-24:],
                "m0_samples": self.m0_samples[-24:],
                "sleeps": self.sleeps[-12:],
                "audit": self.audit,
                "batterystats": self.batterystats,
                "jobs": self.jobs,
                "diag": self.diag,
                "blackbox": self.blackbox,
                "devpm": self.devpm,
                "bench": self.bench,
                "perfetto": dict(self.perfetto),
            }

    def get_analysis(self) -> dict[str, Any]:
        """Host-side low-power analysis computed from current buffered telemetry."""
        with self.lock:
            hist = list(self.history)
            slps = list(self.sleeps)
            bs = dict(self.batterystats)
            diag = dict(self.diag)
            snap = self.snapshot
        return power_analysis.analyze_telemetry(hist, slps, bs, diag, snap)

    def _local_snapshot_view(self, cmd: str) -> dict[str, Any]:
        """Serve a snapshot-derived read-only proxy without any ADB round-trip."""
        with self.lock:
            snap = self.snapshot if isinstance(self.snapshot, dict) else {}
        if cmd == "evidence":
            return {"ok": True, "evidence": snap.get("evidence", {})}
        if cmd == "guard":
            return {"ok": True, "guard": snap.get("guard", {})}
        if cmd == "observer":
            return {"ok": True, "observer": snap.get("observer", {})}
        if cmd == "powercap":
            p = snap.get("power", {}) if isinstance(snap.get("power"), dict) else {}
            return {
                "ok": True,
                "power_cap_max_khz": p.get("power_cap_max_khz", 0),
                "thermal_warm": bool(p.get("thermal_warm", False)),
                "poll_period_ms": p.get("poll_period_ms", 0),
            }
        return {"ok": False, "error": f"未知本地只读视图: {cmd}"}

    def run_ctl_proxy(self, cmd: str, args: list[str]) -> dict[str, Any]:
        """Whitelisted read-only lpos-ctl proxy; board failures are reported gracefully."""
        if cmd not in CTL_PROXY_ALLOWLIST:
            return {"ok": False, "error": f"不支持的只读命令: {cmd}"}
        if cmd in LOCAL_PROXY:
            return self._local_snapshot_view(cmd)

        allowed = CTL_PROXY_ALLOWLIST[cmd]
        argv: list[str] = [cmd]
        for i, raw in enumerate(args[:3]):
            token = str(raw).strip()
            if i < len(allowed) and allowed[i] == "N":
                try:
                    token = str(max(1, min(300, int(token) if token.isdigit() else 30)))
                except ValueError:
                    token = "30"
            elif not token.replace("-", "").replace("_", "").isalnum():
                return {"ok": False, "error": f"非法参数: {raw}"}
            argv.append(token)
        if cmd in JSON_CMDS and not any(a == "--json" for a in argv):
            argv.append("--json")
        cmd_line = "lpos-ctl " + " ".join(argv)

        if cmd in TEXT_CMDS:
            try:
                _, out, _ = self._run_adb(cmd_line, timeout=6.0)
                return {"ok": bool(out), "text": out}
            except Exception as e:
                return {"ok": False, "error": str(e)}
        try:
            return self.run_json_cmd(cmd_line, timeout=6.0)
        except Exception as e:
            return {"ok": False, "error": str(e)}

    def export_perfetto_json(self) -> dict:
        """Convert buffered telemetry + WAL events + sleep cycles to Perfetto Trace Event JSON."""
        trace_events = []
        with self.lock:
            hist = list(self.history)
            evts = list(self.events)
            slps = list(self.sleeps)
            bs = dict(self.batterystats)
            diag = dict(self.diag)
            snap = self.snapshot

        for pt in hist:
            ts_us = int(pt.get("t", 0)) * 1000
            trace_events.append({"name": "CPU_Freq_MHz", "ph": "C", "ts": ts_us, "pid": 1, "args": {"MHz": round(pt.get("freq", 0) / 1000.0, 1)}})
            trace_events.append({"name": "VDD_ARM_mV", "ph": "C", "ts": ts_us, "pid": 1, "args": {"mV": round(pt.get("uv", 0) / 1000.0, 1)}})
            trace_events.append({"name": "Est_Power_mW", "ph": "C", "ts": ts_us, "pid": 1, "args": {"mW": pt.get("pw", 0)}})
            trace_events.append({"name": "Temp_C", "ph": "C", "ts": ts_us, "pid": 2, "args": {"A7_C": round(pt.get("temp", 0) / 1000.0, 2), "M0_SRAM_C": round(pt.get("m0_temp", 0) / 1000.0, 2)}})

        for ev in evts:
            ts_us = int(ev.get("boot_ms", 0)) * 1000
            trace_events.append({"name": f"{ev.get('tag','EVT')}: {ev.get('detail','')}", "ph": "i", "s": "g", "ts": ts_us, "pid": 3, "tid": 1})

        for sc in slps:
            end_us = int(sc.get("boot_ms", 0)) * 1000
            dur_us = int(sc.get("duration_ms", 0)) * 1000
            start_us = max(0, end_us - dur_us)
            trace_events.append({
                "name": f"OPTEE_ARMOFF_DDRPD_#{sc.get('seq', 0)}",
                "cat": "power",
                "ph": "X",
                "ts": start_us,
                "dur": dur_us,
                "pid": 1,
                "tid": 1,
                "args": sc,
            })

        # Append-only: state/profile instant markers from the buffered telemetry ring.
        prev_state = None
        for pt in hist:
            st = pt.get("st")
            pr = pt.get("pr")
            if st is not None and st != prev_state:
                trace_events.append({
                    "name": "Power_State", "ph": "i", "s": "g",
                    "ts": int(pt.get("t", 0)) * 1000, "pid": 3, "tid": 2,
                    "args": {"state_id": st, "profile_id": pr},
                })
                prev_state = st

        analysis = power_analysis.analyze_telemetry(hist, slps, bs, diag, snap)
        return {
            "traceEvents": trace_events,
            "displayTimeUnit": "ms",
            "metadata": {
                "project": "rk3506-edge-lpos",
                "exported_at": datetime.now().isoformat(timespec="seconds"),
                "host_analysis": analysis,
            },
        }


def make_handler(bridge: BoardBridge):
    class ConsoleHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass  # keep console clean

        def _send_json(self, obj, status=HTTPStatus.OK):
            body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def _read_json_body(self) -> dict:
            try:
                clen = int(self.headers.get("Content-Length", "0") or 0)
            except ValueError:
                clen = 0
            if clen <= 0:
                return {}
            raw = self.rfile.read(min(clen, 16384))
            return json.loads(raw.decode("utf-8", errors="replace"))

        def do_GET(self):
            bridge.touch_client()
            path = urlparse(self.path).path

            if path == "/api/snapshot":
                return self._send_json(bridge.get_state_envelope())

            if path == "/api/history":
                with bridge.lock:
                    pts = list(bridge.history)
                return self._send_json({"ok": True, "count": len(pts), "points": pts})

            if path == "/api/events":
                with bridge.lock:
                    return self._send_json({"ok": True, "events": list(bridge.events)})

            if path == "/api/m0_samples":
                with bridge.lock:
                    return self._send_json({"ok": True, "samples": list(bridge.m0_samples)})

            if path == "/api/sleeps":
                with bridge.lock:
                    return self._send_json({"ok": True, "cycles": list(bridge.sleeps)})

            if path == "/api/bench":
                with bridge.lock:
                    return self._send_json({"ok": True, "bench": dict(bridge.bench)})

            if path == "/api/audit":
                qs = parse_qs(urlparse(self.path).query)
                refresh = qs.get("refresh", ["0"])[0] == "1"
                now = time.time()
                with bridge.lock:
                    fresh = bool(bridge.audit_cache) and (now - bridge.audit_ts < bridge.audit_ttl_s)
                    cached = dict(bridge.audit_cache)
                if fresh and not refresh:
                    return self._send_json(cached)
                try:
                    aud = bridge.run_json_cmd("lpos-ctl audit", timeout=4.0)
                    with bridge.lock:
                        bridge.audit = aud
                        bridge.audit_cache = aud
                        bridge.audit_ts = now
                    return self._send_json(aud)
                except Exception as e:
                    if cached:
                        return self._send_json(cached)
                    return self._send_json({"ok": False, "error": str(e)}, HTTPStatus.SERVICE_UNAVAILABLE)

            if path == "/api/analysis":
                return self._send_json({"ok": True, "analysis": bridge.get_analysis()})

            if path == "/api/report":
                qs = parse_qs(urlparse(self.path).query)
                fmt = qs.get("format", ["json"])[0].lower()
                analysis = bridge.get_analysis()
                snapshot = None
                with bridge.lock:
                    snapshot = bridge.snapshot
                if fmt == "csv":
                    payload = power_analysis.report_csv(analysis).encode("utf-8")
                    self.send_response(HTTPStatus.OK)
                    self.send_header("Content-Type", "text/csv; charset=utf-8")
                    self.send_header("Content-Disposition", 'attachment; filename="lpos_power_report.csv"')
                    self.send_header("Content-Length", str(len(payload)))
                    self.send_header("Cache-Control", "no-store")
                    self.end_headers()
                    self.wfile.write(payload)
                    return
                payload = json.dumps(
                    power_analysis.report_json(analysis, snapshot), ensure_ascii=False, indent=2
                ).encode("utf-8")
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Disposition", 'attachment; filename="lpos_power_report.json"')
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(payload)
                return

            if path == "/api/ctl":
                qs = parse_qs(urlparse(self.path).query)
                qcmd = qs.get("cmd", [""])[0].strip()
                qargs = qs.get("arg", [])
                return self._send_json(bridge.run_ctl_proxy(qcmd, qargs))

            if path == "/api/batterystats":
                with bridge.lock:
                    return self._send_json(dict(bridge.batterystats))

            if path == "/api/jobs":
                with bridge.lock:
                    return self._send_json(dict(bridge.jobs))

            if path == "/api/diag":
                with bridge.lock:
                    return self._send_json(dict(bridge.diag))

            if path == "/api/blackbox":
                with bridge.lock:
                    return self._send_json(dict(bridge.blackbox))

            if path == "/api/devpm":
                with bridge.lock:
                    return self._send_json(dict(bridge.devpm))

            if path == "/api/blackbox/show":
                try:
                    qs = parse_qs(urlparse(self.path).query)
                    bid = int(qs.get("id", ["0"])[0])
                    return self._send_json(bridge.run_json_cmd(f"lpos-ctl blackbox show {bid}", timeout=6.0))
                except Exception as e:
                    return self._send_json({"ok": False, "error": str(e)}, HTTPStatus.SERVICE_UNAVAILABLE)

            if path == "/api/perfetto/status":
                with bridge.lock:
                    return self._send_json({"ok": True, "perfetto": dict(bridge.perfetto)})

            if path == "/api/perfetto/download":
                try:
                    payload, fname = bridge.get_perfetto_binary()
                except RuntimeError as e:
                    return self._send_json({"ok": False, "error": str(e)}, HTTPStatus.CONFLICT)
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Disposition", f'attachment; filename="{fname}"')
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(payload)
                return

            if path == "/api/export/perfetto":
                qs = parse_qs(urlparse(self.path).query)
                if qs.get("format", [""])[0] == "json":
                    payload = json.dumps(bridge.export_perfetto_json(), indent=2).encode("utf-8")
                    self.send_response(HTTPStatus.OK)
                    self.send_header("Content-Type", "application/json; charset=utf-8")
                    self.send_header("Content-Disposition", 'attachment; filename="rk3506_lpos_perfetto.json"')
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    self.wfile.write(payload)
                    return
                try:
                    payload, fname = bridge.get_perfetto_binary()
                except RuntimeError as e:
                    return self._send_json({"ok": False, "error": str(e)}, HTTPStatus.CONFLICT)
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Disposition", f'attachment; filename="{fname}"')
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(payload)
                return

            if path == "/api/stream":
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                q = bridge.subscribe()
                try:
                    init_msg = f"data: {json.dumps(bridge.get_state_envelope(), separators=(',', ':'))}\n\n"
                    self.wfile.write(init_msg.encode("utf-8"))
                    self.wfile.flush()
                    while not bridge.stop_evt.is_set():
                        try:
                            msg = q.get(timeout=10.0)
                            self.wfile.write(msg.encode("utf-8"))
                            self.wfile.flush()
                        except queue.Empty:
                            self.wfile.write(b": keepalive\n\n")
                            self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass
                finally:
                    bridge.unsubscribe(q)
                return

            # Static files from host/web/ (reject traversal, backslashes, and escapes)
            from urllib.parse import unquote
            rel = "index.html" if path in ("/", "") else unquote(path).lstrip("/")
            rel_pos = PurePosixPath(rel)
            fpath = (WEB_DIR / rel_pos).resolve()
            web_root = WEB_DIR.resolve()
            if ".." in rel or "\\" in rel or rel_pos.is_absolute():
                self.send_error(HTTPStatus.NOT_FOUND)
                return
            try:
                if os.path.commonpath([str(web_root), str(fpath)]) != str(web_root):
                    self.send_error(HTTPStatus.NOT_FOUND)
                    return
            except ValueError:
                self.send_error(HTTPStatus.NOT_FOUND)
                return
            if not fpath.is_file():
                self.send_error(HTTPStatus.NOT_FOUND)
                return
            data = fpath.read_bytes()
            ctype, _ = mimetypes.guess_type(str(fpath))
            self.send_response(HTTPStatus.OK)
            self.send_header("Content-Type", f"{ctype or 'application/octet-stream'}; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0")
            self.end_headers()
            self.wfile.write(data)

        def do_POST(self):
            bridge.touch_client()
            path = urlparse(self.path).path
            try:
                body = self._read_json_body()
                if path == "/api/profile":
                    prof = str(body.get("profile", "BALANCED")).upper()
                    if prof not in {"PERFORMANCE", "BALANCED", "ECO", "AUTO_DOZE"}:
                        return self._send_json({"ok": False, "error": "invalid profile"}, HTTPStatus.BAD_REQUEST)
                    return self._send_json(bridge.run_json_cmd(f"lpos-ctl profile {prof}"))

                if path == "/api/gov":
                    gov = str(body.get("governor", "schedutil")).lower()
                    if gov not in {"schedutil", "ondemand", "conservative", "performance", "powersave"}:
                        return self._send_json({"ok": False, "error": "invalid governor"}, HTTPStatus.BAD_REQUEST)
                    return self._send_json(bridge.run_json_cmd(f"lpos-ctl gov {gov}"))

                if path == "/api/bench":
                    act = str(body.get("action", "start")).lower()
                    if act == "stop":
                        return self._send_json(bridge.stop_benchmark())
                    mode = str(body.get("mode", "burn")).lower()
                    if mode == "burn":
                        sec = max(3, min(30, int(body.get("sec", 12))))
                        thr = max(1, min(3, int(body.get("threads", 3))))
                        return self._send_json(bridge.start_benchmark_async("burn", f"--threads {thr} --sec {sec} --ddr-mb 8"))
                    if mode == "pelt":
                        return self._send_json(bridge.start_benchmark_async("pelt", "--compare"))
                    if mode == "cfs":
                        sec = max(4, min(20, int(body.get("sec", 8))))
                        return self._send_json(bridge.start_benchmark_async("cfs", f"--sec {sec}"))
                    if mode == "uclamp":
                        return self._send_json(bridge.start_benchmark_async("uclamp", ""))
                    if mode == "race":
                        return self._send_json(bridge.start_benchmark_async("race", ""))
                    return self._send_json({"ok": False, "error": "unknown bench mode"}, HTTPStatus.BAD_REQUEST)

                if path == "/api/wakelock":
                    act = str(body.get("action", "list")).lower()
                    name = "".join(c for c in str(body.get("name", "web_lock")) if c.isalnum() or c in "_-.")[:32]
                    tmo = max(0, int(body.get("timeout_ms", 0)))
                    if act == "acquire":
                        return self._send_json(bridge.run_json_cmd(f"lpos-ctl wakelock acquire {name} {tmo}"))
                    if act == "release":
                        return self._send_json(bridge.run_json_cmd(f"lpos-ctl wakelock release {name}"))
                    return self._send_json(bridge.run_json_cmd("lpos-ctl wakelock list"))

                if path == "/api/m0":
                    cmd = str(body.get("cmd", "ping")).lower()
                    if cmd in {"ping", "stats", "pulse", "batch", "rst", "shmem"}:
                        return self._send_json(bridge.run_json_cmd(f"lpos-ctl m0 {cmd}"))
                    if cmd == "cfg":
                        per = max(1, min(3600, int(body.get("sample_period_s", 2))))
                        hi = max(20000, min(115000, int(body.get("temp_hi_mc", 65000))))
                        return self._send_json(bridge.run_json_cmd(f"lpos-ctl m0 cfg {per} {hi}"))
                    if cmd == "simalert":
                        mc = max(20000, min(120000, int(body.get("fake_mc", 83500))))
                        return self._send_json(bridge.run_json_cmd(f"lpos-ctl m0 simalert {mc}"))
                    return self._send_json({"ok": False, "error": "unknown m0 cmd"}, HTTPStatus.BAD_REQUEST)

                if path == "/api/fault":
                    ftype = str(body.get("type", "")).lower()
                    if ftype == "leak":
                        name = "".join(c for c in str(body.get("name", "web_fault_leak")) if c.isalnum() or c in "_-.")[:32]
                        return self._send_json(bridge.run_json_cmd(f"lpos-ctl fault leak {name}"))
                    if ftype == "thermal":
                        mc = max(20000, min(120000, int(body.get("temp_mc", 78000))))
                        return self._send_json(bridge.run_json_cmd(f"lpos-ctl fault thermal {mc}"))
                    if ftype == "m0alert":
                        mc = max(20000, min(120000, int(body.get("temp_mc", 84500))))
                        return self._send_json(bridge.run_json_cmd(f"lpos-ctl fault m0alert {mc}"))
                    if ftype == "clear":
                        return self._send_json(bridge.run_json_cmd("lpos-ctl fault clear"))
                    return self._send_json({"ok": False, "error": "unknown fault"}, HTTPStatus.BAD_REQUEST)

                if path == "/api/sleep":
                    arm_sec = int(body.get("arm_sec", 10))
                    return self._send_json(bridge.trigger_deep_sleep_async(arm_sec))

                if path == "/api/batterystats":
                    act = str(body.get("action", "reset")).lower()
                    if act == "reset":
                        return self._send_json(bridge.run_json_cmd("lpos-ctl batterystats reset"))
                    return self._send_json({"ok": False, "error": "unknown batterystats action"}, HTTPStatus.BAD_REQUEST)

                if path == "/api/job":
                    act = str(body.get("action", "list")).lower()
                    if act == "preset":
                        bridge.run_json_cmd("lpos-ctl job add sensor 30 10 m0_sync")
                        bridge.run_json_cmd("lpos-ctl job add storage 60 20 tsdb_flush")
                        res = bridge.run_json_cmd("lpos-ctl job add report 90 30 sys_audit")
                        with bridge.lock:
                            bridge.jobs = res
                        return self._send_json(res)
                    if act == "add":
                        name = "".join(c for c in str(body.get("name", "job1")) if c.isalnum() or c in "_-")[:24]
                        iv = max(5, min(86400, int(body.get("interval_s", 30))))
                        flx = max(0, min(iv, int(body.get("flex_s", iv // 3))))
                        jact = "".join(c for c in str(body.get("job_action", "sys_audit")) if c.isalnum() or c in "_-")[:24]
                        res = bridge.run_json_cmd(f"lpos-ctl job add {name} {iv} {flx} {jact}")
                        with bridge.lock:
                            bridge.jobs = res
                        return self._send_json(res)
                    if act == "del":
                        name = "".join(c for c in str(body.get("name", "")) if c.isalnum() or c in "_-")[:24]
                        res = bridge.run_json_cmd(f"lpos-ctl job del {name}")
                        with bridge.lock:
                            bridge.jobs = res
                        return self._send_json(res)
                    if act == "run":
                        res = bridge.run_json_cmd("lpos-ctl job run")
                        return self._send_json(res)
                    if act == "reset":
                        res = bridge.run_json_cmd("lpos-ctl job reset")
                        with bridge.lock:
                            bridge.jobs = res
                        return self._send_json(res)
                    return self._send_json(bridge.run_json_cmd("lpos-ctl job list"))

                if path == "/api/doze":
                    eco_ms = max(2000, int(body.get("eco_idle_ms", 15000)))
                    doze_ms = max(2000, int(body.get("doze_idle_ms", 60000)))
                    maint_ms = max(2000, int(body.get("doze_maint_ms", 5000)))
                    min_s = max(4, min(14, int(body.get("min_sleep_s", 6))))
                    max_s = max(min_s, min(14, int(body.get("max_sleep_s", 14))))
                    return self._send_json(bridge.run_json_cmd(f"lpos-ctl doze config {eco_ms} {doze_ms} {maint_ms} {min_s} {max_s}"))

                if path == "/api/diag":
                    if str(body.get("action", "")).lower() == "reset":
                        return self._send_json(bridge.run_json_cmd("lpos-ctl diag reset"))
                    return self._send_json(bridge.run_json_cmd("lpos-ctl diag"))

                if path == "/api/blackbox":
                    act = str(body.get("action", "capture")).lower()
                    if act == "capture":
                        reason = "".join(c for c in str(body.get("reason", "WEB_MANUAL")) if c.isalnum() or c in "_-")[:24]
                        res = bridge.run_json_cmd(f"lpos-ctl blackbox capture {reason}")
                        try:
                            bl = bridge.run_json_cmd("lpos-ctl blackbox list", timeout=4.0)
                            if bl.get("ok"):
                                with bridge.lock:
                                    bridge.blackbox = bl
                        except Exception:
                            pass
                        return self._send_json(res)
                    return self._send_json(bridge.run_json_cmd("lpos-ctl blackbox list"))

                if path == "/api/calibrate":
                    bmw = max(10, min(5000, int(body.get("base_mw", 145))))
                    cmw = max(5, min(2000, int(body.get("core_mw", 65))))
                    return self._send_json(bridge.run_json_cmd(f"lpos-ctl calibrate {bmw} {cmw}"))

                if path == "/api/perfetto/capture":
                    mode = str(body.get("mode", "full")).lower()
                    dur = int(body.get("duration_s", 10 if mode == "full" else 30))
                    return self._send_json(bridge.start_perfetto_capture_async(mode, dur))

                if path == "/api/devpm":
                    act = str(body.get("action", "list")).lower()
                    dev = "".join(c for c in str(body.get("device", "")) if c.isalnum() or c in "_-")[:24]
                    val = "".join(c for c in str(body.get("value", "")) if c.isalnum() or c in "_-")[:24]
                    if act == "set" and dev and val:
                        res = bridge.run_json_cmd(f"lpos-ctl devpm set {dev} {val}")
                        if res.get("ok"):
                            with bridge.lock:
                                bridge.devpm = res
                        return self._send_json(res)
                    if act == "wakeup" and dev and val in {"enabled", "disabled"}:
                        res = bridge.run_json_cmd(f"lpos-ctl devpm wakeup {dev} {val}")
                        if res.get("ok"):
                            with bridge.lock:
                                bridge.devpm = res
                        return self._send_json(res)
                    if act == "eth_autodown":
                        flag = 1 if body.get("enabled", True) else 0
                        res = bridge.run_json_cmd(f"lpos-ctl devpm eth-autodown {flag}")
                        if res.get("ok"):
                            with bridge.lock:
                                bridge.devpm = res
                        return self._send_json(res)
                    return self._send_json(bridge.run_json_cmd("lpos-ctl devpm list"))

                self.send_error(HTTPStatus.NOT_FOUND)
            except Exception as e:
                self._send_json({"ok": False, "error": str(e)}, HTTPStatus.INTERNAL_SERVER_ERROR)

    return ConsoleHandler


def main():
    ap = argparse.ArgumentParser(description="rk3506-edge-lpos Live Web Observability & Control Console")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--adb", default=DEFAULT_ADB)
    ap.add_argument("--poll-ms", type=int, default=1200)
    ap.add_argument("--offline", action="store_true",
                    help="离线模拟模式：不访问板端 ADB，使用合成遥测自测控制台")
    args = ap.parse_args()

    bridge = BoardBridge(
        adb_path=args.adb,
        poll_interval_s=max(0.5, args.poll_ms / 1000.0),
        offline=args.offline,
    )
    bridge.start()

    srv = ThreadingHTTPServer((args.host, args.port), make_handler(bridge))
    print(f"RK3506 异构低功耗 Web 控制台已启动：http://{args.host}:{args.port}/ （按 Ctrl+C 停止）", flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        bridge.stop()
        srv.server_close()


if __name__ == "__main__":
    main()
