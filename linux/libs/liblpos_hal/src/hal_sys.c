/* SPDX-License-Identifier: MIT */
#include "lpos_hal.h"
#include "lpos_core.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LPOS_FDCACHE_SIZE  (12U)

struct fd_cache_entry {
    char path[160];
    int  fd;
};

static char     g_vdd_arm_path[320] = "";
static double   g_saradc_scale      = 1.7578125;
static uint64_t g_prev_cpu_total    = 0ULL;
static uint64_t g_prev_cpu_idle     = 0ULL;
static uint32_t g_prev_irq_total    = 0U;
static uint64_t g_prev_irq_ms       = 0ULL;
static uint32_t g_prev_cpu_mask     = 0U;
static uint32_t g_power_base_mw     = 145U;
static uint32_t g_power_core_mw     = 65U;
static int      g_sys_inited        = 0;
static struct fd_cache_entry g_fdcache[LPOS_FDCACHE_SIZE];

/* Shared /proc/interrupts parse cache: snapshot irq_total and the per-line probe
 * reuse one parse per telemetry cycle instead of scanning the table twice. */
static int               g_irq_cache_valid  = 0;
static uint64_t          g_irq_cache_ms     = 0ULL;
static size_t            g_irq_cache_count = 0U;
static struct lpos_irq_line g_irq_cache[LPOS_MAX_IRQ_LINES];

/*
 * Lazily cached read-only fds for stable sysfs nodes touched every telemetry
 * cycle. Re-reading a sysfs node requires lseek(0) + read; the fd stays open
 * for process lifetime, avoiding repeated open()/close() syscalls on the hot path.
 * Entries are opened O_CLOEXEC; the table is fixed-size and allocation-free.
 */
static int cached_read_str(const char *path, char *buf, size_t cap)
{
    int fd = -1;
    int cached_slot = -1;
    size_t off = 0U;
    ssize_t n;
    int saved = 0;
    int i;

    if (!path || !buf || cap < 2U) {
        return -EINVAL;
    }
    for (i = 0; i < (int)LPOS_FDCACHE_SIZE; i++) {
        if (g_fdcache[i].fd >= 0 && strcmp(g_fdcache[i].path, path) == 0) {
            fd = g_fdcache[i].fd;
            cached_slot = i;
            break;
        }
    }
    if (fd < 0) {
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return -errno;
        }
        for (i = 0; i < (int)LPOS_FDCACHE_SIZE; i++) {
            if (g_fdcache[i].fd < 0) {
                snprintf(g_fdcache[i].path, sizeof(g_fdcache[i].path), "%s", path);
                g_fdcache[i].fd = fd;
                cached_slot = i;
                break;
            }
        }
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        saved = errno;
        if (cached_slot < 0) {
            close(fd);
        }
        return -saved;
    }
    while (off + 1U < cap) {
        n = read(fd, buf + off, cap - 1U - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            saved = errno;
            break;
        }
        if (n == 0) {
            break;
        }
        off += (size_t)n;
    }
    if (cached_slot < 0) {
        close(fd);
    }
    if (off == 0U && saved != 0) {
        return -saved;
    }
    buf[off] = '\0';
    while (off > 0U && (buf[off - 1U] == '\n' || buf[off - 1U] == '\r' ||
                        buf[off - 1U] == ' ')) {
        buf[--off] = '\0';
    }
    return 0;
}

static int cached_read_i64(const char *path, int64_t *out)
{
    char buf[64];
    int rc = cached_read_str(path, buf, sizeof(buf));
    if (rc != 0) {
        return rc;
    }
    return lpos_parse_i64(buf, out);
}

void lpos_hal_set_power_model(uint32_t base_mw, uint32_t core_mw)
{
    if (base_mw >= 10U && base_mw <= 5000U) {
        g_power_base_mw = base_mw;
    }
    if (core_mw >= 5U && core_mw <= 2000U) {
        g_power_core_mw = core_mw;
    }
}

void lpos_hal_get_power_model(uint32_t *base_mw, uint32_t *core_mw)
{
    if (base_mw) *base_mw = g_power_base_mw;
    if (core_mw) *core_mw = g_power_core_mw;
}

static void discover_vdd_arm_regulator(void)
{
    DIR *d = opendir("/sys/class/regulator");
    struct dirent *de;

    if (!d) {
        return;
    }
    while ((de = readdir(d)) != NULL) {
        char npath[320];
        char name[64];
        if (strncmp(de->d_name, "regulator.", 10) != 0) {
            continue;
        }
        snprintf(npath, sizeof(npath), "/sys/class/regulator/%.64s/name", de->d_name);
        if (lpos_read_str(npath, name, sizeof(name)) == 0) {
            if (strcmp(name, "vdd_arm") == 0 || strcmp(name, "vdd_cpu") == 0) {
                snprintf(g_vdd_arm_path, sizeof(g_vdd_arm_path),
                         "/sys/class/regulator/%.64s/microvolts", de->d_name);
                break;
            }
        }
    }
    closedir(d);
}

static void discover_saradc_scale(void)
{
    char buf[64];
    if (lpos_read_str("/sys/bus/iio/devices/iio:device0/in_voltage_scale", buf, sizeof(buf)) == 0) {
        double v = strtod(buf, NULL);
        if (v > 0.1 && v < 100.0) {
            g_saradc_scale = v;
        }
    }
}

void lpos_hal_sys_init(void)
{
    int i;
    if (!g_sys_inited) {
        for (i = 0; i < (int)LPOS_FDCACHE_SIZE; i++) {
            g_fdcache[i].fd = -1;
            g_fdcache[i].path[0] = '\0';
        }
    }
    if (g_sys_inited) {
        return;
    }
    discover_vdd_arm_regulator();
    discover_saradc_scale();
    g_sys_inited = 1;
}

static uint32_t read_cpu_util_x10(void)
{
    char line[256];
    unsigned long long u = 0, n = 0, s = 0, id = 0, iow = 0, irq = 0, sirq = 0, st = 0;
    uint64_t total, idle;
    uint32_t util = 0U;

    /* /proc/stat re-read through the cached fd (lseek 0 + block read). */
    if (cached_read_str("/proc/stat", line, sizeof(line)) != 0) {
        return 0U;
    }
    {
        int matched = sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                             &u, &n, &s, &id, &iow, &irq, &sirq, &st);
        if (matched >= 4) {
            idle  = (uint64_t)(id + iow);
            total = (uint64_t)(u + n + s + id + iow + irq + sirq + st);
            if (g_prev_cpu_total > 0ULL && total > g_prev_cpu_total) {
                uint64_t dt = total - g_prev_cpu_total;
                uint64_t di = (idle >= g_prev_cpu_idle) ? (idle - g_prev_cpu_idle) : 0ULL;
                if (di < dt) {
                    util = (uint32_t)(((dt - di) * 1000ULL) / dt);
                }
            }
            g_prev_cpu_total = total;
            g_prev_cpu_idle  = idle;
        }
    }
    return (util <= 1000U) ? util : 1000U;
}

/* Parse /proc/interrupts into the caller array. Shared by the snapshot total and
 * the per-line probe. Returns 0 on success, negative errno when unreadable. */
static int parse_interrupts_lines(struct lpos_irq_line *arr, size_t cap, size_t *out_n)
{
    FILE *fp;
    char line[320];
    size_t n = 0U;

    if (!arr || cap == 0U || !out_n) {
        return -EINVAL;
    }
    *out_n = 0U;
    fp = fopen("/proc/interrupts", "r");
    if (!fp) {
        return -errno;
    }
    if (!fgets(line, sizeof(line), fp)) {
        fclose(fp);
        return 0;
    }
    while (fgets(line, sizeof(line), fp) && n < cap) {
        char *colon = strchr(line, ':');
        char *p;
        char *id_s;
        size_t id_len;
        uint64_t sum = 0ULL;
        int col_cnt = 0;

        if (!colon) {
            continue;
        }
        id_s = line;
        while (*id_s == ' ' || *id_s == '\t') {
            id_s++;
        }
        id_len = (size_t)(colon - id_s);
        if (id_len == 0U || strncmp(id_s, "Err", 3) == 0 || strncmp(id_s, "FIQ", 3) == 0) {
            continue;
        }
        if (id_len >= sizeof(arr[n].irq_id)) {
            id_len = sizeof(arr[n].irq_id) - 1U;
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
            col_cnt++;
        }
        if (col_cnt == 0 || sum == 0ULL) {
            continue;
        }
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        memset(&arr[n], 0, sizeof(arr[n]));
        memcpy(arr[n].irq_id, id_s, id_len);
        arr[n].irq_id[id_len] = '\0';
        {
            char *nl = strpbrk(p, "\r\n");
            if (nl) {
                *nl = '\0';
            }
            /* Collapse excessive spaces inside IRQ description */
            size_t di = 0U;
            int prev_sp = 0;
            while (*p && di + 1U < sizeof(arr[n].name)) {
                if (*p == ' ' || *p == '\t') {
                    if (!prev_sp && di > 0U) {
                        arr[n].name[di++] = ' ';
                        prev_sp = 1;
                    }
                } else {
                    arr[n].name[di++] = *p;
                    prev_sp = 0;
                }
                p++;
            }
            arr[n].name[di] = '\0';
            if (di == 0U) {
                snprintf(arr[n].name, sizeof(arr[n].name), "IRQ_%s", arr[n].irq_id);
            }
        }
        arr[n].total = sum;
        n++;
    }
    fclose(fp);
    *out_n = n;
    return 0;
}

static int irq_cache_refresh(uint32_t max_age_ms)
{
    uint64_t now = lpos_boot_ms();
    size_t count = 0U;
    int rc;

    if (g_irq_cache_valid &&
        (max_age_ms == 0U || now - g_irq_cache_ms <= (uint64_t)max_age_ms)) {
        return 0;
    }
    rc = parse_interrupts_lines(g_irq_cache, LPOS_MAX_IRQ_LINES, &count);
    if (rc == 0) {
        g_irq_cache_count = count;
        g_irq_cache_valid = 1;
        g_irq_cache_ms = now;
    } else {
        g_irq_cache_valid = 0;
        g_irq_cache_count = 0U;
    }
    return rc;
}

static uint32_t read_irq_total(void)
{
    size_t i;
    uint64_t sum = 0ULL;

    if (irq_cache_refresh(0U) != 0) {
        return 0U;
    }
    for (i = 0U; i < g_irq_cache_count; i++) {
        sum += g_irq_cache[i].total;
    }
    return (sum <= UINT32_MAX) ? (uint32_t)sum : UINT32_MAX;
}

static uint32_t count_enabled_clocks(void)
{
    FILE *fp = fopen("/sys/kernel/debug/clk/clk_summary", "r");
    char line[256];
    uint32_t cnt = 0U;

    if (!fp) {
        return 0U;
    }
    while (fgets(line, sizeof(line), fp)) {
        char name[64];
        int en = 0, prep = 0;
        if (sscanf(line, " %63s %d %d", name, &en, &prep) == 3) {
            if (en > 0) {
                cnt++;
            }
        }
    }
    fclose(fp);
    return cnt;
}

static void read_meminfo(uint32_t *total_kb, uint32_t *avail_kb)
{
    FILE *fp = fopen("/proc/meminfo", "r");
    char line[128];

    *total_kb = 0U;
    *avail_kb = 0U;
    if (!fp) {
        return;
    }
    while (fgets(line, sizeof(line), fp)) {
        unsigned long v = 0UL;
        if (sscanf(line, "MemTotal: %lu kB", &v) == 1) {
            *total_kb = (uint32_t)v;
        } else if (sscanf(line, "MemAvailable: %lu kB", &v) == 1) {
            *avail_kb = (uint32_t)v;
        }
    }
    fclose(fp);
}

int lpos_hal_read_suspend_stats(uint32_t *success, uint32_t *fail)
{
    FILE *fp = fopen("/sys/kernel/debug/suspend_stats", "r");
    char line[128];

    if (success) *success = 0U;
    if (fail)    *fail    = 0U;
    if (!fp) {
        return -errno;
    }
    while (fgets(line, sizeof(line), fp)) {
        unsigned int v = 0U;
        if (success && sscanf(line, "success: %u", &v) == 1) {
            *success = v;
        } else if (fail && sscanf(line, "fail: %u", &v) == 1) {
            *fail = v;
        }
    }
    fclose(fp);
    return 0;
}

/*
 * RK3506G2 dynamic + static power estimation model (mW):
 * Calibrated against RK3506 datasheet & live vdd_arm/DVFS measurements:
 *   - Base SoC/DDR3L/PMU active static baseline: ~145 mW
 *   - Per-online-core DVFS dynamic term: P_core = 65 mW * (V/0.9V)^2 * (f/1.0GHz) * (0.30 + 0.70*util)
 */
static uint32_t estimate_power_mw(uint32_t freq_khz, uint32_t vdd_uv,
                                  uint32_t cores, uint32_t util_x10)
{
    double v_ratio = (vdd_uv > 100000U) ? ((double)vdd_uv / 900000.0) : 1.0;
    double f_ratio = (freq_khz > 0U) ? ((double)freq_khz / 1000000.0) : 0.6;
    double u_frac  = (double)util_x10 / 1000.0;
    double c_cnt   = (cores > 0U) ? (double)cores : 1.0;
    double dyn     = c_cnt * (double)g_power_core_mw * (v_ratio * v_ratio) * f_ratio * (0.30 + 0.70 * u_frac);
    double total   = (double)g_power_base_mw + dyn;
    return (uint32_t)(total + 0.5);
}

int lpos_hal_read_snapshot(struct lpos_sys_snapshot *out)
{
    int64_t val = 0;
    unsigned int i;
    uint64_t now_ms;

    if (!out) {
        return -EINVAL;
    }
    if (!g_sys_inited) {
        lpos_hal_sys_init();
    }
    memset(out, 0, sizeof(*out));
    now_ms = lpos_mono_ms();
    out->mono_ms = now_ms;
    out->boot_ms = lpos_boot_ms();
    out->saradc_scale_mv = g_saradc_scale;

    if (cached_read_i64("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", &val) == 0) {
        out->cpu_freq_khz = (uint32_t)val;
    }
    if (cached_read_i64("/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq", &val) == 0) {
        out->cpu_min_khz = (uint32_t)val;
    }
    if (cached_read_i64("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", &val) == 0) {
        out->cpu_max_khz = (uint32_t)val;
    }
    if (cached_read_str("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor",
                      out->governor, sizeof(out->governor)) != 0) {
        snprintf(out->governor, sizeof(out->governor), "unknown");
    }

    /* CPU0..CPU2 online mask */
    out->cpu_online_mask = 1U;
    out->cpu_online_cnt  = 1U;
    for (i = 1U; i < 3U; i++) {
        char path[80];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%u/online", i);
        if (cached_read_i64(path, &val) == 0 && val > 0) {
            out->cpu_online_mask |= (1U << i);
            out->cpu_online_cnt++;
        }
    }

    out->cpu_util_x10 = read_cpu_util_x10();

    if (g_vdd_arm_path[0] != '\0' && cached_read_i64(g_vdd_arm_path, &val) == 0) {
        out->vdd_arm_uv = (uint32_t)val;
    }
    if (cached_read_i64("/sys/class/thermal/thermal_zone0/temp", &val) == 0) {
        out->temp_mc    = (int32_t)val;
        out->temp_valid = 1;
    } else {
        out->temp_valid = 0;
    }

    for (i = 0U; i < LPOS_SARADC_CHANNELS; i++) {
        char path[96];
        snprintf(path, sizeof(path),
                 "/sys/bus/iio/devices/iio:device0/in_voltage%u_raw", i);
        if (cached_read_i64(path, &val) == 0 && val >= 0) {
            out->saradc_raw[i] = (uint16_t)val;
            out->saradc_mv[i]  = (uint16_t)((double)val * g_saradc_scale + 0.5);
        }
    }

    out->irq_total = read_irq_total();
    /* Skip diff on CPU hotplug mask changes because /proc/interrupts adds/removes CPU columns */
    if (g_prev_irq_ms > 0ULL && now_ms > g_prev_irq_ms &&
        g_prev_cpu_mask == out->cpu_online_mask &&
        out->irq_total >= g_prev_irq_total) {
        uint64_t dt_ms = now_ms - g_prev_irq_ms;
        out->irq_rate = (uint32_t)(((uint64_t)(out->irq_total - g_prev_irq_total) * 1000ULL) / dt_ms);
    }
    g_prev_irq_total = out->irq_total;
    g_prev_irq_ms    = now_ms;
    g_prev_cpu_mask  = out->cpu_online_mask;

    out->clk_enabled = count_enabled_clocks();
    read_meminfo(&out->mem_total_kb, &out->mem_avail_kb);
    (void)lpos_hal_read_suspend_stats(&out->suspend_success, &out->suspend_fail);

    out->power_mw_est = estimate_power_mw(out->cpu_freq_khz, out->vdd_arm_uv,
                                          out->cpu_online_cnt, out->cpu_util_x10);
    return 0;
}

int lpos_hal_set_governor(const char *gov)
{
    if (!gov || gov[0] == '\0') {
        return -EINVAL;
    }
    return lpos_write_str("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", gov);
}

int lpos_hal_set_freq_bounds(uint32_t min_khz, uint32_t max_khz)
{
    int rc1 = 0;
    int rc2 = 0;

    if (min_khz > max_khz && max_khz > 0U) {
        return -EINVAL;
    }
    /* Raise max first, then adjust min, then lower max if needed to avoid EINVAL */
    if (max_khz > 0U) {
        rc1 = lpos_write_i64("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq",
                             (int64_t)max_khz);
    }
    if (min_khz > 0U) {
        rc2 = lpos_write_i64("/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq",
                             (int64_t)min_khz);
    }
    if (rc1 != 0 && max_khz > 0U) {
        rc1 = lpos_write_i64("/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq",
                             (int64_t)max_khz);
    }
    return (rc1 != 0) ? rc1 : rc2;
}

int lpos_hal_set_cpu_online(int cpu_id, int online)
{
    char path[80];
    int64_t cur = -1;

    if (cpu_id <= 0 || cpu_id >= 3) {
        return -EINVAL;
    }
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/online", cpu_id);
    if (lpos_read_i64(path, &cur) == 0 && (cur != 0) == (online != 0)) {
        return 0;
    }
    return lpos_write_i64(path, online ? 1 : 0);
}

int lpos_hal_kernel_wakelock_acquire(const char *name)
{
    if (!name || name[0] == '\0') {
        return -EINVAL;
    }
    return lpos_write_str("/sys/power/wake_lock", name);
}

int lpos_hal_kernel_wakelock_release(const char *name)
{
    if (!name || name[0] == '\0') {
        return -EINVAL;
    }
    return lpos_write_str("/sys/power/wake_unlock", name);
}

int lpos_hal_read_wakeup_sources(struct lpos_wakeup_src *arr, size_t cap, size_t *out_n)
{
    FILE *fp;
    char line[320];
    size_t n = 0U;

    if (!arr || cap == 0U || !out_n) {
        return -EINVAL;
    }
    *out_n = 0U;
    fp = fopen("/sys/kernel/debug/wakeup_sources", "r");
    if (!fp) {
        return -errno;
    }
    /* Skip header line */
    if (!fgets(line, sizeof(line), fp)) {
        fclose(fp);
        return 0;
    }
    while (fgets(line, sizeof(line), fp)) {
        struct lpos_wakeup_src ws;
        unsigned long long act_c = 0, evt_c = 0, wake_c = 0, exp_c = 0;
        unsigned long long act_since = 0, tot_t = 0, max_t = 0, last_ch = 0, prev_t = 0;
        char *tab;

        memset(&ws, 0, sizeof(ws));
        tab = strchr(line, '\t');
        if (!tab) {
            continue;
        }
        {
            size_t nlen = (size_t)(tab - line);
            while (nlen > 0U && (line[nlen - 1U] == ' ' || line[nlen - 1U] == '\t')) {
                nlen--;
            }
            if (nlen >= sizeof(ws.name)) {
                nlen = sizeof(ws.name) - 1U;
            }
            memcpy(ws.name, line, nlen);
            ws.name[nlen] = '\0';
        }
        if (sscanf(tab + 1, "%llu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &act_c, &evt_c, &wake_c, &exp_c, &act_since,
                   &tot_t, &max_t, &last_ch, &prev_t) >= 7) {
            if (act_since == 0ULL && act_c == 0ULL && tot_t == 0ULL) {
                continue;
            }
            ws.active_count    = (uint64_t)act_c;
            ws.event_count     = (uint64_t)evt_c;
            ws.wakeup_count    = (uint64_t)wake_c;
            ws.active_since_ms = (uint64_t)act_since;
            ws.total_time_ms   = (uint64_t)tot_t;
            ws.max_time_ms     = (uint64_t)max_t;
            if (n < cap) {
                arr[n++] = ws;
            }
        }
    }
    fclose(fp);
    *out_n = n;
    return 0;
}

int lpos_hal_read_irq_lines_cached(struct lpos_irq_line *arr, size_t cap,
                                   size_t *out_n, uint32_t max_age_ms)
{
    size_t i;
    size_t n;
    int rc;

    if (!arr || cap == 0U || !out_n) {
        return -EINVAL;
    }
    *out_n = 0U;
    rc = irq_cache_refresh(max_age_ms);
    if (rc != 0) {
        return rc;
    }
    n = (g_irq_cache_count < cap) ? g_irq_cache_count : cap;
    for (i = 0U; i < n; i++) {
        arr[i] = g_irq_cache[i];
    }
    *out_n = n;
    return 0;
}

int lpos_hal_read_irq_lines(struct lpos_irq_line *arr, size_t cap, size_t *out_n)
{
    return lpos_hal_read_irq_lines_cached(arr, cap, out_n, 200U);
}

int lpos_hal_enter_mem_suspend(void)
{
    sync();
    return lpos_write_str("/sys/power/state", "mem");
}

int lpos_hal_ftrace_ctrl(int enable, char *out_info, size_t cap)
{
    const char *base = "/sys/kernel/debug/tracing";
    char path[160];

    snprintf(path, sizeof(path), "%s/tracing_on", base);
    if (enable) {
        (void)lpos_write_str(path, "0");
        snprintf(path, sizeof(path), "%s/trace", base);
        (void)lpos_write_str(path, "");
        snprintf(path, sizeof(path), "%s/events/power/cpu_frequency/enable", base);
        (void)lpos_write_str(path, "1");
        snprintf(path, sizeof(path), "%s/events/power/cpu_idle/enable", base);
        (void)lpos_write_str(path, "1");
        snprintf(path, sizeof(path), "%s/events/power/suspend_resume/enable", base);
        (void)lpos_write_str(path, "1");
        snprintf(path, sizeof(path), "%s/tracing_on", base);
        if (lpos_write_str(path, "1") != 0) {
            if (out_info && cap > 0U) {
                snprintf(out_info, cap, "ftrace_unavailable");
            }
            return -ENOENT;
        }
        if (out_info && cap > 0U) {
            snprintf(out_info, cap, "ftrace_enabled");
        }
    } else {
        (void)lpos_write_str(path, "0");
        snprintf(path, sizeof(path), "%s/events/power/cpu_frequency/enable", base);
        (void)lpos_write_str(path, "0");
        snprintf(path, sizeof(path), "%s/events/power/cpu_idle/enable", base);
        (void)lpos_write_str(path, "0");
        snprintf(path, sizeof(path), "%s/events/power/suspend_resume/enable", base);
        (void)lpos_write_str(path, "0");
        if (out_info && cap > 0U) {
            snprintf(out_info, cap, "%s/trace", base);
        }
    }
    return 0;
}

/*
 * Onboard "run" heartbeat LED: RK3506G-CORE GPIO0_A0 (Linux gpio0, GPIO_ACTIVE_LOW).
 * Lives in VD_PMU Always-On GPIO0 domain so OFF state is held across ARMOFF_DDRPD deep sleep.
 */
static int g_led_ready = 0;
static int g_led_state = -1;

int lpos_hal_led_init(void)
{
    if (access("/sys/class/gpio/gpio0/direction", F_OK) != 0) {
        (void)lpos_write_str("/sys/class/gpio/export", "0");
    }
    if (access("/sys/class/gpio/gpio0/direction", F_OK) != 0) {
        g_led_ready = 0;
        return -ENOENT;
    }
    (void)lpos_write_str("/sys/class/gpio/gpio0/active_low", "0");
    if (lpos_write_str("/sys/class/gpio/gpio0/direction", "out") != 0) {
        g_led_ready = 0;
        return -EIO;
    }
    g_led_ready = 1;
    g_led_state = -1;
    return lpos_hal_led_set(1);
}

int lpos_hal_led_set(int on)
{
    int want = on ? 1 : 0;
    if (!g_led_ready) {
        return -ENOENT;
    }
    if (g_led_state == want) {
        return 0;
    }
    /* GPIO0_A0 is GPIO_ACTIVE_LOW: value "0" = LED ON, value "1" = LED OFF */
    if (lpos_write_str("/sys/class/gpio/gpio0/value", want ? "0" : "1") != 0) {
        return -EIO;
    }
    g_led_state = want;
    return 0;
}

int lpos_hal_read_thermal_zones(struct lpos_thermal_zone *arr, size_t cap, size_t *out_n)
{
    DIR *d;
    struct dirent *de;
    size_t n = 0U;

    if (!arr || cap == 0U || !out_n) {
        return -EINVAL;
    }
    *out_n = 0U;
    d = opendir("/sys/class/thermal");
    if (!d) {
        return -errno;
    }
    while ((de = readdir(d)) != NULL) {
        unsigned int id = 0U;
        char tpath[320];
        char ttype[32];
        int64_t t = 0;

        if (sscanf(de->d_name, "thermal_zone%u", &id) != 1) {
            continue;
        }
        if (n >= cap) {
            break;
        }
        snprintf(tpath, sizeof(tpath), "/sys/class/thermal/%.64s/temp", de->d_name);
        {
            char type_path[320];
            snprintf(type_path, sizeof(type_path),
                     "/sys/class/thermal/%.64s/type", de->d_name);
            ttype[0] = '\0';
            (void)lpos_read_str(type_path, ttype, sizeof(ttype));
        }
        snprintf(arr[n].type, sizeof(arr[n].type), "%s", ttype);
        arr[n].id = (int)id;
        arr[n].temp_mc = 0;
        arr[n].valid = 0;
        if (cached_read_i64(tpath, &t) == 0) {
            arr[n].temp_mc = (int32_t)t;
            arr[n].valid = 1;
        }
        n++;
    }
    closedir(d);
    *out_n = n;
    return 0;
}

int lpos_hal_read_cpufreq_residency(struct lpos_cpufreq_op *arr, size_t cap, size_t *out_n)
{
    FILE *fp;
    char line[128];
    size_t n = 0U;

    if (!arr || cap == 0U || !out_n) {
        return -EINVAL;
    }
    *out_n = 0U;
    fp = fopen("/sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state", "r");
    if (!fp) {
        return -errno;
    }
    while (fgets(line, sizeof(line), fp)) {
        unsigned int freq_khz = 0U;
        unsigned long long ticks = 0ULL;
        if (sscanf(line, "%u %llu", &freq_khz, &ticks) == 2 && n < cap) {
            arr[n].freq_khz     = freq_khz;
            arr[n].residency_10ms = (uint64_t)ticks;
            n++;
        }
    }
    fclose(fp);
    *out_n = n;
    return 0;
}

int lpos_hal_read_proc_stat(struct lpos_proc_stat *out, uint64_t *intr_total,
                             uint64_t *ctxt, uint64_t *btime)
{
    FILE *fp;
    char line[256];

    if (!out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    if (intr_total) { *intr_total = 0ULL; }
    if (ctxt)       { *ctxt = 0ULL; }
    if (btime)      { *btime = 0ULL; }

    fp = fopen("/proc/stat", "r");
    if (!fp) {
        return -errno;
    }
    while (fgets(line, sizeof(line), fp)) {
        unsigned long long a = 0, b = 0, c = 0, d = 0, e = 0, f = 0, g = 0, h = 0;
        unsigned long long v = 0ULL;

        if (sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &a, &b, &c, &d, &e, &f, &g, &h) == 8) {
            out->user     = a;
            out->nice     = b;
            out->system   = c;
            out->idle     = d;
            out->iowait   = e;
            out->irq      = f;
            out->softirq  = g;
            out->steal    = h;
            out->idle_all = d + e;
            out->total    = a + b + c + d + e + f + g + h;
        } else if (sscanf(line, "intr %llu", &v) == 1) {
            if (intr_total) { *intr_total = v; }
        } else if (sscanf(line, "ctxt %llu", &v) == 1) {
            if (ctxt) { *ctxt = v; }
        } else if (sscanf(line, "btime %llu", &v) == 1) {
            if (btime) { *btime = v; }
        }
    }
    fclose(fp);
    return 0;
}

int lpos_hal_read_rtc(uint64_t *unix_ms, int *valid)
{
    struct timespec ts;

    if (valid)   { *valid = 0; }
    if (unix_ms) { *unix_ms = 0ULL; }
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return -errno;
    }
    if (unix_ms) {
        *unix_ms = (uint64_t)ts.tv_sec * 1000ULL +
                   (uint64_t)(ts.tv_nsec / 1000000L);
    }
    if (valid) {
        *valid = 1;
    }
    return 0;
}
