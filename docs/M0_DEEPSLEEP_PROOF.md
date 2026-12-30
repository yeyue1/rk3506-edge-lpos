# RK3506 异构深睡专项验证报告：Cortex-M0 32 kHz Tickless 持续值守与 GPIO0_B7 真实硬件唤醒

> 实验平台：Rockchip RK3506G2 开发板（QFN128：3×Cortex-A7 + 1×Cortex-M0 32KB SRAM，128MB DDR3L，256MB SPI-NAND）  
> 内核与安全固件：Linux 6.1.118-lp + OP-TEE `v2.10`（`3.13.0-958-g46dcf51e88a`）  
> 原始实验数据：[m0_deepsleep_wakeup_proof.json](m0_deepsleep_wakeup_proof.json) · [e2e_verification_report.json](e2e_verification_report.json)

---

## 一、问题背景与审稿质疑

在 v1.0 实机报告中，A7 进入 OP-TEE `ARMOFF_DDRPD` 深睡约 5 秒后唤醒，但 M0 的 `ticks_s` 在休眠前后保持不变（`290 → 290`、`9243 → 9243`），且当时 DTS 调试兜底超时为 `RKPM_DBG_TIMEOUT_S(5)`。因此旧数据仅能证明 M0 的 **32 KB SRAM 数据保持（Retention）**，不足以证明：

1. 深睡期间 M0 定时器与 CPU 是否持续执行；
2. 深睡期间 M0 是否真实产生新样本；
3. A7 本次唤醒是否真正由 M0 通过 `GPIO0_B7` 硬件触发（而非 OP-TEE 5 秒调试超时兜底）。

---

## 二、芯片级根因排查（5 项实机硬件发现）

结合瑞芯微官方《RK3506 系统待机配置指南 V1.1.0》、OP-TEE `tee.bin` 反汇编以及在 M0 片上 SRAM 埋点记录的深睡态寄存器快照，完整定位了 5 项芯片级机制：

| # | 硬件机制 / 根因 | 实机证据 | 工程解法 |
|---|---|---|---|
| **1** | **SysTick 依赖 187.5 MHz `HCLK_M0`，且 `24M_OSC_DIS` + 无 `LOG_CLK_ALIVE` 会门控 M0 时钟** | `v1.0` 下 `ticks_after == ticks_before`；反汇编 `tee.bin` `0x931e` 确认 `RKPM_LOG_CLK_ALIVE` 控制 `PMU+0x54`（`PMU_CRU_PWR_CON`）bit 0 | 彻底禁用 1 kHz SysTick，切换至常开 32.768 kHz `TIMER3`（64 位自由计时）+ `TIMER4`（M0 NVIC IRQ 18） |
| **2** | **`RKPM_M0_WAKEUP_EN` 暂不支持，且 `LOG_CLK_ALIVE` 不可与 `24M_OSC_DIS` 叠加** | 官方指南明确标明 `RKPM_M0_WAKEUP_EN` 暂不支持；`LOG_CLK_ALIVE | 24M_OSC_DIS` 叠加后 PMU 停在 `0123g4567#38|wfi` | 按官方指南配置 `RKPM_ARMOFF_DDRPD | RKPM_PWM0_CH0_REGULATOR | RKPM_LOG_CLK_ALIVE | RKPM_GPLL_ALIVE | RKPM_PMU_BUS_CLK_HS`（`0x00023204`）+ `RKPM_DBG_CLK_UNGATE | RKPM_DBG_TIMEOUT_S(15)`（`0x00000781`） |
| **3** | **Rockchip `rk_timer` 32 kHz 跨时钟域（CDC）复位延迟与 `MODE` 位语义** | `devmem 0xFF254000/0x08` 现场抓到 `LOAD=0x148` 而 `CURRENT_VALUE=0x16F`（越界漏匹配）；且 `MODE=1`（`0x7`）为单次、`MODE=0`（`0x5`）才是硬件周期自动重载 | 停表后等待 ≥6 个 32 kHz 周期（~183 µs）完成 CDC 复位，启用 `CONTROLREG=0x5` 硬件自动重载并按 `gcd(采样周期, 布防时长)` 设间隔，深睡期间零重编程 |
| **4** | **`TSADC`（`0xFF65002C`）挂载在 `PD_VIO` 总线桥后，`ARMOFF_DDRPD` 期间 `PMU_BIU_IDLE_CON` 置空闲导致 APB 读阻塞** | 单变量 A/B 实验 + 反汇编 `sensor_engine_run_due` `0x2b02` 证实：未访问 `0xFF65002C` 时 1 Hz 连续 4 次唤醒完美触发；一读 `0xFF65002C` 即在 `HREADY=0` 阻塞至 A7 唤醒 | 在 `read_tsadc_raw()` 中检测 `LPOS_M0_FLAG_ARMED` 与 `CRU_CLKGATE_CON21[14]`（`PCLK_TSADC`），深睡布防态跳过 `PD_VIO` 访问，保持纯 SRAM+`PD_BUS`+`VD_PMU` 域无阻塞运行 |
| **5** | **`GPIO0_B7` 需 `INPUT` 模式 + `GPIO0_IOC` 上下拉翻转才能锁存 `INT_RAWSTATUS[15]`** | 实测 `OUTPUT` 模式不触发 Rockchip GPIO v2 边沿检测器；`INPUT` 模式下切换 `0xFF950204` `PULL_DOWN → PULL_UP` 使引脚物理跳变 0V→3.3V 并锁存 `GPIO0->INT_RAWSTATUS` bit 15 | 无需外接跳线，M0 到点后在 `VD_PMU` 域拉高 `GPIO0_B7` 25 ms，直接触发 OP-TEE `RKPM_GPIO0_WAKEUP_EN` |

---

## 三、三档独立深睡实机验收结果（均远小于 15 秒兜底超时）

实验条件：`sample_period = 2s`，DTS 兜底 `RKPM_DBG_TIMEOUT_S(15)`（`timeout_15s`），每次睡前先排空 M0 环形缓冲（确保唤醒后回传的 100% 为深睡期间新产生样本），随后分别布防 **4 秒、6 秒、9 秒**：

| 实验档位 | 布防时长 | OP-TEE 实测 WFI 时长 | A7 `duration_ms` | M0 `m0_elapsed_ms` | M0 Tickless 中断增量 | OP-TEE 串口硬件唤醒源 | 深睡期间独立采样时间戳（`tick_s`） |
|---|---:|---:|---:|---:|---:|---|---|
| **Proof_4s** | 4 s | **5.466 s** | 5646 ms | **5658 ms** | **3 次**（降幅 99.95%） | `wakeup-pmu: gpio0_int` / **`wakeup-gpio: gpio0_b7`** / `irq: 32` | `33, 35, 37`（3 条，等间隔 2 s） |
| **Proof_6s** | 6 s | **6.402 s** | 6556 ms | **6568 ms** | **4 次**（降幅 99.94%） | `wakeup-pmu: gpio0_int` / **`wakeup-gpio: gpio0_b7`** / `irq: 32` | `47, 49, 51`（3 条，等间隔 2 s） |
| **Proof_9s** | 9 s | **8.926 s** | 9086 ms | **9098 ms** | **9 次**（降幅 99.90%） | `wakeup-pmu: gpio0_int` / **`wakeup-gpio: gpio0_b7`** / `irq: 32` | `59, 61, 63, 65`（4 条，等间隔 2 s） |
| **E2E-8** | 6 s | **~6.8 s** | 7037 ms | **7048 ms** | **4 次**（降幅 99.94%） | `wakeup-pmu: gpio0_int` / **`wakeup-gpio: gpio0_b7`** / `irq: 32` | 3 条全部经两阶段 `BATCH/ACK` 落盘 WAL |

### 关键结论

1. **彻底证明 M0 深睡期间真实持续执行**：A7 三核断电与 DDR3L 掉电（`ARMOFF_DDRPD`）期间，M0 每 2 秒准时被 `TIMER4` 从 `WFI` 唤醒，在片上 32 KB SRAM 写入带准确 32.768 kHz 时间戳的连续记录（如 9 秒深睡产生 `59 / 61 / 63 / 65 s` 4 条样本），M0 计时误差相对 A7 仅 **11~12 ms**。
2. **彻底证明 A7 唤醒由 M0 硬件触发**：4 s / 6 s / 9 s 三档唤醒时长均严格跟随 M0 布防时长变化（远早于 `timeout_15s` 兜底），且 OP-TEE 串口原生打印 **`wakeup-pmu: gpio0_int`**、**`wakeup-gpio: gpio0_b7`**、**`wakeup-irq: 32`**。
3. **Tickless 中断降幅达 99.9%+**：唤醒态 3 秒采样周期仅 **0.33 次/秒**（对比原 1 kHz SysTick 减少 **99.97%**）；深睡态采用 `gcd(sample_period, arm_s)` 硬件自动重载，4/6/9 秒深睡仅分别产生 **3 / 4 / 9 次**定时中断。
4. **两阶段 `BATCH/ACK` 可靠传输**：M0 环形缓冲扩容至 48 槽（75% 水位线主动告警），A7 必须先将整批样本落盘 WAL TSDB 并全部成功后再回发 `$ACK,<seq>,<bid>,<cnt>`，M0 收到 ACK 才移动 `ring_tail`，消除断链丢数风险。
5. **工程权衡说明（架构透明度）**：在 RK3506 SoC 上，若需深睡极限静态功耗（整板最低电流），需关闭 `RKPM_LOG_CLK_ALIVE` / `RKPM_GPLL_ALIVE` 并开启 `RKPM_24M_OSC_DIS | RKPM_32K_CLK`（此时 M0 处于 32 KB SRAM Retention 暂停态，由外部中断或 PMU 唤醒）；若需 M0 在 `ARMOFF_DDRPD` 期间自主执行巡检并触发 `GPIO0_B7` 唤醒 A7，则需保持 `LOG_CLK_ALIVE | GPLL_ALIVE | PMU_BUS_CLK_HS` 并避开处于 BIU Idle 的 `PD_VIO` 外设。这两种模式已在 `kernel_patches/rk3506g-evm-nand-v10.dts.patch` 中清晰可配。
