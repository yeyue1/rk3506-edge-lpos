# `rk3506-edge-lpos` v3.3.0 系统架构设计文档

> **目标平台**：Rockchip RK3506G2 开发板（QFN128：3×Cortex-A7 @ 600–1608 MHz + 1×Cortex-M0 @ 187.5 MHz，片内集成 128 MB DDR3L，256 MB SPI-NAND UBIFS，GMAC0 RMII `YT8512B` 百兆以太网口，USB0 OTG/ADB + USB1 Host，RGA2 2D 加速，无屏/无外部 RTC）。

---

## 1. 全栈异构低功耗系统总览

`rk3506-edge-lpos` 横跨 **Cortex-M0 32KB 片上 SRAM Tickless 裸机值守**、**Cortex-A7 Linux 6.1 电源/调度/外设协同框架**、**掉电安全二进制 WAL 时序库** 与 **PC 端实时 Web 可观测控制台** 四层架构：

```mermaid
flowchart TB
    subgraph PC["PC Host Console (Python 3.11 + HTML5/Canvas/SSE)"]
        WEB["Web UI v3.2 (host/web/*)\nDVFS/温控/PELT/BatteryStats/Doze/dev_pm/BlackBox"]
        SRV["server.py (127.0.0.1:8765)\nADB 桥接 + 计划深睡区分 + REST/SSE + Perfetto"]
        WEB <-->|"HTTP REST / SSE"| SRV
    end

    subgraph A7["Cortex-A7 × 3 (Linux 6.1.118-lp, ARMOFF_DDRPD)"]
        CTL["lpos-ctl CLI & lpos_bench 压测引擎"]
        PWR["lpos_powerd (epoll)\n状态机 / AUTO_DOZE / CLOCK_BOOTTIME JobScheduler\nWakelock 熔断 / 温控最高优先 / dev_pm / M0 桥接去重"]
        TEL["lpos_telemetryd (epoll)\n遥测聚合 / BatteryStats / 归一化 Wakeup Storm / BlackBox"]
        LIB_HAL["liblpos_hal\nCPUFreq / Hotplug / vdd_arm / TSADC(有效位) / PELT / EM / M0 严格流解析"]
        LIB_TSDB["liblpos_tsdb\nflock + CRC32 + 仅截断已确认断尾 + 跨段 fdatasync + SD→UBIFS 降级"]
        LIB_CORE["liblpos_core\nINI 配置 / 轮转日志 / CLOCK_BOOTTIME / 原子 IPC"]

        CTL <-->|"Unix Socket"| PWR
        CTL <-->|"Unix Socket"| TEL
        TEL <-->|"Unix Socket"| PWR
        PWR --> LIB_HAL
        PWR --> LIB_TSDB
        TEL --> LIB_HAL
        TEL --> LIB_TSDB
    end

    subgraph HW["RK3506G2 硬件与 OP-TEE v2.10 层"]
        OPTEE["OP-TEE TrustZone\nARMOFF_DDRPD + LOG_CLK_ALIVE + GPLL_ALIVE\n多源唤醒: GPIO0 / UART0 / USB0_DET / USB1_DET / 15s PMU兜底"]
        PERIPH["动态外设 Runtime PM\nGMAC0 eth0 / USB1 Host / RGA2 / SDMMC / SPI-NAND"]
        TSADC["硬件 TSADC (0xFF65002C) & SARADC (8ch)"]
        WAL[("WAL 存储\n/mnt/sdcard/lpos/tsdb\n↓ 自动降级\n/userdata/lpos/tsdb")]
    end

    subgraph M0["Cortex-M0 (32KB 片上 SRAM @ 0xFFF84000)"]
        M0_RTC["tickless_rtc.c\n32.768 kHz TIMER3 64位 RTC\n相位对齐 Tickless TIMER4 (零 1kHz SysTick)"]
        M0_SENS["sensor_engine.c\n直读 TSADC (ARMED 跳过防挂死)\n48槽环 + boot_id/sample_seq + 幂等 ACK"]
        M0_WAKE["wake_ctrl.c\nGPIO0_B7 INPUT+PULL_UP 上升沿硬件唤醒"]
        M0_CODEC["proto_codec.c\nCRC16-CCITT v3 帧编解码"]
        M0_RTC --> M0_SENS --> M0_WAKE
    end

    SRV <-->|"USB ADB"| CTL
    LIB_HAL <-->|"sysfs / /sys/power/state"| OPTEE
    PWR --> PERIPH
    LIB_TSDB --> WAL
    LIB_HAL <-->|"/dev/ttyRPMSG0 (CRC16 v3)"| M0_CODEC
    M0_WAKE -.->|"GPIO0_B7 IRQ"| OPTEE
```

---

## 2. 核心子系统与工程设计

### 2.1 Cortex-M0 32KB SRAM Tickless 值守 (`firmware/m0_sentinel/`)
- **全片上 SRAM 驻留**：A7 进入 `ARMOFF_DDRPD` 时外部 DDR3L 进入 Self-Refresh，M0 固件全部驻留于 32 KB 片上 TCM SRAM (`0xFFF84000`)；`shmem_publish(0x03B00000)` 仅在启动与收到 A7 RPMsg 请求时写入 DDR，主循环零 DDR 访问。
- **常开 32.768 kHz RTC + 相位对齐 Tickless**：彻底关闭 1 kHz SysTick，改用 `TIMER3`（64 位自由递增 RTC）与 `TIMER4`（硬件周期定时中断 `TIMER4_IRQn=18`，由 `gcd(sample_period, arm_s)` 决定周期，并在收到 `ARM`/`CFG`/`RST` 时强制相位归零，消除相位滞后误差）。
- **TSADC 深睡总线防护与过期温度隔离**：RK3506 的 `TSADC (0xFF65002C)` 位于 `PD_VIO` BIU 之后，深睡时 `PD_VIO` 空闲且 `PCLK_TSADC` 门控。M0 在 `LPOS_M0_FLAG_ARMED` 期间跳过 APB 访问并标记 `SENSOR_STALE`，**绝不**用过期旧温污染 `dT/dt` 基线或触发新告警/唤醒脉冲，同时保留已有高温锁存状态。
- **可靠两阶段交付（`boot_id` + 单调 `sample_seq` + 幂等 ACK）**：48 槽环形缓冲在 `BATCH` 时冻结 `g_batch_last_seq`；`ACK` 严格校验 `batch_id` 且仅允许结算一次，绝不弹出 `sample_seq > g_batch_last_seq` 的新写入样本（即使 48/48 满环期间新样本覆写旧槽，也不会误删新样本）。

### 2.2 `lpos_powerd` 完整电源状态机与安全优先级
```mermaid
stateDiagram-v2
    [*] --> ACTIVE: 启动 (默认 BALANCED)
    ACTIVE --> ECO: profile=ECO 或 AUTO_DOZE 空闲 eco_idle_ms
    ECO --> IDLE_PENDING: AUTO_DOZE 持续空闲 doze_idle_ms
    IDLE_PENDING --> DEEP_DOZE: M0 布防校验通过且无近期到期任务
    DEEP_DOZE --> MAINTENANCE: 唤醒 + 强制撤防 M0 + 批量回传 + 温度复检正常
    DEEP_DOZE --> THERMAL_THROTTLE: 唤醒复检仍超温 (绝不短暂放宽频点!)
    MAINTENANCE --> IDLE_PENDING: 维护窗口结束 (指数退避)
    ACTIVE --> THERMAL_THROTTLE: 有效温度 >= 65.0°C (最高优先级)
    ECO --> THERMAL_THROTTLE: 有效温度 >= 65.0°C
    THERMAL_THROTTLE --> ACTIVE: 有效温度 <= 55.0°C (传感器读取失败时保持保护)
```

- **统一深睡布防与显式撤防**：手动与自动深睡共用 M0 布防校验（默认 `require_m0=true`，需外部唤醒时显式使用 `FORCE_EXT`），任一 `PING`/`ARM` 失败立即拒睡；任何唤醒路径（正常/提前 UART/USB/挂起失败）均立即执行 `ARM 0` 撤防并回读确认 `armed_s==0`，防止旧倒计时事后误触发脉冲。
- **温控最高优先级**：`powerd_apply_hw_policy()` 优先检查 `thermal_throttled`，`PWR_DEEP_DOZE` 独立处理绝不穿透至 `ACTIVE`；`hal_sys` 提供 `temp_valid` 位，读传感器失败时保持原保护状态；`lpos_bench` 启动前检查 `thermal_throttled` 并在高温时自动拒跑/止损。
- **跨深睡 `CLOCK_BOOTTIME` JobScheduler**：全部任务截止时间基于 `CLOCK_BOOTTIME`（含 Linux 挂起时长），`tsdb_flush` 执行真实 `lpos_tsdb_sync()`；若任务剩余时间不足以覆盖最短深睡+恢复开销（`< 5.5s`），`AUTO_DOZE` 自动跳过深睡确保准时执行。
- **动态外设 Runtime PM 与网口统一防抖 (`dev_pm.c`)**：`eth0` 载波采用三态（`1=已连` / `0=断开` / `-1=未知读错`），所有 `ECO` 无网线自动休眠仅走统一周期防抖路径（连续 2 次确认 `carrier==0`，读错归零）；仅自动恢复由 `lpos_powerd` 主动关闭的网口，尊重用户手动 `down`。

### 2.3 掉电安全 WAL 时序库与 BlackBox 飞行记录仪
- **安全修复策略 (`liblpos_tsdb`)**：`pread`/`fdatasync` 透明重试 `EINTR`；介质读错或**段中损坏**（坏 CRC/头后仍有有效数据）保留原文件不动、递增 `corrupt_segments`/`read_errors` 并轮转新段；仅对已确认位于 EOF 的断尾执行 `ftruncate` + 校验 `fdatasync`。跨段轮转前同步旧段，每次 `fdatasync` 与 `close` 均严格检查返回值。
- **原子 BlackBox 归档 (`blackbox.c`)**：依次校验 `ferror`、`fflush`、`fsync`、`fclose` 与 `rename` 全部成功后才发布并清理旧故障包，存储满或同步失败时完整保留已有历史故障包。

### 2.4 RK3506 M0 复位锁存边界条件
- `PMU_INT_MASK_CON (0xFF90000C[2])` 位于常电 `VD_PMU` 域，`scripts/deploy_board.py` 采用经实机验证的安全刷机重启流：`sync` → `devmem 0xff90000c 32 0x00040000` → COM7 FIQ Debugger `fiq` + `reboot`。

### 2.5 v3.3.0 新增子系统与机制

#### 2.5.1 自适应轮询与空闲预测 (`lpos_powerd/idle_poll.c`, `idle_predict.c`)
- **状态映射轮询周期**：`idle_poll_period_ms(power_state, profile, active_ms, idle_ms, deep_ms)` 按当前电源状态选择快/慢/深睡周期——ACTIVE/THERMAL_THROTTLE/MAINTENANCE 用 `active_ms`，ECO/IDLE_PENDING 用 `idle_ms`，DEEP_DOZE 用 `deep_ms`；输出统一钳制在 **200 ms .. 30000 ms** 区间，避免过短唤醒或过长响应延迟。
- **唤醒分类记账**：`idle_poll_record()` 把每次守护进程唤醒归入 TIMER / IPC / SIGNAL / TIMEOUT 四类并累计 `total_ticks`，`idle_poll_format_json()` 输出供 `WAKEUP STATS` IPC 与 Host 面板审计。
- **滑动窗口空闲预测**：`idle_window_hist` 维护至多 `LPOS_IDLE_WINDOW_HIST` 个最近空闲时长样本（环形覆盖、溢出淘汰最旧）；`idle_window_push()` 累加样本，`idle_window_predict_s(min_s, max_s)` 取窗口均值换算秒级预测并钳制到 `[min_s, max_s]`，供深睡/Doze 决策参考；空历史回退到下限 `min_s`。
- **本地扁平配置**：`conf_local.c` 提供 `powerd_conf_u32/i32/bool()`，按键名读取扁平 INI，缺失键返回调用方默认值；与全局 `lpos_config` 互补，守护进程本地参数可独立覆写。

#### 2.5.2 软温控 WARM 档 (`thermal_gov.c`)
- 在原有硬阈值（高温节流 + 滞回释放）之下新增一级 **WARM 预热档**：温度达到 `thermal_warm_mc` 时进入 WARM（轻量限流/降频建议），降到 `thermal_warm_recover_mc` 滞回释放；`thermal_warm_mc == 0` 时档位关闭，回退到 v3.2.0 两级行为。
- **优先级不回归**：硬阈值（`thermal_high_mc`）一旦触发立即压制 WARM 档；传感器读取失败（`temp_valid=0`）时保持既有保护状态，不放宽频点。

#### 2.5.3 功率帽 POWERCAP (`lpos_powerd`)
- `POWERCAP GET` 返回当前 `power_cap_max_khz`；`POWERCAP SET <khz>` 写入频率上限、调用 `powerd_apply_hw_policy()` 下发硬件策略并落一条审计事件。功率帽叠加在档位/调频器策略之上，作为外部限频/热约束的直接接口。

#### 2.5.4 内核证据采集 (`lpos_telemetryd/kernel_evidence.c`)
- 只读聚合三类内核证据：`/proc/stat` CPU 空闲/总 jiffies（计算空闲占比与增量）、`/proc/softirqs` 软中断速率、cpufreq `time_in_state` 最高 OPP 驻留比，以及 suspend_stats 成功/失败计数与失败源。
- 所有源不可读时置 `available=0` 并保持计数归零，**优雅降级不崩溃**；`kernel_evidence_format_json()` 输出结构化 JSON 供 `EVIDENCE` IPC 与 Host 展示。

#### 2.5.5 功耗/频点/挂起熔断 (`lpos_telemetryd/power_guard.c`)
- 基于 evidence 与系统快照，三类连续/回归判定：
  - **FREQ_STUCK_MAX**：频点持续驻留近最高 OPP（≥95%）、低利用率且无持锁，连续 `guard_freq_stuck_ticks` 个采样周期未降频；
  - **SUSPEND_FAIL_SURGE**：`susp_fail_delta` 连续 `guard_suspend_fail_ticks` 个周期递增；
  - **POWER_REGRESSION**：样本数 ≥5、低利用率下，当前功耗 ≥ 基线 EWMA 的 `guard_power_regress_ratio` 倍。
- 告警列表每次评估重置；基线 EWMA 可从持久化文件加载/保存（冷启动无基线时从首样本建立）。`DIAG STATUS` 在原有唤醒诊断 JSON 下嵌套 `guard` 告警段。

#### 2.5.6 TSDB 批量追加与惰性同步 (`liblpos_tsdb`)
- `lpos_tsdb_append_batch()` 一次提交多条不同 `type`/`boot_ms`/载荷的记录，减少逐条系统调用；`lpos_tsdb_sync_if_due(min_interval_ms)` 距上次同步超过周期才执行 `fdatasync`，间隔为 0 时每次强制同步；未到期调用不刷新同步时间戳。
- 断尾 CRC 恢复、段中损坏保留、跨段轮转与介质降级策略保持不变；批量写入不破坏 EOF 断尾可修复性。

#### 2.5.7 Host 功率分析与离线模式 (`host/server.py`)
- 新增只读分析接口 `GET /api/analysis`（聚合空闲占比、频率驻留、中断/软中断率、守护进程占用与上下文切换）；`GET /api/report?format=json|csv` 导出功率分析报告；`GET /api/ctl?cmd=&arg=` 作为通用命令代理转发到 `lpos-ctl`。
- 服务支持 `--offline` 离线模拟模式：不访问板端 ADB，使用内置/缓存快照驱动控制台，便于无板环境演示与回归。
