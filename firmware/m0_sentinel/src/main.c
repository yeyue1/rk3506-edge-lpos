/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos v2 — Cortex-M0 32KB On-Chip SRAM Tickless Sentinel Firmware
 *
 * Key upgrades over v1:
 *   1. Always-on 32.768 kHz TIMER3 hardware RTC (ticks accurately across ARMOFF_DDRPD + 24M_OSC_DIS)
 *   2. True Tickless one-shot TIMER4 (TIMER4_IRQn=18) — ZERO 1kHz SysTick polling!
 *   3. Real GPIO0_B7 INPUT+PULL_UP rising-edge hardware wakeup (triggers OP-TEE RKPM_GPIO0_WAKEUP_EN)
 *   4. Two-phase reliable BATCH / ACK ring delivery (samples stay in SRAM until A7 commits WAL + sends ACK)
 *
 * Wire protocol v3 (CRC16-CCITT verified over /dev/ttyRPMSG0):
 *   $PING,<seq>*XXXX               -> $PONG,<seq>,<ticks_s>,<ms>,<temp_mc>,<raw>,<armed>,<wakes>,<ring>,<flags>,<timer_irqs>*XXXX
 *   $CFG,<seq>,<per_s>,<hi_mc>*XXXX-> $OK,<seq>,CFG,<per_s>,<hi_mc>*XXXX
 *   $ARM,<seq>,<sec>*XXXX          -> $OK,<seq>,ARM,<sec>,<ticks_s>*XXXX
 *   $PULSE,<seq>*XXXX              -> $OK,<seq>,PULSE,<wakes>,<ticks_s>*XXXX
 *   $BATCH,<seq>*XXXX              -> 0..N x $REC,<seq>,<bid>,<idx>,<sample_seq>,<tick_s>,<raw>,<temp_mc>,<flags>*XXXX
 *                                     + $END,<seq>,<bid>,<sent_count>,<boot_id>,<ring_overwrites>*XXXX
 *   $ACK,<seq>,<bid>,<cnt>*XXXX    -> $OK,<seq>,ACK,<popped>,<remaining>*XXXX
 *   $STATS,<seq>*XXXX              -> $STATS,<seq>,<wfi>,<rx>,<tx>,<crc_err>,<alerts>,<ring>,<per_s>,<hi_mc>,<timer_irqs>,<boot_id>,<ring_overwrites>*XXXX
 *   $SIMALERT,<seq>,<mc>*XXXX      -> $OK,<seq>,SIMALERT,<alerts>,<wakes>*XXXX
 *   $RST,<seq>*XXXX                -> $OK,<seq>,RST*XXXX
 */
#include "hal_bsp.h"
#include "hal_base.h"
#include "rpmsg_lite.h"
#include "rpmsg_ns.h"
#include "sentinel.h"
#include <string.h>

#define MASTER_ID             ((uint32_t)0)
#define REMOTE_ID             ((uint32_t)3)

extern uint32_t __linux_share_rpmsg_start__[];
#define RPMSG_LINUX_MEM_BASE  ((uint32_t)&__linux_share_rpmsg_start__)

struct m0_rpmsg_ctx {
    struct rpmsg_lite_instance *inst;
    struct rpmsg_lite_endpoint *ept;
    volatile uint32_t master_ept;
    volatile uint32_t rx_pending;
    volatile uint32_t rx_wr;      /* slot the RPMSG callback fills next */
    char rx_buf[2][LPOS_FRAME_MAX_LEN];
};

static struct m0_rpmsg_ctx g_rpc;
static struct sentinel_stats g_st;

static void refresh_clock_stats(void)
{
    uint64_t now = rtc32k_now();
    g_st.ticks_s  = (uint32_t)(now >> 15);
    g_st.ms_ticks = (uint32_t)((now * 1000ULL) >> 15);
}

extern volatile uint32_t g_t4_dbg[8];

/* Publish telemetry snapshot to reserved DDR ONLY while A7 is awake */
static void shmem_publish(uint32_t stage)
{
    volatile struct lpos_m0_shmem *s = (volatile struct lpos_m0_shmem *)LPOS_SHMEM_PHYS_BASE;
    volatile uint32_t *diag = (volatile uint32_t *)(LPOS_SHMEM_PHYS_BASE + 0x50U);
    volatile uint32_t *dbg_ddr = (volatile uint32_t *)(LPOS_SHMEM_PHYS_BASE + 0x60U);
    uint64_t now = (stage >= 3U) ? rtc32k_now() : 0ULL;
    uint32_t i;

    s->magic       = LPOS_SHMEM_MAGIC;
    s->proto_ver   = LPOS_PROTO_VERSION;
    s->boot_stage  = stage;
    s->rpmsg_inst  = (uint32_t)(uintptr_t)g_rpc.inst;
    s->rpmsg_ept   = (uint32_t)(uintptr_t)g_rpc.ept;
    s->ticks_s     = (uint32_t)(now >> 15);
    s->ms_ticks    = (uint32_t)((now * 1000ULL) >> 15);
    s->temp_mc     = (uint32_t)sensor_engine_last_mc();
    s->temp_raw    = sensor_engine_last_raw();
    s->flags       = g_st.flags;
    s->wake_pulses = g_st.wake_pulses;
    s->alert_count = g_st.alert_count;
    s->rx_frames   = g_st.rx_frames;
    s->crc_errors  = g_st.crc_errors;
    s->ring_count  = sensor_engine_ring_count();
    s->wfi_loops   = g_st.wfi_loops;
    s->timer_irqs      = g_st.timer_irqs;
    s->rtc32k_lo       = (uint32_t)now;
    s->boot_id         = sensor_engine_boot_id();
    s->ring_overwrites = sensor_engine_ring_overwrites();

    /* Reserved diagnostic words (0x50..0x5C): appended without touching any
     * existing shmem header offset. 0x50 stale, 0x54 rate events, 0x58/0x5C temp min/max. */
    diag[0] = sensor_engine_stale_count();
    diag[1] = sensor_engine_rate_events();
    diag[2] = (uint32_t)sensor_engine_min_mc();
    diag[3] = (uint32_t)sensor_engine_max_mc();
    g_t4_dbg[6] = rtc32k_self_test_ok();
    for (i = 0U; i < 8U; i++) {
        dbg_ddr[i] = g_t4_dbg[i];
    }
}

static void ns_cb(uint32_t new_ept, const char *name, uint32_t flags, void *user_data)
{
    (void)new_ept;
    (void)name;
    (void)flags;
    (void)user_data;
}

static int32_t ept_cb(void *payload, uint32_t payload_len, uint32_t src, void *priv)
{
    struct m0_rpmsg_ctx *ctx = (struct m0_rpmsg_ctx *)priv;
    uint32_t slot = ctx->rx_wr;
    uint32_t n = (payload_len < (sizeof(ctx->rx_buf[0]) - 1U)) ? payload_len : (sizeof(ctx->rx_buf[0]) - 1U);

    ctx->master_ept = src;
    memcpy(ctx->rx_buf[slot], payload, n);
    ctx->rx_buf[slot][n] = '\0';
    ctx->rx_pending = 1U;
    return RL_RELEASE;
}

static void send_body(const char *body)
{
    char wire[LPOS_FRAME_MAX_LEN];
    size_t len;

    if (!g_rpc.inst || !g_rpc.ept || !g_rpc.master_ept) {
        return;
    }
    len = proto_wrap_frame(wire, sizeof(wire), body);
    if (len > 0U) {
        rpmsg_lite_send(g_rpc.inst, g_rpc.ept, g_rpc.master_ept, wire, (uint32_t)len, RL_BLOCK);
        g_st.tx_frames++;
    }
}

static void send_err(uint32_t seq, const char *code)
{
    char body[96];
    char *p = body;
    p = fmt_str(p, "ERR,");
    p = fmt_u32(p, seq);
    p = fmt_str(p, ",");
    fmt_str(p, code);
    send_body(body);
}

static uint32_t u32_gcd(uint32_t a, uint32_t b)
{
    while (b != 0U) {
        uint32_t t = a % b;
        a = b;
        b = t;
    }
    return (a == 0U) ? 1U : a;
}

static void sync_tickless_interval(int force_reset)
{
    struct sentinel_cfg cfg;
    uint32_t rem_s = wake_ctrl_armed_remaining_s();
    uint32_t interval_s;

    sensor_engine_get_cfg(&cfg);
    interval_s = (cfg.sample_period_s >= 1U) ? cfg.sample_period_s : 1U;
    if (rem_s > 0U) {
        /* While ARMED the stale-record cadence is stretched; choose the coarsest exact
         * hardware auto-reload interval gcd(armed_period, arm_s) so TIMER4 never needs
         * reprogramming during ARMOFF_DDRPD! */
        interval_s = sensor_engine_armed_period_s();
        interval_s = u32_gcd(interval_s, rem_s);
    }
    if (interval_s > 60U) {
        interval_s = 60U;
    }
    rtc32k_set_interval(interval_s * LPOS_RTC32K_HZ, force_reset);
}

static void dispatch_frame(const char *raw)
{
    char body[LPOS_FRAME_MAX_LEN];
    char out[LPOS_FRAME_MAX_LEN];
    char *p;
    const char *c1;
    const char *next;
    uint32_t seq = 0U;
    int rc;
    int phase_reset = 0;

    wake_ctrl_ack_host_awake();
    refresh_clock_stats();

    rc = proto_verify_frame(raw, body, sizeof(body));
    if (rc != 0) {
        g_st.crc_errors++;
        send_err(0U, (rc == -2) ? "CRC" : "FMT");
        return;
    }
    g_st.rx_frames++;

    c1 = strchr(body, ',');
    if (!c1) {
        send_err(0U, "NOSEQ");
        return;
    }
    seq = parse_u32_str(c1 + 1, &next);
    if (*next == ',') {
        next++;
    }

    if (strncmp(body, "PING,", 5) == 0) {
        p = out;
        p = fmt_str(p, "PONG,");
        p = fmt_u32(p, seq);
        p = fmt_str(p, ",");
        p = fmt_u32(p, g_st.ticks_s);
        p = fmt_str(p, ",");
        p = fmt_u32(p, g_st.ms_ticks);
        p = fmt_str(p, ",");
        p = fmt_i32(p, sensor_engine_last_mc());
        p = fmt_str(p, ",");
        p = fmt_u32(p, sensor_engine_last_raw());
        p = fmt_str(p, ",");
        p = fmt_u32(p, wake_ctrl_armed_remaining_s());
        p = fmt_str(p, ",");
        p = fmt_u32(p, g_st.wake_pulses);
        p = fmt_str(p, ",");
        p = fmt_u32(p, sensor_engine_ring_count());
        p = fmt_str(p, ",");
        p = fmt_u32(p, g_st.flags);
        p = fmt_str(p, ",");
        fmt_u32(p, g_st.timer_irqs);
        send_body(out);
    } else if (strncmp(body, "CFG,", 4) == 0) {
        uint32_t per_s = parse_u32_str(next, &next);
        int32_t hi_mc = SENTINEL_DEFAULT_HI_MC;
        struct sentinel_cfg cfg;
        if (*next == ',') {
            hi_mc = parse_i32_str(next + 1, &next);
        }
        sensor_engine_set_cfg(per_s, hi_mc);
        phase_reset = 1;
        sensor_engine_get_cfg(&cfg);
        p = out;
        p = fmt_str(p, "OK,");
        p = fmt_u32(p, seq);
        p = fmt_str(p, ",CFG,");
        p = fmt_u32(p, cfg.sample_period_s);
        p = fmt_str(p, ",");
        fmt_i32(p, cfg.temp_hi_mc);
        send_body(out);
    } else if (strncmp(body, "ARM,", 4) == 0) {
        uint32_t sec = parse_u32_str(next, NULL);
        wake_ctrl_arm(sec, &g_st);
        phase_reset = 1;
        p = out;
        p = fmt_str(p, "OK,");
        p = fmt_u32(p, seq);
        p = fmt_str(p, ",ARM,");
        p = fmt_u32(p, wake_ctrl_armed_remaining_s());
        p = fmt_str(p, ",");
        fmt_u32(p, g_st.ticks_s);
        send_body(out);
    } else if (strncmp(body, "PULSE,", 6) == 0) {
        wake_ctrl_fire_now(&g_st);
        refresh_clock_stats();
        p = out;
        p = fmt_str(p, "OK,");
        p = fmt_u32(p, seq);
        p = fmt_str(p, ",PULSE,");
        p = fmt_u32(p, g_st.wake_pulses);
        p = fmt_str(p, ",");
        fmt_u32(p, g_st.ticks_s);
        send_body(out);
    } else if (strncmp(body, "BATCH,", 6) == 0) {
        struct sentinel_sample rec;
        uint32_t total = 0U;
        uint32_t bid = sensor_engine_batch_begin(&total);
        uint32_t idx;
        for (idx = 0U; idx < total; idx++) {
            if (!sensor_engine_ring_peek(idx, &rec)) {
                break;
            }
            p = out;
            p = fmt_str(p, "REC,");
            p = fmt_u32(p, seq);
            p = fmt_str(p, ",");
            p = fmt_u32(p, bid);
            p = fmt_str(p, ",");
            p = fmt_u32(p, idx);
            p = fmt_str(p, ",");
            p = fmt_u32(p, rec.sample_seq);
            p = fmt_str(p, ",");
            p = fmt_u32(p, rec.tick_s);
            p = fmt_str(p, ",");
            p = fmt_u32(p, rec.temp_raw);
            p = fmt_str(p, ",");
            p = fmt_i32(p, rec.temp_mc);
            p = fmt_str(p, ",");
            fmt_u32(p, rec.flags);
            send_body(out);
        }
        p = out;
        p = fmt_str(p, "END,");
        p = fmt_u32(p, seq);
        p = fmt_str(p, ",");
        p = fmt_u32(p, bid);
        p = fmt_str(p, ",");
        p = fmt_u32(p, idx);
        p = fmt_str(p, ",");
        p = fmt_u32(p, sensor_engine_boot_id());
        p = fmt_str(p, ",");
        fmt_u32(p, sensor_engine_ring_overwrites());
        send_body(out);
    } else if (strncmp(body, "ACK,", 4) == 0) {
        uint32_t bid = parse_u32_str(next, &next);
        uint32_t cnt = 0U;
        uint32_t popped;
        if (*next == ',') {
            cnt = parse_u32_str(next + 1, NULL);
        }
        popped = sensor_engine_batch_ack(bid, cnt, &g_st);
        p = out;
        p = fmt_str(p, "OK,");
        p = fmt_u32(p, seq);
        p = fmt_str(p, ",ACK,");
        p = fmt_u32(p, popped);
        p = fmt_str(p, ",");
        fmt_u32(p, sensor_engine_ring_count());
        send_body(out);
    } else if (strncmp(body, "STATS,", 6) == 0) {
        struct sentinel_cfg cfg;
        sensor_engine_get_cfg(&cfg);
        p = out;
        p = fmt_str(p, "STATS,");
        p = fmt_u32(p, seq);
        p = fmt_str(p, ",");
        p = fmt_u32(p, g_st.wfi_loops);
        p = fmt_str(p, ",");
        p = fmt_u32(p, g_st.rx_frames);
        p = fmt_str(p, ",");
        p = fmt_u32(p, g_st.tx_frames);
        p = fmt_str(p, ",");
        p = fmt_u32(p, g_st.crc_errors);
        p = fmt_str(p, ",");
        p = fmt_u32(p, g_st.alert_count);
        p = fmt_str(p, ",");
        p = fmt_u32(p, sensor_engine_ring_count());
        p = fmt_str(p, ",");
        p = fmt_u32(p, cfg.sample_period_s);
        p = fmt_str(p, ",");
        p = fmt_i32(p, cfg.temp_hi_mc);
        p = fmt_str(p, ",");
        p = fmt_u32(p, g_st.timer_irqs);
        p = fmt_str(p, ",");
        p = fmt_u32(p, sensor_engine_boot_id());
        p = fmt_str(p, ",");
        fmt_u32(p, sensor_engine_ring_overwrites());
        send_body(out);
    } else if (strncmp(body, "SIMALERT,", 9) == 0) {
        int32_t fake_mc = parse_i32_str(next, NULL);
        if (fake_mc < 20000) fake_mc = 82500;
        sensor_engine_inject_alert(&g_st, fake_mc);
        wake_ctrl_service(&g_st);
        p = out;
        p = fmt_str(p, "OK,");
        p = fmt_u32(p, seq);
        p = fmt_str(p, ",SIMALERT,");
        p = fmt_u32(p, g_st.alert_count);
        p = fmt_str(p, ",");
        fmt_u32(p, g_st.wake_pulses);
        send_body(out);
    } else if (strncmp(body, "RST,", 4) == 0) {
        sensor_engine_reset(&g_st);
        wake_ctrl_arm(0U, &g_st);
        phase_reset = 1;
        p = out;
        p = fmt_str(p, "OK,");
        p = fmt_u32(p, seq);
        fmt_str(p, ",RST");
        send_body(out);
    } else {
        send_err(seq, "UNKNOWN");
    }

    /* Sync Tickless TIMER4 interval; align phase to t=0 on ARM/CFG/RST */
    sync_tickless_interval(phase_reset);
    shmem_publish(7U);
}

int main(void)
{
    void *ns_data = NULL;

    shmem_publish(1U);

    HAL_Init();
    BSP_Init();
    HAL_INTMUX_Init();
    shmem_publish(2U);

    rtc32k_init(&g_st);
    wake_ctrl_init();
    sensor_engine_init();
    shmem_publish(3U);

    g_rpc.inst = rpmsg_lite_remote_init((void *)RPMSG_LINUX_MEM_BASE,
                                        RL_PLATFORM_SET_LINK_ID(MASTER_ID, REMOTE_ID),
                                        RL_NO_FLAGS);
    shmem_publish(4U);

    if (g_rpc.inst) {
        rpmsg_lite_wait_for_link_up(g_rpc.inst);
        shmem_publish(5U);
        rpmsg_ns_bind(g_rpc.inst, ns_cb, &ns_data);
        g_rpc.ept = rpmsg_lite_create_ept(g_rpc.inst, LPOS_RPMSG_EPT_ADDR, ept_cb, &g_rpc);
        if (g_rpc.ept) {
            rpmsg_ns_announce(g_rpc.inst, g_rpc.ept, LPOS_RPMSG_EPT_NAME, RL_NS_CREATE);
            shmem_publish(6U);
        }
    }

    sync_tickless_interval(1);
    shmem_publish(7U);

    /* 100% Tickless SRAM-resident event loop (zero DDR access, zero 1kHz SysTick,
     * zero TIMER4 reprogramming during ARMOFF_DDRPD!). Only run sensor/wake services
     * when a timer tick or pending RX frame requires it; otherwise WFI directly. */
    while (1) {
        int timer_tick = rtc32k_consume_irq_flag();

        if (timer_tick || g_rpc.rx_pending) {
            wake_ctrl_service(&g_st);
            sensor_engine_run_due(&g_st);
            wake_ctrl_service(&g_st);
        }

        if (g_rpc.rx_pending) {
            /* Hand the callback-owned slot to the dispatcher; the other slot stays free
             * for a frame that arrives while this frame is still being parsed. */
            uint32_t disp = g_rpc.rx_wr;
            g_rpc.rx_wr ^= 1U;
            g_rpc.rx_pending = 0U;
            dispatch_frame(g_rpc.rx_buf[disp]);
        }

        g_st.wfi_loops++;
        __asm volatile ("wfi");
    }
}

int entry(void)
{
    return main();
}
