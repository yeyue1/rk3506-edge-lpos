/* SPDX-License-Identifier: MIT */
#include "kernel_evidence.h"
#include "lpos_core.h"
#include "lpos_hal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int read_suspend_stats(struct lpos_evidence *ev)
{
    FILE *fp = fopen("/sys/kernel/debug/suspend_stats", "r");
    char line[160];
    int ok = 0;

    if (!fp) {
        return 0;
    }
    ev->suspend_success = 0U;
    ev->suspend_fail    = 0U;
    ev->last_failed_dev[0] = '\0';
    ev->failed_wakeup_source[0] = '\0';
    while (fgets(line, sizeof(line), fp)) {
        unsigned int v = 0U;
        if (sscanf(line, "success: %u", &v) == 1) {
            ev->suspend_success = v;
            ok = 1;
        } else if (sscanf(line, "fail: %u", &v) == 1) {
            ev->suspend_fail = v;
            ok = 1;
        } else if (strncmp(line, "last_failed_dev:", 16) == 0) {
            char *p = line + 16;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            sscanf(p, "%63s", ev->last_failed_dev);
            ok = 1;
        } else if (strncmp(line, "failed_wakeup_source:", 21) == 0) {
            char *p = line + 21;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            sscanf(p, "%47s", ev->failed_wakeup_source);
            ok = 1;
        }
    }
    fclose(fp);
    return ok;
}

static int read_proc_stat(struct lpos_evidence *ev)
{
    FILE *fp = fopen("/proc/stat", "r");
    char line[256];
    unsigned long long u = 0, n = 0, s = 0, id = 0, iow = 0,
                       irq = 0, sirq = 0, st = 0;
    int ok = 0;

    if (!fp) {
        return 0;
    }
    if (fgets(line, sizeof(line), fp)) {
        if (sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &u, &n, &s, &id, &iow, &irq, &sirq, &st) >= 4) {
            ev->cpu_idle_jiffies = id + iow;
            ev->cpu_total_jiffies = u + n + s + id + iow + irq + sirq + st;
            ok = 1;
        }
    }
    fclose(fp);
    return ok;
}

static int read_softirqs(struct lpos_evidence *ev)
{
    FILE *fp = fopen("/proc/softirqs", "r");
    char line[320];
    uint64_t sum = 0ULL;
    int ok = 0;

    if (!fp) {
        return 0;
    }
    while (fgets(line, sizeof(line), fp)) {
        char *colon = strchr(line, ':');
        char *p;
        if (!colon) {
            continue;
        }
        p = colon + 1;
        while (*p) {
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (!isdigit((unsigned char)*p)) {
                break;
            }
            sum += (uint64_t)strtoull(p, &p, 10);
        }
        ok = 1;
    }
    fclose(fp);
    ev->softirq_total = sum;
    return ok;
}

/* Cumulative time_in_state vector from the previous evidence sample, kept so
 * the guard can see per-OPP residency deltas over the last window rather than
 * an instantaneous cpufreq read. */
static struct lpos_cpufreq_op g_prev_res[LPOS_MAX_EM_STATES];
static uint32_t g_prev_res_n;

static int read_time_in_state(struct lpos_evidence *ev)
{
    struct lpos_cpufreq_op ops[LPOS_MAX_EM_STATES];
    size_t n = 0U;
    uint32_t i, k;
    int ok;

    ev->top_freq_khz = 0U;
    ev->top_freq_residency_10ms = 0ULL;
    ev->total_residency_10ms = 0ULL;
    ev->top_freq_residency_x1000 = 0U;
    ev->win_res_n = 0U;
    ev->win_res_total_ticks = 0ULL;

    ok = (lpos_hal_read_cpufreq_residency(ops, LPOS_MAX_EM_STATES, &n) == 0) && (n > 0U);
    for (i = 0U; i < n; i++) {
        uint64_t prev = 0ULL;

        ev->total_residency_10ms += ops[i].residency_10ms;
        if (ops[i].freq_khz > ev->top_freq_khz) {
            ev->top_freq_khz = ops[i].freq_khz;
            ev->top_freq_residency_10ms = ops[i].residency_10ms;
        }

        for (k = 0U; k < g_prev_res_n; k++) {
            if (g_prev_res[k].freq_khz == ops[i].freq_khz) {
                prev = g_prev_res[k].residency_10ms;
                break;
            }
        }
        if (ops[i].residency_10ms >= prev) {
            ev->win_res[ev->win_res_n].freq_khz = ops[i].freq_khz;
            ev->win_res[ev->win_res_n].residency_10ms =
                ops[i].residency_10ms - prev;
            ev->win_res_total_ticks += ev->win_res[ev->win_res_n].residency_10ms;
            ev->win_res_n++;
        }
    }
    if (ev->total_residency_10ms > 0ULL) {
        ev->top_freq_residency_x1000 =
            (uint32_t)(ev->top_freq_residency_10ms * 1000ULL /
                        ev->total_residency_10ms);
    }

    /* Cache the cumulative vector for the next window's delta computation. */
    g_prev_res_n = n;
    for (i = 0U; i < n; i++) {
        g_prev_res[i] = ops[i];
    }
    return ok;
}

static int read_thermal(int64_t *out_mc)
{
    int64_t v = 0;
    if (lpos_read_i64("/sys/class/thermal/thermal_zone0/temp", &v) == 0) {
        *out_mc = v;
        return 1;
    }
    return 0;
}

void kernel_evidence_init(struct lpos_evidence *ev)
{
    if (!ev) {
        return;
    }
    memset(ev, 0, sizeof(*ev));
    ev->temp_mc = 0;
}

int kernel_evidence_sample(struct lpos_evidence *ev, uint64_t now_ms)
{
    uint32_t prev_success, prev_fail;
    uint64_t prev_idle, prev_total, prev_softirq;
    uint64_t dt_ms;
    int any = 0;

    if (!ev) {
        return -1;
    }

    prev_success = ev->suspend_success;
    prev_fail    = ev->suspend_fail;
    prev_idle    = ev->cpu_idle_jiffies;
    prev_total   = ev->cpu_total_jiffies;
    prev_softirq = ev->softirq_total;

    any |= read_suspend_stats(ev);
    any |= read_proc_stat(ev);
    any |= read_softirqs(ev);
    any |= read_time_in_state(ev);
    (void)read_thermal(&ev->temp_mc);

    ev->susp_ok_delta = (ev->suspend_success >= prev_success)
                         ? (ev->suspend_success - prev_success) : 0U;
    ev->susp_fail_delta = (ev->suspend_fail >= prev_fail)
                           ? (ev->suspend_fail - prev_fail) : 0U;
    ev->idle_delta_jiffies = (ev->cpu_idle_jiffies >= prev_idle)
                             ? (ev->cpu_idle_jiffies - prev_idle) : 0ULL;
    ev->total_delta_jiffies = (ev->cpu_total_jiffies >= prev_total)
                              ? (ev->cpu_total_jiffies - prev_total) : 0ULL;

    if (ev->total_delta_jiffies > 0ULL) {
        ev->idle_frac_x1000 =
            (uint32_t)(ev->idle_delta_jiffies * 1000ULL / ev->total_delta_jiffies);
    } else if (ev->prev_ms == 0ULL) {
        ev->idle_frac_x1000 = 0U;
    }
    /* keep previous idle fraction when the interval had no jiffy advancement */

    dt_ms = (ev->prev_ms > 0ULL && now_ms > ev->prev_ms)
            ? (now_ms - ev->prev_ms) : 1000ULL;
    if (dt_ms > 60000ULL) {
        dt_ms = 60000ULL;
    }
    {
        uint64_t d_sir = (ev->softirq_total >= prev_softirq)
                         ? (ev->softirq_total - prev_softirq) : 0ULL;
        ev->softirq_rate_s = (uint32_t)(d_sir * 1000ULL / dt_ms);
    }

    ev->available = any ? 1 : 0;
    ev->prev_ms   = now_ms;
    return ev->available;
}

void kernel_evidence_format_json(const struct lpos_evidence *ev, char *buf, size_t cap)
{
    char dev_esc[80];
    char wsrc_esc[64];

    if (!buf || cap == 0U) {
        return;
    }
    if (!ev) {
        snprintf(buf, cap, "{\"available\":false}");
        return;
    }
    lpos_json_escape(ev->last_failed_dev, dev_esc, sizeof(dev_esc));
    lpos_json_escape(ev->failed_wakeup_source, wsrc_esc, sizeof(wsrc_esc));

    snprintf(buf, cap,
        "{\"available\":%s,\"suspend_success\":%u,\"suspend_fail\":%u,"
        "\"susp_ok_delta\":%u,\"susp_fail_delta\":%u,"
        "\"last_failed_dev\":\"%s\",\"failed_wakeup_source\":\"%s\","
        "\"idle_frac_x1000\":%u,\"softirq_rate_s\":%u,"
        "\"top_freq_khz\":%u,\"top_freq_residency_x1000\":%u,\"temp_mc\":%lld}",
        ev->available ? "true" : "false",
        (unsigned int)ev->suspend_success,
        (unsigned int)ev->suspend_fail,
        (unsigned int)ev->susp_ok_delta,
        (unsigned int)ev->susp_fail_delta,
        dev_esc, wsrc_esc,
        (unsigned int)ev->idle_frac_x1000,
        (unsigned int)ev->softirq_rate_s,
        (unsigned int)ev->top_freq_khz,
        (unsigned int)ev->top_freq_residency_x1000,
        (long long)ev->temp_mc);
}
