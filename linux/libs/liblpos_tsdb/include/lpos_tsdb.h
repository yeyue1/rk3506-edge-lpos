/* SPDX-License-Identifier: MIT */
/*
 * liblpos_tsdb — Crash-Safe Rotating Binary WAL Time-Series Store
 *
 * On-disk record layout (little-endian):
 *   [ struct lpos_tsdb_rec_hdr (24 bytes) ][ payload (payload_len bytes) ]
 *
 * Crash safety:
 *   - Every record carries magic ("TSDB"), version, type, payload_len, boot_ms, and IEEE CRC32.
 *   - On open/repair, torn or corrupted trailing bytes are detected and ftruncate()'d cleanly.
 *   - Advisory flock() on <dir>/.tsdb.lock makes concurrent appends/queries across
 *     lpos_powerd, lpos_telemetryd, and lpos-ctl strictly atomic.
 *   - Automatic failover from primary_dir (e.g. /mnt/sdcard/lpos/tsdb) to fallback_dir
 *     (/userdata/lpos/tsdb) when SD card is not mounted or unwritable.
 */
#ifndef LPOS_TSDB_H
#define LPOS_TSDB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LPOS_TSDB_MAGIC          (0x54534442U) /* "TSDB" */
#define LPOS_TSDB_VERSION        (1U)
#define LPOS_TSDB_MAX_PAYLOAD    (512U)

enum lpos_tsdb_rec_type {
    TSDB_REC_ANY          = 0,
    TSDB_REC_TELEMETRY    = 1,
    TSDB_REC_M0_SAMPLE    = 2,
    TSDB_REC_EVENT        = 3,
    TSDB_REC_SLEEP_CYCLE  = 4,
    TSDB_REC_M0_SAMPLE_V2 = 5,
};

struct lpos_tsdb_rec_hdr {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t payload_len;
    uint32_t crc32;
    uint64_t boot_ms;
};

struct lpos_rec_telemetry {
    uint32_t cpu_freq_khz;
    uint32_t vdd_arm_uv;
    int32_t  temp_mc;
    uint32_t cpu_online_mask;
    uint32_t cpu_util_x10;
    uint32_t irq_rate;
    uint32_t clk_enabled;
    uint32_t power_mw_est;
    uint16_t saradc_mv[8];
    int32_t  m0_temp_mc;
    uint32_t m0_ticks_s;
    uint32_t m0_flags;
    uint8_t  power_state;
    uint8_t  profile;
    uint8_t  active_wakelocks;
    uint8_t  m0_online;
};

struct lpos_rec_m0_sample {
    uint32_t tick_s;
    uint32_t temp_raw;
    int32_t  temp_mc;
    uint32_t flags;
};

struct lpos_rec_m0_sample_v2 {
    uint32_t tick_s;
    uint32_t temp_raw;
    int32_t  temp_mc;
    uint32_t flags;
    uint32_t boot_id;
    uint32_t sample_seq;
};

struct lpos_rec_event {
    uint32_t code;
    char     tag[24];
    char     detail[96];
};

struct lpos_rec_sleep_cycle {
    uint32_t seq;
    uint32_t duration_ms;
    uint32_t m0_ticks_before;
    uint32_t m0_ticks_after;
    uint32_t m0_samples_drained;
    uint32_t suspend_success;
    uint32_t suspend_fail;
    int32_t  result;
};

struct lpos_tsdb_record {
    struct lpos_tsdb_rec_hdr hdr;
    uint8_t payload[LPOS_TSDB_MAX_PAYLOAD];
};

struct lpos_tsdb_stats {
    char     active_dir[160];
    int      using_fallback;
    uint32_t segment_count;
    uint32_t current_segment_id;
    uint64_t total_bytes;
    uint64_t total_records;
    uint32_t repairs_count;
    uint64_t repaired_bytes;
    uint32_t corrupt_segments;
    uint32_t read_errors;
    uint32_t write_errors;
    int32_t  last_write_err;
    uint64_t last_write_ok_boot_ms;
    uint32_t failovers_count;
    int      healthy;
};

struct lpos_tsdb {
    char     primary_dir[160];
    char     fallback_dir[160];
    char     active_dir[160];
    int      using_fallback;
    uint32_t max_file_bytes;
    uint32_t max_files;
    uint32_t repairs_count;
    uint64_t repaired_bytes;
    uint32_t corrupt_segments;
    uint32_t read_errors;
    uint32_t write_errors;
    int32_t  last_write_err;
    uint64_t last_write_ok_boot_ms;
    uint32_t failovers_count;
    uint32_t dir_generation;
    int      force_next_seg;
    int      lock_fd;
    /* O(1) incremental stats cache to avoid full WAL scans on every stats query */
    int      cache_valid;
    uint32_t cache_seg_count;
    uint32_t cache_cur_id;
    uint64_t cache_cur_size;
    uint64_t cache_total_bytes;
    uint64_t cache_total_records;
    /* v3.3: throttled-sync bookkeeping */
    uint64_t last_sync_boot_ms;
    /* v3.4: bytes appended since the last successful fdatasync */
    uint64_t pending_bytes;
};

uint32_t lpos_crc32_ieee(const void *data, size_t len);

int  lpos_tsdb_open(struct lpos_tsdb *db,
                    const char *primary_dir,
                    const char *fallback_dir,
                    uint32_t max_file_kb,
                    uint32_t max_files);
void lpos_tsdb_close(struct lpos_tsdb *db);

/*
 * v3.3.1: tune the primary-directory probe window used by lpos_tsdb_open()
 * while the SD card is still racing mount. On a healthy primary the first
 * probe succeeds immediately (no sleep). `max_wait_ms` is the total retry
 * budget (0 = disable retries, used by unit tests); `interval_ms` is the
 * poll interval (0 falls back to the built-in 100 ms).
 */
void lpos_tsdb_open_retry_config(uint32_t max_wait_ms, uint32_t interval_ms);

int  lpos_tsdb_append(struct lpos_tsdb *db,
                      uint16_t type,
                      uint64_t boot_ms,
                      const void *payload,
                      uint32_t payload_len,
                      int do_sync);

int  lpos_tsdb_sync(struct lpos_tsdb *db);

/* v3.3: one batch of records appended to the active segment in a single open/write
 * pass, with at most one fdatasync when do_sync is set. Every record still carries
 * its own CRC32, so crash recovery semantics are unchanged. */
struct lpos_tsdb_batch_entry {
    uint16_t type;
    uint64_t boot_ms;
    const void *payload;
    uint32_t payload_len;
};

int  lpos_tsdb_append_batch(struct lpos_tsdb *db,
                            const struct lpos_tsdb_batch_entry *entries,
                            size_t count, int do_sync);

/*
 * v3.4: batch append with explicit written-count out-param.
 * On success *out_written == count. On partial failure *out_written holds the
 * number of records actually persisted before the error; callers may retry only
 * entries[*out_written..] to avoid duplicating the already-written prefix.
 * `out_written` may be NULL.
 */
int  lpos_tsdb_append_batch_ex(struct lpos_tsdb *db,
                               const struct lpos_tsdb_batch_entry *entries,
                               size_t count, int do_sync,
                               size_t *out_written);

/* Bytes appended since the last successful fdatasync (0 after sync/open). */
uint64_t lpos_tsdb_pending_bytes(struct lpos_tsdb *db);

/*
 * fdatasync the active segment only if at least `min_interval_ms` elapsed since
 * the last sync (0 = force a sync). Returns 0 when synced or safely skipped,
 * negative errno on I/O failure.
 */
int  lpos_tsdb_sync_if_due(struct lpos_tsdb *db, uint32_t min_interval_ms);

int  lpos_tsdb_tail(struct lpos_tsdb *db,
                    uint16_t type_filter,
                    struct lpos_tsdb_record *out,
                    size_t cap,
                    size_t *out_count);

typedef void (*lpos_tsdb_visit_cb)(const struct lpos_tsdb_record *rec, void *user_ctx);

/*
 * Incrementally reads ONLY bytes appended since (*cursor_seg_id, *cursor_offset),
 * invoking `cb` for every CRC32-verified record matching `type_mask`
 * (bit (1U << rec.hdr.type), or 0xFFFFFFFFU for all types).
 */
int  lpos_tsdb_read_since(struct lpos_tsdb *db,
                          uint32_t *cursor_seg_id,
                          uint64_t *cursor_offset,
                          uint32_t type_mask,
                          lpos_tsdb_visit_cb cb,
                          void *user_ctx);

int  lpos_tsdb_last_m0_identity(struct lpos_tsdb *db,
                                uint32_t *boot_id_out,
                                uint32_t *sample_seq_out);

int  lpos_tsdb_stats(struct lpos_tsdb *db, struct lpos_tsdb_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_TSDB_H */
