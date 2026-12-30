/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — lpos_telemetryd local option reader.
 *
 * The shared lpos_config loader only recognizes the v3.2.0 keys; daemon-side
 * tuning knobs are parsed here straight from the same INI file, every value
 * falling back to a built-in default when the key/section is absent. No new
 * keys are added to the shared config schema.
 */
#ifndef LPOS_TELEMETRY_CONF_H
#define LPOS_TELEMETRY_CONF_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct telem_opts {
    /* WAL write coalescing: group this many appended records before an explicit
     * fdatasync (crash safety bounded to one sync window). */
    uint32_t tsdb_batch_max_records;
    /* Maximum elapsed ms between two explicit WAL syncs, even under light load. */
    uint32_t tsdb_sync_period_ms;
    /* Sampling interval applied after a sustained idle dwell (ECO/IDLE_PENDING). */
    uint32_t idle_interval_ms;
    /* BatteryStats /proc scan only every N-th tick while idle (1 = every tick). */
    uint32_t batterystats_idle_divisor;
    /* Kernel evidence (suspend_stats /proc/stat time_in_state) resample period. */
    uint32_t evidence_period_ms;
    /* Consecutive samples stuck at/near max frequency before FREQ_STUCK_MAX. */
    uint32_t guard_freq_stuck_ticks;
    /* Consecutive samples with suspend_fail incrementing before SUSPEND_FAIL_SURGE. */
    uint32_t guard_suspend_fail_ticks;
    /* Power regression: current EWMA above this x baseline while util is low. */
    double   guard_power_regress_ratio;
    /* Utilization (x10) below which a high power reading counts as regression. */
    uint32_t guard_min_util_x10;
    /* Relaxed sampling interval when powerd reports active_idle_slow; 0 disables. */
    uint32_t idle_sample_interval_ms;
    /* Consecutive idle-hint ticks required to enter the slow sample tier. */
    uint32_t idle_enter_ticks;
};

void telemetry_conf_load(const char *path, struct telem_opts *o);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_TELEMETRY_CONF_H */
