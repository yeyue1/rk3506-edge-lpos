/* SPDX-License-Identifier: MIT */
#include "lpos_core.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

int lpos_write_all(int fd, const void *buf, size_t len);

static char   g_log_tag[32]  = "lpos";
static char   g_log_path[256] = "";
static FILE  *g_log_fp       = NULL;
static int    g_log_level    = LPOS_LOG_INFO;
static size_t g_log_max_bytes = 256U * 1024U;

/* v3.3: per-level throttle bucket + deferred flush bookkeeping */
struct log_bucket {
    uint64_t window_start_ms;
    uint32_t count;
};
static struct log_bucket g_buckets[4];
static uint32_t g_thr_window_ms     = 1000U;
static uint32_t g_thr_max_per_win  = 0U;   /* 0 = unlimited (legacy) */
static uint32_t g_flush_min_ms     = 0U;   /* 0 = flush every record (legacy) */
static uint32_t g_thr_dropped      = 0U;
static uint64_t g_last_flush_ms     = 0ULL;

void lpos_log_throttle_configure(uint32_t window_ms, uint32_t max_per_window,
                                  uint32_t min_flush_ms)
{
    g_thr_window_ms    = (window_ms > 0U) ? window_ms : 1000U;
    g_thr_max_per_win  = max_per_window;
    g_flush_min_ms     = min_flush_ms;
}

uint32_t lpos_log_dropped_count(void)
{
    return g_thr_dropped;
}

/* Returns 1 when this INFO/DEBUG record must be dropped by the token bucket. */
static int log_throttle_drop(int level)
{
    struct log_bucket *b;
    uint64_t now;

    if (g_thr_max_per_win == 0U || level < LPOS_LOG_INFO) {
        /* Only INFO (2) and DEBUG (3) are subject to throttling; ERROR/WARN bypass. */
        return 0;
    }
    b = &g_buckets[level];
    now = lpos_boot_ms();
    if (b->window_start_ms == 0ULL ||
        now - b->window_start_ms >= (uint64_t)g_thr_window_ms) {
        b->window_start_ms = now;
        b->count = 0U;
    }
    if (b->count >= g_thr_max_per_win) {
        g_thr_dropped++;
        return 1;
    }
    b->count++;
    return 0;
}

static void lpos_log_rotate_if_needed(void)
{
    struct stat st;
    char bak[272];

    if (!g_log_fp || g_log_path[0] == '\0' || g_log_max_bytes == 0U) {
        return;
    }
    if (fstat(fileno(g_log_fp), &st) == 0 && (size_t)st.st_size >= g_log_max_bytes) {
        fclose(g_log_fp);
        g_log_fp = NULL;
        snprintf(bak, sizeof(bak), "%s.1", g_log_path);
        (void)rename(g_log_path, bak);
        g_log_fp = fopen(g_log_path, "a");
    }
}

void lpos_log_init(const char *tag, const char *file_path, int level, size_t max_bytes)
{
    size_t i;
    if (tag && tag[0] != '\0') {
        snprintf(g_log_tag, sizeof(g_log_tag), "%s", tag);
    }
    g_log_level = level;
    if (max_bytes > 0U) {
        g_log_max_bytes = max_bytes;
    }
    for (i = 0U; i < 4U; i++) {
        g_buckets[i].window_start_ms = 0ULL;
        g_buckets[i].count = 0U;
    }
    g_thr_dropped  = 0U;
    g_last_flush_ms = 0ULL;
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    g_log_path[0] = '\0';

    if (file_path && file_path[0] != '\0') {
        char dir[256];
        char *slash;
        snprintf(dir, sizeof(dir), "%s", file_path);
        slash = strrchr(dir, '/');
        if (slash && slash != dir) {
            *slash = '\0';
            (void)lpos_mkdir_p(dir, 0755);
        }
        snprintf(g_log_path, sizeof(g_log_path), "%s", file_path);
        g_log_fp = fopen(g_log_path, "a");
    }
}

void lpos_log_close(void)
{
    if (g_log_fp) {
        fflush(g_log_fp);
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
}

void lpos_log_msg(int level, const char *fmt, ...)
{
    static const char *const lvl_str[] = { "ERR", "WRN", "INF", "DBG" };
    char body[512];
    va_list ap;
    uint64_t bms;
    const char *ls;
    int defer_flush;

    if (level > g_log_level) {
        return;
    }
    if (level < 0 || level > LPOS_LOG_DEBUG) {
        level = LPOS_LOG_INFO;
    }
    /* Throttle only noisy INFO/DEBUG; WARN/ERROR always pass through. */
    if (log_throttle_drop(level)) {
        return;
    }
    ls = lvl_str[level];
    bms = lpos_boot_ms();

    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    fprintf(stderr, "[%llu.%03llu][%s][%s] %s\n",
            (unsigned long long)(bms / 1000ULL),
            (unsigned long long)(bms % 1000ULL),
            g_log_tag, ls, body);

    if (g_log_fp) {
        lpos_log_rotate_if_needed();
        if (g_log_fp) {
            fprintf(g_log_fp, "[%llu.%03llu][%s][%s] %s\n",
                    (unsigned long long)(bms / 1000ULL),
                    (unsigned long long)(bms % 1000ULL),
                    g_log_tag, ls, body);
            /* WARN/ERROR always flush; INFO/DEBUG are batched to cut write wakeups. */
            defer_flush = (g_flush_min_ms > 0U && level >= LPOS_LOG_INFO);
            if (!defer_flush || g_last_flush_ms == 0ULL ||
                bms - g_last_flush_ms >= (uint64_t)g_flush_min_ms) {
                fflush(g_log_fp);
                g_last_flush_ms = bms;
            }
        }
    }
}

static uint64_t read_clock_ms(clockid_t clk)
{
    struct timespec ts;
    if (clock_gettime(clk, &ts) != 0) {
        return 0ULL;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

uint64_t lpos_mono_ms(void)
{
    return read_clock_ms(CLOCK_MONOTONIC);
}

uint64_t lpos_boot_ms(void)
{
#ifdef CLOCK_BOOTTIME
    uint64_t v = read_clock_ms(CLOCK_BOOTTIME);
    if (v > 0ULL) {
        return v;
    }
#endif
    return read_clock_ms(CLOCK_MONOTONIC);
}

uint64_t lpos_real_ms(void)
{
    return read_clock_ms(CLOCK_REALTIME);
}

int lpos_read_str(const char *path, char *buf, size_t cap)
{
    int fd;
    size_t off = 0U;
    ssize_t n;
    int saved = 0;

    if (!path || !buf || cap < 2U) {
        return -EINVAL;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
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
    close(fd);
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

int lpos_parse_i64(const char *s, int64_t *out)
{
    char *endp;
    long long v;

    if (!s || !out) {
        return -EINVAL;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    if (*s == '\0') {
        return -ENODATA;
    }
    errno = 0;
    v = strtoll(s, &endp, 10);
    if (errno != 0) {
        return (errno == ERANGE) ? -ERANGE : -EINVAL;
    }
    if (endp == s) {
        return -EINVAL;
    }
    while (*endp == ' ' || *endp == '\t') {
        endp++;
    }
    if (*endp != '\0') {
        return -EINVAL;
    }
    *out = (int64_t)v;
    return 0;
}

int lpos_read_i64(const char *path, int64_t *out)
{
    char buf[64];
    int rc;

    if (!out) {
        return -EINVAL;
    }
    rc = lpos_read_str(path, buf, sizeof(buf));
    if (rc != 0) {
        return rc;
    }
    return lpos_parse_i64(buf, out);
}

int lpos_write_str(const char *path, const char *val)
{
    int fd;
    int rc;

    if (!path || !val) {
        return -EINVAL;
    }
    fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    rc = lpos_write_all(fd, val, strlen(val));
    close(fd);
    return rc;
}

int lpos_write_i64(const char *path, int64_t val)
{
    char buf[48];
    snprintf(buf, sizeof(buf), "%lld", (long long)val);
    return lpos_write_str(path, buf);
}

int lpos_mkdir_p(const char *dir, mode_t mode)
{
    char tmp[256];
    size_t len;
    char *p;

    if (!dir || dir[0] == '\0') {
        return -EINVAL;
    }
    snprintf(tmp, sizeof(tmp), "%s", dir);
    len = strlen(tmp);
    while (len > 1U && tmp[len - 1U] == '/') {
        tmp[--len] = '\0';
    }
    for (p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -errno;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -errno;
    }
    return 0;
}

int lpos_write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0U;

    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        off += (size_t)n;
    }
    return 0;
}

int lpos_ipc_listen(const char *sock_path)
{
    struct sockaddr_un addr;
    char dir[256];
    char *slash;
    int fd;

    if (!sock_path || strlen(sock_path) >= sizeof(addr.sun_path)) {
        return -EINVAL;
    }
    snprintf(dir, sizeof(dir), "%s", sock_path);
    slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = '\0';
        (void)lpos_mkdir_p(dir, 0755);
    }

    (void)unlink(sock_path);
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return -errno;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (chmod(sock_path, 0666) != 0) {
        /* non-fatal */
    }
    if (listen(fd, 16) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    return fd;
}

int lpos_ipc_request(const char *sock_path, const char *req,
                     char *resp, size_t resp_cap, int timeout_ms)
{
    struct sockaddr_un addr;
    struct pollfd pfd;
    int fd;
    size_t total = 0U;
    uint64_t deadline;
    int connect_ms;

    if (!sock_path || !req || !resp || resp_cap < 2U) {
        return -EINVAL;
    }
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        return -ENAMETOOLONG;
    }
    connect_ms = (timeout_ms > 0) ? timeout_ms : 2000;

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -errno;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    /* Non-blocking connect bounded by the overall deadline so a stale/peer-less
     * socket cannot hang the caller indefinitely. */
    {
        int flags = fcntl(fd, F_GETFL, 0);
        int cr;
        if (flags >= 0) {
            (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
        cr = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
        if (cr < 0 && errno == EINPROGRESS) {
            struct pollfd cp;
            int pr;
            int soerr = 0;
            socklen_t sl = (socklen_t)sizeof(soerr);
            cp.fd = fd;
            cp.events = POLLOUT;
            cp.revents = 0;
            pr = poll(&cp, 1, connect_ms);
            if (pr < 0) {
                int e = errno;
                close(fd);
                return (e == EINTR) ? -EINTR : -e;
            }
            if (pr == 0) {
                close(fd);
                return -ETIMEDOUT;
            }
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0) {
                int e = errno;
                close(fd);
                return -e;
            }
            if (soerr != 0) {
                close(fd);
                return -soerr;
            }
        } else if (cr < 0) {
            int e = errno;
            close(fd);
            return -e;
        }
        if (flags >= 0) {
            (void)fcntl(fd, F_SETFL, flags);
        }
    }

    {
        char txbuf[520];
        int txlen = snprintf(txbuf, sizeof(txbuf), "%s\n", req);
        if (txlen <= 0 || (size_t)txlen >= sizeof(txbuf)) {
            close(fd);
            return -EMSGSIZE;
        }
        if (lpos_write_all(fd, txbuf, (size_t)txlen) != 0) {
            int e = errno;
            close(fd);
            return -e;
        }
    }
    (void)shutdown(fd, SHUT_WR);

    deadline = lpos_mono_ms() + (uint64_t)connect_ms;
    while (total + 1U < resp_cap) {
        uint64_t now = lpos_mono_ms();
        int rem = (now < deadline) ? (int)(deadline - now) : 0;
        int pr;
        ssize_t n;

        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, rem);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -errno;
        }
        if (pr == 0) {
            close(fd);
            resp[total] = '\0';
            return (total > 0U) ? 0 : -ETIMEDOUT;
        }
        n = read(fd, resp + total, resp_cap - 1U - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -errno;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    resp[total] = '\0';
    close(fd);
    return 0;
}

size_t lpos_json_escape(const char *src, char *dst, size_t cap)
{
    size_t out = 0U;
    if (!src || !dst || cap == 0U) {
        return 0U;
    }
    while (*src && out + 2U < cap) {
        unsigned char c = (unsigned char)*src++;
        if (c == '"' || c == '\\') {
            dst[out++] = '\\';
            dst[out++] = (char)c;
        } else if (c == '\n') {
            dst[out++] = '\\';
            dst[out++] = 'n';
        } else if (c == '\r') {
            dst[out++] = '\\';
            dst[out++] = 'r';
        } else if (c == '\t') {
            dst[out++] = '\\';
            dst[out++] = 't';
        } else if (c >= 0x20U) {
            dst[out++] = (char)c;
        }
    }
    dst[out] = '\0';
    return out;
}
