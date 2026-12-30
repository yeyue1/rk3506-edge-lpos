/* SPDX-License-Identifier: MIT */
#include "lpos_tsdb.h"
#include "lpos_core.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static uint32_t g_crc32_tab[256];
static int      g_crc32_tab_ready = 0;

/*
 * Boot-race convergence:
 *   - On open, the primary (SD card) dir is probed with a short retry window so
 *     a daemon started before the card finished mounting does not permanently
 *     fork to the fallback WAL.
 *   - When an instance commits to the fallback dir it drops a small hint file
 *     there recording its active_dir + boot time. Later-starting peers read the
 *     fresh hint and co-locate on the same directory instead of splitting the
 *     WAL across primary/fallback.
 */
#define LPOS_TSDB_PRIMARY_RETRY_MAX_MS      4000U
#define LPOS_TSDB_PRIMARY_RETRY_INTERVAL_MS 100U
#define LPOS_TSDB_HINT_FRESH_MAX_MS         30000U
#define LPOS_TSDB_HINT_NAME                 ".tsdb_active_hint"

static uint32_t g_open_retry_max_ms     = LPOS_TSDB_PRIMARY_RETRY_MAX_MS;
static uint32_t g_open_retry_interval_ms = LPOS_TSDB_PRIMARY_RETRY_INTERVAL_MS;

void lpos_tsdb_open_retry_config(uint32_t max_wait_ms, uint32_t interval_ms)
{
    g_open_retry_max_ms = max_wait_ms;
    g_open_retry_interval_ms = (interval_ms == 0U)
                               ? LPOS_TSDB_PRIMARY_RETRY_INTERVAL_MS : interval_ms;
}

static void init_crc32_table(void)
{
    uint32_t i;
    int b;
    if (g_crc32_tab_ready) {
        return;
    }
    for (i = 0U; i < 256U; i++) {
        uint32_t c = i;
        for (b = 0; b < 8; b++) {
            c = (c & 1U) ? ((c >> 1) ^ 0xEDB88320U) : (c >> 1);
        }
        g_crc32_tab[i] = c;
    }
    g_crc32_tab_ready = 1;
}

uint32_t lpos_crc32_ieee(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFU;
    size_t i;

    if (!g_crc32_tab_ready) {
        init_crc32_table();
    }
    for (i = 0U; i < len; i++) {
        crc = g_crc32_tab[(crc ^ p[i]) & 0xFFU] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFU;
}

static uint32_t compute_record_crc(const struct lpos_tsdb_rec_hdr *hdr,
                                   const void *payload)
{
    struct lpos_tsdb_rec_hdr tmp = *hdr;
    uint8_t buf[sizeof(struct lpos_tsdb_rec_hdr) + LPOS_TSDB_MAX_PAYLOAD];

    tmp.crc32 = 0U;
    memcpy(buf, &tmp, sizeof(tmp));
    if (hdr->payload_len > 0U && payload) {
        memcpy(buf + sizeof(tmp), payload, hdr->payload_len);
    }
    return lpos_crc32_ieee(buf, sizeof(tmp) + hdr->payload_len);
}

static int is_sdcard_mounted(const char *path)
{
    struct stat st_sd;
    struct stat st_parent;

    if (strncmp(path, "/mnt/sdcard", 11) != 0) {
        return 1;
    }
    if (stat("/mnt/sdcard", &st_sd) != 0 || stat("/mnt", &st_parent) != 0) {
        return 0;
    }
    return (st_sd.st_dev != st_parent.st_dev) ? 1 : 0;
}

static int dir_is_writable(const char *dir)
{
    char probe[224];
    int fd;

    if (!dir || dir[0] == '\0') {
        return 0;
    }
    if (!is_sdcard_mounted(dir)) {
        return 0;
    }
    if (lpos_mkdir_p(dir, 0755) != 0) {
        return 0;
    }
    snprintf(probe, sizeof(probe), "%s/.lpos_write_test", dir);
    fd = open(probe, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return 0;
    }
    close(fd);
    (void)unlink(probe);
    return 1;
}

static void hint_path(const char *dir, char *out, size_t cap)
{
    snprintf(out, cap, "%s/%s", dir, LPOS_TSDB_HINT_NAME);
}

/* Persist the active_dir this instance committed to, next to the given dir. */
static void hint_write(const char *dir, const char *active_dir)
{
    char path[224];
    char body[224];
    int fd;

    if (!dir || dir[0] == '\0' || !active_dir || active_dir[0] == '\0') {
        return;
    }
    if (lpos_mkdir_p(dir, 0755) != 0) {
        return;
    }
    hint_path(dir, path, sizeof(path));
    snprintf(body, sizeof(body), "active_dir=%s\nboot_ms=%llu\n",
             active_dir, (unsigned long long)lpos_boot_ms());
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return;
    }
    (void)lpos_write_all(fd, body, strlen(body));
    close(fd);
}

/*
 * Read a previously persisted active_dir hint. Returns 0 and fills `active_out`
 * when the hint is present and fresh (written during the current boot);
 * -ENOENT when absent, -ESTALE when too old / from a previous boot.
 */
static int hint_read(const char *dir, char *active_out, size_t cap)
{
    char path[224];
    char line[160];
    FILE *fp;
    uint64_t hint_boot = 0ULL;
    uint64_t now;
    int got_dir = 0;

    if (!dir || dir[0] == '\0') {
        return -ENOENT;
    }
    active_out[0] = '\0';
    hint_path(dir, path, sizeof(path));
    fp = fopen(path, "r");
    if (!fp) {
        return -errno;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        if (strncmp(line, "active_dir=", 11) == 0) {
            snprintf(active_out, cap, "%s", line + 11);
            got_dir = 1;
        } else if (strncmp(line, "boot_ms=", 8) == 0) {
            hint_boot = (uint64_t)strtoull(line + 8, NULL, 10);
        }
    }
    fclose(fp);
    if (!got_dir || active_out[0] == '\0') {
        return -ENOENT;
    }
    now = lpos_boot_ms();
    if (hint_boot == 0ULL || hint_boot > now ||
        now - hint_boot > (uint64_t)LPOS_TSDB_HINT_FRESH_MAX_MS) {
        return -ESTALE;
    }
    return 0;
}

/*
 * Probe the primary dir with a short retry window. The healthy-primary fast
 * path returns on the first successful probe; retries only run while the mount
 * is still racing boot. Returns 1 when writable, 0 when still unavailable.
 */
static int primary_probe_with_retry(const char *primary_dir)
{
    uint64_t deadline;

    if (dir_is_writable(primary_dir)) {
        return 1;
    }
    if (g_open_retry_max_ms == 0U) {
        return 0;
    }
    deadline = lpos_mono_ms() + (uint64_t)g_open_retry_max_ms;
    while (lpos_mono_ms() < deadline) {
        if (dir_is_writable(primary_dir)) {
            return 1;
        }
        usleep((useconds_t)g_open_retry_interval_ms * 1000U);
    }
    return dir_is_writable(primary_dir);
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t va = *(const uint32_t *)a;
    uint32_t vb = *(const uint32_t *)b;
    return (va < vb) ? -1 : ((va > vb) ? 1 : 0);
}

static size_t list_segments(const char *dir, uint32_t *ids, size_t cap)
{
    DIR *d;
    struct dirent *de;
    size_t n = 0U;

    d = opendir(dir);
    if (!d) {
        return 0U;
    }
    while ((de = readdir(d)) != NULL) {
        unsigned int id = 0U;
        char extra = '\0';
        if (sscanf(de->d_name, "tsdb_%06u.wal%c", &id, &extra) == 1) {
            if (n < cap) {
                ids[n++] = (uint32_t)id;
            }
        }
    }
    closedir(d);
    if (n > 1U) {
        qsort(ids, n, sizeof(uint32_t), cmp_u32);
    }
    return n;
}

static void seg_path(const char *dir, uint32_t id, char *out, size_t cap)
{
    snprintf(out, cap, "%s/tsdb_%06u.wal", dir, (unsigned int)id);
}

static int lock_db(struct lpos_tsdb *db)
{
    if (db->lock_fd < 0) {
        return -EBADF;
    }
    while (flock(db->lock_fd, LOCK_EX) != 0) {
        if (errno != EINTR) {
            return -errno;
        }
    }
    return 0;
}

static void unlock_db(struct lpos_tsdb *db)
{
    if (db->lock_fd >= 0) {
        (void)flock(db->lock_fd, LOCK_UN);
    }
}

static ssize_t pread_retry(int fd, void *buf, size_t len, off_t pos)
{
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0U;

    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, pos + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            break;
        }
        done += (size_t)n;
    }
    return (ssize_t)done;
}

static int fdatasync_retry(int fd)
{
    while (fdatasync(fd) != 0) {
        if (errno != EINTR) {
            return -errno;
        }
    }
    return 0;
}

/*
 * Scan up to 65536 bytes after `start_pos` for any CRC32-verified TSDB record.
 * Return values:
 *   1  : found valid record after `start_pos` (confirmed mid-segment corruption)
 *   0  : scanned cleanly to EOF with zero valid records after `start_pos`
 *  -1  : I/O read error (NEVER truncate!)
 *  -2  : uncertain (>65536 bytes remain; preserve segment intact!)
 */
static int has_valid_record_after(int fd, off_t start_pos, off_t file_size)
{
    enum { MAX_LOOKAHEAD = 65536, BUF_SZ = 8192 };
    uint8_t buf[BUF_SZ];
    off_t p;

    if (start_pos + 1 >= file_size) {
        return 0;
    }
    if ((file_size - (start_pos + 1)) > (off_t)MAX_LOOKAHEAD) {
        return -2;
    }

    p = start_pos + 1;
    while (p + (off_t)sizeof(struct lpos_tsdb_rec_hdr) <= file_size) {
        size_t avail = (size_t)(file_size - p);
        size_t to_read = (avail > (size_t)BUF_SZ) ? (size_t)BUF_SZ : avail;
        ssize_t got = pread_retry(fd, buf, to_read, p);
        size_t i;

        if (got < 0) {
            return -1;
        }
        if (got < (ssize_t)sizeof(struct lpos_tsdb_rec_hdr)) {
            return 0;
        }
        for (i = 0U; i + sizeof(struct lpos_tsdb_rec_hdr) <= (size_t)got; i++) {
            struct lpos_tsdb_rec_hdr hdr;
            uint8_t payload[LPOS_TSDB_MAX_PAYLOAD];
            off_t cand = p + (off_t)i;

            if (buf[i] != (uint8_t)(LPOS_TSDB_MAGIC & 0xFFU)) {
                continue;
            }
            memcpy(&hdr, buf + i, sizeof(hdr));
            if (hdr.magic != LPOS_TSDB_MAGIC ||
                hdr.version != LPOS_TSDB_VERSION ||
                hdr.payload_len > LPOS_TSDB_MAX_PAYLOAD ||
                cand + (off_t)sizeof(hdr) + (off_t)hdr.payload_len > file_size) {
                continue;
            }
            if (hdr.payload_len > 0U) {
                if (i + sizeof(hdr) + hdr.payload_len <= (size_t)got) {
                    memcpy(payload, buf + i + sizeof(hdr), hdr.payload_len);
                } else {
                    ssize_t prd = pread_retry(fd, payload, hdr.payload_len,
                                              cand + (off_t)sizeof(hdr));
                    if (prd < 0) {
                        return -1;
                    }
                    if (prd != (ssize_t)hdr.payload_len) {
                        continue;
                    }
                }
            }
            if (compute_record_crc(&hdr, payload) == hdr.crc32) {
                return 1;
            }
        }
        if ((size_t)got <= sizeof(struct lpos_tsdb_rec_hdr)) {
            break;
        }
        /* Overlap by header size - 1 so a magic spanning chunk edges is never missed */
        p += (off_t)((size_t)got - (sizeof(struct lpos_tsdb_rec_hdr) - 1U));
    }
    return 0;
}

static int tsdb_should_failover_err(int rc)
{
    return (rc == -EROFS || rc == -EIO || rc == -ENOSPC ||
            rc == -ENODEV || rc == -ESTALE || rc == -EACCES ||
            rc == -ENOENT);
}

/*
 * Scan a WAL segment from byte 0.
 * Safety guarantees:
 *   - Media/temporary read errors (pread < 0) NEVER truncate the file.
 *   - EVERY anomaly branch checks has_valid_record_after() so a bit-flipped
 *     payload_len or bad CRC before intact records NEVER truncates valid history!
 *   - ONLY confirmed torn tails right at EOF (after == 0, <= max record size)
 *     are truncated and fdatasync()'d.
 */
static int verify_and_repair_segment(const char *path,
                                     uint64_t *valid_records_out,
                                     uint64_t *repaired_bytes_out,
                                     int *corrupt_mid_out,
                                     int *read_err_out)
{
    int fd;
    struct stat st;
    off_t pos = 0;
    uint64_t recs = 0U;
    int confirmed_torn_tail = 0;

    if (valid_records_out)  *valid_records_out  = 0U;
    if (repaired_bytes_out) *repaired_bytes_out = 0U;
    if (corrupt_mid_out)    *corrupt_mid_out    = 0;
    if (read_err_out)       *read_err_out       = 0;

    fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        if (read_err_out) *read_err_out = 1;
        return -errno;
    }
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        if (read_err_out) *read_err_out = 1;
        return -e;
    }

    while (pos < st.st_size) {
        struct lpos_tsdb_rec_hdr hdr;
        uint8_t payload[LPOS_TSDB_MAX_PAYLOAD];
        ssize_t n;
        off_t rec_end;
        int anomaly = 0;
        int crc_mid_strict = 0;

        n = pread_retry(fd, &hdr, sizeof(hdr), pos);
        if (n < 0) {
            LPOS_ERR("TSDB read error in %s at offset %lld (rc=%zd); preserving segment",
                     path, (long long)pos, n);
            if (read_err_out) *read_err_out = 1;
            close(fd);
            return (int)n;
        }
        if (n < (ssize_t)sizeof(hdr)) {
            anomaly = 1;
        } else if (hdr.magic != LPOS_TSDB_MAGIC ||
                   hdr.version != LPOS_TSDB_VERSION ||
                   hdr.payload_len > LPOS_TSDB_MAX_PAYLOAD) {
            anomaly = 1;
        } else {
            rec_end = pos + (off_t)sizeof(hdr) + (off_t)hdr.payload_len;
            if (rec_end > st.st_size) {
                /* Do NOT assume torn tail! payload_len may have bit-flipped above EOF
                 * while complete valid records follow immediately after. */
                anomaly = 1;
            } else {
                if (hdr.payload_len > 0U) {
                    n = pread_retry(fd, payload, hdr.payload_len, pos + (off_t)sizeof(hdr));
                    if (n < 0) {
                        LPOS_ERR("TSDB payload read error in %s at offset %lld (rc=%zd); preserving segment",
                                 path, (long long)pos, n);
                        if (read_err_out) *read_err_out = 1;
                        close(fd);
                        return (int)n;
                    }
                    if (n < (ssize_t)hdr.payload_len) {
                        anomaly = 1;
                    }
                }
                if (!anomaly && compute_record_crc(&hdr, payload) != hdr.crc32) {
                    anomaly = 1;
                    if (rec_end < st.st_size) {
                        crc_mid_strict = 1;
                    }
                }
            }
        }

        if (anomaly) {
            int after = has_valid_record_after(fd, pos, st.st_size);
            if (after == -1) {
                LPOS_ERR("TSDB lookahead read error in %s at offset %lld; preserving segment",
                         path, (long long)pos);
                if (read_err_out) *read_err_out = 1;
                close(fd);
                return -EIO;
            }
            if (after == 1 || after == -2 || crc_mid_strict ||
                (st.st_size - pos) > (off_t)(sizeof(hdr) + LPOS_TSDB_MAX_PAYLOAD)) {
                LPOS_ERR("TSDB mid-segment corruption in %s at offset %lld (after=%d, size=%lld); preserving file",
                         path, (long long)pos, after, (long long)st.st_size);
                if (corrupt_mid_out) *corrupt_mid_out = 1;
            } else {
                confirmed_torn_tail = 1;
            }
            break;
        }
        pos = rec_end;
        recs++;
    }

    if (confirmed_torn_tail && pos < st.st_size) {
        uint64_t diff = (uint64_t)(st.st_size - pos);
        if (ftruncate(fd, pos) == 0) {
            if (fdatasync_retry(fd) == 0) {
                if (repaired_bytes_out) {
                    *repaired_bytes_out = diff;
                }
                LPOS_WARN("TSDB repaired confirmed torn WAL tail in %s: truncated %llu bytes",
                          path, (unsigned long long)diff);
            } else {
                LPOS_ERR("TSDB fdatasync failed after truncating %s (errno=%d)", path, errno);
            }
        }
    }

    close(fd);
    if (valid_records_out) {
        *valid_records_out = recs;
    }
    return 0;
}

static void repair_active_dir_locked(struct lpos_tsdb *db)
{
    uint32_t ids[64];
    size_t n;
    size_t i;

    n = list_segments(db->active_dir, ids, 64U);
    for (i = 0U; i < n; i++) {
        char path[224];
        uint64_t rep = 0U;
        int corrupt_mid = 0;
        int rd_err = 0;
        int vrc;
        seg_path(db->active_dir, ids[i], path, sizeof(path));
        vrc = verify_and_repair_segment(path, NULL, &rep, &corrupt_mid, &rd_err);
        if (vrc == 0 && rep > 0U) {
            db->repairs_count++;
            db->repaired_bytes += rep;
        }
        if (corrupt_mid) {
            db->corrupt_segments++;
            if (i + 1U == n) {
                db->force_next_seg = 1;
            }
        }
        if (rd_err) {
            db->read_errors++;
            if (i + 1U == n) {
                db->force_next_seg = 1;
            }
        }
    }
}

static int tsdb_hot_failover(struct lpos_tsdb *db, int trigger_rc)
{
    char lock_path[224];
    int new_fd;

    if (!db || db->using_fallback || db->fallback_dir[0] == '\0' ||
        strcmp(db->active_dir, db->fallback_dir) == 0) {
        return -EIO;
    }
    if (!dir_is_writable(db->fallback_dir)) {
        return -EACCES;
    }
    snprintf(lock_path, sizeof(lock_path), "%s/.tsdb.lock", db->fallback_dir);
    new_fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (new_fd < 0) {
        return -errno;
    }

    LPOS_WARN("TSDB hot-failover triggered (rc=%d): %s -> %s (preserving primary untouched)",
              trigger_rc, db->active_dir, db->fallback_dir);
    if (db->lock_fd >= 0) {
        close(db->lock_fd);
    }
    db->lock_fd        = new_fd;
    snprintf(db->active_dir, sizeof(db->active_dir), "%s", db->fallback_dir);
    db->using_fallback = 1;
    db->cache_valid    = 0;
    db->force_next_seg = 0;
    db->failovers_count++;
    db->dir_generation++;
    hint_write(db->fallback_dir, db->active_dir);

    if (lock_db(db) == 0) {
        repair_active_dir_locked(db);
        unlock_db(db);
    }
    return 0;
}

int lpos_tsdb_open(struct lpos_tsdb *db,
                   const char *primary_dir,
                   const char *fallback_dir,
                   uint32_t max_file_kb,
                   uint32_t max_files)
{
    char lock_path[224];

    if (!db) {
        return -EINVAL;
    }
    memset(db, 0, sizeof(*db));
    db->lock_fd = -1;
    db->max_file_bytes = (max_file_kb > 0U ? max_file_kb : 512U) * 1024U;
    db->max_files      = (max_files >= 2U) ? max_files : 8U;
    if (primary_dir && primary_dir[0] != '\0') {
        snprintf(db->primary_dir, sizeof(db->primary_dir), "%s", primary_dir);
    }
    if (fallback_dir && fallback_dir[0] != '\0') {
        snprintf(db->fallback_dir, sizeof(db->fallback_dir), "%s", fallback_dir);
    }

    {
        int pri_ok = primary_probe_with_retry(primary_dir);
        int fb_ok  = dir_is_writable(fallback_dir);

        if (pri_ok) {
            int follow_hint = 0;
            /* A peer may have already committed to the fallback dir this boot
             * (fresh hint). Co-locate there so the two daemons never split the
             * WAL across primary/fallback. Skip when primary == fallback. */
            if (fb_ok && fallback_dir[0] != '\0' && primary_dir != NULL &&
                primary_dir[0] != '\0' &&
                strcmp(primary_dir, fallback_dir) != 0) {
                char hint_active[160];
                if (hint_read(fallback_dir, hint_active, sizeof(hint_active)) == 0 &&
                    strcmp(hint_active, fallback_dir) == 0) {
                    follow_hint = 1;
                }
            }
            if (follow_hint) {
                snprintf(db->active_dir, sizeof(db->active_dir), "%s", fallback_dir);
                db->using_fallback = 1;
            } else {
                snprintf(db->active_dir, sizeof(db->active_dir), "%s", primary_dir);
                db->using_fallback = 0;
            }
        } else if (fb_ok) {
            snprintf(db->active_dir, sizeof(db->active_dir), "%s", fallback_dir);
            db->using_fallback = 1;
        } else {
            return -EACCES;
        }
    }

    /* Publish where this instance committed so later-starting peers converge. */
    if (db->using_fallback) {
        hint_write(db->fallback_dir, db->active_dir);
    }

    snprintf(lock_path, sizeof(lock_path), "%s/.tsdb.lock", db->active_dir);
    db->lock_fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (db->lock_fd < 0) {
        return -errno;
    }

    if (lock_db(db) != 0) {
        close(db->lock_fd);
        db->lock_fd = -1;
        return -EIO;
    }

    repair_active_dir_locked(db);
    unlock_db(db);
    return 0;
}

void lpos_tsdb_close(struct lpos_tsdb *db)
{
    if (!db) {
        return;
    }
    if (db->lock_fd >= 0) {
        close(db->lock_fd);
        db->lock_fd = -1;
    }
}

/*
 * Resolve the active segment under the caller-held flock. Handles size-based
 * rotation, old-segment fdatasync, pruning beyond max_files and the forced
 * rotation after mid-segment corruption. `rec_len` is the largest record
 * size expected in this write pass.
 * Returns 0 on success; negative errno otherwise.
 */
static int resolve_active_segment_locked(struct lpos_tsdb *db, uint32_t rec_len,
                                         char *path, size_t path_cap,
                                         uint32_t *out_id)
{
    uint32_t ids[64];
    size_t n;
    uint32_t active_id = 1U;
    struct stat st;
    int need_rotate;

    n = list_segments(db->active_dir, ids, 64U);
    if (n > 0U) {
        need_rotate = db->force_next_seg;
        active_id = ids[n - 1U];
        seg_path(db->active_dir, active_id, path, path_cap);
        if (!need_rotate && stat(path, &st) == 0 &&
            (uint64_t)st.st_size + rec_len > (uint64_t)db->max_file_bytes) {
            need_rotate = 1;
        }
        if (need_rotate) {
            if (!db->force_next_seg) {
                int old_fd = open(path, O_RDONLY | O_CLOEXEC);
                if (old_fd >= 0) {
                    int s_rc = fdatasync_retry(old_fd);
                    close(old_fd);
                    if (s_rc != 0) {
                        return s_rc;
                    }
                }
            }
            db->force_next_seg = 0;
            active_id++;
            if (n >= db->max_files) {
                size_t to_del = (n - db->max_files) + 1U;
                size_t i;
                for (i = 0U; i < to_del && i < n; i++) {
                    char oldp[224];
                    seg_path(db->active_dir, ids[i], oldp, sizeof(oldp));
                    (void)unlink(oldp);
                }
            }
        }
    }
    seg_path(db->active_dir, active_id, path, path_cap);
    *out_id = active_id;
    return 0;
}

int lpos_tsdb_append(struct lpos_tsdb *db,
                     uint16_t type,
                     uint64_t boot_ms,
                     const void *payload,
                     uint32_t payload_len,
                     int do_sync)
{
    struct lpos_tsdb_rec_hdr hdr;
    uint8_t frame[sizeof(struct lpos_tsdb_rec_hdr) + LPOS_TSDB_MAX_PAYLOAD];
    char path[224];
    uint32_t active_id = 1U;
    int attempt;
    int fd;
    int rc = -EIO;

    if (!db || db->lock_fd < 0 || payload_len > LPOS_TSDB_MAX_PAYLOAD) {
        return -EINVAL;
    }
    if (payload_len > 0U && !payload) {
        return -EINVAL;
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.magic       = LPOS_TSDB_MAGIC;
    hdr.version     = LPOS_TSDB_VERSION;
    hdr.type        = type;
    hdr.payload_len = payload_len;
    hdr.boot_ms     = boot_ms;
    hdr.crc32       = compute_record_crc(&hdr, payload);

    memcpy(frame, &hdr, sizeof(hdr));
    if (payload_len > 0U) {
        memcpy(frame + sizeof(hdr), payload, payload_len);
    }

    for (attempt = 0; attempt < 2; attempt++) {
        rc = lock_db(db);
        if (rc != 0) {
            break;
        }

        rc = resolve_active_segment_locked(db, (uint32_t)(sizeof(hdr) + payload_len),
                                           path, sizeof(path), &active_id);
        if (rc != 0) {
            unlock_db(db);
            goto check_failover;
        }
        fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) {
            rc = -errno;
            unlock_db(db);
            goto check_failover;
        }

        rc = lpos_write_all(fd, frame, sizeof(hdr) + payload_len);
        if (rc == 0 && do_sync) {
            rc = fdatasync_retry(fd);
        }
        if (close(fd) != 0 && rc == 0) {
            rc = -errno;
        }
        if (rc == 0 && db->cache_valid) {
            if (active_id == db->cache_cur_id) {
                uint64_t rec_sz = (uint64_t)(sizeof(hdr) + payload_len);
                db->cache_cur_size      += rec_sz;
                db->cache_total_bytes   += rec_sz;
                db->cache_total_records += 1ULL;
            } else {
                db->cache_valid = 0;
            }
        } else if (rc != 0) {
            db->cache_valid = 0;
        }
        if (rc == 0) {
            db->pending_bytes += (uint64_t)(sizeof(hdr) + payload_len);
        }
        unlock_db(db);

check_failover:
        if (rc == 0) {
            db->last_write_err        = 0;
            db->last_write_ok_boot_ms = boot_ms;
            return 0;
        }
        if (attempt == 0 && !db->using_fallback && tsdb_should_failover_err(rc)) {
            if (tsdb_hot_failover(db, rc) == 0) {
                continue;
            }
        }
        break;
    }

    db->write_errors++;
    db->last_write_err = rc;
    return rc;
}

int lpos_tsdb_append_batch_ex(struct lpos_tsdb *db,
                              const struct lpos_tsdb_batch_entry *entries,
                              size_t count, int do_sync,
                              size_t *out_written)
{
    uint8_t frame[sizeof(struct lpos_tsdb_rec_hdr) + LPOS_TSDB_MAX_PAYLOAD];
    char path[224];
    uint32_t active_id = 1U;
    uint32_t max_rec_len = 0U;
    size_t i;
    size_t written_prefix = 0U;
    int attempt;
    int fd;
    int rc = -EIO;

    if (!db || db->lock_fd < 0 || !entries || count == 0U) {
        return -EINVAL;
    }
    for (i = 0U; i < count; i++) {
        if (entries[i].payload_len > LPOS_TSDB_MAX_PAYLOAD) {
            return -EINVAL;
        }
        if (entries[i].payload_len > 0U && !entries[i].payload) {
            return -EINVAL;
        }
        if ((uint32_t)(sizeof(struct lpos_tsdb_rec_hdr) + entries[i].payload_len) >
            max_rec_len) {
            max_rec_len = (uint32_t)(sizeof(struct lpos_tsdb_rec_hdr) +
                                     entries[i].payload_len);
        }
    }

    for (attempt = 0; attempt < 2; attempt++) {
        uint64_t batch_bytes = 0ULL;
        uint32_t written = 0U;

        rc = lock_db(db);
        if (rc != 0) {
            break;
        }

        rc = resolve_active_segment_locked(db, max_rec_len, path, sizeof(path),
                                           &active_id);
        if (rc != 0) {
            unlock_db(db);
            goto batch_failover;
        }
        fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) {
            rc = -errno;
            unlock_db(db);
            goto batch_failover;
        }

        for (i = 0U; i < count && rc == 0U; i++) {
            struct lpos_tsdb_rec_hdr hdr;
            uint32_t rec_sz = (uint32_t)(sizeof(hdr) + entries[i].payload_len);

            memset(&hdr, 0, sizeof(hdr));
            hdr.magic       = LPOS_TSDB_MAGIC;
            hdr.version     = LPOS_TSDB_VERSION;
            hdr.type        = entries[i].type;
            hdr.payload_len = entries[i].payload_len;
            hdr.boot_ms     = entries[i].boot_ms;
            hdr.crc32       = compute_record_crc(&hdr, entries[i].payload);

            memcpy(frame, &hdr, sizeof(hdr));
            if (entries[i].payload_len > 0U) {
                memcpy(frame + sizeof(hdr), entries[i].payload, entries[i].payload_len);
            }
            rc = lpos_write_all(fd, frame, rec_sz);
            if (rc == 0) {
                batch_bytes += (uint64_t)rec_sz;
                written++;
            }
        }
        if (rc == 0 && do_sync) {
            rc = fdatasync_retry(fd);
        }
        if (close(fd) != 0 && rc == 0) {
            rc = -errno;
        }
        if (rc == 0 && db->cache_valid) {
            if (active_id == db->cache_cur_id) {
                db->cache_cur_size      += batch_bytes;
                db->cache_total_bytes   += batch_bytes;
                db->cache_total_records += (uint64_t)written;
            } else {
                db->cache_valid = 0;
            }
        } else if (rc != 0) {
            db->cache_valid = 0;
        }
        if (rc == 0) {
            db->pending_bytes += batch_bytes;
        }
        unlock_db(db);

batch_failover:
        if (rc == 0) {
            db->last_write_err        = 0;
            db->last_write_ok_boot_ms = entries[count - 1U].boot_ms;
            if (out_written) {
                *out_written = count;
            }
            return 0;
        }
        /* Persisted prefix on the current segment, for caller-side resume. */
        written_prefix = (size_t)written;
        if (attempt == 0 && !db->using_fallback && tsdb_should_failover_err(rc)) {
            if (tsdb_hot_failover(db, rc) == 0) {
                continue;
            }
        }
        break;
    }

    db->write_errors++;
    db->last_write_err = rc;
    if (out_written) {
        *out_written = written_prefix;
    }
    return rc;
}

int lpos_tsdb_append_batch(struct lpos_tsdb *db,
                           const struct lpos_tsdb_batch_entry *entries,
                           size_t count, int do_sync)
{
    return lpos_tsdb_append_batch_ex(db, entries, count, do_sync, NULL);
}

uint64_t lpos_tsdb_pending_bytes(struct lpos_tsdb *db)
{
    return db ? db->pending_bytes : 0ULL;
}

int lpos_tsdb_sync_if_due(struct lpos_tsdb *db, uint32_t min_interval_ms)
{
    uint64_t now;
    int rc;

    if (!db || db->lock_fd < 0) {
        return -EINVAL;
    }
    now = lpos_boot_ms();
    if (min_interval_ms > 0U && db->last_sync_boot_ms != 0ULL &&
        now - db->last_sync_boot_ms < (uint64_t)min_interval_ms) {
        return 0;
    }
    rc = lpos_tsdb_sync(db);
    if (rc == 0) {
        db->last_sync_boot_ms = now;
    }
    return rc;
}

int lpos_tsdb_sync(struct lpos_tsdb *db)
{
    uint32_t ids[64];
    size_t n;
    int rc;

    if (!db || db->lock_fd < 0) {
        return -EINVAL;
    }
    rc = lock_db(db);
    if (rc != 0) {
        return rc;
    }
    n = list_segments(db->active_dir, ids, 64U);
    if (n > 0U) {
        char path[224];
        int fd;
        seg_path(db->active_dir, ids[n - 1U], path, sizeof(path));
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            rc = -errno;
        } else {
            rc = fdatasync_retry(fd);
            close(fd);
        }
    } else {
        int dfd = open(db->active_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            rc = (fsync(dfd) == 0) ? 0 : -errno;
            close(dfd);
        }
    }
    unlock_db(db);
    if (rc == 0) {
        db->last_sync_boot_ms = lpos_boot_ms();
        db->pending_bytes     = 0U;
    }
    return rc;
}

/*
 * Buffered 16KB reader helper: scans records in one segment starting at `start_off`
 * up to `file_size`, avoiding per-record syscalls and only computing CRC32 when
 * `type_mask` matches the record's type.
 */
static off_t scan_segment_buffered(int fd, off_t start_off, off_t file_size,
                                   uint32_t type_mask,
                                   lpos_tsdb_visit_cb cb, void *user_ctx,
                                   int *io_err_out)
{
    enum { CHUNK_SZ = 16384 };
    uint8_t buf[CHUNK_SZ];
    off_t pos = start_off;

    if (io_err_out) {
        *io_err_out = 0;
    }
    while (pos + (off_t)sizeof(struct lpos_tsdb_rec_hdr) <= file_size) {
        size_t to_read = (size_t)((file_size - pos > (off_t)CHUNK_SZ) ? (off_t)CHUNK_SZ : (file_size - pos));
        ssize_t got = pread_retry(fd, buf, to_read, pos);
        size_t off = 0U;

        if (got < 0) {
            if (io_err_out) {
                *io_err_out = (int)got;
            }
            break;
        }
        if (got < (ssize_t)sizeof(struct lpos_tsdb_rec_hdr)) {
            break;
        }
        while (off + sizeof(struct lpos_tsdb_rec_hdr) <= (size_t)got) {
            struct lpos_tsdb_rec_hdr hdr;
            size_t rec_len;

            memcpy(&hdr, buf + off, sizeof(hdr));
            if (hdr.magic != LPOS_TSDB_MAGIC ||
                hdr.version != LPOS_TSDB_VERSION ||
                hdr.payload_len > LPOS_TSDB_MAX_PAYLOAD) {
                return pos + (off_t)off;
            }
            rec_len = sizeof(hdr) + (size_t)hdr.payload_len;
            if (pos + (off_t)off + (off_t)rec_len > file_size) {
                return pos + (off_t)off;
            }
            if (off + rec_len > (size_t)got) {
                /* Record spans chunk boundary -> refill starting exactly at this record */
                break;
            }
            if (type_mask == 0xFFFFFFFFU ||
                (hdr.type < 32U && (type_mask & (1U << hdr.type)) != 0U)) {
                if (compute_record_crc(&hdr, buf + off + sizeof(hdr)) != hdr.crc32) {
                    return pos + (off_t)off;
                }
                if (cb) {
                    struct lpos_tsdb_record rec;
                    rec.hdr = hdr;
                    if (hdr.payload_len > 0U) {
                        memcpy(rec.payload, buf + off + sizeof(hdr), hdr.payload_len);
                    }
                    cb(&rec, user_ctx);
                }
            }
            off += rec_len;
        }
        if (off == 0U) {
            break;
        }
        pos += (off_t)off;
    }
    return pos;
}

struct tail_seg_ring {
    struct lpos_tsdb_record *items;
    size_t cap;
    size_t head;
    size_t count;
};

static void tail_ring_cb(const struct lpos_tsdb_record *rec, void *user_ctx)
{
    struct tail_seg_ring *r = (struct tail_seg_ring *)user_ctx;
    r->items[r->head] = *rec;
    r->head = (r->head + 1U) % r->cap;
    if (r->count < r->cap) {
        r->count++;
    }
}

/*
 * Fast reverse-segment tail query:
 * Walks segments NEWEST -> OLDEST using 16KB buffered reads, skipping CRC32 on
 * non-matching types, and STOPS IMMEDIATELY once `cap` matching records are collected!
 */
int lpos_tsdb_tail(struct lpos_tsdb *db,
                   uint16_t type_filter,
                   struct lpos_tsdb_record *out,
                   size_t cap,
                   size_t *out_count)
{
    uint32_t ids[64];
    size_t n;
    size_t idx;
    struct lpos_tsdb_record *seg_buf;
    struct lpos_tsdb_record *rev_out;
    size_t collected = 0U;
    uint32_t type_mask;
    int rc;

    if (!db || db->lock_fd < 0 || !out || cap == 0U || !out_count) {
        return -EINVAL;
    }
    *out_count = 0U;

    seg_buf = (struct lpos_tsdb_record *)calloc(cap, sizeof(*seg_buf));
    rev_out = (struct lpos_tsdb_record *)calloc(cap, sizeof(*rev_out));
    if (!seg_buf || !rev_out) {
        free(seg_buf);
        free(rev_out);
        return -ENOMEM;
    }

    type_mask = (type_filter == TSDB_REC_ANY) ? 0xFFFFFFFFU : (1U << type_filter);

    rc = lock_db(db);
    if (rc != 0) {
        free(seg_buf);
        free(rev_out);
        return rc;
    }

    n = list_segments(db->active_dir, ids, 64U);
    for (idx = n; idx > 0U && collected < cap; idx--) {
        char path[224];
        int fd;
        struct stat st;
        struct tail_seg_ring sr;
        size_t need = cap - collected;
        size_t start;
        size_t k;

        seg_path(db->active_dir, ids[idx - 1U], path, sizeof(path));
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        if (fstat(fd, &st) != 0) {
            close(fd);
            continue;
        }

        sr.items = seg_buf;
        sr.cap   = need;
        sr.head  = 0U;
        sr.count = 0U;
        (void)scan_segment_buffered(fd, 0, st.st_size, type_mask, tail_ring_cb, &sr, NULL);
        close(fd);

        /* Append this segment's matching records in reverse (newest -> oldest) into rev_out */
        start = (sr.count == sr.cap) ? sr.head : 0U;
        for (k = sr.count; k > 0U && collected < cap; k--) {
            rev_out[collected++] = sr.items[(start + k - 1U) % sr.cap];
        }
    }

    unlock_db(db);

    /* Reverse rev_out so output is strictly chronological (oldest -> newest) */
    for (idx = 0U; idx < collected; idx++) {
        out[idx] = rev_out[collected - 1U - idx];
    }
    *out_count = collected;
    free(seg_buf);
    free(rev_out);
    return 0;
}

int lpos_tsdb_read_since(struct lpos_tsdb *db,
                         uint32_t *cursor_seg_id,
                         uint64_t *cursor_offset,
                         uint32_t type_mask,
                         lpos_tsdb_visit_cb cb,
                         void *user_ctx)
{
    uint32_t ids[64];
    size_t n;
    size_t i;
    int rc;

    if (!db || db->lock_fd < 0 || !cursor_seg_id || !cursor_offset) {
        return -EINVAL;
    }

    /* Follow writer daemon to fallback directory: either the primary became
     * unwritable (e.g. EROFS/ENOENT) or a peer committed to fallback and left
     * a fresh hint that this reader must co-locate with. */
    if (!db->using_fallback && db->fallback_dir[0] != '\0') {
        char plock[224];
        char hint_active[160];
        int follow_hint = (hint_read(db->fallback_dir, hint_active, sizeof(hint_active)) == 0 &&
                           strcmp(hint_active, db->fallback_dir) == 0);
        int lock_bad = 0;
        int trig = -ENOENT;

        snprintf(plock, sizeof(plock), "%s/.tsdb.lock", db->active_dir);
        if (access(plock, W_OK) != 0 &&
            (errno == EROFS || errno == ENOENT || errno == EIO || errno == ENODEV)) {
            lock_bad = 1;
            trig = -errno;
        }
        if (follow_hint || lock_bad) {
            if (tsdb_hot_failover(db, trig) == 0) {
                *cursor_seg_id = 0U;
                *cursor_offset = 0ULL;
            }
        }
    }

    rc = lock_db(db);
    if (rc != 0) {
        return rc;
    }

    n = list_segments(db->active_dir, ids, 64U);
    if (n == 0U) {
        *cursor_seg_id = 0U;
        *cursor_offset = 0ULL;
        unlock_db(db);
        return 0;
    }

    /* Fast path: cursor is already on the latest segment with zero new bytes */
    if (*cursor_seg_id == ids[n - 1U]) {
        char path[224];
        struct stat st;
        seg_path(db->active_dir, ids[n - 1U], path, sizeof(path));
        if (stat(path, &st) == 0 && (uint64_t)st.st_size == *cursor_offset) {
            unlock_db(db);
            return 0;
        }
    }

    for (i = 0U; i < n; i++) {
        char path[224];
        struct stat st;
        int fd;
        off_t start_off = 0;
        off_t end_pos;
        int io_err = 0;

        if (*cursor_seg_id > 0U && ids[i] < *cursor_seg_id) {
            continue;
        }
        seg_path(db->active_dir, ids[i], path, sizeof(path));
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            int e = errno;
            if (e == ENOENT) {
                /* Segment was pruned by rotation -> safe to skip */
                continue;
            }
            /* Stop at the FIRST unreadable segment so the cursor NEVER skips a gap! */
            db->read_errors++;
            unlock_db(db);
            return -e;
        }
        if (fstat(fd, &st) != 0) {
            int e = errno;
            close(fd);
            db->read_errors++;
            unlock_db(db);
            return -e;
        }
        if (!S_ISREG(st.st_mode)) {
            close(fd);
            db->read_errors++;
            unlock_db(db);
            return -EISDIR;
        }
        if (ids[i] == *cursor_seg_id && (off_t)(*cursor_offset) <= st.st_size) {
            start_off = (off_t)(*cursor_offset);
        }
        end_pos = scan_segment_buffered(fd, start_off, st.st_size, type_mask, cb, user_ctx, &io_err);
        close(fd);

        *cursor_seg_id = ids[i];
        *cursor_offset = (uint64_t)end_pos;
        if (io_err < 0) {
            db->read_errors++;
            unlock_db(db);
            return io_err;
        }
    }

    unlock_db(db);
    return 0;
}

struct m0_id_scan {
    int      found;
    uint32_t boot_id;
    uint32_t sample_seq;
};

static void m0_id_visit_cb(const struct lpos_tsdb_record *rec, void *p)
{
    struct m0_id_scan *sc = (struct m0_id_scan *)p;
    if (rec->hdr.type == TSDB_REC_M0_SAMPLE_V2 &&
        rec->hdr.payload_len == sizeof(struct lpos_rec_m0_sample_v2)) {
        struct lpos_rec_m0_sample_v2 v2;
        memcpy(&v2, rec->payload, sizeof(v2));
        if (v2.boot_id != 0U && v2.sample_seq != 0U) {
            sc->found      = 1;
            sc->boot_id    = v2.boot_id;
            sc->sample_seq = v2.sample_seq;
        }
    }
}

int lpos_tsdb_last_m0_identity(struct lpos_tsdb *db,
                               uint32_t *boot_id_out,
                               uint32_t *sample_seq_out)
{
    uint32_t ids[64];
    size_t n;
    size_t idx;
    struct m0_id_scan sc;
    int rc;

    if (boot_id_out)    *boot_id_out    = 0U;
    if (sample_seq_out) *sample_seq_out = 0U;
    if (!db || db->lock_fd < 0) {
        return -EINVAL;
    }
    rc = lock_db(db);
    if (rc != 0) {
        return rc;
    }
    memset(&sc, 0, sizeof(sc));
    n = list_segments(db->active_dir, ids, 64U);
    for (idx = n; idx > 0U && !sc.found; idx--) {
        char path[224];
        struct stat st;
        int fd;
        seg_path(db->active_dir, ids[idx - 1U], path, sizeof(path));
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
            (void)scan_segment_buffered(fd, 0, st.st_size,
                                        (1U << TSDB_REC_M0_SAMPLE_V2),
                                        m0_id_visit_cb, &sc, NULL);
        }
        close(fd);
    }
    unlock_db(db);
    if (!sc.found) {
        return -ENOENT;
    }
    if (boot_id_out)    *boot_id_out    = sc.boot_id;
    if (sample_seq_out) *sample_seq_out = sc.sample_seq;
    return 0;
}

int lpos_tsdb_stats(struct lpos_tsdb *db, struct lpos_tsdb_stats *out)
{
    uint32_t ids[64];
    size_t n;
    size_t i;
    int rc;

    if (!db || db->lock_fd < 0 || !out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    snprintf(out->active_dir, sizeof(out->active_dir), "%s", db->active_dir);
    out->using_fallback        = db->using_fallback;
    out->repairs_count         = db->repairs_count;
    out->repaired_bytes        = db->repaired_bytes;
    out->corrupt_segments      = db->corrupt_segments;
    out->read_errors           = db->read_errors;
    out->write_errors          = db->write_errors;
    out->last_write_err        = db->last_write_err;
    out->last_write_ok_boot_ms = db->last_write_ok_boot_ms;
    out->failovers_count       = db->failovers_count;
    out->healthy               = (db->last_write_err == 0 &&
                                  db->corrupt_segments == 0U &&
                                  db->read_errors == 0U) ? 1 : 0;

    rc = lock_db(db);
    if (rc != 0) {
        return rc;
    }

    n = list_segments(db->active_dir, ids, 64U);
    out->segment_count = (uint32_t)n;
    if (n > 0U) {
        out->current_segment_id = ids[n - 1U];
    }

    /* O(1) fast path: if segment list & active segment byte size match cache, skip full scan */
    if (db->cache_valid && (uint32_t)n == db->cache_seg_count) {
        if (n == 0U) {
            out->total_bytes   = 0ULL;
            out->total_records = 0ULL;
            unlock_db(db);
            return 0;
        }
        if (out->current_segment_id == db->cache_cur_id) {
            char curp[224];
            struct stat curst;
            seg_path(db->active_dir, out->current_segment_id, curp, sizeof(curp));
            if (stat(curp, &curst) == 0 && (uint64_t)curst.st_size == db->cache_cur_size) {
                out->total_bytes   = db->cache_total_bytes;
                out->total_records = db->cache_total_records;
                unlock_db(db);
                return 0;
            }
        }
    }

    {
        uint64_t cur_sz = 0ULL;
        for (i = 0U; i < n; i++) {
            char path[224];
            struct stat st;
            int fd;
            off_t pos = 0;

            seg_path(db->active_dir, ids[i], path, sizeof(path));
            if (stat(path, &st) == 0) {
                out->total_bytes += (uint64_t)st.st_size;
                if (i + 1U == n) {
                    cur_sz = (uint64_t)st.st_size;
                }
            }
            fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                continue;
            }
            while (pos + (off_t)sizeof(struct lpos_tsdb_rec_hdr) <= st.st_size) {
                struct lpos_tsdb_rec_hdr hdr;
                if (pread_retry(fd, &hdr, sizeof(hdr), pos) != (ssize_t)sizeof(hdr)) {
                    break;
                }
                if (hdr.magic != LPOS_TSDB_MAGIC || hdr.payload_len > LPOS_TSDB_MAX_PAYLOAD) {
                    break;
                }
                pos += (off_t)sizeof(hdr) + (off_t)hdr.payload_len;
                out->total_records++;
            }
            close(fd);
        }
        db->cache_valid         = 1;
        db->cache_seg_count     = out->segment_count;
        db->cache_cur_id        = out->current_segment_id;
        db->cache_cur_size      = cur_sz;
        db->cache_total_bytes   = out->total_bytes;
        db->cache_total_records = out->total_records;
    }

    unlock_db(db);
    return 0;
}
