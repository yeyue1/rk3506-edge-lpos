#!/usr/bin/env python3
"""
rk3506-edge-lpos — Native Perfetto Protobuf (.perfetto-trace) Capture & Encoder
Zero external pip dependencies (Python 3.11 stdlib only).

Captures real Linux 6.1 ftrace microsecond events + /proc ProcessTree + LPOS
power/thermal/M0/OP-TEE telemetry from RK3506 with ZERO ADB polling during the
recording window, then compiles a standard binary Perfetto protobuf trace that
opens natively in https://ui.perfetto.dev and decodes cleanly with standard
Perfetto parsers.

Two capture profiles:
  - full  (default 10s, 3-30s): sched_switch, sched_waking, sched_migrate_task,
    cpu_frequency, cpu_idle, suspend_resume, wakeup_source_*, device_pm_callback_*,
    irq_handler_*, rpm_*, regulator_set_voltage_complete, thermal_temperature
  - power (default 30s, 5-120s): low-overhead (<0.5% CPU) power-only events
    without sched_switch/irq; survives OP-TEE ARMOFF_DDRPD deep sleep & ADB
    disconnect cleanly via board-side timer.
"""
from __future__ import annotations

import argparse
import json
import re
import struct
import subprocess
import time
from collections import Counter, defaultdict
from datetime import datetime
from pathlib import Path
from typing import Any

DEFAULT_ADB = r"E:\adb\adb.exe"

# ---------------------------------------------------------------------------
# Event sets matching live RK3506 Linux 6.1 tracefs (/sys/kernel/debug/tracing)
# ---------------------------------------------------------------------------
POWER_MODE_EVENTS = [
    "power/cpu_frequency",
    "power/cpu_frequency_limits",
    "power/cpu_idle",
    "power/suspend_resume",
    "power/wakeup_source_activate",
    "power/wakeup_source_deactivate",
    "power/device_pm_callback_start",
    "power/device_pm_callback_end",
    "rpm/rpm_suspend",
    "rpm/rpm_resume",
    "regulator/regulator_set_voltage_complete",
    "thermal/thermal_temperature",
]

FULL_MODE_EVENTS = POWER_MODE_EVENTS + [
    "sched/sched_switch",
    "sched/sched_waking",
    "sched/sched_migrate_task",
    "irq/irq_handler_entry",
    "irq/irq_handler_exit",
]

# ---------------------------------------------------------------------------
# Minimal RFC-compliant Protobuf wire encoder (zero external dependencies)
# ---------------------------------------------------------------------------
def _varint(v: int) -> bytes:
    if v < 0:
        v &= (1 << 64) - 1
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            break
    return bytes(out)


def _tag(field_num: int, wire_type: int) -> bytes:
    return _varint((field_num << 3) | wire_type)


def pb_varint(field_num: int, val: int) -> bytes:
    return _tag(field_num, 0) + _varint(val)


def pb_double(field_num: int, val: float) -> bytes:
    return _tag(field_num, 1) + struct.pack("<d", float(val))


def pb_bytes(field_num: int, payload: bytes) -> bytes:
    return _tag(field_num, 2) + _varint(len(payload)) + payload


def pb_str(field_num: int, text: str) -> bytes:
    return pb_bytes(field_num, text.encode("utf-8", errors="replace"))


# ---------------------------------------------------------------------------
# Protobuf wire decoder (used for self-verification & Web Console summaries)
# ---------------------------------------------------------------------------
def _read_varint(buf: bytes, i: int) -> tuple[int, int]:
    val = 0
    shift = 0
    while True:
        b = buf[i]
        i += 1
        val |= (b & 0x7F) << shift
        if not (b & 0x80):
            return val, i
        shift += 7


def _decode_fields(buf: bytes):
    i = 0
    n = len(buf)
    while i < n:
        tag, i = _read_varint(buf, i)
        fn = tag >> 3
        wt = tag & 7
        if wt == 0:
            v, i = _read_varint(buf, i)
            yield fn, wt, v
        elif wt == 1:
            v = struct.unpack_from("<d", buf, i)[0]
            i += 8
            yield fn, wt, v
        elif wt == 2:
            length, i = _read_varint(buf, i)
            yield fn, wt, buf[i : i + length]
            i += length
        elif wt == 5:
            v = struct.unpack_from("<f", buf, i)[0]
            i += 4
            yield fn, wt, v
        else:
            break


# ---------------------------------------------------------------------------
# Linux ftrace text parser -> Perfetto FtraceEvent protobuf encoder
# ---------------------------------------------------------------------------
# Example line:
#   <idle>-0  [000] d..1.  1457.222151: cpu_idle: state=1 cpu_id=0
_LINE_RE = re.compile(
    r"^\s*(.+?)-(\d+)\s+\[(\d+)\]\s+\S+\s+(\d+)\.(\d+):\s+([A-Za-z0-9_]+):\s*(.*)$"
)

_SCHED_SWITCH_RE = re.compile(
    r"prev_comm=(.*?) prev_pid=(\d+) prev_prio=(-?\d+) prev_state=(\S+)\s+==>\s+"
    r"next_comm=(.*?) next_pid=(\d+) next_prio=(-?\d+)"
)
_SCHED_WAKING_RE = re.compile(
    r"comm=(.*?) pid=(\d+) prio=(-?\d+)(?:\s+success=(\d+))?\s+target_cpu=(\d+)"
)
_SCHED_MIGRATE_RE = re.compile(
    r"comm=(.*?) pid=(\d+) prio=(-?\d+)\s+orig_cpu=(\d+)\s+dest_cpu=(\d+)"
)
_CPU_FREQ_RE = re.compile(r"state=(\d+)\s+cpu_id=(\d+)")
_CPU_FREQ_LIM_RE = re.compile(r"min=(\d+)\s+max=(\d+)\s+cpu_id=(\d+)")
_CPU_IDLE_RE = re.compile(r"state=(\d+)\s+cpu_id=(\d+)")
_IRQ_ENTRY_RE = re.compile(r"irq=(\d+)\s+name=(.+)")
_IRQ_EXIT_RE = re.compile(r"irq=(\d+)\s+ret=(\S+)")
_SUSPEND_RE = re.compile(r"([A-Za-z0-9_.\-]+)\[(\-?\d+)\]\s+(begin|end)")
_WAKEUP_SRC_RE = re.compile(r"^(.+?)\s+state=0x([0-9a-fA-F]+)")
_REG_VOLT_RE = re.compile(r"name=([^, ]+).*?val=(\d+)")
_THERMAL_RE = re.compile(r"thermal_zone=(\S+)\s+id=(\d+)\s+temp_prev=(-?\d+)\s+temp=(-?\d+)")
_DEV_PM_START_RE = re.compile(r"^(.+?),\s+parent:\s+([^,]+),\s+([^\[]*)\[(.*?)\]$")
_DEV_PM_END_RE = re.compile(r"^(.+?),\s+err=(-?\d+)$")
_KNOWN_PM_BUS_PREFIXES = (
    "platform ", "soc ", "spi ", "i2c ", "usb ", "mmc ",
    "mdio_bus ", "phy ", "regulator ", "clk ", "gpio ",
)


def _split_driver_device(head: str) -> tuple[str, str]:
    """Split '<driver> <device>' handling empty driver and multi-word driver/device names."""
    s = head.strip()
    if not s:
        return "", ""
    if " " not in s:
        return "", s
    for pfx in _KNOWN_PM_BUS_PREFIXES:
        if s.startswith(pfx):
            return pfx.strip(), s[len(pfx):].strip()
    # Multi-word driver name (e.g. 'YT8512B Ethernet stmmac-0:00')
    drv, dev = s.rsplit(" ", 1)
    return drv.strip(), dev.strip()
_RPM_RE = re.compile(r"^(\S+)\s+flags-(\w+)\s+cnt-(\d+)\s+dep-(\d+)\s+auto-(\d+)\s+p-(\d+)\s+irq-(\d+)\s+child-(\d+)")


_DEV_PM_EVENT_MAP = {
    "freeze": 0x0001,
    "suspend": 0x0002,
    "hibernate": 0x0004,
    "quiesce": 0x0008,
    "resume": 0x0010,
    "thaw": 0x0020,
    "restore": 0x0040,
    "recover": 0x0080,
}


def _parse_task_state(s: str) -> int:
    """Convert Linux ftrace prev_state string (e.g. R, R+, S, D, I, T) to kernel bitmask."""
    val = 0
    if "S" in s:
        val |= 1
    if "D" in s:
        val |= 2
    if "T" in s:
        val |= 4
    if "t" in s:
        val |= 8
    if "X" in s:
        val |= 16
    if "Z" in s:
        val |= 32
    if "P" in s:
        val |= 64
    if "I" in s:
        val |= 1026  # TASK_IDLE = TASK_UNINTERRUPTIBLE | TASK_NOLOAD
    if "+" in s:
        val |= 256   # TASK_PREEMPTED marker
    return val


def parse_ftrace_text(trace_text: str):
    """
    Parse Linux tracefs text output into:
      - per_cpu_events: dict[int, list[bytes]] of encoded Perfetto FtraceEvent messages
      - rpm_events: list[(ts_ns, ev_name, dev_name, detail)]
      - stats: summary counters & timestamp bounds
    """
    per_cpu: dict[int, list[bytes]] = defaultdict(list)
    rpm_events: list[tuple[int, str, str, str]] = []
    kernel_sleeps: list[tuple[int, int, str]] = []
    kernel_suspend_markers: list[tuple[int, str]] = []
    open_suspend: dict[str, int] = {}
    kernel_suspend_clock_frozen = False
    min_ts = 0
    max_ts = 0
    parsed_lines = 0
    unparsed_lines = 0
    unparsed_samples: list[str] = []
    ev_counts: Counter[str] = Counter()

    for line in trace_text.splitlines():
        if not line or line[0] == "#":
            continue
        m = _LINE_RE.match(line)
        if not m:
            continue
        pid = int(m.group(2))
        cpu = int(m.group(3))
        sec = int(m.group(4))
        frac = m.group(5)
        # Convert fractional seconds (usually 6 digits us) to ns accurately
        ns = sec * 1_000_000_000 + int(frac.ljust(9, "0")[:9])
        ev_name = m.group(6)
        rest = m.group(7).strip()

        ev_payload: bytes | None = None
        ev_field = 0

        if ev_name == "sched_switch":
            sm = _SCHED_SWITCH_RE.search(rest)
            if sm:
                ev_field = 4
                ev_payload = (
                    pb_str(1, sm.group(1))
                    + pb_varint(2, int(sm.group(2)))
                    + pb_varint(3, int(sm.group(3)))
                    + pb_varint(4, _parse_task_state(sm.group(4)))
                    + pb_str(5, sm.group(5))
                    + pb_varint(6, int(sm.group(6)))
                    + pb_varint(7, int(sm.group(7)))
                )
        elif ev_name == "sched_waking":
            wm = _SCHED_WAKING_RE.search(rest)
            if wm:
                ev_field = 20
                succ = int(wm.group(4)) if wm.group(4) is not None else 1
                ev_payload = (
                    pb_str(1, wm.group(1))
                    + pb_varint(2, int(wm.group(2)))
                    + pb_varint(3, int(wm.group(3)))
                    + pb_varint(4, succ)
                    + pb_varint(5, int(wm.group(5)))
                )
        elif ev_name == "sched_migrate_task":
            mm = _SCHED_MIGRATE_RE.search(rest)
            if mm:
                ev_field = 491
                ev_payload = (
                    pb_str(1, mm.group(1))
                    + pb_varint(2, int(mm.group(2)))
                    + pb_varint(3, int(mm.group(3)))
                    + pb_varint(4, int(mm.group(4)))
                    + pb_varint(5, int(mm.group(5)))
                )
        elif ev_name == "cpu_frequency":
            fm = _CPU_FREQ_RE.search(rest)
            if fm:
                ev_field = 11
                ev_payload = pb_varint(1, int(fm.group(1))) + pb_varint(2, int(fm.group(2)))
        elif ev_name == "cpu_frequency_limits":
            lm = _CPU_FREQ_LIM_RE.search(rest)
            if lm:
                min_mhz = int(lm.group(1)) // 1000
                max_mhz = int(lm.group(2)) // 1000
                cid = int(lm.group(3))
                kernel_suspend_markers.append(
                    (ns, f"cpu_frequency_limits cpu{cid}: {min_mhz}-{max_mhz} MHz")
                )
                ev_counts[ev_name] += 1
                parsed_lines += 1
                if min_ts == 0 or ns < min_ts:
                    min_ts = ns
                if ns > max_ts:
                    max_ts = ns
                continue
        elif ev_name == "cpu_idle":
            im = _CPU_IDLE_RE.search(rest)
            if im:
                ev_field = 13
                ev_payload = pb_varint(1, int(im.group(1))) + pb_varint(2, int(im.group(2)))
        elif ev_name == "irq_handler_entry":
            qm = _IRQ_ENTRY_RE.search(rest)
            if qm:
                ev_field = 36
                ev_payload = pb_varint(1, int(qm.group(1))) + pb_str(2, qm.group(2).strip())
        elif ev_name == "irq_handler_exit":
            qm = _IRQ_EXIT_RE.search(rest)
            if qm:
                ev_field = 37
                ret_v = 1 if "handled" in qm.group(2) else 0
                ev_payload = pb_varint(1, int(qm.group(1))) + pb_varint(2, ret_v)
        elif ev_name == "suspend_resume":
            sr = _SUSPEND_RE.search(rest)
            if sr:
                act_name = sr.group(1)
                act_val = int(sr.group(2))
                start_v = 1 if sr.group(3) == "begin" else 0
                ev_field = 113
                ev_payload = (
                    pb_str(1, act_name)
                    + pb_varint(2, act_val)
                    + pb_varint(3, start_v)
                )
                if act_name in ("machine_suspend", "suspend_enter"):
                    if start_v == 1:
                        open_suspend[act_name] = ns
                    elif act_name in open_suspend:
                        s_ns = open_suspend.pop(act_name)
                        if ns > s_ns:
                            kernel_sleeps.append((s_ns, ns, act_name))
                        else:
                            kernel_suspend_clock_frozen = True
                            kernel_suspend_markers.append(
                                (ns, f"{act_name}[{act_val}] begin/end same-us (clock frozen during suspend)")
                            )
        elif ev_name in ("wakeup_source_activate", "wakeup_source_deactivate"):
            ws = _WAKEUP_SRC_RE.match(rest)
            if ws:
                ev_field = 404 if ev_name == "wakeup_source_activate" else 405
                ev_payload = pb_str(1, ws.group(1).strip()) + pb_varint(2, int(ws.group(2), 16))
        elif ev_name == "regulator_set_voltage_complete":
            rv = _REG_VOLT_RE.search(rest)
            if rv:
                ev_field = 66
                ev_payload = pb_str(1, rv.group(1)) + pb_varint(2, int(rv.group(2)))
        elif ev_name == "thermal_temperature":
            tt = _THERMAL_RE.search(rest)
            if tt:
                ev_field = 341
                ev_payload = (
                    pb_varint(1, int(tt.group(2)))
                    + pb_varint(2, int(tt.group(4)))
                    + pb_varint(3, int(tt.group(3)))
                    + pb_str(4, tt.group(1))
                )
        elif ev_name == "device_pm_callback_start":
            ds = _DEV_PM_START_RE.match(rest)
            if ds:
                drv, dev = _split_driver_device(ds.group(1))
                ev_field = 504
                ev_code = _DEV_PM_EVENT_MAP.get(ds.group(4).strip().lower(), 0)
                ev_payload = (
                    pb_str(1, dev)
                    + pb_str(2, drv)
                    + pb_str(3, ds.group(2).strip())
                    + pb_str(4, ds.group(3).strip())
                    + (pb_varint(5, ev_code) if ev_code else b"")
                )
        elif ev_name == "device_pm_callback_end":
            de = _DEV_PM_END_RE.match(rest)
            if de:
                drv, dev = _split_driver_device(de.group(1))
                ev_field = 505
                ev_payload = (
                    pb_str(1, dev)
                    + pb_str(2, drv)
                    + pb_varint(3, int(de.group(2)))
                )
        elif ev_name in ("rpm_suspend", "rpm_resume"):
            rm = _RPM_RE.match(rest)
            dev_nm = rm.group(1) if rm else rest.split()[0] if rest else "dev"
            rpm_events.append((ns, ev_name, dev_nm, rest))
            ev_counts[ev_name] += 1
            parsed_lines += 1
            if min_ts == 0 or ns < min_ts:
                min_ts = ns
            if ns > max_ts:
                max_ts = ns
            continue

        if ev_payload is not None and ev_field > 0:
            fe = pb_varint(1, ns) + pb_varint(2, pid) + pb_bytes(ev_field, ev_payload)
            per_cpu[cpu].append(fe)
            ev_counts[ev_name] += 1
            parsed_lines += 1
            if min_ts == 0 or ns < min_ts:
                min_ts = ns
            if ns > max_ts:
                max_ts = ns
        else:
            unparsed_lines += 1
            if len(unparsed_samples) < 5:
                unparsed_samples.append(f"{ev_name}: {rest[:120]}")

    return per_cpu, rpm_events, kernel_sleeps, kernel_suspend_markers, {
        "parsed_lines": parsed_lines,
        "unparsed_lines": unparsed_lines,
        "unparsed_samples": unparsed_samples,
        "kernel_suspend_clock_frozen": kernel_suspend_clock_frozen,
        "min_ts_ns": min_ts,
        "max_ts_ns": max_ts,
        "event_counts": dict(ev_counts),
    }


def _encode_packet(payload: bytes, ts_ns: int = 0, seq_id: int = 1) -> bytes:
    body = bytearray()
    if ts_ns > 0:
        body += pb_varint(8, ts_ns)
    body += pb_varint(10, seq_id)
    body += payload
    return pb_bytes(1, bytes(body))


def _encode_counter_descriptor(uuid: int, name: str, unit_name: str, parent_uuid: int = 0) -> bytes:
    counter_desc = pb_str(6, unit_name)
    td = bytearray()
    td += pb_varint(1, uuid)
    td += pb_str(2, name)
    if parent_uuid:
        td += pb_varint(5, parent_uuid)
    td += pb_bytes(8, counter_desc)
    return _encode_packet(pb_bytes(60, bytes(td)), seq_id=2)


def _encode_slice_descriptor(uuid: int, name: str, parent_uuid: int = 0) -> bytes:
    td = bytearray()
    td += pb_varint(1, uuid)
    td += pb_str(2, name)
    if parent_uuid:
        td += pb_varint(5, parent_uuid)
    return _encode_packet(pb_bytes(60, bytes(td)), seq_id=2)


def _encode_counter_event(track_uuid: int, ts_ns: int, value: float, is_float: bool = False) -> bytes:
    te = bytearray()
    te += pb_varint(9, 4)  # TYPE_COUNTER
    te += pb_varint(11, track_uuid)
    if is_float:
        te += pb_double(44, value)
    else:
        te += pb_varint(30, int(round(value)))
    return _encode_packet(pb_bytes(11, bytes(te)), ts_ns=ts_ns, seq_id=2)


def _encode_slice_event(track_uuid: int, ts_ns: int, ev_type: int, name: str = "") -> bytes:
    # ev_type: 1=BEGIN, 2=END, 3=INSTANT
    te = bytearray()
    te += pb_varint(9, ev_type)
    te += pb_varint(11, track_uuid)
    if name:
        te += pb_str(23, name)
    return _encode_packet(pb_bytes(11, bytes(te)), ts_ns=ts_ns, seq_id=2)


def _encode_process_tree(proc_text: str, ts_ns: int) -> bytes:
    """
    Encode /proc snapshot lines of format:
      P<tab>pid<tab>ppid<tab>cmdline
      T<tab>tid<tab>tgid<tab>comm
    into Perfetto ProcessTree (TracePacket field 2).
    """
    pt = bytearray()
    for line in proc_text.splitlines():
        parts = line.split("\t")
        if len(parts) < 4:
            continue
        kind = parts[0]
        if kind == "P":
            try:
                pid = int(parts[1])
                ppid = int(parts[2])
            except ValueError:
                continue
            cmd = parts[3].strip()
            pmsg = pb_varint(1, pid) + pb_varint(2, ppid)
            if cmd:
                for tok in cmd.split(" ")[:6]:
                    if tok:
                        pmsg += pb_str(3, tok)
            pt += pb_bytes(1, pmsg)
        elif kind == "T":
            try:
                tid = int(parts[1])
                tgid = int(parts[2])
            except ValueError:
                continue
            name = parts[3].strip()
            tmsg = pb_varint(1, tid) + pb_str(2, name) + pb_varint(3, tgid)
            pt += pb_bytes(2, tmsg)
    if not pt:
        return b""
    return _encode_packet(pb_bytes(2, bytes(pt)), ts_ns=ts_ns, seq_id=3)


def build_perfetto_protobuf(
    trace_text: str = "",
    proc_text: str = "",
    history_points: list[dict[str, Any]] | None = None,
    events: list[dict[str, Any]] | None = None,
    sleeps: list[dict[str, Any]] | None = None,
    m0_samples: list[dict[str, Any]] | None = None,
    boot_ns_ref: int = 0,
    realtime_ns_ref: int = 0,
) -> tuple[bytes, dict[str, Any]]:
    """Compile ftrace + ProcessTree + LPOS telemetry into a binary .perfetto-trace."""
    per_cpu, rpm_events, kernel_sleeps, kernel_suspend_markers, fstats = parse_ftrace_text(trace_text)
    out = bytearray()

    min_ts = fstats["min_ts_ns"]
    max_ts = fstats["max_ts_ns"]

    # Determine time window from ftrace (or history fallback)
    hist = history_points or []
    if min_ts == 0 and hist:
        ts_vals = [int(p.get("t", 0)) * 1_000_000 for p in hist if p.get("t", 0) > 0]
        if ts_vals:
            min_ts = min(ts_vals)
            max_ts = max(ts_vals)
    if boot_ns_ref <= 0:
        boot_ns_ref = min_ts if min_ts > 0 else int(time.monotonic() * 1e9)
    if realtime_ns_ref <= 0:
        realtime_ns_ref = int(time.time() * 1e9)

    # 1. ClockSnapshot (BUILTIN_CLOCK_BOOTTIME=6, BUILTIN_CLOCK_REALTIME=1)
    cs = (
        pb_bytes(1, pb_varint(1, 6) + pb_varint(2, boot_ns_ref))
        + pb_bytes(1, pb_varint(1, 1) + pb_varint(2, realtime_ns_ref))
    )
    out += _encode_packet(pb_bytes(6, cs), ts_ns=boot_ns_ref, seq_id=1)

    # 2. ProcessTree
    if proc_text:
        pt_pkt = _encode_process_tree(proc_text, ts_ns=min_ts or boot_ns_ref)
        if pt_pkt:
            out += pt_pkt

    # 3. FtraceEventBundles chunked per CPU (<= 512 events per bundle for optimal Perfetto parsing)
    bundle_cnt = 0
    for cpu, ev_list in sorted(per_cpu.items()):
        chunk = 512
        for i in range(0, len(ev_list), chunk):
            sub = ev_list[i : i + chunk]
            bbody = bytearray()
            bbody += pb_varint(1, cpu)
            for fe in sub:
                bbody += pb_bytes(2, fe)
            out += _encode_packet(pb_bytes(1, bytes(bbody)), seq_id=100 + cpu)
            bundle_cnt += 1

    # 4. Custom RK3506 Edge-LPOS Tracks (Power, Voltage, Temp, M0, OP-TEE Deep Sleep, Runtime PM)
    UUID_ROOT     = 0x524B333500000001
    UUID_POWER    = 0x524B333500000010
    UUID_VDD      = 0x524B333500000011
    UUID_TEMP_A7  = 0x524B333500000012
    UUID_TEMP_M0  = 0x524B333500000013
    UUID_UTIL     = 0x524B333500000014
    UUID_IRQ_RATE = 0x524B333500000015
    UUID_CORES    = 0x524B333500000016
    UUID_SLEEP    = 0x524B333500000020
    UUID_EVENTS   = 0x524B333500000021
    UUID_RPM      = 0x524B333500000022
    UUID_M0_ANNOT = 0x524B333500000023

    out += _encode_slice_descriptor(UUID_ROOT, "RK3506 Edge-LPOS 异构低功耗遥测")
    out += _encode_counter_descriptor(UUID_POWER,    "整板估算功率 (mW)",      "mW",    UUID_ROOT)
    out += _encode_counter_descriptor(UUID_VDD,      "VDD_ARM 实测电压 (mV)",  "mV",    UUID_ROOT)
    out += _encode_counter_descriptor(UUID_TEMP_A7,  "A7 TSADC 结温 (°C)",     "°C",    UUID_ROOT)
    out += _encode_counter_descriptor(UUID_TEMP_M0,  "M0 SRAM 实测结温 (°C)",  "°C",    UUID_ROOT)
    out += _encode_counter_descriptor(UUID_UTIL,     "CPU 利用率 (%)",         "%",     UUID_ROOT)
    out += _encode_counter_descriptor(UUID_IRQ_RATE, "整机 IRQ 速率 (/s)",     "/s",    UUID_ROOT)
    out += _encode_counter_descriptor(UUID_CORES,    "在线 A7 核数",           "cores", UUID_ROOT)
    out += _encode_slice_descriptor(UUID_SLEEP,      "OP-TEE ARMOFF_DDRPD 深睡周期", UUID_ROOT)
    out += _encode_slice_descriptor(UUID_EVENTS,     "LPOS 电源事件 / 故障 / 档位",   UUID_ROOT)
    out += _encode_slice_descriptor(UUID_RPM,        "Linux Runtime PM (rpm_suspend/resume)", UUID_ROOT)
    out += _encode_slice_descriptor(UUID_M0_ANNOT,   "M0 过期心跳 / 模拟告警",        UUID_ROOT)

    # Filter telemetry points near the ftrace window so the Perfetto timeline stays zoomed & crisp
    win_lo = max(0, min_ts - 2_000_000_000) if min_ts > 0 else 0
    win_hi = (max_ts + 2_000_000_000) if max_ts > 0 else (1 << 62)

    tel_written = 0
    for pt in hist:
        t_ns = int(pt.get("t", 0)) * 1_000_000
        if t_ns <= 0:
            continue
        if min_ts > 0 and not (win_lo <= t_ns <= win_hi):
            continue
        pw_mw = float(pt.get("pw", 0))
        vdd_mv = float(pt.get("uv", 0)) / 1000.0
        a7_c = float(pt.get("temp", 0)) / 1000.0
        m0_c = float(pt.get("m0_temp", 0)) / 1000.0
        util_pct = float(pt.get("util", 0)) / 10.0
        irq_r = float(pt.get("irq", 0))
        cores = bin(int(pt.get("cores", 1))).count("1")

        out += _encode_counter_event(UUID_POWER, t_ns, pw_mw, is_float=False)
        out += _encode_counter_event(UUID_VDD, t_ns, vdd_mv, is_float=True)
        out += _encode_counter_event(UUID_TEMP_A7, t_ns, a7_c, is_float=True)
        if m0_c > 0.1:
            out += _encode_counter_event(UUID_TEMP_M0, t_ns, m0_c, is_float=True)
        out += _encode_counter_event(UUID_UTIL, t_ns, util_pct, is_float=True)
        out += _encode_counter_event(UUID_IRQ_RATE, t_ns, irq_r, is_float=False)
        out += _encode_counter_event(UUID_CORES, t_ns, cores, is_float=False)
        tel_written += 1

    # M0 samples: separate stale (0x04) & simulated (0x10) annotations from REAL temperature counter,
    # and de-stack valid batch samples using (batch_boot_ms - (max_tick_s - tick_s) * 1000).
    batch_groups: dict[tuple[int, int], list[dict[str, Any]]] = defaultdict(list)
    for ms in (m0_samples or []):
        b_ms = int(ms.get("boot_ms", 0))
        if b_ms <= 0:
            continue
        batch_groups[(b_ms, int(ms.get("boot_id", 0)))].append(ms)

    m0_real_pts = 0
    m0_annot_pts = 0
    for (b_ms, _bid), grp in batch_groups.items():
        max_tick = max(int(x.get("tick_s", 0)) for x in grp)
        for ms in grp:
            tick_s = int(ms.get("tick_s", 0))
            flags = int(ms.get("flags", 0))
            offset_ms = max(0, max_tick - tick_s) * 1000
            est_ns = max(1, (b_ms - offset_ms) * 1_000_000)
            if min_ts > 0 and not (win_lo <= est_ns <= win_hi):
                continue
            temp_c = float(ms.get("temp_mc", 0)) / 1000.0
            is_stale = bool(flags & 0x04)
            is_sim = bool(flags & 0x10)
            if is_stale or is_sim:
                kind = "SIMALERT" if is_sim else "STALE_HEARTBEAT"
                out += _encode_slice_event(
                    UUID_M0_ANNOT, est_ns, 3,
                    f"M0 {kind} tick={tick_s}s last={temp_c:.1f}C flags=0x{flags:02x}"
                )
                m0_annot_pts += 1
            elif temp_c > 0.1:
                out += _encode_counter_event(UUID_TEMP_M0, est_ns, temp_c, is_float=True)
                m0_real_pts += 1

    # OP-TEE Deep Sleep slices: ONLY successful cycles with valid duration draw a sleep slice!
    # Failed suspend calls (result != 0) are logged as instant failure events.
    sleep_slices = 0
    failed_sleeps = 0
    for sc in (sleeps or []):
        end_ns = int(sc.get("boot_ms", 0)) * 1_000_000
        dur_ms = int(sc.get("duration_ms", 0))
        dur_ns = dur_ms * 1_000_000
        res_code = int(sc.get("result", 0))
        if end_ns <= 0:
            continue
        start_ns = max(1, end_ns - max(dur_ns, 0))
        if min_ts > 0 and (end_ns < win_lo or start_ns > win_hi):
            continue
        if res_code != 0:
            out += _encode_slice_event(
                UUID_EVENTS, end_ns, 3,
                f"SLEEP_FAILED #{sc.get('seq', 0)} (rc={res_code}, call_dur={dur_ms}ms)"
            )
            failed_sleeps += 1
            continue
        if dur_ns <= 0:
            continue
        label = f"OP-TEE ARMOFF_DDRPD #{sc.get('seq', 0)} ({dur_ms}ms, M0:{sc.get('m0_before', 0)}->{sc.get('m0_after', 0)})"
        out += _encode_slice_event(UUID_SLEEP, start_ns, 1, label)
        out += _encode_slice_event(UUID_SLEEP, end_ns, 2)
        sleep_slices += 1
    if sleep_slices == 0:
        for s_ns, e_ns, act_nm in kernel_sleeps:
            if act_nm == "machine_suspend":
                dur_ms_f = round((e_ns - s_ns) / 1e6, 1)
                out += _encode_slice_event(UUID_SLEEP, s_ns, 1, f"OP-TEE ARMOFF_DDRPD ({dur_ms_f} ms)")
                out += _encode_slice_event(UUID_SLEEP, e_ns, 2)
                sleep_slices += 1
    for m_ns, m_txt in kernel_suspend_markers:
        out += _encode_slice_event(UUID_EVENTS, m_ns, 3, m_txt)

    # LPOS System Events
    lpos_evt_written = 0
    for ev in (events or []):
        t_ns = int(ev.get("boot_ms", 0)) * 1_000_000
        if t_ns <= 0:
            continue
        if min_ts > 0 and not (win_lo <= t_ns <= win_hi):
            continue
        label = f"{ev.get('tag', 'EVT')}: {ev.get('detail', '')}"
        out += _encode_slice_event(UUID_EVENTS, t_ns, 3, label)
        lpos_evt_written += 1

    # Runtime PM instant markers
    for ts_ns, ev_nm, dev_nm, _ in rpm_events:
        out += _encode_slice_event(UUID_RPM, ts_ns, 3, f"{ev_nm}: {dev_nm}")

    # Host-side aggregates over the telemetry ring (frequency-weighted where possible)
    pw_vals = [float(p.get("pw", 0)) for p in hist if float(p.get("pw", 0)) > 0]
    util_vals = [float(p.get("util", 0)) / 10.0 for p in hist]
    freq_vals = [float(p.get("freq", 0)) for p in hist if float(p.get("freq", 0)) > 0]
    avg_power_mw = round(sum(pw_vals) / len(pw_vals), 1) if pw_vals else 0.0
    peak_power_mw = round(max(pw_vals), 1) if pw_vals else 0.0
    idle_hits = sum(1 for u in util_vals if u < 10.0)
    idle_residency_pct = round(100.0 * idle_hits / len(util_vals), 1) if util_vals else 0.0
    avg_freq_mhz = round(sum(freq_vals) / len(freq_vals) / 1000.0, 1) if freq_vals else 0.0
    # Dwell-weighted average frequency: weight each frequency by the point's index gap
    # (points are roughly evenly spaced; first/last bracket the window).
    w_freq_num = w_freq_den = 0.0
    if len(hist) >= 2:
        for i in range(len(hist) - 1):
            f0 = float(hist[i].get("freq", 0))
            dt = max(1, int(hist[i + 1].get("t", 0)) - int(hist[i].get("t", 0)))
            w_freq_num += f0 * dt
            w_freq_den += dt
    freq_weighted_mhz = round(w_freq_num / w_freq_den / 1000.0, 1) if w_freq_den > 0 else avg_freq_mhz

    window_ms = (max_ts - min_ts) / 1e6 if max_ts > min_ts else 0.0
    deep_sleep_ms = sum(int(sc.get("duration_ms", 0)) for sc in (sleeps or []) if int(sc.get("result", 0)) == 0)
    deep_sleep_ratio_pct = round(100.0 * deep_sleep_ms / window_ms, 1) if window_ms > 0 else 0.0

    raw_bytes = bytes(out)
    meta = {
        "bytes": len(raw_bytes),
        "ftrace_bundles": bundle_cnt,
        "parsed_ftrace_events": fstats["parsed_lines"],
        "unparsed_lines": fstats["unparsed_lines"],
        "unparsed_samples": fstats["unparsed_samples"],
        "kernel_suspend_clock_frozen": fstats["kernel_suspend_clock_frozen"],
        "event_counts": fstats["event_counts"],
        "telemetry_points": tel_written,
        "m0_real_points": m0_real_pts,
        "m0_annot_points": m0_annot_pts,
        "sleep_slices": sleep_slices,
        "failed_sleeps": failed_sleeps,
        "lpos_events": lpos_evt_written,
        "duration_ms": round((max_ts - min_ts) / 1e6, 1) if max_ts > min_ts else 0.0,
        # Append-only host-side power aggregates
        "avg_power_mw": avg_power_mw,
        "peak_power_mw": peak_power_mw,
        "idle_residency_pct": idle_residency_pct,
        "avg_freq_mhz": avg_freq_mhz,
        "freq_weighted_mhz": freq_weighted_mhz,
        "deep_sleep_ratio_pct": deep_sleep_ratio_pct,
    }
    return raw_bytes, meta


def summarize_perfetto_bytes(raw: bytes) -> dict[str, Any]:
    """Decode a binary .perfetto-trace and return quantitative stats (compatible with Experiment C)."""
    event_counts: Counter[int] = Counter()
    cpu_freqs: dict[int, list[tuple[int, int]]] = defaultdict(list)
    cpu_idle_enter: Counter[int] = Counter()
    cpu_idle_exit: Counter[int] = Counter()
    next_comms: Counter[str] = Counter()
    irq_names: Counter[str] = Counter()
    wakeup_sources: Counter[str] = Counter()
    ftrace_bundles = 0
    track_events = 0
    process_count = 0
    min_ts = 0
    max_ts = 0

    for fn, wt, val in _decode_fields(raw):
        if fn != 1 or wt != 2:
            continue
        for pfn, pwt, pval in _decode_fields(val):
            if pfn == 11 and pwt == 2:
                track_events += 1
            elif pfn == 2 and pwt == 2:
                for ptf, _, _ in _decode_fields(pval):
                    if ptf == 1:
                        process_count += 1
            elif pfn == 1 and pwt == 2:
                ftrace_bundles += 1
                for bfn, bwt, bval in _decode_fields(pval):
                    if bfn != 2 or bwt != 2:
                        continue
                    ev_ts = 0
                    for efn, ewt, eval_ in _decode_fields(bval):
                        if efn == 1 and ewt == 0:
                            ev_ts = eval_
                            if min_ts == 0 or eval_ < min_ts:
                                min_ts = eval_
                            if eval_ > max_ts:
                                max_ts = eval_
                            continue
                        if efn == 2:
                            continue
                        event_counts[efn] += 1
                        if efn == 11 and ewt == 2:
                            st = cid = None
                            for k, kw, v in _decode_fields(eval_):
                                if k == 1 and kw == 0:
                                    st = v
                                elif k == 2 and kw == 0:
                                    cid = v
                            if cid is not None and st is not None:
                                cpu_freqs[cid].append((ev_ts, st))
                        elif efn == 13 and ewt == 2:
                            st = cid = None
                            for k, kw, v in _decode_fields(eval_):
                                if k == 1 and kw == 0:
                                    st = v
                                elif k == 2 and kw == 0:
                                    cid = v
                            if cid is not None and st is not None:
                                if st == 4294967295:
                                    cpu_idle_exit[cid] += 1
                                else:
                                    cpu_idle_enter[cid] += 1
                        elif efn == 4 and ewt == 2:
                            for k, kw, v in _decode_fields(eval_):
                                if k == 5 and kw == 2:
                                    next_comms[v.decode("utf-8", errors="replace").strip("\x00")] += 1
                        elif efn == 36 and ewt == 2:
                            for k, kw, v in _decode_fields(eval_):
                                if k == 2 and kw == 2:
                                    irq_names[v.decode("utf-8", errors="replace").strip("\x00")] += 1
                        elif efn == 404 and ewt == 2:
                            for k, kw, v in _decode_fields(eval_):
                                if k == 1 and kw == 2:
                                    wakeup_sources[v.decode("utf-8", errors="replace").strip("\x00")] += 1

    per_cpu = []
    span_ns = max(0, max_ts - min_ts)
    for cpu in range(3):
        fl_pairs = sorted(cpu_freqs.get(cpu, []), key=lambda x: x[0])
        fl = [f for _, f in fl_pairs]
        ev_avg = round(sum(fl) / len(fl) / 1000.0) if fl else 0
        w_avg = ev_avg
        cov_pct = 0.0
        if len(fl_pairs) >= 2:
            w_num = 0.0
            w_den = 0.0
            for idx in range(len(fl_pairs) - 1):
                t0, f0 = fl_pairs[idx]
                t1, _ = fl_pairs[idx + 1]
                dt = max(0, t1 - t0)
                w_num += f0 * dt
                w_den += dt
            if max_ts > fl_pairs[-1][0]:
                dt_tail = max_ts - fl_pairs[-1][0]
                w_num += fl_pairs[-1][1] * dt_tail
                w_den += dt_tail
            if w_den > 0:
                w_avg = round(w_num / w_den / 1000.0)
                cov_pct = round(min(100.0, (w_den * 100.0) / span_ns), 1) if span_ns > 0 else 0.0
        per_cpu.append({
            "cpu": cpu,
            "freq_changes": len(fl),
            "min_mhz": round(min(fl) / 1000.0) if fl else 0,
            "avg_mhz": w_avg,
            "event_avg_mhz": ev_avg,
            "freq_coverage_pct": cov_pct,
            "max_mhz": round(max(fl) / 1000.0) if fl else 0,
            "idle_enter": cpu_idle_enter[cpu],
            "idle_exit": cpu_idle_exit[cpu],
        })

    return {
        "bytes": len(raw),
        "duration_s": round((max_ts - min_ts) / 1e9, 2) if max_ts > min_ts else 0.0,
        "ftrace_bundles": ftrace_bundles,
        "track_events": track_events,
        "process_count": process_count,
        "events": {
            "sched_switch": event_counts[4],
            "sched_waking": event_counts[20],
            "sched_migrate_task": event_counts[491],
            "cpu_frequency": event_counts[11],
            "cpu_idle": event_counts[13],
            "irq_handler_entry": event_counts[36],
            "irq_handler_exit": event_counts[37],
            "suspend_resume": event_counts[113],
            "wakeup_source_activate": event_counts[404],
            "wakeup_source_deactivate": event_counts[405],
            "device_pm_callback_start": event_counts[504],
            "device_pm_callback_end": event_counts[505],
            "regulator_set_voltage": event_counts[66],
            "thermal_temperature": event_counts[341],
        },
        "per_cpu": per_cpu,
        "top_threads": [{"comm": c, "switches": n} for c, n in next_comms.most_common(10)],
        "top_irqs": [{"name": c, "count": n} for c, n in irq_names.most_common(8)],
        "top_wakeup_sources": [{"name": c, "count": n} for c, n in wakeup_sources.most_common(8)],
    }


# ---------------------------------------------------------------------------
# Live RK3506 Board Capture Orchestrator (Zero ADB polling during window!)
# ---------------------------------------------------------------------------
def _adb_exec(adb_path: str, cmd: str, timeout: float = 20.0) -> tuple[int, str, str]:
    res = subprocess.run(
        [adb_path, "shell", cmd],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    return res.returncode, res.stdout, res.stderr


def _parse_json_tail(text: str) -> dict[str, Any]:
    for line in reversed(text.splitlines()):
        s = line.strip()
        if s.startswith("{"):
            try:
                return json.loads(s)
            except Exception:
                pass
    return {}


def capture_live_perfetto(
    adb_path: str = DEFAULT_ADB,
    mode: str = "full",
    duration_s: int = 10,
    out_path: Path | None = None,
) -> tuple[bytes, dict[str, Any]]:
    """
    Arm RK3506 tracefs ring buffer, record with ZERO ADB traffic during the
    window (even across OP-TEE ARMOFF_DDRPD deep sleep!), safely reclaim RAM,
    and encode a native binary .perfetto-trace.
    """
    mode = "power" if str(mode).lower() == "power" else "full"
    if mode == "full":
        dur = max(3, min(30, int(duration_s)))
        events = FULL_MODE_EVENTS
        buf_kb = 2048  # 2MB/CPU (6MB total on 3 cores) -> ~100k events, safe in 78MB free RAM
    else:
        dur = max(5, min(120, int(duration_s)))
        events = POWER_MODE_EVENTS
        buf_kb = 512   # 512KB/CPU (1.5MB total) -> low-overhead long/deep-sleep capture

    ev_list_str = " ".join(events)
    inst_dir = "/sys/kernel/debug/tracing/instances/lpos_pf"

    try:
        # 1. Start capture in an ISOLATED tracefs instance (NEVER collides with global tracefs or CFS bench!).
        #    Wrapped inside try: so even a start timeout guarantees cleanup!
        start_script = (
            f"set -e; "
            f"T={inst_dir}; "
            f"[ -f /tmp/lpos_trace_timer.pid ] && kill $(cat /tmp/lpos_trace_timer.pid) 2>/dev/null || true; "
            f"rm -f /tmp/lpos_trace_done /tmp/lpos_trace_timer.pid /tmp/lpos_trace.txt /tmp/lpos_procs.txt; "
            f"mkdir -p $T; "
            f"echo 0 > $T/tracing_on; "
            f"echo nop > $T/current_tracer 2>/dev/null || true; "
            f"echo boot > $T/trace_clock 2>/dev/null || true; "
            f"echo {buf_kb} > $T/buffer_size_kb; "
            f"echo 0 > $T/events/enable; "
            f"for e in {ev_list_str}; do [ -f $T/events/$e/enable ] && echo 1 > $T/events/$e/enable; done; "
            f"echo > $T/trace; "
            f"echo 1 > $T/tracing_on; "
            f"nohup sh -c 'sleep {dur}; echo 0 > {inst_dir}/tracing_on 2>/dev/null || true; touch /tmp/lpos_trace_done' "
            f"</dev/null >/dev/null 2>&1 & echo $! > /tmp/lpos_trace_timer.pid; "
            f"echo STARTED"
        )
        rc, out, err = _adb_exec(adb_path, start_script, timeout=10.0)
        if rc != 0 or "STARTED" not in out:
            raise RuntimeError(f"无法启动板端隔离 tracefs 录制: {(err or out).strip()[:200]}")

        # 2. Pure silent sleep on PC host — ZERO ADB packets sent while board runs or deep-sleeps!
        time.sleep(dur + 0.6)

        # Wait for board if it was inside OP-TEE deep sleep (up to 25s extra)
        deadline = time.time() + 25.0
        board_ready = False
        while time.time() < deadline:
            try:
                rc_chk, out_chk, _ = _adb_exec(
                    adb_path,
                    f"if [ -f /tmp/lpos_trace_done ]; then echo DONE; "
                    f"elif [ -d {inst_dir} ]; then echo 0 > {inst_dir}/tracing_on; echo STOPPED; "
                    f"else echo MISSING; fi",
                    timeout=5.0,
                )
                if rc_chk == 0 and "MISSING" in out_chk:
                    raise RuntimeError("板端 tracefs 隔离实例意外消失，录制已中止")
                if rc_chk == 0 and ("DONE" in out_chk or "STOPPED" in out_chk):
                    board_ready = True
                    break
            except RuntimeError:
                raise
            except Exception:
                pass
            time.sleep(0.8)
        if not board_ready:
            raise RuntimeError("录制结束后等待板端唤醒/ADB 恢复超时")

        # 3. Stop, COPY first with `set -e` (NEVER clear before copy succeeds!), snapshot /proc & clocks
        dump_script = (
            f"set -e; "
            f"T={inst_dir}; "
            f"[ -f /tmp/lpos_trace_timer.pid ] && kill $(cat /tmp/lpos_trace_timer.pid) 2>/dev/null || true; "
            f"echo 0 > $T/tracing_on; "
            f"cp $T/trace /tmp/lpos_trace.txt; "
            f"test -s /tmp/lpos_trace.txt; "
            f"rm -f /tmp/lpos_trace_done /tmp/lpos_trace_timer.pid; "
            f"{{ "
            f"for p in /proc/[0-9]*; do "
            f"  pid=${{p#/proc/}}; "
            f"  [ -r \"$p/status\" ] || continue; "
            f"  ppid=$(awk '/^PPid:/{{print $2; exit}}' \"$p/status\" 2>/dev/null); "
            f"  cmd=$(tr '\\0' ' ' < \"$p/cmdline\" 2>/dev/null); "
            f"  [ -n \"$cmd\" ] || cmd=$(cat \"$p/comm\" 2>/dev/null); "
            f"  printf 'P\\t%s\\t%s\\t%s\\n' \"$pid\" \"${{ppid:-0}}\" \"$cmd\"; "
            f"  for t in \"$p\"/task/[0-9]*; do "
            f"    tid=${{t##*/}}; "
            f"    tcomm=$(cat \"$t/comm\" 2>/dev/null); "
            f"    [ -n \"$tcomm\" ] && printf 'T\\t%s\\t%s\\t%s\\n' \"$tid\" \"$pid\" \"$tcomm\"; "
            f"  done; "
            f"done; "
            f"}} > /tmp/lpos_procs.txt; "
            f"cat /proc/uptime; "
            f"date +%s"
        )
        rc_d, out_d, err_d = _adb_exec(adb_path, dump_script, timeout=20.0)
        if rc_d != 0:
            raise RuntimeError(f"导出板端 ftrace 失败: {(err_d or out_d).strip()[:200]}")

        lines_d = [ln.strip() for ln in out_d.splitlines() if ln.strip()]
        boot_ns_ref = 0
        real_ns_ref = int(time.time() * 1e9)
        if len(lines_d) >= 1:
            try:
                boot_ns_ref = int(float(lines_d[0].split()[0]) * 1e9)
            except Exception:
                pass

        # Read trace WITHOUT deleting until read succeeds!
        rc_t, trace_text, err_t = _adb_exec(adb_path, "cat /tmp/lpos_trace.txt", timeout=35.0)
        if rc_t != 0 or not trace_text.strip():
            raise RuntimeError(f"读取 /tmp/lpos_trace.txt 失败或为空: {(err_t or '').strip()[:160]}")
        rc_p, proc_text, _ = _adb_exec(adb_path, "cat /tmp/lpos_procs.txt", timeout=10.0)
        if rc_p != 0:
            proc_text = ""

        # Pull LPOS telemetry + events + sleeps + m0 samples in ONE batched call
        sep = "===PF_WAL==="
        _, wal_out, _ = _adb_exec(
            adb_path,
            f"lpos-ctl history 300; echo '{sep}EV'; "
            f"lpos-ctl events 64; echo '{sep}SL'; "
            f"lpos-ctl sleeps 24; echo '{sep}M0'; "
            f"lpos-ctl m0-samples 64",
            timeout=10.0,
        )
        chunks = wal_out.split(sep)
        hist_pts = _parse_json_tail(chunks[0]).get("points", []) if len(chunks) > 0 else []
        ev_list = _parse_json_tail(chunks[1]).get("events", []) if len(chunks) > 1 else []
        sl_list = _parse_json_tail(chunks[2]).get("cycles", []) if len(chunks) > 2 else []
        m0_list = _parse_json_tail(chunks[3]).get("samples", []) if len(chunks) > 3 else []

        raw_bytes, build_meta = build_perfetto_protobuf(
            trace_text=trace_text,
            proc_text=proc_text,
            history_points=hist_pts,
            events=ev_list,
            sleeps=sl_list,
            m0_samples=m0_list,
            boot_ns_ref=boot_ns_ref,
            realtime_ns_ref=real_ns_ref,
        )
        if build_meta["parsed_ftrace_events"] <= 0 or build_meta["ftrace_bundles"] <= 0:
            raise RuntimeError(
                f"ftrace 未解析到有效事件 (parsed={build_meta['parsed_ftrace_events']}, "
                f"unparsed={build_meta['unparsed_lines']})"
            )

        summary = summarize_perfetto_bytes(raw_bytes)
        summary["mode"] = mode
        summary["requested_duration_s"] = dur
        summary["buffer_kb_per_cpu"] = buf_kb
        summary["captured_at"] = datetime.now().isoformat(timespec="seconds")
        summary["telemetry_points"] = build_meta["telemetry_points"]
        summary["m0_real_points"] = build_meta["m0_real_points"]
        summary["m0_annot_points"] = build_meta["m0_annot_points"]
        summary["sleep_slices"] = build_meta["sleep_slices"]
        summary["failed_sleeps"] = build_meta["failed_sleeps"]
        summary["lpos_events"] = build_meta["lpos_events"]
        summary["unparsed_lines"] = build_meta["unparsed_lines"]
        summary["unparsed_samples"] = build_meta["unparsed_samples"]
        summary["kernel_suspend_clock_frozen"] = build_meta["kernel_suspend_clock_frozen"]
        summary["rpm_events"] = (
            build_meta["event_counts"].get("rpm_suspend", 0)
            + build_meta["event_counts"].get("rpm_resume", 0)
        )
        for agg_key in (
            "avg_power_mw", "peak_power_mw", "idle_residency_pct",
            "avg_freq_mhz", "freq_weighted_mhz", "deep_sleep_ratio_pct",
        ):
            summary[agg_key] = build_meta.get(agg_key, 0)

        if out_path is not None:
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_bytes(raw_bytes)
            summary["file"] = str(out_path)

        return raw_bytes, summary
    finally:
        # Fail-safe guarantee: ALWAYS stop timer, free RAM, remove isolated instance & temp files!
        try:
            _adb_exec(
                adb_path,
                f"T={inst_dir}; "
                f"[ -f /tmp/lpos_trace_timer.pid ] && kill $(cat /tmp/lpos_trace_timer.pid) 2>/dev/null || true; "
                f"if [ -d $T ]; then echo 0 > $T/tracing_on 2>/dev/null || true; "
                f"echo 0 > $T/events/enable 2>/dev/null || true; "
                f"echo > $T/trace 2>/dev/null || true; "
                f"echo 1 > $T/buffer_size_kb 2>/dev/null || true; "
                f"rmdir $T 2>/dev/null || true; fi; "
                f"rm -f /tmp/lpos_trace_done /tmp/lpos_trace_timer.pid /tmp/lpos_trace.txt /tmp/lpos_procs.txt",
                timeout=6.0,
            )
        except Exception:
            pass


def main():
    ap = argparse.ArgumentParser(description="RK3506 Native Perfetto (.perfetto-trace) Capture Tool")
    ap.add_argument("--adb", default=DEFAULT_ADB, help="Path to adb executable")
    ap.add_argument("--mode", choices=("full", "power"), default="full",
                    help="full: sched+irq+power (3-30s); power: low-overhead power & cross-sleep (5-120s)")
    ap.add_argument("--duration", type=int, default=10, help="Capture duration in seconds")
    ap.add_argument("-o", "--output", default="", help="Output .perfetto-trace path")
    args = ap.parse_args()

    out_p = Path(args.output) if args.output else Path(
        f"rk3506_{args.mode}_{args.duration}s_{datetime.now().strftime('%H%M%S')}.perfetto-trace"
    )
    print(f"[Perfetto] 启动 {args.mode} 档位录制 ({args.duration}s，录制期间零 ADB 轮询)...")
    _, summary = capture_live_perfetto(args.adb, args.mode, args.duration, out_p)
    print(json.dumps(summary, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
