/* SPDX-License-Identifier: MIT */
/*
 * hal_sched.c — Real Linux Kernel CFS / PELT / Schedstat / Energy Model Reader
 * Reads:
 *   - /sys/kernel/debug/sched/debug (per-CPU cfs_rq PELT util_avg, runnable_avg, load_avg, util_est)
 *   - /proc/schedstat (per-CPU run_time_ns, runqueue wait_time_ns, timeslices)
 *   - /sys/kernel/debug/energy_model/pd0/ps:* (Linux Kernel Energy Model 8-OPP power/cost table)
 *   - /sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state (OPP frequency residency)
 *   - /proc/sys/kernel/sched_util_clamp_{min,max} (UtilClamp availability)
 */
#include "lpos_hal.h"
#include "lpos_core.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t g_prev_wait_ns[LPOS_MAX_CPUS];
static uint64_t g_prev_slices[LPOS_MAX_CPUS];
static int      g_prev_sched_inited = 0;

static int parse_sched_debug(struct lpos_sched_snapshot *out)
{
    FILE *fp = fopen("/sys/kernel/debug/sched/debug", "r");
    char line[256];
    int cur_cpu = -1;

    if (!fp) {
        fp = fopen("/proc/sched_debug", "r");
    }
    if (!fp) {
        return -ENOENT;
    }

    while (fgets(line, sizeof(line), fp)) {
        unsigned int cid = 0U;
        unsigned long val = 0UL;

        if (sscanf(line, "cfs_rq[%u]:", &cid) == 1) {
            cur_cpu = (cid < LPOS_MAX_CPUS) ? (int)cid : -1;
            continue;
        }
        if (strncmp(line, "rt_rq[", 6) == 0 ||
            strncmp(line, "dl_rq[", 6) == 0 ||
            strncmp(line, "runnable tasks:", 15) == 0 ||
            strncmp(line, "cpu#", 4) == 0) {
            cur_cpu = -1;
            continue;
        }
        if (cur_cpu < 0 || strstr(line, ".removed.") != NULL) {
            continue;
        }

        if (strstr(line, ".util_est_enqueued") != NULL) {
            char *colon = strchr(line, ':');
            if (colon && sscanf(colon + 1, "%lu", &val) == 1) {
                out->cpu[cur_cpu].util_est = (uint32_t)val;
            }
        } else if (strstr(line, ".util_avg") != NULL) {
            char *colon = strchr(line, ':');
            if (colon && sscanf(colon + 1, "%lu", &val) == 1) {
                out->cpu[cur_cpu].util_avg = (uint32_t)val;
            }
        } else if (strstr(line, ".runnable_avg") != NULL) {
            char *colon = strchr(line, ':');
            if (colon && sscanf(colon + 1, "%lu", &val) == 1) {
                out->cpu[cur_cpu].runnable_avg = (uint32_t)val;
            }
        } else if (strstr(line, ".load_avg") != NULL) {
            char *colon = strchr(line, ':');
            if (colon && sscanf(colon + 1, "%lu", &val) == 1) {
                out->cpu[cur_cpu].load_avg = (uint32_t)val;
            }
        } else if (strstr(line, ".nr_running") != NULL && strstr(line, "h_nr_running") == NULL) {
            char *colon = strchr(line, ':');
            if (colon && sscanf(colon + 1, "%lu", &val) == 1) {
                out->cpu[cur_cpu].nr_running = (uint32_t)val;
            }
        }
    }

    fclose(fp);
    out->sched_debug_ok = 1;
    return 0;
}

static void parse_schedstat(struct lpos_sched_snapshot *out)
{
    FILE *fp = fopen("/proc/schedstat", "r");
    char line[256];

    if (!fp) {
        return;
    }
    while (fgets(line, sizeof(line), fp)) {
        unsigned int cid = 0U;
        unsigned long long f1, f2, f3, f4, f5, f6, run_ns = 0, wait_ns = 0, slices = 0;

        if (strncmp(line, "cpu", 3) != 0) {
            continue;
        }
        if (sscanf(line, "cpu%u %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &cid, &f1, &f2, &f3, &f4, &f5, &f6,
                   &run_ns, &wait_ns, &slices) == 10) {
            if (cid < LPOS_MAX_CPUS) {
                out->cpu[cid].run_time_ns  = (uint64_t)run_ns;
                out->cpu[cid].wait_time_ns = (uint64_t)wait_ns;
                out->cpu[cid].timeslices   = (uint64_t)slices;
                if (g_prev_sched_inited &&
                    slices > g_prev_slices[cid] &&
                    wait_ns >= g_prev_wait_ns[cid]) {
                    uint64_t dw = (uint64_t)wait_ns - g_prev_wait_ns[cid];
                    uint64_t ds = (uint64_t)slices - g_prev_slices[cid];
                    out->cpu[cid].avg_wait_us = (uint32_t)((dw / ds) / 1000ULL);
                }
                g_prev_wait_ns[cid] = (uint64_t)wait_ns;
                g_prev_slices[cid]  = (uint64_t)slices;
            }
        }
    }
    g_prev_sched_inited = 1;
    fclose(fp);
}

static int cmp_em_state(const void *a, const void *b)
{
    const struct lpos_em_state *ea = (const struct lpos_em_state *)a;
    const struct lpos_em_state *eb = (const struct lpos_em_state *)b;
    return (ea->freq_khz < eb->freq_khz) ? -1 : ((ea->freq_khz > eb->freq_khz) ? 1 : 0);
}

static void parse_energy_model_and_residency(struct lpos_sched_snapshot *out)
{
    const char *em_base = "/sys/kernel/debug/energy_model/cpu0";
    DIR *d = opendir(em_base);
    struct dirent *de;
    FILE *fp;
    char line[128];

    if (!d) {
        em_base = "/sys/kernel/debug/energy_model/pd0";
        d = opendir(em_base);
    }

    if (d) {
        while ((de = readdir(d)) != NULL) {
            char p_freq[320], p_pow[320], p_cost[320];
            int64_t freq = 0, pow = 0, cost = 0;

            if (strncmp(de->d_name, "ps:", 3) != 0) {
                continue;
            }
            if (out->em_count >= LPOS_MAX_EM_STATES) {
                break;
            }
            snprintf(p_freq, sizeof(p_freq), "%s/%.48s/frequency", em_base, de->d_name);
            snprintf(p_pow, sizeof(p_pow),   "%s/%.48s/power",     em_base, de->d_name);
            snprintf(p_cost, sizeof(p_cost), "%s/%.48s/cost",      em_base, de->d_name);
            if (lpos_read_i64(p_freq, &freq) == 0) {
                struct lpos_em_state *st = &out->em[out->em_count++];
                st->freq_khz = (uint32_t)freq;
                if (lpos_read_i64(p_pow, &pow) == 0 && pow > 0) {
                    /* Linux 6.1 EM reports microwatts when milliwatts flag is unset */
                    st->power_mw = (pow > 5000) ? (uint32_t)((pow + 500) / 1000) : (uint32_t)pow;
                }
                if (lpos_read_i64(p_cost, &cost) == 0 && cost > 0) {
                    st->cost = (uint32_t)cost;
                }
            }
        }
        closedir(d);
        if (out->em_count > 0U) {
            out->energy_model_ok = 1;
            qsort(out->em, out->em_count, sizeof(out->em[0]), cmp_em_state);
        }
    }

    fp = fopen("/sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state", "r");
    if (fp) {
        while (fgets(line, sizeof(line), fp)) {
            unsigned int freq_khz = 0U;
            unsigned long long ticks = 0ULL;
            if (sscanf(line, "%u %llu", &freq_khz, &ticks) == 2) {
                uint32_t i;
                int found = 0;
                for (i = 0U; i < out->em_count; i++) {
                    if (out->em[i].freq_khz == freq_khz) {
                        out->em[i].residency_10ms = (uint64_t)ticks;
                        found = 1;
                        break;
                    }
                }
                if (!found && out->em_count < LPOS_MAX_EM_STATES) {
                    struct lpos_em_state *st = &out->em[out->em_count++];
                    st->freq_khz = freq_khz;
                    st->residency_10ms = (uint64_t)ticks;
                }
            }
        }
        fclose(fp);
        if (out->em_count > 1U) {
            qsort(out->em, out->em_count, sizeof(out->em[0]), cmp_em_state);
        }
    }
}

int lpos_hal_read_sched_snapshot(struct lpos_sched_snapshot *out)
{
    int64_t v = 0;

    if (!out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));

    (void)parse_sched_debug(out);
    parse_schedstat(out);
    parse_energy_model_and_residency(out);

    if (lpos_read_i64("/proc/sys/kernel/sched_util_clamp_min", &v) == 0) {
        out->uclamp_ok = 1;
        out->uclamp_min_sys = (uint32_t)v;
        if (lpos_read_i64("/proc/sys/kernel/sched_util_clamp_max", &v) == 0) {
            out->uclamp_max_sys = (uint32_t)v;
        }
    }

    return 0;
}
