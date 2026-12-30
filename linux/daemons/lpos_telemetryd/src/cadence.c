/* SPDX-License-Identifier: MIT */
#include "cadence.h"

uint32_t telemetry_cadence_decide(struct telem_cadence *c, uint32_t base_ms,
                                   uint32_t slow_ms, uint32_t enter_ticks,
                                   int idle_hint, int active)
{
    if (!c) {
        return base_ms;
    }

    /* Foreground activity exits the slow tier immediately and clears the streak. */
    if (active) {
        c->slow_streak = 0U;
        c->slow        = 0;
        return base_ms;
    }

    if (idle_hint) {
        if (c->slow_streak < enter_ticks) {
            c->slow_streak++;
        }
        c->slow = (c->slow_streak >= enter_ticks) && (slow_ms > base_ms);
    } else {
        c->slow_streak = 0U;
        c->slow        = 0;
    }

    if (c->slow && slow_ms > 0U) {
        return slow_ms;
    }
    return base_ms;
}
