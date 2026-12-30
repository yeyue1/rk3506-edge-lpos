/* SPDX-License-Identifier: MIT */
#ifndef POWERD_INTERNAL_H
#define POWERD_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include "lpos_core.h"
#include "lpos_hal.h"
#include "lpos_tsdb.h"
#include "job_scheduler.h"
#include "dev_pm.h"
#include "idle_poll.h"
#include "idle_predict.h"
#include "conf_local.h"

#define POWERD_MAX_WAKELOCKS  (16U)

enum lpos_power_state {
    PWR_ACTIVE           = 0,
    PWR_ECO              = 1,
    PWR_DEEP_DOZE        = 2,
    PWR_THERMAL_THROTTLE = 3,
    PWR_IDLE_PENDING     = 4,
    PWR_MAINTENANCE      = 5,
};

enum lpos_profile {
    PROF_PERFORMANCE = 0,
    PROF_BALANCED    = 1,
    PROF_ECO         = 2,
    PROF_AUTO_DOZE   = 3,
};

struct lpos_wakelock {
    int      active;
    char     name[48];
    uint64_t acquired_ms;
    uint32_t timeout_ms;
    int      kernel_synced;
};

struct lpos_m0_dedup_state {
    uint32_t last_boot_id;
    uint32_t last_committed_seq;
    uint32_t last_written_boot_id;
    uint32_t last_written_seq;
    uint32_t rx_samples;
    uint32_t persisted_samples;
    uint32_t acked_samples;
    uint32_t dedup_skipped;
    uint32_t ring_overwrites;
    uint32_t last_batch_rx;
    uint32_t last_batch_persisted;
    uint32_t last_batch_acked;
    uint32_t last_valid_temp_samples;
    uint32_t last_stale_samples;
};

typedef int (*lpos_m0_wal_append_fn)(void *wal_ctx,
                                     const struct lpos_rec_m0_sample_v2 *rec,
                                     int do_sync);
typedef int (*lpos_m0_wal_sync_fn)(void *wal_ctx);
typedef int (*lpos_m0_wal_recover_fn)(void *wal_ctx,
                                      uint32_t *boot_id_out,
                                      uint32_t *seq_out);

struct lpos_powerd_ctx {
    struct lpos_config        cfg;
    struct lpos_tsdb          tsdb;
    struct lpos_m0_client     m0;
    int                       m0_online;
    struct lpos_m0_ping_resp  m0_last_ping;
    struct lpos_m0_stats_resp m0_last_stats;
    struct lpos_m0_dedup_state m0_dedup;
    uint32_t                  m0_total_drained;
    uint32_t                  tick_cnt;

    enum lpos_power_state     state;
    enum lpos_profile         profile;
    uint64_t                  state_enter_ms;
    uint64_t                  last_activity_ms;
    uint32_t                  state_transitions;
    uint32_t                  sleep_cycles;
    uint32_t                  wakelock_reclaims;
    uint32_t                  thermal_trips;

    /* AUTO_DOZE controller state */
    uint32_t                  doze_next_sleep_s;
    uint32_t                  doze_auto_cycles;
    uint32_t                  doze_short_wakes;
    uint32_t                  doze_busy_ticks;
    uint32_t                  doze_blocked_cnt;
    uint32_t                  doze_last_sleep_ms;

    /* Android-style background JobScheduler */
    struct lpos_job_sched     jobs;

    /* Dynamic Peripheral Runtime PM, Ethernet & Multi-Wakeup Manager */
    struct lpos_dev_pm        dev_pm;

    /* Custom dynamic governor override (empty = follow active profile default) */
    char                      custom_gov[24];

    /* Active benchmark lease (pauses AUTO_DOZE & restores profile atomically on exit) */
    int                       bench_active;
    uint32_t                  bench_lease_id;
    uint32_t                  bench_next_lease_id;
    int                       bench_pid;
    char                      bench_mode[24];
    uint64_t                  bench_start_ms;
    uint32_t                  bench_timeout_ms;

    int                       thermal_throttled;
    int32_t                   sim_temp_mc; /* 0 = real TSADC, >0 = fault-injected temp */
    int                       thermal_warm; /* graded warm pre-throttle tier (0 = off/clear) */
    int32_t                   thermal_warm_mc;        /* warm engage threshold, 0 = tier disabled */
    int32_t                   thermal_warm_recover_mc; /* warm release hysteresis threshold */

    /* Adaptive polling / daemon wakeup accounting */
    struct idle_poll          poll;
    uint32_t                  poll_period_active_ms;
    uint32_t                  poll_period_idle_ms;
    uint32_t                  poll_period_deep_ms;
    uint32_t                  idle_snapshot_div;   /* full snapshot every N idle ticks */
    uint32_t                  idle_ping_period_s;
    uint32_t                  idle_stats_period_s;
    uint32_t                  idle_devpm_period_s;
    uint32_t                  current_tick_ms;

    /* Predictive deep-sleep history */
    struct idle_window_hist   idle_hist;

    /* Power cap (frequency ceiling override, 0 = disabled) */
    uint32_t                  power_cap_max_khz;
    uint32_t                  timer_slack_us;

    /* Deep-sleep failure accounting */
    uint32_t                  sleep_fail_cnt;
    char                      last_sleep_fail[64];

    /* ACTIVE low-activity adaptive slow tick (non-AUTO_DOZE / non-PERFORMANCE) */
    int                       active_idle_slow;
    uint64_t                  active_idle_low_since_ms;
    uint32_t                  active_idle_enter_s;
    uint32_t                  poll_period_active_idle_ms;

    /* Deep-sleep failure breaker (exponential backoff, AUTO_DOZE only) */
    uint32_t                  doze_fail_breaker;
    uint64_t                  doze_breaker_until_ms;
    uint32_t                  doze_breaker_backoff_s;

    /* Idle frequency cap (ACTIVE low-util ceiling clamp, stacks under user powercap) */
    int                       idle_freq_cap_enabled;
    int                       idle_freq_cap_active;
    uint32_t                  idle_freq_cap_cfg_khz;
    uint32_t                  idle_freq_cap_khz_eff;
    uint64_t                  idle_freq_cap_since_ms;
    uint32_t                  idle_freq_cap_enter_s;
    uint32_t                  idle_freq_cap_enter_util_x10;
    uint32_t                  idle_freq_cap_exit_util_x10;

    struct lpos_wakelock      locks[POWERD_MAX_WAKELOCKS];
    struct lpos_sys_snapshot  last_sys;
    int                       running;
};

/* Load daemon-local optional overrides from the flat INI (defaults otherwise). */
void powerd_reload_runtime_config(struct lpos_powerd_ctx *ctx, const char *cfg_path);

/* Helpers */
const char *powerd_state_name(enum lpos_power_state st);
const char *powerd_profile_name(enum lpos_profile pr);
int         powerd_parse_profile(const char *s, enum lpos_profile *out);
void        powerd_log_event(struct lpos_powerd_ctx *ctx, uint32_t code,
                             const char *tag, const char *detail);

/* wakelock_mgr.c */
int      wakelock_acquire(struct lpos_powerd_ctx *ctx, const char *name, uint32_t timeout_ms);
int      wakelock_release(struct lpos_powerd_ctx *ctx, const char *name);
void     wakelock_tick(struct lpos_powerd_ctx *ctx, uint64_t now_ms);
uint32_t wakelock_active_count(const struct lpos_powerd_ctx *ctx);
size_t   wakelock_format_json_array(const struct lpos_powerd_ctx *ctx, char *buf, size_t cap);

/* thermal_gov.c */
int thermal_gov_eval(struct lpos_powerd_ctx *ctx, int32_t real_temp_mc, int temp_valid);

/* m0_bridge.c */
int m0_bridge_init(struct lpos_powerd_ctx *ctx);
int m0_bridge_refresh(struct lpos_powerd_ctx *ctx);
int m0_bridge_sync_stats(struct lpos_powerd_ctx *ctx);
int m0_bridge_commit_samples(struct lpos_m0_dedup_state *ds,
                             const struct lpos_m0_sample *samples, size_t n,
                             const struct lpos_m0_batch_meta *meta,
                             lpos_m0_wal_append_fn append_fn,
                             lpos_m0_wal_sync_fn sync_fn,
                             lpos_m0_wal_recover_fn recover_fn,
                             void *wal_ctx,
                             uint32_t *newly_persisted_out);
int m0_bridge_drain_batch(struct lpos_powerd_ctx *ctx, uint32_t *drained_out);

/* state_machine.c */
void     powerd_apply_hw_policy(struct lpos_powerd_ctx *ctx);
/* Effective tick period in ms, factoring the ACTIVE low-activity slow override. */
uint32_t powerd_effective_period_ms(const struct lpos_powerd_ctx *ctx);
/* Drop any ACTIVE slow-tick state and reset the low-utilization streak. */
void     powerd_notify_activity(struct lpos_powerd_ctx *ctx);
/* Idle frequency cap decision hook (testable): evaluates enter/hold/exit at the
 * supplied monotonic ms timestamp; returns 1 if the cap is active afterwards. */
int      powerd_cmd_is_passive_probe(const char *cmd);
int      powerd_idle_freq_cap_eval(struct lpos_powerd_ctx *ctx, uint64_t now_ms);
/* Public wrapper over the profile/user-powercap/idle-cap stacked ceiling (kHz). */
uint32_t powerd_capped_max_khz(const struct lpos_powerd_ctx *ctx, uint32_t profile_max);
int      powerd_set_profile(struct lpos_powerd_ctx *ctx, enum lpos_profile pr);
int      powerd_set_custom_gov(struct lpos_powerd_ctx *ctx, const char *gov,
                               char *resp, size_t cap);
int      powerd_bench_begin(struct lpos_powerd_ctx *ctx, const char *mode,
                            uint32_t timeout_ms, int pid, char *resp, size_t cap);
int      powerd_bench_check(const struct lpos_powerd_ctx *ctx, uint32_t lease_id,
                            char *resp, size_t cap);
int      powerd_bench_end(struct lpos_powerd_ctx *ctx, uint32_t lease_id,
                          char *resp, size_t cap);
uint32_t powerd_calc_doze_arm_s(uint32_t planned_s, int has_job, int64_t rem_ms);
void     powerd_state_tick(struct lpos_powerd_ctx *ctx);
int  powerd_execute_deep_sleep(struct lpos_powerd_ctx *ctx, uint32_t arm_sec,
                               int allow_no_m0, char *resp, size_t resp_cap);
uint32_t powerd_run_job_batch(struct lpos_powerd_ctx *ctx, enum lpos_job_tick_mode mode,
                              char *summary, size_t summary_cap);
size_t powerd_format_doze_json(const struct lpos_powerd_ctx *ctx, char *buf, size_t cap);
size_t powerd_format_status_json(const struct lpos_powerd_ctx *ctx, char *buf, size_t cap);

#endif /* POWERD_INTERNAL_H */
