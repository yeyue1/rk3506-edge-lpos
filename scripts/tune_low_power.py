#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
tune_low_power.py — rk3506-edge-lpos Linux 内核/系统级低功耗可调参数只读审查与受控调优工具.

目标板: RK3506G2 (3×Cortex-A7 @600–1608MHz, 128MB DDR3L, SPI-NAND UBIFS + SD 卡,
无外置 RTC, 无 cpuidle 状态暴露, 无 devfreq, Linux 6.1.118-lp + OP-TEE ARMOFF_DDRPD 深睡).

安全模型 (硬性约束):
  * 默认只读: `audit` / `diff` 只采集并展示, 绝不写板端状态.
  * 由 lpos_powerd 托管的节点 (governor / 上下调频 / CPU hotplug / wake_lock /
    /sys/power/state / 受管外设 dev_pm 节点 / GPIO) 一律拒绝写入, 即使在 --apply 下.
  * 写操作仅在用户显式给出 `--apply --yes` 时发生; 写入前把原值备份到 JSON 文件;
    单个节点写失败只记录并继续, 不中断其余节点.
  * 脚本绝不重启 / 触发深睡 / 改 daemon 配置 / 碰 M0 桥接.

子命令:
  audit            (默认) 只读采集: 当前值 / 建议值 / 风险级别 / 是否 powerd 托管.
  diff             只列出"当前值 != 建议值"的条目.

选项:
  --apply          真正写入建议值 (必须同时给 --yes).
  --yes            确认 --apply; 缺省时 --apply 退化为只读预演 (dry-run).
  --json           机器可读 JSON 输出 (默认人类可读表格).
  --out PATH       把报告写入文件 (默认 stdout).
  --backup-dir DIR 写入前备份原值的目录 (默认脚本目录下 .lp_backups/).
  --adb PATH       adb 可执行文件路径 (默认 E:\\adb\\adb.exe, 可用环境变量 LPOS_ADB 覆盖).
  --serial SERIAL  ADB 序列号 (默认环境变量 LPOS_ADB_SERIAL; 仅一台设备时可省略).
  --local          强制按板端本地模式运行 (直接读本地文件系统).
  --board-json F   复用已有审计快照 JSON (diff/apply 离线分析用).

退出码: 0 正常; 2 调用方式错误; 3 板端连接失败; 4 存在写入失败 (仅 --apply).
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import shlex
import subprocess
import sys
import time
from pathlib import Path
from typing import Optional

TOOL_VERSION = "1.0.0"

# ---------------------------------------------------------------------------
# lpos_powerd 托管节点识别 (这些节点脚本永远不写)
# 依据: linux/daemons/lpos_powerd/src/{state_machine.c, dev_pm.c, main.c},
#       linux/libs/liblpos_hal/src/hal_sys.c 中实际出现的写路径.
# ---------------------------------------------------------------------------
MANAGED_EXACT = {
    # cpufreq governor / 频率上下限 (powerd profile / ECO / powercap 管理)
    "/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor",
    "/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq",
    "/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq",
    "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor",
    "/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq",
    "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq",
    # 深睡 / wakelock (powerd 状态机与 wakelock 熔断管理)
    "/sys/power/state",
    "/sys/power/wake_lock",
    "/sys/power/wake_unlock",
}

MANAGED_REGEX = [
    # CPU hotplug (hal_sys.c cpu_online 写)
    r"^/sys/devices/system/cpu/cpu\d+/online$",
    # USB 设备 runtime PM (dev_pm.c 遍历 /sys/bus/usb/devices 写 control/delay/wakeup)
    r"^/sys/bus/usb/devices/[^/]+/power/(control|autosuspend_delay_ms|wakeup)$",
    # dev_pm.c 登记的平台设备 runtime PM 节点
    r"^/sys/devices/platform/(?:ff4c8000\.ethernet|ff2b0000\.usb2-phy|ff740000\.usb|"
    r"ff780000\.usb|ff700000\.usb|fiq_debugger\.0|ff480000\.mmc|ff488000\.spi|"
    r"ff425000\.uart|ff426000\.uart|ff426000\.i2c|ff427000\.i2c|ff428000\.i2c|"
    r"ff610000\.rga)/power/",
    r"^/sys/bus/iio/devices/iio:device0/power/",
    # GPIO (hal_sys.c GPIO0 控制)
    r"^/sys/class/gpio/",
]

# 受管平台设备名 (用于报告中展示, 与 dev_pm.c 登记顺序一致)
MANAGED_PLATFORM_DEVS = [
    "ff4c8000.ethernet", "ff2b0000.usb2-phy", "ff740000.usb", "ff780000.usb",
    "ff700000.usb", "fiq_debugger.0", "ff480000.mmc", "ff488000.spi",
    "ff425000.uart", "ff426000.uart", "ff426000.i2c", "ff427000.i2c",
    "ff428000.i2c", "ff610000.rga",
]


def is_managed(path: str) -> bool:
    """判断节点是否由 lpos_powerd 托管 (托管节点脚本拒绝写入)."""
    if path in MANAGED_EXACT:
        return True
    for rx in MANAGED_REGEX:
        if re.match(rx, path):
            return True
    return False


# ---------------------------------------------------------------------------
# 可调参数目录
#   id           报告内标识
#   category     分组
#   path         板端节点 (sysfs / proc/sys)
#   kind         sysfs | proc_sys | proc_file | cmdline | module_param
#   recommended  建议值 (None = 仅观察, 不建议改动)
#   risk         low | medium | high | info | n/a
#   writable     脚本在 --apply 下是否允许写 (受管节点强制 False)
#   benefit      低功耗收益说明 (新增收益 / 已有功能覆盖 / 观察项)
#   rationale   风险与取舍说明
#   range_note  可用范围/取值说明
# ---------------------------------------------------------------------------
CHECKS = [
    # ---- CPUFreq / schedutil -------------------------------------------------
    dict(
        id="cpufreq.governor", category="cpufreq", kind="sysfs",
        path="/sys/devices/system/cpu/cpufreq/policy0/scaling_governor",
        recommended=None, risk="n/a", writable=False,
        title="CPUFreq 调频器",
        benefit="已有功能覆盖: lpos_powerd 按 BALANCED/ECO/PERFORMANCE profile 切换",
        rationale="powerd 状态机独占管理; 脚本不得改写, 避免与档位/温控逻辑打架.",
        range_note="available: conservative ondemand userspace powersave performance schedutil",
    ),
    dict(
        id="cpufreq.max_freq", category="cpufreq", kind="sysfs",
        path="/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq",
        recommended=None, risk="n/a", writable=False,
        title="CPU 调频上限 (kHz)",
        benefit="已有功能覆盖: powerd profile / power_cap_max_khz 管理",
        rationale="当前上限被 powerd 钳在 BALANCED 1200MHz; 不由脚本调整.",
        range_note="OPP kHz: 600000 800000 1008000 1200000 1296000 1416000 1512000 1608000",
    ),
    dict(
        id="cpufreq.min_freq", category="cpufreq", kind="sysfs",
        path="/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq",
        recommended=None, risk="n/a", writable=False,
        title="CPU 调频下限 (kHz)",
        benefit="已有功能覆盖: powerd ECO 档位可压到 600MHz",
        rationale="频率下限由 powerd/温控策略决定; 脚本不写.",
        range_note="OPP kHz 同上",
    ),
    dict(
        id="cpufreq.schedutil.rate_limit_us", category="cpufreq", kind="sysfs",
        path="/sys/devices/system/cpu/cpufreq/policy0/schedutil/rate_limit_us",
        recommended="20000", risk="medium", writable=True,
        title="schedutil 调频评估限速 (µs)",
        benefit="新增收益: 拉长 sugov 两次调频之间的最小间隔, 减少调频线程唤醒与频繁升频",
        rationale="当前 10000µs(10ms) 偏积极; 调到 20000µs(20ms) 可降低空闲/轻载时的 "
                  "sugov 唤醒频次, 代价是负载突变时升频响应略慢 (对本板轻载采集场景可接受). "
                  "不建议超过 50000µs, 否则交互式响应明显变差.",
        range_note="单位 µs; 典型 10000–50000",
    ),
    dict(
        id="cpufreq.schedutil.target_load", category="cpufreq", kind="sysfs",
        path="/sys/devices/system/cpu/cpufreq/policy0/schedutil/target_load",
        recommended="90", risk="medium", writable=True,
        title="schedutil 目标负载 (%)",
        benefit="新增收益: 提高目标负载, 让 CPU 在更低频率上承载同等负载, 延迟升频",
        rationale="当前 80; 调到 90 意味着负载超过 90% 才倾向升频, 有利于低频驻留. "
                  "风险: 突发短时负载可能得不到及时提频; 需结合 PELT/频点驻留实测.",
        range_note="整数 1–100",
    ),

    # ---- 调度器 sysctl -------------------------------------------------------
    dict(
        id="kernel.sched_energy_aware", category="sched", kind="proc_sys",
        path="/proc/sys/kernel/sched_energy_aware",
        recommended="1", risk="info", writable=True,
        title="能量感知调度 (EAS)",
        benefit="观察项: 保持开启, 让调度器按能效择核",
        rationale="三核同构, EAS 收益有限; 关闭可能使任务更集中, 不建议改动.",
        range_note="0=关闭 1=开启",
    ),
    dict(
        id="kernel.sched_util_clamp_min", category="sched", kind="proc_sys",
        path="/proc/sys/kernel/sched_util_clamp_min",
        recommended="0", risk="high", writable=True,
        title="UtilClamp 最小利用率钳位 (0–1024)",
        benefit="新增收益(待核实): 当前被钉在 1024(100%), 会阻止频率下探; 核实无用户态依赖后建议归 0",
        rationale="sysctl 缺省应为 0; 板上读到 1024 意味着每个任务的最小利用率被钳到满档, "
                  "理论上会拉高低频驻留难度. 但当前空闲实测仍能驻留 600MHz, 说明该钳位在本 BSP "
                  "上可能未实际生效或被其他逻辑抵消. 改动前必须确认 lpos_bench/用户态未用 "
                  "sched_setattr 依赖该缺省值; 风险级别高, 建议先在测试窗口单独验证.",
        range_note="0–1024 (1024 ≈ 100% 利用率)",
    ),
    dict(
        id="kernel.sched_util_clamp_max", category="sched", kind="proc_sys",
        path="/proc/sys/kernel/sched_util_clamp_max",
        recommended="1024", risk="info", writable=True,
        title="UtilClamp 最大利用率钳位 (0–1024)",
        benefit="观察项: 保持 1024 不限制上限",
        rationale="上限钳位保持满档即可; 如需硬性频率封顶应由 powerd powercap 负责.",
        range_note="0–1024",
    ),
    dict(
        id="kernel.timer_migration", category="sched", kind="proc_sys",
        path="/proc/sys/kernel/timer_migration",
        recommended="0", risk="medium", writable=True,
        title="定时器跨 CPU 迁移",
        benefit="新增收益: 关闭后定时器不再被迁移到空闲核, 减少跨核 IPI 与空闲核被唤醒",
        rationale="默认 1 允许把定时器调度到其他 CPU; 多核空闲时这会唤醒本可深睡的核心. "
                  "设 0 可降低跨核定时器打扰, 代价是定时器在核间分布不够均衡; 本板轻载场景风险可控.",
        range_note="0=关闭 1=开启",
    ),
    dict(
        id="kernel.sched_rt_runtime_us", category="sched", kind="proc_sys",
        path="/proc/sys/kernel/sched_rt_runtime_us",
        recommended="950000", risk="info", writable=True,
        title="RT 调度带宽保护 (µs / 1s)",
        benefit="观察项: 保持内核默认 95%",
        rationale="防止 RT 线程饿死普通任务; 与功耗关系不大, 不建议改动.",
        range_note="默认 950000 (即 950ms/1000ms); -1 关闭带宽保护",
    ),
    dict(
        id="kernel.sched_schedstats", category="sched", kind="proc_sys",
        path="/proc/sys/kernel/sched_schedstats",
        recommended="0", risk="info", writable=True,
        title="调度统计 (schedstats)",
        benefit="观察项: 已关闭, 避免统计开销",
        rationale="编译选项 CONFIG_SCHEDSTATS=y 但运行态为 0, 保持关闭可减少统计计数开销; "
                  "lpos_bench/遥测需要时可临时打开.",
        range_note="0=关闭 1=开启",
    ),

    # ---- 内存 / 回写 ---------------------------------------------------------
    dict(
        id="vm.dirty_writeback_centisecs", category="vm", kind="proc_sys",
        path="/proc/sys/vm/dirty_writeback_centisecs",
        recommended="1500", risk="low", writable=True,
        title="脏页回写周期 (百分之一秒)",
        benefit="新增收益: 把每 5s 一次的定期回写拉长到 15s, 减少回写线程唤醒与存储控制器活动",
        rationale="当前 500(5s); 拉长到 1500(15s) 合并回写, 降低空闲时的周期性 IO 唤醒. "
                  "代价是掉电时丢失的脏页窗口变大; 本板无电池但 WAL 已 fdatasync, 风险低.",
        range_note="单位 centisecs (100=1s); 典型 500–3000",
    ),
    dict(
        id="vm.dirty_expire_centisecs", category="vm", kind="proc_sys",
        path="/proc/sys/vm/dirty_expire_centisecs",
        recommended="2000", risk="low", writable=True,
        title="脏页过期年龄 (百分之一秒)",
        benefit="新增收益: 与回写周期配套, 放宽脏页驻留时间",
        rationale="当前 3000(30s) 已偏宽; 建议 2000(20s) 与 1500 回写周期配套, 避免脏页长期滞留.",
        range_note="单位 centisecs",
    ),
    dict(
        id="vm.laptop_mode", category="vm", kind="proc_sys",
        path="/proc/sys/vm/laptop_mode",
        recommended="1", risk="low", writable=True,
        title="笔记本模式 (合并回写/IO 调度)",
        benefit="新增收益: 开启后内核按批次合并回写与刷脏, 减少存储/总线被频繁唤醒",
        rationale="当前 0; 对 UBIFS/SD 卡场景, laptop_mode=1 可把写操作聚合成批次, 降低空闲 IO 活动. "
                  "风险低, 不影响数据一致性 (仍由 fsync/fdatasync 保证).",
        range_note="0=关闭 1=开启",
    ),
    dict(
        id="vm.swappiness", category="vm", kind="proc_sys",
        path="/proc/sys/vm/swappiness",
        recommended="10", risk="low", writable=True,
        title="换页倾向",
        benefit="观察项: 板上无 swap, 该值当前不生效; 建议调低到 10 以防后续加 swap 倾向过度换页",
        rationale="当前 60; /proc/swaps 缺失且 SwapTotal=0, 运行态无实际影响. 调低属防御性配置.",
        range_note="0–100",
    ),
    dict(
        id="vm.vfs_cache_pressure", category="vm", kind="proc_sys",
        path="/proc/sys/vm/vfs_cache_pressure",
        recommended="100", risk="info", writable=True,
        title="目录项/inode 缓存回收倾向",
        benefit="观察项: 保持 100 内核默认",
        rationale="128MB 内存偏紧, 但 dentry/inode 缓存对路径访问有益; 不建议盲目调高回收压力.",
        range_note="默认 100; 越大越积极回收",
    ),
    dict(
        id="vm.min_free_kbytes", category="vm", kind="proc_sys",
        path="/proc/sys/vm/min_free_kbytes",
        recommended=None, risk="info", writable=True,
        title="保留最低空闲内存 (kB)",
        benefit="观察项: 保持当前值, 不建议脚本调整",
        rationale="值由内核按内存量估算; 调大反而抬升后台回收压力, 保持现状.",
        range_note="kB",
    ),
    dict(
        id="vm.page_cluster", category="vm", kind="proc_sys",
        path="/proc/sys/vm/page-cluster",
        recommended="0", risk="info", writable=True,
        title="Swap 预读页簇大小",
        benefit="观察项: 无 swap, 预读无意义; 置 0 可避免潜在的预读带宽浪费",
        rationale="当前 3 (按 2^3 页预读); 无交换分区时该参数基本不生效, 置 0 为可选清理项.",
        range_note="0–31 (对数页簇)",
    ),

    # ---- printk / 日志 / 控制台 ---------------------------------------------
    dict(
        id="kernel.printk", category="console", kind="proc_sys",
        path="/proc/sys/kernel/printk",
        recommended="4 4 1 7", risk="low", writable=True,
        title="printk 四个日志级别 (console/default/minimum/boot)",
        benefit="新增收益: 控制台日志级别从 7(debug) 降到 4(warning), 显著减少睡眠/唤醒期间 UART 刷屏活动",
        rationale="当前 7 4 1 7, 控制台会输出 debug/info 级消息, 在唤醒路径上产生 UART 发送活动与 "
                  "中断. 把控制台级降到 4(WARNING) 可切断大部分控制台流量; 默认/最低/启动级保持. "
                  "代价: 现场排查时看不到 INFO/DEBUG 日志, 需要时可再调回. 持久化建议走 cmdline "
                  "loglevel=4 或 /etc/sysctl.d, 运行态写入仅本次开机有效.",
        range_note="四个整数 0–7: console_loglevel, default_msg_level, minimum_level, boot_level",
    ),
    dict(
        id="kernel.printk_devkmsg", category="console", kind="proc_sys",
        path="/proc/sys/kernel/printk_devkmsg",
        recommended="ratelimit", risk="info", writable=True,
        title="dmesg 控制台限速策略",
        benefit="观察项: 保持 ratelimit, 防止日志风暴",
        rationale="当前 ratelimit; 不建议改成 on (不过滤) 或 off.",
        range_note="ratelimit | on | off",
    ),
    dict(
        id="kernel.printk_ratelimit", category="console", kind="proc_sys",
        path="/proc/sys/kernel/printk_ratelimit",
        recommended="10", risk="info", writable=True,
        title="printk 限速间隔 (条/秒)",
        benefit="观察项: 可适度放宽限速, 避免同类告警被丢弃; 与功耗关系次要",
        rationale="当前 5; 仅建议在需要保留诊断信息时调整, 不作为功耗优化项.",
        range_note="秒",
    ),
    dict(
        id="module.printk.console_suspend", category="console", kind="module_param",
        path="/sys/module/printk/parameters/console_suspend",
        recommended="Y", risk="info", writable=False,
        title="挂起时暂停控制台",
        benefit="已有功能覆盖: 已为 Y, 深睡期间控制台被挂起",
        rationale="保持现状; 该参数为模块参数, 部分构建下只读, 脚本不写.",
        range_note="Y/N",
    ),
    dict(
        id="kernel.perf_event_paranoid", category="kernel", kind="proc_sys",
        path="/proc/sys/kernel/perf_event_paranoid",
        recommended=None, risk="info", writable=True,
        title="perf 事件权限等级",
        benefit="观察项: 与功耗无关, 保持系统默认",
        rationale="空值表示内核默认; 不建议在产品板上放开 perf 权限.",
        range_note="-1–3",
    ),

    # ---- 电源管理全局开关 -----------------------------------------------------
    dict(
        id="power.pm_debug_messages", category="pm", kind="sysfs",
        path="/sys/power/pm_debug_messages",
        recommended="0", risk="info", writable=True,
        title="PM 调试消息",
        benefit="观察项: 已关闭, 避免 PM 路径打印",
        rationale="当前 0; 保持关闭, 调试 suspend 路径时才临时打开.",
        range_note="0=关闭 1=开启",
    ),
    dict(
        id="power.pm_print_times", category="pm", kind="sysfs",
        path="/sys/power/pm_print_times",
        recommended="0", risk="info", writable=True,
        title="PM 时序统计打印",
        benefit="观察项: 已关闭",
        rationale="当前 0; 保持关闭.",
        range_note="0=关闭 1=开启",
    ),
    dict(
        id="power.sync_on_suspend", category="pm", kind="sysfs",
        path="/sys/power/sync_on_suspend",
        recommended="1", risk="info", writable=True,
        title="挂起前刷脏",
        benefit="观察项: 保持开启, 保证掉电安全",
        rationale="与功耗无关, 属数据安全开关; 不建议关闭.",
        range_note="0=关闭 1=开启",
    ),
    dict(
        id="power.pm_async", category="pm", kind="sysfs",
        path="/sys/power/pm_async",
        recommended="1", risk="info", writable=True,
        title="异步设备挂起/恢复",
        benefit="观察项: 保持开启, 缩短深睡进入/退出的串行等待",
        rationale="当前 1; 异步 PM 可缩短 suspend late/noirq 阶段时延, 保持.",
        range_note="0=关闭 1=开启",
    ),

    # ---- 热管理 -------------------------------------------------------------
    dict(
        id="thermal.zone0.policy", category="thermal", kind="sysfs",
        path="/sys/class/thermal/thermal_zone0/policy",
        recommended=None, risk="info", writable=False,
        title="内核热管理 governor",
        benefit="已有功能覆盖: 软件温控由 lpos_powerd 在 65°C/55°C 滞回处理; 内核 step_wise 未绑定冷却器",
        rationale="thermal_zone0 为 soc-thermal, policy=step_wise, 但 sustainable_power/k_pu/k_i 均为 0, "
                  "无真实冷却设备绑定; 实际过温保护走 powerd 软件温控. 脚本不改写内核热策略.",
        range_note="available: step_wise / power_allocator (若编译)",
    ),
    dict(
        id="thermal.zone0.trip0", category="thermal", kind="sysfs",
        path="/sys/class/thermal/thermal_zone0/trip_point_0_temp",
        recommended=None, risk="info", writable=False,
        title="critical trip 点 (m°C)",
        benefit="观察项: 硬件 critical 保护阈值 115°C, 保持",
        rationale="仅硬件保护跳闸点; 软件温控阈值在 powerd 配置 (65000/55000 m°C).",
        range_note="m°C; 类型 critical,  hyst 2000m°C",
    ),

    # ---- 存储 / 外设 runtime PM ----------------------------------------------
    dict(
        id="mmc0.runtime_control", category="storage", kind="sysfs",
        path="/sys/bus/mmc/devices/mmc0:2109/power/control",
        recommended="auto", risk="info", writable=False,
        title="SD/MMC 控制器 runtime PM",
        benefit="已有功能覆盖: 当前 auto 且 runtime_status=suspended, 属正常低功耗状态",
        rationale="mmc0 已自动挂起; 该路径虽不在 powerd 显式登记列表, 但运行态已最优, 脚本不写.",
        range_note="auto | on | off",
    ),
    dict(
        id="mmc0.autosuspend_delay_ms", category="storage", kind="sysfs",
        path="/sys/bus/mmc/devices/mmc0:2109/power/autosuspend_delay_ms",
        recommended="3000", risk="info", writable=True,
        title="MMC 自动挂起延迟 (ms)",
        benefit="观察项: 当前 3000ms, 保持即可",
        rationale="过短会导致频繁上下电, 过长则设备长期耗电; 3s 对轻载场景合理.",
        range_note="毫秒",
    ),
    dict(
        id="workqueue.power_efficient", category="pm", kind="module_param",
        path="/sys/module/workqueue/parameters/power_efficient",
        recommended="N", risk="info", writable=True,
        title="工作队列能效调度",
        benefit="观察项: 保持 N; 开启后 worker 倾向找空闲核, 反而可能唤醒空闲核心",
        rationale="当前 N; 在 3 核同构 + 空闲即深睡的策略下, 保持默认 N, 避免 worker 跨核唤醒.",
        range_note="Y/N",
    ),

    # ---- debugfs 调度调试项 (只读观察, 不建议运行态改动) -------------------------
    dict(
        id="debug.sched.latency_ns", category="sched", kind="sysfs",
        path="/sys/kernel/debug/sched/latency_ns",
        recommended=None, risk="info", writable=False,
        title="调度目标延迟 (ns)",
        benefit="观察项: debugfs 调度 tunable, 保持内核默认",
        rationale="调试节点, 改动影响调度粒度, 不纳入自动调优.",
        range_note="ns",
    ),
    dict(
        id="debug.sched.min_granularity_ns", category="sched", kind="sysfs",
        path="/sys/kernel/debug/sched/min_granularity_ns",
        recommended=None, risk="info", writable=False,
        title="最小调度粒度 (ns)",
        benefit="观察项: debugfs 调度 tunable, 保持默认",
        rationale="调试节点, 不纳入自动调优.",
        range_note="ns",
    ),
    dict(
        id="debug.sched.migration_cost_ns", category="sched", kind="sysfs",
        path="/sys/kernel/debug/sched/migration_cost_ns",
        recommended=None, risk="info", writable=False,
        title="任务迁移成本 (ns)",
        benefit="观察项: debugfs 调度 tunable, 保持默认",
        rationale="影响任务在核间迁移的代价权衡, 不纳入自动调优.",
        range_note="ns",
    ),
    dict(
        id="debug.sched.wakeup_granularity_ns", category="sched", kind="sysfs",
        path="/sys/kernel/debug/sched/wakeup_granularity_ns",
        recommended=None, risk="info", writable=False,
        title="唤醒粒度 (ns)",
        benefit="观察项: debugfs 调度 tunable, 保持默认",
        rationale="影响唤醒抢占阈值, 不纳入自动调优.",
        range_note="ns",
    ),
]

# 仅观察、不进写入候选的上下文采集项 (不出现在建议清单中)
CONTEXT_PATHS = {
    "cmdline": "/proc/cmdline",
    "uname": "/proc/version",
    "uptime": "/proc/uptime",
    "loadavg": "/proc/loadavg",
    "available_governors": "/sys/devices/system/cpu/cpufreq/policy0/scaling_available_governors",
    "opp_freqs": "/sys/devices/system/cpu/cpufreq/policy0/scaling_available_frequencies",
    "cpu_online": "/sys/devices/system/cpu/online",
    "meminfo": "/proc/meminfo",
}


# ---------------------------------------------------------------------------
# 板端传输层: 本地直读 / ADB shell
# ---------------------------------------------------------------------------
class Board:
    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.mode = "local"
        self.adb = args.adb or os.environ.get("LPOS_ADB") or r"E:\adb\adb.exe"
        self.serial = args.serial or os.environ.get("LPOS_ADB_SERIAL") or ""
        if not args.local and not self._looks_like_local():
            self.mode = "adb"
        if self.mode == "adb":
            self._check_adb()

    @staticmethod
    def _looks_like_local() -> bool:
        # Windows 主机必然走 ADB; Linux 板端存在 /sys/devices/system/cpu 即本地.
        if sys.platform.startswith("win"):
            return False
        return Path("/sys/devices/system/cpu").exists()

    def _adb_base(self) -> list[str]:
        cmd = [self.adb]
        if self.serial:
            cmd += ["-s", self.serial]
        return cmd

    def _check_adb(self) -> None:
        try:
            res = subprocess.run(self._adb_base() + ["devices"], capture_output=True,
                                 text=True, timeout=10)
        except (OSError, subprocess.TimeoutExpired) as e:
            sys.stderr.write(f"[tune] 无法调用 adb: {e}\n")
            sys.exit(3)
        lines = [l for l in res.stdout.splitlines()[1:] if l.strip()]
        if not any("\tdevice" in l for l in lines):
            sys.stderr.write(f"[tune] 未发现已连接的 ADB 设备: {res.stdout.strip()}\n")
            sys.exit(3)

    def run_shell(self, script: str, timeout: int = 30) -> str:
        if self.mode == "local":
            # 板端本地: 直接交给 /bin/sh 执行 (只读采集脚本)
            res = subprocess.run(["sh", "-s"], input=script, capture_output=True,
                                 text=True, timeout=timeout)
            return res.stdout
        res = subprocess.run(self._adb_base() + ["shell", "sh", "-s"],
                             input=script.replace("\r\n", "\n"),
                             capture_output=True, text=True, encoding="utf-8",
                             errors="replace", timeout=timeout)
        if res.returncode != 0:
            sys.stderr.write(f"[tune] adb shell rc={res.returncode}: {res.stderr.strip()}\n")
        return res.stdout

    def read_path(self, path: str) -> Optional[str]:
        """读取节点内容; 不存在/读不到返回 None."""
        if self.mode == "local":
            try:
                return Path(path).read_text(encoding="utf-8", errors="replace").strip()
            except OSError:
                return None
        out = self.run_shell(
            f'if [ -e "{path}" ]; then cat "{path}"; else echo __ABSENT__; fi\n'
        ).strip()
        if not out or out == "__ABSENT__":
            return None
        return out

    def write_path(self, path: str, value: str) -> tuple[bool, str]:
        """写入节点; 返回 (成功, 说明). 仅在 --apply --yes 下被调用."""
        if self.mode == "local":
            try:
                Path(path).write_text(value, encoding="utf-8")
                return True, "ok"
            except OSError as e:
                return False, str(e)
        # ADB: 用 printf 避免 echo 对转义符的处理差异; 先写再回读校验.
        safe_val = shlex.quote(value)
        script = (
            f'printf %s {safe_val} > "{path}" 2>/dev/null && '
            f'if [ -e "{path}" ]; then cat "{path}"; else echo __ABSENT__; fi\n'
        )
        out = self.run_shell(script, timeout=15).strip()
        if out == "__ABSENT__" or out == "":
            return False, "write returned absent/empty"
        if out.split()[0] != value.split()[0]:
            return False, f"read-back mismatch: got {out!r} want {value!r}"
        return True, "ok"


# ---------------------------------------------------------------------------
# 审计采集
# ---------------------------------------------------------------------------
def _norm(v: Optional[str]) -> str:
    if v is None:
        return ""
    return re.sub(r"\s+", " ", v.strip())


def _norm_first(v: Optional[str]) -> str:
    n = _norm(v)
    return n.split()[0] if n.split() else ""


def collect_context(board: Board) -> dict:
    ctx: dict = {}
    for key, path in CONTEXT_PATHS.items():
        ctx[key] = board.read_path(path)
    # 唤醒源头部 (只读观察)
    if board.mode == "adb":
        ws = board.run_shell("head -15 /sys/kernel/debug/wakeup_sources 2>/dev/null\n")
    else:
        try:
            ws = Path("/sys/kernel/debug/wakeup_sources").read_text(errors="replace")[:2000]
        except OSError:
            ws = ""
    ctx["wakeup_sources_head"] = ws.strip()
    # Top IRQ 计数 (累计值, 只读观察; 单位时间速率由 telemetryd 差分统计)
    if board.mode == "adb":
        irq = board.run_shell("cat /proc/interrupts 2>/dev/null | head -25\n")
        svc = board.run_shell("ls /etc/init.d/ 2>/dev/null\n")
    else:
        try:
            irq = Path("/proc/interrupts").read_text(errors="replace")[:2000]
        except OSError:
            irq = ""
        try:
            svc = "\n".join(p.name for p in Path("/etc/init.d").iterdir())
        except OSError:
            svc = ""
    ctx["interrupts_head"] = irq.strip()
    ctx["init_services"] = svc.strip()
    ctx["ps_note"] = ("irqbalance / dbus / dhcpcd / sshd / syslogd / klogd / udevd 等后台服务"
                      "属用户态范畴, 本工具不管理; 产品化裁剪时可单独评估.")
    return ctx


def audit(board: Board) -> dict:
    items: list[dict] = []
    for chk in CHECKS:
        path = chk["path"]
        current = board.read_path(path)
        managed = is_managed(path)
        recommended = chk["recommended"]

        if current is None:
            status = "na"
        elif managed:
            status = "managed"
        elif recommended is None:
            status = "info"
        elif _norm_first(current) == _norm_first(str(recommended)):
            status = "ok"
        else:
            status = "suggested"

        items.append({
            "id": chk["id"],
            "category": chk["category"],
            "title": chk["title"],
            "path": path,
            "kind": chk["kind"],
            "current": current,
            "recommended": recommended,
            "risk": chk["risk"],
            "managed_by_powerd": managed,
            "writable": chk["writable"] and not managed,
            "status": status,
            "benefit": chk["benefit"],
            "rationale": chk["rationale"],
            "range_note": chk["range_note"],
        })

    return {
        "tool": "tune_low_power.py",
        "tool_version": TOOL_VERSION,
        "timestamp": datetime.datetime.now().isoformat(timespec="seconds"),
        "mode": board.mode,
        "read_only": True,
        "board": {
            "serial": board.serial if board.mode == "adb" else "local",
        },
        "context": collect_context(board),
        "items": items,
    }


def filter_suggested(report: dict, include_ok: bool = False) -> list[dict]:
    out = []
    for it in report["items"]:
        if it["status"] == "suggested":
            out.append(it)
        elif include_ok and it["status"] == "ok":
            out.append(it)
    return out


# ---------------------------------------------------------------------------
# 输出渲染
# ---------------------------------------------------------------------------
STATUS_CN = {
    "ok": "已达标", "suggested": "建议调整", "managed": "powerd托管",
    "info": "观察项", "na": "节点不存在",
}
RISK_CN = {"low": "低", "medium": "中", "high": "高", "info": "信息", "n/a": "—"}


def render_table(report: dict, diff_only: bool) -> str:
    lines = []
    ctx = report["context"]
    lines.append(f"== tune_low_power v{TOOL_VERSION}  模式={report['mode']}  "
                 f"时间={report['timestamp']}  只读={report['read_only']}")
    lines.append(f"   kernel: {_norm(ctx.get('uname'))[:100]}")
    lines.append(f"   cmdline: {_norm(ctx.get('cmdline'))[:160]}")
    lines.append(f"   online CPU: {_norm(ctx.get('cpu_online'))}  "
                 f"loadavg: {_norm(ctx.get('loadavg'))}")
    lines.append("")
    hdr = f"{'ID':34} {'分类':9} {'当前':16} {'建议':12} {'风险':4} {'状态':9} 说明"
    lines.append(hdr)
    lines.append("-" * 120)
    items = report["items"]
    if diff_only:
        items = [i for i in items if i["status"] == "suggested"]
    for it in items:
        cur = _norm(it["current"]) or "—"
        rec = _norm(it["recommended"]) or "—"
        if len(cur) > 16:
            cur = cur[:15] + "…"
        if len(rec) > 12:
            rec = rec[:11] + "…"
        status = STATUS_CN.get(it["status"], it["status"])
        risk = RISK_CN.get(it["risk"], it["risk"])
        tag = "[托管]" if it["managed_by_powerd"] else ""
        lines.append(f"{it['id']:34} {it['category']:9} {cur:16} {rec:12} {risk:4} {status:9}{tag} {it['title']}")
    lines.append("")
    # 建议清单 (按风险/收益排序)
    suggested = [i for i in report["items"] if i["status"] == "suggested"]
    if suggested:
        risk_order = {"high": 0, "medium": 1, "low": 2, "info": 3}
        suggested.sort(key=lambda i: (risk_order.get(i["risk"], 9), i["id"]))
        lines.append("== 待建议项 (按风险级别排序) ==")
        for it in suggested:
            lines.append(f"  [{RISK_CN.get(it['risk'], it['risk'])}] {it['id']}  "
                         f"{_norm(it['current'])} -> {_norm(it['recommended'])}")
            lines.append(f"        收益: {it['benefit']}")
            lines.append(f"        取舍: {it['rationale']}")
    else:
        lines.append("== 无待建议项 ==")
    lines.append("")
    lines.append("注: 标注 powerd 托管的节点由 lpos_powerd 独占管理, --apply 也不会写入.")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# 受控写入
# ---------------------------------------------------------------------------
def apply_settings(board: Board, report: dict, args: argparse.Namespace) -> dict:
    dry_run = not args.yes
    backup_dir = Path(args.backup_dir)
    if not backup_dir.is_absolute():
        backup_dir = Path(__file__).resolve().parent / backup_dir
    backup_dir.mkdir(parents=True, exist_ok=True)

    # 第一遍: 分类候选节点 ( planned writes / skipped ), 不触碰板端.
    planned: list[dict] = []
    results: list[dict] = []
    for it in report["items"]:
        entry = {"id": it["id"], "path": it["path"], "current": it["current"],
                 "recommended": it["recommended"], "managed": it["managed_by_powerd"],
                 "writable": it["writable"], "status": "skipped"}
        if it["status"] != "suggested":
            entry["note"] = f"status={it['status']}"
            results.append(entry)
            continue
        if it["managed_by_powerd"]:
            entry["note"] = "refused: owned by lpos_powerd"
            results.append(entry)
            continue
        if not it["writable"]:
            entry["note"] = "refused: marked non-writable"
            results.append(entry)
            continue
        if dry_run:
            entry["status"] = "dry_run"
            entry["note"] = "no --yes; 未写入"
            results.append(entry)
            continue
        planned.append((it, entry))

    # 第二遍: 先把原值备份落盘, 然后才逐个写入 (失败记录并继续).
    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    backup_file = backup_dir / f"lp_backup_{stamp}.json"
    backup = {
        "timestamp": datetime.datetime.now().isoformat(timespec="seconds"),
        "dry_run": dry_run,
        "entries": [
            {"id": it["id"], "path": it["path"], "original": it["current"],
             "recommended": it["recommended"]}
            for it, _ in planned
        ],
        "results": results,
    }
    backup_file.write_text(json.dumps(backup, indent=2, ensure_ascii=False), encoding="utf-8")

    for it, entry in planned:
        ok, msg = board.write_path(it["path"], str(it["recommended"]))
        entry["status"] = "applied" if ok else "failed"
        entry["note"] = msg
        # 实时回写备份文件, 记录每个节点的最终状态.
        backup["results"] = results
        backup_file.write_text(json.dumps(backup, indent=2, ensure_ascii=False),
                               encoding="utf-8")

    applied = [r for r in results if r["status"] == "applied"]
    failed = [r for r in results if r["status"] == "failed"]
    skipped = [r for r in results if r["status"].startswith("skipped") or r["status"] == "dry_run"]
    summary = {
        "dry_run": dry_run,
        "backup_file": str(backup_file),
        "applied": len(applied),
        "failed": len(failed),
        "skipped": len(skipped),
        "results": results,
    }
    return summary


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def parse_args(argv: list[str]) -> argparse.Namespace:
    ap = argparse.ArgumentParser(description="RK3506 低功耗内核/系统参数只读审查与受控调优")
    ap.add_argument("command", nargs="?", default="audit", choices=["audit", "diff"],
                    help="audit=只读采集(默认); diff=仅列出建议调整项")
    ap.add_argument("--apply", action="store_true", help="写入建议值 (必须同时给 --yes)")
    ap.add_argument("--yes", action="store_true", help="确认执行 --apply; 缺省为 dry-run")
    ap.add_argument("--json", action="store_true", help="机器可读 JSON 输出")
    ap.add_argument("--out", default="", help="报告输出文件 (默认 stdout)")
    ap.add_argument("--backup-dir", default=".lp_backups", help="写入前备份目录")
    ap.add_argument("--adb", default="", help="adb 可执行文件路径")
    ap.add_argument("--serial", default="", help="ADB 序列号")
    ap.add_argument("--local", action="store_true", help="强制板端本地模式")
    ap.add_argument("--board-json", default="", help="复用已有审计快照 JSON")
    return ap.parse_args(argv)


def main(argv: list[str]) -> int:
    args = parse_args(argv)

    if args.board_json:
        report = json.loads(Path(args.board_json).read_text(encoding="utf-8"))
        board = None
    else:
        board = Board(args)
        report = audit(board)

    report["read_only"] = not (args.apply and args.yes)

    summary = None
    if args.apply:
        if board is None:
            sys.stderr.write("[tune] --apply 需要实时板端, 不能复用 --board-json\n")
            return 2
        summary = apply_settings(board, report, args)
        report["apply_summary"] = summary

    if args.json:
        text = json.dumps(report, indent=2, ensure_ascii=False)
    else:
        text = render_table(report, diff_only=(args.command == "diff"))
        if summary:
            text += (f"\n== apply 汇总: 写入 {summary['applied']} 失败 {summary['failed']} "
                     f"跳过 {summary['skipped']} 备份 {summary['backup_file']}\n")
            if summary["failed"]:
                text += "失败节点:\n"
                for r in summary["results"]:
                    if r["status"] == "failed":
                        text += f"  - {r['id']} {r['path']}: {r['note']}\n"

    if args.out:
        out = Path(args.out)
        if not out.is_absolute():
            out = Path(__file__).resolve().parent / out
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(text, encoding="utf-8")
        print(f"[tune] 报告已写入 {out}")
    else:
        print(text)

    if summary and summary["failed"]:
        return 4
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
