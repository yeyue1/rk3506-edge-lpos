/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Adaptive poll cadence + daemon wakeup accounting.
 *
 * The daemon used to wake on a fixed 1s timerfd and a 2s epoll backup timeout
 * regardless of power state. This module derives a state-dependent poll period
 * and keeps a small counter of why the daemon woke (timer / IPC / signal /
 * epoll timeout), so idle-phase wakeups and sysfs traffic can be audited.
 */
#ifndef LPOS_IDLE_POLL_H
#define LPOS_IDLE_POLL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum powerd_wake_kind {
    WAKE_KIND_TIMER   = 0,
    WAKE_KIND_IPC     = 1,
    WAKE_KIND_SIGNAL  = 2,
    WAKE_KIND_TIMEOUT = 3,
};

struct idle_poll {
    uint64_t last_tick_ms;
    uint64_t timer_wakes;
    uint64_t ipc_wakes;
    uint64_t signal_wakes;
    uint64_t timeout_wakes;
    uint64_t total_ticks;
};

void     idle_poll_init(struct idle_poll *p);
void     idle_poll_record(struct idle_poll *p, enum powerd_wake_kind kind);

/*
 * Adaptive tick period (ms) for the given power state / profile.
 * Active / thermal / maintenance keep a fast cadence; ECO / IDLE_PENDING
 * stretch; DEEP_DOZE uses a defensive long period (normally suspended).
 */
uint32_t idle_poll_period_ms(int power_state, int profile,
                             uint32_t active_ms, uint32_t idle_ms, uint32_t deep_ms);

size_t   idle_poll_format_json(const struct idle_poll *p, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_IDLE_POLL_H */
