# `rk3506-edge-lpos` v3.3.0 通信协议与持久化数据格式规范

本规范对应共享头文件 [`common/include/lpos_proto.h`](../common/include/lpos_proto.h)（`LPOS_VERSION_STR = "3.2.0"`, `LPOS_PROTO_VERSION = 3`），涵盖 **A7 ↔ M0 CRC16-CCITT v3 帧协议**、**AMP 共享内存页**、**WAL 二进制布局** 与 **Host REST/SSE API**。

---

## 1. Cortex-A7 ↔ Cortex-M0 异构通信协议 v3 (`/dev/ttyRPMSG0`)

- **物理传输**：Rockchip AMP Mailbox + `rpmsg-lite`（端点 `"rpmsg-tty"`, 地址 `0x4005`, `/dev/ttyRPMSG0` `cfmakeraw`）。
- **线缆帧格式**：`$<CMD>,<SEQ>[,<ARG1>,...]*<CRC16_HEX>\n`
- **校验算法**：`CRC16-CCITT`（poly `0x1021`, init `0xFFFF`, `"123456789"` → `0x29B1`），A7 端同时严格校验响应 `<SEQ>` 与请求号一致。

### 1.1 命令与响应表 (v3)

| 命令 | 请求帧体 | 正常响应帧体 | 说明 |
| :--- | :--- | :--- | :--- |
| 心跳探测 | `PING,<seq>` | `PONG,<seq>,<ticks_s>,<ms>,<temp_mc>,<raw>,<armed>,<wakes>,<ring>,<flags>,<timer_irqs>` | 返回 32kHz RTC 时间、结温、布防剩余秒、48 槽环数量与 Tickless 中断数 |
| 参数配置 | `CFG,<seq>,<per_s>,<hi_mc>` | `OK,<seq>,CFG,<per_s>,<hi_mc>` | 配置采样周期（1–3600s）与高温阈值（20000–115000 mC），重置 TIMER4 相位 |
| 休眠布防/撤防 | `ARM,<seq>,<sec>` | `OK,<seq>,ARM,<armed_s>,<ticks_s>` | `sec>0` 布防并相位归零；`sec=0` 立即撤防并恢复 TSADC 实时采样 |
| 硬件脉冲 | `PULSE,<seq>` | `OK,<seq>,PULSE,<wakes>,<ticks_s>` | 立即拉动 `GPIO0_B7` INPUT+PULL_UP 上升沿脉冲 |
| 两阶段批量拉取 | `BATCH,<seq>` | `0..48` 条 `REC,<seq>,<bid>,<idx>,<sample_seq>,<tick_s>,<raw>,<temp_mc>,<flags>`<br>+ `END,<seq>,<bid>,<sent_count>,<boot_id>,<ring_overwrites>` | 冻结待确认批次范围；A7 严格校验请求号、批次号、连续索引 `0..N-1`、单调 `sample_seq` 与 `END` 条数，缺帧即拒收 |
| 两阶段幂等确认 | `ACK,<seq>,<bid>,<cnt>` | `OK,<seq>,ACK,<popped>,<remaining>` | A7 落盘+`fdatasync` 成功后发送；M0 仅弹出 `sample_seq <= batch_last_seq` 的已冻结批次且重复 ACK 为幂等空操作 (`popped=0`) |
| 运行统计 | `STATS,<seq>` | `STATS,<seq>,<wfi>,<rx>,<tx>,<crc_err>,<alerts>,<ring>,<per_s>,<hi_mc>,<timer_irqs>,<boot_id>,<ring_overwrites>` | 查询 WFI 循环、收发帧、CRC 错误、Tickless 中断、启动标识与满环覆盖计数 |
| 告警注入 | `SIMALERT,<seq>,<fake_mc>` | `OK,<seq>,SIMALERT,<alerts>,<wakes>` | 注入模拟高温样本 (`flags=0x12`) 并触发 `GPIO0_B7` 脉冲 |
| 状态复位 | `RST,<seq>` | `OK,<seq>,RST` | 清空环缓、递增 `boot_id` 开启新去重纪元、撤防并重置计数器 |
| 错误响应 | 非法/损坏帧 | `ERR,<seq>,<CRC\|FMT\|NOSEQ\|UNKNOWN>` | 拒绝执行并累加 `crc_errors` |

### 1.2 M0 状态与样本位标志 (`flags`)

| 位掩码 | 宏名 | 含义 |
| :--- | :--- | :--- |
| `0x01` | `LPOS_M0_FLAG_ARMED` | 休眠守望已布防（跳过 TSADC APB 防 `PD_VIO` 挂死） |
| `0x02` | `LPOS_M0_FLAG_TEMP_ALERT` | 有效新温度超过 `temp_hi_mc`（带 5°C 滞回与 10s 冷却；过期样本不触发新告警） |
| `0x04` | `LPOS_M0_FLAG_SENSOR_STALE` | TSADC 门控/未采样，沿用前值 |
| `0x08` | `LPOS_M0_FLAG_RING_OVR` | 48 槽 SRAM 环曾发生覆盖 |
| `0x10` | `LPOS_M0_FLAG_SIM_ALERT` | 由 `SIMALERT` 故障注入产生 |
| `0x20` | `LPOS_M0_FLAG_WAKE_FIRED` | `GPIO0_B7` 唤醒脉冲已触发 |
| `0x40` | `LPOS_M0_FLAG_RATE_ALERT` | 有效新样本 `dT/dt >= +3.0°C/sample` 突变告警 |
| `0x80` | `LPOS_M0_FLAG_WATERMARK` | 48 槽 SRAM 环达到 75%（36 槽）高水位，深睡期间主动唤醒 A7 |

---

## 2. AMP 共享内存诊断页 (`0x03B00000`, `amp-shmem`, `no-map`)

| 偏移 | 字段 (`uint32_t`) | 说明 |
| :--- | :--- | :--- |
| `0x00` | `magic` | `0x4C504F53` (`"LPOS"`) |
| `0x04` | `proto_ver` | `3` |
| `0x08` | `boot_stage` | `1..7`（`7` = 32kHz RTC + TIMER4 + TSADC + RPMsg 全就绪） |
| `0x0C..0x10` | `rpmsg_inst`, `rpmsg_ept` | M0 侧 `rpmsg-lite` 实例与端点指针 |
| `0x14..0x20` | `ticks_s`, `ms_ticks`, `temp_mc`, `temp_raw` | 32kHz RTC 时间与最新结温 |
| `0x24..0x44` | `flags`, `wake_pulses`, `alert_count`, `rx_frames`, `crc_errors`, `ring_count`, `wfi_loops`, `timer_irqs`, `rtc32k_lo` | 运行期诊断与 Tickless 计数器 |
| `0x48..0x4C` | `boot_id`, `ring_overwrites` | 启动纪元标识与环覆写丢弃计数 |

---

## 3. 二进制 WAL 时序存储格式 (`tsdb_XXXXXX.wal`)

记录布局（24 字节头 + ≤512 字节小端 POD 载荷）：
- `magic=0x54534442 ("TSDB")`, `version=1`, `type=1..4`, `payload_len`, `crc32` (IEEE 802.3), `boot_ms` (`CLOCK_BOOTTIME`)。
- **损坏隔离**：仅对 EOF 断尾截断修复（`repairs_count` / `repaired_bytes`）；段中损坏与读错误完整保留原文件（`corrupt_segments` / `read_errors`）并轮转新段。
- **跨段同步**：段轮转前显式 `fdatasync` 旧段；`lpos_tsdb_sync()` 供 `JobScheduler` 的 `tsdb_flush` 与 `m0_bridge` 调用并严格校验返回值。

---

## 4. PC Host Web Console REST / SSE API (`host/server.py`, `127.0.0.1:8765`)

| 方法与路径 | 说明 |
| :--- | :--- |
| `GET /` · `GET /api/stream` | 工业级暗色 Web 控制台 UI 与 `text/event-stream` 实时 SSE 推送 |
| `GET /api/snapshot` · `/api/history` · `/api/events` · `/api/m0_samples` · `/api/sleeps` · `/api/audit` | 实时快照、时间序列、WAL 事件、M0 样本、深睡记录与唤醒源审计 |
| `POST /api/profile` · `/api/gov` · `/api/wakelock` · `/api/m0` · `/api/fault` | 档位、调频器、Wakelock、M0 指令与故障注入控制 |
| `POST /api/sleep` | 异步触发深睡（默认 `arm_sec=10`，严格小于 15s PMU 兜底） |
| `POST /api/bench` · `/api/batterystats` · `/api/job` · `/api/diag` · `/api/blackbox` · `/api/devpm` | 压测实验室、进程能耗归因、后台批量调度、唤醒诊断、黑匣子与外设 Runtime PM 控制 |
| `GET /api/export/perfetto` | 下载 Perfetto Trace Event JSON（拖入 `ui.perfetto.dev` 可视化） |
| `GET /api/analysis` | 聚合功耗/空闲分析：空闲占比、频率 OPP 驻留、中断与软中断率、守护进程占用与上下文切换 |
| `GET /api/report?format=json\|csv` | 导出功率分析报告（JSON 或 CSV 附件下载） |
| `GET /api/ctl?cmd=<cmd>&arg=<arg>` | 通用命令代理，转发任意 `lpos-ctl` 子命令并返回结构化 JSON |

> 离线模式：`host/server.py --offline` 启动后不访问板端 ADB，`/api/analysis`、`/api/report`、`/api/ctl` 均基于缓存/模拟快照返回；不存在独立的 `/api/offline` 接口。

---

## 5. A7 守护进程 Unix Socket IPC（v3.3.0 新增命令与字段）

`lpos-ctl` / Host 控制台经 Unix Socket 与 `lpos_powerd`、`lpos_telemetryd` 通信；请求为单行文本命令，响应为单行或多行 JSON。下列为 v3.3.0 新增/扩展条目（既有 `PING`/`REFRESH`/`SNAPSHOT`/`HISTORY`/`EVENTS`/`M0_SAMPLES`/`SLEEP_CYCLES`/`BATTERYSTATS`/`BLACKBOX`/`WAKELOCK`/`AUDIT`/`M0` 命令保持不变）。

### 5.1 `lpos_powerd` 新增命令

| 请求 | 响应 | 说明 |
| :--- | :--- | :--- |
| `POWERCAP GET` | `{"ok":true,"power_cap_max_khz":<u32>}` | 读取当前频率功率帽上限（kHz） |
| `POWERCAP SET <khz>` | 成功 `{"ok":true,"power_cap_max_khz":<u32>}`；参数非法 `{"ok":false,"error":"BAD_ARGS"}` | 写入频率上限、下发硬件策略并落审计事件；事件码 418 |
| `WAKEUP STATS` | `{"ok":true,"poll_period_ms":<u32>,"wakeup":{...idle_poll JSON...}}` | 守护进程当前轮询周期与唤醒分类计数（timer/ipc/signal/timeout/total_ticks） |
| `STATUS_JSON` | 电源状态机 JSON（状态、档位、调频器、功耗模型 `base_mw`/`core_mw`、功率帽等） | 由 `lpos-ctl power` 拉取；v3.3 增补功率帽与策略字段 |

### 5.2 `lpos_telemetryd` 新增命令

| 请求 | 响应 | 说明 |
| :--- | :--- | :--- |
| `EVIDENCE` | `{"ok":true,"evidence":{...kernel_evidence JSON...}}` | 内核只读证据：空闲占比、软中断率、最高 OPP 驻留、挂起成败与失败源；不可读时 `available=0` |
| `TSDB_STATS` | WAL 统计 JSON：`active_dir/using_fallback/segment_count/current_segment_id/total_bytes/total_records/repairs_count/repaired_bytes/corrupt_segments/read_errors/write_errors/last_write_err/last_write_ok_boot_ms/failovers_count/healthy/wal_pending/wal_syncs` | v3.3 增补 `wal_pending`、`wal_syncs` 批同步计数 |
| `DIAG STATUS` | 原有 wakeup-diag JSON，末尾嵌套 `"guard":{...power_guard JSON...}` | 唤醒风暴/IRQ 诊断 + 功耗/频点/挂起熔断告警 |
| `DIAG RESET` | `{"ok":true,"action":"DIAG_RESET"}` | 同时复位 wakeup-diag 与 power_guard 状态 |
| `SNAPSHOT` | 全量遥测快照 JSON；v3.3 增补内核证据与空闲驻留字段（`wal_syncs`、`idle_dwell_ticks`、`wal_pending`、`idle_frac_x1000`、`softirq_rate_s`、`top_freq_khz`、`top_freq_residency_x1000`） | 由 `lpos-ctl power` 拉取 |

### 5.3 响应 JSON 字段约定

- 所有数值字段为无符号整数或定点小数；利用率/驻留比以 `×10` / `×1000` 定点表示（如 `cpu_util_x10`、`idle_frac_x1000`、`top_freq_residency_x1000`）。
- 时间戳基于 `CLOCK_BOOTTIME`（ms）；跨深睡任务截止时间同样使用 Boottime。
- 错误响应统一为 `{"ok":false,"error":"<CODE>"}`，未知命令返回 `UNKNOWN_CMD` 类错误。
