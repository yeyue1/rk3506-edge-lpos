/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — lpos_telemetryd
 * High-frequency epoll telemetry aggregator, WAL TSDB writer, and JSON query server.
 */
#include "lpos_core.h"
#include "lpos_hal.h"
#include "lpos_tsdb.h"
#include "batterystats.h"
#include "wakeup_diag.h"
#include "blackbox.h"
#include "telemetry_conf.h"
#include "kernel_evidence.h"
#include "power_guard.h"
#include "cadence.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define TELEM_RING_CAP   (300U)
#define EV_CACHE_CAP     (64U)
#define M0_CACHE_CAP     (64U)
#define SLEEP_CACHE_CAP  (32U)

struct telem_point {
    uint64_t                 boot_ms;
    struct lpos_rec_telemetry rec;
};

struct ev_cache_item {
    uint64_t             boot_ms;
    struct lpos_rec_event ev;
};

struct m0_cache_item {
    uint64_t                 boot_ms;
    struct lpos_rec_m0_sample sample;
    uint32_t                 boot_id;
    uint32_t                 sample_seq;
};

struct sleep_cache_item {
    uint64_t                   boot_ms;
    struct lpos_rec_sleep_cycle cycle;
};

struct telem_ctx {
    struct lpos_config         cfg;
    struct telem_opts          opts;
    struct lpos_tsdb           tsdb;
    struct lpos_sys_snapshot   last_sys;
    struct lpos_sched_snapshot last_sched;
    struct lpos_batterystats   bs;
    struct lpos_wakeup_diag    wdiag;
    struct lpos_blackbox       bb;
    struct lpos_evidence       evidence;
    struct lpos_power_guard    guard;
    struct lpos_cpufreq_op     em_ops[LPOS_MAX_EM_STATES];
    size_t                     em_op_n;
    char                       baseline_path[160];
    uint32_t                   prev_wl_reclaims;
    uint32_t                   prev_thermal_trips;
    uint32_t                   prev_susp_fail;
    char                       last_power_json[4096];
    struct telem_point         ring[TELEM_RING_CAP];
    size_t                     ring_head;
    size_t                     ring_count;
    /* O(delta) incremental WAL cache rings for EVENTS / M0_SAMPLES / SLEEP_CYCLES */
    uint32_t                   wal_cursor_seg;
    uint64_t                   wal_cursor_off;
    uint32_t                   wal_cursor_gen;
    uint32_t                   wal_write_err_logged;
    uint32_t                   wal_read_err_logged;
    struct ev_cache_item       ev_ring[EV_CACHE_CAP];
    size_t                     ev_head;
    size_t                     ev_count;
    struct m0_cache_item       m0_ring[M0_CACHE_CAP];
    size_t                     m0_head;
    size_t                     m0_count;
    struct sleep_cache_item    slp_ring[SLEEP_CACHE_CAP];
    size_t                     slp_head;
    size_t                     slp_count;
    /* Adaptive sampling interval (1s active -> idle_interval_ms in ECO/IDLE_PENDING) */
    int                        timer_fd;
    uint32_t                   cur_interval_ms;
    uint32_t                   sample_seq;
    int                        running;
    /* WAL write coalescing accounting */
    uint32_t                   wal_pending;
    uint32_t                   wal_syncs;
    uint64_t                   last_sync_ms;
    /* Idle dwell / reduced scan accounting */
    uint32_t                   idle_dwell_ticks;
    struct telem_cadence       cad;
    int                        active_idle_slow;  /* powerd STATUS_JSON flag this tick */
    int                        bench_active;      /* powerd bench lease this tick */
    uint64_t                   last_evidence_ms;
    uint64_t                   last_sched_ms;
    uint32_t                   bs_skipped_idle;
    uint32_t                   sched_skipped_idle;
};

static void json_find_str(const char *json, const char *key, char *out, size_t cap)
{
    const char *p = strstr(json, key);
    size_t i = 0U;

    out[0] = '\0';
    if (!p) {
        return;
    }
    p += strlen(key);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    if (*p != '"') {
        return;
    }
    p++;
    while (*p && *p != '"' && i + 1U < cap) {
        out[i++] = *p++;
    }
    out[i] = '\0';
}

static int json_find_int(const char *json, const char *key, int32_t *out)
{
    const char *p = strstr(json, key);
    if (!p) {
        return -1;
    }
    p += strlen(key);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    *out = (int32_t)strtol(p, NULL, 10);
    return 0;
}

static int json_find_bool(const char *json, const char *key)
{
    const char *p = strstr(json, key);
    if (!p) {
        return 0;
    }
    p += strlen(key);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    return (strncmp(p, "true", 4) == 0) ? 1 : 0;
}

static void ring_push(struct telem_ctx *ctx, uint64_t boot_ms,
                      const struct lpos_rec_telemetry *rec)
{
    ctx->ring[ctx->ring_head].boot_ms = boot_ms;
    ctx->ring[ctx->ring_head].rec     = *rec;
    ctx->ring_head = (ctx->ring_head + 1U) % TELEM_RING_CAP;
    if (ctx->ring_count < TELEM_RING_CAP) {
        ctx->ring_count++;
    }
}

static void wal_cache_visit_cb(const struct lpos_tsdb_record *rec, void *user_ctx)
{
    struct telem_ctx *ctx = (struct telem_ctx *)user_ctx;
    if (!ctx || !rec) {
        return;
    }
    if (rec->hdr.type == TSDB_REC_EVENT &&
        rec->hdr.payload_len == sizeof(struct lpos_rec_event)) {
        ctx->ev_ring[ctx->ev_head].boot_ms = rec->hdr.boot_ms;
        memcpy(&ctx->ev_ring[ctx->ev_head].ev, rec->payload, sizeof(struct lpos_rec_event));
        ctx->ev_head = (ctx->ev_head + 1U) % EV_CACHE_CAP;
        if (ctx->ev_count < EV_CACHE_CAP) {
            ctx->ev_count++;
        }
    } else if (rec->hdr.type == TSDB_REC_M0_SAMPLE &&
               rec->hdr.payload_len == sizeof(struct lpos_rec_m0_sample)) {
        ctx->m0_ring[ctx->m0_head].boot_ms    = rec->hdr.boot_ms;
        ctx->m0_ring[ctx->m0_head].boot_id    = 0U;
        ctx->m0_ring[ctx->m0_head].sample_seq = 0U;
        memcpy(&ctx->m0_ring[ctx->m0_head].sample, rec->payload, sizeof(struct lpos_rec_m0_sample));
        ctx->m0_head = (ctx->m0_head + 1U) % M0_CACHE_CAP;
        if (ctx->m0_count < M0_CACHE_CAP) {
            ctx->m0_count++;
        }
    } else if (rec->hdr.type == TSDB_REC_M0_SAMPLE_V2 &&
               rec->hdr.payload_len == sizeof(struct lpos_rec_m0_sample_v2)) {
        struct lpos_rec_m0_sample_v2 v2;
        memcpy(&v2, rec->payload, sizeof(v2));
        ctx->m0_ring[ctx->m0_head].boot_ms         = rec->hdr.boot_ms;
        ctx->m0_ring[ctx->m0_head].sample.tick_s   = v2.tick_s;
        ctx->m0_ring[ctx->m0_head].sample.temp_raw = v2.temp_raw;
        ctx->m0_ring[ctx->m0_head].sample.temp_mc  = v2.temp_mc;
        ctx->m0_ring[ctx->m0_head].sample.flags    = v2.flags;
        ctx->m0_ring[ctx->m0_head].boot_id         = v2.boot_id;
        ctx->m0_ring[ctx->m0_head].sample_seq      = v2.sample_seq;
        ctx->m0_head = (ctx->m0_head + 1U) % M0_CACHE_CAP;
        if (ctx->m0_count < M0_CACHE_CAP) {
            ctx->m0_count++;
        }
    } else if (rec->hdr.type == TSDB_REC_SLEEP_CYCLE &&
               rec->hdr.payload_len == sizeof(struct lpos_rec_sleep_cycle)) {
        ctx->slp_ring[ctx->slp_head].boot_ms = rec->hdr.boot_ms;
        memcpy(&ctx->slp_ring[ctx->slp_head].cycle, rec->payload, sizeof(struct lpos_rec_sleep_cycle));
        ctx->slp_head = (ctx->slp_head + 1U) % SLEEP_CACHE_CAP;
        if (ctx->slp_count < SLEEP_CACHE_CAP) {
            ctx->slp_count++;
        }
    }
}

static void sync_wal_cache(struct telem_ctx *ctx)
{
    const uint32_t mask = (1U << TSDB_REC_EVENT) |
                          (1U << TSDB_REC_M0_SAMPLE) |
                          (1U << TSDB_REC_M0_SAMPLE_V2) |
                          (1U << TSDB_REC_SLEEP_CYCLE);
    int rrc;

    if (ctx->tsdb.dir_generation != ctx->wal_cursor_gen) {
        LPOS_WARN("telemetryd detected WAL dir failover (gen %u -> %u), resetting cursor to %s",
                  (unsigned int)ctx->wal_cursor_gen,
                  (unsigned int)ctx->tsdb.dir_generation,
                  ctx->tsdb.active_dir);
        ctx->wal_cursor_seg = 0U;
        ctx->wal_cursor_off = 0ULL;
        ctx->wal_cursor_gen = ctx->tsdb.dir_generation;
    }
    rrc = lpos_tsdb_read_since(&ctx->tsdb,
                               &ctx->wal_cursor_seg,
                               &ctx->wal_cursor_off,
                               mask,
                               wal_cache_visit_cb,
                               ctx);
    if (ctx->tsdb.dir_generation != ctx->wal_cursor_gen) {
        ctx->wal_cursor_gen = ctx->tsdb.dir_generation;
    }
    if (rrc < 0) {
        if (ctx->wal_read_err_logged < 3U || (ctx->sample_seq % 30U) == 0U) {
            LPOS_WARN("telemetryd WAL incremental read failed (rc=%d, seg=%u, off=%llu); keeping cursor",
                      rrc, (unsigned int)ctx->wal_cursor_seg,
                      (unsigned long long)ctx->wal_cursor_off);
        }
        ctx->wal_read_err_logged++;
    } else {
        ctx->wal_read_err_logged = 0U;
    }
}

static int is_idle_power_state(uint8_t power_state)
{
    return power_state == 1U || power_state == 4U;
}

static void update_timer_cadence(struct telem_ctx *ctx, uint8_t power_state,
                                 uint32_t util_x10, uint32_t active_wl, int anomaly)
{
    uint32_t base_ms = (ctx->cfg.telemetry_interval_ms >= 250U) ? ctx->cfg.telemetry_interval_ms : 1000U;
    int active = ctx->bench_active || active_wl != 0U || anomaly ||
                 (util_x10 >= ctx->opts.guard_min_util_x10);

    /* Legacy ECO/IDLE_PENDING dwell metric, kept for the observer panel. */
    int dwell_idle = is_idle_power_state(power_state) &&
                     util_x10 < ctx->opts.guard_min_util_x10 &&
                     active_wl == 0U && !anomaly;
    if (dwell_idle) {
        ctx->idle_dwell_ticks++;
    } else {
        ctx->idle_dwell_ticks = 0U;
    }

    /* Powerd-driven slow tier: enter only after a sustained active_idle_slow
     * hint with no bench/job/wakelock/anomaly/high-util; exit immediately on
     * activity. The legacy dwell tier is retained for ECO/IDLE_PENDING. */
    uint32_t flag_slow_ms = telemetry_cadence_decide(&ctx->cad, base_ms,
                                                     ctx->opts.idle_sample_interval_ms,
                                                     ctx->opts.idle_enter_ticks,
                                                     (!active && ctx->active_idle_slow),
                                                     active);
    uint32_t dwell_slow_ms = (ctx->idle_dwell_ticks >= 2U)
                             ? ((base_ms < ctx->opts.idle_interval_ms) ? ctx->opts.idle_interval_ms : base_ms)
                             : base_ms;
    uint32_t target_ms = (flag_slow_ms >= dwell_slow_ms) ? flag_slow_ms : dwell_slow_ms;

    if (ctx->timer_fd < 0 || target_ms == ctx->cur_interval_ms) {
        return;
    }
    {
        struct itimerspec its;
        memset(&its, 0, sizeof(its));
        its.it_interval.tv_sec  = (time_t)(target_ms / 1000U);
        its.it_interval.tv_nsec = (long)((target_ms % 1000U) * 1000000U);
        its.it_value            = its.it_interval;
        if (timerfd_settime(ctx->timer_fd, 0, &its, NULL) == 0) {
            ctx->cur_interval_ms = target_ms;
            LPOS_INFO("telemetryd adaptive sampling interval -> %u ms (power_state=%u, idle_dwell=%u, slow=%d)",
                      (unsigned int)target_ms, (unsigned int)power_state,
                      (unsigned int)ctx->idle_dwell_ticks, ctx->cad.slow);
        }
    }
}

static void seed_ring_from_tsdb(struct telem_ctx *ctx)
{
    struct lpos_tsdb_record *recs;
    size_t n = 0U;
    size_t i;

    recs = (struct lpos_tsdb_record *)calloc(TELEM_RING_CAP, sizeof(*recs));
    if (!recs) {
        return;
    }
    if (lpos_tsdb_tail(&ctx->tsdb, TSDB_REC_TELEMETRY, recs, TELEM_RING_CAP, &n) == 0) {
        for (i = 0U; i < n; i++) {
            if (recs[i].hdr.payload_len == sizeof(struct lpos_rec_telemetry)) {
                struct lpos_rec_telemetry r;
                memcpy(&r, recs[i].payload, sizeof(r));
                ring_push(ctx, recs[i].hdr.boot_ms, &r);
            }
        }
        LPOS_INFO("seeded %u historical telemetry points from WAL TSDB", (unsigned int)n);
    }
    free(recs);

    /* One-time buffered seed of EVENTS / M0_SAMPLES / SLEEP_CYCLES cache rings */
    sync_wal_cache(ctx);
    LPOS_INFO("seeded incremental WAL caches: events=%u m0=%u sleeps=%u (cursor seg=%u off=%llu)",
              (unsigned int)ctx->ev_count, (unsigned int)ctx->m0_count,
              (unsigned int)ctx->slp_count, (unsigned int)ctx->wal_cursor_seg,
              (unsigned long long)ctx->wal_cursor_off);
}

static void sample_tick(struct telem_ctx *ctx)
{
    struct lpos_rec_telemetry rec;
    char pjson[4096];
    int32_t iv = 0;
    const char *m0p;
    unsigned int i;
    int guard_alerts;
    uint64_t now_ms;

    (void)lpos_hal_read_snapshot(&ctx->last_sys);

    /* Heavy sched debugfs snapshot (clk_summary / schedstat / EM / time_in_state)
     * is resampled on a divisor once the daemon has entered an idle dwell, to cut
     * debugfs traversal syscalls while sleeping. */
    now_ms = ctx->last_sys.mono_ms;
    if (ctx->last_sched_ms == 0U || ctx->idle_dwell_ticks == 0U ||
        now_ms - ctx->last_sched_ms >= ctx->opts.idle_interval_ms) {
        (void)lpos_hal_read_sched_snapshot(&ctx->last_sched);
        ctx->last_sched_ms = now_ms;
    } else {
        ctx->sched_skipped_idle++;
    }

    memset(&rec, 0, sizeof(rec));
    rec.cpu_freq_khz    = ctx->last_sys.cpu_freq_khz;
    rec.vdd_arm_uv      = ctx->last_sys.vdd_arm_uv;
    rec.temp_mc         = ctx->last_sys.temp_mc;
    rec.cpu_online_mask = ctx->last_sys.cpu_online_mask;
    rec.cpu_util_x10    = ctx->last_sys.cpu_util_x10;
    rec.irq_rate        = ctx->last_sys.irq_rate;
    rec.clk_enabled     = ctx->last_sys.clk_enabled;
    rec.power_mw_est    = ctx->last_sys.power_mw_est;
    for (i = 0U; i < 8U; i++) {
        rec.saradc_mv[i] = ctx->last_sys.saradc_mv[i];
    }

    pjson[0] = '\0';
    if (lpos_ipc_request(ctx->cfg.powerd_sock, "STATUS_JSON",
                         pjson, sizeof(pjson), 500) == 0 && pjson[0] == '{') {
        size_t plen = strlen(pjson);
        while (plen > 0U && (pjson[plen - 1U] == '\n' || pjson[plen - 1U] == '\r')) {
            pjson[--plen] = '\0';
        }
        snprintf(ctx->last_power_json, sizeof(ctx->last_power_json), "%s", pjson);

        if (json_find_int(pjson, "\"state_id\"", &iv) == 0) {
            rec.power_state = (uint8_t)iv;
        }
        if (json_find_int(pjson, "\"profile_id\"", &iv) == 0) {
            rec.profile = (uint8_t)iv;
        }
        if (json_find_int(pjson, "\"active_wakelocks\"", &iv) == 0) {
            rec.active_wakelocks = (uint8_t)iv;
        }
        ctx->active_idle_slow = json_find_bool(pjson, "\"active_idle_slow\"");
        ctx->bench_active     = json_find_bool(pjson, "\"bench_active\"");
        m0p = strstr(pjson, "\"m0\":");
        if (m0p) {
            rec.m0_online = (uint8_t)json_find_bool(m0p, "\"online\"");
            if (json_find_int(m0p, "\"temp_mc\"", &iv) == 0) {
                rec.m0_temp_mc = iv;
            }
            if (json_find_int(m0p, "\"ticks_s\"", &iv) == 0) {
                rec.m0_ticks_s = (uint32_t)iv;
            }
            if (json_find_int(m0p, "\"flags\"", &iv) == 0) {
                rec.m0_flags = (uint32_t)iv;
            }
        }
    } else {
        snprintf(ctx->last_power_json, sizeof(ctx->last_power_json),
                 "{\"state\":\"OFFLINE\",\"profile\":\"UNKNOWN\",\"m0\":{\"online\":false}}");
        ctx->active_idle_slow = 0;
        ctx->bench_active     = 0;
    }

    /* Kernel-level idle/suspend/frequency-residency evidence, resampled on its own
     * period; missing sources degrade gracefully to zero/available=false. */
    if (ctx->last_evidence_ms == 0U ||
        now_ms - ctx->last_evidence_ms >= ctx->opts.evidence_period_ms) {
        (void)kernel_evidence_sample(&ctx->evidence, now_ms);
        /* Per-OPP cpufreq residency from time_in_state; absent file -> empty panel. */
        ctx->em_op_n = 0U;
        (void)lpos_hal_read_cpufreq_residency(ctx->em_ops, LPOS_MAX_EM_STATES,
                                              &ctx->em_op_n);
        ctx->last_evidence_ms = now_ms;
    }

    guard_alerts = power_guard_eval(&ctx->guard, &ctx->last_sys, &ctx->evidence,
                                     (uint32_t)rec.active_wakelocks, &ctx->opts, now_ms);

    /* Persist the idle EWMA baseline periodically (not every tick) to bound wear. */
    if (ctx->guard.samples > 0U && (ctx->guard.samples % 60U) == 0U &&
        ctx->baseline_path[0] != '\0') {
        power_guard_save_baseline(&ctx->guard, ctx->baseline_path);
    }

    ring_push(ctx, ctx->last_sys.boot_ms, &rec);
    {
        int wrc = lpos_tsdb_append(&ctx->tsdb, TSDB_REC_TELEMETRY, ctx->last_sys.boot_ms,
                                   &rec, (uint32_t)sizeof(rec), 0);
        if (wrc != 0) {
            if (ctx->wal_write_err_logged < 3U || (ctx->sample_seq % 30U) == 0U) {
                LPOS_ERR("telemetry WAL append failed (rc=%d, active_dir=%s, fallback=%d)",
                         wrc, ctx->tsdb.active_dir, ctx->tsdb.using_fallback);
            }
            ctx->wal_write_err_logged++;
        } else {
            ctx->wal_write_err_logged = 0U;
            /* WAL write coalescing: defer fdatasync until the batch fills or the
             * sync window elapses; crash safety is bounded to one sync window. */
            ctx->wal_pending++;
            if (ctx->wal_pending >= ctx->opts.tsdb_batch_max_records ||
                ctx->last_sync_ms == 0U ||
                now_ms - ctx->last_sync_ms >= ctx->opts.tsdb_sync_period_ms) {
                (void)lpos_tsdb_sync(&ctx->tsdb);
                ctx->wal_pending = 0U;
                ctx->wal_syncs++;
                ctx->last_sync_ms = now_ms;
            }
        }
        if (ctx->tsdb.dir_generation != ctx->wal_cursor_gen) {
            ctx->wal_cursor_seg = 0U;
            ctx->wal_cursor_off = 0ULL;
            ctx->wal_cursor_gen = ctx->tsdb.dir_generation;
            sync_wal_cache(ctx);
        }
    }
    /* Sprint 2: BatteryStats per-PID energy attribution + Wakeup Storm diff + BlackBox flight recorder */
    {
        uint32_t base_mw = 145U, core_mw = 65U;
        uint32_t wl_reclaims = 0U, thermal_trips = 0U;
        struct lpos_wakeup_src wsrcs[LPOS_MAX_WAKEUP_SRCS];
        struct lpos_irq_line   irqs[LPOS_MAX_IRQ_LINES];
        size_t n_wsrcs = 0U, n_irqs = 0U;
        struct lpos_bb_frame bf;
        int storm_now = 0;
        int skip_bs;
        const char *freeze_reason = NULL;
        char freeze_detail[192];

        lpos_hal_get_power_model(&base_mw, &core_mw);
        (void)core_mw;

        if (json_find_int(ctx->last_power_json, "\"wakelock_reclaims\"", &iv) == 0 && iv >= 0) {
            wl_reclaims = (uint32_t)iv;
        }
        if (json_find_int(ctx->last_power_json, "\"thermal_trips\"", &iv) == 0 && iv >= 0) {
            thermal_trips = (uint32_t)iv;
        }

        (void)lpos_hal_read_wakeup_sources(wsrcs, LPOS_MAX_WAKEUP_SRCS, &n_wsrcs);
        (void)lpos_hal_read_irq_lines(irqs, LPOS_MAX_IRQ_LINES, &n_irqs);
        storm_now = wakeup_diag_update(&ctx->wdiag,
                                       wsrcs, n_wsrcs,
                                       irqs, n_irqs,
                                       ctx->last_sys.cpu_online_mask,
                                       ctx->last_sys.irq_rate,
                                       (uint32_t)rec.active_wakelocks,
                                       wl_reclaims,
                                       ctx->last_sys.suspend_fail,
                                       ctx->last_sys.mono_ms);

        /* /proc PID scan is the biggest stime driver; throttle it on the idle
         * divisor once the daemon is in an idle dwell. */
        skip_bs = is_idle_power_state(rec.power_state) &&
                  (ctx->sample_seq % ctx->opts.batterystats_idle_divisor != 0U);
        if (skip_bs) {
            ctx->bs_skipped_idle++;
        } else {
            batterystats_sample(&ctx->bs, ctx->last_sys.mono_ms,
                                ctx->last_sys.power_mw_est, base_mw,
                                ctx->last_power_json);
        }

        update_timer_cadence(ctx, rec.power_state, ctx->last_sys.cpu_util_x10,
                             (uint32_t)rec.active_wakelocks,
                             storm_now != 0 || guard_alerts > 0);

        memset(&bf, 0, sizeof(bf));
        bf.boot_ms           = ctx->last_sys.boot_ms;
        bf.cpu_freq_khz      = ctx->last_sys.cpu_freq_khz;
        bf.vdd_arm_uv        = ctx->last_sys.vdd_arm_uv;
        bf.temp_mc           = ctx->last_sys.temp_mc;
        bf.cpu_online_cnt    = ctx->last_sys.cpu_online_cnt;
        bf.cpu_util_x10      = ctx->last_sys.cpu_util_x10;
        bf.irq_rate          = ctx->last_sys.irq_rate;
        bf.power_mw_est      = ctx->last_sys.power_mw_est;
        bf.suspend_success   = ctx->last_sys.suspend_success;
        bf.suspend_fail      = ctx->last_sys.suspend_fail;
        bf.active_wakelocks  = (uint32_t)rec.active_wakelocks;
        bf.wakelock_reclaims = wl_reclaims;
        bf.thermal_trips     = thermal_trips;
        bf.m0_online         = (int)rec.m0_online;
        bf.m0_ticks_s        = rec.m0_ticks_s;
        bf.m0_temp_mc        = rec.m0_temp_mc;
        json_find_str(ctx->last_power_json, "\"state\"", bf.state, sizeof(bf.state));
        if (bf.state[0] == '\0') {
            snprintf(bf.state, sizeof(bf.state), "UNKNOWN");
        }
        bf.top_pid         = ctx->bs.top_pid;
        snprintf(bf.top_comm, sizeof(bf.top_comm), "%s", ctx->bs.top_comm);
        bf.top_cpu_pct_x10 = ctx->bs.top_cpu_pct_x10;
        bf.idle_frac_x1000 = ctx->evidence.idle_frac_x1000;
        bf.susp_fail_delta = ctx->evidence.susp_fail_delta;
        bf.top_freq_khz    = ctx->evidence.top_freq_khz;
        bf.power_ewma_mw   = (uint32_t)ctx->guard.power_ewma_mw;
        bf.softirq_rate_s  = ctx->evidence.softirq_rate_s;
        blackbox_push(&ctx->bb, &bf);

        freeze_detail[0] = '\0';
        if (ctx->sample_seq > 0U) {
            if (ctx->last_sys.suspend_fail > ctx->prev_susp_fail) {
                freeze_reason = "SUSPEND_FAIL";
                snprintf(freeze_detail, sizeof(freeze_detail),
                         "suspend_fail increased %u -> %u",
                         (unsigned int)ctx->prev_susp_fail,
                         (unsigned int)ctx->last_sys.suspend_fail);
            } else if (wl_reclaims > ctx->prev_wl_reclaims) {
                freeze_reason = "WAKELOCK_LEAK";
                snprintf(freeze_detail, sizeof(freeze_detail),
                         "wakelock leak breaker triggered (reclaims=%u)",
                         (unsigned int)wl_reclaims);
            } else if (thermal_trips > ctx->prev_thermal_trips) {
                freeze_reason = "THERMAL_TRIP";
                snprintf(freeze_detail, sizeof(freeze_detail),
                         "thermal throttle triggered (temp=%d mC, trips=%u)",
                         (int)ctx->last_sys.temp_mc, (unsigned int)thermal_trips);
            } else if (storm_now &&
                       (ctx->last_sys.mono_ms >= ctx->bb.last_auto_freeze_ms + 30000ULL)) {
                freeze_reason = "WAKEUP_STORM";
                snprintf(freeze_detail, sizeof(freeze_detail),
                         "wakeup/irq storm detected (irq_rate=%u/s, alerts=%u)",
                         (unsigned int)ctx->last_sys.irq_rate,
                         (unsigned int)ctx->wdiag.alert_cnt);
            }
            if (!freeze_reason && guard_alerts > 0 &&
                (now_ms >= ctx->bb.last_auto_freeze_ms + 30000ULL)) {
                freeze_reason = ctx->guard.alerts[0].type;
                snprintf(freeze_detail, sizeof(freeze_detail), "%s",
                         ctx->guard.alerts[0].summary_zh);
            }
        }
        ctx->prev_susp_fail     = ctx->last_sys.suspend_fail;
        ctx->prev_wl_reclaims   = wl_reclaims;
        ctx->prev_thermal_trips = thermal_trips;

        if (freeze_reason) {
            char top_json[1024];
            char fname[96];
            uint32_t seq_id = 0U;
            batterystats_format_compact_top(&ctx->bs, 5U, top_json, sizeof(top_json));
            if (blackbox_freeze(&ctx->bb, freeze_reason, freeze_detail,
                                top_json, &seq_id, fname, sizeof(fname)) == 0) {
                ctx->bb.last_auto_freeze_ms = ctx->last_sys.mono_ms;
                LPOS_WARN("BlackBox auto-froze #%u (%s): %s -> %s",
                          (unsigned int)seq_id, freeze_reason, freeze_detail, fname);
            }
        }
    }

    ctx->sample_seq++;
}

static void format_snapshot(struct telem_ctx *ctx, char *resp, size_t cap)
{
    struct lpos_tsdb_stats st;
    char dir_esc[200];
    char sched_json[2048];
    char ev_json[512];
    char guard_json[512];
    char em_json[1024];
    uint64_t em_total = 0ULL;
    size_t em_off = 0U;
    size_t soff = 0U;
    uint32_t i;
    const struct lpos_sys_snapshot *s = &ctx->last_sys;
    const struct lpos_sched_snapshot *sc = &ctx->last_sched;

    memset(&st, 0, sizeof(st));
    (void)lpos_tsdb_stats(&ctx->tsdb, &st);
    lpos_json_escape(st.active_dir, dir_esc, sizeof(dir_esc));
    kernel_evidence_format_json(&ctx->evidence, ev_json, sizeof(ev_json));
    power_guard_format_json(&ctx->guard, guard_json, sizeof(guard_json));

    /* Per-OPP residency panel (0..100%, one decimal). Sorted by kernel order;
     * empty array when time_in_state is unavailable. */
    for (i = 0U; i < ctx->em_op_n; i++) {
        em_total += ctx->em_ops[i].residency_10ms;
    }
    em_off += (size_t)snprintf(em_json + em_off, sizeof(em_json) - em_off, "[");
    for (i = 0U; i < ctx->em_op_n; i++) {
        double pct = (em_total > 0ULL)
                     ? ((double)ctx->em_ops[i].residency_10ms * 100.0 / (double)em_total)
                     : 0.0;
        em_off += (size_t)snprintf(em_json + em_off,
                    (em_off < sizeof(em_json)) ? (sizeof(em_json) - em_off) : 0U,
                    "%s{\"freq_khz\":%u,\"residency_pct\":%.1f}",
                    (i == 0U) ? "" : ",",
                    (unsigned int)ctx->em_ops[i].freq_khz, pct);
    }
    em_off += (size_t)snprintf(em_json + em_off,
                (em_off < sizeof(em_json)) ? (sizeof(em_json) - em_off) : 0U, "]");

    soff += (size_t)snprintf(sched_json + soff, sizeof(sched_json) - soff,
        "{\"sched_debug_ok\":%s,\"energy_model_ok\":%s,\"uclamp_ok\":%s,"
        "\"uclamp_min_sys\":%u,\"uclamp_max_sys\":%u,\"cpus\":[",
        sc->sched_debug_ok ? "true" : "false",
        sc->energy_model_ok ? "true" : "false",
        sc->uclamp_ok ? "true" : "false",
        (unsigned int)sc->uclamp_min_sys,
        (unsigned int)sc->uclamp_max_sys);
    for (i = 0U; i < LPOS_MAX_CPUS; i++) {
        soff += (size_t)snprintf(sched_json + soff,
            (soff < sizeof(sched_json)) ? (sizeof(sched_json) - soff) : 0U,
            "%s{\"id\":%u,\"util_avg\":%u,\"runnable_avg\":%u,\"load_avg\":%u,"
            "\"util_est\":%u,\"nr_running\":%u,\"avg_wait_us\":%u}",
            (i == 0U) ? "" : ",", (unsigned int)i,
            (unsigned int)sc->cpu[i].util_avg,
            (unsigned int)sc->cpu[i].runnable_avg,
            (unsigned int)sc->cpu[i].load_avg,
            (unsigned int)sc->cpu[i].util_est,
            (unsigned int)sc->cpu[i].nr_running,
            (unsigned int)sc->cpu[i].avg_wait_us);
    }
    soff += (size_t)snprintf(sched_json + soff,
        (soff < sizeof(sched_json)) ? (sizeof(sched_json) - soff) : 0U,
        "],\"em\":[");
    for (i = 0U; i < sc->em_count; i++) {
        soff += (size_t)snprintf(sched_json + soff,
            (soff < sizeof(sched_json)) ? (sizeof(sched_json) - soff) : 0U,
            "%s{\"freq_khz\":%u,\"power_mw\":%u,\"cost\":%u,\"residency_10ms\":%llu}",
            (i == 0U) ? "" : ",",
            (unsigned int)sc->em[i].freq_khz,
            (unsigned int)sc->em[i].power_mw,
            (unsigned int)sc->em[i].cost,
            (unsigned long long)sc->em[i].residency_10ms);
    }
    snprintf(sched_json + soff,
        (soff < sizeof(sched_json)) ? (sizeof(sched_json) - soff) : 0U,
        "]}");

    snprintf(resp, cap,
        "{"
        "\"ok\":true,"
        "\"version\":\"%s\","
        "\"sample_seq\":%u,"
        "\"boot_ms\":%llu,"
        "\"a7\":{"
            "\"cpu_freq_khz\":%u,"
            "\"cpu_min_khz\":%u,"
            "\"cpu_max_khz\":%u,"
            "\"governor\":\"%s\","
            "\"cpu_online_mask\":%u,"
            "\"cpu_online_cnt\":%u,"
            "\"cpu_util_x10\":%u,"
            "\"vdd_arm_uv\":%u,"
            "\"temp_mc\":%d,"
            "\"irq_rate\":%u,"
            "\"clk_enabled\":%u,"
            "\"power_mw_est\":%u,"
            "\"suspend_success\":%u,"
            "\"suspend_fail\":%u,"
            "\"mem_total_kb\":%u,"
            "\"mem_avail_kb\":%u,"
            "\"saradc_mv\":[%u,%u,%u,%u,%u,%u,%u,%u],"
            "\"saradc_raw\":[%u,%u,%u,%u,%u,%u,%u,%u]"
        "},"
        "\"sched\":%s,"
        "\"power\":%s,"
        "\"tsdb\":{"
            "\"active_dir\":\"%s\","
            "\"using_fallback\":%s,"
            "\"segment_count\":%u,"
            "\"current_segment_id\":%u,"
            "\"total_bytes\":%llu,"
            "\"total_records\":%llu,"
            "\"repairs_count\":%u,"
            "\"repaired_bytes\":%llu,"
            "\"corrupt_segments\":%u,"
            "\"read_errors\":%u,"
            "\"write_errors\":%u,"
            "\"last_write_err\":%d,"
            "\"last_write_ok_boot_ms\":%llu,"
            "\"failovers_count\":%u,"
            "\"healthy\":%s"
        "},"
        "\"em\":%s,"
        "\"idle_frac_x1000\":%u,"
        "\"top_freq_residency_x1000\":%u,"
        "\"evidence\":%s,"
        "\"guard\":%s,"
        "\"observer\":{"
            "\"cur_interval_ms\":%u,"
            "\"idle_dwell_ticks\":%u,"
            "\"cadence_slow\":%s,"
            "\"idle_slow_streak\":%u,"
            "\"active_idle_slow\":%s,"
            "\"bench_active\":%s,"
            "\"wal_pending\":%u,"
            "\"wal_syncs\":%u,"
            "\"bs_skipped_idle\":%u,"
            "\"sched_skipped_idle\":%u,"
            "\"log_dropped\":%u"
        "}"
        "}\n",
        LPOS_VERSION_STR,
        (unsigned int)ctx->sample_seq,
        (unsigned long long)s->boot_ms,
        (unsigned int)s->cpu_freq_khz,
        (unsigned int)s->cpu_min_khz,
        (unsigned int)s->cpu_max_khz,
        s->governor,
        (unsigned int)s->cpu_online_mask,
        (unsigned int)s->cpu_online_cnt,
        (unsigned int)s->cpu_util_x10,
        (unsigned int)s->vdd_arm_uv,
        (int)s->temp_mc,
        (unsigned int)s->irq_rate,
        (unsigned int)s->clk_enabled,
        (unsigned int)s->power_mw_est,
        (unsigned int)s->suspend_success,
        (unsigned int)s->suspend_fail,
        (unsigned int)s->mem_total_kb,
        (unsigned int)s->mem_avail_kb,
        (unsigned int)s->saradc_mv[0], (unsigned int)s->saradc_mv[1],
        (unsigned int)s->saradc_mv[2], (unsigned int)s->saradc_mv[3],
        (unsigned int)s->saradc_mv[4], (unsigned int)s->saradc_mv[5],
        (unsigned int)s->saradc_mv[6], (unsigned int)s->saradc_mv[7],
        (unsigned int)s->saradc_raw[0], (unsigned int)s->saradc_raw[1],
        (unsigned int)s->saradc_raw[2], (unsigned int)s->saradc_raw[3],
        (unsigned int)s->saradc_raw[4], (unsigned int)s->saradc_raw[5],
        (unsigned int)s->saradc_raw[6], (unsigned int)s->saradc_raw[7],
        sched_json,
        ctx->last_power_json[0] ? ctx->last_power_json : "{}",
        dir_esc,
        st.using_fallback ? "true" : "false",
        (unsigned int)st.segment_count,
        (unsigned int)st.current_segment_id,
        (unsigned long long)st.total_bytes,
        (unsigned long long)st.total_records,
        (unsigned int)st.repairs_count,
        (unsigned long long)st.repaired_bytes,
        (unsigned int)st.corrupt_segments,
        (unsigned int)st.read_errors,
        (unsigned int)st.write_errors,
        (int)st.last_write_err,
        (unsigned long long)st.last_write_ok_boot_ms,
        (unsigned int)st.failovers_count,
        st.healthy ? "true" : "false",
        em_json,
        (unsigned int)ctx->evidence.idle_frac_x1000,
        (unsigned int)ctx->evidence.top_freq_residency_x1000,
        ev_json,
        guard_json,
        (unsigned int)ctx->cur_interval_ms,
        (unsigned int)ctx->idle_dwell_ticks,
        ctx->cad.slow ? "true" : "false",
        (unsigned int)ctx->cad.slow_streak,
        ctx->active_idle_slow ? "true" : "false",
        ctx->bench_active ? "true" : "false",
        (unsigned int)ctx->wal_pending,
        (unsigned int)ctx->wal_syncs,
        (unsigned int)ctx->bs_skipped_idle,
        (unsigned int)ctx->sched_skipped_idle,
        (unsigned int)lpos_log_dropped_count());
}

static void format_history(const struct telem_ctx *ctx, size_t max_n, char *resp, size_t cap)
{
    size_t off = 0U;
    size_t cnt = ctx->ring_count;
    size_t start;
    size_t take;
    size_t skip;
    size_t i;

    if (max_n == 0U || max_n > TELEM_RING_CAP) {
        max_n = 60U;
    }
    take = (cnt < max_n) ? cnt : max_n;
    skip = cnt - take;
    start = (cnt == TELEM_RING_CAP) ? ctx->ring_head : 0U;

    off += (size_t)snprintf(resp + off, (off < cap) ? (cap - off) : 0U,
                            "{\"ok\":true,\"count\":%u,\"points\":[", (unsigned int)take);
    for (i = 0U; i < take; i++) {
        const struct telem_point *pt = &ctx->ring[(start + skip + i) % TELEM_RING_CAP];
        const struct lpos_rec_telemetry *r = &pt->rec;
        off += (size_t)snprintf(resp + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"t\":%llu,\"freq\":%u,\"uv\":%u,\"temp\":%d,\"m0_temp\":%d,"
            "\"cores\":%u,\"util\":%u,\"irq\":%u,\"pw\":%u,\"st\":%u,\"pr\":%u,"
            "\"wl\":%u,\"adc\":[%u,%u,%u,%u]}",
            (i == 0U) ? "" : ",",
            (unsigned long long)pt->boot_ms,
            (unsigned int)r->cpu_freq_khz,
            (unsigned int)r->vdd_arm_uv,
            (int)r->temp_mc,
            (int)r->m0_temp_mc,
            (unsigned int)r->cpu_online_mask,
            (unsigned int)r->cpu_util_x10,
            (unsigned int)r->irq_rate,
            (unsigned int)r->power_mw_est,
            (unsigned int)r->power_state,
            (unsigned int)r->profile,
            (unsigned int)r->active_wakelocks,
            (unsigned int)r->saradc_mv[0], (unsigned int)r->saradc_mv[1],
            (unsigned int)r->saradc_mv[2], (unsigned int)r->saradc_mv[3]);
        if (off + 160U >= cap) {
            break;
        }
    }
    snprintf(resp + off, (off < cap) ? (cap - off) : 0U, "]}\n");
}

static void format_m0_samples(struct telem_ctx *ctx, size_t max_n, char *resp, size_t cap)
{
    size_t cnt, take, skip, start, i;
    size_t off = 0U;

    if (max_n == 0U || max_n > M0_CACHE_CAP) {
        max_n = 32U;
    }
    sync_wal_cache(ctx);
    cnt   = ctx->m0_count;
    take  = (cnt < max_n) ? cnt : max_n;
    skip  = cnt - take;
    start = (cnt == M0_CACHE_CAP) ? ctx->m0_head : 0U;

    off += (size_t)snprintf(resp + off, (off < cap) ? (cap - off) : 0U,
                            "{\"ok\":true,\"count\":%u,\"samples\":[", (unsigned int)take);
    for (i = 0U; i < take; i++) {
        const struct m0_cache_item *it = &ctx->m0_ring[(start + skip + i) % M0_CACHE_CAP];
        off += (size_t)snprintf(resp + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"boot_ms\":%llu,\"tick_s\":%u,\"temp_raw\":%u,\"temp_mc\":%d,\"flags\":%u,"
            "\"boot_id\":%u,\"sample_seq\":%u}",
            (i == 0U) ? "" : ",",
            (unsigned long long)it->boot_ms,
            (unsigned int)it->sample.tick_s,
            (unsigned int)it->sample.temp_raw,
            (int)it->sample.temp_mc,
            (unsigned int)it->sample.flags,
            (unsigned int)it->boot_id,
            (unsigned int)it->sample_seq);
    }
    snprintf(resp + off, (off < cap) ? (cap - off) : 0U, "]}\n");
}

static void format_events(struct telem_ctx *ctx, size_t max_n, char *resp, size_t cap)
{
    size_t cnt, take, skip, start, i;
    size_t off = 0U;

    if (max_n == 0U || max_n > EV_CACHE_CAP) {
        max_n = 32U;
    }
    sync_wal_cache(ctx);
    cnt   = ctx->ev_count;
    take  = (cnt < max_n) ? cnt : max_n;
    skip  = cnt - take;
    start = (cnt == EV_CACHE_CAP) ? ctx->ev_head : 0U;

    off += (size_t)snprintf(resp + off, (off < cap) ? (cap - off) : 0U,
                            "{\"ok\":true,\"count\":%u,\"events\":[", (unsigned int)take);
    for (i = 0U; i < take; i++) {
        const struct ev_cache_item *it = &ctx->ev_ring[(start + skip + i) % EV_CACHE_CAP];
        struct lpos_rec_event ev = it->ev;
        char t_esc[48], d_esc[192];
        ev.tag[sizeof(ev.tag) - 1U]       = '\0';
        ev.detail[sizeof(ev.detail) - 1U] = '\0';
        lpos_json_escape(ev.tag, t_esc, sizeof(t_esc));
        lpos_json_escape(ev.detail, d_esc, sizeof(d_esc));
        off += (size_t)snprintf(resp + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"boot_ms\":%llu,\"code\":%u,\"tag\":\"%s\",\"detail\":\"%s\"}",
            (i == 0U) ? "" : ",",
            (unsigned long long)it->boot_ms,
            (unsigned int)ev.code, t_esc, d_esc);
        if (off + 256U >= cap) {
            break;
        }
    }
    snprintf(resp + off, (off < cap) ? (cap - off) : 0U, "]}\n");
}

static void format_sleeps(struct telem_ctx *ctx, size_t max_n, char *resp, size_t cap)
{
    size_t cnt, take, skip, start, i;
    size_t off = 0U;

    if (max_n == 0U || max_n > SLEEP_CACHE_CAP) {
        max_n = 16U;
    }
    sync_wal_cache(ctx);
    cnt   = ctx->slp_count;
    take  = (cnt < max_n) ? cnt : max_n;
    skip  = cnt - take;
    start = (cnt == SLEEP_CACHE_CAP) ? ctx->slp_head : 0U;

    off += (size_t)snprintf(resp + off, (off < cap) ? (cap - off) : 0U,
                            "{\"ok\":true,\"count\":%u,\"cycles\":[", (unsigned int)take);
    for (i = 0U; i < take; i++) {
        const struct sleep_cache_item *it = &ctx->slp_ring[(start + skip + i) % SLEEP_CACHE_CAP];
        const struct lpos_rec_sleep_cycle *sc = &it->cycle;
        off += (size_t)snprintf(resp + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"boot_ms\":%llu,\"seq\":%u,\"duration_ms\":%u,\"m0_before\":%u,"
            "\"m0_after\":%u,\"drained\":%u,\"susp_ok\":%u,\"susp_fail\":%u,\"result\":%d}",
            (i == 0U) ? "" : ",",
            (unsigned long long)it->boot_ms,
            (unsigned int)sc->seq, (unsigned int)sc->duration_ms,
            (unsigned int)sc->m0_ticks_before, (unsigned int)sc->m0_ticks_after,
            (unsigned int)sc->m0_samples_drained,
            (unsigned int)sc->suspend_success, (unsigned int)sc->suspend_fail,
            (int)sc->result);
    }
    snprintf(resp + off, (off < cap) ? (cap - off) : 0U, "]}\n");
}

static void handle_cmd(struct telem_ctx *ctx, const char *cmd, char *resp, size_t cap)
{
    if (strcmp(cmd, "PING") == 0) {
        snprintf(resp, cap, "PONG\n");
    } else if (strcmp(cmd, "REFRESH") == 0) {
        sample_tick(ctx);
        snprintf(resp, cap, "{\"ok\":true,\"sample_seq\":%u}\n", (unsigned int)ctx->sample_seq);
    } else if (strcmp(cmd, "SNAPSHOT") == 0) {
        format_snapshot(ctx, resp, cap);
    } else if (strncmp(cmd, "HISTORY", 7) == 0) {
        size_t n = (cmd[7] == ' ') ? (size_t)strtoul(cmd + 8, NULL, 10) : 60U;
        format_history(ctx, n, resp, cap);
    } else if (strncmp(cmd, "M0_SAMPLES", 10) == 0) {
        size_t n = (cmd[10] == ' ') ? (size_t)strtoul(cmd + 11, NULL, 10) : 32U;
        format_m0_samples(ctx, n, resp, cap);
    } else if (strncmp(cmd, "EVENTS", 6) == 0) {
        size_t n = (cmd[6] == ' ') ? (size_t)strtoul(cmd + 7, NULL, 10) : 32U;
        format_events(ctx, n, resp, cap);
    } else if (strncmp(cmd, "SLEEP_CYCLES", 12) == 0) {
        size_t n = (cmd[12] == ' ') ? (size_t)strtoul(cmd + 13, NULL, 10) : 16U;
        format_sleeps(ctx, n, resp, cap);
    } else if (strcmp(cmd, "TSDB_STATS") == 0) {
        struct lpos_tsdb_stats st;
        char dir_esc[200];
        memset(&st, 0, sizeof(st));
        (void)lpos_tsdb_stats(&ctx->tsdb, &st);
        lpos_json_escape(st.active_dir, dir_esc, sizeof(dir_esc));
        snprintf(resp, cap,
                 "{\"ok\":true,\"active_dir\":\"%s\",\"using_fallback\":%s,"
                 "\"segment_count\":%u,\"current_segment_id\":%u,"
                 "\"total_bytes\":%llu,\"total_records\":%llu,"
                 "\"repairs_count\":%u,\"repaired_bytes\":%llu,"
                 "\"corrupt_segments\":%u,\"read_errors\":%u,"
                 "\"write_errors\":%u,\"last_write_err\":%d,"
                 "\"last_write_ok_boot_ms\":%llu,\"failovers_count\":%u,"
                 "\"healthy\":%s,\"wal_pending\":%u,\"wal_syncs\":%u}\n",
                 dir_esc, st.using_fallback ? "true" : "false",
                 (unsigned int)st.segment_count, (unsigned int)st.current_segment_id,
                 (unsigned long long)st.total_bytes, (unsigned long long)st.total_records,
                 (unsigned int)st.repairs_count, (unsigned long long)st.repaired_bytes,
                 (unsigned int)st.corrupt_segments, (unsigned int)st.read_errors,
                 (unsigned int)st.write_errors, (int)st.last_write_err,
                 (unsigned long long)st.last_write_ok_boot_ms,
                 (unsigned int)st.failovers_count,
                 st.healthy ? "true" : "false",
                 (unsigned int)ctx->wal_pending, (unsigned int)ctx->wal_syncs);
    } else if (strncmp(cmd, "BATTERYSTATS ", 13) == 0) {
        const char *sub = cmd + 13;
        if (strncmp(sub, "TOP", 3) == 0) {
            size_t n = (sub[3] == ' ') ? (size_t)strtoul(sub + 4, NULL, 10) : 12U;
            batterystats_format_top_json(&ctx->bs, n, resp, cap);
        } else if (strncmp(sub, "PID ", 4) == 0) {
            int pid = atoi(sub + 4);
            batterystats_format_pid_json(&ctx->bs, pid, resp, cap);
        } else if (strcmp(sub, "RESET") == 0) {
            batterystats_reset(&ctx->bs, lpos_mono_ms());
            snprintf(resp, cap, "{\"ok\":true,\"action\":\"BATTERYSTATS_RESET\"}\n");
        } else {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"UNKNOWN_BATTERYSTATS_CMD\"}\n");
        }
    } else if (strcmp(cmd, "DIAG STATUS") == 0) {
        /* Append-only: keep the existing wakeup-diag JSON and nest the guard
         * alerts under a new "guard" sibling field. */
        char wd_json[8192];
        char guard_json[512];
        size_t off;
        wakeup_diag_format_json(&ctx->wdiag, wd_json, sizeof(wd_json));
        power_guard_format_json(&ctx->guard, guard_json, sizeof(guard_json));
        off = strlen(wd_json);
        while (off > 0U && (wd_json[off - 1U] == '\n' || wd_json[off - 1U] == ' ')) {
            wd_json[--off] = '\0';
        }
        if (off > 0U && wd_json[off - 1U] == '}') {
            wd_json[--off] = '\0';
        }
        snprintf(resp, cap, "%s,\"guard\":%s}\n", wd_json, guard_json);
    } else if (strcmp(cmd, "DIAG RESET") == 0) {
        wakeup_diag_reset(&ctx->wdiag);
        power_guard_reset(&ctx->guard);
        snprintf(resp, cap, "{\"ok\":true,\"action\":\"DIAG_RESET\"}\n");
    } else if (strcmp(cmd, "EVIDENCE") == 0) {
        char ev_json[512];
        kernel_evidence_format_json(&ctx->evidence, ev_json, sizeof(ev_json));
        snprintf(resp, cap, "{\"ok\":true,\"evidence\":%s}\n", ev_json);
    } else if (strncmp(cmd, "BLACKBOX ", 9) == 0) {
        const char *sub = cmd + 9;
        if (strcmp(sub, "LIST") == 0) {
            blackbox_list_json(&ctx->bb, resp, cap);
        } else if (strncmp(sub, "SHOW", 4) == 0) {
            uint32_t id = (sub[4] == ' ') ? (uint32_t)strtoul(sub + 5, NULL, 10) : 0U;
            (void)blackbox_show_json(&ctx->bb, id, resp, cap);
        } else if (strncmp(sub, "CAPTURE", 7) == 0) {
            const char *reason = (sub[7] == ' ' && sub[8] != '\0') ? (sub + 8) : "MANUAL";
            char top_json[1024];
            char fname[96];
            uint32_t seq_id = 0U;
            batterystats_format_compact_top(&ctx->bs, 5U, top_json, sizeof(top_json));
            if (blackbox_freeze(&ctx->bb, reason, "manual_capture_via_ipc",
                                top_json, &seq_id, fname, sizeof(fname)) == 0) {
                snprintf(resp, cap,
                         "{\"ok\":true,\"id\":%u,\"filename\":\"%s\",\"frames\":%u}\n",
                         (unsigned int)seq_id, fname, (unsigned int)ctx->bb.count);
            } else {
                snprintf(resp, cap, "{\"ok\":false,\"error\":\"CAPTURE_FAILED\"}\n");
            }
        } else {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"UNKNOWN_BLACKBOX_CMD\"}\n");
        }
    } else if (strncmp(cmd, "CALIBRATE ", 10) == 0) {
        unsigned int base_mw = 145U, core_mw = 65U;
        if (sscanf(cmd + 10, "%u %u", &base_mw, &core_mw) != 2) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
            return;
        }
        lpos_hal_set_power_model(base_mw, core_mw);
        ctx->cfg.power_base_mw = base_mw;
        ctx->cfg.power_core_mw = core_mw;
        snprintf(resp, cap, "{\"ok\":true,\"power_base_mw\":%u,\"power_core_mw\":%u}\n",
                 base_mw, core_mw);
    } else if (strcmp(cmd, "QUIT") == 0) {
        ctx->running = 0;
        snprintf(resp, cap, "{\"ok\":true,\"action\":\"QUIT\"}\n");
    } else {
        snprintf(resp, cap, "{\"ok\":false,\"error\":\"UNKNOWN_CMD\"}\n");
    }
}

static void accept_and_serve(struct telem_ctx *ctx, int listen_fd)
{
    static char resp[65536];

    for (;;) {
        int cfd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        char req[256];
        ssize_t n;

        if (cfd < 0) {
            break;
        }
        n = read(cfd, req, sizeof(req) - 1U);
        if (n > 0) {
            req[n] = '\0';
            while (n > 0 && (req[n - 1] == '\n' || req[n - 1] == '\r' || req[n - 1] == ' ')) {
                req[--n] = '\0';
            }
            resp[0] = '\0';
            handle_cmd(ctx, req, resp, sizeof(resp));
            (void)lpos_write_all(cfd, resp, strlen(resp));
        }
        close(cfd);
    }
}

int main(int argc, char **argv)
{
    static struct telem_ctx ctx;
    const char *cfg_path = "/userdata/lpos/etc/lpos.conf";
    char log_file[192];
    int listen_fd = -1;
    int timer_fd  = -1;
    int sig_fd    = -1;
    int ep_fd     = -1;
    sigset_t mask;
    struct itimerspec its;
    struct epoll_event ev;
    uint32_t ms;
    int i;

    for (i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) && i + 1 < argc) {
            cfg_path = argv[++i];
        }
    }

    memset(&ctx, 0, sizeof(ctx));
    ctx.timer_fd = -1;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    ctx.running = 1;
    if (lpos_config_load(cfg_path, &ctx.cfg) != 0) {
        lpos_config_defaults(&ctx.cfg);
    }
    telemetry_conf_load(cfg_path, &ctx.opts);

    snprintf(log_file, sizeof(log_file), "%s/lpos_telemetryd.log", ctx.cfg.log_dir);
    lpos_log_init("telemetryd", log_file, ctx.cfg.log_level, 256U * 1024U);
    /* v3.3.1: wire the core log token-bucket throttle / deferred flush to config.
     * 0 values fall back to the legacy unlimited / flush-each behavior. */
    lpos_log_throttle_configure(ctx.cfg.log_rate_window_ms,
                                ctx.cfg.log_rate_max_per_window,
                                ctx.cfg.log_flush_ms);
    LPOS_INFO("starting rk3506-edge-lpos lpos_telemetryd v%s (interval=%ums, idle_interval=%ums, sync_period=%ums)",
              LPOS_VERSION_STR, (unsigned int)ctx.cfg.telemetry_interval_ms,
              (unsigned int)ctx.opts.idle_interval_ms,
              (unsigned int)ctx.opts.tsdb_sync_period_ms);

    lpos_hal_sys_init();
    lpos_hal_set_power_model(ctx.cfg.power_base_mw, ctx.cfg.power_core_mw);
    batterystats_init(&ctx.bs, lpos_mono_ms());
    wakeup_diag_init(&ctx.wdiag);
    kernel_evidence_init(&ctx.evidence);
    power_guard_init(&ctx.guard);
    if (blackbox_init(&ctx.bb, ctx.cfg.blackbox_dir) != 0) {
        LPOS_WARN("blackbox_init(%s) failed, using /tmp/lpos_blackbox", ctx.cfg.blackbox_dir);
        (void)blackbox_init(&ctx.bb, "/tmp/lpos_blackbox");
    }
    if (lpos_tsdb_open(&ctx.tsdb, ctx.cfg.tsdb_primary_dir, ctx.cfg.tsdb_fallback_dir,
                       ctx.cfg.tsdb_max_file_kb, ctx.cfg.tsdb_max_files) != 0) {
        LPOS_ERR("failed to open WAL TSDB");
        return 1;
    }
    /* Persist the power baseline next to the UBIFS fallback dir so it survives
     * SD-card removal and reboot. Missing file => legacy cold start. */
    snprintf(ctx.baseline_path, sizeof(ctx.baseline_path),
             "%s/lpos_power_baseline", ctx.cfg.tsdb_fallback_dir);
    power_guard_load_baseline(&ctx.guard, ctx.baseline_path);

    seed_ring_from_tsdb(&ctx);
    sample_tick(&ctx);

    listen_fd = lpos_ipc_listen(ctx.cfg.telemetryd_sock);
    if (listen_fd < 0) {
        LPOS_ERR("lpos_ipc_listen(%s) failed: %d", ctx.cfg.telemetryd_sock, listen_fd);
        return 1;
    }

    timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    ms = (ctx.cfg.telemetry_interval_ms >= 250U) ? ctx.cfg.telemetry_interval_ms : 1000U;
    memset(&its, 0, sizeof(its));
    its.it_interval.tv_sec  = (time_t)(ms / 1000U);
    its.it_interval.tv_nsec = (long)((ms % 1000U) * 1000000U);
    its.it_value            = its.it_interval;
    (void)timerfd_settime(timer_fd, 0, &its, NULL);
    ctx.timer_fd        = timer_fd;
    ctx.cur_interval_ms = ms;

    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    sig_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);

    ep_fd = epoll_create1(EPOLL_CLOEXEC);
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd;
    (void)epoll_ctl(ep_fd, EPOLL_CTL_ADD, listen_fd, &ev);
    ev.data.fd = timer_fd;
    (void)epoll_ctl(ep_fd, EPOLL_CTL_ADD, timer_fd, &ev);
    ev.data.fd = sig_fd;
    (void)epoll_ctl(ep_fd, EPOLL_CTL_ADD, sig_fd, &ev);

    while (ctx.running) {
        struct epoll_event events[8];
        int nfds = epoll_wait(ep_fd, events, 8, 2000);
        int k;

        if (nfds < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (k = 0; k < nfds; k++) {
            int fd = events[k].data.fd;
            if (fd == listen_fd) {
                accept_and_serve(&ctx, listen_fd);
            } else if (fd == timer_fd) {
                uint64_t exp = 0ULL;
                if (read(timer_fd, &exp, sizeof(exp)) > 0) {
                    sample_tick(&ctx);
                }
            } else if (fd == sig_fd) {
                struct signalfd_siginfo si;
                if (read(sig_fd, &si, sizeof(si)) > 0) {
                    ctx.running = 0;
                }
            }
        }
    }

    close(ep_fd);
    close(sig_fd);
    close(timer_fd);
    close(listen_fd);
    (void)unlink(ctx.cfg.telemetryd_sock);
    /* Flush any pending WAL records before closing; sync already batches by design. */
    (void)lpos_tsdb_sync(&ctx.tsdb);
    power_guard_save_baseline(&ctx.guard, ctx.baseline_path);
    lpos_tsdb_close(&ctx.tsdb);
    lpos_log_close();
    return 0;
}
