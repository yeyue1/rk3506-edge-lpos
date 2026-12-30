/* SPDX-License-Identifier: MIT */
#ifndef SENTINEL_H
#define SENTINEL_H

#include <stddef.h>
#include <stdint.h>
#include "lpos_proto.h"

#define SENTINEL_RING_CAP          (48U)
#define SENTINEL_RING_WATERMARK    (36U)     /* 75% of 48 slots */
#define SENTINEL_MA_WINDOW         (4U)
#define SENTINEL_DEFAULT_SAMPLE    (3U)      /* Sample every 3 real 32kHz seconds */
#define SENTINEL_DEFAULT_HI_MC     (65000)   /* 65.0 C thermal alert threshold */
#define SENTINEL_HYST_MC           (5000)    /* 5.0 C hysteresis before alert clears */
#define SENTINEL_ALERT_COOLDOWN_S  (10U)     /* Min seconds between repeated alert wakes */
#define SENTINEL_RATE_ALERT_MC     (3000)    /* +3.0 C sudden jump triggers dT/dt alert */
#define SENTINEL_ARMED_STALE_MULT   (2U)     /* Stale-record cadence multiplier while ARMED in deep sleep */
#define SENTINEL_ARMED_STALE_MIN_S  (2U)     /* Min armed stale-record period (seconds) */
#define SENTINEL_ARMED_STALE_MAX_S  (30U)    /* Max armed stale-record period (seconds) */

struct sentinel_sample {
    uint32_t sample_seq;
    uint32_t tick_s;
    uint32_t temp_raw;
    int32_t  temp_mc;
    uint32_t flags;
};

struct sentinel_cfg {
    uint32_t sample_period_s;
    int32_t  temp_hi_mc;
};

struct sentinel_stats {
    volatile uint32_t ms_ticks;
    volatile uint32_t ticks_s;
    volatile uint32_t wake_pulses;
    volatile uint32_t alert_count;
    volatile uint32_t rx_frames;
    volatile uint32_t tx_frames;
    volatile uint32_t crc_errors;
    volatile uint32_t wfi_loops;
    volatile uint32_t timer_irqs;
    volatile uint32_t ring_overwrites;
    volatile uint32_t flags;
};

/* tickless_rtc.c — Always-on 32kHz TIMER3 RTC + Tickless TIMER4 */
void     rtc32k_init(struct sentinel_stats *st);
uint64_t rtc32k_now(void);
uint32_t rtc32k_ms(void);
uint32_t rtc32k_sec(void);
void     rtc32k_delay_ticks(uint32_t ticks);
void     rtc32k_set_interval(uint32_t period_ticks, int force_reset);
int      rtc32k_consume_irq_flag(void);
uint32_t rtc32k_self_test_ok(void);

/* wake_ctrl.c — Real GPIO0_B7 INPUT+PULL_UP hardware IRQ wakeup of A7 */
void     wake_ctrl_init(void);
void     wake_ctrl_arm(uint32_t seconds, struct sentinel_stats *st);
uint32_t wake_ctrl_armed_remaining_s(void);
uint64_t wake_ctrl_deadline_32k(void);
void     wake_ctrl_request_pulse(void);
void     wake_ctrl_service(struct sentinel_stats *st);
void     wake_ctrl_fire_now(struct sentinel_stats *st);
void     wake_ctrl_ack_host_awake(void);

/* sensor_engine.c — TSADC 0xFF65002C + hysteresis + dT/dt + 48-slot ACK ring */
void     sensor_engine_init(void);
void     sensor_engine_set_cfg(uint32_t sample_s, int32_t temp_hi_mc);
void     sensor_engine_get_cfg(struct sentinel_cfg *out);
uint64_t sensor_engine_next_sample_32k(void);
void     sensor_engine_run_due(struct sentinel_stats *st);
void     sensor_engine_inject_alert(struct sentinel_stats *st, int32_t fake_temp_mc);
uint32_t sensor_engine_last_raw(void);
int32_t  sensor_engine_last_mc(void);
uint32_t sensor_engine_ring_count(void);
uint32_t sensor_engine_boot_id(void);
uint32_t sensor_engine_ring_overwrites(void);
uint32_t sensor_engine_armed_period_s(void);
uint32_t sensor_engine_stale_count(void);
uint32_t sensor_engine_rate_events(void);
int32_t  sensor_engine_min_mc(void);
int32_t  sensor_engine_max_mc(void);
uint32_t sensor_engine_batch_begin(uint32_t *count_out);
int      sensor_engine_ring_peek(uint32_t idx, struct sentinel_sample *out);
uint32_t sensor_engine_batch_ack(uint32_t batch_id, uint32_t count, struct sentinel_stats *st);
void     sensor_engine_reset(struct sentinel_stats *st);

/* proto_codec.c */
char    *fmt_str(char *p, const char *s);
char    *fmt_u32(char *p, uint32_t v);
char    *fmt_i32(char *p, int32_t v);
char    *fmt_hex16(char *p, uint16_t v);
uint32_t parse_u32_str(const char *s, const char **endp);
int32_t  parse_i32_str(const char *s, const char **endp);
int      proto_verify_frame(const char *raw, char *body_out, size_t body_cap);
size_t   proto_wrap_frame(char *out, size_t out_cap, const char *body);

#endif /* SENTINEL_H */
