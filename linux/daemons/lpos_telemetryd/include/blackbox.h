/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Low-Power BlackBox Flight Recorder
 * Maintains a 30-second rolling pre-fault ring buffer and atomically persists
 * self-contained diagnostic JSON bundles upon suspend failure, wakelock leak,
 * thermal throttle, wakeup storm, or manual capture.
 */
#ifndef LPOS_BLACKBOX_H
#define LPOS_BLACKBOX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BB_RING_CAP   (30U)
#define BB_MAX_FILES  (10U)

struct lpos_bb_frame {
    uint64_t boot_ms;
    uint32_t cpu_freq_khz;
    uint32_t vdd_arm_uv;
    int32_t  temp_mc;
    uint32_t cpu_online_cnt;
    uint32_t cpu_util_x10;
    uint32_t irq_rate;
    uint32_t power_mw_est;
    uint32_t suspend_success;
    uint32_t suspend_fail;
    uint32_t active_wakelocks;
    uint32_t wakelock_reclaims;
    uint32_t thermal_trips;
    int      m0_online;
    uint32_t m0_ticks_s;
    int32_t  m0_temp_mc;
    char     state[24];
    int      top_pid;
    char     top_comm[32];
    uint32_t top_cpu_pct_x10;
    /* Appended kernel evidence snapshot (v3.3) */
    uint32_t idle_frac_x1000;
    uint32_t susp_fail_delta;
    uint32_t top_freq_khz;
    uint32_t power_ewma_mw;
    uint32_t softirq_rate_s;
};

struct lpos_blackbox {
    char                 dir[160];
    struct lpos_bb_frame ring[BB_RING_CAP];
    size_t               head;
    size_t               count;
    uint32_t             next_seq;
    uint32_t             total_captured;
    uint64_t             last_auto_freeze_ms;
};

int    blackbox_init(struct lpos_blackbox *bb, const char *dir_path);
void   blackbox_push(struct lpos_blackbox *bb, const struct lpos_bb_frame *frame);

/* Freezes the rolling 30s flight recorder to an atomic JSON file in bb->dir. */
int    blackbox_freeze(struct lpos_blackbox *bb,
                       const char *reason, const char *detail,
                       const char *top_procs_json,
                       uint32_t *seq_out, char *fname_out, size_t fname_cap);

size_t blackbox_list_json(const struct lpos_blackbox *bb, char *buf, size_t cap);
int    blackbox_show_json(const struct lpos_blackbox *bb, uint32_t seq_id,
                          char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_BLACKBOX_H */
