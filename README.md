# `rk3506-edge-lpos` v3.3.0 — RK3506 异构边缘低功耗操作系统框架

> **硬件目标**：Rockchip RK3506G2 开发板（QFN128：3×Cortex-A7 @ 600–1608 MHz + 1×Cortex-M0 @ 187.5 MHz，片内集成 128 MB DDR3L，256 MB SPI-NAND UBIFS，GMAC0 RMII `YT8512B` 百兆网口，USB0 OTG/ADB + USB1 Host，RGA2 2D 加速，无屏/无外置 RTC）。

`rk3506-edge-lpos` 是一套面向嵌入式 Linux / Android BSP 底层方向的全栈异构低功耗系统工程，覆盖 **Cortex-M0 32KB 片上 SRAM Tickless 裸机值守固件**、**Cortex-A7 Linux 6.1 模块化纯 C11 守护进程与类 Android 电源子系统（Doze / JobScheduler / BatteryStats / Runtime PM / Wakeup Storm / BlackBox）**、**掉电安全二进制 WAL 时序库**、**真实内核调度器压测实验室（PELT / CFS / UtilClamp / Energy Model / Race-to-Idle）** 以及 **零依赖 PC 端实时 Web 可观测与控制控制台**。

---

## 1. 仓库目录结构

```text
rk3506-edge-lpos/
├── common/include/lpos_proto.h         # A7 & M0 共享协议头 v3 (CRC16-CCITT, TSADC 查表, shmem)
├── firmware/m0_sentinel/               # Cortex-M0 32KB 片上 SRAM Tickless 裸机固件
│   ├── include/sentinel.h
│   ├── src/main.c                      # 零 SysTick 事件循环 + RPMsg v3 帧调度 + TIMER4 相位对齐
│   ├── src/tickless_rtc.c              # 常开 32.768 kHz TIMER3 64位 RTC + Tickless TIMER4
│   ├── src/sensor_engine.c             # 直读 TSADC 0xFF65002C + 48槽环 + 序列界定幂等ACK + 过期温度防护
│   ├── src/wake_ctrl.c                 # GPIO0_B7 INPUT+PULL_UP 真实硬件 IRQ 唤醒脉冲
│   ├── src/proto_codec.c               # 零 stdio CRC16-CCITT 帧编解码
│   └── build_m0_sentinel.sh            # 32KB SRAM 链接补丁 + FIT 打包 (amp_lpos_sram.img)
├── kernel_patches/                     # 可移植相对路径内核 DTS 补丁与配置片段
│   ├── rk3506g-evm-nand-v10.dts.patch  # 无屏低功耗 + GMAC0/USB1/RGA2 Runtime PM + 多源唤醒 + 15s PMU 兜底
│   ├── rk3506g-evm-nand-amp-v10.dts.patch  # Linux Kernel Energy Model (8-OPP)
│   ├── rk3506g-evm-nand-amp.dtsi.patch # 开放 TIMER3/TIMER4 32kHz 时钟给 M0
│   ├── lpos_kernel.config.fragment     # SCHED_DEBUG / SCHEDSTATS / UCLAMP / ENERGY_MODEL / SCHEDUTIL / PM_DEBUG
│   └── apply_and_build_kernel.sh       # 严格三态 dry-run 补丁应用与内核构建脚本
├── linux/                              # Cortex-A7 Linux 模块化 C11 工程 (CMake v3.3.0, -Wall -Wextra -Werror)
│   ├── CMakeLists.txt                  # 支持 x86_64 原生 ctest 与 ARMv7 Buildroot 交叉编译
│   ├── libs/liblpos_core/              # 轮转日志、CLOCK_BOOTTIME、INI 配置、原子 Unix Socket IPC
│   ├── libs/liblpos_hal/               # CPUFreq/Hotplug/vdd_arm/TSADC(带有效标志)/SARADC/PELT/EM/M0 严格帧解析
│   ├── libs/liblpos_tsdb/              # 掉电安全 WAL (flock + CRC32 + 仅截断已确认断尾 + 跨段同步 + 介质降级)
│   ├── daemons/lpos_powerd/            # 电源状态机、AUTO_DOZE、JobScheduler、Wakelock 熔断、温控优先、dev_pm；v3.3 自适应轮询 idle_poll/idle_predict、本地配置 conf_local、软温控 WARM 档、功率帽 POWERCAP
│   ├── daemons/lpos_telemetryd/        # 遥测聚合、BatteryStats 归因、归一化 Wakeup Storm、BlackBox；v3.3 telemetry_conf 配置、kernel_evidence 内核证据、power_guard 功耗/频点/挂起熔断
│   ├── cli/lpos_ctl/                   # 统一运维命令行 lpos-ctl
│   ├── tools/lpos_bench/               # 真实重负载压测与调度器实验室 (burn/pelt/cfs/uclamp/race/idle/gov)
│   ├── tests/test_lpos_units.c         # 55 项单元与故障注入 C 测试 (主机 ctest + 板端 ARMv7 双跑)
│   └── config/{lpos.conf,S90lpos}      # 系统配置（默认 m0_arm_sleep_s=10）与 Buildroot SysV 自启脚本
├── host/                               # PC 端实时 Web 可观测与控制控制台 (Python 3.11 + HTML5/SSE，零 pip 依赖)
│   ├── server.py                       # HTTP/REST/SSE 桥接服务 + Perfetto 双模二进制抓包下载 (409 防旧包)
│   ├── perfetto_capture.py             # 隔离 tracefs 实例原生 .perfetto-trace (ftrace+sched+pm+M0+加权频率)
│   └── web/{index.html,style.css,app.js}
├── scripts/
│   ├── build_all.sh                    # 一键编译 M0 SRAM 固件 + 主机 55 项 ctest + ARMv7 全栈
│   ├── deploy_board.py                 # 拉取制品、刷写 /dev/mtd7、安全 FIQ 冷复位并拉起服务
│   ├── run_system_e2e.py               # 14 项板端实机端到端 + COM7 OP-TEE 关联验收脚本
│   ├── run_soak_regression.py          # 自动化长稳回归测试脚本
│   └── calibrate_power_model.py        # 外置功率计/万用表实测功耗线性回归校准工具
└── docs/
    ├── ARCHITECTURE.md                 # 系统架构、状态机与硬件边界条件详解
    ├── PROTOCOL.md                     # v3 协议、AMP 共享内存、WAL 格式与 REST API
    ├── M0_DEEPSLEEP_PROOF.md           # M0 深睡期间 32kHz 持续值守与 GPIO0_B7 实机唤醒证明
    ├── SCHEDULER_LAB.md                # PELT / CFS / UtilClamp / Energy Model / Race-to-Idle 实验报告
    ├── POWER_OPTIMIZATION_V3.3.0.md    # v3.3.0 低功耗优化项、原理与实机空闲量化对比
    └── e2e_verification_report.json    # 实机 14/14 验收原始报告（含构建指纹）
```

---

## 2. 实机验证与数据口径说明

> **数据口径区分**：
> - **硬件实测值**：CPU 频率、`vdd_arm` 电压、A7/M0 片上结温、8 通道 SARADC 电压、OP-TEE `ARMOFF_DDRPD` 深睡时长与 COM7 串口 `wakeup-gpio: gpio0_b7` / `wakeup-pmu: uart0_int` 硬件唤醒日志、Linux 内核 `cfs_rq` PELT 利用率与 `schedstat` 延迟、外设 Runtime PM 驻留比均为真实 RK3506 硬件读取。
> - **模型估算值**：`power_mw_est`、BatteryStats `energy_mj`、PELT/Race-to-Idle 积分能耗 `total_mj` 均基于可校准 DVFS 功耗模型（`power_model.source = "model_estimate"`），尚待接入独立外部功率计（如 INA226/INA228）完成整板实测电流校准。

最新一次同构建实机 14/14 全栈验收结果（含 55/55 板端 ARMv7 单元与故障注入测试、COM7 OP-TEE 硬件唤醒日志关联以及全部 5 个二进制 SHA256 指纹）保存在 [`docs/e2e_verification_report.json`](docs/e2e_verification_report.json)。

---

## 3. 快速上手

### 3.1 编译全栈（M0 + 主机 55 项 ctest + ARMv7）
```bash
bash ~/rk3506-edge-lpos/scripts/build_all.sh ~/rk3506-edge-lpos
```

### 3.2 一键部署到开发板（刷写 `/dev/mtd7` + 安全 FIQ 重启）
```powershell
python rk3506-edge-lpos\scripts\deploy_board.py
# 仅更新 Linux 守护进程、跳过 M0 刷写：
python rk3506-edge-lpos\scripts\deploy_board.py --no-flash-m0
```

### 3.3 运行 14 项实机端到端验收
```powershell
python rk3506-edge-lpos\scripts\run_system_e2e.py
```

### 3.4 启动 PC 端实时 Web 控制台
```powershell
python rk3506-edge-lpos\host\server.py
# 浏览器打开 http://127.0.0.1:8765/
```

### 3.5 板端常用 `lpos-ctl` 指令
```sh
lpos-ctl status                                  # 实时中文总览面板
lpos-ctl profile BALANCED                        # PERFORMANCE | BALANCED | ECO | AUTO_DOZE
lpos-ctl gov schedutil                           # schedutil | ondemand | conservative | performance | powersave
lpos-ctl sleep 10                                # 布防 M0 (默认 10s < 15s PMU 兜底) 并进入 OP-TEE 深睡
lpos-ctl sleep 10 force-ext                      # 允许无 M0 的外部中断唤醒深睡模式
lpos-ctl doze status                             # 查看 AUTO_DOZE 自动休眠与指数退避状态
lpos-ctl job add sensor 30 10 m0_sync            # 添加 CLOCK_BOOTTIME 可延迟合并后台任务
lpos-ctl batterystats top 10                     # 查看类 Android BatteryStats 进程级能耗归因
lpos-ctl diag                                    # 查看采样间隔归一化 Wakeup Storm / IRQ 诊断
lpos-ctl blackbox list                           # 查看低功耗黑匣子故障冻结包
lpos-ctl devpm list                              # 查看 GMAC0/USB/UART0/RGA2/SDMMC/SPI-NAND Runtime PM 与唤醒矩阵
lpos-ctl m0 ping | stats | pulse | batch | shmem # 操作 Cortex-M0 32KB SRAM Tickless 哨兵
```

### 3.6 v3.3.0 新增命令

```sh
lpos-ctl power            # 能耗/能效总览：频率、电压、结温、估算功耗、EM 驻留与内核证据
lpos-ctl power --json     # 同上，输出原始 JSON
lpos-ctl wakeup           # 内核 wakeup_sources 唤醒源明细（活动/事件/唤醒次数、占用时长）
lpos-ctl wakeup --json    # 同上，输出原始 JSON
lpos-ctl powercap GET     # 读取当前频率功率帽（power_cap_max_khz）
lpos-ctl powercap SET 1200000   # 设置频率上限（kHz）并下发硬件策略
lpos-ctl idle             # 空闲轮询/预测与休眠驻留状态
lpos-ctl watch [--json]   # 周期性观察面板
lpos-ctl top              # 进程级 CPU/唤醒占用实时排行
lpos-ctl evidence         # 内核级只读证据（空闲 jiffies、软中断、OPP 驻留、挂起成败）
lpos-ctl wakeup-stats     # 电源守护进程轮询周期与唤醒分类计数（TIMER/IPC/SIGNAL/TIMEOUT）
```

压测工具 `lpos_bench` 新增模式与参数：

```sh
lpos_bench idle [--sec N]           # 空闲基线驻留测量（核对空闲占比/频率驻留/中断率）
lpos_bench gov  [--sec N]           # 调频器对照实验
lpos_bench race --quick             # 快速 Race-to-Idle 压测
lpos_bench race --report report.json # 输出压测报告 JSON
```

### 3.7 v3.3.0 新增配置项

| 配置键 | 所属节 | 默认值 | 范围 / 说明 |
| :--- | :--- | :--- | :--- |
| `log_rate_window_ms` | `[power]` | `1000` | 日志限流统计窗口（ms），0..600000 |
| `log_rate_max_per_window` | `[power]` | `0`（不限流） | 窗口内 INFO/DEBUG 最大条数，0=关闭限流 |
| `log_flush_ms` | `[power]` | `0`（逐条刷盘） | 批量刷盘最小间隔（ms），0..10000 |
| `telemetry_sync_period_s` | `[telemetry]` | `10` | TSDB 同步周期（s），1..300 |
| `telemetry_idle_interval_ms` | `[telemetry]` | `5000` | 空闲遥测采样间隔（ms），500..60000 |
| `batterystats_idle_divisor` | `[telemetry]` | `2` | 空闲进程归因除数，1..10 |
| `evidence_period_ms` | `[telemetry]` | `2000` | 内核证据采样周期（ms），250..30000 |
| `guard_freq_stuck_ticks` | `[telemetry]` | `3` | 高频驻留卡住告警阈值（连续采样数），1..30 |
| `guard_suspend_fail_ticks` | `[telemetry]` | `2` | 挂起失败连续递增告警阈值，1..30 |
| `guard_power_regress_ratio` | `[telemetry]` | `1.8` | 低负载功耗回归倍数，1.1..10.0 |
| `guard_min_util_x10` | `[telemetry]` | `100` | 判定低负载的利用率阈值（×10），0..1000 |
| `tsdb_batch_max_records` | `[telemetry]` | `8` | WAL 批量追加条数，1..64 |

### 3.8 v3.3.0 功能总览

- **严格整数解析**：`lpos_parse_i64()` 拒绝空串、尾随垃圾与溢出；`lpos_read_i64()` 配套文件读取。
- **日志限流与批量刷盘**：INFO/DEBUG 按令牌桶限流并统计丢弃计数；WARN/ERROR 直通；可配置窗口与批量刷盘间隔。
- **WAL 批同步**：`lpos_tsdb_append_batch()` 批量追加、`lpos_tsdb_sync_if_due()` 按周期惰性同步，减少 `fdatasync` 次数。
- **自适应轮询**：`idle_poll_period_ms()` 按电源状态映射轮询周期并钳制在 200..30000 ms；`idle_window` 滑动窗口预测空闲时长。
- **软温控 WARM 档**：硬阈值之下增加一级 WARN 预热限流（默认关闭，`thermal_warm_mc=0`），带滞回释放；硬阈值优先级不回归。
- **功率帽**：`POWERCAP GET/SET` 读写频率上限并下发硬件策略。
- **功耗守护熔断**：`power_guard` 检测高频驻留卡住、挂起失败连续递增、低负载功耗回归三类异常并上报。
- **内核证据**：`kernel_evidence` 只读聚合空闲 jiffies、软中断、OPP 驻留与挂起成败，不可读时优雅降级。
- **Host 控制台**：新增 `/api/analysis` 功耗分析、`/api/report` 报告导出（JSON/CSV）、`/api/ctl` 命令代理；支持 `--offline` 离线模拟模式。
