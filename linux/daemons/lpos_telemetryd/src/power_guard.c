/* SPDX-License-Identifier: MIT */
#include "power_guard.h"
#include "lpos_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void power_guard_load_baseline(struct lpos_power_guard *g, const char *path)
{
    FILE *fp;
    char line[128];
    double ewma = 0.0;
    uint32_t samples = 0U;

    if (!g || !path || path[0] == '\0') {
        return;
    }
    fp = fopen(path, "r");
    if (!fp) {
        return; /* cold start: no persisted baseline */
    }
    while (fgets(line, sizeof(line), fp)) {
        double vd = 0.0;
        uint32_t vu = 0U;
        if (strncmp(line, "power_ewma_mw=", 15) == 0) {
            vd = strtod(line + 15, NULL);
            if (vd > 0.0) {
                ewma = vd;
            }
        } else if (strncmp(line, "samples=", 8) == 0) {
            vu = (uint32_t)strtoul(line + 8, NULL, 10);
            if (vu > 0U) {
                samples = vu;
            }
        }
    }
    fclose(fp);
    if (ewma > 0.0) {
        g->power_ewma_mw = ewma;
        g->samples       = (samples > 0U) ? samples : 1U;
        g->baseline_restored = 1;
    }
}

void power_guard_save_baseline(const struct lpos_power_guard *g, const char *path)
{
    FILE *fp;

    if (!g || !path || path[0] == '\0' || g->samples == 0U) {
        return;
    }
    fp = fopen(path, "w");
    if (!fp) {
        return;
    }
    (void)fprintf(fp, "power_ewma_mw=%.3f\nsamples=%u\n",
                  g->power_ewma_mw, (unsigned int)g->samples);
    fclose(fp);
}

static int push_alert(struct lpos_power_guard *g,
                      const char *type, const char *severity, const char *target,
                      const char *summary_zh)
{
    struct lpos_guard_alert *a;

    if (g->alert_count >= PG_MAX_ALERTS) {
        return 0;
    }
    a = &g->alerts[g->alert_count++];
    memset(a, 0, sizeof(*a));
    snprintf(a->type, sizeof(a->type), "%s", type);
    snprintf(a->severity, sizeof(a->severity), "%s", severity);
    snprintf(a->target, sizeof(a->target), "%s", target);
    snprintf(a->summary_zh, sizeof(a->summary_zh), "%s", summary_zh);
    return 1;
}

/*
 * Static governors pin the frequency by design (powersave -> floor,
 * performance -> ceiling, userspace -> explicit userspace pick). Their pinned
 * OPP is a deliberate policy state, not a DVFS governor failure, so the
 * FREQ_STUCK check must not treat them as stuck. An empty/unknown governor
 * string (snapshot read failed) is treated conservatively as dynamic.
 */
static int governor_is_static(const char *gov)
{
    if (!gov || gov[0] == '\0') {
        return 0;
    }
    return strcmp(gov, "powersave") == 0 ||
           strcmp(gov, "performance") == 0 ||
           strcmp(gov, "userspace") == 0;
}

/* Minimum share of the last evidence window's time_in_state ticks that must
 * land in the near-max OPP band (>=95% of scaling_max_freq) before the guard
 * treats high frequency as a sustained stuck-max rather than a transient boost.
 * 750 = 75% of the window. */
#define PG_MAX_BAND_RESIDENCY_X1000  (750U)

void power_guard_init(struct lpos_power_guard *g)
{
    if (!g) {
        return;
    }
    memset(g, 0, sizeof(*g));
}

void power_guard_reset(struct lpos_power_guard *g)
{
    power_guard_init(g);
}

int power_guard_eval(struct lpos_power_guard *g,
                     const struct lpos_sys_snapshot *sys,
                     const struct lpos_evidence *ev,
                     uint32_t active_wl,
                     const struct telem_opts *opts,
                     uint64_t now_ms)
{
    double baseline;
    int low_util;
    int near_min;
    int near_max;
    int residency_high;
    int stuck_high;
    int rearmed;
    uint32_t i;
    uint64_t band_ticks = 0ULL;
    uint64_t total_ticks = 0ULL;
    uint32_t band_share_x1000 = 0U;

    if (!g || !sys || !ev || !opts) {
        return 0;
    }

    g->alert_count = 0U;
    g->last_eval_ms = now_ms;
    g->samples++;

    baseline = g->power_ewma_mw;
    if (g->samples <= 1U) {
        g->power_ewma_mw = (double)sys->power_mw_est;
    } else {
        g->power_ewma_mw = 0.9 * g->power_ewma_mw + 0.1 * (double)sys->power_mw_est;
    }

    low_util = (sys->cpu_util_x10 < opts->guard_min_util_x10);

    /* 1. Stuck at/near maximum OPP while the system is otherwise idle.
     *
     * The decision is based on sustained time_in_state residency over the last
     * evidence window, not on an instantaneous scaling_cur_freq read: a single
     * cpufreq sample can transiently report the top OPP while actual residency
     * stays in a mid OPP. Three traps are still excluded:
     *  - Min-pinned floor: ECO / thermal / powersave cap scaling_max down to
     *    the floor (600000 kHz); that floor is not a near-top OPP.
     *  - Static governors: powersave/performance/userspace pin by design.
     *  - Missing residency source: when time_in_state is unreadable (window
     *    total ticks 0), fall back to the instantaneous near-max check so
     *    platforms without residency evidence keep the legacy behavior.
     */
    near_min = (sys->cpu_min_khz > 0U) &&
               (sys->cpu_freq_khz * 100U <= sys->cpu_min_khz * 115U);
    near_max = (sys->cpu_max_khz > 0U) &&
               (sys->cpu_freq_khz * 100U >= sys->cpu_max_khz * 95U);

    for (i = 0U; i < ev->win_res_n; i++) {
        total_ticks += ev->win_res[i].residency_10ms;
        if (sys->cpu_max_khz > 0U &&
            ev->win_res[i].freq_khz * 100U >= sys->cpu_max_khz * 95U) {
            band_ticks += ev->win_res[i].residency_10ms;
        }
    }
    if (total_ticks > 0ULL) {
        band_share_x1000 = (uint32_t)(band_ticks * 1000ULL / total_ticks);
        residency_high = (band_ticks * 1000ULL >=
                          (uint64_t)PG_MAX_BAND_RESIDENCY_X1000 * total_ticks);
    } else {
        residency_high = near_max;
        band_share_x1000 = 1000U;
    }
    stuck_high = residency_high && !near_min &&
                 !governor_is_static(sys->governor);

    if (stuck_high && low_util && active_wl == 0U) {
        g->freq_streak++;
        g->freq_clear_streak = 0U;
    } else {
        g->freq_clear_streak++;
        g->freq_streak = 0U;
        /* Sustained recovery clears the per-type latch so a later genuine stuck
         * episode can raise the alert again. */
        if (g->freq_clear_streak >= opts->guard_freq_stuck_ticks) {
            g->last_fired_type[0] = '\0';
        }
    }

    /* Per-type re-arm latch: after FREQ_STUCK_MAX has fired, suppress repeat
     * alerts of the same type until the bad condition has been absent for a
     * full streak window. Without this, one persistent condition re-arms as
     * soon as a single sample drops out of the high-frequency band, producing
     * a fresh BlackBox freeze every cycle. */
    rearmed = (g->last_fired_type[0] == '\0') ||
              (strcmp(g->last_fired_type, "FREQ_STUCK_MAX") != 0);

    if (stuck_high && low_util && active_wl == 0U && rearmed &&
        g->freq_streak == opts->guard_freq_stuck_ticks) {
        char sum[200];
        snprintf(sum, sizeof(sum),
                 "CPU 持续驻留最高频点 %u kHz（利用率 %.1f%%，governor=%s，近顶频点窗口驻留 %.1f%%，无持锁），%d 个采样周期未降频",
                 (unsigned int)sys->cpu_freq_khz,
                 (double)sys->cpu_util_x10 / 10.0,
                 sys->governor[0] ? sys->governor : "unknown",
                 (double)band_share_x1000 / 10.0,
                 (unsigned int)g->freq_streak);
        push_alert(g, "FREQ_STUCK_MAX", "CRITICAL", "cpu0", sum);
        snprintf(g->last_fired_type, sizeof(g->last_fired_type), "FREQ_STUCK_MAX");
    }

    /* 2. Suspend failure counter climbing on consecutive samples */
    if (ev->susp_fail_delta > 0U) {
        g->susp_fail_streak++;
    } else {
        g->susp_fail_streak = 0U;
    }
    if (g->susp_fail_streak == opts->guard_suspend_fail_ticks) {
        char sum[160];
        snprintf(sum, sizeof(sum),
                 "suspend_fail 连续 %u 个周期递增（累计 %u 次，失败源: %s）",
                 (unsigned int)g->susp_fail_streak,
                 (unsigned int)ev->suspend_fail,
                 ev->failed_wakeup_source[0] ? ev->failed_wakeup_source : "unknown");
        push_alert(g, "SUSPEND_FAIL_SURGE", "CRITICAL", "suspend", sum);
    }

    /* 3. Power draw regression versus idle EWMA baseline */
    if (g->samples >= 5U && low_util && baseline > 1.0 &&
        (double)sys->power_mw_est >= opts->guard_power_regress_ratio * baseline) {
        char sum[160];
        snprintf(sum, sizeof(sum),
                 "低负载功耗回归: 当前 %u mW 高于基线 %.1f mW 的 %.1fx（利用率 %.1f%%）",
                 (unsigned int)sys->power_mw_est, baseline,
                 opts->guard_power_regress_ratio,
                 (double)sys->cpu_util_x10 / 10.0);
        push_alert(g, "POWER_REGRESSION", "WARN", "system_power", sum);
    }

    return (int)g->alert_count;
}

void power_guard_format_json(const struct lpos_power_guard *g, char *buf, size_t cap)
{
    size_t off = 0U;
    size_t i;

    if (!buf || cap == 0U) {
        return;
    }
    if (!g) {
        snprintf(buf, cap, "{\"ok\":false}");
        return;
    }

    {
        char t_esc[24];
        lpos_json_escape(g->last_fired_type, t_esc, sizeof(t_esc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "{\"samples\":%u,\"power_ewma_mw\":%.1f,\"freq_streak\":%u,"
            "\"freq_clear_streak\":%u,\"susp_fail_streak\":%u,\"last_fired_type\":\"%s\","
            "\"baseline_restored\":%s,\"alerts\":[",
            (unsigned int)g->samples, g->power_ewma_mw,
            (unsigned int)g->freq_streak, (unsigned int)g->freq_clear_streak,
            (unsigned int)g->susp_fail_streak, t_esc,
            g->baseline_restored ? "true" : "false");
    }

    for (i = 0U; i < g->alert_count; i++) {
        const struct lpos_guard_alert *a = &g->alerts[i];
        char t_esc[48], s_esc[160], g_esc[160];
        lpos_json_escape(a->type, t_esc, sizeof(t_esc));
        lpos_json_escape(a->summary_zh, s_esc, sizeof(s_esc));
        lpos_json_escape(a->target, g_esc, sizeof(g_esc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"type\":\"%s\",\"severity\":\"%s\",\"target\":\"%s\",\"summary_zh\":\"%s\"}",
            (i == 0U) ? "" : ",",
            t_esc, a->severity, g_esc, s_esc);
    }
    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "]}");
}
