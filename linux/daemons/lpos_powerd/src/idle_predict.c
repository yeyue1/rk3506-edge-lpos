/* SPDX-License-Identifier: MIT */
#include "idle_predict.h"

#include <string.h>

void idle_window_init(struct idle_window_hist *h)
{
    if (!h) {
        return;
    }
    memset(h, 0, sizeof(*h));
}

void idle_window_push(struct idle_window_hist *h, uint32_t idle_ms)
{
    size_t idx;

    if (!h) {
        return;
    }
    if (h->count < LPOS_IDLE_WINDOW_HIST) {
        idx = h->count;
        h->windows[idx] = idle_ms;
        h->count++;
        h->sum_ms += idle_ms;
    } else {
        /* Ring buffer: drop the oldest sample, keep the moving average current. */
        h->sum_ms -= h->windows[0];
        memmove(&h->windows[0], &h->windows[1],
                (LPOS_IDLE_WINDOW_HIST - 1U) * sizeof(h->windows[0]));
        h->windows[LPOS_IDLE_WINDOW_HIST - 1U] = idle_ms;
        h->sum_ms += idle_ms;
    }
}

uint32_t idle_window_predict_s(const struct idle_window_hist *h,
                                uint32_t min_s, uint32_t max_s)
{
    uint32_t avg_ms;
    uint32_t pred_s;

    if (!h || h->count == 0U) {
        return min_s;
    }
    if (max_s < min_s) {
        max_s = min_s;
    }
    avg_ms = h->sum_ms / (uint32_t)h->count;
    pred_s = (avg_ms + 500U) / 1000U;
    if (pred_s < min_s) {
        pred_s = min_s;
    }
    if (pred_s > max_s) {
        pred_s = max_s;
    }
    return pred_s;
}
