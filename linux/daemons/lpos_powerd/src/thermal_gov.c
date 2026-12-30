/* SPDX-License-Identifier: MIT */
#include "powerd_internal.h"

#include <stdio.h>

/*
 * Graded thermal governor.
 *
 * Tier 1 (WARM, optional): readings above `thermal_warm_mc` but below the hard
 * threshold engage a soft pre-throttle (single core + ECO ceiling, see
 * powerd_apply_hw_policy). It releases below `thermal_warm_recover_mc`, giving
 * hysteresis so a hovering temperature cannot flap between tiers.
 *
 * Tier 2 (THERMAL_THROTTLE, unchanged hard protection): immediate engagement
 * at `thermal_high_mc`; only releases below `thermal_recover_mc`. A sensor
 * read failure never clears either tier.
 *
 * When warm thresholds are disabled (thermal_warm_mc == 0) the behavior is
 * bit-for-bit identical to the v3.2.0 two-level governor.
 */
int thermal_gov_eval(struct lpos_powerd_ctx *ctx, int32_t real_temp_mc, int temp_valid)
{
    int32_t eff_mc;
    char detail[96];

    if (!ctx) {
        return 0;
    }
    if (ctx->sim_temp_mc > 0) {
        eff_mc = ctx->sim_temp_mc;
    } else if (temp_valid) {
        eff_mc = real_temp_mc;
    } else {
        /* Sensor read failed -> NEVER treat 0 mC as cool recovery; preserve current protection state! */
        return 0;
    }

    /* Tier 2: hard throttle (top precedence, unchanged thresholds). */
    if (!ctx->thermal_throttled && eff_mc >= ctx->cfg.thermal_high_mc) {
        ctx->thermal_throttled = 1;
        ctx->thermal_warm     = 0;
        ctx->thermal_trips++;
        snprintf(detail, sizeof(detail), "temp=%dmC >= high=%dmC (sim=%d)",
                 (int)eff_mc, (int)ctx->cfg.thermal_high_mc,
                 (ctx->sim_temp_mc > 0) ? 1 : 0);
        powerd_log_event(ctx, 201U, "THERMAL_TRIP", detail);
        LPOS_WARN("THERMAL THROTTLE engaged: %s", detail);
        return 1;
    }

    if (ctx->thermal_throttled && eff_mc <= ctx->cfg.thermal_recover_mc) {
        ctx->thermal_throttled = 0;
        ctx->thermal_warm      = 0;
        snprintf(detail, sizeof(detail), "temp=%dmC <= recover=%dmC",
                 (int)eff_mc, (int)ctx->cfg.thermal_recover_mc);
        powerd_log_event(ctx, 202U, "THERMAL_RECOVER", detail);
        LPOS_INFO("THERMAL THROTTLE cleared: %s", detail);
        return 1;
    }

    if (ctx->thermal_throttled) {
        /* Still above the recover threshold: hold hard throttle, warm tier irrelevant. */
        return 0;
    }

    /* Tier 1: optional warm pre-throttle with its own hysteresis. */
    if (ctx->thermal_warm_mc <= 0) {
        return 0;
    }
    if (!ctx->thermal_warm && eff_mc >= ctx->thermal_warm_mc) {
        ctx->thermal_warm = 1;
        snprintf(detail, sizeof(detail), "temp=%dmC >= warm=%dmC (soft tier)",
                 (int)eff_mc, (int)ctx->thermal_warm_mc);
        powerd_log_event(ctx, 203U, "THERMAL_WARM", detail);
        LPOS_WARN("THERMAL WARM engaged: %s", detail);
        return 1;
    }
    if (ctx->thermal_warm && ctx->thermal_warm_recover_mc > 0 &&
        eff_mc <= ctx->thermal_warm_recover_mc) {
        ctx->thermal_warm = 0;
        snprintf(detail, sizeof(detail), "temp=%dmC <= warm_recover=%dmC",
                 (int)eff_mc, (int)ctx->thermal_warm_recover_mc);
        powerd_log_event(ctx, 204U, "THERMAL_WARM_CLEAR", detail);
        LPOS_INFO("THERMAL WARM cleared: %s", detail);
        return 1;
    }

    return 0;
}
