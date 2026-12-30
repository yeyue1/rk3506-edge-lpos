/* SPDX-License-Identifier: MIT */
#ifndef LPOS_HAL_H
#define LPOS_HAL_H

#include <stddef.h>
#include <stdint.h>
#include "lpos_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LPOS_SARADC_CHANNELS  (8U)
#define LPOS_MAX_WAKEUP_SRCS  (16U)
#define LPOS_MAX_IRQ_LINES    (32U)
#define LPOS_MAX_CPUS         (3U)
#define LPOS_MAX_EM_STATES    (12U)
#define LPOS_MAX_THERMAL_ZONES (8U)
#define LPOS_MAX_CPUFREQ_OPS   (16U)

struct lpos_cpu_pelt {
    uint32_t util_avg;       /* 0..1024 real kernel cfs_rq util_avg */
    uint32_t runnable_avg;   /* real kernel cfs_rq runnable_avg */
    uint32_t load_avg;       /* real kernel cfs_rq load_avg */
    uint32_t util_est;       /* real kernel util_est_enqueued */
    uint32_t nr_running;     /* CFS runnable task count on this CPU */
    uint64_t run_time_ns;    /* /proc/schedstat cumulative run time */
    uint64_t wait_time_ns;   /* /proc/schedstat cumulative runqueue delay */
    uint64_t timeslices;     /* /proc/schedstat cumulative timeslices */
    uint32_t avg_wait_us;    /* delta runqueue wait latency (us/slice) */
};

struct lpos_em_state {
    uint32_t freq_khz;
    uint32_t power_mw;       /* kernel Energy Model power (mW) */
    uint32_t cost;           /* kernel Energy Model cost */
    uint64_t residency_10ms; /* cpufreq stats/time_in_state (10ms ticks) */
};

struct lpos_sched_snapshot {
    int                  sched_debug_ok;
    int                  energy_model_ok;
    int                  uclamp_ok;
    uint32_t             uclamp_min_sys;
    uint32_t             uclamp_max_sys;
    struct lpos_cpu_pelt cpu[LPOS_MAX_CPUS];
    uint32_t             em_count;
    struct lpos_em_state em[LPOS_MAX_EM_STATES];
};

struct lpos_sys_snapshot {
    uint64_t boot_ms;
    uint64_t mono_ms;
    uint32_t cpu_freq_khz;
    uint32_t cpu_min_khz;
    uint32_t cpu_max_khz;
    char     governor[32];
    uint32_t cpu_online_mask;
    uint32_t cpu_online_cnt;
    uint32_t cpu_util_x10;     /* 0..1000 => 0.0%..100.0% */
    uint32_t vdd_arm_uv;
    int32_t  temp_mc;
    int      temp_valid;
    uint16_t saradc_raw[LPOS_SARADC_CHANNELS];
    uint16_t saradc_mv[LPOS_SARADC_CHANNELS];
    double   saradc_scale_mv;
    uint32_t irq_total;
    uint32_t irq_rate;
    uint32_t clk_enabled;
    uint32_t power_mw_est;
    uint32_t suspend_success;
    uint32_t suspend_fail;
    uint32_t mem_total_kb;
    uint32_t mem_avail_kb;
};

struct lpos_wakeup_src {
    char     name[48];
    uint64_t active_count;
    uint64_t event_count;
    uint64_t wakeup_count;
    uint64_t active_since_ms;
    uint64_t total_time_ms;
    uint64_t max_time_ms;
};

struct lpos_irq_line {
    char     irq_id[16];
    char     name[48];
    uint64_t total;
};

/* v3.3 read-only thermal zone probe (/sys/class/thermal/thermal_zone*) */
struct lpos_thermal_zone {
    int      id;
    int32_t  temp_mc;    /* millidegrees Celsius, valid only when valid == 1 */
    int      valid;
    char     type[32];
};

/* v3.3 cpufreq OPP residency (/sys/devices/system/cpu/cpufreq/policy0/stats/time_in_state) */
struct lpos_cpufreq_op {
    uint32_t freq_khz;
    uint64_t residency_10ms;
};

/* v3.3 aggregate /proc/stat CPU counters (jiffies) */
struct lpos_proc_stat {
    uint64_t user;
    uint64_t nice;
    uint64_t system;
    uint64_t idle;
    uint64_t iowait;
    uint64_t irq;
    uint64_t softirq;
    uint64_t steal;
    uint64_t total;      /* sum of all jiffies fields */
    uint64_t idle_all;   /* idle + iowait */
};

struct lpos_m0_client {
    int      fd;
    char     dev_path[128];
    uint32_t seq;
    uint32_t tx_ok;
    uint32_t rx_ok;
    uint32_t crc_fail;
    uint32_t timeouts;
    /* v3.4: block-read residual line buffer (cross-read frame retention) */
    uint8_t  rx_buf[256];
    size_t   rx_len;
    size_t   rx_pos;
};

struct lpos_m0_ping_resp {
    uint32_t ticks_s;
    uint32_t ms_ticks;
    int32_t  temp_mc;
    uint32_t temp_raw;
    uint32_t armed_s;
    uint32_t wake_pulses;
    uint32_t ring_count;
    uint32_t flags;
    uint32_t timer_irqs;
    uint32_t rtt_us;
};

struct lpos_m0_stats_resp {
    uint32_t wfi_loops;
    uint32_t rx_frames;
    uint32_t tx_frames;
    uint32_t crc_errors;
    uint32_t alert_count;
    uint32_t ring_count;
    uint32_t sample_period_s;
    int32_t  temp_hi_mc;
    uint32_t timer_irqs;
    uint32_t boot_id;
    uint32_t ring_overwrites;
};

struct lpos_m0_sample {
    uint32_t sample_seq;
    uint32_t tick_s;
    uint32_t temp_raw;
    int32_t  temp_mc;
    uint32_t flags;
};

struct lpos_m0_batch_meta {
    uint32_t batch_id;
    uint32_t boot_id;
    uint32_t ring_overwrites;
    uint32_t declared_count;
};

struct lpos_m0_batch_parser {
    uint32_t expected_req_seq;
    uint32_t seen_bid;
    uint32_t prev_sample_seq;
    size_t   count;
    int      done;
    struct lpos_m0_batch_meta meta;
};

/* System HAL (hal_sys.c) */
void lpos_hal_sys_init(void);
void lpos_hal_set_power_model(uint32_t base_mw, uint32_t core_mw);
void lpos_hal_get_power_model(uint32_t *base_mw, uint32_t *core_mw);
int  lpos_hal_read_snapshot(struct lpos_sys_snapshot *out);
int  lpos_hal_set_governor(const char *gov);
int  lpos_hal_set_freq_bounds(uint32_t min_khz, uint32_t max_khz);
int  lpos_hal_set_cpu_online(int cpu_id, int online);
int  lpos_hal_kernel_wakelock_acquire(const char *name);
int  lpos_hal_kernel_wakelock_release(const char *name);
int  lpos_hal_read_wakeup_sources(struct lpos_wakeup_src *arr, size_t cap, size_t *out_n);
int  lpos_hal_read_irq_lines(struct lpos_irq_line *arr, size_t cap, size_t *out_n);
/* v3.4: shared /proc/interrupts parse cache. Reuses the last parse when it is no
 * older than `max_age_ms` (0 = always reparse). Snapshot and line probe share one
 * parse per cycle; returns -errno when /proc/interrupts is unreadable. */
int  lpos_hal_read_irq_lines_cached(struct lpos_irq_line *arr, size_t cap,
                                    size_t *out_n, uint32_t max_age_ms);
int  lpos_hal_read_suspend_stats(uint32_t *success, uint32_t *fail);

/* v3.3 extra read-only probes. When the backing file is absent or unreadable the
 * call returns a negative errno and leaves *valid / outputs zeroed/cleared. */
int  lpos_hal_read_thermal_zones(struct lpos_thermal_zone *arr, size_t cap, size_t *out_n);
int  lpos_hal_read_cpufreq_residency(struct lpos_cpufreq_op *arr, size_t cap, size_t *out_n);
int  lpos_hal_read_proc_stat(struct lpos_proc_stat *out, uint64_t *intr_total,
                             uint64_t *ctxt, uint64_t *btime);
int  lpos_hal_read_rtc(uint64_t *unix_ms, int *valid);
int  lpos_hal_enter_mem_suspend(void);
int  lpos_hal_ftrace_ctrl(int enable, char *out_info, size_t cap);
int  lpos_hal_led_init(void);
int  lpos_hal_led_set(int on);

/* Scheduler / PELT / Energy Model HAL (hal_sched.c) */
int  lpos_hal_read_sched_snapshot(struct lpos_sched_snapshot *out);

/* M0 CRC16 Frame Codec & Strict Batch Stream Parser (hal_m0.c — unit-testable without hardware) */
int  lpos_m0_frame_encode(const char *body, char *out, size_t cap);
int  lpos_m0_frame_decode(const char *raw, char *body_out, size_t cap);
void lpos_m0_batch_parser_init(struct lpos_m0_batch_parser *p, uint32_t req_seq);
int  lpos_m0_batch_parser_feed(struct lpos_m0_batch_parser *p,
                               const char *body,
                               struct lpos_m0_sample *out, size_t cap);

/* M0 RPMsg & Shared-Memory HAL (hal_m0.c) */
int  lpos_m0_open(struct lpos_m0_client *cli, const char *dev_path);
void lpos_m0_close(struct lpos_m0_client *cli);
int  lpos_m0_ping(struct lpos_m0_client *cli, struct lpos_m0_ping_resp *out);
int  lpos_m0_cfg(struct lpos_m0_client *cli, uint32_t sample_s, int32_t temp_hi_mc,
                 uint32_t *out_s, int32_t *out_mc);
int  lpos_m0_arm(struct lpos_m0_client *cli, uint32_t sec,
                 uint32_t *out_armed, uint32_t *out_ticks);
int  lpos_m0_pulse(struct lpos_m0_client *cli,
                   uint32_t *out_wakes, uint32_t *out_ticks);
int  lpos_m0_batch(struct lpos_m0_client *cli,
                   struct lpos_m0_sample *out, size_t cap,
                   size_t *out_n, struct lpos_m0_batch_meta *meta_out);
int  lpos_m0_ack(struct lpos_m0_client *cli, uint32_t batch_id, uint32_t count,
                 uint32_t *out_popped, uint32_t *out_remaining);
int  lpos_m0_stats(struct lpos_m0_client *cli, struct lpos_m0_stats_resp *out);
int  lpos_m0_simalert(struct lpos_m0_client *cli, int32_t fake_mc,
                      uint32_t *out_alerts, uint32_t *out_wakes);
int  lpos_m0_rst(struct lpos_m0_client *cli);
int  lpos_m0_read_shmem(struct lpos_m0_shmem *out);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_HAL_H */
