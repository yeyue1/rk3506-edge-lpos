/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Dynamic Peripheral Runtime PM, Ethernet & Multi-Wakeup Manager
 * Coordinates real Linux /sys/devices/.../power/{control,runtime_status,wakeup},
 * USB Host autosuspend, and GMAC0 Ethernet PHY/EEE/link policy across power profiles.
 */
#ifndef LPOS_DEV_PM_H
#define LPOS_DEV_PM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DEVPM_MAX_DEVS (20U)

struct lpos_pm_device {
    int      present;
    char     id[24];
    char     label_zh[48];
    char     sysfs_dir[160];
    char     wakeup_path[192];
    int      has_runtime_pm;
    int      has_wakeup;
    int      is_net;
    int      is_usb_host;
    char     control[16];        /* "auto" | "on" | "n/a" */
    char     runtime_status[20]; /* "active" | "suspended" | "unsupported" */
    uint64_t susp_time_ms;
    uint64_t act_time_ms;
    double   residency_pct;
    char     wakeup_state[16];   /* "enabled" | "disabled" | "n/a" */
    int      autosuspend_ms;
    /* Ethernet-specific telemetry (valid when is_net == 1) */
    int      net_up;
    int      net_carrier; /* -1 = unknown/read error, 0 = disconnected, 1 = linked */
    int      net_speed_mbps;
    int      net_eee_enabled;
    uint32_t net_wol_supported;
    uint32_t net_wol_opts;
    char     net_ip[32];
};

struct lpos_dev_pm {
    struct lpos_pm_device devs[DEVPM_MAX_DEVS];
    size_t                dev_cnt;
    uint32_t              usb_host_attached;
    int                   eth_eco_autodown; /* 1 = auto-down eth0 in ECO when carrier==0 */
    int                   eth_autodown_by_us; /* 1 = port was downed by lpos_powerd (not user) */
    uint32_t              eth_no_carrier_ticks;
    int                   usb_wakeup_en;
    int                   uart_wakeup_en;
    uint32_t              policy_applies;
};

void   dev_pm_init(struct lpos_dev_pm *pm);
void   dev_pm_refresh(struct lpos_dev_pm *pm);
int    dev_pm_tick(struct lpos_dev_pm *pm, int power_state, int profile);
void   dev_pm_apply_policy(struct lpos_dev_pm *pm, int power_state, int profile);
int    dev_pm_set_control(struct lpos_dev_pm *pm, const char *dev_id, const char *mode);
int    dev_pm_set_wakeup(struct lpos_dev_pm *pm, const char *dev_id, int enable);
size_t dev_pm_format_json(const struct lpos_dev_pm *pm, int m0_online, char *buf, size_t cap);

/* Pure unit-testable helpers */
double      dev_pm_calc_residency_pct(uint64_t susp_ms, uint64_t act_ms);
const char *dev_pm_target_control(int power_state, int profile);
int         dev_pm_target_usb_autosuspend_ms(int power_state, int profile);
/*
 * Unified debounced Ethernet policy decision:
 *   Returns -1 to auto-down eth0, +1 to auto-restore eth0, 0 for no link change.
 *   Never treats net_carrier < 0 (unknown/read error) as disconnected, and never
 *   auto-restores a port that was manually downed by the user.
 */
int         dev_pm_eval_eth_policy(struct lpos_dev_pm *pm, int power_state,
                                   int net_up, int net_carrier, int is_periodic_tick);

#ifdef __cplusplus
}
#endif

#endif /* LPOS_DEV_PM_H */
