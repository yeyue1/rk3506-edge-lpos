/* SPDX-License-Identifier: MIT */
#include "lpos_core.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void lpos_config_defaults(struct lpos_config *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->powerd_sock, sizeof(cfg->powerd_sock), "/var/run/lpos_powerd.sock");
    snprintf(cfg->telemetryd_sock, sizeof(cfg->telemetryd_sock), "/var/run/lpos_telemetryd.sock");
    snprintf(cfg->rpmsg_dev, sizeof(cfg->rpmsg_dev), "/dev/ttyRPMSG0");
    snprintf(cfg->tsdb_primary_dir, sizeof(cfg->tsdb_primary_dir), "/mnt/sdcard/lpos/tsdb");
    snprintf(cfg->tsdb_fallback_dir, sizeof(cfg->tsdb_fallback_dir), "/userdata/lpos/tsdb");
    snprintf(cfg->blackbox_dir, sizeof(cfg->blackbox_dir), "/userdata/lpos/blackbox");
    snprintf(cfg->log_dir, sizeof(cfg->log_dir), "/userdata/lpos/log");
    snprintf(cfg->default_profile, sizeof(cfg->default_profile), "BALANCED");

    cfg->telemetry_interval_ms = 1000U;
    cfg->eco_idle_ms           = 15000U;
    cfg->doze_idle_ms          = 60000U;
    cfg->doze_maint_ms         = 5000U;
    cfg->doze_min_sleep_s      = 6U;
    cfg->doze_max_sleep_s      = 14U;
    cfg->wakelock_leak_ms      = 15000U;
    cfg->thermal_high_mc       = 65000;
    cfg->thermal_recover_mc    = 55000;
    cfg->m0_sample_period_s    = 3U;
    cfg->m0_temp_hi_mc         = 65000;
    cfg->m0_arm_sleep_s        = 10U;
    cfg->tsdb_max_file_kb      = 512U;
    cfg->tsdb_max_files        = 8U;
    cfg->balanced_max_khz      = 1200000U;
    cfg->eco_max_khz           = 600000U;
    cfg->power_base_mw         = 145U;
    cfg->power_core_mw         = 65U;
    cfg->log_level             = LPOS_LOG_INFO;
    cfg->log_rate_window_ms    = 1000U;
    cfg->log_rate_max_per_window = 0U;
    cfg->log_flush_ms          = 0U;
}

static char *trim_ws(char *s)
{
    size_t n;
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    n = strlen(s);
    while (n > 0U && isspace((unsigned char)s[n - 1U])) {
        s[--n] = '\0';
    }
    return s;
}

/* Parse an unsigned integer; on malformed/overflowing/garbage input keep `def`. */
static uint32_t parse_u32(const char *v, uint32_t def)
{
    char *endp;
    unsigned long u;

    if (!v || *v == '\0') {
        return def;
    }
    errno = 0;
    u = strtoul(v, &endp, 10);
    if (errno != 0 || endp == v) {
        return def;
    }
    while (*endp == ' ' || *endp == '\t') {
        endp++;
    }
    if (*endp != '\0') {
        return def;
    }
    return (uint32_t)u;
}

static int32_t parse_i32(const char *v, int32_t def)
{
    char *endp;
    long l;

    if (!v || *v == '\0') {
        return def;
    }
    errno = 0;
    l = strtol(v, &endp, 10);
    if (errno != 0 || endp == v) {
        return def;
    }
    while (*endp == ' ' || *endp == '\t') {
        endp++;
    }
    if (*endp != '\0') {
        return def;
    }
    return (int32_t)l;
}

static uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

int lpos_config_load(const char *path, struct lpos_config *cfg)
{
    FILE *fp;
    char line[256];

    if (!cfg) {
        return -1;
    }
    lpos_config_defaults(cfg);
    if (!path || path[0] == '\0') {
        return 0;
    }

    fp = fopen(path, "r");
    if (!fp) {
        return -1;
    }

    while (fgets(line, sizeof(line), fp)) {
        char *p;
        char *eq;
        char *k;
        char *v;
        size_t llen = strlen(line);

        /* Overlong line: fgets filled the buffer before the newline. Drain the
         * remainder so the trailing fragment is not parsed as a bogus key.
         * The check must run before trim_ws strips the trailing '\n'. */
        if (llen == sizeof(line) - 1U && line[llen - 1U] != '\n') {
            int ch;
            while ((ch = fgetc(fp)) != EOF && ch != '\n') {
                /* drop remainder */
            }
            continue;
        }

        p = trim_ws(line);

        if (*p == '\0' || *p == '#' || *p == ';' || *p == '[') {
            continue;
        }
        eq = strchr(p, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        k = trim_ws(p);
        v = trim_ws(eq + 1);

        if (strcmp(k, "powerd_sock") == 0) {
            snprintf(cfg->powerd_sock, sizeof(cfg->powerd_sock), "%s", v);
        } else if (strcmp(k, "telemetryd_sock") == 0) {
            snprintf(cfg->telemetryd_sock, sizeof(cfg->telemetryd_sock), "%s", v);
        } else if (strcmp(k, "rpmsg_dev") == 0) {
            snprintf(cfg->rpmsg_dev, sizeof(cfg->rpmsg_dev), "%s", v);
        } else if (strcmp(k, "tsdb_primary_dir") == 0) {
            snprintf(cfg->tsdb_primary_dir, sizeof(cfg->tsdb_primary_dir), "%s", v);
        } else if (strcmp(k, "tsdb_fallback_dir") == 0) {
            snprintf(cfg->tsdb_fallback_dir, sizeof(cfg->tsdb_fallback_dir), "%s", v);
        } else if (strcmp(k, "blackbox_dir") == 0) {
            snprintf(cfg->blackbox_dir, sizeof(cfg->blackbox_dir), "%s", v);
        } else if (strcmp(k, "log_dir") == 0) {
            snprintf(cfg->log_dir, sizeof(cfg->log_dir), "%s", v);
        } else if (strcmp(k, "default_profile") == 0) {
            snprintf(cfg->default_profile, sizeof(cfg->default_profile), "%s", v);
        } else if (strcmp(k, "telemetry_interval_ms") == 0) {
            cfg->telemetry_interval_ms = clamp_u32(parse_u32(v, cfg->telemetry_interval_ms), 250U, 3600000U);
        } else if (strcmp(k, "eco_idle_ms") == 0) {
            cfg->eco_idle_ms = parse_u32(v, cfg->eco_idle_ms);
        } else if (strcmp(k, "doze_idle_ms") == 0) {
            cfg->doze_idle_ms = parse_u32(v, cfg->doze_idle_ms);
        } else if (strcmp(k, "doze_maint_ms") == 0) {
            cfg->doze_maint_ms = parse_u32(v, cfg->doze_maint_ms);
        } else if (strcmp(k, "doze_min_sleep_s") == 0) {
            cfg->doze_min_sleep_s = parse_u32(v, cfg->doze_min_sleep_s);
        } else if (strcmp(k, "doze_max_sleep_s") == 0) {
            cfg->doze_max_sleep_s = parse_u32(v, cfg->doze_max_sleep_s);
        } else if (strcmp(k, "wakelock_leak_ms") == 0) {
            cfg->wakelock_leak_ms = parse_u32(v, cfg->wakelock_leak_ms);
        } else if (strcmp(k, "thermal_high_mc") == 0) {
            cfg->thermal_high_mc = parse_i32(v, cfg->thermal_high_mc);
        } else if (strcmp(k, "thermal_recover_mc") == 0) {
            cfg->thermal_recover_mc = parse_i32(v, cfg->thermal_recover_mc);
        } else if (strcmp(k, "m0_sample_period_s") == 0) {
            cfg->m0_sample_period_s = parse_u32(v, cfg->m0_sample_period_s);
        } else if (strcmp(k, "m0_temp_hi_mc") == 0) {
            cfg->m0_temp_hi_mc = parse_i32(v, cfg->m0_temp_hi_mc);
        } else if (strcmp(k, "m0_arm_sleep_s") == 0) {
            cfg->m0_arm_sleep_s = parse_u32(v, cfg->m0_arm_sleep_s);
        } else if (strcmp(k, "tsdb_max_file_kb") == 0) {
            cfg->tsdb_max_file_kb = parse_u32(v, cfg->tsdb_max_file_kb);
        } else if (strcmp(k, "tsdb_max_files") == 0) {
            cfg->tsdb_max_files = parse_u32(v, cfg->tsdb_max_files);
        } else if (strcmp(k, "balanced_max_khz") == 0) {
            cfg->balanced_max_khz = parse_u32(v, cfg->balanced_max_khz);
        } else if (strcmp(k, "eco_max_khz") == 0) {
            cfg->eco_max_khz = parse_u32(v, cfg->eco_max_khz);
        } else if (strcmp(k, "power_base_mw") == 0) {
            cfg->power_base_mw = parse_u32(v, cfg->power_base_mw);
        } else if (strcmp(k, "power_core_mw") == 0) {
            cfg->power_core_mw = parse_u32(v, cfg->power_core_mw);
        } else if (strcmp(k, "log_level") == 0) {
            cfg->log_level = (int)clamp_u32(parse_u32(v, (uint32_t)cfg->log_level), 0U, 3U);
        } else if (strcmp(k, "log_rate_window_ms") == 0) {
            cfg->log_rate_window_ms = clamp_u32(parse_u32(v, cfg->log_rate_window_ms), 0U, 600000U);
        } else if (strcmp(k, "log_rate_max_per_window") == 0) {
            cfg->log_rate_max_per_window = clamp_u32(parse_u32(v, cfg->log_rate_max_per_window), 0U, 100000U);
        } else if (strcmp(k, "log_flush_ms") == 0) {
            cfg->log_flush_ms = clamp_u32(parse_u32(v, cfg->log_flush_ms), 0U, 10000U);
        }
    }

    fclose(fp);
    return 0;
}
