/* SPDX-License-Identifier: MIT */
#include "powerd_internal.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

static void handle_audit(const struct lpos_powerd_ctx *ctx, char *resp, size_t cap)
{
    struct lpos_wakeup_src srcs[LPOS_MAX_WAKEUP_SRCS];
    size_t n = 0U;
    size_t i;
    size_t off = 0U;
    char wl_json[1024];

    (void)lpos_hal_read_wakeup_sources(srcs, LPOS_MAX_WAKEUP_SRCS, &n);
    wakelock_format_json_array(ctx, wl_json, sizeof(wl_json));

    off += (size_t)snprintf(resp + off, (off < cap) ? (cap - off) : 0U,
                            "{\"ok\":true,\"user_wakelocks\":%s,\"kernel_wakeup_sources\":[",
                            wl_json);
    for (i = 0U; i < n; i++) {
        char esc[96];
        lpos_json_escape(srcs[i].name, esc, sizeof(esc));
        off += (size_t)snprintf(resp + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"name\":\"%s\",\"active_count\":%llu,\"event_count\":%llu,"
            "\"wakeup_count\":%llu,\"active_since_ms\":%llu,\"total_time_ms\":%llu,\"max_time_ms\":%llu}",
            (i == 0U) ? "" : ",",
            esc,
            (unsigned long long)srcs[i].active_count,
            (unsigned long long)srcs[i].event_count,
            (unsigned long long)srcs[i].wakeup_count,
            (unsigned long long)srcs[i].active_since_ms,
            (unsigned long long)srcs[i].total_time_ms,
            (unsigned long long)srcs[i].max_time_ms);
    }
    snprintf(resp + off, (off < cap) ? (cap - off) : 0U, "]}\n");
}

static void handle_m0_cmd(struct lpos_powerd_ctx *ctx, const char *sub,
                          char *resp, size_t cap)
{
    if (strcmp(sub, "PING") == 0) {
        int rc = m0_bridge_refresh(ctx);
        if (rc != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"M0_PING_FAIL\",\"rc\":%d}\n", rc);
            return;
        }
        snprintf(resp, cap,
                 "{\"ok\":true,\"ticks_s\":%u,\"ms_ticks\":%u,\"temp_mc\":%d,"
                 "\"temp_raw\":%u,\"armed_s\":%u,\"wake_pulses\":%u,"
                 "\"ring_count\":%u,\"flags\":%u,\"timer_irqs\":%u,\"rtt_us\":%u}\n",
                 (unsigned int)ctx->m0_last_ping.ticks_s,
                 (unsigned int)ctx->m0_last_ping.ms_ticks,
                 (int)ctx->m0_last_ping.temp_mc,
                 (unsigned int)ctx->m0_last_ping.temp_raw,
                 (unsigned int)ctx->m0_last_ping.armed_s,
                 (unsigned int)ctx->m0_last_ping.wake_pulses,
                 (unsigned int)ctx->m0_last_ping.ring_count,
                 (unsigned int)ctx->m0_last_ping.flags,
                 (unsigned int)ctx->m0_last_ping.timer_irqs,
                 (unsigned int)ctx->m0_last_ping.rtt_us);
    } else if (strncmp(sub, "CFG ", 4) == 0) {
        unsigned int per_s = 5U;
        int hi_mc = 65000;
        uint32_t out_s = 0U;
        int32_t out_mc = 0;
        int rc;
        if (sscanf(sub + 4, "%u %d", &per_s, &hi_mc) < 1) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
            return;
        }
        rc = lpos_m0_cfg(&ctx->m0, per_s, hi_mc, &out_s, &out_mc);
        if (rc != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"M0_CFG_FAIL\",\"rc\":%d}\n", rc);
            return;
        }
        ctx->cfg.m0_sample_period_s = out_s;
        ctx->cfg.m0_temp_hi_mc      = out_mc;
        (void)m0_bridge_sync_stats(ctx);
        snprintf(resp, cap, "{\"ok\":true,\"sample_period_s\":%u,\"temp_hi_mc\":%d}\n",
                 (unsigned int)out_s, (int)out_mc);
    } else if (strncmp(sub, "ARM ", 4) == 0) {
        unsigned int sec = (unsigned int)strtoul(sub + 4, NULL, 10);
        uint32_t armed = 0U, ticks = 0U;
        int rc = lpos_m0_arm(&ctx->m0, sec, &armed, &ticks);
        if (rc != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"M0_ARM_FAIL\",\"rc\":%d}\n", rc);
            return;
        }
        snprintf(resp, cap, "{\"ok\":true,\"armed_s\":%u,\"ticks_s\":%u}\n",
                 (unsigned int)armed, (unsigned int)ticks);
    } else if (strcmp(sub, "PULSE") == 0) {
        uint32_t wakes = 0U, ticks = 0U;
        int rc = lpos_m0_pulse(&ctx->m0, &wakes, &ticks);
        if (rc != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"M0_PULSE_FAIL\",\"rc\":%d}\n", rc);
            return;
        }
        ctx->m0_last_ping.wake_pulses = wakes;
        powerd_log_event(ctx, 303U, "M0_PULSE", "manual GPIO0_B7 wake pulse fired");
        snprintf(resp, cap, "{\"ok\":true,\"wake_pulses\":%u,\"ticks_s\":%u}\n",
                 (unsigned int)wakes, (unsigned int)ticks);
    } else if (strcmp(sub, "BATCH") == 0) {
        uint32_t drained = 0U;
        int rc = m0_bridge_drain_batch(ctx, &drained);
        if (rc != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"M0_BATCH_FAIL\",\"rc\":%d}\n", rc);
            return;
        }
        (void)m0_bridge_refresh(ctx);
        snprintf(resp, cap, "{\"ok\":true,\"drained\":%u,\"total_drained\":%u}\n",
                 (unsigned int)drained, (unsigned int)ctx->m0_total_drained);
    } else if (strcmp(sub, "STATS") == 0) {
        int rc = m0_bridge_sync_stats(ctx);
        if (rc != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"M0_STATS_FAIL\",\"rc\":%d}\n", rc);
            return;
        }
        snprintf(resp, cap,
                 "{\"ok\":true,\"wfi_loops\":%u,\"rx_frames\":%u,\"tx_frames\":%u,"
                 "\"crc_errors\":%u,\"alert_count\":%u,\"ring_count\":%u,"
                 "\"sample_period_s\":%u,\"temp_hi_mc\":%d,\"timer_irqs\":%u,"
                 "\"boot_id\":%u,\"ring_overwrites\":%u}\n",
                 (unsigned int)ctx->m0_last_stats.wfi_loops,
                 (unsigned int)ctx->m0_last_stats.rx_frames,
                 (unsigned int)ctx->m0_last_stats.tx_frames,
                 (unsigned int)ctx->m0_last_stats.crc_errors,
                 (unsigned int)ctx->m0_last_stats.alert_count,
                 (unsigned int)ctx->m0_last_stats.ring_count,
                 (unsigned int)ctx->m0_last_stats.sample_period_s,
                 (int)ctx->m0_last_stats.temp_hi_mc,
                 (unsigned int)ctx->m0_last_stats.timer_irqs,
                 (unsigned int)ctx->m0_last_stats.boot_id,
                 (unsigned int)ctx->m0_last_stats.ring_overwrites);
    } else if (strncmp(sub, "SIMALERT", 8) == 0) {
        int32_t fake_mc = 83500;
        uint32_t alerts = 0U, wakes = 0U;
        int rc;
        if (sub[8] == ' ') {
            fake_mc = (int32_t)strtol(sub + 9, NULL, 10);
        }
        rc = lpos_m0_simalert(&ctx->m0, fake_mc, &alerts, &wakes);
        if (rc != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"M0_SIMALERT_FAIL\",\"rc\":%d}\n", rc);
            return;
        }
        (void)m0_bridge_refresh(ctx);
        (void)m0_bridge_sync_stats(ctx);
        powerd_log_event(ctx, 304U, "M0_SIMALERT", "fault-injected M0 over-temp alert + GPIO pulse");
        snprintf(resp, cap, "{\"ok\":true,\"fake_mc\":%d,\"alert_count\":%u,\"wake_pulses\":%u}\n",
                 (int)fake_mc, (unsigned int)alerts, (unsigned int)wakes);
    } else if (strcmp(sub, "RST") == 0) {
        int rc = lpos_m0_rst(&ctx->m0);
        if (rc != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"M0_RST_FAIL\",\"rc\":%d}\n", rc);
            return;
        }
        (void)m0_bridge_refresh(ctx);
        (void)m0_bridge_sync_stats(ctx);
        snprintf(resp, cap, "{\"ok\":true,\"action\":\"RST\"}\n");
    } else if (strcmp(sub, "SHMEM") == 0) {
        struct lpos_m0_shmem sh;
        int rc = lpos_m0_read_shmem(&sh);
        if (rc != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"SHMEM_UNAVAILABLE\",\"rc\":%d}\n", rc);
            return;
        }
        snprintf(resp, cap,
                 "{\"ok\":true,\"magic\":\"0x%08X\",\"proto_ver\":%u,\"boot_stage\":%u,"
                 "\"ticks_s\":%u,\"temp_mc\":%d,\"flags\":%u,\"alert_count\":%u,\"wfi_loops\":%u}\n",
                 (unsigned int)sh.magic, (unsigned int)sh.proto_ver, (unsigned int)sh.boot_stage,
                 (unsigned int)sh.ticks_s, (int)(int32_t)sh.temp_mc, (unsigned int)sh.flags,
                 (unsigned int)sh.alert_count, (unsigned int)sh.wfi_loops);
    } else {
        snprintf(resp, cap, "{\"ok\":false,\"error\":\"UNKNOWN_M0_CMD\"}\n");
    }
}

static void handle_client_cmd(struct lpos_powerd_ctx *ctx, const char *cmd,
                              char *resp, size_t cap)
{
    if (strcmp(cmd, "PING") == 0) {
        snprintf(resp, cap, "PONG\n");
    } else if (strcmp(cmd, "STATUS_JSON") == 0) {
        powerd_format_status_json(ctx, resp, cap);
    } else if (strncmp(cmd, "PROFILE ", 8) == 0) {
        enum lpos_profile pr;
        if (ctx->bench_active) {
            snprintf(resp, cap,
                     "{\"ok\":false,\"error\":\"BENCH_ACTIVE\",\"bench_mode\":\"%s\","
                     "\"hint\":\"压测引擎运行中，请等待结束或停止压测后再切换功耗档位\"}\n",
                     ctx->bench_mode);
            return;
        }
        if (powerd_parse_profile(cmd + 8, &pr) != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"INVALID_PROFILE\"}\n");
            return;
        }
        powerd_set_profile(ctx, pr);
        snprintf(resp, cap, "{\"ok\":true,\"profile\":\"%s\",\"state\":\"%s\",\"custom_gov\":\"\"}\n",
                 powerd_profile_name(ctx->profile), powerd_state_name(ctx->state));
    } else if (strncmp(cmd, "GOV ", 4) == 0) {
        (void)powerd_set_custom_gov(ctx, cmd + 4, resp, cap);
    } else if (strncmp(cmd, "BENCH ", 6) == 0) {
        const char *sub = cmd + 6;
        if (strncmp(sub, "BEGIN ", 6) == 0) {
            char mode[24] = "bench";
            unsigned int tmo = 120000U;
            int pid = 0;
            (void)sscanf(sub + 6, "%23s %u %d", mode, &tmo, &pid);
            (void)powerd_bench_begin(ctx, mode, (uint32_t)tmo, pid, resp, cap);
        } else if (strncmp(sub, "CHECK ", 6) == 0) {
            unsigned int lid = (unsigned int)strtoul(sub + 6, NULL, 10);
            (void)powerd_bench_check(ctx, (uint32_t)lid, resp, cap);
        } else if (strncmp(sub, "END", 3) == 0) {
            unsigned int lid = 0U;
            if (sub[3] == ' ') {
                lid = (unsigned int)strtoul(sub + 4, NULL, 10);
            }
            (void)powerd_bench_end(ctx, (uint32_t)lid, resp, cap);
        } else {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"UNKNOWN_BENCH_CMD\"}\n");
        }
    } else if (strncmp(cmd, "WAKELOCK ACQUIRE ", 17) == 0) {
        char name[48] = "";
        unsigned int tmo = 0U;
        if (sscanf(cmd + 17, "%47s %u", name, &tmo) < 1) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
            return;
        }
        if (wakelock_acquire(ctx, name, tmo) != 0) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"ACQUIRE_FAILED\"}\n");
            return;
        }
        snprintf(resp, cap, "{\"ok\":true,\"action\":\"ACQUIRE\",\"name\":\"%s\",\"timeout_ms\":%u}\n",
                 name, tmo);
    } else if (strncmp(cmd, "WAKELOCK RELEASE ", 17) == 0) {
        char name[48] = "";
        if (sscanf(cmd + 17, "%47s", name) != 1) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
            return;
        }
        (void)wakelock_release(ctx, name);
        snprintf(resp, cap, "{\"ok\":true,\"action\":\"RELEASE\",\"name\":\"%s\"}\n", name);
    } else if (strcmp(cmd, "WAKELOCK LIST") == 0) {
        char arr[1024];
        wakelock_format_json_array(ctx, arr, sizeof(arr));
        snprintf(resp, cap, "{\"ok\":true,\"wakelocks\":%s}\n", arr);
    } else if (strcmp(cmd, "AUDIT") == 0) {
        handle_audit(ctx, resp, cap);
    } else if (strncmp(cmd, "POWERCAP ", 9) == 0) {
        const char *sub = cmd + 9;
        if (strcmp(sub, "GET") == 0) {
            snprintf(resp, cap, "{\"ok\":true,\"power_cap_max_khz\":%u}\n",
                     (unsigned int)ctx->power_cap_max_khz);
        } else if (strncmp(sub, "SET ", 4) == 0) {
            unsigned int khz = 0U;
            if (sscanf(sub + 4, "%u", &khz) != 1) {
                snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
                return;
            }
            ctx->power_cap_max_khz = khz;
            powerd_apply_hw_policy(ctx);
            powerd_log_event(ctx, 418U, "POWERCAP", sub + 4);
            snprintf(resp, cap,
                     "{\"ok\":true,\"power_cap_max_khz\":%u}\n",
                     (unsigned int)ctx->power_cap_max_khz);
        } else {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
        }
    } else if (strcmp(cmd, "WAKEUP STATS") == 0) {
        char wakeup_json[256];
        (void)idle_poll_format_json(&ctx->poll, wakeup_json, sizeof(wakeup_json));
        snprintf(resp, cap,
                 "{\"ok\":true,\"poll_period_ms\":%u,\"wakeup\":%s}\n",
                 (unsigned int)ctx->current_tick_ms, wakeup_json);
    } else if (strncmp(cmd, "SLEEP", 5) == 0) {
        uint32_t sec = 0U;
        int allow_no_m0 = 0;
        if (cmd[5] == ' ') {
            char flag[24] = "";
            int m = sscanf(cmd + 6, "%u %23s", &sec, flag);
            if (m >= 2 && (strcasecmp(flag, "FORCE_EXT") == 0 || strcasecmp(flag, "EXT") == 0)) {
                allow_no_m0 = 1;
            } else if (m == 0 && (strcasecmp(cmd + 6, "FORCE_EXT") == 0 || strcasecmp(cmd + 6, "EXT") == 0)) {
                allow_no_m0 = 1;
            }
        }
        (void)powerd_execute_deep_sleep(ctx, sec, allow_no_m0, resp, cap);
    } else if (strncmp(cmd, "M0 ", 3) == 0) {
        handle_m0_cmd(ctx, cmd + 3, resp, cap);
    } else if (strncmp(cmd, "FAULT ", 6) == 0) {
        const char *sub = cmd + 6;
        if (strncmp(sub, "LEAK", 4) == 0) {
            const char *nm = (sub[4] == ' ' && sub[5] != '\0') ? (sub + 5) : "lpos_fault_leak";
            (void)wakelock_acquire(ctx, nm, 0U);
            snprintf(resp, cap,
                     "{\"ok\":true,\"fault\":\"LEAK\",\"wakelock\":\"%s\",\"reclaim_in_ms\":%u}\n",
                     nm, (unsigned int)ctx->cfg.wakelock_leak_ms);
        } else if (strncmp(sub, "THERMAL", 7) == 0) {
            int32_t mc = 78000;
            if (sub[7] == ' ') {
                mc = (int32_t)strtol(sub + 8, NULL, 10);
            }
            ctx->sim_temp_mc = mc;
            powerd_state_tick(ctx);
            snprintf(resp, cap,
                     "{\"ok\":true,\"fault\":\"THERMAL\",\"sim_temp_mc\":%d,\"state\":\"%s\"}\n",
                     (int)ctx->sim_temp_mc, powerd_state_name(ctx->state));
        } else if (strncmp(sub, "M0ALERT", 7) == 0) {
            int32_t mc = (sub[7] == ' ') ? (int32_t)strtol(sub + 8, NULL, 10) : 83500;
            char m0c[48];
            snprintf(m0c, sizeof(m0c), "SIMALERT %d", (int)mc);
            handle_m0_cmd(ctx, m0c, resp, cap);
        } else if (strcmp(sub, "CLEAR") == 0) {
            ctx->sim_temp_mc = 0;
            (void)wakelock_release(ctx, "lpos_fault_leak");
            powerd_state_tick(ctx);
            snprintf(resp, cap,
                     "{\"ok\":true,\"fault\":\"CLEARED\",\"state\":\"%s\"}\n",
                     powerd_state_name(ctx->state));
        } else {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"UNKNOWN_FAULT\"}\n");
        }
    } else if (strcmp(cmd, "FTRACE START") == 0) {
        char info[64];
        int rc = lpos_hal_ftrace_ctrl(1, info, sizeof(info));
        snprintf(resp, cap, "{\"ok\":%s,\"status\":\"%s\"}\n",
                 (rc == 0) ? "true" : "false", info);
    } else if (strcmp(cmd, "FTRACE STOP") == 0) {
        char info[64];
        int rc = lpos_hal_ftrace_ctrl(0, info, sizeof(info));
        snprintf(resp, cap, "{\"ok\":%s,\"trace_path\":\"%s\"}\n",
                 (rc == 0) ? "true" : "false", info);
    } else if (strcmp(cmd, "DOZE STATUS") == 0) {
        powerd_format_doze_json(ctx, resp, cap);
    } else if (strncmp(cmd, "DOZE CONFIG ", 12) == 0) {
        unsigned int eco_ms = ctx->cfg.eco_idle_ms;
        unsigned int doze_ms = ctx->cfg.doze_idle_ms;
        unsigned int maint_ms = ctx->cfg.doze_maint_ms;
        unsigned int min_s = ctx->cfg.doze_min_sleep_s;
        unsigned int max_s = ctx->cfg.doze_max_sleep_s;
        int matched = sscanf(cmd + 12, "%u %u %u %u %u",
                             &eco_ms, &doze_ms, &maint_ms, &min_s, &max_s);
        if (matched < 2) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
            return;
        }
        ctx->cfg.eco_idle_ms      = (eco_ms >= 2000U) ? eco_ms : 2000U;
        ctx->cfg.doze_idle_ms     = (doze_ms >= 2000U) ? doze_ms : 2000U;
        ctx->cfg.doze_maint_ms    = (maint_ms >= 2000U) ? maint_ms : 2000U;
        if (matched >= 4) {
            ctx->cfg.doze_min_sleep_s = (min_s >= 4U && min_s <= 14U) ? min_s : 6U;
        }
        if (matched >= 5) {
            ctx->cfg.doze_max_sleep_s = (max_s >= ctx->cfg.doze_min_sleep_s && max_s <= 14U)
                                        ? max_s : 14U;
        }
        ctx->doze_next_sleep_s = ctx->cfg.doze_min_sleep_s;
        ctx->doze_short_wakes  = 0U;
        powerd_format_doze_json(ctx, resp, cap);
    } else if (strncmp(cmd, "JOB ", 4) == 0) {
        const char *sub = cmd + 4;
        if (strncmp(sub, "ADD ", 4) == 0) {
            char jname[32] = "";
            char jact[32]  = "sys_audit";
            unsigned int interval_s = 30U;
            unsigned int flex_s     = 10U;
            int matched = sscanf(sub + 4, "%31s %u %u %31s",
                                 jname, &interval_s, &flex_s, jact);
            if (matched < 2) {
                snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
                return;
            }
            if (matched < 3) {
                flex_s = interval_s / 3U;
            }
            if (job_sched_add(&ctx->jobs, jname, interval_s, flex_s, jact, lpos_boot_ms()) != 0) {
                snprintf(resp, cap, "{\"ok\":false,\"error\":\"JOB_ADD_FAILED\"}\n");
                return;
            }
            powerd_log_event(ctx, 411U, "JOB_ADD", jname);
            job_sched_format_list_json(&ctx->jobs, lpos_boot_ms(), resp, cap);
        } else if (strncmp(sub, "DEL ", 4) == 0) {
            char jname[32] = "";
            if (sscanf(sub + 4, "%31s", jname) != 1) {
                snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
                return;
            }
            (void)job_sched_del(&ctx->jobs, jname);
            job_sched_format_list_json(&ctx->jobs, lpos_boot_ms(), resp, cap);
        } else if (strcmp(sub, "LIST") == 0) {
            job_sched_format_list_json(&ctx->jobs, lpos_boot_ms(), resp, cap);
        } else if (strcmp(sub, "STATS") == 0) {
            size_t len = job_sched_format_stats_json(&ctx->jobs, resp, cap - 2U);
            resp[len] = '\n';
            resp[len + 1U] = '\0';
        } else if (strcmp(sub, "RUN_DUE") == 0) {
            char ran_names[160];
            uint32_t ran = powerd_run_job_batch(ctx, JOB_TICK_FORCE_DUE,
                                                ran_names, sizeof(ran_names));
            char esc[192];
            lpos_json_escape(ran_names, esc, sizeof(esc));
            snprintf(resp, cap,
                     "{\"ok\":true,\"executed\":%u,\"jobs\":\"%s\","
                     "\"total_batches\":%u,\"total_job_runs\":%u,\"coalesced_saved\":%u,"
                     "\"overdue_runs\":%u,\"exec_ok\":%u,\"exec_fail\":%u}\n",
                     (unsigned int)ran, esc,
                     (unsigned int)ctx->jobs.total_batches,
                     (unsigned int)ctx->jobs.total_job_runs,
                     (unsigned int)ctx->jobs.coalesced_saved,
                     (unsigned int)ctx->jobs.overdue_runs,
                     (unsigned int)ctx->jobs.exec_ok,
                     (unsigned int)ctx->jobs.exec_fail);
        } else if (strcmp(sub, "RESET") == 0) {
            job_sched_reset_stats(&ctx->jobs, lpos_boot_ms());
            job_sched_format_list_json(&ctx->jobs, lpos_boot_ms(), resp, cap);
        } else {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"UNKNOWN_JOB_CMD\"}\n");
        }
    } else if (strncmp(cmd, "CALIBRATE ", 10) == 0) {
        unsigned int base_mw = 145U, core_mw = 65U;
        if (sscanf(cmd + 10, "%u %u", &base_mw, &core_mw) != 2) {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
            return;
        }
        lpos_hal_set_power_model(base_mw, core_mw);
        ctx->cfg.power_base_mw = base_mw;
        ctx->cfg.power_core_mw = core_mw;
        powerd_log_event(ctx, 415U, "CALIBRATE", cmd + 10);
        snprintf(resp, cap, "{\"ok\":true,\"power_base_mw\":%u,\"power_core_mw\":%u}\n",
                 base_mw, core_mw);
    } else if (strncmp(cmd, "DEVPM ", 6) == 0) {
        const char *sub = cmd + 6;
        if (strcmp(sub, "LIST") == 0) {
            dev_pm_refresh(&ctx->dev_pm);
            dev_pm_format_json(&ctx->dev_pm, ctx->m0_online, resp, cap);
        } else if (strncmp(sub, "SET ", 4) == 0) {
            char did[24] = "";
            char mode[24] = "";
            int rc;
            if (sscanf(sub + 4, "%23s %23s", did, mode) != 2) {
                snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
                return;
            }
            rc = dev_pm_set_control(&ctx->dev_pm, did, mode);
            if (rc != 0) {
                snprintf(resp, cap, "{\"ok\":false,\"error\":\"DEVPM_SET_FAIL\",\"rc\":%d}\n", rc);
                return;
            }
            powerd_log_event(ctx, 416U, "DEVPM_CTRL", sub + 4);
            dev_pm_format_json(&ctx->dev_pm, ctx->m0_online, resp, cap);
        } else if (strncmp(sub, "WAKEUP ", 7) == 0) {
            char did[24] = "";
            char val[16] = "";
            int en = 0;
            int rc;
            if (sscanf(sub + 7, "%23s %15s", did, val) != 2) {
                snprintf(resp, cap, "{\"ok\":false,\"error\":\"BAD_ARGS\"}\n");
                return;
            }
            en = (strcmp(val, "enabled") == 0 || strcmp(val, "1") == 0 || strcmp(val, "on") == 0) ? 1 : 0;
            rc = dev_pm_set_wakeup(&ctx->dev_pm, did, en);
            if (rc != 0) {
                snprintf(resp, cap, "{\"ok\":false,\"error\":\"DEVPM_WAKEUP_FAIL\",\"rc\":%d}\n", rc);
                return;
            }
            powerd_log_event(ctx, 417U, "DEVPM_WAKE", sub + 7);
            dev_pm_format_json(&ctx->dev_pm, ctx->m0_online, resp, cap);
        } else if (strncmp(sub, "ETH_AUTODOWN ", 13) == 0) {
            ctx->dev_pm.eth_eco_autodown = (atoi(sub + 13) != 0) ? 1 : 0;
            dev_pm_apply_policy(&ctx->dev_pm, (int)ctx->state, (int)ctx->profile);
            dev_pm_format_json(&ctx->dev_pm, ctx->m0_online, resp, cap);
        } else {
            snprintf(resp, cap, "{\"ok\":false,\"error\":\"UNKNOWN_DEVPM_CMD\"}\n");
        }
    } else if (strcmp(cmd, "QUIT") == 0) {
        ctx->running = 0;
        snprintf(resp, cap, "{\"ok\":true,\"action\":\"QUIT\"}\n");
    } else {
        snprintf(resp, cap, "{\"ok\":false,\"error\":\"UNKNOWN_CMD\"}\n");
    }
}

static void arm_tick_timer(int fd, uint32_t period_ms)
{
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_interval.tv_sec  = (time_t)(period_ms / 1000U);
    its.it_interval.tv_nsec = (long)((period_ms % 1000U) * 1000000UL);
    its.it_value = its.it_interval;
    (void)timerfd_settime(fd, 0, &its, NULL);
}

static void accept_and_serve(struct lpos_powerd_ctx *ctx, int listen_fd)
{
    for (;;) {
        int cfd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        char req[512];
        char resp[8192];
        ssize_t n;

        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            break;
        }

        n = read(cfd, req, sizeof(req) - 1U);
        if (n > 0) {
            req[n] = '\0';
            while (n > 0 && (req[n - 1] == '\n' || req[n - 1] == '\r' || req[n - 1] == ' ')) {
                req[--n] = '\0';
            }
            resp[0] = '\0';
            {
                int passive_probe = powerd_cmd_is_passive_probe(req);
                handle_client_cmd(ctx, req, resp, sizeof(resp));
                /* Foreground IPC is activity: drop the ACTIVE slow tick / idle freq cap
                 * immediately so the next timer tick uses the fast cadence. Passive
                 * telemetry polls (telemetryd STATUS_JSON 1/s) must NOT reset idle timers. */
                if (!passive_probe) {
                    powerd_notify_activity(ctx);
                }
            }
            (void)lpos_write_all(cfd, resp, strlen(resp));
        }
        close(cfd);
    }
}

int main(int argc, char **argv)
{
    static struct lpos_powerd_ctx ctx;
    const char *cfg_path = "/userdata/lpos/etc/lpos.conf";
    char log_file[192];
    int listen_fd = -1;
    int timer_fd  = -1;
    int sig_fd    = -1;
    int ep_fd     = -1;
    sigset_t mask;
    struct epoll_event ev;
    enum lpos_profile def_pr = PROF_BALANCED;
    int i;

    for (i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) && i + 1 < argc) {
            cfg_path = argv[++i];
        }
    }

    memset(&ctx, 0, sizeof(ctx));
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    ctx.m0.fd = -1;
    ctx.running = 1;
    if (lpos_config_load(cfg_path, &ctx.cfg) != 0) {
        lpos_config_defaults(&ctx.cfg);
    }
    powerd_reload_runtime_config(&ctx, cfg_path);
    /* Coalesce timer expirations: stretch the kernel timer slack window so the
     * scheduler can merge the daemon's timerfd with nearby hardware wakeups. */
    prctl(PR_SET_TIMERSLACK, (unsigned long)ctx.timer_slack_us);

    snprintf(log_file, sizeof(log_file), "%s/lpos_powerd.log", ctx.cfg.log_dir);
    lpos_log_init("powerd", log_file, ctx.cfg.log_level, 256U * 1024U);
    /* Wire up the core log throttle / deferred flush. This MUST follow
     * lpos_log_init(): init resets the throttle parameters to defaults. */
    lpos_log_throttle_configure(ctx.cfg.log_rate_window_ms,
                                ctx.cfg.log_rate_max_per_window,
                                ctx.cfg.log_flush_ms);
    LPOS_INFO("starting rk3506-edge-lpos lpos_powerd v%s (cfg=%s)", LPOS_VERSION_STR, cfg_path);

    lpos_hal_sys_init();
    (void)lpos_hal_led_init();
    lpos_hal_set_power_model(ctx.cfg.power_base_mw, ctx.cfg.power_core_mw);
    job_sched_init(&ctx.jobs);
    dev_pm_init(&ctx.dev_pm);
    ctx.doze_next_sleep_s = (ctx.cfg.doze_min_sleep_s >= 4U) ? ctx.cfg.doze_min_sleep_s : 6U;

    if (lpos_tsdb_open(&ctx.tsdb, ctx.cfg.tsdb_primary_dir, ctx.cfg.tsdb_fallback_dir,
                       ctx.cfg.tsdb_max_file_kb, ctx.cfg.tsdb_max_files) != 0) {
        LPOS_ERR("failed to open WAL TSDB");
        return 1;
    }
    LPOS_INFO("TSDB ready at %s (fallback=%d)", ctx.tsdb.active_dir, ctx.tsdb.using_fallback);

    (void)powerd_parse_profile(ctx.cfg.default_profile, &def_pr);
    ctx.profile = def_pr;
    ctx.state = (def_pr == PROF_ECO) ? PWR_ECO : PWR_ACTIVE;
    ctx.state_enter_ms = lpos_mono_ms();
    ctx.last_activity_ms = ctx.state_enter_ms;
    powerd_apply_hw_policy(&ctx);
    (void)lpos_hal_read_snapshot(&ctx.last_sys);
    (void)m0_bridge_init(&ctx);

    listen_fd = lpos_ipc_listen(ctx.cfg.powerd_sock);
    if (listen_fd < 0) {
        LPOS_ERR("lpos_ipc_listen(%s) failed: %d", ctx.cfg.powerd_sock, listen_fd);
        return 1;
    }

    timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    arm_tick_timer(timer_fd, ctx.poll_period_active_ms);

    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    sig_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);

    ep_fd = epoll_create1(EPOLL_CLOEXEC);
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd;
    (void)epoll_ctl(ep_fd, EPOLL_CTL_ADD, listen_fd, &ev);
    ev.data.fd = timer_fd;
    (void)epoll_ctl(ep_fd, EPOLL_CTL_ADD, timer_fd, &ev);
    ev.data.fd = sig_fd;
    (void)epoll_ctl(ep_fd, EPOLL_CTL_ADD, sig_fd, &ev);

    powerd_log_event(&ctx, 1U, "BOOT", "lpos_powerd started");

    while (ctx.running) {
        struct epoll_event events[8];
        /* NOTE: do NOT re-arm timerfd on every epoll wakeup. Re-arming with
         * it_value = it_interval restarts the countdown, and the frequent IPC
         * traffic from telemetryd (~1/s) would then starve the periodic tick
         * forever. Only re-program the timer when the adaptive period changes. */
        uint32_t period = powerd_effective_period_ms(&ctx);
        int nfds = epoll_wait(ep_fd, events, 8, (int)(period + 50U));
        int k;

        if (nfds < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (nfds == 0) {
            /* Defensive: timerfd should have fired first; count the spurious
             * epoll timeout so idle-phase wakeups remain auditable. */
            idle_poll_record(&ctx.poll, WAKE_KIND_TIMEOUT);
        }
        for (k = 0; k < nfds; k++) {
            int fd = events[k].data.fd;
            if (fd == listen_fd) {
                idle_poll_record(&ctx.poll, WAKE_KIND_IPC);
                accept_and_serve(&ctx, listen_fd);
            } else if (fd == timer_fd) {
                uint64_t exp = 0ULL;
                idle_poll_record(&ctx.poll, WAKE_KIND_TIMER);
                if (read(timer_fd, &exp, sizeof(exp)) > 0) {
                    powerd_state_tick(&ctx);
                }
            } else if (fd == sig_fd) {
                struct signalfd_siginfo si;
                idle_poll_record(&ctx.poll, WAKE_KIND_SIGNAL);
                if (read(sig_fd, &si, sizeof(si)) > 0) {
                    LPOS_INFO("received signal %u, shutting down cleanly", (unsigned int)si.ssi_signo);
                }
                ctx.running = 0;
            }
        }
        /* Re-program the periodic timer only if the adaptive period changed. */
        {
            uint32_t new_period = powerd_effective_period_ms(&ctx);
            if (new_period != period) {
                arm_tick_timer(timer_fd, new_period);
            }
        }
    }

    /* Release any held user wakelocks cleanly on shutdown */
    for (i = 0; i < (int)POWERD_MAX_WAKELOCKS; i++) {
        if (ctx.locks[i].active) {
            (void)wakelock_release(&ctx, ctx.locks[i].name);
        }
    }

    (void)lpos_hal_led_set(0);
    close(ep_fd);
    close(sig_fd);
    close(timer_fd);
    close(listen_fd);
    (void)unlink(ctx.cfg.powerd_sock);
    lpos_m0_close(&ctx.m0);
    lpos_tsdb_close(&ctx.tsdb);
    lpos_log_close();
    return 0;
}
