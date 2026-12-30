/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Power regression / stall anomaly guard.
 *
 * Maintains lightweight EWMA baselines from the HAL sysfs snapshot and kernel
 * evidence, and emits append-only alerts for:
 *   - FREQ_STUCK_MAX        dynamic governor held at/near top OPP for a whole
 *                           evidence window (time_in_state residency, not an
 *                           instant cpufreq read); min-pinned floors and static
 *                           governors excluded; per-type re-arm latch suppresses
 *                           repeat freezes
 *   - SUSPEND_FAIL_SURGE    suspend_fail counter keeps climbing sample after sample
 *   - POWER_REGRESSION      power draw above EWMA baseline while utilization is low
 */
#ifndef LPOS_POWER_GUARD_H
#define LPOS_POWER_GUARD_H

#include <stdint.h>
#include "lpos_hal.h"
#include "kernel_evidence.h"
#include "telemetry_conf.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PG_MAX_ALERTS (6U)

struct lpos_guard_alert {
    char   type[32];
    char   severity[16];
    char   target[48];
    char   summary_zh[160];
};

struct lpos_power_guard {
    uint32_t samples;
    double   power_ewma_mw;
    uint32_t freq_streak;
    uint32_t susp_fail_streak;
    uint32_t alert_count;
    char     last_fired_type[24];   /* type of the last emitted alert (per-type re-arm latch) */
    uint32_t freq_clear_streak;     /* consecutive ticks the FREQ_STUCK condition has been absent */
    uint64_t last_eval_ms;
    int      baseline_restored;   /* EWMA baseline was restored from a persisted file */
    struct lpos_guard_alert alerts[PG_MAX_ALERTS];
};

void power_guard_init(struct lpos_power_guard *g);
void power_guard_reset(struct lpos_power_guard *g);

/* Persist the idle EWMA power baseline (and sample count) to a small plain-text
 * file so POWER_REGRESSION survives a reboot. Missing/unreadable file keeps the
 * legacy cold-start behavior. */
void power_guard_load_baseline(struct lpos_power_guard *g, const char *path);
void power_guard_save_baseline(const struct lpos_power_guard *g, const char *path);

/*
 * Feeds one snapshot + evidence sample. Returns the number of new alerts raised
 * on this tick (0 = quiet). Streak state persists between ticks.
 */
int  power_guard_eval(struct lpos_power_guard *g,
                      const struct lpos_sys_snapshot *sys,
                      const struct lpos_evidence *ev,
                      uint32_t active_wl,
                      const struct telem_opts *opts,
                      uint64_t now_ms);

void power_guard_format_json(const struct lpos_power_guard *g, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_POWER_GUARD_H */
