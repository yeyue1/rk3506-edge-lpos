/* SPDX-License-Identifier: MIT */
#include "batterystats.h"
#include "lpos_core.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Dead processes absent from /proc for longer than this are reclaimed instead of
 * lingering in the attribution table until a slot is needed. */
#define BS_STALE_MS (120000U)

void batterystats_init(struct lpos_batterystats *bs, uint64_t now_ms)
{
    long hz;

    if (!bs) {
        return;
    }
    memset(bs, 0, sizeof(*bs));
    hz = sysconf(_SC_CLK_TCK);
    bs->clk_tck         = (hz > 0L) ? hz : 100L;
    bs->window_start_ms = now_ms;
    bs->last_sample_ms  = now_ms;
}

void batterystats_reset(struct lpos_batterystats *bs, uint64_t now_ms)
{
    batterystats_init(bs, now_ms);
}

static int read_proc_stat(int pid, char *comm_out, size_t comm_cap, uint64_t *ticks_out)
{
    char path[64];
    char line[512];
    FILE *fp;
    char *lp;
    char *rp;
    unsigned long long utime = 0ULL, stime = 0ULL;
    char st_ch = '?';

    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    fp = fopen(path, "r");
    if (!fp) {
        return -1;
    }
    if (!fgets(line, sizeof(line), fp)) {
        fclose(fp);
        return -1;
    }
    fclose(fp);

    lp = strchr(line, '(');
    rp = strrchr(line, ')');
    if (!lp || !rp || rp <= lp) {
        return -1;
    }
    {
        size_t len = (size_t)(rp - lp - 1);
        if (len >= comm_cap) {
            len = comm_cap - 1U;
        }
        memcpy(comm_out, lp + 1, len);
        comm_out[len] = '\0';
    }
    /* Fields after ')': 3=state, 4..13=10 fields, 14=utime, 15=stime */
    if (sscanf(rp + 2,
               "%c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu %llu",
               &st_ch, &utime, &stime) != 3) {
        return -1;
    }
    (void)st_ch;
    *ticks_out = (uint64_t)(utime + stime);
    return 0;
}

static void read_proc_status(int pid, uint32_t *rss_kb_out, uint64_t *ctxt_out)
{
    char path[64];
    char line[160];
    FILE *fp;
    uint32_t rss = 0U;
    uint64_t vol = 0ULL, nonvol = 0ULL;

    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    fp = fopen(path, "r");
    if (!fp) {
        *rss_kb_out = 0U;
        *ctxt_out   = 0ULL;
        return;
    }
    while (fgets(line, sizeof(line), fp)) {
        unsigned long long v = 0ULL;
        if (strncmp(line, "VmRSS:", 6) == 0) {
            if (sscanf(line + 6, "%llu", &v) == 1) {
                rss = (uint32_t)v;
            }
        } else if (strncmp(line, "voluntary_ctxt_switches:", 24) == 0) {
            if (sscanf(line + 24, "%llu", &v) == 1) {
                vol = (uint64_t)v;
            }
        } else if (strncmp(line, "nonvoluntary_ctxt_switches:", 27) == 0) {
            if (sscanf(line + 27, "%llu", &v) == 1) {
                nonvol = (uint64_t)v;
            }
        }
    }
    fclose(fp);
    *rss_kb_out = rss;
    *ctxt_out   = vol + nonvol;
}

static struct lpos_pid_energy *find_or_alloc_pid(struct lpos_batterystats *bs,
                                                 int pid, const char *comm,
                                                 uint64_t now_ms)
{
    size_t i;
    int free_idx = -1;
    int victim_idx = -1;
    double min_e = 1e18;

    for (i = 0U; i < BS_MAX_PROCS; i++) {
        if (bs->procs[i].used && bs->procs[i].pid == pid) {
            /* Update comm in place (e.g. Linux kworker threads rotate workqueue names on same PID) */
            snprintf(bs->procs[i].comm, sizeof(bs->procs[i].comm), "%s", comm);
            return &bs->procs[i];
        }
        if (!bs->procs[i].used && free_idx < 0) {
            free_idx = (int)i;
        }
    }
    if (free_idx >= 0) {
        struct lpos_pid_energy *e = &bs->procs[free_idx];
        memset(e, 0, sizeof(*e));
        e->used = 1;
        e->pid  = pid;
        snprintf(e->comm, sizeof(e->comm), "%s", comm);
        e->last_seen_ms = now_ms;
        return e;
    }
    /* Evict dead lowest-energy entry if full */
    for (i = 0U; i < BS_MAX_PROCS; i++) {
        if (!bs->procs[i].alive && bs->procs[i].energy_mj < min_e) {
            min_e = bs->procs[i].energy_mj;
            victim_idx = (int)i;
        }
    }
    if (victim_idx >= 0) {
        struct lpos_pid_energy *e = &bs->procs[victim_idx];
        memset(e, 0, sizeof(*e));
        e->used = 1;
        e->pid  = pid;
        snprintf(e->comm, sizeof(e->comm), "%s", comm);
        e->last_seen_ms = now_ms;
        return e;
    }
    return NULL;
}

static void track_wakelocks_from_json(struct lpos_batterystats *bs,
                                      const char *power_json, uint64_t dt_ms)
{
    const char *p;

    if (!power_json || power_json[0] == '\0') {
        return;
    }
    p = strstr(power_json, "\"wakelocks\":[");
    if (!p) {
        return;
    }
    p += 13;
    while (*p && *p != ']') {
        const char *nk = strstr(p, "\"name\":\"");
        const char *end_arr = strchr(p, ']');
        char wname[48];
        size_t n = 0U;
        size_t i;
        int free_idx = -1;
        int found = 0;

        if (!nk || (end_arr && nk > end_arr)) {
            break;
        }
        nk += 8;
        while (*nk && *nk != '"' && n + 1U < sizeof(wname)) {
            wname[n++] = *nk++;
        }
        wname[n] = '\0';
        p = (*nk == '"') ? (nk + 1) : nk;
        if (wname[0] == '\0') {
            continue;
        }
        for (i = 0U; i < BS_MAX_WAKELOCKS; i++) {
            if (bs->wls[i].used && strcmp(bs->wls[i].name, wname) == 0) {
                bs->wls[i].total_hold_ms += dt_ms;
                bs->wls[i].active_ticks++;
                found = 1;
                break;
            }
            if (!bs->wls[i].used && free_idx < 0) {
                free_idx = (int)i;
            }
        }
        if (!found && free_idx >= 0) {
            memset(&bs->wls[free_idx], 0, sizeof(bs->wls[free_idx]));
            bs->wls[free_idx].used = 1;
            snprintf(bs->wls[free_idx].name, sizeof(bs->wls[free_idx].name), "%s", wname);
            bs->wls[free_idx].total_hold_ms = dt_ms;
            bs->wls[free_idx].active_ticks  = 1U;
        }
    }
}

void batterystats_sample(struct lpos_batterystats *bs, uint64_t now_ms,
                         uint32_t power_mw_est, uint32_t base_mw,
                         const char *power_json)
{
    DIR *d;
    struct dirent *de;
    uint64_t dt_ms;
    uint64_t raw_dt_ms;
    uint64_t delta_ticks[BS_MAX_PROCS];
    uint64_t sum_delta = 0ULL;
    size_t i;
    double dyn_mj;
    double base_mj;
    int stale_gap;

    if (!bs) {
        return;
    }
    raw_dt_ms = (now_ms > bs->last_sample_ms) ? (now_ms - bs->last_sample_ms) : 1000ULL;
    /* A gap longer than 30s (daemon stalled, slept, or rebooted) must NOT be
     * folded into one second of energy attribution: skip the energy/wakelock
     * bookkeeping for this outlier interval while refreshing per-process prev
     * counters in the scan below, so the next sample diffs cleanly. */
    stale_gap = (raw_dt_ms > 30000ULL);
    dt_ms = stale_gap ? 1000ULL : raw_dt_ms;
    bs->last_sample_ms = now_ms;
    bs->sample_ticks++;

    memset(delta_ticks, 0, sizeof(delta_ticks));
    for (i = 0U; i < BS_MAX_PROCS; i++) {
        bs->procs[i].alive = 0;
        bs->procs[i].last_cpu_pct_x10 = 0U;
    }

    d = opendir("/proc");
    if (d) {
        while ((de = readdir(d)) != NULL) {
            int pid;
            char comm[32];
            uint64_t ticks = 0ULL;
            uint32_t rss_kb = 0U;
            uint64_t ctxt = 0ULL;
            struct lpos_pid_energy *e;
            size_t idx;

            if (!isdigit((unsigned char)de->d_name[0])) {
                continue;
            }
            pid = atoi(de->d_name);
            if (pid <= 0) {
                continue;
            }
            if (read_proc_stat(pid, comm, sizeof(comm), &ticks) != 0) {
                continue;
            }
            read_proc_status(pid, &rss_kb, &ctxt);

            e = find_or_alloc_pid(bs, pid, comm, now_ms);
            if (!e) {
                continue;
            }
            idx = (size_t)(e - &bs->procs[0]);
            e->alive = 1;
            e->vm_rss_kb = rss_kb;
            e->last_seen_ms = now_ms;

            if (e->prev_cpu_ticks > 0ULL && ticks >= e->prev_cpu_ticks) {
                uint64_t dt = ticks - e->prev_cpu_ticks;
                delta_ticks[idx] = dt;
                sum_delta += dt;
                e->total_cpu_ms += (dt * 1000ULL) / (uint64_t)bs->clk_tck;
                if (dt_ms > 0ULL) {
                    uint64_t cpu_ms_slice = (dt * 1000ULL) / (uint64_t)bs->clk_tck;
                    e->last_cpu_pct_x10 = (uint32_t)((cpu_ms_slice * 1000ULL) / dt_ms);
                }
            } else if (e->prev_cpu_ticks == 0ULL && bs->sample_ticks > 1U &&
                       ticks > 0ULL && rss_kb > 0U) {
                /* Newly spawned userspace process (e.g. lpos_bench) already accumulated ticks */
                delta_ticks[idx] = ticks;
                sum_delta += ticks;
                e->total_cpu_ms += (ticks * 1000ULL) / (uint64_t)bs->clk_tck;
                if (dt_ms > 0ULL) {
                    uint64_t cpu_ms_slice = (ticks * 1000ULL) / (uint64_t)bs->clk_tck;
                    e->last_cpu_pct_x10 = (uint32_t)((cpu_ms_slice * 1000ULL) / dt_ms);
                }
            }
            e->prev_cpu_ticks = ticks;

            if (e->prev_ctxt > 0ULL && ctxt >= e->prev_ctxt) {
                e->total_ctxt += (ctxt - e->prev_ctxt);
            }
            e->prev_ctxt = ctxt;
        }
        closedir(d);
    }

    /* Reclaim slots belonging to long-gone processes so the attribution table
     * does not accumulate dead entries across the uptime window. */
    for (i = 0U; i < BS_MAX_PROCS; i++) {
        if (bs->procs[i].used && !bs->procs[i].alive &&
            now_ms - bs->procs[i].last_seen_ms > BS_STALE_MS) {
            memset(&bs->procs[i], 0, sizeof(bs->procs[i]));
        }
    }

    /* Outlier interval: counters above are refreshed, but do not fold the gap
     * into the energy / wakelock attribution. */
    if (stale_gap) {
        return;
    }

    base_mj = (double)((power_mw_est < base_mw) ? power_mw_est : base_mw) * (double)dt_ms / 1000.0;
    dyn_mj  = (power_mw_est > base_mw)
              ? ((double)(power_mw_est - base_mw) * (double)dt_ms / 1000.0)
              : 0.0;

    bs->total_energy_mj += (base_mj + dyn_mj);
    bs->idle_energy_mj  += base_mj;

    bs->top_pid         = 0;
    bs->top_comm[0]     = '\0';
    bs->top_cpu_pct_x10 = 0U;

    if (sum_delta > 0ULL) {
        bs->cpu_energy_mj += dyn_mj;
        for (i = 0U; i < BS_MAX_PROCS; i++) {
            if (!bs->procs[i].used) {
                continue;
            }
            if (delta_ticks[i] > 0ULL) {
                double share = (double)delta_ticks[i] / (double)sum_delta;
                bs->procs[i].energy_mj += dyn_mj * share;
            }
            if (bs->procs[i].alive && bs->procs[i].last_cpu_pct_x10 > bs->top_cpu_pct_x10) {
                bs->top_cpu_pct_x10 = bs->procs[i].last_cpu_pct_x10;
                bs->top_pid         = bs->procs[i].pid;
                snprintf(bs->top_comm, sizeof(bs->top_comm), "%s", bs->procs[i].comm);
            }
        }
    } else {
        bs->idle_energy_mj += dyn_mj;
    }

    track_wakelocks_from_json(bs, power_json, dt_ms);
}

static size_t collect_sorted_indices(const struct lpos_batterystats *bs,
                                     size_t *order, size_t max_out)
{
    size_t cnt = 0U;
    size_t i, j;

    for (i = 0U; i < BS_MAX_PROCS; i++) {
        if (bs->procs[i].used && (bs->procs[i].energy_mj > 0.01 || bs->procs[i].total_cpu_ms > 0ULL)) {
            order[cnt++] = i;
        }
    }
    /* Simple selection sort descending by energy_mj */
    for (i = 0U; i < cnt && i < max_out; i++) {
        size_t best = i;
        for (j = i + 1U; j < cnt; j++) {
            if (bs->procs[order[j]].energy_mj > bs->procs[order[best]].energy_mj) {
                best = j;
            }
        }
        if (best != i) {
            size_t tmp = order[i];
            order[i] = order[best];
            order[best] = tmp;
        }
    }
    return (cnt < max_out) ? cnt : max_out;
}

size_t batterystats_format_compact_top(const struct lpos_batterystats *bs,
                                       size_t top_n, char *buf, size_t cap)
{
    size_t order[BS_MAX_PROCS];
    size_t n;
    size_t i;
    size_t off = 0U;

    if (top_n == 0U || top_n > 10U) {
        top_n = 5U;
    }
    n = collect_sorted_indices(bs, order, top_n);
    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "[");
    for (i = 0U; i < n; i++) {
        const struct lpos_pid_energy *e = &bs->procs[order[i]];
        char esc[64];
        lpos_json_escape(e->comm, esc, sizeof(esc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"pid\":%d,\"comm\":\"%s\",\"cpu_ms\":%llu,\"energy_mj\":%.2f,\"cpu_pct\":%.1f}",
            (i == 0U) ? "" : ",",
            e->pid, esc,
            (unsigned long long)e->total_cpu_ms,
            e->energy_mj,
            (double)e->last_cpu_pct_x10 / 10.0);
    }
    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "]");
    return (off < cap) ? off : (cap - 1U);
}

size_t batterystats_format_top_json(const struct lpos_batterystats *bs,
                                    size_t top_n, char *buf, size_t cap)
{
    size_t order[BS_MAX_PROCS];
    size_t n;
    size_t i;
    size_t off = 0U;
    uint64_t win_ms = (bs->last_sample_ms >= bs->window_start_ms)
                      ? (bs->last_sample_ms - bs->window_start_ms) : 0ULL;
    char diag_zh[220];
    char diag_esc[256];
    int wl_first = 1;

    if (top_n == 0U || top_n > 32U) {
        top_n = 12U;
    }
    n = collect_sorted_indices(bs, order, top_n);

    if (n > 0U) {
        const struct lpos_pid_energy *top = &bs->procs[order[0]];
        double share = (bs->cpu_energy_mj > 0.01)
                       ? ((top->energy_mj * 100.0) / bs->cpu_energy_mj) : 0.0;
        snprintf(diag_zh, sizeof(diag_zh),
                 "最高动态耗电进程: %s (PID %d), 占动态能耗 %.1f%% (%.1f mJ, CPU %llu ms)",
                 top->comm, top->pid, share, top->energy_mj,
                 (unsigned long long)top->total_cpu_ms);
    } else {
        snprintf(diag_zh, sizeof(diag_zh), "当前窗口系统处于低负载空闲状态，无异常高耗电进程");
    }
    lpos_json_escape(diag_zh, diag_esc, sizeof(diag_esc));

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
        "{\"ok\":true,\"window_s\":%.1f,\"sample_ticks\":%u,"
        "\"total_energy_mj\":%.2f,\"cpu_energy_mj\":%.2f,\"idle_energy_mj\":%.2f,"
        "\"diagnosis_zh\":\"%s\",\"wakelock_blame\":[",
        (double)win_ms / 1000.0,
        (unsigned int)bs->sample_ticks,
        bs->total_energy_mj,
        bs->cpu_energy_mj,
        bs->idle_energy_mj,
        diag_esc);

    for (i = 0U; i < BS_MAX_WAKELOCKS; i++) {
        if (!bs->wls[i].used) {
            continue;
        }
        char wesc[80];
        lpos_json_escape(bs->wls[i].name, wesc, sizeof(wesc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"name\":\"%s\",\"hold_ms\":%llu,\"ticks\":%u}",
            wl_first ? "" : ",",
            wesc,
            (unsigned long long)bs->wls[i].total_hold_ms,
            (unsigned int)bs->wls[i].active_ticks);
        wl_first = 0;
    }

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "],\"procs\":[");
    for (i = 0U; i < n; i++) {
        const struct lpos_pid_energy *e = &bs->procs[order[i]];
        char cesc[64];
        double pct = (bs->cpu_energy_mj > 0.01)
                     ? ((e->energy_mj * 100.0) / bs->cpu_energy_mj) : 0.0;
        lpos_json_escape(e->comm, cesc, sizeof(cesc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"pid\":%d,\"comm\":\"%s\",\"alive\":%s,\"cpu_ms\":%llu,"
            "\"cpu_pct\":%.1f,\"ctxt_switches\":%llu,\"vm_rss_kb\":%u,"
            "\"energy_mj\":%.2f,\"share_pct\":%.1f}",
            (i == 0U) ? "" : ",",
            e->pid, cesc,
            e->alive ? "true" : "false",
            (unsigned long long)e->total_cpu_ms,
            (double)e->last_cpu_pct_x10 / 10.0,
            (unsigned long long)e->total_ctxt,
            (unsigned int)e->vm_rss_kb,
            e->energy_mj,
            pct);
        if (off + 200U >= cap) {
            break;
        }
    }
    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "]}\n");
    return (off < cap) ? off : (cap - 1U);
}

size_t batterystats_format_pid_json(const struct lpos_batterystats *bs,
                                    int pid, char *buf, size_t cap)
{
    size_t i;
    int n;

    for (i = 0U; i < BS_MAX_PROCS; i++) {
        if (bs->procs[i].used && bs->procs[i].pid == pid) {
            const struct lpos_pid_energy *e = &bs->procs[i];
            char cesc[64];
            double pct = (bs->cpu_energy_mj > 0.01)
                         ? ((e->energy_mj * 100.0) / bs->cpu_energy_mj) : 0.0;
            lpos_json_escape(e->comm, cesc, sizeof(cesc));
            n = snprintf(buf, cap,
                "{\"ok\":true,\"pid\":%d,\"comm\":\"%s\",\"alive\":%s,"
                "\"cpu_ms\":%llu,\"cpu_pct\":%.1f,\"ctxt_switches\":%llu,"
                "\"vm_rss_kb\":%u,\"energy_mj\":%.2f,\"share_pct\":%.1f}\n",
                e->pid, cesc, e->alive ? "true" : "false",
                (unsigned long long)e->total_cpu_ms,
                (double)e->last_cpu_pct_x10 / 10.0,
                (unsigned long long)e->total_ctxt,
                (unsigned int)e->vm_rss_kb,
                e->energy_mj, pct);
            return (n > 0 && (size_t)n < cap) ? (size_t)n : (cap - 1U);
        }
    }
    n = snprintf(buf, cap, "{\"ok\":false,\"error\":\"PID_NOT_FOUND\",\"pid\":%d}\n", pid);
    return (n > 0 && (size_t)n < cap) ? (size_t)n : (cap - 1U);
}
