/* SPDX-License-Identifier: MIT */
#include "job_scheduler.h"
#include "lpos_core.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

void job_sched_init(struct lpos_job_sched *js)
{
    if (!js) {
        return;
    }
    memset(js, 0, sizeof(*js));
}

int job_sched_add(struct lpos_job_sched *js, const char *name,
                  uint32_t interval_s, uint32_t flex_s,
                  const char *action, uint64_t now_ms)
{
    uint32_t i;
    int free_idx = -1;
    struct lpos_job *slot = NULL;
    uint64_t int_ms;
    uint64_t flx_ms;

    if (!js || !name || name[0] == '\0') {
        return -EINVAL;
    }
    if (interval_s < 5U) {
        interval_s = 5U;
    }
    if (interval_s > 86400U) {
        interval_s = 86400U;
    }
    if (flex_s > interval_s) {
        flex_s = interval_s;
    }

    for (i = 0U; i < LPOS_MAX_JOBS; i++) {
        if (js->jobs[i].active && strcmp(js->jobs[i].name, name) == 0) {
            slot = &js->jobs[i];
            break;
        }
        if (!js->jobs[i].active && free_idx < 0) {
            free_idx = (int)i;
        }
    }
    if (!slot) {
        if (free_idx < 0) {
            return -ENOSPC;
        }
        slot = &js->jobs[free_idx];
        memset(slot, 0, sizeof(*slot));
    }

    int_ms = (uint64_t)interval_s * 1000ULL;
    flx_ms = (uint64_t)flex_s * 1000ULL;

    slot->active           = 1;
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    snprintf(slot->action, sizeof(slot->action), "%s",
             (action && action[0] != '\0') ? action : "sys_audit");
    slot->interval_s       = interval_s;
    slot->flex_s           = flex_s;
    slot->next_deadline_ms = now_ms + int_ms;
    slot->next_earliest_ms = (slot->next_deadline_ms >= flx_ms)
                             ? (slot->next_deadline_ms - flx_ms)
                             : now_ms;
    return 0;
}

int job_sched_del(struct lpos_job_sched *js, const char *name)
{
    uint32_t i;

    if (!js || !name || name[0] == '\0') {
        return -EINVAL;
    }
    for (i = 0U; i < LPOS_MAX_JOBS; i++) {
        if (js->jobs[i].active && strcmp(js->jobs[i].name, name) == 0) {
            memset(&js->jobs[i], 0, sizeof(js->jobs[i]));
            return 0;
        }
    }
    return -ENOENT;
}

void job_sched_reset_stats(struct lpos_job_sched *js, uint64_t now_ms)
{
    uint32_t i;

    if (!js) {
        return;
    }
    js->total_batches    = 0U;
    js->total_job_runs   = 0U;
    js->coalesced_saved  = 0U;
    js->maint_batches    = 0U;
    js->overdue_runs     = 0U;
    js->exec_ok          = 0U;
    js->exec_fail        = 0U;
    js->last_batch_ms    = 0ULL;
    js->last_batch_jobs[0] = '\0';

    for (i = 0U; i < LPOS_MAX_JOBS; i++) {
        if (js->jobs[i].active) {
            uint64_t int_ms = (uint64_t)js->jobs[i].interval_s * 1000ULL;
            uint64_t flx_ms = (uint64_t)js->jobs[i].flex_s * 1000ULL;
            js->jobs[i].run_count        = 0U;
            js->jobs[i].coalesced_runs   = 0U;
            js->jobs[i].last_run_ms      = 0ULL;
            js->jobs[i].next_deadline_ms = now_ms + int_ms;
            js->jobs[i].next_earliest_ms = (js->jobs[i].next_deadline_ms >= flx_ms)
                                           ? (js->jobs[i].next_deadline_ms - flx_ms)
                                           : now_ms;
        }
    }
}

uint32_t job_sched_active_count(const struct lpos_job_sched *js)
{
    uint32_t i;
    uint32_t cnt = 0U;

    if (!js) {
        return 0U;
    }
    for (i = 0U; i < LPOS_MAX_JOBS; i++) {
        if (js->jobs[i].active) {
            cnt++;
        }
    }
    return cnt;
}

int job_sched_next_deadline_ms(const struct lpos_job_sched *js, uint64_t now_boot_ms,
                               int64_t *rem_ms_out)
{
    uint32_t i;
    int found = 0;
    int64_t min_rem_ms = 0;

    if (rem_ms_out) {
        *rem_ms_out = 0;
    }
    if (!js) {
        return 0;
    }
    for (i = 0U; i < LPOS_MAX_JOBS; i++) {
        int64_t rem;
        if (!js->jobs[i].active) {
            continue;
        }
        rem = (int64_t)js->jobs[i].next_deadline_ms - (int64_t)now_boot_ms;
        if (!found || rem < min_rem_ms) {
            min_rem_ms = rem;
            found = 1;
        }
    }
    if (!found) {
        return 0;
    }
    if (rem_ms_out) {
        *rem_ms_out = min_rem_ms;
    }
    return 1;
}

uint32_t job_sched_next_deadline_s(const struct lpos_job_sched *js, uint64_t now_boot_ms)
{
    int64_t rem_ms = 0;
    if (!job_sched_next_deadline_ms(js, now_boot_ms, &rem_ms) || rem_ms <= 0) {
        return 0U;
    }
    return (uint32_t)(((uint64_t)rem_ms + 999ULL) / 1000ULL);
}

uint32_t job_sched_tick(struct lpos_job_sched *js, uint64_t now_ms,
                        enum lpos_job_tick_mode mode,
                        lpos_job_exec_cb cb, void *user_ctx,
                        char *ran_summary, size_t summary_cap)
{
    uint32_t i;
    int any_deadline = 0;
    int any_eligible = 0;
    int any_active   = 0;
    uint32_t ran_cnt = 0U;
    size_t off = 0U;
    char names_buf[160];

    if (ran_summary && summary_cap > 0U) {
        ran_summary[0] = '\0';
    }
    if (!js) {
        return 0U;
    }

    for (i = 0U; i < LPOS_MAX_JOBS; i++) {
        if (!js->jobs[i].active) {
            continue;
        }
        any_active = 1;
        if (now_ms >= js->jobs[i].next_deadline_ms) {
            any_deadline = 1;
        }
        if (now_ms >= js->jobs[i].next_earliest_ms) {
            any_eligible = 1;
        }
    }

    if (!any_active) {
        return 0U;
    }
    if (mode == JOB_TICK_NORMAL && !any_deadline) {
        return 0U;
    }
    if (mode == JOB_TICK_MAINT && !any_eligible) {
        return 0U;
    }

    names_buf[0] = '\0';
    for (i = 0U; i < LPOS_MAX_JOBS; i++) {
        struct lpos_job *jb = &js->jobs[i];
        int run_it = 0;

        if (!jb->active) {
            continue;
        }
        if (mode == JOB_TICK_FORCE_DUE) {
            /* If any job is already inside flex window, run all eligible; else coalesce all active */
            run_it = any_eligible ? (now_ms >= jb->next_earliest_ms) : 1;
        } else {
            run_it = (now_ms >= jb->next_earliest_ms);
        }

        if (!run_it) {
            continue;
        }

        /* Count overdue executions (e.g. woke up after deadline elapsed during deep sleep) */
        if (now_ms > jb->next_deadline_ms) {
            js->overdue_runs++;
        }
        /* Count piggybacked runs (ran early inside flex window or batched after the 1st job) */
        if (now_ms < jb->next_deadline_ms || ran_cnt > 0U || mode == JOB_TICK_MAINT) {
            jb->coalesced_runs++;
        }
        jb->run_count++;
        jb->last_run_ms = now_ms;

        {
            uint64_t int_ms = (uint64_t)jb->interval_s * 1000ULL;
            uint64_t flx_ms = (uint64_t)jb->flex_s * 1000ULL;
            jb->next_deadline_ms = now_ms + int_ms;
            jb->next_earliest_ms = (jb->next_deadline_ms >= flx_ms)
                                   ? (jb->next_deadline_ms - flx_ms)
                                   : now_ms;
        }

        if (cb) {
            if (cb(jb, user_ctx) == 0) {
                js->exec_ok++;
            } else {
                js->exec_fail++;
            }
        } else {
            js->exec_ok++;
        }

        off += (size_t)snprintf(names_buf + off,
                                (off < sizeof(names_buf)) ? (sizeof(names_buf) - off) : 0U,
                                "%s%s", (ran_cnt == 0U) ? "" : "+", jb->name);
        ran_cnt++;
    }

    if (ran_cnt > 0U) {
        js->total_batches++;
        js->total_job_runs += ran_cnt;
        if (ran_cnt > 1U) {
            js->coalesced_saved += (ran_cnt - 1U);
        }
        if (mode == JOB_TICK_MAINT) {
            js->maint_batches++;
        }
        js->last_batch_ms = now_ms;
        snprintf(js->last_batch_jobs, sizeof(js->last_batch_jobs), "%s", names_buf);
        if (ran_summary && summary_cap > 0U) {
            snprintf(ran_summary, summary_cap, "%s", names_buf);
        }
    }
    return ran_cnt;
}

size_t job_sched_format_stats_json(const struct lpos_job_sched *js,
                                   char *buf, size_t cap)
{
    uint32_t active = job_sched_active_count(js);
    double saving_pct = 0.0;
    char esc_last[192];
    int n;

    if (js->total_job_runs > 0U) {
        saving_pct = ((double)js->coalesced_saved * 100.0) / (double)js->total_job_runs;
    }
    lpos_json_escape(js->last_batch_jobs, esc_last, sizeof(esc_last));
    n = snprintf(buf, cap,
        "{\"ok\":true,\"active_jobs\":%u,\"total_batches\":%u,"
        "\"total_job_runs\":%u,\"coalesced_saved\":%u,\"maint_batches\":%u,"
        "\"overdue_runs\":%u,\"exec_ok\":%u,\"exec_fail\":%u,"
        "\"wakeup_saving_pct\":%.1f,\"last_batch_jobs\":\"%s\"}",
        (unsigned int)active,
        (unsigned int)js->total_batches,
        (unsigned int)js->total_job_runs,
        (unsigned int)js->coalesced_saved,
        (unsigned int)js->maint_batches,
        (unsigned int)js->overdue_runs,
        (unsigned int)js->exec_ok,
        (unsigned int)js->exec_fail,
        saving_pct,
        esc_last);
    return (n > 0 && (size_t)n < cap) ? (size_t)n : (cap - 1U);
}

size_t job_sched_format_list_json(const struct lpos_job_sched *js, uint64_t now_ms,
                                  char *buf, size_t cap)
{
    size_t off = 0U;
    uint32_t i;
    int first = 1;
    double saving_pct = 0.0;
    char esc_last[192];

    if (js->total_job_runs > 0U) {
        saving_pct = ((double)js->coalesced_saved * 100.0) / (double)js->total_job_runs;
    }
    lpos_json_escape(js->last_batch_jobs, esc_last, sizeof(esc_last));

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
        "{\"ok\":true,\"active_jobs\":%u,\"total_batches\":%u,"
        "\"total_job_runs\":%u,\"coalesced_saved\":%u,\"maint_batches\":%u,"
        "\"overdue_runs\":%u,\"exec_ok\":%u,\"exec_fail\":%u,"
        "\"wakeup_saving_pct\":%.1f,\"last_batch_jobs\":\"%s\",\"jobs\":[",
        (unsigned int)job_sched_active_count(js),
        (unsigned int)js->total_batches,
        (unsigned int)js->total_job_runs,
        (unsigned int)js->coalesced_saved,
        (unsigned int)js->maint_batches,
        (unsigned int)js->overdue_runs,
        (unsigned int)js->exec_ok,
        (unsigned int)js->exec_fail,
        saving_pct,
        esc_last);

    for (i = 0U; i < LPOS_MAX_JOBS; i++) {
        const struct lpos_job *jb = &js->jobs[i];
        char n_esc[64], a_esc[64];
        uint64_t rem_dl_ms;
        uint64_t rem_el_ms;
        uint64_t ov_ms;

        if (!jb->active) {
            continue;
        }
        lpos_json_escape(jb->name, n_esc, sizeof(n_esc));
        lpos_json_escape(jb->action, a_esc, sizeof(a_esc));
        rem_dl_ms = (jb->next_deadline_ms > now_ms) ? (jb->next_deadline_ms - now_ms) : 0ULL;
        rem_el_ms = (jb->next_earliest_ms > now_ms) ? (jb->next_earliest_ms - now_ms) : 0ULL;
        ov_ms     = (now_ms > jb->next_deadline_ms) ? (now_ms - jb->next_deadline_ms) : 0ULL;

        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"name\":\"%s\",\"action\":\"%s\",\"interval_s\":%u,\"flex_s\":%u,"
            "\"in_flex\":%s,\"next_earliest_ms\":%llu,\"next_deadline_ms\":%llu,"
            "\"overdue_ms\":%llu,\"run_count\":%u,\"coalesced_runs\":%u}",
            first ? "" : ",",
            n_esc, a_esc,
            (unsigned int)jb->interval_s,
            (unsigned int)jb->flex_s,
            (rem_el_ms == 0ULL) ? "true" : "false",
            (unsigned long long)rem_el_ms,
            (unsigned long long)rem_dl_ms,
            (unsigned long long)ov_ms,
            (unsigned int)jb->run_count,
            (unsigned int)jb->coalesced_runs);
        first = 0;
    }

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "]}\n");
    return (off < cap) ? off : (cap - 1U);
}

uint32_t lpos_doze_next_backoff_s(uint32_t cur_s, uint32_t min_s, uint32_t max_s)
{
    uint32_t next_s;

    if (min_s < 4U) {
        min_s = 4U;
    }
    if (max_s < min_s) {
        max_s = min_s;
    }
    if (cur_s < min_s) {
        return min_s;
    }
    /* Exponential growth (~1.5x + 1s): e.g. 6 -> 10 -> 14 (capped at max_s) */
    next_s = (cur_s * 3U) / 2U + 1U;
    if (next_s <= cur_s) {
        next_s = cur_s + 1U;
    }
    if (next_s > max_s) {
        next_s = max_s;
    }
    return next_s;
}
