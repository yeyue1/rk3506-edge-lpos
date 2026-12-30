/* SPDX-License-Identifier: MIT */
#include "lpos_hal.h"
#include "lpos_core.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

int lpos_m0_frame_encode(const char *body, char *out, size_t cap)
{
    size_t blen;
    uint16_t crc;
    int n;

    if (!body || !out || cap < 8U) {
        return -EINVAL;
    }
    blen = strlen(body);
    if (blen + 7U >= cap) {
        return -ENOSPC;
    }
    crc = lpos_crc16_ccitt((const uint8_t *)body, blen);
    n = snprintf(out, cap, "$%s*%04X\n", body, (unsigned int)crc);
    return (n > 0 && (size_t)n < cap) ? n : -ENOSPC;
}

int lpos_m0_frame_decode(const char *raw, char *body_out, size_t cap)
{
    const char *start;
    const char *star;
    size_t blen;
    int h0, h1, h2, h3;
    uint16_t got_crc;
    uint16_t calc_crc;

    if (!raw || !body_out || cap < 2U) {
        return -EINVAL;
    }
    start = strchr(raw, '$');
    if (!start) {
        return -EBADMSG;
    }
    star = strchr(start + 1, '*');
    if (!star) {
        return -EBADMSG;
    }
    blen = (size_t)(star - (start + 1));
    if (blen == 0U || blen >= cap) {
        return -EMSGSIZE;
    }
    h0 = hex_val(star[1]);
    h1 = hex_val(star[2]);
    h2 = hex_val(star[3]);
    h3 = hex_val(star[4]);
    if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) {
        return -EBADMSG;
    }
    got_crc  = (uint16_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
    calc_crc = lpos_crc16_ccitt((const uint8_t *)(start + 1), blen);
    if (got_crc != calc_crc) {
        return -EILSEQ;
    }
    memcpy(body_out, start + 1, blen);
    body_out[blen] = '\0';
    return 0;
}

static void drain_client(struct lpos_m0_client *cli)
{
    uint8_t junk[128];
    struct pollfd pfd;

    if (!cli || cli->fd < 0) {
        return;
    }
    pfd.fd = cli->fd;
    pfd.events = POLLIN;
    while (poll(&pfd, 1, 5) > 0) {
        ssize_t n = read(cli->fd, junk, sizeof(junk));
        if (n <= 0) {
            break;
        }
    }
    /* Drop any residual bytes buffered from a previous block read. */
    cli->rx_len = 0U;
    cli->rx_pos = 0U;
}

int lpos_m0_open(struct lpos_m0_client *cli, const char *dev_path)
{
    struct termios tio;
    int fd;

    if (!cli || !dev_path || dev_path[0] == '\0') {
        return -EINVAL;
    }
    memset(cli, 0, sizeof(*cli));
    cli->fd = -1;
    snprintf(cli->dev_path, sizeof(cli->dev_path), "%s", dev_path);

    fd = open(dev_path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        tio.c_cc[VMIN]  = 0;
        tio.c_cc[VTIME] = 0;
        (void)tcsetattr(fd, TCSANOW, &tio);
    }
    cli->fd = fd;
    drain_client(cli);
    return 0;
}

void lpos_m0_close(struct lpos_m0_client *cli)
{
    if (!cli) {
        return;
    }
    if (cli->fd >= 0) {
        close(cli->fd);
        cli->fd = -1;
    }
}

static int ensure_open(struct lpos_m0_client *cli)
{
    if (!cli) {
        return -EINVAL;
    }
    if (cli->fd >= 0) {
        return 0;
    }
    if (cli->dev_path[0] == '\0') {
        return -ENODEV;
    }
    return lpos_m0_open(cli, cli->dev_path);
}

/*
 * Read one newline-terminated frame within timeout_ms.
 *
 * Block-read buffered: one read() may deliver several frames; the residual
 * bytes after the latest newline are retained in cli->rx_buf and consumed by
 * the next call, so no per-byte poll/read syscalls are issued.
 */
static int read_frame_line(struct lpos_m0_client *cli,
                           char *line_buf, size_t line_cap,
                           int timeout_ms)
{
    uint64_t deadline = lpos_mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 600);
    size_t pos = 0U;

    for (;;) {
        /* Consume residual bytes buffered by the previous block read. */
        while (cli->rx_pos < cli->rx_len) {
            char c = (char)cli->rx_buf[cli->rx_pos++];
            if (c == '\r') {
                continue;
            }
            if (c == '\n') {
                if (pos == 0U) {
                    continue;
                }
                line_buf[pos] = '\0';
                return 0;
            }
            if (pos + 1U >= line_cap) {
                line_buf[pos] = '\0';
                return 0;
            }
            line_buf[pos++] = c;
        }

        /* Buffer drained: poll and refill a block. */
        {
            uint64_t now = lpos_mono_ms();
            int rem = (now < deadline) ? (int)(deadline - now) : 0;
            struct pollfd pfd;
            int pr;
            ssize_t n;

            if (rem <= 0) {
                cli->timeouts++;
                return -ETIMEDOUT;
            }
            pfd.fd = cli->fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            pr = poll(&pfd, 1, rem);
            if (pr < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return -errno;
            }
            if (pr == 0) {
                cli->timeouts++;
                return -ETIMEDOUT;
            }
            n = read(cli->fd, cli->rx_buf, sizeof(cli->rx_buf));
            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR) {
                    continue;
                }
                return -errno;
            }
            if (n == 0) {
                continue;
            }
            cli->rx_len = (size_t)n;
            cli->rx_pos = 0U;
        }
    }
}

static uint64_t mono_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0ULL;
    }
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static int send_and_recv_body(struct lpos_m0_client *cli,
                              const char *req_body,
                              char *resp_body, size_t resp_cap,
                              int timeout_ms,
                              uint32_t *rtt_us_out)
{
    char wire[LPOS_FRAME_MAX_LEN];
    char rx_raw[LPOS_FRAME_MAX_LEN];
    int len;
    int rc;
    uint64_t t0;

    rc = ensure_open(cli);
    if (rc != 0) {
        return rc;
    }
    len = lpos_m0_frame_encode(req_body, wire, sizeof(wire));
    if (len < 0) {
        return len;
    }

    drain_client(cli);
    t0 = mono_us();
    rc = lpos_write_all(cli->fd, wire, (size_t)len);
    if (rc != 0) {
        lpos_m0_close(cli);
        return rc;
    }
    cli->tx_ok++;

    rc = read_frame_line(cli, rx_raw, sizeof(rx_raw), timeout_ms);
    if (rc != 0) {
        return rc;
    }
    if (rtt_us_out) {
        uint64_t t1 = mono_us();
        *rtt_us_out = (t1 >= t0) ? (uint32_t)(t1 - t0) : 0U;
    }
    rc = lpos_m0_frame_decode(rx_raw, resp_body, resp_cap);
    if (rc != 0) {
        cli->crc_fail++;
        return rc;
    }
    cli->rx_ok++;
    return 0;
}

int lpos_m0_ping(struct lpos_m0_client *cli, struct lpos_m0_ping_resp *out)
{
    char req[64];
    char resp[LPOS_FRAME_MAX_LEN];
    unsigned int seq_r = 0, ticks = 0, ms = 0, raw = 0, armed = 0, wakes = 0, ring = 0, flags = 0, tirq = 0;
    int temp_mc = 0;
    uint32_t rtt = 0U;
    int rc, matched;

    if (!cli || !out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    cli->seq++;
    snprintf(req, sizeof(req), "PING,%u", (unsigned int)cli->seq);
    rc = send_and_recv_body(cli, req, resp, sizeof(resp), 600, &rtt);
    if (rc != 0) {
        return rc;
    }
    matched = sscanf(resp, "PONG,%u,%u,%u,%d,%u,%u,%u,%u,%u,%u",
                     &seq_r, &ticks, &ms, &temp_mc, &raw,
                     &armed, &wakes, &ring, &flags, &tirq);
    if (matched < 9 || seq_r != cli->seq) {
        return -EPROTO;
    }
    out->ticks_s     = ticks;
    out->ms_ticks    = ms;
    out->temp_mc     = (int32_t)temp_mc;
    out->temp_raw    = raw;
    out->armed_s     = armed;
    out->wake_pulses = wakes;
    out->ring_count  = ring;
    out->flags       = flags;
    out->timer_irqs  = (matched >= 10) ? tirq : 0U;
    out->rtt_us      = rtt;
    return 0;
}

int lpos_m0_cfg(struct lpos_m0_client *cli, uint32_t sample_s, int32_t temp_hi_mc,
                uint32_t *out_s, int32_t *out_mc)
{
    char req[80];
    char resp[LPOS_FRAME_MAX_LEN];
    unsigned int seq_r = 0, per_r = 0;
    int hi_r = 0;
    int rc;

    if (!cli) {
        return -EINVAL;
    }
    cli->seq++;
    snprintf(req, sizeof(req), "CFG,%u,%u,%d",
             (unsigned int)cli->seq, (unsigned int)sample_s, (int)temp_hi_mc);
    rc = send_and_recv_body(cli, req, resp, sizeof(resp), 600, NULL);
    if (rc != 0) {
        return rc;
    }
    if (sscanf(resp, "OK,%u,CFG,%u,%d", &seq_r, &per_r, &hi_r) != 3 || seq_r != cli->seq) {
        return -EPROTO;
    }
    if (out_s)  *out_s  = per_r;
    if (out_mc) *out_mc = (int32_t)hi_r;
    return 0;
}

int lpos_m0_arm(struct lpos_m0_client *cli, uint32_t sec,
                uint32_t *out_armed, uint32_t *out_ticks)
{
    char req[64];
    char resp[LPOS_FRAME_MAX_LEN];
    unsigned int seq_r = 0, armed = 0, ticks = 0;
    int rc;

    if (!cli) {
        return -EINVAL;
    }
    cli->seq++;
    snprintf(req, sizeof(req), "ARM,%u,%u", (unsigned int)cli->seq, (unsigned int)sec);
    rc = send_and_recv_body(cli, req, resp, sizeof(resp), 600, NULL);
    if (rc != 0) {
        return rc;
    }
    if (sscanf(resp, "OK,%u,ARM,%u,%u", &seq_r, &armed, &ticks) != 3 || seq_r != cli->seq) {
        return -EPROTO;
    }
    if (out_armed) *out_armed = armed;
    if (out_ticks) *out_ticks = ticks;
    return 0;
}

int lpos_m0_pulse(struct lpos_m0_client *cli,
                  uint32_t *out_wakes, uint32_t *out_ticks)
{
    char req[64];
    char resp[LPOS_FRAME_MAX_LEN];
    unsigned int seq_r = 0, wakes = 0, ticks = 0;
    int rc;

    if (!cli) {
        return -EINVAL;
    }
    cli->seq++;
    snprintf(req, sizeof(req), "PULSE,%u", (unsigned int)cli->seq);
    rc = send_and_recv_body(cli, req, resp, sizeof(resp), 800, NULL);
    if (rc != 0) {
        return rc;
    }
    if (sscanf(resp, "OK,%u,PULSE,%u,%u", &seq_r, &wakes, &ticks) != 3 || seq_r != cli->seq) {
        return -EPROTO;
    }
    if (out_wakes) *out_wakes = wakes;
    if (out_ticks) *out_ticks = ticks;
    return 0;
}

void lpos_m0_batch_parser_init(struct lpos_m0_batch_parser *p, uint32_t req_seq)
{
    if (!p) {
        return;
    }
    memset(p, 0, sizeof(*p));
    p->expected_req_seq = req_seq;
}

/*
 * Strict v3 batch stream validator:
 *   - Enforces exact req_seq match on EVERY REC and END frame.
 *   - Enforces consistent non-zero batch_id across all frames.
 *   - Enforces strictly contiguous indices (idx == 0, 1, ..., count-1).
 *   - Enforces strictly increasing sample_seq within a batch.
 *   - Enforces END.sent_count == received count (rejects missing head/mid/tail frames!).
 * Returns: 0 = REC accepted, 1 = END validated, <0 = protocol/gap/overflow error.
 */
int lpos_m0_batch_parser_feed(struct lpos_m0_batch_parser *p,
                              const char *body,
                              struct lpos_m0_sample *out, size_t cap)
{
    unsigned int seq_r = 0, bid_r = 0, idx = 0, sseq = 0;
    unsigned int tick_s = 0, raw = 0, flags = 0, sent = 0;
    unsigned int boot_id = 0, ovr = 0;
    int mc = 0;
    char extra = '\0';

    if (!p || !body || p->done) {
        return -EINVAL;
    }

    if (strncmp(body, "END,", 4) == 0) {
        int m = sscanf(body, "END,%u,%u,%u,%u,%u%c",
                       &seq_r, &bid_r, &sent, &boot_id, &ovr, &extra);
        if (m == 5) {
            /* v3 END */
        } else if (sscanf(body, "END,%u,%u,%u%c", &seq_r, &bid_r, &sent, &extra) == 3) {
            /* v2 END fallback */
            boot_id = 0U;
            ovr     = 0U;
        } else {
            return -EPROTO;
        }

        if (seq_r != p->expected_req_seq) {
            return -EPROTO;
        }
        if (bid_r == 0U) {
            return -EPROTO;
        }
        if (p->seen_bid != 0U && bid_r != p->seen_bid) {
            return -EPROTO;
        }
        if ((size_t)sent != p->count) {
            return -EBADMSG;
        }
        p->meta.batch_id        = bid_r;
        p->meta.boot_id         = boot_id;
        p->meta.ring_overwrites = ovr;
        p->meta.declared_count  = sent;
        p->done                 = 1;
        return 1;
    }

    if (strncmp(body, "REC,", 4) == 0) {
        int has_sseq = 0;
        if (sscanf(body, "REC,%u,%u,%u,%u,%u,%u,%d,%u%c",
                   &seq_r, &bid_r, &idx, &sseq, &tick_s, &raw, &mc, &flags, &extra) == 8) {
            has_sseq = 1;
        } else if (sscanf(body, "REC,%u,%u,%u,%u,%u,%d,%u%c",
                          &seq_r, &bid_r, &idx, &tick_s, &raw, &mc, &flags, &extra) == 7) {
            has_sseq = 0;
            sseq     = 0U;
        } else {
            return -EPROTO;
        }

        if (seq_r != p->expected_req_seq || bid_r == 0U) {
            return -EPROTO;
        }
        if (p->seen_bid == 0U) {
            p->seen_bid = bid_r;
        } else if (bid_r != p->seen_bid) {
            return -EPROTO;
        }
        if ((size_t)idx != p->count) {
            /* Missing, duplicated, or out-of-order frame! */
            return -EBADMSG;
        }
        if (has_sseq) {
            if (sseq == 0U) {
                return -EPROTO;
            }
            if (p->count > 0U && (int32_t)(sseq - p->prev_sample_seq) <= 0) {
                return -EPROTO;
            }
            p->prev_sample_seq = sseq;
        }
        if (p->count >= cap || !out) {
            return -EOVERFLOW;
        }
        out[p->count].sample_seq = sseq;
        out[p->count].tick_s     = tick_s;
        out[p->count].temp_raw   = raw;
        out[p->count].temp_mc    = (int32_t)mc;
        out[p->count].flags      = flags;
        p->count++;
        return 0;
    }

    return -EPROTO;
}

int lpos_m0_batch(struct lpos_m0_client *cli,
                  struct lpos_m0_sample *out, size_t cap,
                  size_t *out_n, struct lpos_m0_batch_meta *meta_out)
{
    char req[64];
    char wire[LPOS_FRAME_MAX_LEN];
    char rx_raw[LPOS_FRAME_MAX_LEN];
    char body[LPOS_FRAME_MAX_LEN];
    struct lpos_m0_batch_parser parser;
    int len;
    int rc;
    int iter;

    if (!cli || !out || !out_n) {
        return -EINVAL;
    }
    *out_n = 0U;
    if (meta_out) {
        memset(meta_out, 0, sizeof(*meta_out));
    }
    rc = ensure_open(cli);
    if (rc != 0) {
        return rc;
    }
    cli->seq++;
    snprintf(req, sizeof(req), "BATCH,%u", (unsigned int)cli->seq);
    len = lpos_m0_frame_encode(req, wire, sizeof(wire));
    if (len < 0) {
        return len;
    }

    drain_client(cli);
    rc = lpos_write_all(cli->fd, wire, (size_t)len);
    if (rc != 0) {
        lpos_m0_close(cli);
        return rc;
    }
    cli->tx_ok++;

    lpos_m0_batch_parser_init(&parser, cli->seq);
    for (iter = 0; iter < 64; iter++) {
        rc = read_frame_line(cli, rx_raw, sizeof(rx_raw), 600);
        if (rc != 0) {
            return rc;
        }
        rc = lpos_m0_frame_decode(rx_raw, body, sizeof(body));
        if (rc != 0) {
            cli->crc_fail++;
            return rc;
        }
        cli->rx_ok++;

        rc = lpos_m0_batch_parser_feed(&parser, body, out, cap);
        if (rc < 0) {
            return rc;
        }
        if (rc == 1) {
            *out_n = parser.count;
            if (meta_out) {
                *meta_out = parser.meta;
            }
            return 0;
        }
    }
    return -EOVERFLOW;
}

int lpos_m0_ack(struct lpos_m0_client *cli, uint32_t batch_id, uint32_t count,
                uint32_t *out_popped, uint32_t *out_remaining)
{
    char req[64];
    char resp[LPOS_FRAME_MAX_LEN];
    unsigned int seq_r = 0, popped = 0, rem = 0;
    int rc;

    if (!cli || batch_id == 0U) {
        return -EINVAL;
    }
    cli->seq++;
    snprintf(req, sizeof(req), "ACK,%u,%u,%u",
             (unsigned int)cli->seq, (unsigned int)batch_id, (unsigned int)count);
    rc = send_and_recv_body(cli, req, resp, sizeof(resp), 600, NULL);
    if (rc != 0) {
        return rc;
    }
    if (sscanf(resp, "OK,%u,ACK,%u,%u", &seq_r, &popped, &rem) != 3 || seq_r != cli->seq) {
        return -EPROTO;
    }
    if (out_popped)    *out_popped    = popped;
    if (out_remaining) *out_remaining = rem;
    return 0;
}

int lpos_m0_stats(struct lpos_m0_client *cli, struct lpos_m0_stats_resp *out)
{
    char req[64];
    char resp[LPOS_FRAME_MAX_LEN];
    unsigned int seq_r = 0, wfi = 0, rx = 0, tx = 0, crc_e = 0, alerts = 0, ring = 0, per = 0, tirq = 0;
    unsigned int boot_id = 0, ovr = 0;
    int hi_mc = 0;
    int rc, matched;

    if (!cli || !out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    cli->seq++;
    snprintf(req, sizeof(req), "STATS,%u", (unsigned int)cli->seq);
    rc = send_and_recv_body(cli, req, resp, sizeof(resp), 600, NULL);
    if (rc != 0) {
        return rc;
    }
    matched = sscanf(resp, "STATS,%u,%u,%u,%u,%u,%u,%u,%u,%d,%u,%u,%u",
                     &seq_r, &wfi, &rx, &tx, &crc_e, &alerts, &ring, &per, &hi_mc,
                     &tirq, &boot_id, &ovr);
    if (matched < 9 || seq_r != cli->seq) {
        return -EPROTO;
    }
    out->wfi_loops       = wfi;
    out->rx_frames       = rx;
    out->tx_frames       = tx;
    out->crc_errors      = crc_e;
    out->alert_count     = alerts;
    out->ring_count      = ring;
    out->sample_period_s = per;
    out->temp_hi_mc      = (int32_t)hi_mc;
    out->timer_irqs      = (matched >= 10) ? tirq : 0U;
    out->boot_id         = (matched >= 11) ? boot_id : 0U;
    out->ring_overwrites = (matched >= 12) ? ovr : 0U;
    return 0;
}

int lpos_m0_simalert(struct lpos_m0_client *cli, int32_t fake_mc,
                     uint32_t *out_alerts, uint32_t *out_wakes)
{
    char req[64];
    char resp[LPOS_FRAME_MAX_LEN];
    unsigned int seq_r = 0, alerts = 0, wakes = 0;
    int rc;

    if (!cli) {
        return -EINVAL;
    }
    cli->seq++;
    snprintf(req, sizeof(req), "SIMALERT,%u,%d", (unsigned int)cli->seq, (int)fake_mc);
    rc = send_and_recv_body(cli, req, resp, sizeof(resp), 800, NULL);
    if (rc != 0) {
        return rc;
    }
    if (sscanf(resp, "OK,%u,SIMALERT,%u,%u", &seq_r, &alerts, &wakes) != 3 || seq_r != cli->seq) {
        return -EPROTO;
    }
    if (out_alerts) *out_alerts = alerts;
    if (out_wakes)  *out_wakes  = wakes;
    return 0;
}

int lpos_m0_rst(struct lpos_m0_client *cli)
{
    char req[64];
    char resp[LPOS_FRAME_MAX_LEN];
    unsigned int seq_r = 0;
    int rc;

    if (!cli) {
        return -EINVAL;
    }
    cli->seq++;
    snprintf(req, sizeof(req), "RST,%u", (unsigned int)cli->seq);
    rc = send_and_recv_body(cli, req, resp, sizeof(resp), 600, NULL);
    if (rc != 0) {
        return rc;
    }
    if (sscanf(resp, "OK,%u,RST", &seq_r) != 1 || seq_r != cli->seq) {
        return -EPROTO;
    }
    return 0;
}

int lpos_m0_read_shmem(struct lpos_m0_shmem *out)
{
    int fd;
    void *map;
    long pgsz;

    if (!out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    pgsz = sysconf(_SC_PAGESIZE);
    if (pgsz <= 0) {
        pgsz = 4096L;
    }
    fd = open("/dev/mem", O_RDONLY | O_SYNC | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    map = mmap(NULL, (size_t)pgsz, PROT_READ, MAP_SHARED, fd, (off_t)LPOS_SHMEM_PHYS_BASE);
    close(fd);
    if (map == MAP_FAILED) {
        return -errno;
    }
    memcpy(out, map, sizeof(*out));
    munmap(map, (size_t)pgsz);
    return (out->magic == LPOS_SHMEM_MAGIC) ? 0 : -ENODATA;
}
