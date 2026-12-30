/* SPDX-License-Identifier: MIT */
#include "wakeup_diag.h"
#include "lpos_core.h"

#include <stdio.h>
#include <string.h>

void wakeup_diag_init(struct lpos_wakeup_diag *wd)
{
    if (!wd) {
        return;
    }
    memset(wd, 0, sizeof(*wd));
    wd->irq_rate_baseline = 50.0;
}

void wakeup_diag_reset(struct lpos_wakeup_diag *wd)
{
    wakeup_diag_init(wd);
}

static void push_alert(struct lpos_wakeup_diag *wd,
                       const char *type, const char *severity, const char *target,
                       double observed, double baseline, double ratio,
                       const char *summary_zh, const char *suggestion_zh)
{
    struct lpos_wd_alert *a;

    if (wd->alert_cnt >= WD_MAX_ALERTS) {
        return;
    }
    a = &wd->alerts[wd->alert_cnt++];
    memset(a, 0, sizeof(*a));
    snprintf(a->type, sizeof(a->type), "%s", type);
    snprintf(a->severity, sizeof(a->severity), "%s", severity);
    snprintf(a->target, sizeof(a->target), "%s", target);
    a->observed = observed;
    a->baseline = baseline;
    a->ratio    = ratio;
    snprintf(a->summary_zh, sizeof(a->summary_zh), "%s", summary_zh);
    snprintf(a->suggestion_zh, sizeof(a->suggestion_zh), "%s", suggestion_zh);
}

static struct lpos_wd_src_track *find_or_add_src(struct lpos_wakeup_diag *wd, const char *name)
{
    size_t i;
    int free_idx = -1;

    for (i = 0U; i < WD_MAX_SRCS; i++) {
        if (wd->srcs[i].used && strcmp(wd->srcs[i].name, name) == 0) {
            return &wd->srcs[i];
        }
        if (!wd->srcs[i].used && free_idx < 0) {
            free_idx = (int)i;
        }
    }
    if (free_idx >= 0) {
        struct lpos_wd_src_track *t = &wd->srcs[free_idx];
        memset(t, 0, sizeof(*t));
        t->used = 1;
        t->baseline_60s = 6.0;
        snprintf(t->name, sizeof(t->name), "%s", name);
        return t;
    }
    return NULL;
}

static struct lpos_wd_irq_track *find_or_add_irq(struct lpos_wakeup_diag *wd,
                                                 const char *irq_id, const char *name)
{
    size_t i;
    int free_idx = -1;

    for (i = 0U; i < WD_MAX_IRQS; i++) {
        if (wd->irqs[i].used && strcmp(wd->irqs[i].irq_id, irq_id) == 0) {
            return &wd->irqs[i];
        }
        if (!wd->irqs[i].used && free_idx < 0) {
            free_idx = (int)i;
        }
    }
    if (free_idx >= 0) {
        struct lpos_wd_irq_track *t = &wd->irqs[free_idx];
        memset(t, 0, sizeof(*t));
        t->used = 1;
        snprintf(t->irq_id, sizeof(t->irq_id), "%s", irq_id);
        snprintf(t->name, sizeof(t->name), "%s", name);
        return t;
    }
    return NULL;
}

int wakeup_diag_update(struct lpos_wakeup_diag *wd,
                       const struct lpos_wakeup_src *srcs, size_t n_srcs,
                       const struct lpos_irq_line *irqs, size_t n_irqs,
                       uint32_t cpu_online_mask,
                       uint32_t total_irq_rate,
                       uint32_t active_wl, uint32_t wl_reclaims,
                       uint32_t susp_fail,
                       uint64_t now_ms)
{
    size_t i;
    uint32_t slot;
    uint32_t k;
    uint64_t dt_ms = 1000ULL;
    uint64_t elapsed_ms = 0ULL;
    int was_storm;
    int now_storm = 0;
    int hotplug_changed;

    if (!wd) {
        return 0;
    }
    if (now_ms == 0ULL) {
        now_ms = (wd->last_ts_ms > 0ULL) ? (wd->last_ts_ms + 1000ULL) : 1000ULL;
    }
    if (wd->tick_cnt == 0U) {
        wd->first_ts_ms = now_ms;
        dt_ms = 1000ULL;
    } else if (now_ms > wd->last_ts_ms) {
        dt_ms = now_ms - wd->last_ts_ms;
        if (dt_ms < 10ULL)    dt_ms = 10ULL;
        if (dt_ms > 60000ULL) dt_ms = 60000ULL;
    }
    wd->last_ts_ms = now_ms;
    elapsed_ms = (now_ms >= wd->first_ts_ms) ? (now_ms - wd->first_ts_ms) : 0ULL;

    was_storm = wd->storm_active;
    hotplug_changed = (wd->tick_cnt > 0U && wd->prev_cpu_mask != 0U &&
                       cpu_online_mask != wd->prev_cpu_mask);
    wd->prev_cpu_mask = cpu_online_mask;
    wd->alert_cnt = 0U;
    wd->tick_cnt++;
    slot = wd->ring_pos;
    wd->ring_pos = (wd->ring_pos + 1U) % WD_WIN_SLOTS;
    wd->slot_ts_ms[slot] = now_ms;
    wd->irq_rate_now = total_irq_rate;

    /* 1. Differential analysis of /sys/kernel/debug/wakeup_sources (time-normalized) */
    for (i = 0U; i < n_srcs; i++) {
        struct lpos_wd_src_track *t = find_or_add_src(wd, srcs[i].name);
        uint32_t de = 0U;
        uint32_t dw = 0U;
        uint32_t de_rate_s = 0U;
        uint32_t sum_e = 0U;
        uint32_t sum_w = 0U;

        if (!t) {
            continue;
        }
        if (wd->tick_cnt > 1U && srcs[i].event_count >= t->prev_events) {
            de = (uint32_t)(srcs[i].event_count - t->prev_events);
        }
        if (wd->tick_cnt > 1U && srcs[i].wakeup_count >= t->prev_wakeups) {
            dw = (uint32_t)(srcs[i].wakeup_count - t->prev_wakeups);
        }
        t->prev_events    = srcs[i].event_count;
        t->prev_wakeups   = srcs[i].wakeup_count;
        t->total_time_ms  = srcs[i].total_time_ms;
        t->last_delta_evt = de;
        de_rate_s = (uint32_t)(((uint64_t)de * 1000ULL + (dt_ms / 2ULL)) / dt_ms);

        t->evt_ring[slot]  = de;
        t->wake_ring[slot] = dw;
        for (k = 0U; k < WD_WIN_SLOTS; k++) {
            uint64_t ts = wd->slot_ts_ms[k];
            if (ts > 0ULL && now_ms >= ts && (now_ms - ts) < WD_WIN_MS) {
                sum_e += t->evt_ring[k];
                sum_w += t->wake_ring[k];
            }
        }
        t->sum_events_60s  = sum_e;
        t->sum_wakeups_60s = sum_w;

        if (wd->tick_cnt >= 3U) {
            double base = (t->baseline_60s >= 6.0) ? t->baseline_60s : 6.0;
            double ratio = (double)t->sum_events_60s / base;
            if ((t->sum_events_60s >= 30U && ratio >= 4.0) || de_rate_s >= 25U) {
                char sum_zh[160];
                snprintf(sum_zh, sizeof(sum_zh),
                         "唤醒源 %s 出现高频异常触发：60秒事件 %u 次 (基线 %.1f, %.1fx)",
                         t->name, (unsigned int)t->sum_events_60s, base, ratio);
                push_alert(wd, "WAKEUP_STORM", "CRITICAL", t->name,
                           (double)t->sum_events_60s, base, ratio,
                           sum_zh, "检查对应外设中断触发方式、GPIO消抖或驱动唤醒锁释放逻辑");
                now_storm = 1;
            } else if (elapsed_ms >= 10000ULL) {
                t->baseline_60s = 0.95 * t->baseline_60s + 0.05 * (double)t->sum_events_60s;
            }
        }
    }

    /* 2. Differential analysis of /proc/interrupts (interval-normalized to IRQ/sec + 60s time window) */
    for (i = 0U; i < n_irqs; i++) {
        struct lpos_wd_irq_track *t = find_or_add_irq(wd, irqs[i].irq_id, irqs[i].name);
        uint32_t d_irq = 0U;
        uint32_t rate_s = 0U;
        uint32_t sum_60 = 0U;

        if (!t) {
            continue;
        }
        if (wd->tick_cnt > 1U && !hotplug_changed && irqs[i].total >= t->prev_total) {
            d_irq = (uint32_t)(irqs[i].total - t->prev_total);
        }
        t->prev_total  = irqs[i].total;
        rate_s         = (uint32_t)(((uint64_t)d_irq * 1000ULL + (dt_ms / 2ULL)) / dt_ms);
        t->last_rate_s = rate_s;
        t->ring[slot]  = d_irq;
        for (k = 0U; k < WD_WIN_SLOTS; k++) {
            uint64_t ts = wd->slot_ts_ms[k];
            if (ts > 0ULL && now_ms >= ts && (now_ms - ts) < WD_WIN_MS) {
                sum_60 += t->ring[k];
            }
        }
        t->sum_60s = sum_60;

        if (wd->tick_cnt == 1U) {
            t->base_rate_s = rate_s;
        }
        if (wd->tick_cnt >= 2U) {
            double base = (t->base_rate_s > 100U) ? (double)t->base_rate_s : 100.0;
            double ratio = (double)rate_s / base;
            int instant_hit = (rate_s >= 3500U);
            int ratio_hit   = (t->base_rate_s > 100U && rate_s >= 5U * t->base_rate_s);
            if (instant_hit || ratio_hit) {
                char target[48];
                char sum_zh[160];
                snprintf(target, sizeof(target), "IRQ%.10s(%.28s)", t->irq_id, t->name);
                snprintf(sum_zh, sizeof(sum_zh),
                         "单线中断风暴: IRQ %s 瞬时速率 %u/秒 (基线 %.0f/秒, %.1fx, 60秒累计 %u)",
                         t->irq_id, (unsigned int)rate_s, base, ratio,
                         (unsigned int)t->sum_60s);
                push_alert(wd, "IRQ_STORM", "CRITICAL", target,
                           (double)rate_s, base, ratio,
                           sum_zh, "排查该硬件中断线电平粘连、定时器频率过高或外设轮询异常");
                now_storm = 1;
            } else if (elapsed_ms >= 10000ULL) {
                t->base_rate_s = (uint32_t)(0.92 * t->base_rate_s + 0.08 * (double)rate_s);
            }
        }
    }

    /* 3. Total IRQ rate spike against sliding baseline */
    if (wd->tick_cnt >= 4U) {
        double base = (wd->irq_rate_baseline >= 100.0) ? wd->irq_rate_baseline : 100.0;
        double ratio = (double)total_irq_rate / base;
        if (total_irq_rate >= 5000U && ratio >= 4.0) {
            char sum_zh[160];
            snprintf(sum_zh, sizeof(sum_zh),
                     "整机中断率突增: %u/秒 (基线 %.0f/秒, %.1fx)",
                     (unsigned int)total_irq_rate, base, ratio);
            push_alert(wd, "TOTAL_IRQ_SPIKE", "WARN", "system_irq",
                       (double)total_irq_rate, base, ratio,
                       sum_zh, "检查高频定时器、USB轮询或压测负载是否阻止CPU进入WFI深睡");
            now_storm = 1;
        } else {
            wd->irq_rate_baseline = 0.92 * wd->irq_rate_baseline + 0.08 * (double)total_irq_rate;
        }
    } else if (total_irq_rate > 0U) {
        wd->irq_rate_baseline = (double)total_irq_rate;
    }

    /* 4. Wakelock leak / suspend failure checks */
    if (wd->tick_cnt > 1U && wl_reclaims > wd->prev_wl_reclaims) {
        push_alert(wd, "WAKELOCK_LEAK", "CRITICAL", "wakelock_breaker",
                   (double)wl_reclaims, (double)wd->prev_wl_reclaims, 1.0,
                   "检测到未释放唤醒锁泄漏，8秒熔断器已强制回收并解除内核休眠阻塞",
                   "定位持有该唤醒锁的业务任务并补充异常分支释放路径");
        now_storm = 1;
    }
    if (wd->tick_cnt > 1U && susp_fail > wd->prev_susp_fail) {
        push_alert(wd, "SUSPEND_FAIL", "CRITICAL", "optee_suspend",
                   (double)susp_fail, (double)wd->prev_susp_fail, 1.0,
                   "OP-TEE 深度休眠进入失败，内核 suspend_stats.fail 递增",
                   "导出 BlackBox 故障包并核对活跃 wakeup_sources 与驱动 suspend 回调");
        now_storm = 1;
    }
    if (active_wl >= 3U) {
        push_alert(wd, "WAKELOCK_CONGESTION", "WARN", "user_wakelocks",
                   (double)active_wl, 1.0, (double)active_wl,
                   "当前存在多个并行持锁，系统无法自动进入 ECO/DEEP_DOZE",
                   "检查并发持锁任务，优先合并为 JobScheduler 批量窗口");
    }

    wd->prev_wl_reclaims = wl_reclaims;
    wd->prev_susp_fail   = susp_fail;
    wd->storm_active     = now_storm;
    if (now_storm && !was_storm) {
        wd->storm_count++;
    }
    return now_storm;
}

size_t wakeup_diag_format_json(const struct lpos_wakeup_diag *wd, char *buf, size_t cap)
{
    size_t off = 0U;
    size_t i, j;
    size_t irq_ord[WD_MAX_IRQS];
    size_t irq_cnt = 0U;
    size_t src_ord[WD_MAX_SRCS];
    size_t src_cnt = 0U;
    const char *status_str = "OK";

    if (wd->storm_active) {
        status_str = "CRITICAL";
    } else if (wd->alert_cnt > 0U) {
        status_str = "WARN";
    }

    /* Sort IRQs by 60s sum descending */
    for (i = 0U; i < WD_MAX_IRQS; i++) {
        if (wd->irqs[i].used && (wd->irqs[i].sum_60s > 0U || wd->irqs[i].last_rate_s > 0U)) {
            irq_ord[irq_cnt++] = i;
        }
    }
    for (i = 0U; i < irq_cnt && i < 8U; i++) {
        size_t best = i;
        for (j = i + 1U; j < irq_cnt; j++) {
            if (wd->irqs[irq_ord[j]].sum_60s > wd->irqs[irq_ord[best]].sum_60s) {
                best = j;
            }
        }
        if (best != i) {
            size_t tmp = irq_ord[i];
            irq_ord[i] = irq_ord[best];
            irq_ord[best] = tmp;
        }
    }

    /* Sort wakeup sources by 60s event delta descending */
    for (i = 0U; i < WD_MAX_SRCS; i++) {
        if (wd->srcs[i].used) {
            src_ord[src_cnt++] = i;
        }
    }
    for (i = 0U; i < src_cnt && i < 8U; i++) {
        size_t best = i;
        for (j = i + 1U; j < src_cnt; j++) {
            if (wd->srcs[src_ord[j]].sum_events_60s > wd->srcs[src_ord[best]].sum_events_60s) {
                best = j;
            }
        }
        if (best != i) {
            size_t tmp = src_ord[i];
            src_ord[i] = src_ord[best];
            src_ord[best] = tmp;
        }
    }

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
        "{\"ok\":true,\"status\":\"%s\",\"storm_active\":%s,\"storm_count\":%u,"
        "\"tick_cnt\":%u,\"irq_rate_now\":%u,\"irq_rate_baseline\":%.1f,\"alerts\":[",
        status_str,
        wd->storm_active ? "true" : "false",
        (unsigned int)wd->storm_count,
        (unsigned int)wd->tick_cnt,
        (unsigned int)wd->irq_rate_now,
        wd->irq_rate_baseline);

    for (i = 0U; i < wd->alert_cnt; i++) {
        const struct lpos_wd_alert *a = &wd->alerts[i];
        char t_esc[64], s_esc[192], g_esc[192];
        lpos_json_escape(a->target, t_esc, sizeof(t_esc));
        lpos_json_escape(a->summary_zh, s_esc, sizeof(s_esc));
        lpos_json_escape(a->suggestion_zh, g_esc, sizeof(g_esc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"type\":\"%s\",\"severity\":\"%s\",\"target\":\"%s\","
            "\"observed\":%.1f,\"baseline\":%.1f,\"ratio\":%.2f,"
            "\"summary_zh\":\"%s\",\"suggestion_zh\":\"%s\"}",
            (i == 0U) ? "" : ",",
            a->type, a->severity, t_esc,
            a->observed, a->baseline, a->ratio,
            s_esc, g_esc);
    }

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "],\"top_irqs\":[");
    for (i = 0U; i < irq_cnt && i < 6U; i++) {
        const struct lpos_wd_irq_track *t = &wd->irqs[irq_ord[i]];
        char n_esc[80];
        lpos_json_escape(t->name, n_esc, sizeof(n_esc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"irq\":\"%s\",\"name\":\"%s\",\"rate_s\":%u,\"delta_60s\":%u}",
            (i == 0U) ? "" : ",",
            t->irq_id, n_esc,
            (unsigned int)t->last_rate_s,
            (unsigned int)t->sum_60s);
    }

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "],\"top_wakeup_sources\":[");
    for (i = 0U; i < src_cnt && i < 6U; i++) {
        const struct lpos_wd_src_track *t = &wd->srcs[src_ord[i]];
        char n_esc[80];
        double base = (t->baseline_60s >= 6.0) ? t->baseline_60s : 6.0;
        lpos_json_escape(t->name, n_esc, sizeof(n_esc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"name\":\"%s\",\"delta_events_60s\":%u,\"delta_wakeups_60s\":%u,"
            "\"baseline_60s\":%.1f,\"ratio\":%.2f,\"total_time_ms\":%llu}",
            (i == 0U) ? "" : ",",
            n_esc,
            (unsigned int)t->sum_events_60s,
            (unsigned int)t->sum_wakeups_60s,
            base,
            (double)t->sum_events_60s / base,
            (unsigned long long)t->total_time_ms);
    }

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "]}\n");
    return (off < cap) ? off : (cap - 1U);
}
