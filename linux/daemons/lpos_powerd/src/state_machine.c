/* SPDX-License-Identifier: MIT */
#include "powerd_internal.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static void notify_telemetryd_refresh(const struct lpos_powerd_ctx *ctx)
{
#ifndef LPOS_HOST_UNIT_TEST
    char tmp[256];
    if (ctx && ctx->cfg.telemetryd_sock[0] != '\0') {
        (void)lpos_ipc_request(ctx->cfg.telemetryd_sock, "REFRESH", tmp, sizeof(tmp), 150);
    }
#else
    (void)ctx;
#endif
}

uint32_t powerd_calc_doze_arm_s(uint32_t planned_s, int has_job, int64_t rem_ms)
{
    uint32_t target = (planned_s >= 4U) ? planned_s : 4U;
    int64_t max_fit;

    if (!has_job) {
        return target;
    }
    if (rem_ms < 5500LL) {
        return 0U;
    }
    max_fit = (rem_ms - 1500LL) / 1000LL;
    if (max_fit < 4LL) {
        return 0U;
    }
    return ((uint32_t)max_fit < target) ? (uint32_t)max_fit : target;
}

const char *powerd_state_name(enum lpos_power_state st)
{
    switch (st) {
    case PWR_ACTIVE:           return "ACTIVE";
    case PWR_ECO:              return "ECO";
    case PWR_DEEP_DOZE:        return "DEEP_DOZE";
    case PWR_THERMAL_THROTTLE: return "THERMAL_THROTTLE";
    case PWR_IDLE_PENDING:     return "IDLE_PENDING";
    case PWR_MAINTENANCE:      return "MAINTENANCE";
    default:                   return "UNKNOWN";
    }
}

const char *powerd_profile_name(enum lpos_profile pr)
{
    switch (pr) {
    case PROF_PERFORMANCE: return "PERFORMANCE";
    case PROF_BALANCED:    return "BALANCED";
    case PROF_ECO:         return "ECO";
    case PROF_AUTO_DOZE:   return "AUTO_DOZE";
    default:               return "UNKNOWN";
    }
}

int powerd_parse_profile(const char *s, enum lpos_profile *out)
{
    if (!s || !out) {
        return -1;
    }
    if (strcasecmp(s, "PERFORMANCE") == 0) { *out = PROF_PERFORMANCE; return 0; }
    if (strcasecmp(s, "BALANCED") == 0)    { *out = PROF_BALANCED;    return 0; }
    if (strcasecmp(s, "ECO") == 0)         { *out = PROF_ECO;         return 0; }
    if (strcasecmp(s, "AUTO_DOZE") == 0)   { *out = PROF_AUTO_DOZE;   return 0; }
    return -1;
}

uint32_t powerd_effective_period_ms(const struct lpos_powerd_ctx *ctx)
{
    uint32_t base = idle_poll_period_ms((int)ctx->state, (int)ctx->profile,
                                         ctx->poll_period_active_ms,
                                         ctx->poll_period_idle_ms,
                                         ctx->poll_period_deep_ms);
    if (ctx->active_idle_slow && ctx->state == PWR_ACTIVE) {
        return ctx->poll_period_active_idle_ms;
    }
    return base;
}

/* Passive observation probes (e.g. telemetryd's 1/s STATUS_JSON snapshot poll and
 * lpos-ctl read-only queries) are NOT foreground activity: they must not reset the
 * idle / slow-tick / idle-frequency-cap timers, otherwise background telemetry polling
 * would keep the daemon permanently "busy" and the low-power idle states never engage. */
int powerd_cmd_is_passive_probe(const char *cmd)
{
    if (!cmd) {
        return 0;
    }
    return (strcmp(cmd, "STATUS_JSON") == 0 ||
            strcmp(cmd, "PING") == 0 ||
            strcmp(cmd, "WAKEUP STATS") == 0 ||
            strcmp(cmd, "WAKELOCK LIST") == 0 ||
            strcmp(cmd, "AUDIT") == 0 ||
            strcmp(cmd, "DOZE STATUS") == 0 ||
            strncmp(cmd, "M0 PING", 7) == 0 ||
            strncmp(cmd, "M0 STATS", 8) == 0 ||
            strncmp(cmd, "JOB LIST", 8) == 0 ||
            strncmp(cmd, "JOB STATS", 9) == 0 ||
            strncmp(cmd, "JOB SHOW", 8) == 0);
}

void powerd_notify_activity(struct lpos_powerd_ctx *ctx)
{
    if (!ctx) {
        return;
    }
    ctx->active_idle_slow         = 0;
    ctx->active_idle_low_since_ms = 0ULL;
    ctx->idle_freq_cap_since_ms   = 0ULL;
    if (ctx->idle_freq_cap_active) {
        ctx->idle_freq_cap_active  = 0;
        ctx->idle_freq_cap_khz_eff = 0U;
        /* Re-apply the normal policy so the previous ceiling is restored. */
        powerd_apply_hw_policy(ctx);
    }
    ctx->last_activity_ms = lpos_mono_ms();
}

static int breaker_active_now(const struct lpos_powerd_ctx *ctx, uint64_t now)
{
    return ctx->doze_breaker_until_ms > 0ULL && now < ctx->doze_breaker_until_ms;
}

/* Clamp the configured idle ceiling to the reported cpuinfo min/max. */
static uint32_t idle_cap_clamp_khz(const struct lpos_powerd_ctx *ctx)
{
    uint32_t k = ctx->idle_freq_cap_cfg_khz;
    if (ctx->last_sys.cpu_min_khz > 0U && k < ctx->last_sys.cpu_min_khz) {
        k = ctx->last_sys.cpu_min_khz;
    }
    if (ctx->last_sys.cpu_max_khz > 0U && k > ctx->last_sys.cpu_max_khz) {
        k = ctx->last_sys.cpu_max_khz;
    }
    return k;
}

static int idle_cap_eligible(const struct lpos_powerd_ctx *ctx)
{
    int64_t job_rem_ms = 0;
    int has_job;

    if (!ctx->idle_freq_cap_enabled) {
        return 0;
    }
    if (ctx->state != PWR_ACTIVE) {
        return 0;
    }
    /* PERFORMANCE races to max; AUTO_DOZE owns its own ECO/doze cadence. */
    if (ctx->profile == PROF_PERFORMANCE || ctx->profile == PROF_AUTO_DOZE) {
        return 0;
    }
    if (ctx->bench_active) {
        return 0;
    }
    if (wakelock_active_count(ctx) > 0U) {
        return 0;
    }
    if (ctx->thermal_throttled || ctx->thermal_warm) {
        return 0;
    }
    /* A due/overdue deferred job is pending work: keep the ceiling up. */
    has_job = job_sched_next_deadline_ms(&ctx->jobs, lpos_boot_ms(), &job_rem_ms);
    if (has_job && job_rem_ms <= 0) {
        return 0;
    }
    return 1;
}

int powerd_idle_freq_cap_eval(struct lpos_powerd_ctx *ctx, uint64_t now_ms)
{
    int eligible;

    if (!ctx) {
        return 0;
    }
    eligible = idle_cap_eligible(ctx);

    /* Currently held: drop on loss of eligibility or an over-threshold util spike. */
    if (ctx->idle_freq_cap_active) {
        if (!eligible ||
            ctx->last_sys.cpu_util_x10 > ctx->idle_freq_cap_exit_util_x10) {
            ctx->idle_freq_cap_active  = 0;
            ctx->idle_freq_cap_khz_eff = 0U;
            ctx->idle_freq_cap_since_ms = 0ULL;
            powerd_log_event(ctx, 425U, "IDLE_FCAP_EXIT", "util/eligibility");
            LPOS_INFO("idle freq cap released (util_x10=%u)",
                      (unsigned int)ctx->last_sys.cpu_util_x10);
            powerd_apply_hw_policy(ctx);
        }
        return ctx->idle_freq_cap_active ? 1 : 0;
    }

    if (!eligible) {
        ctx->idle_freq_cap_since_ms = 0ULL;
        return 0;
    }

    /* Enter streak resets on high util or recent IPC/activity. */
    if (ctx->last_sys.cpu_util_x10 >= ctx->idle_freq_cap_enter_util_x10) {
        ctx->idle_freq_cap_since_ms = 0ULL;
        return 0;
    }
    if (now_ms - ctx->last_activity_ms <
        (uint64_t)ctx->idle_freq_cap_enter_s * 1000ULL) {
        return 0;
    }
    if (ctx->idle_freq_cap_since_ms == 0ULL) {
        ctx->idle_freq_cap_since_ms = now_ms;
    }
    if (now_ms - ctx->idle_freq_cap_since_ms <
        (uint64_t)ctx->idle_freq_cap_enter_s * 1000ULL) {
        return 0;
    }

    ctx->idle_freq_cap_khz_eff  = idle_cap_clamp_khz(ctx);
    ctx->idle_freq_cap_active   = 1;
    powerd_log_event(ctx, 424U, "IDLE_FCAP_ENTER", "active_low_util_idle");
    LPOS_INFO("idle freq cap engaged: ceiling=%ukHz (util_x10=%u)",
              (unsigned int)ctx->idle_freq_cap_khz_eff,
              (unsigned int)ctx->last_sys.cpu_util_x10);
    powerd_apply_hw_policy(ctx);
    return 1;
}

void powerd_log_event(struct lpos_powerd_ctx *ctx, uint32_t code,
                      const char *tag, const char *detail)
{
    struct lpos_rec_event ev;
    if (!ctx || ctx->tsdb.active_dir[0] == '\0') {
        return;
    }
    memset(&ev, 0, sizeof(ev));
    ev.code = code;
    snprintf(ev.tag, sizeof(ev.tag), "%s", tag ? tag : "EVT");
    snprintf(ev.detail, sizeof(ev.detail), "%s", detail ? detail : "");
    (void)lpos_tsdb_append(&ctx->tsdb, TSDB_REC_EVENT, lpos_boot_ms(),
                           &ev, (uint32_t)sizeof(ev), 0);
}

void powerd_reload_runtime_config(struct lpos_powerd_ctx *ctx, const char *cfg_path)
{
    if (!ctx) {
        return;
    }
    ctx->poll_period_active_ms = powerd_conf_u32(cfg_path, "poll_period_active_ms", 1000U);
    ctx->poll_period_idle_ms   = powerd_conf_u32(cfg_path, "poll_period_idle_ms", 2500U);
    ctx->poll_period_deep_ms   = powerd_conf_u32(cfg_path, "poll_period_deep_ms", 5000U);
    ctx->idle_snapshot_div      = powerd_conf_u32(cfg_path, "idle_snapshot_div", 3U);
    if (ctx->idle_snapshot_div < 1U) {
        ctx->idle_snapshot_div = 1U;
    }
    ctx->idle_ping_period_s   = powerd_conf_u32(cfg_path, "idle_ping_period_s", 5U);
    ctx->idle_stats_period_s  = powerd_conf_u32(cfg_path, "idle_stats_period_s", 30U);
    ctx->idle_devpm_period_s  = powerd_conf_u32(cfg_path, "idle_devpm_period_s", 9U);
    if (ctx->idle_ping_period_s < 1U)  ctx->idle_ping_period_s  = 1U;
    if (ctx->idle_stats_period_s < 1U)  ctx->idle_stats_period_s = 1U;
    if (ctx->idle_devpm_period_s < 1U)  ctx->idle_devpm_period_s = 1U;

    ctx->thermal_warm_mc        = powerd_conf_i32(cfg_path, "thermal_warm_mc", 0);
    ctx->thermal_warm_recover_mc = powerd_conf_i32(cfg_path, "thermal_warm_recover_mc", 0);
    ctx->power_cap_max_khz      = powerd_conf_u32(cfg_path, "power_cap_max_khz", 0U);
    ctx->timer_slack_us         = powerd_conf_u32(cfg_path, "timer_slack_us", 200000U);

    /* ACTIVE low-activity adaptive slow tick */
    ctx->active_idle_enter_s        = powerd_conf_u32(cfg_path, "active_idle_enter_s", 8U);
    ctx->poll_period_active_idle_ms = powerd_conf_u32(cfg_path, "poll_period_active_idle_ms", 2000U);
    if (ctx->poll_period_active_idle_ms < 200U) {
        ctx->poll_period_active_idle_ms = 200U;
    }

    /* Deep-sleep failure breaker (consecutive auto-doze failures -> backoff) */
    ctx->doze_fail_breaker      = powerd_conf_u32(cfg_path, "doze_fail_breaker", 3U);
    if (ctx->doze_fail_breaker < 1U) {
        ctx->doze_fail_breaker = 1U;
    }

    /* Idle frequency cap: clamp ACTIVE ceiling when the SoC sits near idle. */
    ctx->idle_freq_cap_enabled        = powerd_conf_bool(cfg_path, "idle_freq_cap_enabled", 1);
    ctx->idle_freq_cap_cfg_khz        = powerd_conf_u32(cfg_path, "idle_freq_cap_khz", 600000U);
    ctx->idle_freq_cap_enter_s        = powerd_conf_u32(cfg_path, "idle_freq_cap_enter_s", 10U);
    ctx->idle_freq_cap_enter_util_x10 = powerd_conf_u32(cfg_path, "idle_freq_cap_enter_util_x10", 150U);
    ctx->idle_freq_cap_exit_util_x10  = powerd_conf_u32(cfg_path, "idle_freq_cap_exit_util_x10", 250U);
    if (ctx->idle_freq_cap_enter_s < 1U) {
        ctx->idle_freq_cap_enter_s = 1U;
    }
    if (ctx->idle_freq_cap_exit_util_x10 < ctx->idle_freq_cap_enter_util_x10) {
        ctx->idle_freq_cap_exit_util_x10 = ctx->idle_freq_cap_enter_util_x10;
    }
    ctx->idle_freq_cap_active    = 0;
    ctx->idle_freq_cap_khz_eff   = 0U;
    ctx->idle_freq_cap_since_ms  = 0ULL;

    idle_poll_init(&ctx->poll);
    idle_window_init(&ctx->idle_hist);
    ctx->current_tick_ms = ctx->poll_period_active_ms;
}

static uint32_t s_to_div(uint32_t period_s, uint32_t tick_ms)
{
    uint32_t div;
    if (tick_ms == 0U) {
        return 1U;
    }
    div = (period_s * 1000U) / tick_ms;
    return div < 1U ? 1U : div;
}

static uint32_t capped_max_khz(const struct lpos_powerd_ctx *ctx, uint32_t profile_max)
{
    uint32_t mx = profile_max;
    if (ctx->power_cap_max_khz > 0U && ctx->power_cap_max_khz < mx) {
        mx = ctx->power_cap_max_khz;
    }
    /* Idle frequency cap stacks UNDER the user powercap: the smaller of the two
     * wins, and it is dropped on exit so the user cap is restored intact. */
    if (ctx->idle_freq_cap_active && ctx->idle_freq_cap_khz_eff > 0U &&
        ctx->idle_freq_cap_khz_eff < mx) {
        mx = ctx->idle_freq_cap_khz_eff;
    }
    return mx;
}

uint32_t powerd_capped_max_khz(const struct lpos_powerd_ctx *ctx, uint32_t profile_max)
{
    return capped_max_khz(ctx, profile_max);
}

/*
 * P10: read-before-write sysfs dedup. On every policy application the daemon
 * previously re-wrote governor / scaling bounds unconditionally, generating
 * redundant sysfs transactions (and the wakeups they imply) even when the
 * hardware was already in the requested state. We read the current governor /
 * freq bounds first and skip the write when they already match. A read failure
 * falls through to the write (safe default).
 */
#define GOV_SYSFS_PATH     "/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"
#define FREQ_MIN_SYSFS_PATH "/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq"
#define FREQ_MAX_SYSFS_PATH "/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq"

static int governor_is(const char *want)
{
    char cur[32];
    if (lpos_read_str(GOV_SYSFS_PATH, cur, sizeof(cur)) != 0) {
        return 0;
    }
    return strcmp(cur, want) == 0;
}

static int freq_bounds_is(uint32_t want_min, uint32_t want_max)
{
    int64_t cur_min = -1;
    int64_t cur_max = -1;
    if (lpos_read_i64(FREQ_MIN_SYSFS_PATH, &cur_min) != 0 ||
        lpos_read_i64(FREQ_MAX_SYSFS_PATH, &cur_max) != 0) {
        return 0;
    }
    return (uint32_t)cur_min == want_min && (uint32_t)cur_max == want_max;
}

static void apply_governor(const char *want)
{
    if (governor_is(want)) {
        return;
    }
    (void)lpos_hal_set_governor(want);
}

static void apply_freq_bounds(uint32_t min_khz, uint32_t max_khz)
{
    if (freq_bounds_is(min_khz, max_khz)) {
        return;
    }
    (void)lpos_hal_set_freq_bounds(min_khz, max_khz);
}

static void set_preferred_dynamic_gov(const struct lpos_powerd_ctx *ctx)
{
    if (ctx && ctx->custom_gov[0] != '\0') {
        if (governor_is(ctx->custom_gov) || lpos_hal_set_governor(ctx->custom_gov) == 0) {
            return;
        }
    }
    if (lpos_hal_set_governor("schedutil") != 0) {
        (void)lpos_hal_set_governor("ondemand");
    }
}

static void transition_state(struct lpos_powerd_ctx *ctx, enum lpos_power_state next,
                             const char *reason)
{
    char detail[96];

    if (ctx->state == next) {
        return;
    }
    snprintf(detail, sizeof(detail), "%s -> %s (%s)",
             powerd_state_name(ctx->state), powerd_state_name(next),
             reason ? reason : "policy");
    /* Leaving ACTIVE drops the idle ceiling clamp before the new policy applies. */
    if (next != PWR_ACTIVE && ctx->idle_freq_cap_active) {
        ctx->idle_freq_cap_active  = 0;
        ctx->idle_freq_cap_khz_eff = 0U;
    }
    ctx->state = next;
    ctx->state_enter_ms = lpos_mono_ms();
    ctx->state_transitions++;
    powerd_log_event(ctx, 401U, "STATE_CHG", detail);
    LPOS_INFO("state transition: %s", detail);
    powerd_apply_hw_policy(ctx);
}

void powerd_apply_hw_policy(struct lpos_powerd_ctx *ctx)
{
    /* Thermal protection ALWAYS has top precedence across ALL states (including DEEP_DOZE & bench!) */
    if (ctx->thermal_throttled || ctx->state == PWR_THERMAL_THROTTLE) {
        (void)lpos_hal_set_cpu_online(1, 0);
        (void)lpos_hal_set_cpu_online(2, 0);
        apply_governor("powersave");
        apply_freq_bounds(600000U, 600000U);
        dev_pm_apply_policy(&ctx->dev_pm, (int)PWR_THERMAL_THROTTLE, (int)ctx->profile);
        return;
    }

    /* Warm pre-throttle tier: drop to one core + ECO ceiling before the hard trip fires. */
    if (ctx->thermal_warm) {
        (void)lpos_hal_set_cpu_online(1, 0);
        (void)lpos_hal_set_cpu_online(2, 0);
        apply_governor("powersave");
        apply_freq_bounds(600000U, capped_max_khz(ctx, ctx->cfg.eco_max_khz));
        dev_pm_apply_policy(&ctx->dev_pm, (int)PWR_ECO, (int)ctx->profile);
        return;
    }

    /* While an authorized benchmark holds the lease, do not fight its CPU/freq setup */
    if (ctx->bench_active) {
        return;
    }

    if (ctx->state == PWR_DEEP_DOZE) {
        /* Explicit pre-sleep floor: NEVER fall through to PWR_ACTIVE / BALANCED! */
        (void)lpos_hal_set_cpu_online(1, 0);
        (void)lpos_hal_set_cpu_online(2, 0);
        apply_governor("powersave");
        apply_freq_bounds(600000U, capped_max_khz(ctx, ctx->cfg.eco_max_khz));
        return;
    }

    if (ctx->state == PWR_ECO || ctx->state == PWR_IDLE_PENDING) {
        (void)lpos_hal_set_cpu_online(1, 0);
        (void)lpos_hal_set_cpu_online(2, 0);
        apply_governor("powersave");
        apply_freq_bounds(600000U, capped_max_khz(ctx, ctx->cfg.eco_max_khz));
        dev_pm_apply_policy(&ctx->dev_pm, (int)ctx->state, (int)ctx->profile);
        return;
    }

    if (ctx->state == PWR_MAINTENANCE) {
        /* Race-to-Idle maintenance window: bring cores up to finish batched jobs quickly */
        (void)lpos_hal_set_cpu_online(1, 1);
        (void)lpos_hal_set_cpu_online(2, 1);
        set_preferred_dynamic_gov(ctx);
        apply_freq_bounds(600000U, capped_max_khz(ctx, ctx->cfg.balanced_max_khz));
        dev_pm_apply_policy(&ctx->dev_pm, (int)ctx->state, (int)ctx->profile);
        return;
    }

    /* PWR_ACTIVE: configure according to selected profile */
    switch (ctx->profile) {
    case PROF_PERFORMANCE:
        (void)lpos_hal_set_cpu_online(1, 1);
        (void)lpos_hal_set_cpu_online(2, 1);
        apply_governor("performance");
        apply_freq_bounds(600000U, capped_max_khz(ctx, 1608000U));
        break;
    case PROF_ECO:
        (void)lpos_hal_set_cpu_online(1, 0);
        (void)lpos_hal_set_cpu_online(2, 0);
        apply_governor("powersave");
        apply_freq_bounds(600000U, capped_max_khz(ctx, ctx->cfg.eco_max_khz));
        break;
    case PROF_BALANCED:
    case PROF_AUTO_DOZE:
    default:
        (void)lpos_hal_set_cpu_online(1, 1);
        (void)lpos_hal_set_cpu_online(2, 1);
        set_preferred_dynamic_gov(ctx);
        /* 1200 MHz caps vdd_arm at 898.9 mV sweet spot (avoids 1072.8 mV +89% step) */
        apply_freq_bounds(600000U, capped_max_khz(ctx, ctx->cfg.balanced_max_khz));
        break;
    }
    dev_pm_apply_policy(&ctx->dev_pm, (int)ctx->state, (int)ctx->profile);
}

int powerd_set_profile(struct lpos_powerd_ctx *ctx, enum lpos_profile pr)
{
    char detail[96];

    ctx->profile = pr;
    /* Switching power profile explicitly clears any Scheduler-Lab custom governor override */
    ctx->custom_gov[0] = '\0';
    /* Profile change drops any idle ceiling clamp before re-applying policy. */
    ctx->idle_freq_cap_active   = 0;
    ctx->idle_freq_cap_khz_eff  = 0U;
    ctx->idle_freq_cap_since_ms = 0ULL;
    ctx->last_activity_ms = lpos_mono_ms();
    ctx->doze_next_sleep_s = (ctx->cfg.doze_min_sleep_s >= 4U) ? ctx->cfg.doze_min_sleep_s : 6U;
    ctx->doze_short_wakes  = 0U;
    ctx->doze_busy_ticks   = 0U;
    snprintf(detail, sizeof(detail), "profile=%s", powerd_profile_name(pr));
    powerd_log_event(ctx, 402U, "PROFILE", detail);
    LPOS_INFO("power profile set to %s", powerd_profile_name(pr));

    if (!ctx->thermal_throttled && !ctx->bench_active) {
        if (pr == PROF_ECO) {
            transition_state(ctx, PWR_ECO, "profile=ECO");
        } else {
            if (ctx->state != PWR_ACTIVE) {
                transition_state(ctx, PWR_ACTIVE, detail);
            } else {
                powerd_apply_hw_policy(ctx);
            }
        }
    }
    notify_telemetryd_refresh(ctx);
    return 0;
}

int powerd_set_custom_gov(struct lpos_powerd_ctx *ctx, const char *gov,
                          char *resp, size_t cap)
{
    int auto_switched = 0;

    if (!ctx || !gov ||
        (strcmp(gov, "schedutil") != 0 && strcmp(gov, "ondemand") != 0 &&
         strcmp(gov, "conservative") != 0 && strcmp(gov, "performance") != 0 &&
         strcmp(gov, "powersave") != 0)) {
        if (resp && cap > 0U) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"INVALID_GOVERNOR\"}\n");
        }
        return -EINVAL;
    }
    if (ctx->thermal_throttled || ctx->state == PWR_THERMAL_THROTTLE) {
        if (resp && cap > 0U) {
            snprintf(resp, cap,
                     "{\"ok\":false,\"error\":\"THERMAL_THROTTLED\","
                     "\"hint\":\"高温保护限频中，禁止切换调频器\"}\n");
        }
        return -EBUSY;
    }
    if (ctx->bench_active) {
        if (resp && cap > 0U) {
            snprintf(resp, cap,
                     "{\"ok\":false,\"error\":\"BENCH_ACTIVE\",\"bench_mode\":\"%s\","
                     "\"hint\":\"压测引擎正在接管频率与核数，请等待结束或先停止压测\"}\n",
                     ctx->bench_mode);
        }
        return -EBUSY;
    }

    if (strcmp(gov, "performance") == 0) {
        (void)powerd_set_profile(ctx, PROF_PERFORMANCE);
        auto_switched = 1;
    } else if (strcmp(gov, "powersave") == 0) {
        (void)powerd_set_profile(ctx, PROF_ECO);
        auto_switched = 1;
    } else {
        /* Dynamic governor selected in Scheduler Lab: ensure dynamic profile & bounds match! */
        snprintf(ctx->custom_gov, sizeof(ctx->custom_gov), "%s", gov);
        if (ctx->profile == PROF_PERFORMANCE || ctx->profile == PROF_ECO) {
            ctx->profile = PROF_BALANCED;
            auto_switched = 1;
        }
        ctx->last_activity_ms = lpos_mono_ms();
        ctx->doze_busy_ticks  = 0U;
        if (ctx->state != PWR_ACTIVE) {
            transition_state(ctx, PWR_ACTIVE, "custom_gov");
        } else {
            powerd_apply_hw_policy(ctx);
        }
#ifndef LPOS_HOST_UNIT_TEST
        if (lpos_hal_set_governor(gov) != 0) {
            ctx->custom_gov[0] = '\0';
            if (resp && cap > 0U) {
                snprintf(resp, cap, "{\"ok\":false,\"error\":\"SET_GOV_FAILED\"}\n");
            }
            return -EIO;
        }
#endif
        powerd_log_event(ctx, 403U, "GOV_CHG", gov);
    }

    if (resp && cap > 0U) {
        snprintf(resp, cap,
                 "{\"ok\":true,\"governor\":\"%s\",\"profile\":\"%s\",\"state\":\"%s\","
                 "\"custom_gov\":\"%s\",\"auto_switched_profile\":%s}\n",
                 gov, powerd_profile_name(ctx->profile), powerd_state_name(ctx->state),
                 ctx->custom_gov, auto_switched ? "true" : "false");
    }
    notify_telemetryd_refresh(ctx);
    return 0;
}

int powerd_bench_begin(struct lpos_powerd_ctx *ctx, const char *mode,
                       uint32_t timeout_ms, int pid, char *resp, size_t cap)
{
    uint64_t now = lpos_mono_ms();

    if (!ctx) {
        return -EINVAL;
    }
    if (ctx->thermal_throttled || ctx->state == PWR_THERMAL_THROTTLE) {
        if (resp && cap > 0U) {
            snprintf(resp, cap,
                     "{\"ok\":false,\"error\":\"THERMAL_THROTTLED\","
                     "\"hint\":\"当前处于高温限频保护状态，拒绝启动硬件压测\"}\n");
        }
        return -EBUSY;
    }
    if (ctx->bench_active) {
        if (resp && cap > 0U) {
            snprintf(resp, cap,
                     "{\"ok\":false,\"error\":\"BENCH_ALREADY_RUNNING\","
                     "\"bench_mode\":\"%s\",\"active_lease_id\":%u}\n",
                     ctx->bench_mode, (unsigned int)ctx->bench_lease_id);
        }
        return -EBUSY;
    }

    ctx->bench_next_lease_id++;
    if (ctx->bench_next_lease_id == 0U) {
        ctx->bench_next_lease_id = 1U;
    }
    /* Benchmark takes over CPU/freq: drop any idle ceiling clamp. */
    ctx->idle_freq_cap_active   = 0;
    ctx->idle_freq_cap_khz_eff  = 0U;
    ctx->idle_freq_cap_since_ms = 0ULL;
    ctx->bench_active     = 1;
    ctx->bench_lease_id   = ctx->bench_next_lease_id;
    ctx->bench_pid        = (pid > 1) ? pid : 0;
    ctx->bench_start_ms   = now;
    ctx->bench_timeout_ms = (timeout_ms >= 5000U && timeout_ms <= 300000U) ? timeout_ms : 120000U;
    snprintf(ctx->bench_mode, sizeof(ctx->bench_mode), "%s",
             (mode && mode[0] != '\0') ? mode : "bench");
    ctx->last_activity_ms = now;
    ctx->doze_busy_ticks  = 0U;

    /* Pause AUTO_DOZE / ECO cleanly without fighting lpos_bench's own hardware setup */
    if (ctx->state != PWR_ACTIVE) {
        ctx->state = PWR_ACTIVE;
        ctx->state_enter_ms = now;
        ctx->state_transitions++;
    }
    powerd_log_event(ctx, 418U, "BENCH_BEGIN", ctx->bench_mode);
    LPOS_INFO("benchmark lease acquired: id=%u mode=%s pid=%d (timeout=%u ms, saved_profile=%s)",
              (unsigned int)ctx->bench_lease_id, ctx->bench_mode, ctx->bench_pid,
              (unsigned int)ctx->bench_timeout_ms,
              powerd_profile_name(ctx->profile));

    if (resp && cap > 0U) {
        snprintf(resp, cap,
                 "{\"ok\":true,\"bench_active\":true,\"lease_id\":%u,\"bench_mode\":\"%s\","
                 "\"saved_profile\":\"%s\",\"saved_custom_gov\":\"%s\"}\n",
                 (unsigned int)ctx->bench_lease_id, ctx->bench_mode,
                 powerd_profile_name(ctx->profile), ctx->custom_gov);
    }
    return 0;
}

int powerd_bench_check(const struct lpos_powerd_ctx *ctx, uint32_t lease_id,
                       char *resp, size_t cap)
{
    int valid;
    if (!ctx) {
        return -EINVAL;
    }
    valid = (ctx->bench_active && !ctx->thermal_throttled &&
             lease_id != 0U && lease_id == ctx->bench_lease_id) ? 1 : 0;
    if (resp && cap > 0U) {
        snprintf(resp, cap,
                 "{\"ok\":true,\"valid\":%s,\"bench_active\":%s,"
                 "\"active_lease_id\":%u,\"thermal_throttled\":%s}\n",
                 valid ? "true" : "false",
                 ctx->bench_active ? "true" : "false",
                 (unsigned int)ctx->bench_lease_id,
                 ctx->thermal_throttled ? "true" : "false");
    }
    return valid ? 0 : -EPERM;
}

int powerd_bench_end(struct lpos_powerd_ctx *ctx, uint32_t lease_id,
                     char *resp, size_t cap)
{
    char old_mode[24];
    int was_active;
    int old_pid;

    if (!ctx) {
        return -EINVAL;
    }
    if (lease_id > 0U && ctx->bench_active && lease_id != ctx->bench_lease_id) {
        if (resp && cap > 0U) {
            snprintf(resp, cap,
                     "{\"ok\":false,\"error\":\"LEASE_MISMATCH\","
                     "\"active_lease_id\":%u}\n",
                     (unsigned int)ctx->bench_lease_id);
        }
        return -EPERM;
    }
    was_active = ctx->bench_active;
    old_pid    = ctx->bench_pid;
    snprintf(old_mode, sizeof(old_mode), "%s", ctx->bench_mode);
#ifndef LPOS_HOST_UNIT_TEST
    if (lease_id == 0U && was_active && old_pid > 1) {
        (void)kill((pid_t)old_pid, SIGTERM);
    }
#else
    (void)old_pid;
#endif
    ctx->bench_active     = 0;
    ctx->bench_lease_id   = 0U;
    ctx->bench_pid        = 0;
    ctx->bench_mode[0]    = '\0';
    ctx->bench_start_ms   = 0ULL;
    ctx->bench_timeout_ms = 0U;
    ctx->last_activity_ms = lpos_mono_ms();
    ctx->doze_busy_ticks  = 0U;

    /* Re-evaluate thermal safety and atomically restore exact active profile policy */
    (void)lpos_hal_read_snapshot(&ctx->last_sys);
    (void)thermal_gov_eval(ctx, ctx->last_sys.temp_mc, ctx->last_sys.temp_valid);
    if (ctx->thermal_throttled) {
        if (ctx->state != PWR_THERMAL_THROTTLE) {
            transition_state(ctx, PWR_THERMAL_THROTTLE, "bench_end_thermal");
        } else {
            powerd_apply_hw_policy(ctx);
        }
    } else if (ctx->profile == PROF_ECO) {
        if (ctx->state != PWR_ECO) {
            transition_state(ctx, PWR_ECO, "bench_end_restore_eco");
        } else {
            powerd_apply_hw_policy(ctx);
        }
    } else {
        if (ctx->state != PWR_ACTIVE) {
            transition_state(ctx, PWR_ACTIVE, "bench_end_restore_active");
        } else {
            powerd_apply_hw_policy(ctx);
        }
    }

    if (was_active) {
        powerd_log_event(ctx, 419U, "BENCH_END", old_mode[0] ? old_mode : "bench");
        LPOS_INFO("benchmark lease released (%s) -> restored profile=%s state=%s custom_gov=%s",
                  old_mode, powerd_profile_name(ctx->profile), powerd_state_name(ctx->state),
                  ctx->custom_gov[0] ? ctx->custom_gov : "default");
    }

    notify_telemetryd_refresh(ctx);
    if (resp && cap > 0U) {
        snprintf(resp, cap,
                 "{\"ok\":true,\"bench_active\":false,\"restored_profile\":\"%s\","
                 "\"state\":\"%s\",\"custom_gov\":\"%s\"}\n",
                 powerd_profile_name(ctx->profile), powerd_state_name(ctx->state),
                 ctx->custom_gov);
    }
    return 0;
}

static int powerd_exec_single_job(const struct lpos_job *job, void *user_ctx)
{
    struct lpos_powerd_ctx *ctx = (struct lpos_powerd_ctx *)user_ctx;
    if (!ctx || !job) {
        return -EINVAL;
    }
    if (strcmp(job->action, "m0_sync") == 0 || strcmp(job->action, "sensor") == 0) {
        uint32_t drained = 0U;
        if (!ctx->m0_online) {
            return -ENODEV;
        }
        return m0_bridge_drain_batch(ctx, &drained);
    } else if (strcmp(job->action, "tsdb_flush") == 0 || strcmp(job->action, "storage") == 0) {
        /* Real durable WAL fdatasync instead of read-only stats query */
        return lpos_tsdb_sync(&ctx->tsdb);
    } else if (strcmp(job->action, "sys_audit") == 0 || strcmp(job->action, "report") == 0) {
        struct lpos_wakeup_src srcs[8];
        size_t n = 0U;
        return lpos_hal_read_wakeup_sources(srcs, 8U, &n);
    }
    return 0;
}

uint32_t powerd_run_job_batch(struct lpos_powerd_ctx *ctx, enum lpos_job_tick_mode mode,
                              char *summary, size_t summary_cap)
{
    char names[160];
    uint32_t ran;

    names[0] = '\0';
    ran = job_sched_tick(&ctx->jobs, lpos_boot_ms(), mode,
                         powerd_exec_single_job, ctx, names, sizeof(names));
    if (ran > 0U) {
        char detail[128];
        snprintf(detail, sizeof(detail), "batch#%u (%u jobs: %.40s) ok=%u fail=%u saved=%u",
                 (unsigned int)ctx->jobs.total_batches,
                 (unsigned int)ran,
                 names,
                 (unsigned int)ctx->jobs.exec_ok,
                 (unsigned int)ctx->jobs.exec_fail,
                 (unsigned int)ctx->jobs.coalesced_saved);
        powerd_log_event(ctx, 410U, "JOB_BATCH", detail);
        LPOS_INFO("JobScheduler %s", detail);
    }
    if (summary && summary_cap > 0U) {
        snprintf(summary, summary_cap, "%s", names);
    }
    return ran;
}

static int execute_deep_sleep_internal(struct lpos_powerd_ctx *ctx, uint32_t arm_sec,
                                       int auto_doze_mode, int allow_no_m0,
                                       char *resp, size_t resp_cap);

static void powerd_update_led(const struct lpos_powerd_ctx *ctx)
{
    if (!ctx) {
        return;
    }
    switch (ctx->state) {
    case PWR_DEEP_DOZE:
        /* Deep sleep: LED completely OFF (held dark across ARMOFF_DDRPD) */
        (void)lpos_hal_led_set(0);
        break;
    case PWR_THERMAL_THROTTLE:
        /* Thermal throttle: solid ON alert */
        (void)lpos_hal_led_set(1);
        break;
    case PWR_ECO:
    case PWR_IDLE_PENDING:
        /* ECO / idle countdown: slow blink (1s ON, 2s OFF) */
        (void)lpos_hal_led_set((ctx->tick_cnt % 3U) == 0U ? 1 : 0);
        break;
    case PWR_ACTIVE:
    case PWR_MAINTENANCE:
    default:
        /* Normal running / maintenance: steady 0.5 Hz blink (1s ON, 1s OFF) */
        (void)lpos_hal_led_set((ctx->tick_cnt % 2U) == 0U ? 1 : 0);
        break;
    }
}

static void eval_active_idle_slow(struct lpos_powerd_ctx *ctx, uint64_t now)
{
    int eligible;
    int busy;
    int has_job;
    int64_t rem_ms = 0;

    eligible = (ctx->state == PWR_ACTIVE &&
                ctx->profile != PROF_AUTO_DOZE &&
                ctx->profile != PROF_PERFORMANCE &&
                !ctx->bench_active &&
                ctx->active_idle_enter_s > 0U);
    if (!eligible) {
        /* ECO / AUTO_DOZE / PERFORMANCE manage their own activity clock: just clear
         * the ACTIVE slow-tick state here, do NOT mark foreground activity (that would
         * reset last_activity_ms every tick and starve AUTO_DOZE's idle countdown). */
        if (ctx->active_idle_slow) {
            powerd_log_event(ctx, 422U, "ACTIVE_SLOW", "exit not_active_eligible");
            LPOS_INFO("active_idle_slow exited (not eligible)");
        }
        ctx->active_idle_slow = 0;
        ctx->active_idle_low_since_ms = 0ULL;
        return;
    }

    busy = (wakelock_active_count(ctx) > 0U ||
            ctx->thermal_throttled || ctx->thermal_warm ||
            ctx->last_sys.cpu_util_x10 >= 350U);
    has_job = job_sched_next_deadline_ms(&ctx->jobs, lpos_boot_ms(), &rem_ms);

    if (busy || (has_job && rem_ms <= 0)) {
        if (ctx->active_idle_slow) {
            powerd_log_event(ctx, 422U, "ACTIVE_SLOW", "exit busy/wakelock/thermal/job");
            LPOS_INFO("active_idle_slow exited");
        }
        powerd_notify_activity(ctx);
        return;
    }

    if (ctx->active_idle_low_since_ms == 0ULL) {
        ctx->active_idle_low_since_ms = now;
    }
    if ((now - ctx->active_idle_low_since_ms) >=
        (uint64_t)ctx->active_idle_enter_s * 1000ULL) {
        if (!ctx->active_idle_slow) {
            ctx->active_idle_slow = 1;
            powerd_log_event(ctx, 422U, "ACTIVE_SLOW", "enter low-activity slow tick");
            LPOS_INFO("active_idle_slow entered: slow tick=%ums",
                      (unsigned int)ctx->poll_period_active_idle_ms);
        }
    }
}

void powerd_state_tick(struct lpos_powerd_ctx *ctx)
{
    uint64_t now = lpos_mono_ms();
    uint32_t active_wl;
    int idle_state;
    int low_idle;
    uint32_t ping_div, stats_div, devpm_div;

    ctx->tick_cnt++;
    ctx->current_tick_ms = powerd_effective_period_ms(ctx);
    idle_state = (ctx->state == PWR_ECO || ctx->state == PWR_IDLE_PENDING);
    /* ACTIVE low-activity slow mode shares the idle downsampling cadence. */
    low_idle = idle_state || ctx->active_idle_slow;

    /*
     * Snapshot gating: active / thermal / maintenance take the full snapshot
     * every tick. In ECO / IDLE_PENDING (and ACTIVE slow) the heavy sysfs sweep
     * (8x SARADC IIO, /proc/interrupts, clk_summary, meminfo) is stretched to
     * one in N ticks; the temperature zone is still polled every tick so
     * warm/hot protection stays responsive.
     */
    if (!low_idle || (ctx->tick_cnt % ctx->idle_snapshot_div) == 0U) {
        (void)lpos_hal_read_snapshot(&ctx->last_sys);
    } else {
        int64_t temp_val = 0;
        if (lpos_read_i64("/sys/class/thermal/thermal_zone0/temp", &temp_val) == 0) {
            ctx->last_sys.temp_mc    = (int32_t)temp_val;
            ctx->last_sys.temp_valid = 1;
        } else {
            ctx->last_sys.temp_valid = 0;
        }
    }
    wakelock_tick(ctx, now);

    /* Adaptive M0 / dev_pm cadence: fast while busy, stretched while idle.
     * Periods are configured in seconds; convert to a tick divisor using the
     * current adaptive tick period so the wall-clock cadence holds regardless
     * of the poll interval. */
    ping_div  = low_idle ? s_to_div(ctx->idle_ping_period_s, ctx->current_tick_ms)  : 2U;
    stats_div  = low_idle ? s_to_div(ctx->idle_stats_period_s, ctx->current_tick_ms) : 10U;
    devpm_div  = low_idle ? s_to_div(ctx->idle_devpm_period_s, ctx->current_tick_ms) : 3U;
    if ((ctx->tick_cnt % ping_div) == 0U) {
        (void)m0_bridge_refresh(ctx);
    }
    if ((ctx->tick_cnt % stats_div) == 0U && ctx->m0_online) {
        (void)m0_bridge_sync_stats(ctx);
    }
    if ((ctx->tick_cnt % devpm_div) == 0U) {
        if (dev_pm_tick(&ctx->dev_pm, (int)ctx->state, (int)ctx->profile)) {
            powerd_log_event(ctx, 416U, "DEVPM_CTRL", "eth0 auto-down (ECO no-carrier 6s)");
            LPOS_INFO("DEVPM: eth0 auto-downed after 6s no-carrier in %s",
                      powerd_state_name(ctx->state));
        }
    }

    /* Fail-safe lease expiration if an external benchmark died abnormally (e.g. SIGKILL) */
    if (ctx->bench_active && ctx->bench_timeout_ms > 0U &&
        (now - ctx->bench_start_ms) >= (uint64_t)ctx->bench_timeout_ms) {
        LPOS_WARN("benchmark lease expired (%s), restoring profile policy", ctx->bench_mode);
        (void)powerd_bench_end(ctx, 0U, NULL, 0U);
    }

    /* Thermal protection overrides all power profiles (and preempts any active benchmark) */
    (void)thermal_gov_eval(ctx, ctx->last_sys.temp_mc, ctx->last_sys.temp_valid);
    if (ctx->thermal_throttled) {
        if (ctx->bench_active) {
#ifndef LPOS_HOST_UNIT_TEST
            if (ctx->bench_pid > 1) {
                (void)kill((pid_t)ctx->bench_pid, SIGTERM);
            }
#endif
            ctx->bench_active   = 0;
            ctx->bench_lease_id = 0U;
            ctx->bench_pid      = 0;
            ctx->bench_mode[0]  = '\0';
            powerd_log_event(ctx, 419U, "BENCH_END", "preempted_by_thermal");
        }
        if (ctx->state != PWR_THERMAL_THROTTLE) {
            transition_state(ctx, PWR_THERMAL_THROTTLE, "thermal_high");
        } else if (ctx->last_sys.cpu_online_cnt > 1U || ctx->last_sys.cpu_max_khz > 600000U) {
            /* Re-apply ceiling if an external tool (e.g. benchmark) attempted to raise cores/freq */
            powerd_apply_hw_policy(ctx);
        }
    } else if (ctx->bench_active) {
        /* Benchmark holds the hardware lease: pause AUTO_DOZE/ECO transitions cleanly */
        ctx->last_activity_ms = now;
        ctx->doze_busy_ticks  = 0U;
    } else if (ctx->state == PWR_THERMAL_THROTTLE) {
        transition_state(ctx, (ctx->profile == PROF_ECO) ? PWR_ECO : PWR_ACTIVE,
                         "thermal_recover");
    } else {
        active_wl = wakelock_active_count(ctx);
        if (ctx->profile == PROF_ECO) {
            transition_state(ctx, PWR_ECO, "profile=ECO");
        } else if (ctx->profile == PROF_AUTO_DOZE) {
            if (active_wl > 0U) {
                ctx->last_activity_ms = now;
                ctx->doze_busy_ticks  = 0U;
                ctx->doze_next_sleep_s = (ctx->cfg.doze_min_sleep_s >= 4U)
                                         ? ctx->cfg.doze_min_sleep_s : 6U;
                transition_state(ctx, PWR_ACTIVE, "wakelock_active");
            } else if (ctx->state != PWR_MAINTENANCE &&
                       ctx->last_sys.cpu_util_x10 >= ((ctx->state == PWR_ECO || ctx->state == PWR_IDLE_PENDING) ? 650U : 350U)) {
                /* Capacity-aware foreground busy detector:
                 * - ACTIVE (3 cores @ 1.2GHz): >=35% for 2 consecutive ticks
                 * - ECO/IDLE_PENDING (1 core @ 600MHz): >=65% for 3 consecutive ticks so
                 *   light telemetry/ADB ripples never falsely abort AUTO_DOZE! */
                uint32_t need_ticks = (ctx->state == PWR_ECO || ctx->state == PWR_IDLE_PENDING) ? 3U : 2U;
                ctx->doze_busy_ticks++;
                if (ctx->doze_busy_ticks >= need_ticks) {
                    ctx->last_activity_ms = now;
                    ctx->doze_next_sleep_s = (ctx->cfg.doze_min_sleep_s >= 4U)
                                             ? ctx->cfg.doze_min_sleep_s : 6U;
                    if (ctx->state != PWR_ACTIVE) {
                        transition_state(ctx, PWR_ACTIVE, "foreground_busy");
                    }
                }
            } else {
                ctx->doze_busy_ticks = 0U;
                if (ctx->state == PWR_ACTIVE) {
                    if ((now - ctx->last_activity_ms) >= (uint64_t)ctx->cfg.eco_idle_ms) {
                        transition_state(ctx, PWR_ECO, "auto_doze_eco");
                    }
                } else if (ctx->state == PWR_ECO) {
                    if ((now - ctx->state_enter_ms) >= (uint64_t)ctx->cfg.doze_idle_ms) {
                        if (ctx->doze_short_wakes >= 3U) {
                            /* Frequent unexpected wakeups -> stay safely in ECO */
                        } else {
                            transition_state(ctx, PWR_IDLE_PENDING, "auto_doze_pending");
                        }
                    }
                } else if (ctx->state == PWR_IDLE_PENDING) {
                    if ((now - ctx->state_enter_ms) >= 3000ULL) {
                        if (breaker_active_now(ctx, now)) {
                            /* Deep-sleep failure breaker: stay in ECO through the
                             * exponential-backoff window, skipping the M0
                             * pre-check PING as well. Auto-doze only; manual
                             * SLEEP command is still allowed. */
                            ctx->doze_blocked_cnt++;
                            powerd_log_event(ctx, 423U, "DOZE_SKIP", "fail_breaker_backoff");
                            transition_state(ctx, PWR_ECO, "fail_breaker_backoff");
                        } else {
                        (void)m0_bridge_refresh(ctx);
                        if (!ctx->m0_online) {
                            ctx->doze_blocked_cnt++;
                            powerd_log_event(ctx, 412U, "DOZE_SKIP", "m0_offline_block_deep_doze");
                            transition_state(ctx, PWR_ECO, "m0_offline_block_doze");
                        } else {
                            uint32_t max_s = (ctx->cfg.doze_max_sleep_s >= 4U && ctx->cfg.doze_max_sleep_s <= 14U)
                                             ? ctx->cfg.doze_max_sleep_s : 14U;
                            uint32_t min_s = (ctx->cfg.doze_min_sleep_s >= 4U && ctx->cfg.doze_min_sleep_s <= max_s)
                                             ? ctx->cfg.doze_min_sleep_s : 6U;
                            uint32_t arm_s = (ctx->doze_next_sleep_s >= min_s && ctx->doze_next_sleep_s <= max_s)
                                             ? ctx->doze_next_sleep_s : min_s;
                            /* Predictive tier: recent idle windows may justify a longer residency. */
                            uint32_t pred_s = idle_window_predict_s(&ctx->idle_hist, min_s, max_s);
                            uint64_t idle_ms = (now >= ctx->last_activity_ms)
                                                ? (now - ctx->last_activity_ms) : 0ULL;
                            int64_t rem_ms = 0;
                            int has_job = job_sched_next_deadline_ms(&ctx->jobs, lpos_boot_ms(), &rem_ms);
                            uint32_t fit_arm_s;
                            char tmp_resp[768];

                            if (pred_s > arm_s) {
                                arm_s = pred_s;
                            }

                            if (has_job && rem_ms <= 0) {
                                /* Overdue/due job -> run immediately before considering sleep */
                                (void)powerd_run_job_batch(ctx, JOB_TICK_NORMAL, NULL, 0U);
                                has_job = job_sched_next_deadline_ms(&ctx->jobs, lpos_boot_ms(), &rem_ms);
                            }
                            fit_arm_s = powerd_calc_doze_arm_s(arm_s, has_job, rem_ms);
                            if (fit_arm_s == 0U) {
                                /* Remaining time cannot cover min 4s sleep + 1500ms suspend/resume margin */
                                LPOS_INFO("AUTO_DOZE skipping deep sleep: job due in %lld ms",
                                          (long long)rem_ms);
                            } else {
                                arm_s = fit_arm_s;
                                idle_window_push(&ctx->idle_hist, (uint32_t)idle_ms);
                                LPOS_INFO("AUTO_DOZE entering DEEP_DOZE (arm_s=%u, cycle=%u, idle_ms=%llu)",
                                          (unsigned int)arm_s, (unsigned int)(ctx->doze_auto_cycles + 1U),
                                          (unsigned long long)idle_ms);
                                (void)execute_deep_sleep_internal(ctx, arm_s, 1, 0, tmp_resp, sizeof(tmp_resp));
                            }
                        }
                        }
                    }
                } else if (ctx->state == PWR_MAINTENANCE) {
                    uint32_t maint_ms = (ctx->cfg.doze_maint_ms >= 2000U) ? ctx->cfg.doze_maint_ms : 5000U;
                    if ((now - ctx->state_enter_ms) >= (uint64_t)maint_ms) {
                        if (ctx->doze_short_wakes >= 3U) {
                            powerd_log_event(ctx, 413U, "DOZE_BREAKER", "frequent_wake_drop_to_eco");
                            transition_state(ctx, PWR_ECO, "doze_short_wake_breaker");
                        } else {
                            transition_state(ctx, PWR_IDLE_PENDING, "maint_done_next_doze");
                        }
                    }
                }
            }
        } else {
            transition_state(ctx, PWR_ACTIVE, "profile_active");
        }
    }

    /* Evaluate ACTIVE low-activity slow tick (non-AUTO_DOZE / non-PERFORMANCE).
     * Runs after thermal / bench / wakelock transitions so the exit conditions
     * reflect this tick's latest readings. */
    eval_active_idle_slow(ctx, now);

    /* Evaluate idle frequency cap (ACTIVE low-util ceiling clamp). */
    (void)powerd_idle_freq_cap_eval(ctx, now);

    /* Execute normal deadline-triggered JobScheduler coalescing batches */
    if (ctx->state != PWR_DEEP_DOZE) {
        (void)powerd_run_job_batch(ctx, JOB_TICK_NORMAL, NULL, 0U);
    }

    /* Update onboard GPIO0_A0 LED visual heartbeat according to current power state */
    powerd_update_led(ctx);
}

int powerd_execute_deep_sleep(struct lpos_powerd_ctx *ctx, uint32_t arm_sec,
                              int allow_no_m0, char *resp, size_t resp_cap)
{
    return execute_deep_sleep_internal(ctx, arm_sec, 0, allow_no_m0, resp, resp_cap);
}

static int powerd_disarm_m0_verified(struct lpos_powerd_ctx *ctx, int max_attempts)
{
    int attempt;
    if (!ctx || max_attempts <= 0) {
        return 0;
    }
    for (attempt = 0; attempt < max_attempts; attempt++) {
        uint32_t rem_ack = 0xFFFFFFFFU;
        int arm_rc = lpos_m0_arm(&ctx->m0, 0U, &rem_ack, NULL);
        int ping_rc = m0_bridge_refresh(ctx);
        if (arm_rc == 0 && rem_ack == 0U && ping_rc == 0 &&
            ctx->m0_last_ping.armed_s == 0U) {
            return 1;
        }
    }
    return 0;
}

static int execute_deep_sleep_internal(struct lpos_powerd_ctx *ctx, uint32_t arm_sec,
                                       int auto_doze_mode, int allow_no_m0,
                                       char *resp, size_t resp_cap)
{
    uint32_t wl_cnt = wakelock_active_count(ctx);
    uint32_t ticks_before = 0U, ticks_after = 0U;
    uint32_t ms_before = 0U, ms_after = 0U;
    uint32_t tirq_before = 0U, tirq_after = 0U;
    uint32_t pulses_before = 0U, pulses_after = 0U;
    uint32_t armed_ack = 0U;
    uint32_t arm_ticks_ack = 0U;
    uint32_t pre_drained = 0U, drained = 0U;
    uint32_t susp_ok = 0U, susp_fail = 0U;
    uint64_t boot_before, boot_after, dur_ms;
    enum lpos_power_state prev_state = ctx->state;
    struct lpos_rec_sleep_cycle sc;
    int require_m0 = allow_no_m0 ? 0 : 1;
    int m0_arm_attempted = 0;
    int m0_armed_ok = 0;
    int m0_disarmed_ok = 1;
    int pre_drain_ok = 1;
    int post_drain_ok = 1;
    int sleep_rec_ok = 0;
    int data_commit_ok = 0;
    int susp_rc;
    int m0_clock_advanced = 0;
    uint32_t pulses_delta = 0U;
    uint32_t valid_samples = 0U, stale_samples = 0U;
    const char *wakeup_hint = "unknown";
    int overall_ok;

    if (ctx->bench_active) {
        snprintf(resp, resp_cap,
                 "{\"ok\":false,\"suspend_ok\":false,\"error\":\"BENCH_ACTIVE\","
                 "\"bench_mode\":\"%s\"}\n",
                 ctx->bench_mode);
        return -EBUSY;
    }

    if (wl_cnt > 0U) {
        snprintf(resp, resp_cap,
                 "{\"ok\":false,\"suspend_ok\":false,\"error\":\"WAKELOCK_HELD\",\"active_wakelocks\":%u}\n",
                 (unsigned int)wl_cnt);
        return -EBUSY;
    }

    if (arm_sec == 0U) {
        arm_sec = ctx->cfg.m0_arm_sleep_s;
    }

    /* Unified pre-sleep M0 verification & arming for BOTH manual and auto modes */
    if (require_m0) {
        int pre_drain_rc;
        int arm_rc;

        if (m0_bridge_refresh(ctx) != 0) {
            if (auto_doze_mode) {
                ctx->doze_blocked_cnt++;
                powerd_log_event(ctx, 412U, "DOZE_SKIP", "m0_offline_abort_sleep");
                if (!ctx->thermal_throttled) {
                    transition_state(ctx, PWR_ECO, "m0_offline");
                }
            }
            snprintf(resp, resp_cap,
                     "{\"ok\":false,\"suspend_ok\":false,\"require_m0\":true,"
                     "\"m0_armed_ok\":false,\"m0_disarmed_ok\":false,\"error\":\"M0_OFFLINE\"}\n");
            return -ENODEV;
        }

        pre_drain_rc = m0_bridge_drain_batch(ctx, &pre_drained);
        pre_drain_ok = (pre_drain_rc == 0) ? 1 : 0;

        if (m0_bridge_refresh(ctx) != 0) {
            if (auto_doze_mode) {
                ctx->doze_blocked_cnt++;
                powerd_log_event(ctx, 412U, "DOZE_SKIP", "m0_baseline_failed");
                if (!ctx->thermal_throttled) {
                    transition_state(ctx, PWR_ECO, "m0_baseline_failed");
                }
            }
            snprintf(resp, resp_cap,
                     "{\"ok\":false,\"suspend_ok\":false,\"require_m0\":true,"
                     "\"m0_armed_ok\":false,\"m0_disarmed_ok\":false,"
                     "\"pre_drain_ok\":%s,\"error\":\"M0_BASELINE_FAILED\"}\n",
                     pre_drain_ok ? "true" : "false");
            return -EIO;
        }
        ticks_before  = ctx->m0_last_ping.ticks_s;
        ms_before     = ctx->m0_last_ping.ms_ticks;
        tirq_before   = ctx->m0_last_ping.timer_irqs;
        pulses_before = ctx->m0_last_ping.wake_pulses;

        /* Re-verify AUTO_DOZE job deadline margin right after pre-sleep drain & PING */
        if (auto_doze_mode) {
            int64_t rem_ms = 0;
            int has_job = job_sched_next_deadline_ms(&ctx->jobs, lpos_boot_ms(), &rem_ms);
            uint32_t fit_arm_s = powerd_calc_doze_arm_s(arm_sec, has_job, rem_ms);
            if (fit_arm_s == 0U) {
                (void)powerd_run_job_batch(ctx, JOB_TICK_NORMAL, NULL, 0U);
                snprintf(resp, resp_cap,
                         "{\"ok\":false,\"suspend_ok\":false,\"require_m0\":true,"
                         "\"m0_armed_ok\":false,\"pre_drain_ok\":%s,"
                         "\"error\":\"JOB_DEADLINE_IMMINENT\",\"rem_ms\":%lld}\n",
                         pre_drain_ok ? "true" : "false", (long long)rem_ms);
                return -EAGAIN;
            }
            arm_sec = fit_arm_s;
        }

        m0_arm_attempted = 1;
        arm_rc = lpos_m0_arm(&ctx->m0, arm_sec, &armed_ack, &arm_ticks_ack);
        if (arm_rc != 0 || armed_ack != arm_sec) {
            /* M0 might have executed ARM before reply timed out -> ALWAYS disarm & verify! */
            m0_disarmed_ok = powerd_disarm_m0_verified(ctx, 3);
            if (auto_doze_mode) {
                ctx->doze_blocked_cnt++;
                powerd_log_event(ctx, 412U, "DOZE_SKIP", "m0_arm_failed_abort_sleep");
                if (!ctx->thermal_throttled) {
                    transition_state(ctx, PWR_ECO, "m0_arm_failed");
                }
            }
            snprintf(resp, resp_cap,
                     "{\"ok\":false,\"suspend_ok\":false,\"require_m0\":true,"
                     "\"m0_armed_ok\":false,\"m0_disarmed_ok\":%s,\"m0_armed_s\":%u,\"requested_s\":%u,"
                     "\"pre_drain_ok\":%s,\"error\":\"M0_ARM_FAILED\"}\n",
                     m0_disarmed_ok ? "true" : "false",
                     (unsigned int)armed_ack, (unsigned int)arm_sec,
                     pre_drain_ok ? "true" : "false");
            return -EIO;
        }
        m0_armed_ok = 1;
        m0_disarmed_ok = 0;
    } else if (ctx->m0.fd >= 0 || ctx->m0_online) {
        /* External-wakeup mode (FORCE_EXT): MUST confirm M0 is disarmed (armed_s == 0)! */
        (void)m0_bridge_drain_batch(ctx, &pre_drained);
        m0_disarmed_ok = powerd_disarm_m0_verified(ctx, 3);
        if (!m0_disarmed_ok) {
            snprintf(resp, resp_cap,
                     "{\"ok\":false,\"suspend_ok\":false,\"require_m0\":false,"
                     "\"m0_armed_ok\":false,\"m0_disarmed_ok\":false,"
                     "\"m0_armed_s\":%u,\"error\":\"M0_DISARM_FAILED\"}\n",
                     (unsigned int)ctx->m0_last_ping.armed_s);
            return -EIO;
        }
        ticks_before  = ctx->m0_last_ping.ticks_s;
        ms_before     = ctx->m0_last_ping.ms_ticks;
        tirq_before   = ctx->m0_last_ping.timer_irqs;
        pulses_before = ctx->m0_last_ping.wake_pulses;
    }

    transition_state(ctx, PWR_DEEP_DOZE, auto_doze_mode ? "auto_doze_mem" : "enter_mem_suspend");
    /* Force LED completely OFF before entering ARMOFF_DDRPD so deep sleep is visually dark */
    (void)lpos_hal_led_set(0);
    boot_before = lpos_boot_ms();

    /* Enter real hardware OP-TEE ARMOFF_DDRPD suspend */
    susp_rc = lpos_hal_enter_mem_suspend();

    /* Turn LED back ON immediately upon hardware wakeup */
    (void)lpos_hal_led_set(1);
    boot_after = lpos_boot_ms();
    dur_ms = (boot_after >= boot_before) ? (boot_after - boot_before) : 0ULL;

    /* Post-wake STRICT M0 survival verification, explicit disarm & readback, and reliable BATCH/ACK.
     * Even if the first PING fails, retry once and always disarm if ARM was attempted! */
    {
        int ping_ok = (m0_bridge_refresh(ctx) == 0);
        if (!ping_ok && (m0_arm_attempted || ctx->m0.fd >= 0)) {
            ping_ok = (m0_bridge_refresh(ctx) == 0);
        }
        if (m0_arm_attempted || ctx->m0_last_ping.armed_s > 0U) {
            m0_disarmed_ok = powerd_disarm_m0_verified(ctx, 3);
        }
        if (ping_ok || ctx->m0_online) {
            int post_drain_rc;
            ticks_after  = ctx->m0_last_ping.ticks_s;
            ms_after     = ctx->m0_last_ping.ms_ticks;
            tirq_after   = ctx->m0_last_ping.timer_irqs;
            pulses_after = ctx->m0_last_ping.wake_pulses;
            pulses_delta = (pulses_after >= pulses_before) ? (pulses_after - pulses_before) : 0U;
            m0_clock_advanced = (ms_after > ms_before + 500U) ? 1 : 0;

            post_drain_rc = m0_bridge_drain_batch(ctx, &drained);
            post_drain_ok = (post_drain_rc == 0) ? 1 : 0;
            valid_samples = ctx->m0_dedup.last_valid_temp_samples;
            stale_samples = ctx->m0_dedup.last_stale_samples;
            (void)m0_bridge_sync_stats(ctx);
        } else {
            post_drain_ok = 0;
        }
    }

    if (susp_rc != 0) {
        wakeup_hint = "suspend_failed";
    } else if (!require_m0) {
        wakeup_hint = (dur_ms >= 14800ULL) ? "pmu_timeout_or_late" : "external_wakeup";
    } else if (pulses_delta >= 1U && m0_clock_advanced && dur_ms < 14800ULL) {
        wakeup_hint = "m0_gpio0_b7";
    } else if (pulses_delta == 0U && dur_ms < (uint64_t)arm_sec * 1000ULL) {
        wakeup_hint = "early_external";
    } else if (dur_ms >= 14800ULL) {
        wakeup_hint = "pmu_timeout_or_late";
    }

    (void)lpos_hal_read_suspend_stats(&susp_ok, &susp_fail);
    ctx->sleep_cycles++;
    ctx->last_activity_ms = lpos_mono_ms();

    memset(&sc, 0, sizeof(sc));
    sc.seq                = ctx->sleep_cycles;
    sc.duration_ms        = (uint32_t)dur_ms;
    sc.m0_ticks_before    = ticks_before;
    sc.m0_ticks_after     = ticks_after;
    sc.m0_samples_drained = drained;
    sc.suspend_success    = susp_ok;
    sc.suspend_fail       = susp_fail;
    sc.result             = susp_rc;
    sleep_rec_ok = (lpos_tsdb_append(&ctx->tsdb, TSDB_REC_SLEEP_CYCLE, boot_after,
                                     &sc, (uint32_t)sizeof(sc), 1) == 0) ? 1 : 0;
    data_commit_ok = (pre_drain_ok && post_drain_ok && sleep_rec_ok) ? 1 : 0;

    /* Re-evaluate thermal protection BEFORE selecting post-wake state so thermal ceiling is NEVER relaxed! */
    (void)lpos_hal_read_snapshot(&ctx->last_sys);
    (void)thermal_gov_eval(ctx, ctx->last_sys.temp_mc, ctx->last_sys.temp_valid);

    if (ctx->thermal_throttled) {
        transition_state(ctx, PWR_THERMAL_THROTTLE, "resume_thermal_throttled");
    } else if (auto_doze_mode) {
        uint32_t max_s = (ctx->cfg.doze_max_sleep_s >= 4U && ctx->cfg.doze_max_sleep_s <= 14U)
                         ? ctx->cfg.doze_max_sleep_s : 14U;
        uint32_t min_s = (ctx->cfg.doze_min_sleep_s >= 4U && ctx->cfg.doze_min_sleep_s <= max_s)
                         ? ctx->cfg.doze_min_sleep_s : 6U;
        ctx->doze_auto_cycles++;
        ctx->doze_last_sleep_ms = (uint32_t)dur_ms;
        if (susp_rc != 0 || dur_ms < 2000ULL) {
            ctx->doze_short_wakes++;
        } else {
            ctx->doze_short_wakes = 0U;
            ctx->doze_next_sleep_s = lpos_doze_next_backoff_s(arm_sec, min_s, max_s);
        }
        transition_state(ctx, PWR_MAINTENANCE, "auto_doze_maintenance");
        /* Run all flex-eligible / overdue background jobs in one coalesced burst during maintenance */
        (void)powerd_run_job_batch(ctx, JOB_TICK_MAINT, NULL, 0U);
    } else {
        transition_state(ctx, (prev_state == PWR_ECO) ? PWR_ECO : PWR_ACTIVE, "resume_from_mem");
    }
    notify_telemetryd_refresh(ctx);

    overall_ok = (susp_rc == 0) && m0_disarmed_ok &&
                 (!require_m0 || (m0_armed_ok && ctx->m0_online)) &&
                 sleep_rec_ok && post_drain_ok;

    /* Deep-sleep failure accounting for the pre-sleep / fallback audit. */
    if (!overall_ok) {
        uint32_t extra;
        uint32_t backoff_s;
        uint32_t i;
        int was_breaker;
        uint64_t now_b = lpos_mono_ms();

        ctx->sleep_fail_cnt++;
        snprintf(ctx->last_sleep_fail, sizeof(ctx->last_sleep_fail),
                 "rc=%d hint=%s susp_rc=%d", 1, wakeup_hint, susp_rc);

        /* Failure breaker: once consecutive failures reach the configured
         * threshold, stop attempting AUTO_DOZE deep sleep for an exponential
         * backoff window (30s -> 60s -> 120s -> 240s, capped at 300s). The
         * breaker only blocks automatic deep sleep; a manual SLEEP command still
         * goes through. */
        if (ctx->doze_fail_breaker > 0U &&
            ctx->sleep_fail_cnt >= ctx->doze_fail_breaker) {
            was_breaker = breaker_active_now(ctx, now_b);
            extra = ctx->sleep_fail_cnt - ctx->doze_fail_breaker;
            backoff_s = 30U;
            for (i = 0U; i < extra; i++) {
                backoff_s <<= 1;
                if (backoff_s >= 300U) {
                    backoff_s = 300U;
                    break;
                }
            }
            if (backoff_s > 300U) {
                backoff_s = 300U;
            }
            ctx->doze_breaker_until_ms  = now_b + (uint64_t)backoff_s * 1000ULL;
            ctx->doze_breaker_backoff_s = backoff_s;
            if (!was_breaker) {
                powerd_log_event(ctx, 420U, "DOZE_BREAKER", "consecutive_sleep_failures");
                LPOS_WARN("deep-sleep failure breaker engaged: backoff %us",
                          (unsigned int)backoff_s);
            } else {
                LPOS_WARN("deep-sleep failure breaker extended: backoff %us",
                          (unsigned int)backoff_s);
            }
        }
    } else {
        int was_breaker = breaker_active_now(ctx, lpos_mono_ms());
        /* One successful cycle clears the consecutive-failure counter and the
         * backoff window. */
        ctx->sleep_fail_cnt = 0U;
        ctx->last_sleep_fail[0] = '\0';
        if (was_breaker) {
            powerd_log_event(ctx, 421U, "DOZE_BREAKER", "cleared after successful sleep");
            LPOS_INFO("deep-sleep failure breaker cleared");
        }
        ctx->doze_breaker_until_ms   = 0ULL;
        ctx->doze_breaker_backoff_s  = 0U;
    }

    snprintf(resp, resp_cap,
             "{\"ok\":%s,\"suspend_ok\":%s,\"result\":%d,\"cycle\":%u,\"duration_ms\":%llu,"
             "\"require_m0\":%s,\"m0_armed_ok\":%s,\"m0_armed_s\":%u,\"m0_disarmed_ok\":%s,"
             "\"sleep_record_persisted\":%s,\"data_commit_ok\":%s,"
             "\"m0_ticks_before\":%u,\"m0_ticks_after\":%u,\"m0_elapsed_ms\":%u,"
             "\"m0_clock_advanced\":%s,\"m0_survived\":%s,"
             "\"m0_timer_irqs_delta\":%u,\"m0_wake_pulses_delta\":%u,\"m0_pulse_fired\":%s,"
             "\"wakeup_hint\":\"%s\",\"pre_drain_ok\":%s,\"pre_drained\":%u,"
             "\"post_drain_ok\":%s,\"m0_samples_drained\":%u,"
             "\"m0_valid_temp_samples\":%u,\"m0_stale_samples\":%u,"
             "\"post_state\":\"%s\",\"suspend_success\":%u,\"suspend_fail\":%u,"
             "\"sleep_fail_cnt\":%u,\"last_sleep_fail\":\"%s\"}\n",
             overall_ok ? "true" : "false",
             (susp_rc == 0) ? "true" : "false",
             susp_rc,
             (unsigned int)ctx->sleep_cycles,
             (unsigned long long)dur_ms,
             require_m0 ? "true" : "false",
             m0_armed_ok ? "true" : "false",
             (unsigned int)armed_ack,
             m0_disarmed_ok ? "true" : "false",
             sleep_rec_ok ? "true" : "false",
             data_commit_ok ? "true" : "false",
             (unsigned int)ticks_before,
             (unsigned int)ticks_after,
             (unsigned int)((ms_after >= ms_before) ? (ms_after - ms_before) : 0U),
             m0_clock_advanced ? "true" : "false",
             (ctx->m0_online && m0_clock_advanced) ? "true" : "false",
             (unsigned int)((tirq_after >= tirq_before) ? (tirq_after - tirq_before) : 0U),
             (unsigned int)pulses_delta,
             (pulses_delta >= 1U) ? "true" : "false",
             wakeup_hint,
             pre_drain_ok ? "true" : "false",
             (unsigned int)pre_drained,
             post_drain_ok ? "true" : "false",
             (unsigned int)drained,
             (unsigned int)valid_samples,
             (unsigned int)stale_samples,
             powerd_state_name(ctx->state),
             (unsigned int)susp_ok,
             (unsigned int)susp_fail,
             (unsigned int)ctx->sleep_fail_cnt,
             ctx->last_sleep_fail);
    return overall_ok ? 0 : (susp_rc != 0 ? susp_rc : -EIO);
}

size_t powerd_format_doze_json(const struct lpos_powerd_ctx *ctx, char *buf, size_t cap)
{
    uint64_t now = lpos_mono_ms();
    uint64_t st_elapsed = (now >= ctx->state_enter_ms) ? (now - ctx->state_enter_ms) : 0ULL;
    uint64_t idle_ms    = (now >= ctx->last_activity_ms) ? (now - ctx->last_activity_ms) : 0ULL;
    int n = snprintf(buf, cap,
        "{\"ok\":true,\"profile\":\"%s\",\"state\":\"%s\","
        "\"eco_idle_ms\":%u,\"doze_idle_ms\":%u,\"doze_maint_ms\":%u,"
        "\"doze_min_sleep_s\":%u,\"doze_max_sleep_s\":%u,"
        "\"next_sleep_s\":%u,\"auto_cycles\":%u,\"short_wakes\":%u,"
        "\"blocked_cnt\":%u,\"last_sleep_ms\":%u,"
        "\"state_elapsed_ms\":%llu,\"idle_ms\":%llu,\"m0_online\":%s}\n",
        powerd_profile_name(ctx->profile),
        powerd_state_name(ctx->state),
        (unsigned int)ctx->cfg.eco_idle_ms,
        (unsigned int)ctx->cfg.doze_idle_ms,
        (unsigned int)ctx->cfg.doze_maint_ms,
        (unsigned int)ctx->cfg.doze_min_sleep_s,
        (unsigned int)ctx->cfg.doze_max_sleep_s,
        (unsigned int)ctx->doze_next_sleep_s,
        (unsigned int)ctx->doze_auto_cycles,
        (unsigned int)ctx->doze_short_wakes,
        (unsigned int)ctx->doze_blocked_cnt,
        (unsigned int)ctx->doze_last_sleep_ms,
        (unsigned long long)st_elapsed,
        (unsigned long long)idle_ms,
        ctx->m0_online ? "true" : "false");
    return (n > 0 && (size_t)n < cap) ? (size_t)n : (cap - 1U);
}

size_t powerd_format_status_json(const struct lpos_powerd_ctx *ctx, char *buf, size_t cap)
{
    char wl_json[1024];
    char jobs_json[512];
    char wakeup_json[256];
    int32_t eff_temp = (ctx->sim_temp_mc > 0) ? ctx->sim_temp_mc : ctx->last_sys.temp_mc;
    uint64_t now = lpos_mono_ms();
    uint64_t st_elapsed = (now >= ctx->state_enter_ms) ? (now - ctx->state_enter_ms) : 0ULL;
    uint32_t pm_base = 145U, pm_core = 65U;
    uint32_t poll_ms = powerd_effective_period_ms(ctx);
    uint32_t breaker_remain_ms = breaker_active_now(ctx, now)
                                  ? (uint32_t)(ctx->doze_breaker_until_ms - now) : 0U;
    uint32_t idle_s = (now >= ctx->last_activity_ms)
                      ? (uint32_t)((now - ctx->last_activity_ms) / 1000U) : 0U;
    uint32_t idle_cap_khz_out = ctx->idle_freq_cap_active
                                ? ctx->idle_freq_cap_khz_eff : ctx->idle_freq_cap_cfg_khz;
    int n;

    wakelock_format_json_array(ctx, wl_json, sizeof(wl_json));
    job_sched_format_stats_json(&ctx->jobs, jobs_json, sizeof(jobs_json));
    lpos_hal_get_power_model(&pm_base, &pm_core);
    (void)idle_poll_format_json(&ctx->poll, wakeup_json, sizeof(wakeup_json));

    n = snprintf(buf, cap,
        "{"
        "\"version\":\"%s\","
        "\"boot_ms\":%llu,"
        "\"state\":\"%s\","
        "\"state_id\":%d,"
        "\"profile\":\"%s\","
        "\"profile_id\":%d,"
        "\"custom_gov\":\"%s\","
        "\"bench_active\":%s,"
        "\"bench_mode\":\"%s\","
        "\"state_transitions\":%u,"
        "\"sleep_cycles\":%u,"
        "\"wakelock_reclaims\":%u,"
        "\"thermal_trips\":%u,"
        "\"thermal_throttled\":%s,"
        "\"thermal_warm\":%s,"
        "\"thermal_high_mc\":%d,"
        "\"thermal_recover_mc\":%d,"
        "\"sim_temp_mc\":%d,"
        "\"effective_temp_mc\":%d,"
        "\"wakelock_leak_ms\":%u,"
        "\"power_cap_max_khz\":%u,"
        "\"idle_freq_cap_active\":%s,"
        "\"idle_freq_cap_khz\":%u,"
        "\"idle_freq_s\":%u,"
        "\"poll_period_ms\":%u,"
        "\"active_idle_slow\":%s,"
        "\"sleep_fail_cnt\":%u,"
        "\"last_sleep_fail\":\"%s\","
        "\"breaker_active\":%s,"
        "\"breaker_remain_ms\":%u,"
        "\"doze_fail_breaker\":%u,"
        "\"breaker_backoff_s\":%u,"
        "\"wakeup\":%s,"
        "\"active_wakelocks\":%u,"
        "\"wakelocks\":%s,"
        "\"power_model\":{\"base_mw\":%u,\"core_mw\":%u},"
        "\"doze\":{"
            "\"eco_idle_ms\":%u,"
            "\"doze_idle_ms\":%u,"
            "\"doze_maint_ms\":%u,"
            "\"next_sleep_s\":%u,"
            "\"auto_cycles\":%u,"
            "\"short_wakes\":%u,"
            "\"blocked_cnt\":%u,"
            "\"last_sleep_ms\":%u,"
            "\"idle_windows\":%u,"
            "\"state_elapsed_ms\":%llu"
        "},"
        "\"jobs\":%s,"
        "\"m0\":{"
            "\"online\":%s,"
            "\"ticks_s\":%u,"
            "\"ms_ticks\":%u,"
            "\"temp_mc\":%d,"
            "\"temp_raw\":%u,"
            "\"armed_s\":%u,"
            "\"wake_pulses\":%u,"
            "\"ring_count\":%u,"
            "\"flags\":%u,"
            "\"rtt_us\":%u,"
            "\"timer_irqs\":%u,"
            "\"wfi_loops\":%u,"
            "\"rx_frames\":%u,"
            "\"tx_frames\":%u,"
            "\"crc_errors\":%u,"
            "\"alert_count\":%u,"
            "\"sample_period_s\":%u,"
            "\"temp_hi_mc\":%d,"
            "\"total_drained\":%u,"
            "\"rx_samples\":%u,"
            "\"persisted_samples\":%u,"
            "\"acked_samples\":%u,"
            "\"dedup_skipped\":%u,"
            "\"ring_overwrites\":%u,"
            "\"boot_id\":%u,"
            "\"host_crc_fail\":%u,"
            "\"host_timeouts\":%u"
        "}"
        "}\n",
        LPOS_VERSION_STR,
        (unsigned long long)lpos_boot_ms(),
        powerd_state_name(ctx->state),
        (int)ctx->state,
        powerd_profile_name(ctx->profile),
        (int)ctx->profile,
        ctx->custom_gov,
        ctx->bench_active ? "true" : "false",
        ctx->bench_mode,
        (unsigned int)ctx->state_transitions,
        (unsigned int)ctx->sleep_cycles,
        (unsigned int)ctx->wakelock_reclaims,
        (unsigned int)ctx->thermal_trips,
        ctx->thermal_throttled ? "true" : "false",
        ctx->thermal_warm ? "true" : "false",
        (int)ctx->cfg.thermal_high_mc,
        (int)ctx->cfg.thermal_recover_mc,
        (int)ctx->sim_temp_mc,
        (int)eff_temp,
        (unsigned int)ctx->cfg.wakelock_leak_ms,
        (unsigned int)ctx->power_cap_max_khz,
        ctx->idle_freq_cap_active ? "true" : "false",
        idle_cap_khz_out,
        idle_s,
        poll_ms,
        ctx->active_idle_slow ? "true" : "false",
        (unsigned int)ctx->sleep_fail_cnt,
        ctx->last_sleep_fail,
        breaker_active_now(ctx, now) ? "true" : "false",
        breaker_remain_ms,
        (unsigned int)ctx->doze_fail_breaker,
        (unsigned int)ctx->doze_breaker_backoff_s,
        wakeup_json,
        (unsigned int)wakelock_active_count(ctx),
        wl_json,
        (unsigned int)pm_base,
        (unsigned int)pm_core,
        (unsigned int)ctx->cfg.eco_idle_ms,
        (unsigned int)ctx->cfg.doze_idle_ms,
        (unsigned int)ctx->cfg.doze_maint_ms,
        (unsigned int)ctx->doze_next_sleep_s,
        (unsigned int)ctx->doze_auto_cycles,
        (unsigned int)ctx->doze_short_wakes,
        (unsigned int)ctx->doze_blocked_cnt,
        (unsigned int)ctx->doze_last_sleep_ms,
        (unsigned int)ctx->idle_hist.count,
        (unsigned long long)st_elapsed,
        jobs_json,
        ctx->m0_online ? "true" : "false",
        (unsigned int)ctx->m0_last_ping.ticks_s,
        (unsigned int)ctx->m0_last_ping.ms_ticks,
        (int)ctx->m0_last_ping.temp_mc,
        (unsigned int)ctx->m0_last_ping.temp_raw,
        (unsigned int)ctx->m0_last_ping.armed_s,
        (unsigned int)ctx->m0_last_ping.wake_pulses,
        (unsigned int)ctx->m0_last_ping.ring_count,
        (unsigned int)ctx->m0_last_ping.flags,
        (unsigned int)ctx->m0_last_ping.rtt_us,
        (unsigned int)ctx->m0_last_ping.timer_irqs,
        (unsigned int)ctx->m0_last_stats.wfi_loops,
        (unsigned int)ctx->m0_last_stats.rx_frames,
        (unsigned int)ctx->m0_last_stats.tx_frames,
        (unsigned int)ctx->m0_last_stats.crc_errors,
        (unsigned int)ctx->m0_last_stats.alert_count,
        (unsigned int)ctx->m0_last_stats.sample_period_s,
        (int)ctx->m0_last_stats.temp_hi_mc,
        (unsigned int)ctx->m0_total_drained,
        (unsigned int)ctx->m0_dedup.rx_samples,
        (unsigned int)ctx->m0_dedup.persisted_samples,
        (unsigned int)ctx->m0_dedup.acked_samples,
        (unsigned int)ctx->m0_dedup.dedup_skipped,
        (unsigned int)ctx->m0_dedup.ring_overwrites,
        (unsigned int)ctx->m0_dedup.last_boot_id,
        (unsigned int)ctx->m0.crc_fail,
        (unsigned int)ctx->m0.timeouts);
    return (n > 0 && (size_t)n < cap) ? (size_t)n : (cap - 1U);
}
