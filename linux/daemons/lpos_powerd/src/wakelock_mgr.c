/* SPDX-License-Identifier: MIT */
#include "powerd_internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

int wakelock_acquire(struct lpos_powerd_ctx *ctx, const char *name, uint32_t timeout_ms)
{
    uint32_t i;
    int free_idx = -1;
    uint64_t now = lpos_mono_ms();
    char detail[96];

    if (!ctx || !name || name[0] == '\0') {
        return -EINVAL;
    }
    /* Held wakelock is foreground activity: exit the ACTIVE slow tick now. */
    powerd_notify_activity(ctx);

    for (i = 0U; i < POWERD_MAX_WAKELOCKS; i++) {
        if (ctx->locks[i].active && strcmp(ctx->locks[i].name, name) == 0) {
            ctx->locks[i].acquired_ms = now;
            ctx->locks[i].timeout_ms  = timeout_ms;
            ctx->last_activity_ms     = now;
            return 0;
        }
        if (!ctx->locks[i].active && free_idx < 0) {
            free_idx = (int)i;
        }
    }
    if (free_idx < 0) {
        return -ENOSPC;
    }

    memset(&ctx->locks[free_idx], 0, sizeof(ctx->locks[free_idx]));
    ctx->locks[free_idx].active      = 1;
    ctx->locks[free_idx].acquired_ms = now;
    ctx->locks[free_idx].timeout_ms  = timeout_ms;
    snprintf(ctx->locks[free_idx].name, sizeof(ctx->locks[free_idx].name), "%s", name);
    ctx->locks[free_idx].kernel_synced = (lpos_hal_kernel_wakelock_acquire(name) == 0) ? 1 : 0;
    ctx->last_activity_ms = now;

    snprintf(detail, sizeof(detail), "acquire %s timeout_ms=%u kernel=%d",
             name, (unsigned int)timeout_ms, ctx->locks[free_idx].kernel_synced);
    powerd_log_event(ctx, 101U, "WL_ACQ", detail);
    LPOS_INFO("wakelock acquired: %s (timeout=%ums, kernel=%d)",
              name, (unsigned int)timeout_ms, ctx->locks[free_idx].kernel_synced);
    return 0;
}

int wakelock_release(struct lpos_powerd_ctx *ctx, const char *name)
{
    uint32_t i;
    char detail[96];

    if (!ctx || !name || name[0] == '\0') {
        return -EINVAL;
    }
    for (i = 0U; i < POWERD_MAX_WAKELOCKS; i++) {
        if (ctx->locks[i].active && strcmp(ctx->locks[i].name, name) == 0) {
            if (ctx->locks[i].kernel_synced) {
                (void)lpos_hal_kernel_wakelock_release(ctx->locks[i].name);
            }
            ctx->locks[i].active = 0;
            snprintf(detail, sizeof(detail), "release %s", name);
            powerd_log_event(ctx, 102U, "WL_REL", detail);
            LPOS_INFO("wakelock released: %s", name);
            return 0;
        }
    }
    /* Also attempt kernel unlock in case a stale kernel lock exists */
    (void)lpos_hal_kernel_wakelock_release(name);
    return -ENOENT;
}

void wakelock_tick(struct lpos_powerd_ctx *ctx, uint64_t now_ms)
{
    uint32_t i;

    for (i = 0U; i < POWERD_MAX_WAKELOCKS; i++) {
        struct lpos_wakelock *wl = &ctx->locks[i];
        uint64_t held_ms;
        char detail[96];

        if (!wl->active) {
            continue;
        }
        held_ms = (now_ms >= wl->acquired_ms) ? (now_ms - wl->acquired_ms) : 0ULL;

        if (wl->timeout_ms > 0U && held_ms >= (uint64_t)wl->timeout_ms) {
            if (wl->kernel_synced) {
                (void)lpos_hal_kernel_wakelock_release(wl->name);
            }
            snprintf(detail, sizeof(detail), "expired %.32s after %llums",
                     wl->name, (unsigned long long)held_ms);
            powerd_log_event(ctx, 103U, "WL_EXPIRE", detail);
            LPOS_INFO("wakelock expired: %s (%llums)", wl->name, (unsigned long long)held_ms);
            wl->active = 0;
        } else if (wl->timeout_ms == 0U &&
                   ctx->cfg.wakelock_leak_ms > 0U &&
                   held_ms >= (uint64_t)ctx->cfg.wakelock_leak_ms) {
            if (wl->kernel_synced) {
                (void)lpos_hal_kernel_wakelock_release(wl->name);
            }
            ctx->wakelock_reclaims++;
            snprintf(detail, sizeof(detail), "leak breaker reclaimed %.32s (%llums)",
                     wl->name, (unsigned long long)held_ms);
            powerd_log_event(ctx, 104U, "WL_RECLAIM", detail);
            LPOS_WARN("WAKELOCK LEAK BREAKER reclaimed '%s' after %llums!",
                      wl->name, (unsigned long long)held_ms);
            wl->active = 0;
        }
    }
}

uint32_t wakelock_active_count(const struct lpos_powerd_ctx *ctx)
{
    uint32_t i;
    uint32_t cnt = 0U;

    for (i = 0U; i < POWERD_MAX_WAKELOCKS; i++) {
        if (ctx->locks[i].active) {
            cnt++;
        }
    }
    return cnt;
}

size_t wakelock_format_json_array(const struct lpos_powerd_ctx *ctx, char *buf, size_t cap)
{
    uint64_t now = lpos_mono_ms();
    size_t off = 0U;
    uint32_t i;
    int first = 1;

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "[");
    for (i = 0U; i < POWERD_MAX_WAKELOCKS; i++) {
        const struct lpos_wakelock *wl = &ctx->locks[i];
        char esc[96];
        uint64_t held_ms;

        if (!wl->active) {
            continue;
        }
        held_ms = (now >= wl->acquired_ms) ? (now - wl->acquired_ms) : 0ULL;
        lpos_json_escape(wl->name, esc, sizeof(esc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
                                "%s{\"name\":\"%s\",\"held_ms\":%llu,\"timeout_ms\":%u,\"kernel\":%d}",
                                first ? "" : ",",
                                esc,
                                (unsigned long long)held_ms,
                                (unsigned int)wl->timeout_ms,
                                wl->kernel_synced);
        first = 0;
    }
    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "]");
    return (off < cap) ? off : (cap - 1U);
}
