/* SPDX-License-Identifier: MIT */
#include "powerd_internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

int m0_bridge_init(struct lpos_powerd_ctx *ctx)
{
    int rc;
    uint32_t per_s = 0U;
    int32_t hi_mc = 0;

    if (!ctx) {
        return -EINVAL;
    }
    ctx->m0.fd = -1;
    rc = lpos_m0_open(&ctx->m0, ctx->cfg.rpmsg_dev);
    if (rc != 0) {
        ctx->m0_online = 0;
        LPOS_WARN("M0 RPMsg device %s unavailable (rc=%d), running in A7-only fallback",
                  ctx->cfg.rpmsg_dev, rc);
        return rc;
    }

    rc = lpos_m0_ping(&ctx->m0, &ctx->m0_last_ping);
    if (rc != 0) {
        ctx->m0_online = 0;
        LPOS_WARN("M0 PING failed on %s (rc=%d)", ctx->cfg.rpmsg_dev, rc);
        return rc;
    }

    ctx->m0_online = 1;
    /* Rehydrate persistent (boot_id, sample_seq) dedup cursor from WAL before syncing M0 */
    {
        uint32_t disk_bid = 0U, disk_seq = 0U;
        if (lpos_tsdb_last_m0_identity(&ctx->tsdb, &disk_bid, &disk_seq) == 0) {
            /* The M0 restarts sample_seq at 1 on every M0 reset while its boot_id
             * can collide across resets. If the persisted cursor claims more
             * samples than the M0 could possibly have produced during its current
             * uptime (ticks_s / period), the cursor belongs to a previous M0 epoch:
             * discard it instead of silently dropping all fresh samples. */
            uint32_t per = (ctx->cfg.m0_sample_period_s > 0U) ? ctx->cfg.m0_sample_period_s : 1U;
            uint32_t max_possible = ctx->m0_last_ping.ticks_s / per + 4U;
            if (disk_seq > max_possible) {
                LPOS_INFO("M0 dedup cursor discarded: disk last_seq=%u > M0 uptime capacity %u "
                          "(ticks_s=%u, period=%us) -> fresh M0 epoch",
                          (unsigned int)disk_seq, (unsigned int)max_possible,
                          (unsigned int)ctx->m0_last_ping.ticks_s, (unsigned int)per);
            } else {
                ctx->m0_dedup.last_boot_id         = disk_bid;
                ctx->m0_dedup.last_committed_seq   = disk_seq;
                ctx->m0_dedup.last_written_boot_id = disk_bid;
                ctx->m0_dedup.last_written_seq     = disk_seq;
                LPOS_INFO("M0 dedup cursor recovered from WAL: boot_id=%u last_seq=%u",
                          (unsigned int)disk_bid, (unsigned int)disk_seq);
            }
        }
    }
    if (lpos_m0_cfg(&ctx->m0, ctx->cfg.m0_sample_period_s, ctx->cfg.m0_temp_hi_mc,
                    &per_s, &hi_mc) == 0) {
        LPOS_INFO("M0 Tickless sentinel synced: sample=%us, hi_temp=%dmC, ticks_s=%u, temp=%dmC, timer_irqs=%u, rtt=%uus",
                  (unsigned int)per_s, (int)hi_mc,
                  (unsigned int)ctx->m0_last_ping.ticks_s,
                  (int)ctx->m0_last_ping.temp_mc,
                  (unsigned int)ctx->m0_last_ping.timer_irqs,
                  (unsigned int)ctx->m0_last_ping.rtt_us);
    }
    if (lpos_m0_stats(&ctx->m0, &ctx->m0_last_stats) == 0) {
        if (ctx->m0_last_stats.boot_id != 0U) {
            if (ctx->m0_dedup.last_boot_id != 0U &&
                ctx->m0_last_stats.boot_id != ctx->m0_dedup.last_boot_id) {
                ctx->m0_dedup.last_committed_seq = 0U;
                ctx->m0_dedup.last_written_seq   = 0U;
            }
            ctx->m0_dedup.last_boot_id         = ctx->m0_last_stats.boot_id;
            ctx->m0_dedup.last_written_boot_id = ctx->m0_last_stats.boot_id;
            ctx->m0_dedup.ring_overwrites      = ctx->m0_last_stats.ring_overwrites;
        }
    }
    powerd_log_event(ctx, 301U, "M0_ONLINE", "M0 32KB SRAM Tickless sentinel handshake OK");
    return 0;
}

int m0_bridge_refresh(struct lpos_powerd_ctx *ctx)
{
    int rc;

    if (!ctx) {
        return -EINVAL;
    }
    if (ctx->m0.fd < 0) {
        if (lpos_m0_open(&ctx->m0, ctx->cfg.rpmsg_dev) != 0) {
            ctx->m0_online = 0;
            return -ENODEV;
        }
    }
    rc = lpos_m0_ping(&ctx->m0, &ctx->m0_last_ping);
    if (rc == 0) {
        ctx->m0_online = 1;
    } else {
        ctx->m0_online = 0;
    }
    return rc;
}

int m0_bridge_sync_stats(struct lpos_powerd_ctx *ctx)
{
    int rc;
    if (!ctx) {
        return -EINVAL;
    }
    rc = lpos_m0_stats(&ctx->m0, &ctx->m0_last_stats);
    if (rc == 0) {
        ctx->m0_online = 1;
        if (ctx->m0_last_stats.boot_id != 0U) {
            if (ctx->m0_dedup.last_boot_id != 0U &&
                ctx->m0_last_stats.boot_id != ctx->m0_dedup.last_boot_id) {
                ctx->m0_dedup.last_committed_seq = 0U;
                ctx->m0_dedup.last_written_seq   = 0U;
            }
            ctx->m0_dedup.last_boot_id         = ctx->m0_last_stats.boot_id;
            ctx->m0_dedup.last_written_boot_id = ctx->m0_last_stats.boot_id;
            ctx->m0_dedup.ring_overwrites      = ctx->m0_last_stats.ring_overwrites;
        }
    }
    return rc;
}

struct tsdb_append_ctx {
    struct lpos_tsdb *db;
    uint64_t          boot_ms;
};

static int tsdb_append_cb(void *wal_ctx, const struct lpos_rec_m0_sample_v2 *rec, int do_sync)
{
    struct tsdb_append_ctx *ac = (struct tsdb_append_ctx *)wal_ctx;
    return lpos_tsdb_append(ac->db, TSDB_REC_M0_SAMPLE_V2, ac->boot_ms,
                            rec, (uint32_t)sizeof(*rec), do_sync);
}

static int tsdb_sync_cb(void *wal_ctx)
{
    struct tsdb_append_ctx *ac = (struct tsdb_append_ctx *)wal_ctx;
    return lpos_tsdb_sync(ac->db);
}

static int tsdb_recover_cb(void *wal_ctx, uint32_t *boot_id_out, uint32_t *seq_out)
{
    struct tsdb_append_ctx *ac = (struct tsdb_append_ctx *)wal_ctx;
    return lpos_tsdb_last_m0_identity(ac->db, boot_id_out, seq_out);
}

/*
 * Deduplicating, crash-safe batch commit engine (unit-testable with fault injection):
 *   - Persists (boot_id, sample_seq) via TSDB_REC_M0_SAMPLE_V2 so restarts never duplicate.
 *   - Reconciles write-succeeded-but-sync-failed records via recover_fn so retries sync
 *     instead of appending a duplicate row!
 *   - Resets sequence epoch when M0 boot_id changes (reboot or RST).
 *   - Always resets per-batch counters (rx/persisted/valid/stale) at entry.
 */
int m0_bridge_commit_samples(struct lpos_m0_dedup_state *ds,
                             const struct lpos_m0_sample *samples, size_t n,
                             const struct lpos_m0_batch_meta *meta,
                             lpos_m0_wal_append_fn append_fn,
                             lpos_m0_wal_sync_fn sync_fn,
                             lpos_m0_wal_recover_fn recover_fn,
                             void *wal_ctx,
                             uint32_t *newly_persisted_out)
{
    size_t i;
    size_t pending_write_indices[48];
    size_t pending_cnt = 0U;
    uint32_t last_written_seq = 0U;
    uint32_t written_now = 0U;
    uint32_t valid_cnt = 0U;
    uint32_t stale_cnt = 0U;
    uint32_t need_resync_cnt = 0U;
    uint32_t need_resync_valid = 0U;
    uint32_t need_resync_stale = 0U;
    uint32_t need_resync_max_seq = 0U;
    uint32_t skip_floor_seq = 0U;
    int fail_rc = 0;
    int epoch_reset = 0;

    if (newly_persisted_out) {
        *newly_persisted_out = 0U;
    }
    if (!ds || !meta || !append_fn || (n > 0U && !samples)) {
        return -EINVAL;
    }
    if (n > 48U) {
        return -EOVERFLOW;
    }

    ds->last_batch_rx           = (uint32_t)n;
    ds->last_batch_persisted    = 0U;
    ds->last_valid_temp_samples = 0U;
    ds->last_stale_samples      = 0U;

    /* Epoch rollover detection: the M0 restarts sample_seq at 1 on every M0 reset,
     * while its boot_id (derived from boot-time timer/TSADC values) can collide
     * across resets. A batch whose first sequence number sits far below our
     * committed cursor is a fresh M0 epoch (not a duplicate retry): reset the
     * dedup cursor and skip WAL reconcile so the new samples are accepted
     * instead of being dropped as duplicates until seq exceeds the old cursor. */
    if (n > 0U && samples[0].sample_seq > 0U && ds->last_committed_seq > 0U &&
        samples[0].sample_seq + 16U < ds->last_committed_seq) {
        epoch_reset = 1;
        ds->last_boot_id         = 0U;
        ds->last_committed_seq   = 0U;
        ds->last_written_boot_id = 0U;
        ds->last_written_seq     = 0U;
    }

    if (meta->boot_id != 0U && meta->boot_id != ds->last_boot_id) {
        ds->last_boot_id         = meta->boot_id;
        ds->last_committed_seq   = 0U;
        ds->last_written_boot_id = meta->boot_id;
        ds->last_written_seq     = 0U;
    }
    ds->ring_overwrites = meta->ring_overwrites;
    ds->rx_samples     += (uint32_t)n;

    /* Reconcile on-disk identity in case an earlier write succeeded before sync failed */
    if (!epoch_reset && meta->boot_id != 0U && recover_fn != NULL) {
        uint32_t dbid = 0U, dseq = 0U;
        /* Only adopt an on-disk identity that plausibly belongs to THIS epoch's
         * uncommitted tail (at most one batch = 48 records ahead of our committed
         * cursor). A far-ahead dseq under a colliding boot_id is a stale previous
         * M0 epoch; adopting it would make need_resync swallow every fresh sample. */
        if (recover_fn(wal_ctx, &dbid, &dseq) == 0 && dbid == meta->boot_id &&
            dseq <= ds->last_committed_seq + 64U) {
            if (dseq > ds->last_written_seq || ds->last_written_boot_id != dbid) {
                ds->last_written_boot_id = dbid;
                ds->last_written_seq     = dseq;
            }
        }
    }

    skip_floor_seq = ds->last_committed_seq;
    if (meta->boot_id != 0U && ds->last_written_boot_id == meta->boot_id &&
        ds->last_written_seq > skip_floor_seq) {
        skip_floor_seq = ds->last_written_seq;
    }

    /* Partition samples into committed-skip, written-needs-resync, and truly-new */
    for (i = 0U; i < n; i++) {
        uint32_t sseq = samples[i].sample_seq;
        if (meta->boot_id != 0U && sseq > 0U && ds->last_committed_seq > 0U &&
            (int32_t)(sseq - ds->last_committed_seq) <= 0) {
            ds->dedup_skipped++;
            continue;
        }
        if (meta->boot_id != 0U && sseq > 0U && skip_floor_seq > ds->last_committed_seq &&
            (int32_t)(sseq - skip_floor_seq) <= 0) {
            need_resync_cnt++;
            if (sseq > need_resync_max_seq) {
                need_resync_max_seq = sseq;
            }
            if (samples[i].flags & LPOS_M0_FLAG_SENSOR_STALE) {
                need_resync_stale++;
            } else {
                need_resync_valid++;
            }
            continue;
        }
        pending_write_indices[pending_cnt++] = i;
    }

    for (i = 0U; i < pending_cnt; i++) {
        size_t idx = pending_write_indices[i];
        struct lpos_rec_m0_sample_v2 rec;
        int is_last = (i + 1U == pending_cnt) ? 1 : 0;
        int wrc;

        rec.tick_s     = samples[idx].tick_s;
        rec.temp_raw   = samples[idx].temp_raw;
        rec.temp_mc    = samples[idx].temp_mc;
        rec.flags      = samples[idx].flags;
        rec.boot_id    = meta->boot_id;
        rec.sample_seq = samples[idx].sample_seq;

        wrc = append_fn(wal_ctx, &rec, is_last);
        if (wrc != 0) {
            /* Check if append actually wrote the record before sync returned error! */
            if (meta->boot_id != 0U && recover_fn != NULL) {
                uint32_t dbid = 0U, dseq = 0U;
                if (recover_fn(wal_ctx, &dbid, &dseq) == 0 && dbid == meta->boot_id &&
                    dseq <= ds->last_committed_seq + 64U &&
                    (ds->last_written_boot_id != dbid || dseq > ds->last_written_seq)) {
                    ds->last_written_boot_id = dbid;
                    ds->last_written_seq     = dseq;
                }
            }
            fail_rc = wrc;
            break;
        }
        written_now++;
        if (samples[idx].sample_seq > 0U) {
            last_written_seq         = samples[idx].sample_seq;
            ds->last_written_boot_id = meta->boot_id;
            if (samples[idx].sample_seq > ds->last_written_seq) {
                ds->last_written_seq = samples[idx].sample_seq;
            }
        }
        if (samples[idx].flags & LPOS_M0_FLAG_SENSOR_STALE) {
            stale_cnt++;
        } else {
            valid_cnt++;
        }
    }

    if (fail_rc != 0) {
        /* If an earlier prefix succeeded before the failure, sync it and promote committed seq */
        if ((written_now > 0U || need_resync_cnt > 0U) && sync_fn != NULL && sync_fn(wal_ctx) == 0) {
            uint32_t promo_seq = (last_written_seq > need_resync_max_seq)
                                 ? last_written_seq : need_resync_max_seq;
            if (meta->boot_id != 0U && promo_seq > ds->last_committed_seq) {
                ds->last_committed_seq = promo_seq;
            }
            ds->persisted_samples       += (written_now + need_resync_cnt);
            ds->last_batch_persisted     = (written_now + need_resync_cnt);
            ds->last_valid_temp_samples  = (valid_cnt + need_resync_valid);
            ds->last_stale_samples       = (stale_cnt + need_resync_stale);
            if (newly_persisted_out) {
                *newly_persisted_out = (written_now + need_resync_cnt);
            }
        }
        return fail_rc;
    }

    /* If some samples were already on disk awaiting sync (with zero new appends), sync now */
    if (pending_cnt == 0U && need_resync_cnt > 0U) {
        if (sync_fn != NULL) {
            int src = sync_fn(wal_ctx);
            if (src != 0) {
                return src;
            }
        }
    }

    if (written_now > 0U || need_resync_cnt > 0U) {
        uint32_t promo_seq = (last_written_seq > need_resync_max_seq)
                             ? last_written_seq : need_resync_max_seq;
        if (meta->boot_id != 0U && promo_seq > ds->last_committed_seq) {
            ds->last_committed_seq = promo_seq;
        }
        ds->persisted_samples       += (written_now + need_resync_cnt);
        ds->last_batch_persisted     = (written_now + need_resync_cnt);
        ds->last_valid_temp_samples  = (valid_cnt + need_resync_valid);
        ds->last_stale_samples       = (stale_cnt + need_resync_stale);
    }
    if (newly_persisted_out) {
        *newly_persisted_out = (written_now + need_resync_cnt);
    }
    return 0;
}

/*
 * Two-phase reliable BATCH -> WAL commit (+fdatasync) -> ACK drain:
 *   - Clears per-batch counters unconditionally at entry (empty/error reports 0!).
 *   - Strict frame/seq/index/END validation in lpos_m0_batch().
 *   - Deduplicates already-persisted/written (boot_id, sample_seq) on retries & restarts.
 *   - Withholds ACK on ANY WAL write/sync failure.
 *   - Returns error (and does NOT log "acked") if lpos_m0_ack() fails!
 */
int m0_bridge_drain_batch(struct lpos_powerd_ctx *ctx, uint32_t *drained_out)
{
    struct lpos_m0_sample samples[48];
    struct lpos_m0_batch_meta meta;
    struct tsdb_append_ctx ac;
    size_t n = 0U;
    uint32_t newly_persisted = 0U;
    uint32_t popped = 0U, rem = 0U;
    int rc;

    if (drained_out) {
        *drained_out = 0U;
    }
    if (!ctx) {
        return -EINVAL;
    }
    ctx->m0_dedup.last_batch_rx           = 0U;
    ctx->m0_dedup.last_batch_persisted    = 0U;
    ctx->m0_dedup.last_batch_acked        = 0U;
    ctx->m0_dedup.last_valid_temp_samples = 0U;
    ctx->m0_dedup.last_stale_samples      = 0U;

    memset(&meta, 0, sizeof(meta));
    rc = lpos_m0_batch(&ctx->m0, samples, 48U, &n, &meta);
    if (rc != 0) {
        LPOS_WARN("M0 BATCH receive/validation failed (rc=%d); withholding ACK", rc);
        return rc;
    }
    if (n == 0U) {
        if (meta.boot_id != 0U) {
            ctx->m0_dedup.ring_overwrites = meta.ring_overwrites;
        }
        return 0;
    }

    ac.db      = &ctx->tsdb;
    ac.boot_ms = lpos_boot_ms();
    rc = m0_bridge_commit_samples(&ctx->m0_dedup, samples, n, &meta,
                                  tsdb_append_cb, tsdb_sync_cb, tsdb_recover_cb,
                                  &ac, &newly_persisted);
    ctx->m0_total_drained = ctx->m0_dedup.persisted_samples;
    if (rc != 0) {
        LPOS_ERR("WAL commit failed for M0 batch #%u (rc=%d, prefix_persisted=%u/%u); withholding ACK!",
                 (unsigned int)meta.batch_id, rc,
                 (unsigned int)newly_persisted, (unsigned int)n);
        return rc;
    }

    if (meta.batch_id > 0U) {
        rc = lpos_m0_ack(&ctx->m0, meta.batch_id, (uint32_t)n, &popped, &rem);
        if (rc != 0) {
            LPOS_WARN("M0 ACK failed for batch #%u (rc=%d); persisted=%u, will dedup on retry",
                      (unsigned int)meta.batch_id, rc, (unsigned int)newly_persisted);
            return rc;
        }
        ctx->m0_dedup.acked_samples    += popped;
        ctx->m0_dedup.last_batch_acked  = popped;
    }

    if (drained_out) {
        *drained_out = newly_persisted;
    }
    {
        char detail[96];
        snprintf(detail, sizeof(detail),
                 "acked batch #%u: rx=%u persisted=%u popped=%u (valid=%u stale=%u)",
                 (unsigned int)meta.batch_id,
                 (unsigned int)n,
                 (unsigned int)newly_persisted,
                 (unsigned int)popped,
                 (unsigned int)ctx->m0_dedup.last_valid_temp_samples,
                 (unsigned int)ctx->m0_dedup.last_stale_samples);
        powerd_log_event(ctx, 302U, "M0_BATCH", detail);
        LPOS_INFO("%s", detail);
    }
    return 0;
}
