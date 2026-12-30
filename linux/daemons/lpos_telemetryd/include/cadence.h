/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — telemetryd idle cadence scaling state machine.
 *
 * Kept free of daemon/IPC/sysfs dependencies so the enter/exit decision can be
 * exercised by the host unit-test suite. The powerd STATUS_JSON flag
 * `active_idle_slow` (plus the local bench/wakelock/anomaly/utilization
 * signals) drives the observer sampling interval between the active base
 * interval and a relaxed idle slow interval.
 */
#ifndef LPOS_TELEMETRY_CADENCE_H
#define LPOS_TELEMETRY_CADENCE_H

#include <stdint.h>

struct telem_cadence {
    uint32_t slow_streak;  /* consecutive idle-hint ticks counted */
    int      slow;         /* currently in the relaxed idle slow tier */
};

/*
 * Decide the sampling interval for one tick.
 *
 * base_ms   : active sampling interval (fallback / restored interval).
 * slow_ms   : relaxed idle slow interval; 0 disables the slow tier.
 * enter_ticks: consecutive idle-hint ticks required to enter slow.
 * idle_hint : 1 when the system looks idle (powerd active_idle_slow and no
 *             bench/job/wakelock/anomaly/high-util), 0 otherwise.
 * active    : 1 when a foreground activity is detected; forces immediate
 *             return to base_ms and resets the streak.
 *
 * Returns the target interval in ms; updates ctx->slow_streak / ctx->slow.
 */
uint32_t telemetry_cadence_decide(struct telem_cadence *c, uint32_t base_ms,
                                   uint32_t slow_ms, uint32_t enter_ticks,
                                   int idle_hint, int active);

#endif /* LPOS_TELEMETRY_CADENCE_H */
