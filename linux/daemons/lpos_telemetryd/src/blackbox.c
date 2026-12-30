/* SPDX-License-Identifier: MIT */
#include "blackbox.h"
#include "lpos_core.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct bb_entry {
    uint32_t seq;
    char     fname[128];
    char     reason[48];
    uint64_t size_bytes;
};

static int parse_bb_filename(const char *fname, uint32_t *seq_out, char *reason_out, size_t rcap)
{
    unsigned int seq = 0U;
    const char *p;
    const char *dot;
    size_t rlen;

    if (strncmp(fname, "bb_", 3) != 0) {
        return -1;
    }
    if (sscanf(fname + 3, "%u_", &seq) != 1 || seq == 0U) {
        return -1;
    }
    p = strchr(fname + 3, '_');
    dot = strstr(fname, ".json");
    if (!p || !dot || dot <= p + 1 || strcmp(dot, ".json") != 0) {
        return -1;
    }
    *seq_out = seq;
    if (reason_out && rcap > 0U) {
        rlen = (size_t)(dot - (p + 1));
        if (rlen >= rcap) {
            rlen = rcap - 1U;
        }
        memcpy(reason_out, p + 1, rlen);
        reason_out[rlen] = '\0';
    }
    return 0;
}

static size_t scan_bundles(const char *dir, struct bb_entry *out, size_t cap)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    size_t n = 0U;
    size_t i, j;

    if (!d) {
        return 0U;
    }
    while ((de = readdir(d)) != NULL && n < cap) {
        uint32_t seq = 0U;
        char reason[48];
        char fpath[320];
        struct stat st;

        if (parse_bb_filename(de->d_name, &seq, reason, sizeof(reason)) != 0) {
            continue;
        }
        snprintf(fpath, sizeof(fpath), "%.160s/%.120s", dir, de->d_name);
        if (stat(fpath, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        out[n].seq = seq;
        snprintf(out[n].fname, sizeof(out[n].fname), "%.120s", de->d_name);
        snprintf(out[n].reason, sizeof(out[n].reason), "%s", reason);
        out[n].size_bytes = (uint64_t)st.st_size;
        n++;
    }
    closedir(d);

    /* Sort descending by seq (newest first) */
    for (i = 0U; i < n; i++) {
        for (j = i + 1U; j < n; j++) {
            if (out[j].seq > out[i].seq) {
                struct bb_entry tmp = out[i];
                out[i] = out[j];
                out[j] = tmp;
            }
        }
    }
    return n;
}

static void prune_old_bundles(const char *dir)
{
    struct bb_entry ents[32];
    size_t n = scan_bundles(dir, ents, 32U);
    size_t i;

    for (i = BB_MAX_FILES; i < n; i++) {
        char fpath[320];
        snprintf(fpath, sizeof(fpath), "%s/%s", dir, ents[i].fname);
        (void)unlink(fpath);
    }
}

int blackbox_init(struct lpos_blackbox *bb, const char *dir_path)
{
    struct bb_entry ents[32];
    size_t n;

    if (!bb || !dir_path || dir_path[0] == '\0') {
        return -EINVAL;
    }
    memset(bb, 0, sizeof(*bb));
    snprintf(bb->dir, sizeof(bb->dir), "%s", dir_path);
    if (lpos_mkdir_p(bb->dir, 0755) != 0) {
        return -errno;
    }
    n = scan_bundles(bb->dir, ents, 32U);
    bb->next_seq       = (n > 0U) ? (ents[0].seq + 1U) : 1U;
    bb->total_captured = (uint32_t)n;
    return 0;
}

void blackbox_push(struct lpos_blackbox *bb, const struct lpos_bb_frame *frame)
{
    if (!bb || !frame) {
        return;
    }
    bb->ring[bb->head] = *frame;
    bb->head = (bb->head + 1U) % BB_RING_CAP;
    if (bb->count < BB_RING_CAP) {
        bb->count++;
    }
}

static void sanitize_reason(const char *in, char *out, size_t cap)
{
    size_t i = 0U;
    if (!in || in[0] == '\0') {
        snprintf(out, cap, "MANUAL");
        return;
    }
    while (*in && i + 1U < cap) {
        unsigned char c = (unsigned char)*in++;
        if (isalnum(c) || c == '_' || c == '-') {
            out[i++] = (char)c;
        } else {
            out[i++] = '_';
        }
    }
    out[i] = '\0';
}

int blackbox_freeze(struct lpos_blackbox *bb,
                    const char *reason, const char *detail,
                    const char *top_procs_json,
                    uint32_t *seq_out, char *fname_out, size_t fname_cap)
{
    char clean_reason[32];
    char fname[96];
    char tmp_path[320];
    char final_path[320];
    char d_esc[256];
    uint32_t seq;
    int fd;
    FILE *fp;
    size_t start;
    size_t i;
    const struct lpos_bb_frame *latest = NULL;

    if (!bb || bb->dir[0] == '\0') {
        return -EINVAL;
    }
    sanitize_reason(reason, clean_reason, sizeof(clean_reason));
    seq = bb->next_seq++;
    snprintf(fname, sizeof(fname), "bb_%04u_%s.json", (unsigned int)seq, clean_reason);
    snprintf(tmp_path, sizeof(tmp_path), "%s/%s.tmp", bb->dir, fname);
    snprintf(final_path, sizeof(final_path), "%s/%s", bb->dir, fname);

    fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return -errno;
    }
    fp = fdopen(fd, "w");
    if (!fp) {
        close(fd);
        (void)unlink(tmp_path);
        return -ENOMEM;
    }

    if (bb->count > 0U) {
        size_t last_idx = (bb->head + BB_RING_CAP - 1U) % BB_RING_CAP;
        latest = &bb->ring[last_idx];
    }

    lpos_json_escape(detail ? detail : "", d_esc, sizeof(d_esc));
    fprintf(fp,
            "{\"ok\":true,\"id\":%u,\"filename\":\"%s\",\"reason\":\"%s\","
            "\"detail\":\"%s\",\"boot_ms\":%llu,\"frame_count\":%u,",
            (unsigned int)seq, fname, clean_reason, d_esc,
            (unsigned long long)(latest ? latest->boot_ms : lpos_boot_ms()),
            (unsigned int)bb->count);

    if (latest) {
        char st_esc[48], tc_esc[64];
        lpos_json_escape(latest->state, st_esc, sizeof(st_esc));
        lpos_json_escape(latest->top_comm, tc_esc, sizeof(tc_esc));
        fprintf(fp,
                "\"snapshot\":{\"state\":\"%s\",\"freq_khz\":%u,\"vdd_uv\":%u,"
                "\"temp_mc\":%d,\"cores\":%u,\"util_x10\":%u,\"irq_rate\":%u,"
                "\"power_mw\":%u,\"susp_ok\":%u,\"susp_fail\":%u,"
                "\"active_wl\":%u,\"wl_reclaims\":%u,\"thermal_trips\":%u,"
                "\"m0_online\":%s,\"m0_ticks_s\":%u,\"m0_temp_mc\":%d,"
                "\"top_pid\":%d,\"top_comm\":\"%s\",\"top_cpu_pct\":%.1f,"
                "\"idle_frac_x1000\":%u,\"susp_fail_delta\":%u,"
                "\"top_freq_khz\":%u,\"power_ewma_mw\":%u,\"softirq_rate_s\":%u},",
                st_esc,
                (unsigned int)latest->cpu_freq_khz,
                (unsigned int)latest->vdd_arm_uv,
                (int)latest->temp_mc,
                (unsigned int)latest->cpu_online_cnt,
                (unsigned int)latest->cpu_util_x10,
                (unsigned int)latest->irq_rate,
                (unsigned int)latest->power_mw_est,
                (unsigned int)latest->suspend_success,
                (unsigned int)latest->suspend_fail,
                (unsigned int)latest->active_wakelocks,
                (unsigned int)latest->wakelock_reclaims,
                (unsigned int)latest->thermal_trips,
                latest->m0_online ? "true" : "false",
                (unsigned int)latest->m0_ticks_s,
                (int)latest->m0_temp_mc,
                latest->top_pid, tc_esc,
                (double)latest->top_cpu_pct_x10 / 10.0,
                (unsigned int)latest->idle_frac_x1000,
                (unsigned int)latest->susp_fail_delta,
                (unsigned int)latest->top_freq_khz,
                (unsigned int)latest->power_ewma_mw,
                (unsigned int)latest->softirq_rate_s);
    } else {
        fprintf(fp, "\"snapshot\":{},");
    }

    fprintf(fp, "\"top_consumers\":%s,\"frames\":[",
            (top_procs_json && top_procs_json[0] == '[') ? top_procs_json : "[]");

    start = (bb->count == BB_RING_CAP) ? bb->head : 0U;
    for (i = 0U; i < bb->count; i++) {
        const struct lpos_bb_frame *f = &bb->ring[(start + i) % BB_RING_CAP];
        char st_esc[48];
        lpos_json_escape(f->state, st_esc, sizeof(st_esc));
        fprintf(fp,
                "%s{\"t\":%llu,\"st\":\"%s\",\"freq\":%u,\"uv\":%u,\"temp\":%d,"
                "\"cores\":%u,\"util\":%u,\"irq\":%u,\"pw\":%u,\"wl\":%u,\"m0_t\":%u,"
                "\"idle\":%u}",
                (i == 0U) ? "" : ",",
                (unsigned long long)f->boot_ms,
                st_esc,
                (unsigned int)f->cpu_freq_khz,
                (unsigned int)f->vdd_arm_uv,
                (int)f->temp_mc,
                (unsigned int)f->cpu_online_cnt,
                (unsigned int)f->cpu_util_x10,
                (unsigned int)f->irq_rate,
                (unsigned int)f->power_mw_est,
                (unsigned int)f->active_wakelocks,
                (unsigned int)f->m0_ticks_s,
                (unsigned int)f->idle_frac_x1000);
    }
    fprintf(fp, "]}\n");
    {
        int io_err = 0;
        if (ferror(fp)) {
            io_err = (errno != 0) ? errno : EIO;
        }
        if (io_err == 0 && fflush(fp) != 0) {
            io_err = (errno != 0) ? errno : EIO;
        }
        if (io_err == 0) {
            while (fsync(fileno(fp)) != 0) {
                if (errno != EINTR) {
                    io_err = errno;
                    break;
                }
            }
        }
        if (fclose(fp) != 0 && io_err == 0) {
            io_err = (errno != 0) ? errno : EIO;
        }
        if (io_err != 0) {
            (void)unlink(tmp_path);
            return -io_err;
        }
    }

    if (rename(tmp_path, final_path) != 0) {
        int err = errno;
        (void)unlink(tmp_path);
        return -err;
    }

    bb->total_captured++;
    prune_old_bundles(bb->dir);

    if (seq_out) {
        *seq_out = seq;
    }
    if (fname_out && fname_cap > 0U) {
        snprintf(fname_out, fname_cap, "%s", fname);
    }
    return 0;
}

size_t blackbox_list_json(const struct lpos_blackbox *bb, char *buf, size_t cap)
{
    struct bb_entry ents[32];
    size_t n;
    size_t i;
    size_t off = 0U;
    char dir_esc[200];

    lpos_json_escape(bb->dir, dir_esc, sizeof(dir_esc));
    n = scan_bundles(bb->dir, ents, 32U);

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
        "{\"ok\":true,\"dir\":\"%s\",\"ring_frames\":%u,\"count\":%u,\"bundles\":[",
        dir_esc, (unsigned int)bb->count, (unsigned int)n);
    for (i = 0U; i < n; i++) {
        char f_esc[160], r_esc[64];
        lpos_json_escape(ents[i].fname, f_esc, sizeof(f_esc));
        lpos_json_escape(ents[i].reason, r_esc, sizeof(r_esc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"id\":%u,\"filename\":\"%s\",\"reason\":\"%s\",\"size_bytes\":%llu}",
            (i == 0U) ? "" : ",",
            (unsigned int)ents[i].seq, f_esc, r_esc,
            (unsigned long long)ents[i].size_bytes);
    }
    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "]}\n");
    return (off < cap) ? off : (cap - 1U);
}

int blackbox_show_json(const struct lpos_blackbox *bb, uint32_t seq_id,
                       char *buf, size_t cap)
{
    struct bb_entry ents[32];
    size_t n;
    size_t i;
    const struct bb_entry *hit = NULL;
    char fpath[320];
    FILE *fp;
    size_t rd;

    if (!bb || !buf || cap < 64U) {
        return -EINVAL;
    }
    n = scan_bundles(bb->dir, ents, 32U);
    if (n == 0U) {
        snprintf(buf, cap, "{\"ok\":false,\"error\":\"NO_BLACKBOX_BUNDLES\"}\n");
        return -ENOENT;
    }
    if (seq_id == 0U) {
        hit = &ents[0];
    } else {
        for (i = 0U; i < n; i++) {
            if (ents[i].seq == seq_id) {
                hit = &ents[i];
                break;
            }
        }
    }
    if (!hit) {
        snprintf(buf, cap, "{\"ok\":false,\"error\":\"BUNDLE_NOT_FOUND\",\"id\":%u}\n",
                 (unsigned int)seq_id);
        return -ENOENT;
    }
    snprintf(fpath, sizeof(fpath), "%s/%s", bb->dir, hit->fname);
    fp = fopen(fpath, "r");
    if (!fp) {
        snprintf(buf, cap, "{\"ok\":false,\"error\":\"OPEN_FAILED\"}\n");
        return -errno;
    }
    rd = fread(buf, 1U, cap - 2U, fp);
    fclose(fp);
    buf[rd] = '\0';
    if (rd == 0U || buf[rd - 1U] != '\n') {
        buf[rd] = '\n';
        buf[rd + 1U] = '\0';
    }
    return 0;
}
