/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Android-style Deferrable Background JobScheduler
 * Coalesces periodic background tasks within [deadline - flex, deadline]
 * and aligns batch bursts onto AUTO_DOZE MAINTENANCE windows to eliminate
 * redundant SoC wakeups.
 */
#ifndef LPOS_JOB_SCHEDULER_H
#define LPOS_JOB_SCHEDULER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LPOS_MAX_JOBS (16U)

enum lpos_job_tick_mode {
    JOB_TICK_NORMAL    = 0, /* Trigger batch when any job reaches hard deadline */
    JOB_TICK_MAINT     = 1, /* AUTO_DOZE maintenance window: run all flex-eligible jobs */
    JOB_TICK_FORCE_DUE = 2, /* Manual flush: run all flex-eligible (or all active) jobs as 1 batch */
};

struct lpos_job {
    int      active;
    char     name[32];
    char     action[32];
    uint32_t interval_s;
    uint32_t flex_s;
    uint64_t next_earliest_ms;
    uint64_t next_deadline_ms;
    uint64_t last_run_ms;
    uint32_t run_count;
    uint32_t coalesced_runs;
};

struct lpos_job_sched {
    struct lpos_job jobs[LPOS_MAX_JOBS];
    uint32_t        total_batches;
    uint32_t        total_job_runs;
    uint32_t        coalesced_saved;
    uint32_t        maint_batches;
    uint32_t        overdue_runs;
    uint32_t        exec_ok;
    uint32_t        exec_fail;
    uint64_t        last_batch_ms;
    char            last_batch_jobs[160];
};

/* Callback returns 0 on success, <0 on execution failure. */
typedef int (*lpos_job_exec_cb)(const struct lpos_job *job, void *user_ctx);

void     job_sched_init(struct lpos_job_sched *js);
int      job_sched_add(struct lpos_job_sched *js, const char *name,
                       uint32_t interval_s, uint32_t flex_s,
                       const char *action, uint64_t now_boot_ms);
int      job_sched_del(struct lpos_job_sched *js, const char *name);
void     job_sched_reset_stats(struct lpos_job_sched *js, uint64_t now_boot_ms);
uint32_t job_sched_active_count(const struct lpos_job_sched *js);

/*
 * Computes signed milliseconds until the earliest hard deadline across active jobs
 * using CLOCK_BOOTTIME (so deadlines advance properly across deep sleep).
 * Returns: 1 if at least one active job exists (*rem_ms_out <= 0 means overdue/due now),
 *          0 if there are NO active jobs (*rem_ms_out = 0).
 */
int      job_sched_next_deadline_ms(const struct lpos_job_sched *js, uint64_t now_boot_ms,
                                    int64_t *rem_ms_out);

/* Convenience wrapper: seconds until next hard deadline (0 = none or due/overdue). */
uint32_t job_sched_next_deadline_s(const struct lpos_job_sched *js, uint64_t now_boot_ms);

/*
 * Evaluates jobs at `now_ms`. If a batch triggers, invokes `cb` for every
 * eligible job in one coalesced wakeup and returns the number of jobs executed.
 */
uint32_t job_sched_tick(struct lpos_job_sched *js, uint64_t now_ms,
                        enum lpos_job_tick_mode mode,
                        lpos_job_exec_cb cb, void *user_ctx,
                        char *ran_summary, size_t summary_cap);

size_t   job_sched_format_list_json(const struct lpos_job_sched *js, uint64_t now_ms,
                                    char *buf, size_t cap);
size_t   job_sched_format_stats_json(const struct lpos_job_sched *js,
                                     char *buf, size_t cap);

/* Pure AUTO_DOZE exponential backoff helper (unit-testable) */
uint32_t lpos_doze_next_backoff_s(uint32_t cur_s, uint32_t min_s, uint32_t max_s);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_JOB_SCHEDULER_H */
