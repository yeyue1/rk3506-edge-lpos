/* SPDX-License-Identifier: MIT */
#include "idle_poll.h"

#include <stdio.h>
#include <string.h>

/* Match enum lpos_power_state / enum lpos_profile numeric IDs without circular include */
#define IP_ST_ACTIVE           0
#define IP_ST_ECO              1
#define IP_ST_DEEP_DOZE        2
#define IP_ST_THERMAL_THROTTLE 3
#define IP_ST_IDLE_PENDING     4
#define IP_ST_MAINTENANCE      5

static uint32_t clamp_period(uint32_t ms)
{
    if (ms < 200U) {
        return 200U;
    }
    if (ms > 30000U) {
        return 30000U;
    }
    return ms;
}

void idle_poll_init(struct idle_poll *p)
{
    if (!p) {
        return;
    }
    memset(p, 0, sizeof(*p));
}

void idle_poll_record(struct idle_poll *p, enum powerd_wake_kind kind)
{
    if (!p) {
        return;
    }
    p->total_ticks++;
    switch (kind) {
    case WAKE_KIND_TIMER:   p->timer_wakes++;   break;
    case WAKE_KIND_IPC:     p->ipc_wakes++;     break;
    case WAKE_KIND_SIGNAL:  p->signal_wakes++;   break;
    case WAKE_KIND_TIMEOUT: p->timeout_wakes++;  break;
    default: break;
    }
}

uint32_t idle_poll_period_ms(int power_state, int profile,
                             uint32_t active_ms, uint32_t idle_ms, uint32_t deep_ms)
{
    (void)profile;
    switch (power_state) {
    case IP_ST_ECO:
    case IP_ST_IDLE_PENDING:
        return clamp_period(idle_ms);
    case IP_ST_DEEP_DOZE:
        return clamp_period(deep_ms);
    case IP_ST_ACTIVE:
    case IP_ST_THERMAL_THROTTLE:
    case IP_ST_MAINTENANCE:
    default:
        return clamp_period(active_ms);
    }
}

size_t idle_poll_format_json(const struct idle_poll *p, char *buf, size_t cap)
{
    int n;
    if (!p || !buf || cap == 0U) {
        return 0U;
    }
    n = snprintf(buf, cap,
        "{\"timer_wakes\":%llu,\"ipc_wakes\":%llu,\"signal_wakes\":%llu,"
        "\"timeout_wakes\":%llu,\"total_ticks\":%llu}",
        (unsigned long long)p->timer_wakes,
        (unsigned long long)p->ipc_wakes,
        (unsigned long long)p->signal_wakes,
        (unsigned long long)p->timeout_wakes,
        (unsigned long long)p->total_ticks);
    return (n > 0 && (size_t)n < cap) ? (size_t)n : (cap - 1U);
}
