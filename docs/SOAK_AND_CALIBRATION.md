# RK3506-EDGE-LPOS 长期稳定性回归测试与功耗校准报告

- **执行时间**：2026-12-26T10:41:28（总耗时 42.8 s）
- **回归结论**：**全部通过 (PASS)**

## 1. 自动化压测与稳定性回归汇总

| 回归项目 | 测试规模 | 通过情况 | 关键量化指标 |
|---|---:|---|---|
| M0 CRC16 RPMsg 通信稳定性 | 60 帧 | PASS (60/60) | RTT P50=571.0µs / P95=638.35µs / P99=664.84µs，CRC误码增量=0 |
| CPU 多核热插拔 + DVFS 切换 | 6 次 | PASS (6/6) | 切换耗时 P50=631.95ms / P95=672.58ms |
| Wakelock 用户/内核同步压测 | 12 对 | PASS (12/12) | 结束后残留锁=0 个 |
| 连续 OP-TEE 深睡 + M0 硬件唤醒 | 3 轮 (每轮 5s) | PASS (100.0%) | 唤醒恢复开销 P50=86.0ms / P99=87.96ms，回传 M0 样本=7 条 |
| 守护进程 VmRSS 内存泄漏审计 | 全程监控 | PASS | `lpos_powerd` Δ=0 KB (`604 KB`)；`lpos_telemetryd` Δ=0 KB (`1136 KB`) |

## 2. 连续 OP-TEE ARMOFF_DDRPD 深睡逐轮实测明细

| 轮次 | 结果 | A7 深睡总时长 (ms) | M0 32kHz 推进 (ms) | 恢复开销 (ms) | M0 Tickless 中断 | 深睡期间 M0 采样回传 |
|---:|---|---:|---:|---:|---:|---:|
| #1 | PASS | 5082 | 5094 | 82 | 5 | 2 条 |
| #2 | PASS | 5088 | 5100 | 88 | 5 | 2 条 |
| #3 | PASS | 5086 | 5099 | 86 | 5 | 3 条 |

## 3. 真实万用表 / INA226 整板功耗校准工作流

已提供在线校准工具 `scripts/calibrate_power_model.py` 与双守护进程热更新命令 `lpos-ctl calibrate <P_base_mw> <P_core_mw>`：

1. 运行 `python scripts/calibrate_power_model.py --probe-only` 自动探测板端 4 个典型工况点（ECO 1核600MHz / BALANCED 3核1200MHz / PERF 3核1608MHz / BURN 3核满载）并生成 `docs/power_calibration_points.csv`。
2. 串联万用表（或 INA226）测量上述 4 个工况的整板电流与电压，填入 CSV 的 `meas_mw` 列（或直接运行 `--interactive --apply --persist` 交互式逐点输入）。
3. 脚本使用最小二乘法拟合 $P_{\text{meas}} = P_{\text{base}} + P_{\text{core}} \cdot N V_r^2 f_r (0.3+0.7U)$，输出 $R^2$ / MAE / RMSE，并在线更新 `lpos_powerd` 与 `lpos_telemetryd`（零重启生效）及写入 `lpos.conf`。
