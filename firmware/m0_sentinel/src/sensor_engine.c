/* SPDX-License-Identifier: MIT */
/*
 * sensor_engine.c — Cortex-M0 32KB SRAM Hardware TSADC Engine (v2)
 *   - Reads RK3506 TSADC->DATA[0] (0xFF65002C, read-only, zero Linux contention)
 *   - 4-point moving average + thermal hysteresis (5.0 C) + alert cooldown (10s)
 *   - Fixed-point dT/dt rapid temperature-rise anomaly detection (+3.0 C/sample)
 *   - 48-slot SRAM ring buffer with 75% watermark & two-phase BATCH/ACK reliability
 */
#include "sentinel.h"

static struct sentinel_cfg g_cfg;
static struct sentinel_sample g_ring[SENTINEL_RING_CAP];
static uint32_t g_ring_head = 0U;
static uint32_t g_ring_tail = 0U;
static uint32_t g_ring_count = 0U;
static uint32_t g_boot_id = 1U;
static uint32_t g_next_sample_seq = 1U;
static uint32_t g_ring_overwrites = 0U;

static uint32_t g_batch_id = 0U;
static uint32_t g_batch_pending_count = 0U;
static uint32_t g_batch_last_seq = 0U;
static int      g_batch_acked = 1;

static uint32_t g_ma_buf[SENTINEL_MA_WINDOW];
static uint32_t g_ma_idx = 0U;
static uint32_t g_ma_filled = 0U;

static uint32_t g_last_raw = 0U;
static int32_t  g_last_mc = 0;
static int32_t  g_prev_sample_mc = 0;
static int      g_has_prev_sample = 0;

static int      g_alert_latched = 0;
static uint32_t g_last_alert_wake_s = 0U;
static uint64_t g_next_sample_32k = 0ULL;

/* Reliability diagnostics (SRAM-resident, published to reserved shmem words) */
static uint32_t g_stale_count = 0U;
static uint32_t g_rate_events = 0U;
static int32_t  g_min_mc = 0;
static int32_t  g_max_mc = 0;
static uint32_t g_rate_cooldown_until_s = 0U;

static void update_watermark_flag(struct sentinel_stats *st)
{
    if (!st) {
        return;
    }
    if (g_ring_count >= SENTINEL_RING_WATERMARK) {
        st->flags |= LPOS_M0_FLAG_WATERMARK;
    } else {
        st->flags &= ~LPOS_M0_FLAG_WATERMARK;
    }
}

static void ring_push(uint32_t tick_s, uint32_t raw, int32_t mc, uint32_t flags,
                      struct sentinel_stats *st)
{
    uint32_t seq = g_next_sample_seq++;
    if (seq == 0U) {
        seq = g_next_sample_seq++;
    }
    g_ring[g_ring_head].sample_seq = seq;
    g_ring[g_ring_head].tick_s     = tick_s;
    g_ring[g_ring_head].temp_raw   = raw;
    g_ring[g_ring_head].temp_mc    = mc;
    g_ring[g_ring_head].flags      = flags;
    g_ring_head = (g_ring_head + 1U) % SENTINEL_RING_CAP;
    if (g_ring_count < SENTINEL_RING_CAP) {
        g_ring_count++;
    } else {
        g_ring_tail = (g_ring_tail + 1U) % SENTINEL_RING_CAP;
        g_ring_overwrites++;
        if (st) {
            st->ring_overwrites = g_ring_overwrites;
            st->flags |= LPOS_M0_FLAG_RING_OVR;
        }
    }
    update_watermark_flag(st);

    /* If ring hits 75% watermark while armed in deep sleep, proactively wake A7 to drain */
    if (st && (g_ring_count == SENTINEL_RING_WATERMARK) && (st->flags & LPOS_M0_FLAG_ARMED)) {
        wake_ctrl_request_pulse();
    }
}

#ifdef LPOS_HOST_UNIT_TEST
extern uint32_t lpos_ut_read_tsadc_raw(uint32_t m0_flags);
static uint32_t read_tsadc_raw(uint32_t m0_flags)
{
    return lpos_ut_read_tsadc_raw(m0_flags);
}
#else
#define CRU_CLKGATE_CON21_REG  (*(volatile const uint32_t *)0xFF9A0854U)
#define CRU_PCLK_TSADC_GATE    (1U << 14)

static uint32_t read_tsadc_raw(uint32_t m0_flags)
{
    volatile const uint32_t *reg = (volatile const uint32_t *)LPOS_TSADC_DATA0_PHYS;
    /* Silicon finding on RK3506:
     * TSADC (0xFF65002C) sits behind the PD_VIO BIU bridge (pclk_vio_root).
     * During ARMOFF_DDRPD, OP-TEE places PD_VIO BIU into hardware idle (PMU_BIU_IDLE_CON)
     * and Linux rockchip_thermal_suspend() gates PCLK_TSADC (CRU_CLKGATE_CON21[14]).
     * An APB read to 0xFF65002C while PD_VIO BIU is idle stalls M0 (HREADY=0) until A7 resumes.
     * Skip TSADC APB access while ARMED (record in-sleep sentinel tick with SENSOR_STALE flag). */
    if ((m0_flags & LPOS_M0_FLAG_ARMED) || (CRU_CLKGATE_CON21_REG & CRU_PCLK_TSADC_GATE)) {
        return 0U;
    }
    return (*reg) & LPOS_TSADC_DATA_MASK;
}
#endif

void sensor_engine_init(void)
{
    uint32_t raw = read_tsadc_raw(0U);
    uint64_t now = rtc32k_now();
    g_cfg.sample_period_s = SENTINEL_DEFAULT_SAMPLE;
    g_cfg.temp_hi_mc      = SENTINEL_DEFAULT_HI_MC;
    g_ring_head = 0U;
    g_ring_tail = 0U;
    g_ring_count = 0U;
    g_boot_id = ((uint32_t)now ^ (raw << 16) ^ 0x5A350601U);
    if (g_boot_id == 0U) {
        g_boot_id = 1U;
    }
    g_next_sample_seq = 1U;
    g_ring_overwrites = 0U;
    g_batch_id = 0U;
    g_batch_pending_count = 0U;
    g_batch_last_seq = 0U;
    g_batch_acked = 1;
    g_ma_idx = 0U;
    g_ma_filled = 0U;
    g_alert_latched = 0;
    g_last_alert_wake_s = 0U;
    g_has_prev_sample = 0;
    g_stale_count = 0U;
    g_rate_events = 0U;
    g_rate_cooldown_until_s = 0U;
    g_min_mc = 0;
    g_max_mc = 0;

    if (raw > 362U && raw < 780U) {
        g_last_raw = raw;
        g_last_mc  = lpos_tsadc_raw_to_mc(raw);
        g_prev_sample_mc = g_last_mc;
        g_has_prev_sample = 1;
        g_ma_buf[0] = raw;
        g_ma_filled = 1U;
        g_ma_idx = 1U;
        g_min_mc = g_last_mc;
        g_max_mc = g_last_mc;
    }
    g_next_sample_32k = now + ((uint64_t)g_cfg.sample_period_s * (uint64_t)LPOS_RTC32K_HZ);
}

void sensor_engine_set_cfg(uint32_t sample_s, int32_t temp_hi_mc)
{
    if (sample_s >= 1U && sample_s <= 3600U) {
        g_cfg.sample_period_s = sample_s;
        g_next_sample_32k = rtc32k_now() + ((uint64_t)sample_s * (uint64_t)LPOS_RTC32K_HZ);
    }
    if (temp_hi_mc >= 20000 && temp_hi_mc <= 115000) {
        g_cfg.temp_hi_mc = temp_hi_mc;
    }
}

void sensor_engine_get_cfg(struct sentinel_cfg *out)
{
    if (out) {
        *out = g_cfg;
    }
}

/* Effective sampling cadence: while ARMED in deep sleep the TSADC is gated and only
 * stale records are produced, so the cadence is stretched to cut TIMER4 wakeups and
 * ring churn. Fresh (non-armed) readings keep the configured period unchanged. */
static uint32_t effective_period_s(uint32_t armed)
{
    uint32_t p = g_cfg.sample_period_s;
    if (armed) {
        p = p * SENTINEL_ARMED_STALE_MULT;
        if (p < SENTINEL_ARMED_STALE_MIN_S) p = SENTINEL_ARMED_STALE_MIN_S;
        if (p > SENTINEL_ARMED_STALE_MAX_S) p = SENTINEL_ARMED_STALE_MAX_S;
    }
    return p;
}

uint32_t sensor_engine_armed_period_s(void)
{
    return effective_period_s(1U);
}

uint64_t sensor_engine_next_sample_32k(void)
{
    return g_next_sample_32k;
}

void sensor_engine_run_due(struct sentinel_stats *st)
{
    uint64_t now = rtc32k_now();
    uint32_t now_s;
    uint32_t raw;
    uint32_t sum = 0U;
    uint32_t i;
    uint32_t avg_raw;
    int32_t mc;
    uint32_t rec_flags;

    if ((now + 4096ULL) < g_next_sample_32k) {
        return;
    }
    /* Schedule next periodic deadline by deadline accumulation (avoids drift when
     * the CPU wakes late); catch up to `now` if one or more periods were missed. */
    {
        uint32_t armed = (st->flags & LPOS_M0_FLAG_ARMED) ? 1U : 0U;
        uint64_t period_ticks = (uint64_t)effective_period_s(armed) * (uint64_t)LPOS_RTC32K_HZ;
        g_next_sample_32k += period_ticks;
        if (now >= g_next_sample_32k) {
            g_next_sample_32k = now + period_ticks;
        }
    }

    now_s = (uint32_t)(now >> 15);
    st->ticks_s  = now_s;
    st->ms_ticks = (uint32_t)((now * 1000ULL) >> 15);

    /* Two consecutive TSADC samples averaged to suppress ADC noise; gated/armed
     * reads return 0 on both passes and still resolve to the SENSOR_STALE path. */
    {
        uint32_t raw1 = read_tsadc_raw(st->flags);
        uint32_t raw2 = read_tsadc_raw(st->flags);
        raw = (raw1 + raw2) / 2U;
    }
    rec_flags = st->flags & ~(LPOS_M0_FLAG_SENSOR_STALE | LPOS_M0_FLAG_TEMP_ALERT | LPOS_M0_FLAG_RATE_ALERT);

    if (raw > 362U && raw < 780U) {
        g_ma_buf[g_ma_idx] = raw;
        g_ma_idx = (g_ma_idx + 1U) % SENTINEL_MA_WINDOW;
        if (g_ma_filled < SENTINEL_MA_WINDOW) {
            g_ma_filled++;
        }
        for (i = 0U; i < g_ma_filled; i++) {
            sum += g_ma_buf[i];
        }
        avg_raw = sum / g_ma_filled;
        g_last_raw = avg_raw;
        mc = lpos_tsadc_raw_to_mc(avg_raw);
        g_last_mc = mc;
        st->flags &= ~LPOS_M0_FLAG_SENSOR_STALE;
        g_stale_count = 0U;
        if (g_has_prev_sample) {
            if (mc < g_min_mc) g_min_mc = mc;
            if (mc > g_max_mc) g_max_mc = mc;
        } else {
            g_min_mc = mc;
            g_max_mc = mc;
        }

        /* Fixed-point dT/dt rapid temperature rise check (ONLY on fresh readings!)
         * Cooldown de-bounces the event counter; the flag itself still mirrors the
         * current sample exactly as before. */
        if (g_has_prev_sample && (mc - g_prev_sample_mc) >= SENTINEL_RATE_ALERT_MC) {
            rec_flags |= LPOS_M0_FLAG_RATE_ALERT;
            st->flags |= LPOS_M0_FLAG_RATE_ALERT;
            if (now_s >= g_rate_cooldown_until_s) {
                g_rate_events++;
                g_rate_cooldown_until_s = now_s + SENTINEL_ALERT_COOLDOWN_S;
            }
        } else {
            st->flags &= ~LPOS_M0_FLAG_RATE_ALERT;
        }
        g_prev_sample_mc = mc;
        g_has_prev_sample = 1;

        /* Thermal threshold with hysteresis & cooldown (ONLY on fresh readings!) */
        if (mc >= g_cfg.temp_hi_mc) {
            rec_flags |= LPOS_M0_FLAG_TEMP_ALERT;
            st->flags |= LPOS_M0_FLAG_TEMP_ALERT;
            if (!g_alert_latched ||
                (now_s >= g_last_alert_wake_s && (now_s - g_last_alert_wake_s) >= SENTINEL_ALERT_COOLDOWN_S)) {
                g_alert_latched = 1;
                g_last_alert_wake_s = now_s;
                st->alert_count++;
                wake_ctrl_request_pulse();
            }
        } else if (g_alert_latched && mc <= (g_cfg.temp_hi_mc - SENTINEL_HYST_MC)) {
            g_alert_latched = 0;
            st->flags &= ~LPOS_M0_FLAG_TEMP_ALERT;
        } else if (!g_alert_latched) {
            st->flags &= ~LPOS_M0_FLAG_TEMP_ALERT;
        }
    } else {
        /* Stale/gated TSADC (e.g. PD_VIO BIU idle while ARMED in deep sleep):
         * Retain existing protection latch (g_alert_latched & st->flags TEMP_ALERT),
         * do NOT pollute dT/dt baseline, and do NOT fire a new alert or wake pulse! */
        avg_raw = g_last_raw;
        mc = g_last_mc;
        rec_flags |= LPOS_M0_FLAG_SENSOR_STALE;
        st->flags |= LPOS_M0_FLAG_SENSOR_STALE;
        st->flags &= ~LPOS_M0_FLAG_RATE_ALERT;
        g_stale_count++;
    }

    ring_push(now_s, avg_raw, mc, rec_flags, st);
}

void sensor_engine_inject_alert(struct sentinel_stats *st, int32_t fake_temp_mc)
{
    uint32_t now_s = rtc32k_sec();
    uint32_t rec_flags = LPOS_M0_FLAG_TEMP_ALERT | LPOS_M0_FLAG_SIM_ALERT;
    st->ticks_s  = now_s;
    st->ms_ticks = rtc32k_ms();
    st->flags |= rec_flags;
    st->alert_count++;
    ring_push(now_s, g_last_raw, fake_temp_mc, rec_flags, st);
    wake_ctrl_request_pulse();
}

uint32_t sensor_engine_last_raw(void)
{
    return g_last_raw;
}

int32_t sensor_engine_last_mc(void)
{
    return g_last_mc;
}

uint32_t sensor_engine_ring_count(void)
{
    return g_ring_count;
}

uint32_t sensor_engine_boot_id(void)
{
    return g_boot_id;
}

uint32_t sensor_engine_ring_overwrites(void)
{
    return g_ring_overwrites;
}

uint32_t sensor_engine_batch_begin(uint32_t *count_out)
{
    g_batch_id++;
    if (g_batch_id == 0U) {
        g_batch_id = 1U;
    }
    g_batch_pending_count = g_ring_count;
    if (g_ring_count > 0U) {
        uint32_t last_idx = (g_ring_tail + g_ring_count - 1U) % SENTINEL_RING_CAP;
        g_batch_last_seq  = g_ring[last_idx].sample_seq;
        g_batch_acked     = 0;
    } else {
        g_batch_last_seq  = 0U;
        g_batch_acked     = 1;
    }
    if (count_out) {
        *count_out = g_batch_pending_count;
    }
    return g_batch_id;
}

int sensor_engine_ring_peek(uint32_t idx, struct sentinel_sample *out)
{
    if (!out || idx >= g_ring_count) {
        return 0;
    }
    *out = g_ring[(g_ring_tail + idx) % SENTINEL_RING_CAP];
    return 1;
}

/*
 * Sequence-bounded, idempotent two-phase ACK:
 *   - Rejects unknown, zero, or already-settled batch_id (duplicate ACK -> pops 0).
 *   - Bounds pop count to min(count, g_batch_pending_count).
 *   - Never pops any newer sample whose sample_seq > g_batch_last_seq (safe even on 48/48 full ring!).
 */
uint32_t sensor_engine_batch_ack(uint32_t batch_id, uint32_t count, struct sentinel_stats *st)
{
    uint32_t max_pop;
    uint32_t popped = 0U;

    if (batch_id == 0U || batch_id != g_batch_id || g_batch_acked != 0 || g_batch_pending_count == 0U) {
        return 0U;
    }
    max_pop = (count < g_batch_pending_count) ? count : g_batch_pending_count;
    while (popped < max_pop && g_ring_count > 0U) {
        uint32_t head_seq = g_ring[g_ring_tail].sample_seq;
        if ((int32_t)(head_seq - g_batch_last_seq) > 0) {
            /* New sample inserted after batch_begin -> MUST NOT pop! */
            break;
        }
        g_ring_tail = (g_ring_tail + 1U) % SENTINEL_RING_CAP;
        g_ring_count--;
        popped++;
    }
    g_batch_pending_count = 0U;
    g_batch_acked         = 1;
    update_watermark_flag(st);
    return popped;
}

void sensor_engine_reset(struct sentinel_stats *st)
{
    g_ring_head = 0U;
    g_ring_tail = 0U;
    g_ring_count = 0U;
    g_ring_overwrites = 0U;
    g_batch_pending_count = 0U;
    g_batch_last_seq = 0U;
    g_batch_acked = 1;
    /* Advance boot_id so A7 deduplication starts a fresh sequence epoch after RST */
    g_boot_id++;
    if (g_boot_id == 0U) {
        g_boot_id = 1U;
    }
    g_next_sample_seq = 1U;
    g_alert_latched = 0;
    /* Clear sensor pipeline state so the fresh epoch starts unbiased */
    g_ma_idx = 0U;
    g_ma_filled = 0U;
    g_has_prev_sample = 0;
    g_last_raw = 0U;
    g_last_mc = 0;
    g_prev_sample_mc = 0;
    g_next_sample_32k = 0ULL;
    g_stale_count = 0U;
    g_rate_events = 0U;
    g_min_mc = 0;
    g_max_mc = 0;
    g_rate_cooldown_until_s = 0U;
    st->alert_count     = 0U;
    st->wake_pulses     = 0U;
    st->crc_errors      = 0U;
    st->ring_overwrites = 0U;
    st->flags &= ~(LPOS_M0_FLAG_RING_OVR | LPOS_M0_FLAG_SIM_ALERT |
                   LPOS_M0_FLAG_WAKE_FIRED | LPOS_M0_FLAG_WATERMARK | LPOS_M0_FLAG_RATE_ALERT |
                   LPOS_M0_FLAG_TEMP_ALERT | LPOS_M0_FLAG_SENSOR_STALE);
}

uint32_t sensor_engine_stale_count(void) { return g_stale_count; }
uint32_t sensor_engine_rate_events(void) { return g_rate_events; }
int32_t  sensor_engine_min_mc(void)      { return g_min_mc; }
int32_t  sensor_engine_max_mc(void)      { return g_max_mc; }
