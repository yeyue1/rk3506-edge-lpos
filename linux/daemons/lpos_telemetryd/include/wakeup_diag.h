/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Wakeup Storm & IRQ Differential Auto-Diagnosis Engine
 * Continuously diffs /sys/kernel/debug/wakeup_sources and /proc/interrupts
 * against a 60-second sliding baseline to auto-diagnose abnormal wakeups,
 * IRQ storms, stuck wakelocks, and suspend failures.
 */
#ifndef LPOS_WAKEUP_DIAG_H
#define LPOS_WAKEUP_DIAG_H

#include <stddef.h>
#include <stdint.h>
#include "lpos_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WD_MAX_SRCS    (24U)
#define WD_MAX_IRQS    (24U)
#define WD_WIN_SLOTS   (256U)
#define WD_WIN_MS      (60000ULL)
#define WD_MAX_ALERTS  (6U)

struct lpos_wd_src_track {
    int      used;
    char     name[48];
    uint64_t prev_events;
    uint64_t prev_wakeups;
    uint64_t total_time_ms;
    uint32_t evt_ring[WD_WIN_SLOTS];
    uint32_t wake_ring[WD_WIN_SLOTS];
    uint32_t sum_events_60s;
    uint32_t sum_wakeups_60s;
    uint32_t last_delta_evt;
    double   baseline_60s;
};

struct lpos_wd_irq_track {
    int      used;
    char     irq_id[16];
    char     name[48];
    uint64_t prev_total;
    uint32_t ring[WD_WIN_SLOTS];
    uint32_t sum_60s;
    uint32_t last_rate_s;
    uint32_t base_rate_s;   /* EWMA per-IRQ idle rate for ratio-based surge detection */
};

struct lpos_wd_alert {
    char   type[32];
    char   severity[16];
    char   target[48];
    double observed;
    double baseline;
    double ratio;
    char   summary_zh[160];
    char   suggestion_zh[160];
};

struct lpos_wakeup_diag {
    struct lpos_wd_src_track srcs[WD_MAX_SRCS];
    struct lpos_wd_irq_track irqs[WD_MAX_IRQS];
    struct lpos_wd_alert     alerts[WD_MAX_ALERTS];
    uint64_t                 slot_ts_ms[WD_WIN_SLOTS];
    uint64_t                 first_ts_ms;
    uint64_t                 last_ts_ms;
    size_t                   alert_cnt;
    uint32_t                 tick_cnt;
    uint32_t                 ring_pos;
    uint32_t                 irq_rate_now;
    double                   irq_rate_baseline;
    uint32_t                 prev_wl_reclaims;
    uint32_t                 prev_susp_fail;
    uint32_t                 prev_cpu_mask;
    int                      storm_active;
    uint32_t                 storm_count;
};

void wakeup_diag_init(struct lpos_wakeup_diag *wd);
void wakeup_diag_reset(struct lpos_wakeup_diag *wd);

/*
 * Feeds one differential snapshot sampled at monotonic timestamp `now_ms`.
 * Normalizes rates to events/second and computes 60-second sliding totals by
 * timestamp so 250ms, 500ms, 1000ms, and 2000ms polling cadences agree.
 * Returns 1 if a new anomaly/storm is active on this tick, else 0.
 */
int  wakeup_diag_update(struct lpos_wakeup_diag *wd,
                        const struct lpos_wakeup_src *srcs, size_t n_srcs,
                        const struct lpos_irq_line *irqs, size_t n_irqs,
                        uint32_t cpu_online_mask,
                        uint32_t total_irq_rate,
                        uint32_t active_wl, uint32_t wl_reclaims,
                        uint32_t susp_fail,
                        uint64_t now_ms);

size_t wakeup_diag_format_json(const struct lpos_wakeup_diag *wd, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_WAKEUP_DIAG_H */
