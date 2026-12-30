/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — lpos-ctl unified CLI
 *
 * 说明:
 *  - 既有子命令保持“原样转发守护进程 JSON 响应”的行为，供 e2e 脚本 / host server 解析;
 *  - 新增的只读诊断命令 (power/wakeup/idle/watch/top) 仅使用现有 IPC 请求或直接读取
 *    sysfs, 不依赖尚未存在的 daemon 命令;
 *  - 本程序只链接 lpos_core, 不调用任何 liblpos_hal 接口。
 */
#include "lpos_core.h"
#include "lpos_proto.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* 通用小工具                                                          */
/* ------------------------------------------------------------------ */

static void print_usage(void)
{
    printf("rk3506-edge-lpos 异构低功耗系统命令行工具 v%s\n"
           "用法: lpos-ctl [-c <lpos.conf>] <命令> [参数...]\n\n"
           "遥测与可观测性:\n"
           "  status                       中文实时系统总览面板\n"
           "  json                         输出统一 JSON 遥测快照\n"
           "  history [N]                  查询最近 N 条遥测曲线数据 (JSON)\n"
           "  events [N]                   查询最近 N 条 WAL 系统事件 (JSON)\n"
           "  sleeps [N]                   查询最近 N 次 OP-TEE 深睡记录 (JSON)\n"
           "  m0-samples [N]               查询最近 N 条 M0 回传片上温度样本 (JSON)\n"
           "  tsdb stats                   查看掉电安全 WAL 时序库状态\n"
           "  power [--json]               能耗 / 电压 / 频率 / EM OPP 能效报告\n"
           "  wakeup [--json]              内核唤醒源 (wakeup_sources) 明细\n"
           "  wakeup-stats                 轮询唤醒统计 (timer/ipc/signal/timeout 唤醒)\n"
           "  evidence                     内核空闲驻留 / 深睡 / 软中断证据面板\n"
           "  idle [N]                     空闲与深睡统计 (含 OPP 驻留)\n"
           "  watch [--interval S] [--count N] [--json]   实时文本采样曲线\n"
           "  top [N]                      进程级能耗归因 (类 BatteryStats 面板)\n\n"
           "功耗策略、调频器、唤醒锁与深度休眠:\n"
           "  profile <PERFORMANCE|BALANCED|ECO|AUTO_DOZE>  切换功耗档位\n"
           "  gov <schedutil|ondemand|conservative|performance|powersave> 切换调频器\n"
           "  powercap [get|<khz>]         读/设 CPU 频率上限 (0 = 解除限速)\n"
           "  wakelock acquire <名称> [超时ms]              申请唤醒锁 (联动内核)\n"
           "  wakelock release <名称>                       释放唤醒锁\n"
           "  wakelock list                                 列出当前活动唤醒锁\n"
           "  audit                                         审计内核 wakeup_sources\n"
           "  sleep [布防秒数]                              布防 M0 并进入 OP-TEE 深睡\n"
           "  doze [status | config <eco_ms> <doze_ms> <maint_ms> [min_s] [max_s]]\n"
           "  calibrate <base_mw> <core_mw>                 在线更新实测功耗校准模型\n"
           "  ftrace start|stop                             启停内核功耗事件 ftrace\n\n"
           "类 Android BatteryStats / JobScheduler / 诊断与黑匣子:\n"
           "  batterystats [top [N] | pid <PID> | reset]    进程级能耗归因分析\n"
           "  job add <名> <周期s> [弹性s] [动作]           添加可延迟合并后台任务\n"
           "  job del <名> | list | stats | run | reset     管理后台批量合并调度\n"
           "  diag [status | reset]                         Wakeup Storm 唤醒风暴差分诊断\n"
           "  blackbox [list | show [ID] | capture [原因]]  低功耗黑匣子现场冻结与回放\n"
           "  devpm [list | set <设备> <auto|on|up|down> | wakeup <设备> <enabled|disabled>]\n\n"
           "Cortex-M0 32KB 片上 SRAM 哨兵控制:\n"
           "  m0 ping | stats | pulse | batch | rst | shmem\n"
           "  m0 cfg <采样周期s> <高温阈值mC>\n"
           "  m0 arm <秒数>\n"
           "  m0 simalert [模拟温度mC]\n\n"
           "Bench 租约 (压测引擎与守护进程之间的仲裁):\n"
           "  bench begin [模式] [超时ms] [PID]             申请压测租约\n"
           "  bench check <租约ID>                          校验租约是否仍然有效\n"
           "  bench end [租约ID]                            释放压测租约\n\n"
           "故障注入与自愈验证:\n"
           "  fault leak [锁名]            注入未释放唤醒锁 (验证 8 秒泄漏熔断)\n"
           "  fault thermal [温度mC]       注入模拟高温 (默认 78000 mC 触发限频)\n"
           "  fault m0alert [温度mC]       注入 M0 高温告警并触发 GPIO0_B7 脉冲\n"
           "  fault clear                  清除全部注入故障\n",
           LPOS_VERSION_STR);
}

static const char *find_str_val(const char *json, const char *key, char *out, size_t cap)
{
    const char *p = strstr(json, key);
    size_t i = 0U;

    out[0] = '\0';
    if (!p) {
        return out;
    }
    p += strlen(key);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    if (*p != '"') {
        return out;
    }
    p++;
    while (*p && *p != '"' && i + 1U < cap) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return out;
}

static long long find_num_val(const char *json, const char *key)
{
    const char *p = strstr(json, key);
    if (!p) {
        return 0LL;
    }
    p += strlen(key);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    return strtoll(p, NULL, 10);
}

static double find_double_val(const char *json, const char *key)
{
    const char *p = strstr(json, key);
    if (!p) {
        return 0.0;
    }
    p += strlen(key);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    return strtod(p, NULL);
}

/* 解析整数计数参数; 非法 / 越界返回 -1 */
static long long parse_count(const char *s, long long fallback, long long lo, long long hi)
{
    char *endp = NULL;
    long long v;

    if (!s || *s == '\0') {
        return fallback;
    }
    errno = 0;
    v = strtoll(s, &endp, 10);
    if (errno != 0 || endp == s || *endp != '\0') {
        return -1LL;
    }
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

/* 读取 /proc/stat 首行 cpu 聚合 jiffies; idle = idle + iowait, total 为前 8 列之和 */
static int read_proc_stat_jiffies(uint64_t *idle_j, uint64_t *total_j)
{
    FILE *fp;
    char line[256];
    uint64_t v[8] = {0};
    int n;

    if (!idle_j || !total_j) {
        return -1;
    }
    fp = fopen("/proc/stat", "r");
    if (!fp) {
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, "cpu ", 4) != 0) {
            continue;
        }
        n = sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   (unsigned long long *)&v[0], (unsigned long long *)&v[1],
                   (unsigned long long *)&v[2], (unsigned long long *)&v[3],
                   (unsigned long long *)&v[4], (unsigned long long *)&v[5],
                   (unsigned long long *)&v[6], (unsigned long long *)&v[7]);
        fclose(fp);
        if (n < 4) {
            return -1;
        }
        *idle_j  = v[3] + v[4];
        *total_j = v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6] + v[7];
        return 0;
    }
    fclose(fp);
    return -1;
}

/* 把 IPC / errno 返回码翻译成可读中文说明 */
static const char *ipc_err_str(int rc)
{
    switch (rc) {
    case 0:             return "OK";
    case -ENOENT:       return "守护进程未运行 (socket 不存在)";
    case -ECONNREFUSED: return "连接被拒绝 (守护进程未监听)";
    case -ETIMEDOUT:    return "请求超时 (守护进程无响应)";
    case -ENAMETOOLONG: return "socket 路径过长";
    case -EINVAL:       return "参数非法";
    default:            return "IPC 通信失败";
    }
}

static int send_and_print(const char *sock, const char *req, int timeout_ms)
{
    static char resp[65536];
    int rc = lpos_ipc_request(sock, req, resp, sizeof(resp), timeout_ms);
    if (rc != 0) {
        fprintf(stderr, "{\"ok\":false,\"error\":\"IPC_FAILED\",\"detail\":\"%s\","
                "\"sock\":\"%s\",\"rc\":%d}\n",
                ipc_err_str(rc), sock, rc);
        return 1;
    }
    fputs(resp, stdout);
    if (strstr(resp, "\"ok\":false") != NULL) {
        return 1;
    }
    return 0;
}

static const char *state_zh(const char *s)
{
    if (strcmp(s, "ACTIVE") == 0)           return "活跃运行 (ACTIVE)";
    if (strcmp(s, "ECO") == 0)              return "节能待机 (ECO)";
    if (strcmp(s, "IDLE_PENDING") == 0)     return "休眠预检 (IDLE_PENDING)";
    if (strcmp(s, "DEEP_DOZE") == 0)        return "深度休眠 (DEEP_DOZE)";
    if (strcmp(s, "MAINTENANCE") == 0)      return "维护窗口 (MAINTENANCE)";
    if (strcmp(s, "THERMAL_THROTTLE") == 0) return "高温限频 (THERMAL_THROTTLE)";
    return s;
}

static const char *profile_zh(const char *s)
{
    if (strcmp(s, "PERFORMANCE") == 0) return "性能模式 (PERFORMANCE)";
    if (strcmp(s, "BALANCED") == 0)    return "均衡甜点 (BALANCED)";
    if (strcmp(s, "ECO") == 0)         return "节能模式 (ECO)";
    if (strcmp(s, "AUTO_DOZE") == 0)   return "自动休眠 (AUTO_DOZE)";
    return s;
}

/* ------------------------------------------------------------------ */
/* 轻量 JSON 数组迭代器 (只用于只读诊断面板, 不解析嵌套对象)              */
/* ------------------------------------------------------------------ */

/* 定位 "key":[ 中数组括号后的位置; 找不到返回 NULL */
static const char *json_array_start(const char *json, const char *key)
{
    const char *p = strstr(json, key);
    if (!p) {
        return NULL;
    }
    p += strlen(key);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    if (*p != '[') {
        return NULL;
    }
    return p + 1U;
}

/* 取下一个数组元素 (顶层 {} 对象) 拷贝到 obj; 结束返回 0 */
static int json_array_next(const char **cursor, char *obj, size_t cap)
{
    const char *p = *cursor;
    int depth = 0;
    int started = 0;
    size_t i = 0U;

    if (!p || !obj || cap < 2U) {
        return 0;
    }
    while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p == ']' || *p == '\0') {
        *cursor = p;
        return 0;
    }
    while (*p != '\0') {
        if (*p == '{') {
            depth++;
            started = 1;
        } else if (*p == '}') {
            depth--;
            if (depth == 0) {
                if (i + 1U < cap) {
                    obj[i++] = *p;
                }
                p++;
                break;
            }
        }
        if (started && i + 1U < cap) {
            obj[i++] = *p;
        }
        p++;
        if (!started && *p == ']') {
            *cursor = p;
            return 0;
        }
    }
    obj[i] = '\0';
    *cursor = p;
    return 1;
}

/* ------------------------------------------------------------------ */
/* 既有: status 中文总览面板                                           */
/* ------------------------------------------------------------------ */

static int cmd_status_pretty(const struct lpos_config *cfg)
{
    static char resp[16384];
    char state[32], prof[32], gov[32], dir[128];
    const char *m0p;
    int rc = lpos_ipc_request(cfg->telemetryd_sock, "SNAPSHOT", resp, sizeof(resp), 2000);
    if (rc != 0) {
        fprintf(stderr, "错误: 无法连接 lpos_telemetryd (%s, %s, rc=%d)\n",
                cfg->telemetryd_sock, ipc_err_str(rc), rc);
        return 1;
    }
    find_str_val(resp, "\"state\"", state, sizeof(state));
    find_str_val(resp, "\"profile\"", prof, sizeof(prof));
    find_str_val(resp, "\"governor\"", gov, sizeof(gov));
    find_str_val(resp, "\"active_dir\"", dir, sizeof(dir));
    m0p = strstr(resp, "\"m0\":");

    printf("=== RK3506 异构低功耗边缘操作系统 v%s ===\n", LPOS_VERSION_STR);
    printf("电源管理: 状态=%s  档位=%s  持锁=%lld  泄漏回收=%lld  深睡=%lld次\n",
           state_zh(state), profile_zh(prof),
           find_num_val(resp, "\"active_wakelocks\""),
           find_num_val(resp, "\"wakelock_reclaims\""),
           find_num_val(resp, "\"sleep_cycles\""));
    printf("A7 主核 : %lld MHz (%s)  电压=%.1f mV  核心=%lld/3  负载=%.1f%%  结温=%.2f °C  估算功耗=%lld mW\n",
           find_num_val(resp, "\"cpu_freq_khz\"") / 1000LL,
           gov,
           (double)find_num_val(resp, "\"vdd_arm_uv\"") / 1000.0,
           find_num_val(resp, "\"cpu_online_cnt\""),
           (double)find_num_val(resp, "\"cpu_util_x10\"") / 10.0,
           (double)find_num_val(resp, "\"temp_mc\"") / 1000.0,
           find_num_val(resp, "\"power_mw_est\""));
    printf("内核状态: 中断=%lld/秒  活跃时钟=%lld  OP-TEE深睡成功=%lld  失败=%lld  可用内存=%lld KB\n",
           find_num_val(resp, "\"irq_rate\""),
           find_num_val(resp, "\"clk_enabled\""),
           find_num_val(resp, "\"suspend_success\""),
           find_num_val(resp, "\"suspend_fail\""),
           find_num_val(resp, "\"mem_avail_kb\""));
    if (m0p) {
        int online = (strstr(m0p, "\"online\":true") != NULL);
        printf("M0 哨兵 : %s  运行=%lld秒  直读结温=%.2f °C  SRAM环=%lld/48  脉冲=%lld次  Tickless中断=%lld次  延迟=%lld µs\n",
               online ? "在线 (32KB SRAM Tickless)" : "离线",
               find_num_val(m0p, "\"ticks_s\""),
               (double)find_num_val(m0p, "\"temp_mc\"") / 1000.0,
               find_num_val(m0p, "\"ring_count\""),
               find_num_val(m0p, "\"wake_pulses\""),
               find_num_val(m0p, "\"timer_irqs\""),
               find_num_val(m0p, "\"rtt_us\""));
    }
    printf("WAL 存储: %s  分段=%lld  总记录=%lld条  占用=%lld字节  断电修复=%lld次\n",
           dir,
           find_num_val(resp, "\"segment_count\""),
           find_num_val(resp, "\"total_records\""),
           find_num_val(resp, "\"total_bytes\""),
           find_num_val(resp, "\"repairs_count\""));
    return 0;
}

/* ------------------------------------------------------------------ */
/* 新增: power 能耗报告                                                */
/* ------------------------------------------------------------------ */

static int cmd_power(const struct lpos_config *cfg, int nargs, char **args)
{
    static char snap[32768];
    static char pwr[4096];
    int raw_json = 0;
    int i;
    const char *em_cur;
    char obj[1024];
    long long base_mw = 0, core_mw = 0;
    int rows = 0;

    for (i = 0; i < nargs; i++) {
        if (strcmp(args[i], "--json") == 0) {
            raw_json = 1;
        }
    }

    int rc = lpos_ipc_request(cfg->telemetryd_sock, "SNAPSHOT", snap, sizeof(snap), 2000);
    if (rc != 0) {
        fprintf(stderr, "错误: 无法连接 lpos_telemetryd (%s, %s, rc=%d)\n",
                cfg->telemetryd_sock, ipc_err_str(rc), rc);
        return 1;
    }
    if (raw_json) {
        fputs(snap, stdout);
        return 0;
    }

    pwr[0] = '\0';
    (void)lpos_ipc_request(cfg->powerd_sock, "STATUS_JSON", pwr, sizeof(pwr), 800);

    char state[32], prof[32], gov[32];
    find_str_val(snap, "\"state\"", state, sizeof(state));
    find_str_val(snap, "\"profile\"", prof, sizeof(prof));
    find_str_val(snap, "\"governor\"", gov, sizeof(gov));
    if (pwr[0] == '{') {
        base_mw = find_num_val(pwr, "\"base_mw\"");
        core_mw = find_num_val(pwr, "\"core_mw\"");
    }

    printf("=== RK3506 能耗与能效报告 v%s ===\n", LPOS_VERSION_STR);
    printf("状态/档位 : %s / %s   调频器: %s\n",
           state_zh(state), profile_zh(prof), gov[0] ? gov : "未知");
    printf("主频/电压 : %lld kHz  %.1f mV   在线核心=%lld/3  利用率=%.1f%%\n",
           find_num_val(snap, "\"cpu_freq_khz\""),
           (double)find_num_val(snap, "\"vdd_arm_uv\"") / 1000.0,
           find_num_val(snap, "\"cpu_online_cnt\""),
           (double)find_num_val(snap, "\"cpu_util_x10\"") / 10.0);
    printf("结温      : %.2f °C   估算功耗: %lld mW\n",
           (double)find_num_val(snap, "\"temp_mc\"") / 1000.0,
           find_num_val(snap, "\"power_mw_est\""));
    if (base_mw > 0 || core_mw > 0) {
        printf("功耗模型  : 底座 %lld mW + 每核 %lld mW (V/f/利用率加权)\n",
               base_mw, core_mw);
    }

    /* observer 轮询/落盘与 evidence 空闲驻留、软中断等只读证据字段 */
    {
        long long wal_syncs  = find_num_val(snap, "\"wal_syncs\"");
        long long dwell      = find_num_val(snap, "\"idle_dwell_ticks\"");
        long long pending    = find_num_val(snap, "\"wal_pending\"");
        long long idle_frac  = find_num_val(snap, "\"idle_frac_x1000\"");
        long long softirq    = find_num_val(snap, "\"softirq_rate_s\"");
        long long top_freq   = find_num_val(snap, "\"top_freq_khz\"");
        long long top_res    = find_num_val(snap, "\"top_freq_residency_x1000\"");
        if (wal_syncs || dwell || pending || idle_frac || softirq || top_freq) {
            printf("观测/证据  : WAL同步=%lld次 空闲驻留tick=%lld 待落盘=%lld 空闲占比=%.1f%%\n",
                   wal_syncs, dwell, pending, (double)idle_frac / 10.0);
            printf("软中断    : %lld 次/秒   最高频驻留=%lld kHz (占比 %.1f%%)\n",
                   softirq, top_freq, (double)top_res / 10.0);
        }
    }

    printf("\n内核 Energy Model / OPP 驻留:\n");
    printf("  %-10s %-10s %-14s %s\n", "频率kHz", "EM功耗mW", "驻留", "备注");
    em_cur = json_array_start(snap, "\"em\"");
    while (em_cur != NULL && json_array_next(&em_cur, obj, sizeof(obj))) {
        long long freq = find_num_val(obj, "\"freq_khz\"");
        long long pmw  = find_num_val(obj, "\"power_mw\"");
        double pct     = find_double_val(obj, "\"residency_pct\"");
        long long res  = find_num_val(obj, "\"residency_10ms\"");
        char res_txt[24];
        const char *note = (freq >= 1500000U) ? "电压高拐点"
                         : (freq >= 1200000U) ? "甜点上限" : "低压甜点区";
        if (pct > 0.0) {
            snprintf(res_txt, sizeof(res_txt), "%.1f%%", pct);
        } else {
            snprintf(res_txt, sizeof(res_txt), "%lld tick", res);
        }
        printf("  %-10lld %-10lld %-14s %s\n", freq, pmw, res_txt, note);
        rows++;
    }
    if (rows == 0) {
        printf("  (内核 EM / time_in_state 暂不可读)\n");
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 新增: wakeup 唤醒源明细                                              */
/* ------------------------------------------------------------------ */

static int cmd_wakeup(const struct lpos_config *cfg, int nargs, char **args)
{
    static char resp[16384];
    int raw_json = 0;
    const char *cur;
    char obj[1024];
    int rows = 0;
    int i;

    for (i = 0; i < nargs; i++) {
        if (strcmp(args[i], "--json") == 0) {
            raw_json = 1;
        }
    }

    int rc = lpos_ipc_request(cfg->powerd_sock, "AUDIT", resp, sizeof(resp), 2000);
    if (rc != 0) {
        fprintf(stderr, "错误: 无法连接 lpos_powerd (%s, %s, rc=%d)\n",
                cfg->powerd_sock, ipc_err_str(rc), rc);
        return 1;
    }
    if (raw_json) {
        fputs(resp, stdout);
        return 0;
    }

    printf("=== 内核唤醒源 (wakeup_sources) 明细 ===\n");
    printf("  %-28s %-8s %-8s %-8s %-12s %-12s\n",
           "名称", "活动次数", "事件次数", "唤醒次数", "占用ms", "最长占用ms");
    cur = json_array_start(resp, "\"kernel_wakeup_sources\"");
    while (cur != NULL && json_array_next(&cur, obj, sizeof(obj))) {
        char name[48];
        find_str_val(obj, "\"name\"", name, sizeof(name));
        printf("  %-28s %-8lld %-8lld %-8lld %-12lld %-12lld\n",
               name,
               find_num_val(obj, "\"active_count\""),
               find_num_val(obj, "\"event_count\""),
               find_num_val(obj, "\"wakeup_count\""),
               find_num_val(obj, "\"total_time_ms\""),
               find_num_val(obj, "\"max_time_ms\""));
        rows++;
    }
    if (rows == 0) {
        printf("  (无可统计唤醒源或 wakeup_sources 不可读)\n");
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 新增: powercap 频率上限读写 (POWERCAP GET/SET)                      */
/* ------------------------------------------------------------------ */

#define LPOS_MAX_FREQ_KHZ 1608000U

static int cmd_powercap(const struct lpos_config *cfg, int nargs, char **args)
{
    static char resp[2048];
    char req[64];
    const char *val = NULL;
    long long khz = 0;
    int i;

    for (i = 0; i < nargs; i++) {
        if (strcmp(args[i], "get") == 0) {
            /* GET 模式, 无需数值 */
        } else if (strcmp(args[i], "set") == 0) {
            if (i + 1 < nargs) {
                val = args[++i];
            }
        } else {
            val = args[i];
        }
    }

    if (val != NULL) {
        char *endp = NULL;
        unsigned long v;
        errno = 0;
        v = strtoul(val, &endp, 10);
        if (endp == val || *endp != '\0' || errno != 0 ||
            v > (unsigned long)LPOS_MAX_FREQ_KHZ) {
            fprintf(stderr,
                    "错误: powercap 频率上限必须是 0..%u 的整数 kHz (0=解除限速): %s\n",
                    LPOS_MAX_FREQ_KHZ, val);
            return 2;
        }
        khz = (long long)v;
        snprintf(req, sizeof(req), "POWERCAP SET %llu",
                 (unsigned long long)khz);
    } else {
        snprintf(req, sizeof(req), "POWERCAP GET");
    }

    int rc = lpos_ipc_request(cfg->powerd_sock, req, resp, sizeof(resp), 1500);
    if (rc != 0) {
        fprintf(stderr, "错误: 无法连接 lpos_powerd (%s, %s, rc=%d)\n",
                cfg->powerd_sock, ipc_err_str(rc), rc);
        return 1;
    }
    if (strstr(resp, "\"ok\":false") != NULL) {
        fputs(resp, stdout);
        return 1;
    }

    long long cap = find_num_val(resp, "\"power_cap_max_khz\"");
    printf("=== CPU 频率上限 (powercap) ===\n");
    if (cap <= 0) {
        printf("当前上限: 未限速 (允许最高 %u kHz)\n", LPOS_MAX_FREQ_KHZ);
    } else {
        printf("当前上限: %lld kHz (%.3f GHz)\n", cap, (double)cap / 1000000.0);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 新增: wakeup-stats 轮询唤醒统计 (WAKEUP STATS)                      */
/* ------------------------------------------------------------------ */

static int cmd_wakeup_stats(const struct lpos_config *cfg)
{
    static char resp[2048];
    int rc = lpos_ipc_request(cfg->powerd_sock, "WAKEUP STATS",
                              resp, sizeof(resp), 1500);
    if (rc != 0) {
        fprintf(stderr, "错误: 无法连接 lpos_powerd (%s, %s, rc=%d)\n",
                cfg->powerd_sock, ipc_err_str(rc), rc);
        return 1;
    }
    if (strstr(resp, "\"ok\":false") != NULL) {
        fputs(resp, stdout);
        return 1;
    }

    printf("=== 轮询唤醒统计 ===\n");
    printf("轮询周期: %lld ms\n", find_num_val(resp, "\"poll_period_ms\""));
    printf("  %-14s %-10s %-10s %-10s %-12s\n",
           "定时器", "IPC", "信号", "超时", "总tick");
    printf("  %-14lld %-10lld %-10lld %-10lld %-12lld\n",
           find_num_val(resp, "\"timer_wakes\""),
           find_num_val(resp, "\"ipc_wakes\""),
           find_num_val(resp, "\"signal_wakes\""),
           find_num_val(resp, "\"timeout_wakes\""),
           find_num_val(resp, "\"total_ticks\""));
    return 0;
}

/* ------------------------------------------------------------------ */
/* 新增: evidence 内核空闲/深睡/频率驻留证据面板 (EVIDENCE)            */
/* ------------------------------------------------------------------ */

static int cmd_evidence(const struct lpos_config *cfg)
{
    static char resp[4096];
    char dev[64], wsrc[48];
    int rc = lpos_ipc_request(cfg->telemetryd_sock, "EVIDENCE",
                              resp, sizeof(resp), 2000);
    if (rc != 0) {
        fprintf(stderr, "错误: 无法连接 lpos_telemetryd (%s, %s, rc=%d)\n",
                cfg->telemetryd_sock, ipc_err_str(rc), rc);
        return 1;
    }
    if (strstr(resp, "\"ok\":false") != NULL) {
        fputs(resp, stdout);
        return 1;
    }

    dev[0] = '\0';
    wsrc[0] = '\0';
    find_str_val(resp, "\"last_failed_dev\"", dev, sizeof(dev));
    find_str_val(resp, "\"failed_wakeup_source\"", wsrc, sizeof(wsrc));

    printf("=== 内核空闲 / 深睡 / 频率驻留证据 ===\n");
    printf("证据可用: %s\n",
           strstr(resp, "\"available\":true") != NULL ? "是" : "否");
    printf("空闲占比: %.1f%%   软中断: %lld 次/秒\n",
           (double)find_num_val(resp, "\"idle_frac_x1000\"") / 10.0,
           find_num_val(resp, "\"softirq_rate_s\""));
    printf("最高频驻留: %lld kHz (占比 %.1f%%)\n",
           find_num_val(resp, "\"top_freq_khz\""),
           (double)find_num_val(resp, "\"top_freq_residency_x1000\"") / 10.0);
    printf("深睡: 成功=%lld 失败=%lld (本轮增量 +%lld / 失败 +%lld)\n",
           find_num_val(resp, "\"suspend_success\""),
           find_num_val(resp, "\"suspend_fail\""),
           find_num_val(resp, "\"susp_ok_delta\""),
           find_num_val(resp, "\"susp_fail_delta\""));
    if (dev[0] != '\0' || wsrc[0] != '\0') {
        printf("上次失败设备: %s   失败唤醒源: %s\n", dev, wsrc);
    }
    printf("结温: %.2f °C\n",
           (double)find_num_val(resp, "\"temp_mc\"") / 1000.0);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 新增: idle 空闲与深睡统计                                            */
/* ------------------------------------------------------------------ */

static int cmd_idle(const struct lpos_config *cfg, int nargs, char **args)
{
    static char snap[16384];
    static char cycles[8192];
    long long n = 8;
    const char *cur;
    char obj[1024];
    int rows = 0;
    int i;

    for (i = 0; i < nargs; i++) {
        long long v = parse_count(args[i], -1LL, 1, 32);
        if (v >= 0) {
            n = v;
        }
    }

    int rc = lpos_ipc_request(cfg->telemetryd_sock, "SNAPSHOT", snap, sizeof(snap), 2000);
    if (rc != 0) {
        fprintf(stderr, "错误: 无法连接 lpos_telemetryd (%s, %s, rc=%d)\n",
                cfg->telemetryd_sock, ipc_err_str(rc), rc);
        return 1;
    }
    snprintf(cycles, sizeof(cycles), "SLEEP_CYCLES %lld", n);
    (void)lpos_ipc_request(cfg->telemetryd_sock, cycles, cycles, sizeof(cycles), 2000);

    printf("=== 空闲 / 深睡统计 ===\n");
    printf("OP-TEE 深睡: 成功=%lld  失败=%lld  累计周期=%lld\n",
           find_num_val(snap, "\"suspend_success\""),
           find_num_val(snap, "\"suspend_fail\""),
           find_num_val(snap, "\"sleep_cycles\""));
    printf("当前负载   : %.1f%%   主频=%lld kHz   可用内存=%lld KB\n",
           (double)find_num_val(snap, "\"cpu_util_x10\"") / 10.0,
           find_num_val(snap, "\"cpu_freq_khz\""),
           find_num_val(snap, "\"mem_avail_kb\""));

    printf("\n最近 %lld 次深睡记录:\n", n);
    printf("  %-6s %-10s %-10s %-10s %-10s %s\n",
           "序号", "时长ms", "结果", "成功", "失败", "采样排空");
    cur = json_array_start(cycles, "\"cycles\"");
    while (cur != NULL && json_array_next(&cur, obj, sizeof(obj))) {
        printf("  %-6lld %-10lld %-10lld %-10lld %-10lld %lld\n",
               find_num_val(obj, "\"seq\""),
               find_num_val(obj, "\"duration_ms\""),
               find_num_val(obj, "\"result\""),
               find_num_val(obj, "\"susp_ok\""),
               find_num_val(obj, "\"susp_fail\""),
               find_num_val(obj, "\"drained\""));
        rows++;
    }
    if (rows == 0) {
        printf("  (暂无深睡记录)\n");
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 新增: watch 实时采样曲线                                             */
/* ------------------------------------------------------------------ */

static volatile sig_atomic_t g_watch_stop = 0;

static void watch_sig_handler(int sig)
{
    (void)sig;
    g_watch_stop = 1;
}

static int cmd_watch(const struct lpos_config *cfg, int nargs, char **args)
{
    double interval_s = 1.0;
    long long count = 0;   /* 0 = 无限直到 Ctrl-C */
    int raw_json = 0;
    long long seen = 0;
    int i;
    static uint64_t prev_idle_j = 0U, prev_total_j = 0U;
    static int have_prev_stat = 0;

    for (i = 0; i < nargs; i++) {
        if (strcmp(args[i], "--json") == 0) {
            raw_json = 1;
        } else if (strcmp(args[i], "--interval") == 0 && i + 1 < nargs) {
            char *endp = NULL;
            double v = strtod(args[++i], &endp);
            if (endp != args[i] && v >= 0.1) {
                interval_s = (v > 10.0) ? 10.0 : v;
            }
        } else if (strcmp(args[i], "--count") == 0 && i + 1 < nargs) {
            long long v = parse_count(args[++i], 0LL, 0, 100000LL);
            if (v >= 0) {
                count = v;
            }
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = watch_sig_handler;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    printf("=== 实时采样曲线 (间隔 %.1fs, %s; Ctrl-C 停止) ===\n",
           interval_s, count > 0 ? "固定次数" : "持续");
    if (!raw_json) {
        printf("  %-12s %-10s %-8s %-9s %-9s %-8s %s\n",
               "相对秒", "频率kHz", "负载%", "温度°C", "功耗mW", "核数", "调频器");
    }

    while (!g_watch_stop) {
        static char snap[16384];
        int rc = lpos_ipc_request(cfg->telemetryd_sock, "SNAPSHOT", snap, sizeof(snap), 1500);
        long long freq, util_x10, temp_mc, pw, cores, boot_ms;
        double temp_c, util;
        char gov[32];

        if (rc == 0) {
            freq     = find_num_val(snap, "\"cpu_freq_khz\"");
            util_x10 = find_num_val(snap, "\"cpu_util_x10\"");
            temp_mc  = find_num_val(snap, "\"temp_mc\"");
            pw       = find_num_val(snap, "\"power_mw_est\"");
            cores    = find_num_val(snap, "\"cpu_online_cnt\"");
            boot_ms  = find_num_val(snap, "\"boot_ms\"");
            find_str_val(snap, "\"governor\"", gov, sizeof(gov));
        } else {
            /* 守护进程离线时回退直接读 sysfs / proc, 保证 watch 仍可用于本机诊断 */
            int64_t v = 0;
            uint64_t idle_j = 0U, total_j = 0U;
            freq = util_x10 = pw = cores = boot_ms = 0;
            temp_mc = 0;
            gov[0] = '\0';
            if (lpos_read_i64("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", &v) == 0) {
                freq = v;
            }
            if (lpos_read_i64("/sys/class/thermal/thermal_zone0/temp", &v) == 0) {
                temp_mc = v;
            }
            (void)lpos_read_str("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor",
                                gov, sizeof(gov));
            /* /proc/stat 两次采样差分估算聚合利用率 (0..1000) */
            if (read_proc_stat_jiffies(&idle_j, &total_j) == 0 && have_prev_stat &&
                total_j > prev_total_j) {
                double idle_d = (double)(idle_j - prev_idle_j);
                double total_d = (double)(total_j - prev_total_j);
                double util_pct = 1.0 - idle_d / total_d;
                if (util_pct < 0.0) util_pct = 0.0;
                if (util_pct > 1.0) util_pct = 1.0;
                util_x10 = (long long)(util_pct * 1000.0);
            }
            prev_idle_j = idle_j;
            prev_total_j = total_j;
            have_prev_stat = 1;
        }
        util  = (double)util_x10 / 10.0;
        temp_c = (double)temp_mc / 1000.0;

        if (raw_json) {
            printf("{\"t_ms\":%lld,\"freq_khz\":%lld,\"util_pct\":%.1f,"
                   "\"temp_c\":%.2f,\"power_mw\":%lld,\"cores\":%lld,\"governor\":\"%s\"}\n",
                   boot_ms, freq, util, temp_c, pw, cores, gov[0] ? gov : "offline");
        } else {
            printf("  %-12.1f %-10lld %-8.1f %-9.2f %-9lld %-8lld %s\n",
                   (double)boot_ms / 1000.0, freq, util, temp_c, pw, cores,
                   gov[0] ? gov : "离线");
        }
        fflush(stdout);

        seen++;
        if (count > 0 && seen >= count) {
            break;
        }
        /* 分片睡眠, 便于及时响应 Ctrl-C */
        {
            long long total_ms = (long long)(interval_s * 1000.0);
            long long slept = 0;
            while (slept < total_ms && !g_watch_stop) {
                long long step = total_ms - slept;
                if (step > 200) step = 200;
                usleep((useconds_t)step * 1000U);
                slept += step;
            }
        }
    }
    printf("\n=== 采样结束, 共 %lld 个样本 ===\n", seen);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 新增: top 进程能耗归因面板                                           */
/* ------------------------------------------------------------------ */

static int cmd_top(const struct lpos_config *cfg, int nargs, char **args)
{
    static char resp[16384];
    long long n = 12;
    char req[64];
    const char *cur;
    char obj[1024];
    int rows = 0;
    int i;

    for (i = 0; i < nargs; i++) {
        long long v = parse_count(args[i], -1LL, 1, 64);
        if (v >= 0) {
            n = v;
        }
    }

    snprintf(req, sizeof(req), "BATTERYSTATS TOP %lld", n);
    int rc = lpos_ipc_request(cfg->telemetryd_sock, req, resp, sizeof(resp), 2500);
    if (rc != 0) {
        fprintf(stderr, "错误: 无法连接 lpos_telemetryd (%s, %s, rc=%d)\n",
                cfg->telemetryd_sock, ipc_err_str(rc), rc);
        return 1;
    }

    printf("=== 进程级能耗归因 (类 BatteryStats) ===\n");
    printf("  总能耗=%.2f mJ   CPU能耗=%.2f mJ   空闲能耗=%.2f mJ\n",
           find_double_val(resp, "\"total_energy_mj\""),
           find_double_val(resp, "\"cpu_energy_mj\""),
           find_double_val(resp, "\"idle_energy_mj\""));
    printf("  %-8s %-20s %-10s %-8s %-10s %s\n",
           "PID", "进程", "CPU ms", "CPU%", "能耗mJ", "占比%");
    cur = json_array_start(resp, "\"procs\"");
    while (cur != NULL && json_array_next(&cur, obj, sizeof(obj))) {
        char comm[32];
        find_str_val(obj, "\"comm\"", comm, sizeof(comm));
        printf("  %-8lld %-20s %-10lld %-8.1f %-10.2f %.1f\n",
               find_num_val(obj, "\"pid\""),
               comm,
               find_num_val(obj, "\"cpu_ms\""),
               find_double_val(obj, "\"cpu_pct\""),
               find_double_val(obj, "\"energy_mj\""),
               find_double_val(obj, "\"share_pct\""));
        rows++;
    }
    if (rows == 0) {
        printf("  (暂无进程能耗统计)\n");
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 主分发                                                              */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    struct lpos_config cfg;
    const char *cfg_path = "/userdata/lpos/etc/lpos.conf";
    int idx = 1;
    char req[256];

    if (argc < 2) {
        print_usage();
        return 1;
    }
    if ((strcmp(argv[idx], "-c") == 0 || strcmp(argv[idx], "--config") == 0)) {
        if (idx + 1 >= argc) {
            fprintf(stderr, "错误: 缺少配置文件路径\n");
            print_usage();
            return 2;
        }
        cfg_path = argv[idx + 1];
        idx += 2;
    }
    if (idx >= argc) {
        print_usage();
        return 1;
    }

    if (strcmp(argv[idx], "-h") == 0 || strcmp(argv[idx], "--help") == 0) {
        print_usage();
        return 0;
    }

    if (lpos_config_load(cfg_path, &cfg) != 0) {
        lpos_config_defaults(&cfg);
    }

    /* 新增只读诊断命令 */
    if (strcmp(argv[idx], "power") == 0) {
        return cmd_power(&cfg, argc - idx - 1, &argv[idx + 1]);
    }
    if (strcmp(argv[idx], "wakeup") == 0) {
        return cmd_wakeup(&cfg, argc - idx - 1, &argv[idx + 1]);
    }
    if (strcmp(argv[idx], "powercap") == 0) {
        return cmd_powercap(&cfg, argc - idx - 1, &argv[idx + 1]);
    }
    if (strcmp(argv[idx], "wakeup-stats") == 0) {
        return cmd_wakeup_stats(&cfg);
    }
    if (strcmp(argv[idx], "evidence") == 0) {
        return cmd_evidence(&cfg);
    }
    if (strcmp(argv[idx], "idle") == 0) {
        return cmd_idle(&cfg, argc - idx - 1, &argv[idx + 1]);
    }
    if (strcmp(argv[idx], "watch") == 0) {
        return cmd_watch(&cfg, argc - idx - 1, &argv[idx + 1]);
    }
    if (strcmp(argv[idx], "top") == 0) {
        return cmd_top(&cfg, argc - idx - 1, &argv[idx + 1]);
    }

    if (strcmp(argv[idx], "status") == 0) {
        return cmd_status_pretty(&cfg);
    }
    if (strcmp(argv[idx], "json") == 0) {
        return send_and_print(cfg.telemetryd_sock, "SNAPSHOT", 2000);
    }
    if (strcmp(argv[idx], "history") == 0) {
        long long n = (idx + 1 < argc)
                      ? parse_count(argv[idx + 1], 60LL, 1, 300) : 60LL;
        if (n < 0) {
            fprintf(stderr, "错误: history 参数必须是 1..300 的整数: %s\n", argv[idx + 1]);
            return 2;
        }
        snprintf(req, sizeof(req), "HISTORY %lld", n);
        return send_and_print(cfg.telemetryd_sock, req, 3000);
    }
    if (strcmp(argv[idx], "events") == 0) {
        long long n = (idx + 1 < argc)
                      ? parse_count(argv[idx + 1], 32LL, 1, 64) : 32LL;
        if (n < 0) {
            fprintf(stderr, "错误: events 参数必须是 1..64 的整数: %s\n", argv[idx + 1]);
            return 2;
        }
        snprintf(req, sizeof(req), "EVENTS %lld", n);
        return send_and_print(cfg.telemetryd_sock, req, 3000);
    }
    if (strcmp(argv[idx], "sleeps") == 0) {
        long long n = (idx + 1 < argc)
                      ? parse_count(argv[idx + 1], 16LL, 1, 32) : 16LL;
        if (n < 0) {
            fprintf(stderr, "错误: sleeps 参数必须是 1..32 的整数: %s\n", argv[idx + 1]);
            return 2;
        }
        snprintf(req, sizeof(req), "SLEEP_CYCLES %lld", n);
        return send_and_print(cfg.telemetryd_sock, req, 3000);
    }
    if (strcmp(argv[idx], "m0-samples") == 0) {
        long long n = (idx + 1 < argc)
                      ? parse_count(argv[idx + 1], 32LL, 1, 64) : 32LL;
        if (n < 0) {
            fprintf(stderr, "错误: m0-samples 参数必须是 1..64 的整数: %s\n", argv[idx + 1]);
            return 2;
        }
        snprintf(req, sizeof(req), "M0_SAMPLES %lld", n);
        return send_and_print(cfg.telemetryd_sock, req, 3000);
    }
    if (strcmp(argv[idx], "tsdb") == 0) {
        return send_and_print(cfg.telemetryd_sock, "TSDB_STATS", 2000);
    }
    if (strcmp(argv[idx], "profile") == 0) {
        if (idx + 1 >= argc) {
            fprintf(stderr, "错误: profile 缺少档位参数 (PERFORMANCE|BALANCED|ECO|AUTO_DOZE)\n");
            return 2;
        }
        snprintf(req, sizeof(req), "PROFILE %s", argv[idx + 1]);
        return send_and_print(cfg.powerd_sock, req, 2000);
    }
    if (strcmp(argv[idx], "gov") == 0) {
        if (idx + 1 >= argc) {
            fprintf(stderr, "错误: gov 缺少调频器参数\n");
            return 2;
        }
        snprintf(req, sizeof(req), "GOV %s", argv[idx + 1]);
        return send_and_print(cfg.powerd_sock, req, 2000);
    }
    if (strcmp(argv[idx], "bench") == 0 && idx + 1 < argc) {
        if (strcmp(argv[idx + 1], "begin") == 0) {
            const char *mode = (idx + 2 < argc) ? argv[idx + 2] : "bench";
            const char *tmo  = (idx + 3 < argc) ? argv[idx + 3] : "120000";
            const char *pid  = (idx + 4 < argc) ? argv[idx + 4] : "0";
            snprintf(req, sizeof(req), "BENCH BEGIN %s %s %s", mode, tmo, pid);
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        if (strcmp(argv[idx + 1], "check") == 0 && idx + 2 < argc) {
            snprintf(req, sizeof(req), "BENCH CHECK %s", argv[idx + 2]);
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        if (strcmp(argv[idx + 1], "end") == 0) {
            if (idx + 2 < argc) {
                snprintf(req, sizeof(req), "BENCH END %s", argv[idx + 2]);
            } else {
                snprintf(req, sizeof(req), "BENCH END");
            }
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        fprintf(stderr, "错误: bench 子命令必须是 begin|check|end\n");
        return 2;
    }
    if (strcmp(argv[idx], "wakelock") == 0 && idx + 1 < argc) {
        if (strcmp(argv[idx + 1], "acquire") == 0 && idx + 2 < argc) {
            if (idx + 3 < argc) {
                snprintf(req, sizeof(req), "WAKELOCK ACQUIRE %s %s", argv[idx + 2], argv[idx + 3]);
            } else {
                snprintf(req, sizeof(req), "WAKELOCK ACQUIRE %s 0", argv[idx + 2]);
            }
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        if (strcmp(argv[idx + 1], "release") == 0 && idx + 2 < argc) {
            snprintf(req, sizeof(req), "WAKELOCK RELEASE %s", argv[idx + 2]);
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        if (strcmp(argv[idx + 1], "list") == 0) {
            return send_and_print(cfg.powerd_sock, "WAKELOCK LIST", 2000);
        }
        fprintf(stderr, "错误: wakelock 子命令必须是 acquire|release|list\n");
        return 2;
    }
    if (strcmp(argv[idx], "audit") == 0) {
        return send_and_print(cfg.powerd_sock, "AUDIT", 2000);
    }
    if (strcmp(argv[idx], "sleep") == 0) {
        if (idx + 2 < argc) {
            snprintf(req, sizeof(req), "SLEEP %s %s", argv[idx + 1], argv[idx + 2]);
        } else if (idx + 1 < argc) {
            snprintf(req, sizeof(req), "SLEEP %s", argv[idx + 1]);
        } else {
            snprintf(req, sizeof(req), "SLEEP");
        }
        return send_and_print(cfg.powerd_sock, req, 30000);
    }
    if (strcmp(argv[idx], "ftrace") == 0 && idx + 1 < argc) {
        if (strcmp(argv[idx + 1], "start") == 0) {
            return send_and_print(cfg.powerd_sock, "FTRACE START", 2000);
        }
        if (strcmp(argv[idx + 1], "stop") == 0) {
            return send_and_print(cfg.powerd_sock, "FTRACE STOP", 2000);
        }
        fprintf(stderr, "错误: ftrace 子命令必须是 start|stop\n");
        return 2;
    }
    if (strcmp(argv[idx], "doze") == 0) {
        if (idx + 1 >= argc || strcmp(argv[idx + 1], "status") == 0) {
            return send_and_print(cfg.powerd_sock, "DOZE STATUS", 2000);
        }
        if (strcmp(argv[idx + 1], "config") == 0 && idx + 3 < argc) {
            if (idx + 6 < argc) {
                snprintf(req, sizeof(req), "DOZE CONFIG %s %s %s %s %s",
                         argv[idx + 2], argv[idx + 3], argv[idx + 4],
                         argv[idx + 5], argv[idx + 6]);
            } else if (idx + 4 < argc) {
                snprintf(req, sizeof(req), "DOZE CONFIG %s %s %s",
                         argv[idx + 2], argv[idx + 3], argv[idx + 4]);
            } else {
                snprintf(req, sizeof(req), "DOZE CONFIG %s %s 5000",
                         argv[idx + 2], argv[idx + 3]);
            }
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        fprintf(stderr, "错误: doze 子命令必须是 status|config\n");
        return 2;
    }
    if (strcmp(argv[idx], "job") == 0 && idx + 1 < argc) {
        const char *sub = argv[idx + 1];
        if (strcmp(sub, "list") == 0)  return send_and_print(cfg.powerd_sock, "JOB LIST", 2000);
        if (strcmp(sub, "stats") == 0) return send_and_print(cfg.powerd_sock, "JOB STATS", 2000);
        if (strcmp(sub, "run") == 0)   return send_and_print(cfg.powerd_sock, "JOB RUN_DUE", 3000);
        if (strcmp(sub, "reset") == 0) return send_and_print(cfg.powerd_sock, "JOB RESET", 2000);
        if (strcmp(sub, "del") == 0 && idx + 2 < argc) {
            snprintf(req, sizeof(req), "JOB DEL %s", argv[idx + 2]);
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        if (strcmp(sub, "add") == 0 && idx + 3 < argc) {
            if (idx + 5 < argc) {
                snprintf(req, sizeof(req), "JOB ADD %s %s %s %s",
                         argv[idx + 2], argv[idx + 3], argv[idx + 4], argv[idx + 5]);
            } else if (idx + 4 < argc) {
                snprintf(req, sizeof(req), "JOB ADD %s %s %s",
                         argv[idx + 2], argv[idx + 3], argv[idx + 4]);
            } else {
                snprintf(req, sizeof(req), "JOB ADD %s %s",
                         argv[idx + 2], argv[idx + 3]);
            }
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        fprintf(stderr, "错误: job 子命令必须是 add|del|list|stats|run|reset\n");
        return 2;
    }
    if (strcmp(argv[idx], "batterystats") == 0) {
        if (idx + 1 >= argc) {
            return send_and_print(cfg.telemetryd_sock, "BATTERYSTATS TOP 12", 2500);
        }
        if (strcmp(argv[idx + 1], "top") == 0) {
            long long n = (idx + 2 < argc)
                          ? parse_count(argv[idx + 2], 12LL, 1, 64) : 12LL;
            if (n < 0) {
                fprintf(stderr, "错误: batterystats top 参数必须是 1..64 的整数: %s\n", argv[idx + 2]);
                return 2;
            }
            snprintf(req, sizeof(req), "BATTERYSTATS TOP %lld", n);
            return send_and_print(cfg.telemetryd_sock, req, 2500);
        }
        if (strcmp(argv[idx + 1], "pid") == 0 && idx + 2 < argc) {
            snprintf(req, sizeof(req), "BATTERYSTATS PID %s", argv[idx + 2]);
            return send_and_print(cfg.telemetryd_sock, req, 2000);
        }
        if (strcmp(argv[idx + 1], "reset") == 0) {
            return send_and_print(cfg.telemetryd_sock, "BATTERYSTATS RESET", 2000);
        }
    }
    if (strcmp(argv[idx], "diag") == 0) {
        if (idx + 1 < argc && strcmp(argv[idx + 1], "reset") == 0) {
            return send_and_print(cfg.telemetryd_sock, "DIAG RESET", 2000);
        }
        return send_and_print(cfg.telemetryd_sock, "DIAG STATUS", 2500);
    }
    if (strcmp(argv[idx], "blackbox") == 0) {
        if (idx + 1 >= argc || strcmp(argv[idx + 1], "list") == 0) {
            return send_and_print(cfg.telemetryd_sock, "BLACKBOX LIST", 2500);
        }
        if (strcmp(argv[idx + 1], "show") == 0) {
            if (idx + 2 < argc) {
                snprintf(req, sizeof(req), "BLACKBOX SHOW %s", argv[idx + 2]);
            } else {
                snprintf(req, sizeof(req), "BLACKBOX SHOW 0");
            }
            return send_and_print(cfg.telemetryd_sock, req, 3000);
        }
        if (strcmp(argv[idx + 1], "capture") == 0) {
            if (idx + 2 < argc) {
                snprintf(req, sizeof(req), "BLACKBOX CAPTURE %s", argv[idx + 2]);
            } else {
                snprintf(req, sizeof(req), "BLACKBOX CAPTURE MANUAL");
            }
            return send_and_print(cfg.telemetryd_sock, req, 3000);
        }
    }
    if (strcmp(argv[idx], "calibrate") == 0 && idx + 2 < argc) {
        char tmp_resp[256];
        int p_rc;
        snprintf(req, sizeof(req), "CALIBRATE %s %s", argv[idx + 1], argv[idx + 2]);
        /* 先同步 powerd 内置模型; 失败不阻断 telemetryd 侧校准, 仅在 stderr 提示 */
        p_rc = lpos_ipc_request(cfg.powerd_sock, req, tmp_resp, sizeof(tmp_resp), 2000);
        if (p_rc != 0) {
            fprintf(stderr, "警告: powerd 校准未生效 (%s, rc=%d); 继续同步 telemetryd\n",
                    ipc_err_str(p_rc), p_rc);
        }
        return send_and_print(cfg.telemetryd_sock, req, 2000);
    }
    if (strcmp(argv[idx], "devpm") == 0) {
        if (idx + 1 >= argc || strcmp(argv[idx + 1], "list") == 0) {
            return send_and_print(cfg.powerd_sock, "DEVPM LIST", 2500);
        }
        if (strcmp(argv[idx + 1], "set") == 0 && idx + 3 < argc) {
            snprintf(req, sizeof(req), "DEVPM SET %s %s", argv[idx + 2], argv[idx + 3]);
            return send_and_print(cfg.powerd_sock, req, 2500);
        }
        if (strcmp(argv[idx + 1], "wakeup") == 0 && idx + 3 < argc) {
            snprintf(req, sizeof(req), "DEVPM WAKEUP %s %s", argv[idx + 2], argv[idx + 3]);
            return send_and_print(cfg.powerd_sock, req, 2500);
        }
        if (strcmp(argv[idx + 1], "eth-autodown") == 0 && idx + 2 < argc) {
            snprintf(req, sizeof(req), "DEVPM ETH_AUTODOWN %s", argv[idx + 2]);
            return send_and_print(cfg.powerd_sock, req, 2500);
        }
    }
    if (strcmp(argv[idx], "m0") == 0 && idx + 1 < argc) {
        const char *sub = argv[idx + 1];
        if (strcmp(sub, "ping") == 0)      return send_and_print(cfg.powerd_sock, "M0 PING", 2000);
        if (strcmp(sub, "stats") == 0)     return send_and_print(cfg.powerd_sock, "M0 STATS", 2000);
        if (strcmp(sub, "pulse") == 0)     return send_and_print(cfg.powerd_sock, "M0 PULSE", 2000);
        if (strcmp(sub, "batch") == 0)     return send_and_print(cfg.powerd_sock, "M0 BATCH", 3000);
        if (strcmp(sub, "rst") == 0)        return send_and_print(cfg.powerd_sock, "M0 RST", 2000);
        if (strcmp(sub, "shmem") == 0)      return send_and_print(cfg.powerd_sock, "M0 SHMEM", 2000);
        if (strcmp(sub, "cfg") == 0 && idx + 3 < argc) {
            snprintf(req, sizeof(req), "M0 CFG %s %s", argv[idx + 2], argv[idx + 3]);
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        if (strcmp(sub, "arm") == 0 && idx + 2 < argc) {
            snprintf(req, sizeof(req), "M0 ARM %s", argv[idx + 2]);
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        if (strcmp(sub, "simalert") == 0) {
            if (idx + 2 < argc) {
                snprintf(req, sizeof(req), "M0 SIMALERT %s", argv[idx + 2]);
            } else {
                snprintf(req, sizeof(req), "M0 SIMALERT");
            }
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
    }
    if (strcmp(argv[idx], "fault") == 0 && idx + 1 < argc) {
        const char *sub = argv[idx + 1];
        if (strcmp(sub, "leak") == 0) {
            if (idx + 2 < argc) {
                snprintf(req, sizeof(req), "FAULT LEAK %s", argv[idx + 2]);
            } else {
                snprintf(req, sizeof(req), "FAULT LEAK");
            }
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        if (strcmp(sub, "thermal") == 0) {
            if (idx + 2 < argc) {
                snprintf(req, sizeof(req), "FAULT THERMAL %s", argv[idx + 2]);
            } else {
                snprintf(req, sizeof(req), "FAULT THERMAL");
            }
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        if (strcmp(sub, "m0alert") == 0) {
            if (idx + 2 < argc) {
                snprintf(req, sizeof(req), "FAULT M0ALERT %s", argv[idx + 2]);
            } else {
                snprintf(req, sizeof(req), "FAULT M0ALERT");
            }
            return send_and_print(cfg.powerd_sock, req, 2000);
        }
        if (strcmp(sub, "clear") == 0) {
            return send_and_print(cfg.powerd_sock, "FAULT CLEAR", 2000);
        }
    }

    print_usage();
    return 1;
}
