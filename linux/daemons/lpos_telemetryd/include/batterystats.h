/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Android-style BatteryStats Per-PID Power Attribution Engine
 * Samples /proc/<pid>/{stat,status} each tick and attributes real dynamic CPU
 * power (mJ), context switches (wakeup activity), RSS memory, and wakelock time.
 */
#ifndef LPOS_BATTERYSTATS_H
#define LPOS_BATTERYSTATS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BS_MAX_PROCS      (128U)
#define BS_MAX_WAKELOCKS  (16U)

struct lpos_pid_energy {
    int      used;
    int      alive;
    int      pid;
    char     comm[32];
    uint64_t prev_cpu_ticks;
    uint64_t total_cpu_ms;
    uint64_t prev_ctxt;
    uint64_t total_ctxt;
    uint32_t vm_rss_kb;
    uint32_t last_cpu_pct_x10;
    double   energy_mj;
    uint64_t last_seen_ms;
};

struct lpos_wl_stat {
    int      used;
    char     name[48];
    uint64_t total_hold_ms;
    uint32_t active_ticks;
};

struct lpos_batterystats {
    struct lpos_pid_energy procs[BS_MAX_PROCS];
    struct lpos_wl_stat    wls[BS_MAX_WAKELOCKS];
    uint64_t               window_start_ms;
    uint64_t               last_sample_ms;
    uint32_t               sample_ticks;
    long                   clk_tck;
    double                 total_energy_mj;
    double                 cpu_energy_mj;
    double                 idle_energy_mj;
    int                    top_pid;
    char                   top_comm[32];
    uint32_t               top_cpu_pct_x10;
};

void   batterystats_init(struct lpos_batterystats *bs, uint64_t now_ms);
void   batterystats_reset(struct lpos_batterystats *bs, uint64_t now_ms);
void   batterystats_sample(struct lpos_batterystats *bs, uint64_t now_ms,
                           uint32_t power_mw_est, uint32_t base_mw,
                           const char *power_json);

size_t batterystats_format_top_json(const struct lpos_batterystats *bs,
                                    size_t top_n, char *buf, size_t cap);
size_t batterystats_format_pid_json(const struct lpos_batterystats *bs,
                                    int pid, char *buf, size_t cap);
/* Compact JSON array of top 5 processes for BlackBox fault bundles */
size_t batterystats_format_compact_top(const struct lpos_batterystats *bs,
                                       size_t top_n, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_BATTERYSTATS_H */
