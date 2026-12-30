# v3.3.0 低功耗优化项、原理与实机量化对比

> 适用版本：`rk3506-edge-lpos` v3.3.0（`LPOS_VERSION_STR="3.3.0"`，`LPOS_PROTO_VERSION=3`）。
> 本文数据来自板端空闲窗口采样，原始记录见 [`idle_baseline_v3.2.0.json`](idle_baseline_v3.2.0.json)、[`idle_after_v3.3.0.json`](idle_after_v3.3.0.json)（BALANCED）、[`idle_after_v3.3.0_eco.json`](idle_after_v3.3.0_eco.json)、[`idle_after_v3.3.0_balanced.json`](idle_after_v3.3.0_balanced.json)（BALANCED + idle frequency cap）、[`idle_after_v3.3.0_balanced_cadence.json`](idle_after_v3.3.0_balanced_cadence.json)（再叠加 telemetryd 慢节拍）。实机 14/14 E2E 结论见 [`e2e_verification_report.json`](e2e_verification_report.json)，本文不改动该报告。

## 1. 优化项与原理

### 1.1 自适应轮询周期（`lpos_powerd/idle_poll.c`）
- 守护进程不再按固定 1s 定时器 + 2s epoll 备份超时唤醒，而是按当前电源状态映射轮询周期：ACTIVE / THERMAL_THROTTLE / MAINTENANCE 走快档 `active_ms`，ECO / IDLE_PENDING 走 `idle_ms`，DEEP_DOZE 走 `deep_ms`。
- 输出周期统一钳制在 **200 ms .. 30000 ms**，避免过短唤醒放大空闲功耗、过长引入响应延迟。
- 每次唤醒按 TIMER / IPC / SIGNAL / TIMEOUT 分类记账，供 `WAKEUP STATS` 与 Host 审计空闲唤醒来源。

### 1.2 空闲时长滑动窗口预测（`lpos_powerd/idle_predict.c`）
- `idle_window_hist` 环形维护至多 `LPOS_IDLE_WINDOW_HIST` 个最近空闲时长样本；`idle_window_predict_s(min_s, max_s)` 取窗口均值换算秒级预测并钳制到 `[min_s, max_s]`，空历史回退下限。
- 预测值供深睡 / AUTO_DOZE 决策参考，避免在预期短空闲时贸然进入深睡造成恢复开销。

### 1.3 日志令牌桶限流 + 批量刷盘（`liblpos_core`）
- INFO/DEBUG 按窗口令牌桶限流，超限记录计入 `lpos_log_dropped_count()`；WARN/ERROR 直通不丢弃。
- 可配置限流窗口 `log_rate_window_ms`、窗口最大条数 `log_rate_max_per_window`，以及批量刷盘最小间隔 `log_flush_ms`，减少逐条 `fwrite`/`fsync` 带来的磁盘与唤醒压力。

### 1.4 WAL 批量追加与惰性同步（`liblpos_tsdb`）
- `lpos_tsdb_append_batch()` 一次提交多条不同类型 / `boot_ms` / 载荷的记录，减少逐条系统调用；`lpos_tsdb_sync_if_due(min_interval_ms)` 仅在距上次同步超过周期时执行 `fdatasync`，未到期不刷新时间戳。
- 断尾 CRC 恢复、段中损坏保留、跨段轮转与介质降级策略保持不变。

### 1.5 HAL 热路径 fd 缓存（`liblpos_hal`）
- 热路径 sysfs 句柄缓存，减少重复打开 / 关闭 `/proc`、`/sys` 文件的开销；新增 `lpos_hal_read_thermal_zones()`、`lpos_hal_read_cpufreq_residency()`、`lpos_hal_read_proc_stat()`、`lpos_hal_read_rtc()`，源不可读时返回负值 / 置空并优雅降级。

### 1.6 软温控 WARM 档（`lpos_powerd/thermal_gov.c`）
- 硬阈值之下新增一级 WARM 预热档：达到 `thermal_warm_mc` 进入 WARM（轻量限流），降到 `thermal_warm_recover_mc` 滞回释放；`thermal_warm_mc=0` 时关闭，回退两级行为。
- 硬阈值优先级不回归：超温立即压制 WARM 档；传感器读取失败保持既有保护状态。

### 1.7 功率帽 POWERCAP（`lpos_powerd`）
- `POWERCAP GET/SET` 读写频率上限并下发硬件策略，作为外部限频 / 热约束的直接接口；设置动作落审计事件。

### 1.8 内核证据与功耗熔断（`lpos_telemetryd`）
- `kernel_evidence` 只读聚合空闲 jiffies、软中断率、最高 OPP 驻留比与挂起成败，不可读时降级归零。
- `power_guard` 三类熔断告警：高频驻留卡住（FREQ_STUCK_MAX）、挂起失败连续递增（SUSPEND_FAIL_SURGE）、低负载功耗回归（POWER_REGRESSION），经 `DIAG STATUS` 嵌套 `guard` 段上报。

### 1.9 归因与黑匣子增强
- BatteryStats 对陈旧空闲进程做回收归因；BlackBox 冻结包追加内核证据字段，故障快照信息更完整。

### 1.10 ACTIVE 空闲频率上限 idle frequency cap（`lpos_powerd/state_machine.c`）
- 配置键（`[powerd]`）：`idle_freq_cap_enabled=1`、`idle_freq_cap_khz=600000`、`idle_freq_cap_enter_s=10`、`idle_freq_cap_enter_util_x10=150`、`idle_freq_cap_exit_util_x10=250`。
- 行为：ACTIVE 下（非 PERFORMANCE / AUTO_DOZE、无 bench/wakelock/温控/到期 job）CPU 利用率连续 10s 低于 15% 后进入 cap，把 `scaling_max_freq` ceiling 压到 `min(profile_max, powercap, idle_freq_cap_khz)`；util >25%、任意前台 IPC、wakelock、bench、状态/档位切换、温控触发时立即释放回原上限。
- 可观测：事件码 424 `IDLE_FCAP_ENTER` / 425 `IDLE_FCAP_EXIT`；快照 `power` 段新增 `idle_freq_cap_active`、`idle_freq_cap_khz`、`idle_freq_s`。实机 BALANCED 空闲下 `scaling_max_freq=600000`，估算功耗 206→182 mW；`time_in_state` 600 MHz 档在 20s 窗口新增 611 ticks（约 30%，为 10s 进入等待期 + 生效后的占比）。

### 1.11 只读 IPC 轮询不再重置空闲计时（passive probe）
- 修复：telemetryd 每秒发 `STATUS_JSON` 等只读查询，原先 powerd 在 `handle_client_cmd` 后无条件 `powerd_notify_activity()`，每秒重置 `last_activity_ms` 与空闲 streak，导致 R2 的 `active_idle_slow` 与本轮 idle frequency cap 在真实板端无法进入（仅单测可过）。
- 现 `powerd_cmd_is_passive_probe()` 识别只读命令（`STATUS_JSON`、`PING`、`WAKEUP STATS`、`WAKELOCK LIST`、`AUDIT`、`DOZE STATUS`、`M0 PING/STATS`、`JOB LIST/STATS/SHOW` 等）不再记作前台活动；同时 `eval_active_idle_slow()` 在非 ACTIVE 档（AUTO_DOZE/ECO/PERFORMANCE）只清除慢档状态，不再重置 `last_activity_ms`（修复 AUTO_DOZE 空闲倒计时被 tick 内清零的回归）。

### 1.12 FREQ_STUCK_MAX 误报修正：窗口驻留判据（`lpos_telemetryd/power_guard.c`）
- 原实现用瞬时 `scaling_cur_freq` 判顶频驻留，板载 schedutil 频繁瞬时读到 1200 MHz，而 `time_in_state` 证明 99% 实际驻留在 1008 MHz，造成空载反复误告警。
- 现 `kernel_evidence` 增加近顶 OPP 窗口驻留向量 `win_res[]/win_res_n/win_res_total_ticks`，仅当近顶 OPP（≥95% max）窗口驻留 ≥75% 且低 util、无 wakelock、连续 3 tick 才告警；同时保留 min-pinned 地板与静态 governor（powersave/performance/userspace）排除，并加同类告警 latch（`last_fired_type`/`freq_clear_streak`，恢复后重新武装）。

### 1.13 TSDB 启动竞态修复（`liblpos_tsdb` + `S90lpos`）
- `lpos_tsdb_open()` 对 primary 目录做有限重试（`lpos_tsdb_open_retry_config(max_wait_ms, interval_ms)`，默认 4000 ms / 100 ms），避免启动早期 `/mnt/sdcard` 未挂载即永久退化到 `/userdata/lpos/tsdb`，形成 powerd / telemetryd 双写不同 WAL。
- fallback 目录写 `.tsdb_active_hint`（active_dir + boot_ms，30s 新鲜度窗口），读侧 open 与周期 `read_since()` 检测到新鲜 hint 时热切到实际写入目录并重置游标；`tsdb_hot_failover` 切 fallback 后刷新 hint。
- `linux/config/S90lpos` 在拉起守护进程前 `wait_for_sdcard 10`（比对 `/mnt/sdcard` 与 `/mnt` 的 `st_dev`）。实测部署后 powerd 与 telemetryd 均落 `/mnt/sdcard/lpos/tsdb`（`fallback=0`）。

### 1.14 telemetryd 空闲采样节拍自适应（`lpos_telemetryd/cadence.c`）
- 读取 powerd `STATUS_JSON` 的 `active_idle_slow` / `bench_active`，结合本地 wakelock、告警与利用率判定活跃；连续 `idle_enter_ticks`（默认 3）个 tick 处于 ACTIVE 空闲慢档时把 observer 采样周期从 1s 拉长到 `idle_sample_interval_ms`（默认 3000ms，0 关闭），检测到活跃立即恢复 1s。
- 配置键：`[telemetry] idle_sample_interval_ms=3000`、`idle_enter_ticks=3`；快照 `observer` 新增 `cadence_slow`、`idle_slow_streak`、`active_idle_slow`、`bench_active`（`cur_interval_ms` 反映实际生效间隔）。证据统计按实际 elapsed jiffies 归一化，慢采样不影响窗口口径；主循环 `epoll_wait` 2s 兜底且可被 IPC/信号打断，不延迟任务到期。

## 2. 实机空闲量化对比

采样窗口约 20s，指标口径：CPU 占用为占单核百分比；上下文切换为自愿切换次数/秒；中断为 `/proc/interrupts` 归一化速率。

| 指标 | v3.2.0 基线 | v3.3.0 BALANCED | v3.3.0 ECO | v3.3.0 BALANCED + idle cap（20s 窗口） | v3.3.0 BALANCED + idle cap + telemetryd 慢节拍（20s 窗口） |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `lpos_powerd` 占单核 (%) | 1.09 | 1.09 | **0.34** | 0.74 | **0.35** |
| `lpos_powerd` 自愿上下文切换 (/s) | 19.12 | 19.03 | **3.45** | 12.78 | **3.65** |
| `lpos_telemetryd` 占单核 (%) | 3.07 | 3.27 | **0.84** | 4.36 | **1.68** |
| `lpos_telemetryd` 自愿上下文切换 (/s) | 17.93 | 18.23 | **3.94** | 18.23 | **5.77** |
| 系统总 IRQ (/s) | 148.36 | 142.23 | **39.92** | 138.06 | **72.64** |
| SARADC（IRQ 71）(/s) | 15.85 | 15.85 | **2.76** | 12.68 | 见报告 |
| `time_in_state` 600 MHz 占比 | ~0 | ~0 | 主导 | ≈30% | **100%**（2026/2026 ticks） |

要点解读：
- **ECO 档收益最显著**：两个守护进程占核与上下文切换均下降约一个数量级，系统总中断率由 ~148/s 降至 ~40/s，SARADC 中断由 15.85/s 降至 2.76/s。
- **BALANCED 档基本持平**：powerd 占用与中断率略降；telemetryd 占核（3.27%）与上下文切换（18.23/s）略高于基线（3.07% / 17.93/s），主要为 v3.3 新增证据采集与熔断巡检带来的固定开销，需在后续版本通过拉长空闲采样间隔进一步回收。
- 时间驻留：ECO 窗口内 CPU 主要驻留 600 MHz；BALANCED 窗口驻留 1008 MHz / 1200 MHz 区间。

## 3. 落地现状（含未落地项）

- **自适应轮询**：ECO / IDLE_PENDING / DEEP_DOZE 周期已按状态自适应；ACTIVE 档已落地轻载慢 tick（`active_idle_slow`，2s）、空闲频率上限 `idle_freq_cap`（600 MHz）以及 telemetryd 采样节拍自适应（空闲时 1s→3s，活跃即恢复）。叠加后 BALANCED 空闲实测：`time_in_state` 窗口 100% 驻留 600 MHz、telemetryd 占核 4.36→1.68%、系统总 IRQ 138→72.64/s。
- **深睡失败熔断**：`power_guard` 的 SUSPEND_FAIL_SURGE 已落地为连续递增告警；目前只上报告警，**尚未联动自动恢复动作**（如撤防、降频、重试策略）。
- **功耗回归基线**：基线 EWMA 可从持久化文件加载/保存；冷启动无基线时从首样本建立。
- **估算口径**：`power_mw_est`、BatteryStats `energy_mj` 仍为模型估算值，未接入外部功率计实测校准。

## 4. 未完成建议（后续轮次）

1. **ACTIVE 档负载自适应**：powerd 侧已落地 `active_idle_slow` 与 `idle_freq_cap`；下一步为 telemetryd 采样节拍跟随 `active_idle_slow` 拉长（`idle_sample_interval_ms`），并保持 JobScheduler 到期精度不受影响。
2. **熔断联动恢复**：FREQ_STUCK_MAX / SUSPEND_FAIL_SURGE / POWER_REGRESSION 告警后，增加可配置的自动缓解动作（降频、撤防、延迟重试），并在恢复后自动复位。
3. **外部功率计校准**：接入 INA226/INA228 类功耗计，对 DVFS 功耗模型底座 / 每核系数做整板实测回归，替换 `model_estimate` 口径。
4. **遥测开销回收**：在 BALANCED 档拉长空闲证据 / BatteryStats 采样间隔，降低固定巡检开销。
5. **长稳覆盖**：在 soak / 回归脚本中补充低电量、高温、长空闲与混合负载边界，验证限流、批同步与熔断告警的长时间稳定性。
