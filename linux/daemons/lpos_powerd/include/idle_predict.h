/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Predictive deep-sleep window estimator (pure, unit-testable).
 *
 * Remembers the last few observed idle-window durations (ms between the last
 * user/activity event and entering deep sleep) and suggests the next ARM sleep
 * second budget. Long recent idle windows justify a longer ARMOFF_DDRPD
 * residency; short windows clamp to the minimum so the system wakes in time
 * for the next activity.
 */
#ifndef LPOS_IDLE_PREDICT_H
#define LPOS_IDLE_PREDICT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LPOS_IDLE_WINDOW_HIST (8U)

struct idle_window_hist {
    uint32_t windows[LPOS_IDLE_WINDOW_HIST];
    size_t   count;
    uint32_t sum_ms;
};

void     idle_window_init(struct idle_window_hist *h);
void     idle_window_push(struct idle_window_hist *h, uint32_t idle_ms);

/*
 * Suggested deep-sleep budget in seconds, clamped to [min_s, max_s].
 * Returns min_s when history is empty or the recent average is too short.
 */
uint32_t idle_window_predict_s(const struct idle_window_hist *h,
                               uint32_t min_s, uint32_t max_s);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_IDLE_PREDICT_H */
