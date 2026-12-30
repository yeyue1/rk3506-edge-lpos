/* SPDX-License-Identifier: MIT */
#include "telemetry_conf.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static void apply_defaults(struct telem_opts *o)
{
    o->tsdb_batch_max_records  = 8U;
    o->tsdb_sync_period_ms      = 10000U;
    o->idle_interval_ms         = 5000U;
    o->batterystats_idle_divisor = 2U;
    o->evidence_period_ms        = 2000U;
    o->guard_freq_stuck_ticks   = 3U;
    o->guard_suspend_fail_ticks  = 2U;
    o->guard_power_regress_ratio = 1.8;
    o->guard_min_util_x10        = 100U;
    o->idle_sample_interval_ms   = 3000U;
    o->idle_enter_ticks          = 3U;
}

static int match_section(const char *cur, const char *want)
{
    return cur[0] != '\0' && strcmp(cur, want) == 0;
}

void telemetry_conf_load(const char *path, struct telem_opts *o)
{
    FILE *fp;
    char line[256];
    char section[32] = "";
    int64_t v_int;
    double v_dbl;

    if (!o) {
        return;
    }
    apply_defaults(o);
    if (!path || path[0] == '\0') {
        return;
    }

    fp = fopen(path, "r");
    if (!fp) {
        return;
    }

    while (fgets(line, sizeof(line), fp)) {
        char *p = trim_ws(line);
        char *eq;
        char *k;
        char *v;

        if (*p == '\0' || *p == '#' || *p == ';') {
            continue;
        }
        if (*p == '[') {
            char *close = strchr(p, ']');
            size_t len;
            if (close) {
                len = (size_t)(close - p - 1);
                if (len >= sizeof(section)) {
                    len = sizeof(section) - 1U;
                }
                memcpy(section, p + 1, len);
                section[len] = '\0';
            }
            continue;
        }
        eq = strchr(p, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        k = trim_ws(p);
        v = trim_ws(eq + 1);

        if (match_section(section, "telemetry") || match_section(section, "telemetryd")) {
            if (strcmp(k, "telemetry_sync_period_s") == 0) {
                v_int = (int64_t)strtol(v, NULL, 10);
                if (v_int >= 1 && v_int <= 300) {
                    o->tsdb_sync_period_ms = (uint32_t)v_int * 1000U;
                }
            } else if (strcmp(k, "telemetry_idle_interval_ms") == 0) {
                v_int = (int64_t)strtol(v, NULL, 10);
                if (v_int >= 500 && v_int <= 60000) {
                    o->idle_interval_ms = (uint32_t)v_int;
                }
            } else if (strcmp(k, "batterystats_idle_divisor") == 0) {
                v_int = (int64_t)strtol(v, NULL, 10);
                if (v_int >= 1 && v_int <= 10) {
                    o->batterystats_idle_divisor = (uint32_t)v_int;
                }
            } else if (strcmp(k, "evidence_period_ms") == 0) {
                v_int = (int64_t)strtol(v, NULL, 10);
                if (v_int >= 250 && v_int <= 30000) {
                    o->evidence_period_ms = (uint32_t)v_int;
                }
            } else if (strcmp(k, "guard_freq_stuck_ticks") == 0) {
                v_int = (int64_t)strtol(v, NULL, 10);
                if (v_int >= 1 && v_int <= 30) {
                    o->guard_freq_stuck_ticks = (uint32_t)v_int;
                }
            } else if (strcmp(k, "guard_suspend_fail_ticks") == 0) {
                v_int = (int64_t)strtol(v, NULL, 10);
                if (v_int >= 1 && v_int <= 30) {
                    o->guard_suspend_fail_ticks = (uint32_t)v_int;
                }
            } else if (strcmp(k, "guard_power_regress_ratio") == 0) {
                v_dbl = strtod(v, NULL);
                if (v_dbl >= 1.1 && v_dbl <= 10.0) {
                    o->guard_power_regress_ratio = v_dbl;
                }
            } else if (strcmp(k, "guard_min_util_x10") == 0) {
                v_int = (int64_t)strtol(v, NULL, 10);
                if (v_int >= 0 && v_int <= 1000) {
                    o->guard_min_util_x10 = (uint32_t)v_int;
                }
            } else if (strcmp(k, "tsdb_batch_max_records") == 0) {
                v_int = (int64_t)strtol(v, NULL, 10);
                if (v_int >= 1 && v_int <= 64) {
                    o->tsdb_batch_max_records = (uint32_t)v_int;
                }
            } else if (strcmp(k, "idle_sample_interval_ms") == 0) {
                v_int = (int64_t)strtol(v, NULL, 10);
                if (v_int >= 0 && v_int <= 60000) {
                    o->idle_sample_interval_ms = (uint32_t)v_int;
                }
            } else if (strcmp(k, "idle_enter_ticks") == 0) {
                v_int = (int64_t)strtol(v, NULL, 10);
                if (v_int >= 1 && v_int <= 30) {
                    o->idle_enter_ticks = (uint32_t)v_int;
                }
            }
        }
    }

    fclose(fp);
}
