/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — lpos_bench
 * Real Hardware Stress, PELT Duty-Wave, CFS Fairness/Tail-Latency, and UtilClamp Benchmark Engine
 *
 * Modes:
 *   lpos_bench burn   [--threads N] [--sec S] [--ddr-mb M]
 *   lpos_bench pelt   [--compare]
 *   lpos_bench cfs    [--sec S]
 *   lpos_bench uclamp
 */
#include "lpos_core.h"
#include "lpos_hal.h"
#include "lpos_proto.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SCHED_FLAG_UTIL_CLAMP_MIN
#define SCHED_FLAG_UTIL_CLAMP_MIN 0x20U
#endif
#ifndef SCHED_FLAG_UTIL_CLAMP_MAX
#define SCHED_FLAG_UTIL_CLAMP_MAX 0x40U
#endif
#ifndef SCHED_FLAG_KEEP_ALL
#define SCHED_FLAG_KEEP_ALL       0x08U
#endif

struct lpos_sched_attr {
    uint32_t size;
    uint32_t sched_policy;
    uint64_t sched_flags;
    int32_t  sched_nice;
    uint32_t sched_priority;
    uint64_t sched_runtime;
    uint64_t sched_deadline;
    uint64_t sched_period;
    uint32_t sched_util_min;
    uint32_t sched_util_max;
};

static volatile sig_atomic_t g_cancel = 0;     /* Process-wide cancel (SIGINT/SIGTERM/thermal/lease loss) — NEVER reset! */
static volatile sig_atomic_t g_phase_stop = 0; /* Per-phase worker stop flag */
static struct lpos_config g_cfg;
static int g_powerd_lease = 0;
static uint32_t g_lease_id = 0U;

/* 全局运行参数 (命令行覆盖, 只读, 无外部依赖) */
static char   g_report_path[256] = "/tmp/lpos_bench_last.json";
static int    g_quick = 0;                 /* 短时长 / 少迭代模式, 快速自检 */
static int32_t g_temp_limit_mc = 0;        /* >0: 覆盖配置里的高温限频阈值 (毫摄氏度) */

static int is_thermal_throttled(void)
{
    char pjson[4096];
    struct lpos_sys_snapshot s;
    int32_t limit = (g_temp_limit_mc > 0) ? g_temp_limit_mc : g_cfg.thermal_high_mc;

    pjson[0] = '\0';
    if (lpos_ipc_request(g_cfg.powerd_sock, "STATUS_JSON",
                         pjson, sizeof(pjson), 400) == 0) {
        if (strstr(pjson, "\"thermal_throttled\":true") != NULL) {
            return 1;
        }
    }
    if (lpos_hal_read_snapshot(&s) == 0 && s.temp_valid &&
        s.temp_mc >= limit) {
        return 1;
    }
    return 0;
}

static uint32_t parse_u32_field(const char *json, const char *key)
{
    const char *p = json ? strstr(json, key) : NULL;
    if (!p) {
        return 0U;
    }
    p += strlen(key);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    return (uint32_t)strtoul(p, NULL, 10);
}

static int bench_lease_acquire(const char *mode, uint32_t timeout_ms,
                               char *err_json, size_t err_cap)
{
    char req[128];
    char resp[512];

    if (is_thermal_throttled()) {
        snprintf(err_json, err_cap,
                 "{\"ok\":false,\"mode\":\"%s\",\"error\":\"THERMAL_THROTTLED\","
                 "\"hint\":\"高温保护限频中，拒绝启动硬件压测\"}\n", mode);
        return -1;
    }
    snprintf(req, sizeof(req), "BENCH BEGIN %s %u %d",
             mode, (unsigned int)timeout_ms, (int)getpid());
    resp[0] = '\0';
    if (lpos_ipc_request(g_cfg.powerd_sock, req, resp, sizeof(resp), 800) != 0) {
        /* Fail-closed if powerd socket exists; allow standalone ONLY when powerd is truly absent */
        if (access(g_cfg.powerd_sock, F_OK) == 0) {
            snprintf(err_json, err_cap,
                     "{\"ok\":false,\"mode\":\"%s\",\"error\":\"POWERD_IPC_FAILED\","
                     "\"hint\":\"powerd 在线但租约请求超时，拒绝绕过仲裁\"}\n", mode);
            return -1;
        }
        g_powerd_lease = 0;
        g_lease_id     = 0U;
        return 0;
    }
    if (strstr(resp, "\"ok\":true") != NULL) {
        g_powerd_lease = 1;
        g_lease_id     = parse_u32_field(resp, "\"lease_id\"");
        return 0;
    }
    snprintf(err_json, err_cap, "%s", resp[0] ? resp : "{\"ok\":false,\"error\":\"BENCH_DENIED\"}\n");
    return -1;
}

static int bench_guard_ok(void)
{
    char req[64];
    char resp[256];

    if (g_cancel) {
        return 0;
    }
    if (is_thermal_throttled()) {
        g_cancel = 1;
        return 0;
    }
    if (g_powerd_lease && g_lease_id > 0U) {
        snprintf(req, sizeof(req), "BENCH CHECK %u", (unsigned int)g_lease_id);
        resp[0] = '\0';
        if (lpos_ipc_request(g_cfg.powerd_sock, req, resp, sizeof(resp), 400) == 0) {
            if (strstr(resp, "\"valid\":false") != NULL ||
                strstr(resp, "\"thermal_throttled\":true") != NULL) {
                g_cancel = 1;
                return 0;
            }
        }
    }
    return g_cancel ? 0 : 1;
}

static void restore_safe_policy(const char *orig_gov)
{
    if (is_thermal_throttled()) {
        (void)lpos_hal_set_cpu_online(1, 0);
        (void)lpos_hal_set_cpu_online(2, 0);
        (void)lpos_hal_set_governor("powersave");
        (void)lpos_hal_set_freq_bounds(600000U, 600000U);
        return;
    }
    (void)lpos_hal_set_cpu_online(1, 1);
    (void)lpos_hal_set_cpu_online(2, 1);
    if (orig_gov && orig_gov[0] != '\0') {
        (void)lpos_hal_set_governor(orig_gov);
    }
    (void)lpos_hal_set_freq_bounds(600000U, g_cfg.balanced_max_khz);
}

static void bench_lease_release(const char *fallback_orig_gov)
{
    char req[64];
    char resp[512];
    if (g_powerd_lease) {
        uint32_t lid = g_lease_id;
        g_powerd_lease = 0;
        g_lease_id     = 0U;
        if (lid > 0U) {
            snprintf(req, sizeof(req), "BENCH END %u", (unsigned int)lid);
        } else {
            snprintf(req, sizeof(req), "BENCH END");
        }
        if (lpos_ipc_request(g_cfg.powerd_sock, req, resp, sizeof(resp), 1000) == 0 &&
            (strstr(resp, "\"ok\":true") != NULL || strstr(resp, "LEASE_MISMATCH") != NULL)) {
            /* Either we released our lease, or it was already preempted/replaced — do NOT touch HW! */
            return;
        }
    }
    restore_safe_policy(fallback_orig_gov);
}

static void on_sig(int sig)
{
    (void)sig;
    g_cancel     = 1;
    g_phase_stop = 1;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void pin_to_cpu(int cpu_id)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu_id, &set);
    (void)sched_setaffinity(0, sizeof(set), &set);
}

static int apply_uclamp(uint32_t umin, uint32_t umax)
{
#ifdef SYS_sched_setattr
    struct lpos_sched_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.size           = sizeof(attr);
    attr.sched_policy   = SCHED_OTHER;
    attr.sched_flags    = SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX;
    attr.sched_util_min = umin;
    attr.sched_util_max = umax;
    return (int)syscall(SYS_sched_setattr, 0, &attr, 0U);
#else
    (void)umin;
    (void)umax;
    return -ENOSYS;
#endif
}

static void busy_spin_us(uint64_t dur_us, volatile double *sink)
{
    uint64_t end = now_ns() + dur_us * 1000ULL;
    double a = 1.000123;
    double b = 0.999877;
    double acc = *sink;

    while (now_ns() < end && !g_cancel && !g_phase_stop) {
        int k;
        for (k = 0; k < 128; k++) {
            acc = acc * a + b;
            acc = acc * b + a;
        }
    }
    *sink = acc;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t va = *(const uint32_t *)a;
    uint32_t vb = *(const uint32_t *)b;
    return (va < vb) ? -1 : ((va > vb) ? 1 : 0);
}

static void save_and_print(const char *json)
{
    if (g_report_path[0] != '\0') {
        FILE *fp = fopen(g_report_path, "w");
        if (fp) {
            fputs(json, fp);
            fclose(fp);
        }
    }
    fputs(json, stdout);
    fflush(stdout);
}

/* =========================================================================
 * MODE 1: REAL MULTI-CORE NEON/VFP THERMAL BURN + DDR BANDWIDTH STRESS
 * ========================================================================= */
struct burn_worker_arg {
    int      cpu_id;
    size_t   ddr_bytes;
    uint64_t ops_done;
    uint64_t bytes_moved;
};

static void *burn_worker_fn(void *p)
{
    struct burn_worker_arg *arg = (struct burn_worker_arg *)p;
    uint8_t *buf = NULL;
    volatile double acc = 1.234567;
    uint64_t ops = 0ULL;
    uint64_t moved = 0ULL;
    size_t idx = 0U;

    if (arg->cpu_id >= 0) {
        pin_to_cpu(arg->cpu_id);
    }
    if (arg->ddr_bytes >= 65536U) {
        buf = (uint8_t *)malloc(arg->ddr_bytes);
        if (buf) {
            memset(buf, 0x5A, arg->ddr_bytes);
        }
    }

    while (!g_cancel && !g_phase_stop) {
        int k;
        /* Heavy VFPv4/NEON floating-point ALU burn */
        for (k = 0; k < 2048; k++) {
            acc = acc * 1.0000013 + 0.0000071;
            acc = acc * 0.9999987 + 0.0000039;
        }
        ops += 4096ULL;

        /* Cacheline-strided DDR3L memory bandwidth pressure */
        if (buf) {
            size_t step;
            for (step = 0U; step < 512U; step++) {
                buf[idx] = (uint8_t)(buf[idx] + 1U);
                idx = (idx + 64U) % arg->ddr_bytes;
            }
            moved += 512ULL * 64ULL;
        }
    }

    if (buf) {
        free(buf);
    }
    arg->ops_done    = ops + (uint64_t)(acc * 0.0);
    arg->bytes_moved = moved;
    return NULL;
}

static int run_burn(int threads, int sec, int ddr_mb)
{
    static char out[32768];
    struct burn_worker_arg args[4];
    pthread_t tids[4];
    struct lpos_sys_snapshot s0, sc;
    struct lpos_sched_snapshot sh;
    int32_t start_temp, peak_temp;
    uint32_t peak_freq = 0U, peak_uv = 0U, peak_util = 0U;
    uint64_t t_start, total_ops = 0ULL, total_bytes = 0ULL;
    size_t off = 0U;
    int i, step;
    double energy_active_mj = 0.0, energy_idle_mj = 0.0;
    double pw_sum = 0.0;
    uint32_t pw_n = 0U;
    int32_t temp_limit = (g_temp_limit_mc > 0) ? g_temp_limit_mc : g_cfg.thermal_high_mc;

    if (threads < 1) threads = 1;
    if (threads > 3) threads = 3;
    if (sec < 3) sec = 3;
    if (sec > 60) sec = 60;
    if (g_quick && sec > 4) sec = 4;
    if (ddr_mb < 1) ddr_mb = 1;
    if (ddr_mb > 16) ddr_mb = 16;

    if (is_thermal_throttled()) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"burn\",\"error\":\"THERMAL_THROTTLED\"}\n");
        save_and_print(out);
        return 1;
    }

    if (!bench_guard_ok()) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"burn\",\"cancelled\":true,\"error\":\"CANCELLED_OR_THERMAL\"}\n");
        save_and_print(out);
        return 1;
    }

    /* Ensure all requested CPUs are online & raise max freq so real burn ramps fully */
    (void)lpos_hal_set_cpu_online(1, 1);
    (void)lpos_hal_set_cpu_online(2, 1);
    (void)lpos_hal_set_freq_bounds(600000U, 1608000U);

    lpos_hal_read_snapshot(&s0);
    start_temp = s0.temp_mc;
    peak_temp  = s0.temp_mc;

    g_phase_stop = 0;
    t_start = now_ns();
    for (i = 0; i < threads; i++) {
        memset(&args[i], 0, sizeof(args[i]));
        args[i].cpu_id    = i;
        args[i].ddr_bytes = (size_t)ddr_mb * 1024U * 1024U / (size_t)threads;
        pthread_create(&tids[i], NULL, burn_worker_fn, &args[i]);
    }

    off += (size_t)snprintf(out + off, sizeof(out) - off,
        "{\"ok\":true,\"mode\":\"burn\",\"threads\":%d,\"duration_s\":%d,\"ddr_mb\":%d,\"samples\":[",
        threads, sec, ddr_mb);

    for (step = 0; step < sec * 2 && !g_cancel && !g_phase_stop; step++) {
        uint32_t umax;
        usleep(500000);
        lpos_hal_read_snapshot(&sc);
        lpos_hal_read_sched_snapshot(&sh);

        energy_active_mj += (double)sc.power_mw_est * 0.5;   /* 500ms 采样间隔内的积分能耗 mJ */
        pw_sum += (double)sc.power_mw_est;
        pw_n++;

        if (sc.temp_mc > peak_temp) peak_temp = sc.temp_mc;
        if (sc.cpu_freq_khz > peak_freq) peak_freq = sc.cpu_freq_khz;
        if (sc.vdd_arm_uv > peak_uv) peak_uv = sc.vdd_arm_uv;
        if ((sc.temp_valid && sc.temp_mc >= temp_limit) || !bench_guard_ok()) {
            g_cancel     = 1;
            g_phase_stop = 1;
        }
        umax = sh.cpu[0].util_avg;
        if (sh.cpu[1].util_avg > umax) umax = sh.cpu[1].util_avg;
        if (sh.cpu[2].util_avg > umax) umax = sh.cpu[2].util_avg;
        if (umax > peak_util) peak_util = umax;

        off += (size_t)snprintf(out + off, (off < sizeof(out)) ? (sizeof(out) - off) : 0U,
            "%s{\"t_ms\":%llu,\"freq_khz\":%u,\"vdd_uv\":%u,\"temp_mc\":%d,\"pw_mw\":%u,"
            "\"util\":[%u,%u,%u],\"load\":[%u,%u,%u]}",
            (step == 0) ? "" : ",",
            (unsigned long long)((now_ns() - t_start) / 1000000ULL),
            (unsigned int)sc.cpu_freq_khz,
            (unsigned int)sc.vdd_arm_uv,
            (int)sc.temp_mc,
            (unsigned int)sc.power_mw_est,
            (unsigned int)sh.cpu[0].util_avg,
            (unsigned int)sh.cpu[1].util_avg,
            (unsigned int)sh.cpu[2].util_avg,
            (unsigned int)sh.cpu[0].load_avg,
            (unsigned int)sh.cpu[1].load_avg,
            (unsigned int)sh.cpu[2].load_avg);
    }

    g_phase_stop = 1;
    for (i = 0; i < threads; i++) {
        pthread_join(tids[i], NULL);
        total_ops   += args[i].ops_done;
        total_bytes += args[i].bytes_moved;
    }

    if (g_cancel) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"burn\",\"cancelled\":true,\"error\":\"CANCELLED_OR_THERMAL\"}\n");
        save_and_print(out);
        return 1;
    }

    /* 任务结束后 1s 空载采样, 估算空闲底耗能耗 */
    for (int j = 0; j < 4; j++) {
        usleep(250000);
        lpos_hal_read_snapshot(&sc);
        energy_idle_mj += (double)sc.power_mw_est * 0.25;
    }

    {
        double elapsed_s = (double)(now_ns() - t_start) / 1e9;
        double mops = (elapsed_s > 0.01) ? ((double)total_ops / 1e6 / elapsed_s) : 0.0;
        double mbps = (elapsed_s > 0.01) ? ((double)total_bytes / (1024.0 * 1024.0) / elapsed_s) : 0.0;
        double avg_pw = (pw_n > 0U) ? (pw_sum / (double)pw_n) : 0.0;
        snprintf(out + off, (off < sizeof(out)) ? (sizeof(out) - off) : 0U,
            "],\"summary\":{\"start_temp_mc\":%d,\"peak_temp_mc\":%d,\"temp_rise_mc\":%d,"
            "\"peak_freq_khz\":%u,\"peak_vdd_uv\":%u,\"peak_pelt_util\":%u,"
            "\"fp_mops\":%.2f,\"ddr_mbps\":%.2f,\"avg_pw_mw\":%.1f,"
            "\"energy_active_mj\":%.1f,\"energy_idle_mj\":%.1f,\"energy_total_mj\":%.1f}}\n",
            (int)start_temp, (int)peak_temp, (int)(peak_temp - start_temp),
            (unsigned int)peak_freq, (unsigned int)peak_uv, (unsigned int)peak_util,
            mops, mbps, avg_pw,
            energy_active_mj, energy_idle_mj, energy_active_mj + energy_idle_mj);
    }

    save_and_print(out);
    return 0;
}

/* =========================================================================
 * MODE 2: PELT 32ms RAMP / DECAY DUTY WAVE + SCHEDUTIL VS ONDEMAND COMPARE
 * ========================================================================= */
struct pelt_wave_arg {
    volatile int duty_pct;
};

static void *pelt_wave_worker(void *p)
{
    struct pelt_wave_arg *arg = (struct pelt_wave_arg *)p;
    volatile double sink = 1.0;

    pin_to_cpu(0);
    while (!g_cancel && !g_phase_stop) {
        int d = arg->duty_pct;
        uint64_t busy_us = (uint64_t)d * 500ULL;         /* 50ms period -> smooth PELT response */
        uint64_t idle_us = (uint64_t)(100 - d) * 500ULL;
        if (busy_us > 0ULL) {
            busy_spin_us(busy_us, &sink);
        }
        if (idle_us > 0ULL && !g_cancel && !g_phase_stop) {
            usleep((useconds_t)idle_us);
        }
    }
    return NULL;
}

static size_t run_pelt_pass(const char *gov, char *buf, size_t cap)
{
    static const int stages[4]      = { 20, 50, 80, 0 };
    int stage_steps[4] = { 12, 12, 12, 8 }; /* 200ms each -> 8.8s per governor */
    struct pelt_wave_arg warg;
    pthread_t tid;
    size_t off = 0U;
    int s, k, q;
    uint64_t t0;
    double energy_mj = 0.0;
    uint32_t avg_u[4] = {0}, avg_f[4] = {0};

    if (g_quick) {
        for (q = 0; q < 4; q++) {
            stage_steps[q] = stage_steps[q] / 2;
        }
    }
    if (!bench_guard_ok()) {
        return 0U;
    }
    (void)lpos_hal_set_cpu_online(1, 1);
    (void)lpos_hal_set_cpu_online(2, 1);
    (void)lpos_hal_set_governor(gov);
    (void)lpos_hal_set_freq_bounds(600000U, 1608000U);
    usleep(300000);

    warg.duty_pct = 20;
    g_phase_stop = 0;
    t0 = now_ns();
    pthread_create(&tid, NULL, pelt_wave_worker, &warg);

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
                            "{\"governor\":\"%s\",\"trace\":[", gov);
    {
        int first = 1;
        uint64_t prev_ns = t0;
        for (s = 0; s < 4 && !g_cancel && !g_phase_stop; s++) {
            uint64_t sum_u = 0ULL, sum_f = 0ULL;
            int cnt = 0;
            warg.duty_pct = stages[s];
            for (k = 0; k < stage_steps[s] && !g_cancel && !g_phase_stop; k++) {
                struct lpos_sys_snapshot sys;
                struct lpos_sched_snapshot sh;
                uint64_t now;
                double dt_s;
                usleep(200000);
                if (!bench_guard_ok()) {
                    g_phase_stop = 1;
                    break;
                }
                now = now_ns();
                dt_s = (double)(now - prev_ns) / 1e9;
                prev_ns = now;
                lpos_hal_read_snapshot(&sys);
                lpos_hal_read_sched_snapshot(&sh);
                energy_mj += (double)sys.power_mw_est * dt_s;
                if (k >= 2) {
                    sum_u += sh.cpu[0].util_avg;
                    sum_f += sys.cpu_freq_khz;
                    cnt++;
                }
                off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
                    "%s{\"t_ms\":%llu,\"duty\":%d,\"util_avg\":%u,\"util_est\":%u,"
                    "\"freq_khz\":%u,\"vdd_uv\":%u,\"pw_mw\":%u}",
                    first ? "" : ",",
                    (unsigned long long)((now - t0) / 1000000ULL),
                    stages[s],
                    (unsigned int)sh.cpu[0].util_avg,
                    (unsigned int)sh.cpu[0].util_est,
                    (unsigned int)sys.cpu_freq_khz,
                    (unsigned int)sys.vdd_arm_uv,
                    (unsigned int)sys.power_mw_est);
                first = 0;
            }
            if (cnt > 0) {
                avg_u[s] = (uint32_t)(sum_u / (uint64_t)cnt);
                avg_f[s] = (uint32_t)(sum_f / (uint64_t)cnt);
            }
        }
    }

    g_phase_stop = 1;
    pthread_join(tid, NULL);

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
        "],\"stages\":["
        "{\"duty\":20,\"theory_util\":205,\"measured_util\":%u,\"avg_freq_khz\":%u},"
        "{\"duty\":50,\"theory_util\":512,\"measured_util\":%u,\"avg_freq_khz\":%u},"
        "{\"duty\":80,\"theory_util\":819,\"measured_util\":%u,\"avg_freq_khz\":%u},"
        "{\"duty\":0,\"theory_util\":0,\"measured_util\":%u,\"avg_freq_khz\":%u}"
        "],\"est_energy_mj\":%.1f}",
        avg_u[0], avg_f[0], avg_u[1], avg_f[1],
        avg_u[2], avg_f[2], avg_u[3], avg_f[3], energy_mj);
    return off;
}

static int run_pelt(int compare)
{
    static char out[49152];
    size_t off = 0U;

    off += (size_t)snprintf(out + off, sizeof(out) - off,
                            "{\"ok\":true,\"mode\":\"pelt\",\"runs\":[");
    off += run_pelt_pass("schedutil", out + off, sizeof(out) - off);
    if (compare && bench_guard_ok()) {
        off += (size_t)snprintf(out + off, sizeof(out) - off, ",");
        off += run_pelt_pass("ondemand", out + off, sizeof(out) - off);
    }
    snprintf(out + off, sizeof(out) - off, "]}\n");

    if (g_cancel) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"pelt\",\"cancelled\":true,\"error\":\"CANCELLED_OR_THERMAL\"}\n");
        save_and_print(out);
        return 1;
    }
    save_and_print(out);
    return 0;
}

/* =========================================================================
 * MODE 3: CFS FAIRNESS (NICE WEIGHTS) + WAKEUP TAIL LATENCY (P50/P95/P99)
 * ========================================================================= */
struct nice_worker_arg {
    int      cpu_id;
    int      nice_val;
    uint64_t cpu_time_ns;
    uint64_t wait_time_ns;
    uint64_t iters;
};

static void read_tid_schedstat(uint64_t *run_ns, uint64_t *wait_ns)
{
    char path[96];
    FILE *fp;
    unsigned long long r = 0, w = 0, s = 0;

    *run_ns  = 0ULL;
    *wait_ns = 0ULL;
    snprintf(path, sizeof(path), "/proc/self/task/%ld/schedstat", (long)syscall(SYS_gettid));
    fp = fopen(path, "r");
    if (fp) {
        if (fscanf(fp, "%llu %llu %llu", &r, &w, &s) >= 2) {
            *run_ns  = (uint64_t)r;
            *wait_ns = (uint64_t)w;
        }
        fclose(fp);
    }
}

static void *nice_worker_fn(void *p)
{
    struct nice_worker_arg *arg = (struct nice_worker_arg *)p;
    volatile double acc = 1.1;
    uint64_t it = 0ULL;
    uint64_t r0, w0, r1, w1;

    pin_to_cpu(arg->cpu_id);
    (void)setpriority(PRIO_PROCESS, 0, arg->nice_val);
    read_tid_schedstat(&r0, &w0);

    while (!g_cancel && !g_phase_stop) {
        int k;
        for (k = 0; k < 512; k++) {
            acc = acc * 1.000001 + 0.000002;
        }
        it++;
    }

    read_tid_schedstat(&r1, &w1);
    arg->cpu_time_ns  = (r1 >= r0) ? (r1 - r0) : 0ULL;
    arg->wait_time_ns = (w1 >= w0) ? (w1 - w0) : 0ULL;
    arg->iters        = it + (uint64_t)(acc * 0.0);
    return NULL;
}

static void *sat_worker_fn(void *p)
{
    int cpu = *(int *)p;
    volatile double acc = 2.2;
    if (cpu >= 0) {
        pin_to_cpu(cpu);
    }
    while (!g_cancel && !g_phase_stop) {
        int k;
        for (k = 0; k < 1024; k++) {
            acc = acc * 1.000002 + 0.000001;
        }
    }
    return (void *)(uintptr_t)(acc > 0.0);
}

struct lat_stats {
    uint32_t samples;
    uint32_t p50_us;
    uint32_t p95_us;
    uint32_t p99_us;
    uint32_t max_us;
    uint64_t sched_wait_us;
};

static void measure_wakeup_latency(int duration_ms, struct lat_stats *out)
{
    uint32_t lats[1024];
    uint32_t n = 0U;
    struct timespec next;
    uint64_t r0, w0, r1, w1;
    volatile double sink = 1.0;
    int steps = duration_ms / 10;

    if (steps > 1000) steps = 1000;
    memset(out, 0, sizeof(*out));
    read_tid_schedstat(&r0, &w0);
    clock_gettime(CLOCK_MONOTONIC, &next);

    while ((int)n < steps && !g_cancel && !g_phase_stop) {
        struct timespec woke;
        int64_t diff_ns;

        next.tv_nsec += 10000000L; /* 10ms = 100Hz interactive probe */
        if (next.tv_nsec >= 1000000000L) {
            next.tv_sec  += 1;
            next.tv_nsec -= 1000000000L;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        clock_gettime(CLOCK_MONOTONIC, &woke);
        diff_ns = ((int64_t)woke.tv_sec - (int64_t)next.tv_sec) * 1000000000LL +
                  ((int64_t)woke.tv_nsec - (int64_t)next.tv_nsec);
        if (diff_ns < 0) diff_ns = 0;
        lats[n++] = (uint32_t)(diff_ns / 1000LL);
        /* Short 400us interactive burst */
        busy_spin_us(400ULL, &sink);
    }

    read_tid_schedstat(&r1, &w1);
    out->samples = n;
    out->sched_wait_us = (w1 >= w0) ? ((w1 - w0) / 1000ULL) : 0ULL;
    if (n > 0U) {
        qsort(lats, n, sizeof(uint32_t), cmp_u32);
        out->p50_us = lats[(n * 50U) / 100U];
        out->p95_us = lats[(n * 95U) / 100U];
        out->p99_us = lats[(n * 99U) / 100U];
        out->max_us = lats[n - 1U];
    }
}

static void ftrace_sched_capture(int start, uint32_t *switches, uint32_t *migrates)
{
    /* Use an independent tracefs instance so CFS benchmarks NEVER collide with global tracefs or Perfetto! */
    const char *base = "/sys/kernel/debug/tracing/instances/lpos_cfs";
    char p[160];

    if (start) {
        (void)mkdir(base, 0755);
        snprintf(p, sizeof(p), "%s/tracing_on", base); (void)lpos_write_str(p, "0");
        snprintf(p, sizeof(p), "%s/trace", base);      (void)lpos_write_str(p, "");
        snprintf(p, sizeof(p), "%s/buffer_size_kb", base); (void)lpos_write_str(p, "512");
        snprintf(p, sizeof(p), "%s/events/sched/sched_switch/enable", base);       (void)lpos_write_str(p, "1");
        snprintf(p, sizeof(p), "%s/events/sched/sched_migrate_task/enable", base); (void)lpos_write_str(p, "1");
        snprintf(p, sizeof(p), "%s/tracing_on", base); (void)lpos_write_str(p, "1");
    } else {
        FILE *fp;
        char line[256];
        uint32_t sw = 0U, mg = 0U;

        snprintf(p, sizeof(p), "%s/tracing_on", base); (void)lpos_write_str(p, "0");
        snprintf(p, sizeof(p), "%s/events/sched/sched_switch/enable", base);       (void)lpos_write_str(p, "0");
        snprintf(p, sizeof(p), "%s/events/sched/sched_migrate_task/enable", base); (void)lpos_write_str(p, "0");
        snprintf(p, sizeof(p), "%s/trace", base);
        fp = fopen(p, "r");
        if (fp) {
            while (fgets(line, sizeof(line), fp)) {
                if (strstr(line, "sched_switch:")) sw++;
                else if (strstr(line, "sched_migrate_task:")) mg++;
            }
            fclose(fp);
        }
        snprintf(p, sizeof(p), "%s/trace", base); (void)lpos_write_str(p, "");
        snprintf(p, sizeof(p), "%s/buffer_size_kb", base); (void)lpos_write_str(p, "1");
        (void)rmdir(base);
        if (switches) *switches = sw;
        if (migrates) *migrates = mg;
    }
}

static int run_cfs(int sec)
{
    static char out[16384];
    struct lat_stats idle_lat, loaded_lat;
    struct nice_worker_arg nw[3];
    pthread_t ntids[3], stids[4];
    int sat_cpus[4] = { 0, 2, -1, -1 }; /* 2 pinned + 2 free-migrating -> 2x oversubscription */
    uint32_t sw_cnt = 0U, mg_cnt = 0U;
    int i;

    if (sec < 4) sec = 4;
    if (sec > 30) sec = 30;
    if (g_quick && sec > 6) sec = 6;

    (void)lpos_hal_set_cpu_online(1, 1);
    (void)lpos_hal_set_cpu_online(2, 1);

    /* Phase 1: 2s idle baseline latency on CPU1 */
    pin_to_cpu(1);
    g_phase_stop = 0;
    measure_wakeup_latency(2000, &idle_lat);

    if (!bench_guard_ok()) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"cfs\",\"cancelled\":true,\"error\":\"CANCELLED_OR_THERMAL\"}\n");
        save_and_print(out);
        return 1;
    }

    /* Phase 2: Real 2x oversubscription + 3-tier nice fairness on CPU1 */
    nw[0].cpu_id = 1; nw[0].nice_val = -5;  /* weight 3121 -> theory 73.35% */
    nw[1].cpu_id = 1; nw[1].nice_val =  0;  /* weight 1024 -> theory 24.07% */
    nw[2].cpu_id = 1; nw[2].nice_val = 10;  /* weight  110 -> theory  2.59% */

    g_phase_stop = 0;
    ftrace_sched_capture(1, NULL, NULL);
    for (i = 0; i < 3; i++) {
        pthread_create(&ntids[i], NULL, nice_worker_fn, &nw[i]);
    }
    for (i = 0; i < 4; i++) {
        pthread_create(&stids[i], NULL, sat_worker_fn, &sat_cpus[i]);
    }

    /* Probe runs on CPU1 contending directly against nice=-5/0/+10 CFS queue */
    pin_to_cpu(1);
    measure_wakeup_latency(sec * 1000, &loaded_lat);

    g_phase_stop = 1;
    ftrace_sched_capture(0, &sw_cnt, &mg_cnt);
    for (i = 0; i < 3; i++) pthread_join(ntids[i], NULL);
    for (i = 0; i < 4; i++) pthread_join(stids[i], NULL);

    if (g_cancel) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"cfs\",\"cancelled\":true,\"error\":\"CANCELLED_OR_THERMAL\"}\n");
        save_and_print(out);
        return 1;
    }

    {
        uint64_t sum_run = nw[0].cpu_time_ns + nw[1].cpu_time_ns + nw[2].cpu_time_ns;
        double pct[3] = { 0.0, 0.0, 0.0 };
        if (sum_run > 0ULL) {
            for (i = 0; i < 3; i++) {
                pct[i] = (double)nw[i].cpu_time_ns * 100.0 / (double)sum_run;
            }
        }
        snprintf(out, sizeof(out),
            "{\"ok\":true,\"mode\":\"cfs\",\"duration_s\":%d,"
            "\"idle_latency\":{\"samples\":%u,\"p50_us\":%u,\"p95_us\":%u,\"p99_us\":%u,\"max_us\":%u,\"sched_wait_us\":%llu},"
            "\"loaded_latency\":{\"samples\":%u,\"p50_us\":%u,\"p95_us\":%u,\"p99_us\":%u,\"max_us\":%u,\"sched_wait_us\":%llu},"
            "\"ftrace\":{\"sched_switches\":%u,\"sched_migrates\":%u},"
            "\"nice_fairness\":["
                "{\"nice\":-5,\"weight\":3121,\"theory_pct\":73.4,\"actual_pct\":%.1f,\"run_ms\":%.1f,\"wait_ms\":%.1f},"
                "{\"nice\":0,\"weight\":1024,\"theory_pct\":24.1,\"actual_pct\":%.1f,\"run_ms\":%.1f,\"wait_ms\":%.1f},"
                "{\"nice\":10,\"weight\":110,\"theory_pct\":2.6,\"actual_pct\":%.1f,\"run_ms\":%.1f,\"wait_ms\":%.1f}"
            "]}\n",
            sec,
            idle_lat.samples, idle_lat.p50_us, idle_lat.p95_us, idle_lat.p99_us, idle_lat.max_us,
            (unsigned long long)idle_lat.sched_wait_us,
            loaded_lat.samples, loaded_lat.p50_us, loaded_lat.p95_us, loaded_lat.p99_us, loaded_lat.max_us,
            (unsigned long long)loaded_lat.sched_wait_us,
            (unsigned int)sw_cnt, (unsigned int)mg_cnt,
            pct[0], (double)nw[0].cpu_time_ns / 1e6, (double)nw[0].wait_time_ns / 1e6,
            pct[1], (double)nw[1].cpu_time_ns / 1e6, (double)nw[1].wait_time_ns / 1e6,
            pct[2], (double)nw[2].cpu_time_ns / 1e6, (double)nw[2].wait_time_ns / 1e6);
    }

    save_and_print(out);
    return 0;
}

/* =========================================================================
 * MODE 4: LINUX UTILCLAMP (SCHED_FLAG_UTIL_CLAMP_MIN / MAX) REAL TEST
 * ========================================================================= */
struct uclamp_arg {
    int      duty_pct;
    uint32_t umin;
    uint32_t umax;
    int      set_rc;
    uint64_t sum_freq_khz;
    uint64_t sum_uv;
    uint64_t sum_util;
    uint64_t sum_pw;
    uint32_t samples;
};

static void *uclamp_worker(void *p)
{
    struct uclamp_arg *arg = (struct uclamp_arg *)p;
    volatile double sink = 1.0;
    int iter = 0;

    pin_to_cpu(0);
    arg->set_rc = apply_uclamp(arg->umin, arg->umax);

    while (!g_cancel && !g_phase_stop) {
        if (arg->duty_pct >= 100) {
            busy_spin_us(40000ULL, &sink);
        } else {
            uint64_t b = (uint64_t)arg->duty_pct * 800ULL; /* 80ms period */
            uint64_t sl = (uint64_t)(100 - arg->duty_pct) * 800ULL;
            busy_spin_us(b, &sink);
            /* Sample in-burst frequency while this clamped task is actively on CPU */
            if (iter >= 6 && (iter % 3) == 0) {
                struct lpos_sys_snapshot sys;
                struct lpos_sched_snapshot sh;
                lpos_hal_read_snapshot(&sys);
                lpos_hal_read_sched_snapshot(&sh);
                arg->sum_freq_khz += sys.cpu_freq_khz;
                arg->sum_uv       += sys.vdd_arm_uv;
                arg->sum_util     += sh.cpu[0].util_avg;
                arg->sum_pw       += sys.power_mw_est;
                arg->samples++;
            }
            if (sl > 0ULL && !g_cancel && !g_phase_stop) {
                usleep((useconds_t)sl);
            }
            iter++;
            continue;
        }
        if (iter >= 6 && (iter % 4) == 0) {
            struct lpos_sys_snapshot sys;
            struct lpos_sched_snapshot sh;
            lpos_hal_read_snapshot(&sys);
            lpos_hal_read_sched_snapshot(&sh);
            arg->sum_freq_khz += sys.cpu_freq_khz;
            arg->sum_uv       += sys.vdd_arm_uv;
            arg->sum_util     += sh.cpu[0].util_avg;
            arg->sum_pw       += sys.power_mw_est;
            arg->samples++;
        }
        iter++;
    }
    return NULL;
}

static size_t run_uclamp_phase(const char *label, int duty, uint32_t umin, uint32_t umax,
                               char *buf, size_t cap)
{
    struct uclamp_arg arg;
    pthread_t tid;
    uint32_t cnt;

    memset(&arg, 0, sizeof(arg));
    arg.duty_pct = duty;
    arg.umin     = umin;
    arg.umax     = umax;

    int step;
    if (!bench_guard_ok()) {
        return 0U;
    }
    /* Match main thread's uclamp_max so main sleep/wake never lifts rq->uclamp[MAX] */
    (void)apply_uclamp(0U, umax);
    g_phase_stop = 0;
    pthread_create(&tid, NULL, uclamp_worker, &arg);
    for (step = 0; step < 38 && !g_cancel && !g_phase_stop; step++) {
        usleep(100000);
        if ((step % 5) == 4 && !bench_guard_ok()) {
            g_phase_stop = 1;
            break;
        }
    }
    g_phase_stop = 1;
    pthread_join(tid, NULL);
    (void)apply_uclamp(0U, 1024U);

    cnt = (arg.samples > 0U) ? arg.samples : 1U;
    return (size_t)snprintf(buf, cap,
        "{\"label\":\"%s\",\"duty_pct\":%d,\"uclamp_min\":%u,\"uclamp_max\":%u,"
        "\"syscall_ok\":%s,\"avg_pelt_util\":%u,\"avg_freq_khz\":%u,"
        "\"avg_vdd_uv\":%u,\"avg_pw_mw\":%u}",
        label, duty, (unsigned int)umin, (unsigned int)umax,
        (arg.set_rc == 0) ? "true" : "false",
        (unsigned int)(arg.sum_util / cnt),
        (unsigned int)(arg.sum_freq_khz / cnt),
        (unsigned int)(arg.sum_uv / cnt),
        (unsigned int)(arg.sum_pw / cnt));
}

static int run_uclamp(void)
{
    static char out[8192];
    size_t off = 0U;

    if (is_thermal_throttled()) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"uclamp\",\"error\":\"THERMAL_THROTTLED\"}\n");
        save_and_print(out);
        return 1;
    }

    (void)lpos_hal_set_cpu_online(1, 0);
    (void)lpos_hal_set_cpu_online(2, 0);
    (void)lpos_hal_set_governor("schedutil");
    (void)lpos_hal_set_freq_bounds(600000U, 1608000U);
    usleep(300000);

    off += (size_t)snprintf(out + off, sizeof(out) - off,
                            "{\"ok\":true,\"mode\":\"uclamp\",\"governor\":\"schedutil\",\"phases\":[");
    off += run_uclamp_phase("baseline_15pct", 15, 0U, 1024U, out + off, sizeof(out) - off);
    if (!g_cancel) {
        off += (size_t)snprintf(out + off, sizeof(out) - off, ",");
        off += run_uclamp_phase("boost_uclamp_min_768", 15, 768U, 1024U, out + off, sizeof(out) - off);
    }
    if (!g_cancel) {
        off += (size_t)snprintf(out + off, sizeof(out) - off, ",");
        off += run_uclamp_phase("cap_uclamp_max_128_100pct", 100, 0U, 128U, out + off, sizeof(out) - off);
    }
    snprintf(out + off, sizeof(out) - off, "]}\n");

    if (g_cancel) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"uclamp\",\"cancelled\":true,\"error\":\"CANCELLED_OR_THERMAL\"}\n");
        save_and_print(out);
        return 1;
    }
    save_and_print(out);
    return 0;
}

/* =========================================================================
 * MODE 5: RACE-TO-IDLE ENERGY & EDP LAB (5 OPERATING POINTS, FIXED WORKLOAD)
 * ========================================================================= */
struct race_worker_arg {
    int      cpu_id;
    uint32_t iters;
    double   checksum;
};

static void *race_worker_fn(void *p)
{
    struct race_worker_arg *a = (struct race_worker_arg *)p;
    volatile double acc = 1.0001;
    uint32_t i;

    pin_to_cpu(a->cpu_id);
    for (i = 0U; i < a->iters && !g_cancel && !g_phase_stop; i++) {
        acc = acc * 1.0000017 + 0.0000031;
        acc = acc * 0.9999983 + 0.0000029;
        if (acc > 1e6) acc *= 1e-6;
    }
    a->checksum = acc;
    return NULL;
}

static size_t run_race_point(const char *label, int cores, uint32_t freq_khz,
                             uint32_t total_iters, uint32_t window_ms,
                             char *buf, size_t cap)
{
    struct race_worker_arg args[3];
    pthread_t tids[3];
    uint64_t t0, t_done, prev_ns, t_win_end;
    double e_active_mj = 0.0, e_idle_mj = 0.0;
    struct lpos_sys_snapshot sys;
    uint32_t avg_uv = 0U, avg_freq_khz = 0U, uv_cnt = 0U;
    uint64_t uv_sum = 0ULL, freq_sum = 0ULL;
    double active_ms;
    int deadline_met;
    int i;

    /* Check cancellation, thermal protection & lease validity BEFORE touching ANY CPU/freq! */
    if (!bench_guard_ok()) {
        return 0U;
    }

    /* Lock exact target cores & fixed OPP frequency */
    (void)lpos_hal_set_cpu_online(1, (cores >= 2) ? 1 : 0);
    (void)lpos_hal_set_cpu_online(2, (cores >= 3) ? 1 : 0);
    (void)lpos_hal_set_governor("performance");
    (void)lpos_hal_set_freq_bounds(freq_khz, freq_khz);
    usleep(120000);
    if (!bench_guard_ok()) {
        return 0U;
    }

    /* NEVER clear g_cancel here — only reset per-phase flag! */
    g_phase_stop = 0;
    t0 = now_ns();
    t_win_end = t0 + (uint64_t)window_ms * 1000000ULL;
    prev_ns = t0;
    for (i = 0; i < cores; i++) {
        args[i].cpu_id   = i;
        args[i].iters    = total_iters / (uint32_t)cores;
        args[i].checksum = 0.0;
        pthread_create(&tids[i], NULL, race_worker_fn, &args[i]);
    }

    /* Continuously sample & integrate active power until all workers finish */
    {
        int joined[3] = { 0, 0, 0 };
        int rem = cores;
        while (rem > 0 && !g_cancel && !g_phase_stop) {
            uint64_t now;
            double dt_s;
            usleep(60000);
            if (!bench_guard_ok()) {
                g_phase_stop = 1;
                break;
            }
            for (i = 0; i < cores; i++) {
                if (!joined[i] && pthread_tryjoin_np(tids[i], NULL) == 0) {
                    joined[i] = 1;
                    rem--;
                }
            }
            now = now_ns();
            dt_s = (double)(now - prev_ns) / 1e9;
            prev_ns = now;
            lpos_hal_read_snapshot(&sys);
            e_active_mj += (double)sys.power_mw_est * dt_s;
            uv_sum      += sys.vdd_arm_uv;
            freq_sum    += sys.cpu_freq_khz;
            uv_cnt++;
        }
        g_phase_stop = 1;
        for (i = 0; i < cores; i++) {
            if (!joined[i]) pthread_join(tids[i], NULL);
        }
    }
    if (g_cancel || !bench_guard_ok()) {
        return 0U;
    }
    t_done = now_ns();
    avg_uv       = (uv_cnt > 0U) ? (uint32_t)(uv_sum / uv_cnt) : 0U;
    avg_freq_khz = (uv_cnt > 0U) ? (uint32_t)(freq_sum / uv_cnt) : freq_khz;
    active_ms    = (double)(t_done - t0) / 1e6;
    deadline_met = (active_ms <= (double)window_ms) ? 1 : 0;

    /* Race-to-Idle: drop to low-power idle (1C @ 600MHz) and continuously integrate
     * actual idle snapshots for the remainder of the unified observation window! */
    (void)lpos_hal_set_cpu_online(1, 0);
    (void)lpos_hal_set_cpu_online(2, 0);
    (void)lpos_hal_set_governor("powersave");
    (void)lpos_hal_set_freq_bounds(600000U, 600000U);

    prev_ns = t_done;
    while (!g_cancel) {
        uint64_t now = now_ns();
        uint64_t step_us;
        double dt_s;
        if (now >= t_win_end) {
            break;
        }
        step_us = (t_win_end - now) / 1000ULL;
        if (step_us > 100000ULL) {
            step_us = 100000ULL;
        }
        if (step_us < 10000ULL) {
            step_us = 10000ULL;
        }
        usleep((useconds_t)step_us);
        if (!bench_guard_ok()) {
            return 0U;
        }
        now = now_ns();
        if (now > t_win_end) {
            now = t_win_end;
        }
        dt_s = (now > prev_ns) ? ((double)(now - prev_ns) / 1e9) : 0.0;
        prev_ns = now;
        lpos_hal_read_snapshot(&sys);
        e_idle_mj += (double)sys.power_mw_est * dt_s;
    }

    {
        double e_total = e_active_mj + e_idle_mj;
        double edp = e_total * (active_ms / 1000.0);
        return (size_t)snprintf(buf, cap,
            "{\"label\":\"%s\",\"cores\":%d,\"target_freq_khz\":%u,\"freq_khz\":%u,"
            "\"actual_avg_freq_khz\":%u,\"vdd_uv\":%u,\"deadline_met\":%s,"
            "\"window_ms\":%u,\"time_ms\":%.1f,\"active_mj\":%.1f,\"idle_mj\":%.1f,"
            "\"total_mj\":%.1f,\"edp\":%.1f}",
            label, cores, (unsigned int)freq_khz, (unsigned int)freq_khz,
            (unsigned int)avg_freq_khz, (unsigned int)avg_uv,
            deadline_met ? "true" : "false",
            (unsigned int)window_ms,
            active_ms, e_active_mj, e_idle_mj, e_total, edp);
    }
}

static int run_race(void)
{
    static char out[8192];
    uint32_t total_iters = g_quick ? 16000000U : 42000000U;
    /* 5000ms unified observation window comfortably covers slowest 1C@600MHz (~3.7s) */
    uint32_t window_ms   = g_quick ? 3000U : 5000U;
    uint32_t pm_base = 145U, pm_core = 65U;
    size_t off = 0U;

    if (is_thermal_throttled()) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"race\",\"error\":\"THERMAL_THROTTLED\"}\n");
        save_and_print(out);
        return 1;
    }

    lpos_hal_get_power_model(&pm_base, &pm_core);

    static const struct { const char *label; int cores; uint32_t freq; } pts[5] = {
        { "1C_600M",  1,  600000U },
        { "1C_1200M", 1, 1200000U },
        { "3C_600M",  3,  600000U },
        { "3C_1200M", 3, 1200000U },
        { "3C_1608M", 3, 1608000U },
    };
    int k;

    off += (size_t)snprintf(out + off, sizeof(out) - off,
        "{\"ok\":true,\"mode\":\"race\",\"fixed_iters\":%u,\"window_ms\":%u,"
        "\"power_model\":{\"base_mw\":%u,\"core_mw\":%u,\"source\":\"model_estimate\"},"
        "\"points\":[",
        (unsigned int)total_iters, (unsigned int)window_ms,
        (unsigned int)pm_base, (unsigned int)pm_core);
    for (k = 0; k < 5; k++) {
        size_t wrote;
        if (g_cancel || !bench_guard_ok()) {
            snprintf(out, sizeof(out),
                     "{\"ok\":false,\"mode\":\"race\",\"cancelled\":true,\"completed_points\":%d,\"error\":\"CANCELLED_OR_THERMAL\"}\n",
                     k);
            save_and_print(out);
            return 1;
        }
        if (k > 0) {
            off += (size_t)snprintf(out + off, sizeof(out) - off, ",");
        }
        wrote = run_race_point(pts[k].label, pts[k].cores, pts[k].freq,
                               total_iters, window_ms, out + off, sizeof(out) - off);
        if (wrote == 0U || g_cancel) {
            snprintf(out, sizeof(out),
                     "{\"ok\":false,\"mode\":\"race\",\"cancelled\":true,\"completed_points\":%d,\"error\":\"CANCELLED_OR_THERMAL\"}\n",
                     k);
            save_and_print(out);
            return 1;
        }
        off += wrote;
    }
    snprintf(out + off, sizeof(out) - off, "]}\n");

    save_and_print(out);
    return 0;
}

/* =========================================================================
 * MODE 6: IDLE BASELINE — 空闲底耗 / 驻留 / 唤醒延迟基准
 * 不施加计算负载, 仅采样空闲功耗、频率、温度, 并附一次空载唤醒延迟探针
 * ========================================================================= */
static int run_idle(int sec)
{
    static char out[8192];
    struct lpos_sys_snapshot s;
    struct lat_stats lat;
    double energy_mj = 0.0, pw_sum = 0.0, freq_sum = 0.0;
    uint32_t n = 0U;
    uint32_t susp_ok = 0U, susp_fail = 0U;
    uint64_t boot_ms = 0U;
    int32_t temp_min = INT32_MAX, temp_max = INT32_MIN;
    uint64_t t0, prev_ns, now;

    if (sec < 2) sec = 2;
    if (sec > 30) sec = 30;
    if (g_quick) sec = 3;

    if (is_thermal_throttled()) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"idle\",\"error\":\"THERMAL_THROTTLED\"}\n");
        save_and_print(out);
        return 1;
    }

    /* 先做一次 1s 空载唤醒延迟探针 */
    g_phase_stop = 0;
    measure_wakeup_latency(1000, &lat);
    if (!bench_guard_ok()) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"idle\",\"cancelled\":true,\"error\":\"CANCELLED_OR_THERMAL\"}\n");
        save_and_print(out);
        return 1;
    }

    g_phase_stop = 0;
    t0 = now_ns();
    prev_ns = t0;
    while (!g_cancel && !g_phase_stop &&
           (now_ns() - t0) < (uint64_t)sec * 1000000000ULL) {
        usleep(250000);
        if (!bench_guard_ok()) {
            g_phase_stop = 1;
            break;
        }
        now = now_ns();
        double dt_s = (double)(now - prev_ns) / 1e9;
        prev_ns = now;
        lpos_hal_read_snapshot(&s);
        energy_mj += (double)s.power_mw_est * dt_s;
        pw_sum    += (double)s.power_mw_est;
        freq_sum  += (double)s.cpu_freq_khz;
        susp_ok   = s.suspend_success;
        susp_fail = s.suspend_fail;
        boot_ms   = s.boot_ms;
        n++;
        if (s.temp_valid) {
            if (s.temp_mc < temp_min) temp_min = s.temp_mc;
            if (s.temp_mc > temp_max) temp_max = s.temp_mc;
        }
    }
    g_phase_stop = 1;

    if (g_cancel) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"idle\",\"cancelled\":true,\"error\":\"CANCELLED_OR_THERMAL\"}\n");
        save_and_print(out);
        return 1;
    }

    {
        double avg_pw   = (n > 0U) ? (pw_sum / (double)n) : 0.0;
        double avg_freq = (n > 0U) ? (freq_sum / (double)n) : 0.0;
        int32_t tmin = (temp_min == INT32_MAX) ? 0 : temp_min;
        int32_t tmax = (temp_max == INT32_MIN) ? 0 : temp_max;
        snprintf(out, sizeof(out),
            "{\"ok\":true,\"mode\":\"idle\",\"duration_s\":%d,\"samples\":%u,"
            "\"avg_pw_mw\":%.1f,\"avg_freq_khz\":%.1f,"
            "\"temp_min_mc\":%d,\"temp_max_mc\":%d,\"energy_mj\":%.1f,"
            "\"ts_ms\":%llu,\"suspend_success\":%u,\"suspend_fail\":%u,"
            "\"wakeup_latency\":{\"samples\":%u,\"p50_us\":%u,\"p95_us\":%u,"
            "\"p99_us\":%u,\"max_us\":%u,\"sched_wait_us\":%llu}}\n",
            sec, n, avg_pw, avg_freq, (int)tmin, (int)tmax, energy_mj,
            (unsigned long long)boot_ms, susp_ok, susp_fail,
            lat.samples, lat.p50_us, lat.p95_us, lat.p99_us, lat.max_us,
            (unsigned long long)lat.sched_wait_us);
    }

    save_and_print(out);
    return 0;
}

/* =========================================================================
 * MODE 7: GOVERNOR COMPARISON — 同一 50% 占空比负载下对比各调频器能效
 * 仅遍历内核 scaling_available_governors 中实际可用的调频器
 * ========================================================================= */
struct gov_arg {
    uint64_t freq_sum;
    uint64_t pw_sum;
};

static void *gov_worker_fn(void *p)
{
    struct gov_arg *arg = (struct gov_arg *)p;
    volatile double sink = 1.0;

    pin_to_cpu(0);
    while (!g_cancel && !g_phase_stop) {
        busy_spin_us(40000ULL, &sink);   /* 40ms busy */
        usleep(40000U);                  /* 40ms idle -> 50% duty */
    }
    (void)arg;
    return NULL;
}

static int run_gov(int sec)
{
    static char out[16384];
    static const char *govs[] = { "schedutil", "powersave", "performance" };
    char avail[128];
    size_t off = 0U;
    int first = 1;
    int i;

    if (sec < 2) sec = 2;
    if (sec > 20) sec = 20;
    if (g_quick) sec = 3;

    (void)lpos_read_str("/sys/devices/system/cpu/cpu0/cpufreq/scaling_available_governors",
                        avail, sizeof(avail));

    if (is_thermal_throttled()) {
        snprintf(out, sizeof(out),
                 "{\"ok\":false,\"mode\":\"gov\",\"error\":\"THERMAL_THROTTLED\"}\n");
        save_and_print(out);
        return 1;
    }

    off += (size_t)snprintf(out + off, sizeof(out) - off,
        "{\"ok\":true,\"mode\":\"gov\",\"duration_s\":%d,\"governors\":[", sec);

    for (i = 0; i < (int)(sizeof(govs) / sizeof(govs[0])); i++) {
        struct gov_arg arg;
        pthread_t tid;
        struct lpos_sys_snapshot s;
        uint64_t t0, prev_ns, now;
        double energy_mj = 0.0, dt_s;
        uint32_t n = 0U;

        /* 内核未列出的调频器跳过 (x86 自测环境下 avail 为空则全部尝试) */
        if (avail[0] != '\0' && strstr(avail, govs[i]) == NULL) {
            continue;
        }
        if (!bench_guard_ok()) {
            break;
        }

        memset(&arg, 0, sizeof(arg));
        (void)lpos_hal_set_cpu_online(1, 0);
        (void)lpos_hal_set_cpu_online(2, 0);
        (void)lpos_hal_set_governor(govs[i]);
        (void)lpos_hal_set_freq_bounds(600000U, 1608000U);
        usleep(300000);

        g_phase_stop = 0;
        t0 = now_ns();
        prev_ns = t0;
        pthread_create(&tid, NULL, gov_worker_fn, &arg);

        while (!g_cancel && !g_phase_stop &&
               (now_ns() - t0) < (uint64_t)sec * 1000000000ULL) {
            usleep(200000);
            if (!bench_guard_ok()) {
                g_phase_stop = 1;
                break;
            }
            now = now_ns();
            dt_s = (double)(now - prev_ns) / 1e9;
            prev_ns = now;
            lpos_hal_read_snapshot(&s);
            energy_mj += (double)s.power_mw_est * dt_s;
            arg.freq_sum += s.cpu_freq_khz;
            arg.pw_sum   += s.power_mw_est;
            n++;
        }
        g_phase_stop = 1;
        pthread_join(tid, NULL);

        if (g_cancel) {
            snprintf(out, sizeof(out),
                     "{\"ok\":false,\"mode\":\"gov\",\"cancelled\":true,"
                     "\"error\":\"CANCELLED_OR_THERMAL\"}\n");
            save_and_print(out);
            return 1;
        }

        if (!first) {
            off += (size_t)snprintf(out + off, (off < sizeof(out)) ? (sizeof(out) - off) : 0U, ",");
        }
        first = 0;
        {
            double avg_freq = (n > 0U) ? ((double)arg.freq_sum / (double)n) : 0.0;
            double avg_pw   = (n > 0U) ? ((double)arg.pw_sum / (double)n) : 0.0;
            off += (size_t)snprintf(out + off, (off < sizeof(out)) ? (sizeof(out) - off) : 0U,
                "{\"governor\":\"%s\",\"avg_freq_khz\":%.1f,\"avg_pw_mw\":%.1f,"
                "\"energy_mj\":%.1f,\"samples\":%u}",
                govs[i], avg_freq, avg_pw, energy_mj, n);
        }
    }
    snprintf(out + off, (off < sizeof(out)) ? (sizeof(out) - off) : 0U, "]}\n");

    save_and_print(out);
    return g_cancel ? 1 : 0;
}

int main(int argc, char **argv)
{
    int i;
    int rc = 1;
    char orig_gov[32] = "schedutil";
    char err_json[512];
    const char *mode;
    uint32_t lease_ms = 120000U;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);
    if (lpos_config_load("/userdata/lpos/etc/lpos.conf", &g_cfg) != 0) {
        lpos_config_defaults(&g_cfg);
    }
    lpos_hal_sys_init();
    lpos_hal_set_power_model(g_cfg.power_base_mw, g_cfg.power_core_mw);

    if (argc < 2) {
        fprintf(stderr,
                "用法: lpos_bench <burn|pelt|cfs|uclamp|race|idle|gov> [选项]\n"
                "  全局: [--quick] [--report <路径>] [--max-temp-mc <毫摄氏度>]\n"
                "  burn   [--threads 3] [--sec 12] [--duration 12] [--ddr-mb 8]\n"
                "  pelt   [--compare|--single]\n"
                "  cfs    [--sec 8] [--duration 8]\n"
                "  uclamp\n"
                "  race   (Race-to-Idle 5档能效与EDP对比)\n"
                "  idle   [--sec 5]  空闲底耗 / 唤醒延迟基准\n"
                "  gov    [--sec 4]  调频器能效对比 (schedutil/powersave/performance)\n");
        return 1;
    }

    mode = argv[1];

    /* 扫描全局选项 (与具体模式无关) */
    for (i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--quick") == 0) {
            g_quick = 1;
        } else if (strcmp(argv[i], "--report") == 0 && i + 1 < argc) {
            strncpy(g_report_path, argv[++i], sizeof(g_report_path) - 1U);
            g_report_path[sizeof(g_report_path) - 1U] = '\0';
        } else if (strcmp(argv[i], "--max-temp-mc") == 0 && i + 1 < argc) {
            g_temp_limit_mc = (int32_t)atoi(argv[++i]);
        }
    }

    if (strcmp(mode, "burn") != 0 && strcmp(mode, "pelt") != 0 &&
        strcmp(mode, "cfs") != 0 && strcmp(mode, "uclamp") != 0 &&
        strcmp(mode, "race") != 0 && strcmp(mode, "idle") != 0 &&
        strcmp(mode, "gov") != 0) {
        fprintf(stderr, "未知压测模式: %s\n", mode);
        return 1;
    }

    (void)lpos_read_str("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor",
                        orig_gov, sizeof(orig_gov));
    if (bench_lease_acquire(mode, lease_ms, err_json, sizeof(err_json)) != 0) {
        save_and_print(err_json);
        return 1;
    }

    if (strcmp(mode, "burn") == 0) {
        int threads = 3, sec = 12, ddr_mb = 8;
        for (i = 2; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--threads") == 0) threads = atoi(argv[++i]);
            else if (strcmp(argv[i], "--sec") == 0 || strcmp(argv[i], "--duration") == 0)
                sec = atoi(argv[++i]);
            else if (strcmp(argv[i], "--ddr-mb") == 0) ddr_mb = atoi(argv[++i]);
        }
        rc = run_burn(threads, sec, ddr_mb);
    } else if (strcmp(mode, "pelt") == 0) {
        int compare = 1;
        for (i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--single") == 0) compare = 0;
            if (strcmp(argv[i], "--compare") == 0) compare = 1;
        }
        rc = run_pelt(compare);
    } else if (strcmp(mode, "cfs") == 0) {
        int sec = 8;
        for (i = 2; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--sec") == 0 || strcmp(argv[i], "--duration") == 0)
                sec = atoi(argv[++i]);
        }
        rc = run_cfs(sec);
    } else if (strcmp(mode, "uclamp") == 0) {
        rc = run_uclamp();
    } else if (strcmp(mode, "race") == 0) {
        rc = run_race();
    } else if (strcmp(mode, "idle") == 0) {
        int sec = 5;
        for (i = 2; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--sec") == 0 || strcmp(argv[i], "--duration") == 0)
                sec = atoi(argv[++i]);
        }
        rc = run_idle(sec);
    } else if (strcmp(mode, "gov") == 0) {
        int sec = 4;
        for (i = 2; i + 1 < argc; i++) {
            if (strcmp(argv[i], "--sec") == 0 || strcmp(argv[i], "--duration") == 0)
                sec = atoi(argv[++i]);
        }
        rc = run_gov(sec);
    }

    bench_lease_release(orig_gov);
    return rc;
}
