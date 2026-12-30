/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Read-only kernel-level idle / suspend / frequency residency
 * evidence collector.
 *
 * Sources (all read-only, gracefully degraded when absent):
 *   - /sys/kernel/debug/suspend_stats   suspend success/fail counters + culprit
 *   - /proc/stat                        aggregate CPU idle jiffies
 *   - /proc/softirqs                   softirq volume
 *   - /sys/devices/system/cpu/cpu0/cpufreq/stats/time_in_state  OPP residency
 *   - /sys/class/thermal/thermal_zone0/temp                      SoC temperature
 */
#ifndef LPOS_KERNEL_EVIDENCE_H
#define LPOS_KERNEL_EVIDENCE_H

#include <stddef.h>
#include <stdint.h>
#include "lpos_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

struct lpos_evidence {
    int      available;            /* at least one evidence source readable */
    uint32_t suspend_success;       /* raw suspend_stats.success */
    uint32_t suspend_fail;          /* raw suspend_stats.fail */
    char     last_failed_dev[64];
    char     failed_wakeup_source[48];
    uint64_t cpu_idle_jiffies;     /* cumulative idle (+iowait) jiffies */
    uint64_t cpu_total_jiffies;     /* cumulative total jiffies */
    uint32_t idle_frac_x1000;      /* delta idle/total, 0..1000 */
    uint64_t softirq_total;        /* cumulative softirq count */
    uint32_t softirq_rate_s;       /* softirqs/sec over last interval */
    uint32_t top_freq_khz;         /* highest OPP observed in time_in_state */
    uint64_t top_freq_residency_10ms;
    uint64_t total_residency_10ms;
    uint32_t top_freq_residency_x1000; /* top OPP residency / total, 0..1000 */
    /* time_in_state residency deltas over the last evidence window (10ms ticks);
     * used by the guard to judge sustained near-max residency, not an instant read. */
    struct lpos_cpufreq_op win_res[LPOS_MAX_EM_STATES];
    uint32_t  win_res_n;
    uint64_t  win_res_total_ticks;
    int64_t  temp_mc;
    /* deltas since previous sample */
    uint32_t susp_ok_delta;
    uint32_t susp_fail_delta;
    uint64_t idle_delta_jiffies;
    uint64_t total_delta_jiffies;
    uint64_t prev_ms;
};

void kernel_evidence_init(struct lpos_evidence *ev);
int  kernel_evidence_sample(struct lpos_evidence *ev, uint64_t now_ms);
void kernel_evidence_format_json(const struct lpos_evidence *ev, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_KERNEL_EVIDENCE_H */
