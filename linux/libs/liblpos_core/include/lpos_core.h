/* SPDX-License-Identifier: MIT */
#ifndef LPOS_CORE_H
#define LPOS_CORE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

enum lpos_log_level {
    LPOS_LOG_ERROR = 0,
    LPOS_LOG_WARN  = 1,
    LPOS_LOG_INFO  = 2,
    LPOS_LOG_DEBUG = 3,
};

struct lpos_config {
    char     powerd_sock[128];
    char     telemetryd_sock[128];
    char     rpmsg_dev[128];
    char     tsdb_primary_dir[128];
    char     tsdb_fallback_dir[128];
    char     blackbox_dir[128];
    char     log_dir[128];
    char     default_profile[32];
    uint32_t telemetry_interval_ms;
    uint32_t eco_idle_ms;
    uint32_t doze_idle_ms;
    uint32_t doze_maint_ms;
    uint32_t doze_min_sleep_s;
    uint32_t doze_max_sleep_s;
    uint32_t wakelock_leak_ms;
    int32_t  thermal_high_mc;
    int32_t  thermal_recover_mc;
    uint32_t m0_sample_period_s;
    int32_t  m0_temp_hi_mc;
    uint32_t m0_arm_sleep_s;
    uint32_t tsdb_max_file_kb;
    uint32_t tsdb_max_files;
    uint32_t balanced_max_khz;
    uint32_t eco_max_khz;
    uint32_t power_base_mw;
    uint32_t power_core_mw;
    int      log_level;
    /* v3.3: log throttling / deferred flush tuning (0 = legacy unlimited / flush-each) */
    uint32_t log_rate_window_ms;
    uint32_t log_rate_max_per_window;
    uint32_t log_flush_ms;
};

/* Logging */
void lpos_log_init(const char *tag, const char *file_path, int level, size_t max_bytes);
void lpos_log_close(void);
void lpos_log_msg(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/*
 * v3.3 log throttling / batching tuning.
 *   window_ms        : sliding window length used by the per-level token bucket (ms).
 *   max_per_window   : max INFO/DEBUG records admitted per window; 0 = unlimited.
 *   min_flush_ms     : INFO/DEBUG records are buffered and fflush()'d at most this
 *                      often; 0 = flush every record (legacy behavior). WARN/ERROR
 *                      are always flushed immediately.
 * Calling before lpos_log_init() is harmless; values are reset by lpos_log_init().
 */
void     lpos_log_throttle_configure(uint32_t window_ms, uint32_t max_per_window,
                                     uint32_t min_flush_ms);
/* Number of INFO/DEBUG records dropped by the throttle since last init. */
uint32_t lpos_log_dropped_count(void);

/* Strict integer parse helper: rejects empty strings, overflow and trailing garbage.
 * Returns 0 on success, -EINVAL/-ERANGE on failure. */
int lpos_parse_i64(const char *s, int64_t *out);

#define LPOS_ERR(fmt, ...)  lpos_log_msg(LPOS_LOG_ERROR, fmt, ##__VA_ARGS__)
#define LPOS_WARN(fmt, ...) lpos_log_msg(LPOS_LOG_WARN,  fmt, ##__VA_ARGS__)
#define LPOS_INFO(fmt, ...) lpos_log_msg(LPOS_LOG_INFO,  fmt, ##__VA_ARGS__)
#define LPOS_DBG(fmt, ...)  lpos_log_msg(LPOS_LOG_DEBUG, fmt, ##__VA_ARGS__)

/* Monotonic / boottime / wall clocks */
uint64_t lpos_mono_ms(void);
uint64_t lpos_boot_ms(void);
uint64_t lpos_real_ms(void);

/* Sysfs & filesystem helpers */
int lpos_read_str(const char *path, char *buf, size_t cap);
int lpos_read_i64(const char *path, int64_t *out);
int lpos_write_str(const char *path, const char *val);
int lpos_write_i64(const char *path, int64_t val);
int lpos_mkdir_p(const char *dir, mode_t mode);

/* Unix domain socket IPC helpers */
int lpos_ipc_listen(const char *sock_path);
int lpos_ipc_request(const char *sock_path, const char *req,
                     char *resp, size_t resp_cap, int timeout_ms);
int lpos_write_all(int fd, const void *buf, size_t len);

/* JSON string escaping (returns bytes written excluding NUL) */
size_t lpos_json_escape(const char *src, char *dst, size_t cap);

/* Configuration */
void lpos_config_defaults(struct lpos_config *cfg);
int  lpos_config_load(const char *path, struct lpos_config *cfg);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_CORE_H */
