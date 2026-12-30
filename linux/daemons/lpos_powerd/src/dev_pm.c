/* SPDX-License-Identifier: MIT */
#include "dev_pm.h"
#include "lpos_core.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* Match enum lpos_power_state / enum lpos_profile numeric IDs without circular include */
#define DEVPM_ST_ACTIVE           0
#define DEVPM_ST_ECO              1
#define DEVPM_ST_DEEP_DOZE        2
#define DEVPM_ST_THERMAL_THROTTLE 3
#define DEVPM_ST_IDLE_PENDING     4
#define DEVPM_ST_MAINTENANCE      5

#define DEVPM_PR_PERFORMANCE      0
#define DEVPM_PR_BALANCED         1
#define DEVPM_PR_ECO              2
#define DEVPM_PR_AUTO_DOZE        3

static int path_exists(const char *p)
{
    struct stat st;
    return (p && p[0] != '\0' && stat(p, &st) == 0) ? 1 : 0;
}

static int find_platform_substr(const char *substr, char *out, size_t cap)
{
    DIR *d = opendir("/sys/devices/platform");
    struct dirent *de;

    if (!d) {
        return -1;
    }
    while ((de = readdir(d)) != NULL) {
        if (strstr(de->d_name, substr) != NULL) {
            snprintf(out, cap, "/sys/devices/platform/%.120s", de->d_name);
            closedir(d);
            return 0;
        }
    }
    closedir(d);
    return -1;
}

static void add_device(struct lpos_dev_pm *pm,
                       const char *id, const char *label_zh,
                       const char *sysfs_dir, const char *wakeup_override,
                       int is_net, int is_usb_host)
{
    struct lpos_pm_device *dev;
    char pbuf[224];

    if (!pm || pm->dev_cnt >= DEVPM_MAX_DEVS) {
        return;
    }
    dev = &pm->devs[pm->dev_cnt++];
    memset(dev, 0, sizeof(*dev));
    snprintf(dev->id, sizeof(dev->id), "%s", id);
    snprintf(dev->label_zh, sizeof(dev->label_zh), "%s", label_zh);
    dev->is_net      = is_net;
    dev->is_usb_host = is_usb_host;
    dev->autosuspend_ms = -1;
    snprintf(dev->control, sizeof(dev->control), "n/a");
    snprintf(dev->runtime_status, sizeof(dev->runtime_status), "unsupported");
    snprintf(dev->wakeup_state, sizeof(dev->wakeup_state), "n/a");

    if (sysfs_dir && sysfs_dir[0] != '\0' && path_exists(sysfs_dir)) {
        dev->present = 1;
        snprintf(dev->sysfs_dir, sizeof(dev->sysfs_dir), "%s", sysfs_dir);
        snprintf(pbuf, sizeof(pbuf), "%.155s/power/control", dev->sysfs_dir);
        dev->has_runtime_pm = path_exists(pbuf);
    }
    if (wakeup_override && wakeup_override[0] != '\0' && path_exists(wakeup_override)) {
        snprintf(dev->wakeup_path, sizeof(dev->wakeup_path), "%s", wakeup_override);
        dev->has_wakeup = 1;
        dev->present = 1;
    } else if (dev->sysfs_dir[0] != '\0') {
        snprintf(pbuf, sizeof(pbuf), "%.155s/power/wakeup", dev->sysfs_dir);
        if (path_exists(pbuf)) {
            snprintf(dev->wakeup_path, sizeof(dev->wakeup_path), "%.185s", pbuf);
            dev->has_wakeup = 1;
        }
    }
}

/* Ethernet ioctl helpers (uses kernel CONFIG_STMMAC_ETHTOOL=y directly without external binary) */
static int eth_set_up(const char *ifname, int up)
{
    int fd;
    struct ifreq ifr;

    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -errno;
    }
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (up) {
        ifr.ifr_flags |= (short)(IFF_UP | IFF_RUNNING);
    } else {
        ifr.ifr_flags &= (short)(~IFF_UP);
    }
    if (ioctl(fd, SIOCSIFFLAGS, &ifr) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    close(fd);
    return 0;
}

static void eth_query_details(struct lpos_pm_device *dev, const char *ifname)
{
    int fd;
    struct ifreq ifr;
    struct ethtool_wolinfo wol;
    struct ethtool_eee eee;
    int64_t val = 0;
    char pbuf[128];

    dev->net_up            = 0;
    dev->net_carrier       = -1; /* unknown until sysfs read succeeds */
    dev->net_speed_mbps    = 0;
    dev->net_eee_enabled   = 0;
    dev->net_wol_supported = 0U;
    dev->net_wol_opts      = 0U;
    dev->net_ip[0]         = '\0';

    snprintf(pbuf, sizeof(pbuf), "/sys/class/net/%s/carrier", ifname);
    if (lpos_read_i64(pbuf, &val) == 0) {
        dev->net_carrier = (val > 0) ? 1 : 0;
    }
    snprintf(pbuf, sizeof(pbuf), "/sys/class/net/%s/speed", ifname);
    if (lpos_read_i64(pbuf, &val) == 0 && val > 0) {
        dev->net_speed_mbps = (int)val;
    }

    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return;
    }
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
        dev->net_up = (ifr.ifr_flags & IFF_UP) ? 1 : 0;
    }
    if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
        struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
        const char *ip = inet_ntoa(sin->sin_addr);
        if (ip) {
            snprintf(dev->net_ip, sizeof(dev->net_ip), "%s", ip);
        }
    }

    memset(&wol, 0, sizeof(wol));
    wol.cmd = ETHTOOL_GWOL;
    ifr.ifr_data = (caddr_t)&wol;
    if (ioctl(fd, SIOCETHTOOL, &ifr) == 0) {
        dev->net_wol_supported = wol.supported;
        dev->net_wol_opts      = wol.wolopts;
    }

    memset(&eee, 0, sizeof(eee));
    eee.cmd = ETHTOOL_GEEE;
    ifr.ifr_data = (caddr_t)&eee;
    if (ioctl(fd, SIOCETHTOOL, &ifr) == 0) {
        dev->net_eee_enabled = eee.eee_enabled ? 1 : 0;
    }
    close(fd);
}

static int eth_set_eee(const char *ifname, int enable)
{
    int fd;
    struct ifreq ifr;
    struct ethtool_eee eee;

    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -errno;
    }
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    memset(&eee, 0, sizeof(eee));
    eee.cmd = ETHTOOL_GEEE;
    ifr.ifr_data = (caddr_t)&eee;
    if (ioctl(fd, SIOCETHTOOL, &ifr) != 0) {
        close(fd);
        return -EOPNOTSUPP;
    }
    eee.cmd         = ETHTOOL_SEEE;
    eee.eee_enabled = enable ? 1U : 0U;
    if (ioctl(fd, SIOCETHTOOL, &ifr) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    close(fd);
    return 0;
}

static uint32_t apply_usb_bus_devices(const char *ctrl, int autosusp_ms, int wakeup_opt)
{
    DIR *d = opendir("/sys/bus/usb/devices");
    struct dirent *de;
    uint32_t attached = 0U;

    if (!d) {
        return 0U;
    }
    while ((de = readdir(d)) != NULL) {
        char pbuf[256];

        if (de->d_name[0] == '.' || strchr(de->d_name, ':') != NULL) {
            continue;
        }
        if (strncmp(de->d_name, "usb", 3) != 0) {
            attached++;
        }
        if (ctrl && ctrl[0] != '\0') {
            snprintf(pbuf, sizeof(pbuf), "/sys/bus/usb/devices/%.64s/power/control", de->d_name);
            (void)lpos_write_str(pbuf, ctrl);
        }
        if (autosusp_ms >= 0) {
            snprintf(pbuf, sizeof(pbuf), "/sys/bus/usb/devices/%.64s/power/autosuspend_delay_ms",
                     de->d_name);
            (void)lpos_write_i64(pbuf, (int64_t)autosusp_ms);
        }
        if (wakeup_opt >= 0) {
            snprintf(pbuf, sizeof(pbuf), "/sys/bus/usb/devices/%.64s/power/wakeup", de->d_name);
            if (path_exists(pbuf)) {
                (void)lpos_write_str(pbuf, wakeup_opt ? "enabled" : "disabled");
            }
        }
    }
    closedir(d);
    return attached;
}

void dev_pm_init(struct lpos_dev_pm *pm)
{
    char found[160];

    if (!pm) {
        return;
    }
    memset(pm, 0, sizeof(*pm));
    pm->eth_eco_autodown = 1;
    pm->usb_wakeup_en    = 1;
    pm->uart_wakeup_en   = 0;

    /* 1. GMAC0 RMII Ethernet (ff4c8000.ethernet) */
    found[0] = '\0';
    if (find_platform_substr("ethernet", found, sizeof(found)) != 0) {
        snprintf(found, sizeof(found), "/sys/devices/platform/ff4c8000.ethernet");
    }
    add_device(pm, "eth0", "GMAC0 以太网口 (RMII)", found, NULL, 1, 0);

    /* 2. USB2.0 Dual-Port PHY (Hardware Wakeup Source for USB0 + USB1) */
    add_device(pm, "usb2_phy", "USB2.0 PHY 硬件唤醒器",
               "/sys/devices/platform/ff2b0000.usb2-phy", NULL, 0, 0);

    /* 3. USB0 OTG/ADB Controller */
    add_device(pm, "usb_otg0", "USB0 OTG/ADB 控制器",
               "/sys/devices/platform/ff740000.usb", NULL, 0, 0);

    /* 4. USB1 Host Root Hub (real USB autosuspend + wakeup node under ff780000.usb) */
    found[0] = '\0';
    if (path_exists("/sys/devices/platform/ff780000.usb/usb1")) {
        snprintf(found, sizeof(found), "/sys/devices/platform/ff780000.usb/usb1");
    } else if (path_exists("/sys/devices/platform/ff780000.usb")) {
        snprintf(found, sizeof(found), "/sys/devices/platform/ff780000.usb");
    } else if (path_exists("/sys/devices/platform/ff700000.usb")) {
        snprintf(found, sizeof(found), "/sys/devices/platform/ff700000.usb");
    }
    add_device(pm, "usb_host1", "USB1 Host 外设接口 (usb1)", found, NULL, 0, 1);

    /* 5. UART0 Debug Console Wakeup (COM7 ttyFIQ0) */
    add_device(pm, "uart0", "UART0 调试串口 (COM7)",
               "/sys/devices/platform/fiq_debugger.0",
               "/sys/devices/platform/fiq_debugger.0/tty/ttyFIQ0/power/wakeup", 0, 0);

    /* 6. RGA2 2D Hardware Accelerator */
    found[0] = '\0';
    (void)find_platform_substr("rga", found, sizeof(found));
    add_device(pm, "rga2", "RGA2 2D 硬件加速器", found, NULL, 0, 0);

    /* 7. SDMMC Storage Controller */
    add_device(pm, "sdmmc", "SD/TF 卡控制器",
               "/sys/devices/platform/ff480000.mmc", NULL, 0, 0);

    /* 8. SPI-NAND Flash Controller */
    add_device(pm, "spi_nand", "SPI-NAND 闪存控制器",
               "/sys/devices/platform/ff488000.spi", NULL, 0, 0);

    /* 9. UART1 application serial (runtime PM managed; wakeup disabled by default) */
    found[0] = '\0';
    if (find_platform_substr("uart1", found, sizeof(found)) != 0) {
        snprintf(found, sizeof(found), "/sys/devices/platform/ff425000.uart");
    }
    add_device(pm, "uart1", "UART1 应用串口", found, NULL, 0, 0);

    /* 10. UART2 application serial */
    found[0] = '\0';
    if (find_platform_substr("uart2", found, sizeof(found)) != 0) {
        snprintf(found, sizeof(found), "/sys/devices/platform/ff426000.uart");
    }
    add_device(pm, "uart2", "UART2 应用串口", found, NULL, 0, 0);

    /* 11-13. I2C bus controllers (discovered by platform node name when present) */
    add_device(pm, "i2c0", "I2C0 总线控制器",
               "/sys/devices/platform/ff426000.i2c", NULL, 0, 0);
    add_device(pm, "i2c1", "I2C1 总线控制器",
               "/sys/devices/platform/ff427000.i2c", NULL, 0, 0);
    add_device(pm, "i2c2", "I2C2 总线控制器",
               "/sys/devices/platform/ff428000.i2c", NULL, 0, 0);

    /* 14. SARADC IIO controller (no runtime PM control node typically; telemetry only) */
    add_device(pm, "saradc", "SARADC 模数转换器",
               "/sys/bus/iio/devices/iio:device0", NULL, 0, 0);

    dev_pm_refresh(pm);
}

double dev_pm_calc_residency_pct(uint64_t susp_ms, uint64_t act_ms)
{
    uint64_t tot = susp_ms + act_ms;
    if (tot == 0ULL) {
        return 0.0;
    }
    return ((double)susp_ms * 100.0) / (double)tot;
}

const char *dev_pm_target_control(int power_state, int profile)
{
    if (power_state == DEVPM_ST_ACTIVE && profile == DEVPM_PR_PERFORMANCE) {
        return "on";
    }
    return "auto";
}

int dev_pm_target_usb_autosuspend_ms(int power_state, int profile)
{
    if (power_state == DEVPM_ST_ACTIVE && profile == DEVPM_PR_PERFORMANCE) {
        return 10000;
    }
    if (power_state == DEVPM_ST_ECO || power_state == DEVPM_ST_IDLE_PENDING ||
        power_state == DEVPM_ST_THERMAL_THROTTLE) {
        return 500;
    }
    return 2000;
}

void dev_pm_refresh(struct lpos_dev_pm *pm)
{
    size_t i;
    char pbuf[224];

    if (!pm) {
        return;
    }
    for (i = 0U; i < pm->dev_cnt; i++) {
        struct lpos_pm_device *dev = &pm->devs[i];
        int64_t val = 0;

        if (!dev->present) {
            continue;
        }
        if (dev->sysfs_dir[0] != '\0') {
            snprintf(pbuf, sizeof(pbuf), "%.155s/power/control", dev->sysfs_dir);
            if (lpos_read_str(pbuf, dev->control, sizeof(dev->control)) != 0) {
                snprintf(dev->control, sizeof(dev->control), "n/a");
            }
            snprintf(pbuf, sizeof(pbuf), "%.155s/power/runtime_status", dev->sysfs_dir);
            if (lpos_read_str(pbuf, dev->runtime_status, sizeof(dev->runtime_status)) != 0) {
                snprintf(dev->runtime_status, sizeof(dev->runtime_status), "unsupported");
            }
            snprintf(pbuf, sizeof(pbuf), "%.155s/power/runtime_suspended_time", dev->sysfs_dir);
            if (lpos_read_i64(pbuf, &val) == 0 && val >= 0) {
                dev->susp_time_ms = (uint64_t)val;
            }
            snprintf(pbuf, sizeof(pbuf), "%.155s/power/runtime_active_time", dev->sysfs_dir);
            if (lpos_read_i64(pbuf, &val) == 0 && val >= 0) {
                dev->act_time_ms = (uint64_t)val;
            }
            dev->residency_pct = dev_pm_calc_residency_pct(dev->susp_time_ms, dev->act_time_ms);

            snprintf(pbuf, sizeof(pbuf), "%.155s/power/autosuspend_delay_ms", dev->sysfs_dir);
            if (lpos_read_i64(pbuf, &val) == 0) {
                dev->autosuspend_ms = (int)val;
            }
        }
        if (dev->has_wakeup && dev->wakeup_path[0] != '\0') {
            if (lpos_read_str(dev->wakeup_path, dev->wakeup_state, sizeof(dev->wakeup_state)) != 0) {
                snprintf(dev->wakeup_state, sizeof(dev->wakeup_state), "n/a");
            }
            if (strcmp(dev->id, "usb2_phy") == 0) {
                pm->usb_wakeup_en = (strcmp(dev->wakeup_state, "enabled") == 0) ? 1 : 0;
            } else if (strcmp(dev->id, "uart0") == 0) {
                pm->uart_wakeup_en = (strcmp(dev->wakeup_state, "enabled") == 0) ? 1 : 0;
            }
        }
        if (dev->is_net) {
            eth_query_details(dev, "eth0");
        }
    }
    pm->usb_host_attached = apply_usb_bus_devices(NULL, -1, -1);
}

int dev_pm_eval_eth_policy(struct lpos_dev_pm *pm, int power_state,
                           int net_up, int net_carrier, int is_periodic_tick)
{
    int is_eco_like;

    if (!pm) {
        return 0;
    }
    is_eco_like = (power_state == DEVPM_ST_ECO ||
                   power_state == DEVPM_ST_IDLE_PENDING ||
                   power_state == DEVPM_ST_THERMAL_THROTTLE);

    if (!is_eco_like) {
        pm->eth_no_carrier_ticks = 0U;
        /* Only auto-restore eth0 if lpos_powerd itself previously auto-downed it! */
        if (!net_up && pm->eth_autodown_by_us) {
            return 1;
        }
        return 0;
    }

    if (!pm->eth_eco_autodown || !net_up) {
        pm->eth_no_carrier_ticks = 0U;
        return 0;
    }

    /* Tri-state carrier check: linked (1) OR unknown/read-error (-1) MUST reset debounce! */
    if (net_carrier != 0) {
        pm->eth_no_carrier_ticks = 0U;
        return 0;
    }

    /* Unified debounce path: NEVER down immediately on state switch; require 2 periodic ticks */
    if (!is_periodic_tick) {
        return 0;
    }
    pm->eth_no_carrier_ticks++;
    if (pm->eth_no_carrier_ticks >= 2U) {
        return -1;
    }
    return 0;
}

/*
 * Periodic tick (called every 3s from powerd_state_tick):
 * Refreshes Runtime PM telemetry and runs the SINGLE unified debounced Ethernet
 * policy (2 consecutive confirmed carrier==0 samples -> ~6s debounce before auto-down).
 * Returns 1 if eth0 was auto-downed on this tick, else 0.
 */
int dev_pm_tick(struct lpos_dev_pm *pm, int power_state, int profile)
{
    size_t i;
    int autodowned = 0;

    (void)profile;
    if (!pm) {
        return 0;
    }
    dev_pm_refresh(pm);

    for (i = 0U; i < pm->dev_cnt; i++) {
        struct lpos_pm_device *dev = &pm->devs[i];
        int action;
        if (!dev->present || !dev->is_net) {
            continue;
        }
        action = dev_pm_eval_eth_policy(pm, power_state, dev->net_up, dev->net_carrier, 1);
        if (action < 0) {
            if (eth_set_up("eth0", 0) == 0) {
                pm->eth_autodown_by_us   = 1;
                pm->eth_no_carrier_ticks = 0U;
                pm->policy_applies++;
                autodowned = 1;
                dev_pm_refresh(pm);
            }
        } else if (action > 0) {
            if (eth_set_up("eth0", 1) == 0) {
                pm->eth_autodown_by_us = 0;
                pm->policy_applies++;
                dev_pm_refresh(pm);
            }
        }
    }
    return autodowned;
}

void dev_pm_apply_policy(struct lpos_dev_pm *pm, int power_state, int profile)
{
    const char *ctrl = dev_pm_target_control(power_state, profile);
    int usb_ms       = dev_pm_target_usb_autosuspend_ms(power_state, profile);
    size_t i;
    char pbuf[224];

    if (!pm) {
        return;
    }
    for (i = 0U; i < pm->dev_cnt; i++) {
        struct lpos_pm_device *dev = &pm->devs[i];
        if (!dev->present) {
            continue;
        }
        if (dev->has_runtime_pm && dev->sysfs_dir[0] != '\0') {
            snprintf(pbuf, sizeof(pbuf), "%.155s/power/control", dev->sysfs_dir);
            (void)lpos_write_str(pbuf, ctrl);
        }
        if (dev->is_net) {
            int action;
            eth_query_details(dev, "eth0");
            action = dev_pm_eval_eth_policy(pm, power_state, dev->net_up, dev->net_carrier, 0);
            if (action > 0) {
                if (eth_set_up("eth0", 1) == 0) {
                    pm->eth_autodown_by_us = 0;
                    dev->net_up = 1;
                }
            }
            if (dev->net_up) {
                int want_eee = (power_state == DEVPM_ST_ACTIVE && profile == DEVPM_PR_PERFORMANCE) ? 0 : 1;
                (void)eth_set_eee("eth0", want_eee);
            }
        }
    }
    pm->usb_host_attached = apply_usb_bus_devices(ctrl, usb_ms, pm->usb_wakeup_en);
    pm->policy_applies++;
    dev_pm_refresh(pm);
}

int dev_pm_set_control(struct lpos_dev_pm *pm, const char *dev_id, const char *mode)
{
    size_t i;
    char pbuf[224];

    if (!pm || !dev_id || !mode) {
        return -EINVAL;
    }
    for (i = 0U; i < pm->dev_cnt; i++) {
        struct lpos_pm_device *dev = &pm->devs[i];
        if (strcmp(dev->id, dev_id) != 0) {
            continue;
        }
        if (!dev->present) {
            return -ENODEV;
        }
        if (dev->is_net) {
            if (strcmp(mode, "up") == 0) {
                int rc = eth_set_up("eth0", 1);
                if (rc == 0) {
                    pm->eth_autodown_by_us   = 0;
                    pm->eth_no_carrier_ticks = 0U;
                }
                dev_pm_refresh(pm);
                return rc;
            }
            if (strcmp(mode, "down") == 0) {
                int rc = eth_set_up("eth0", 0);
                if (rc == 0) {
                    /* Manual user shutdown: do NOT auto-restore when switching profiles */
                    pm->eth_autodown_by_us   = 0;
                    pm->eth_no_carrier_ticks = 0U;
                }
                dev_pm_refresh(pm);
                return rc;
            }
            if (strcmp(mode, "eee_on") == 0) {
                int rc = eth_set_eee("eth0", 1);
                dev_pm_refresh(pm);
                return rc;
            }
            if (strcmp(mode, "eee_off") == 0) {
                int rc = eth_set_eee("eth0", 0);
                dev_pm_refresh(pm);
                return rc;
            }
        }
        if (strcmp(mode, "auto") != 0 && strcmp(mode, "on") != 0) {
            return -EINVAL;
        }
        if (!dev->has_runtime_pm) {
            return -EOPNOTSUPP;
        }
        snprintf(pbuf, sizeof(pbuf), "%.155s/power/control", dev->sysfs_dir);
        if (lpos_write_str(pbuf, mode) != 0) {
            return -EIO;
        }
        if (dev->is_usb_host) {
            (void)apply_usb_bus_devices(mode, -1, -1);
        }
        dev_pm_refresh(pm);
        return 0;
    }
    return -ENOENT;
}

int dev_pm_set_wakeup(struct lpos_dev_pm *pm, const char *dev_id, int enable)
{
    size_t i;
    const char *val = enable ? "enabled" : "disabled";

    if (!pm || !dev_id) {
        return -EINVAL;
    }
    /* Friendly aliases: "usb" -> "usb2_phy", "serial" -> "uart0" */
    if (strcmp(dev_id, "usb") == 0) {
        dev_id = "usb2_phy";
    } else if (strcmp(dev_id, "serial") == 0) {
        dev_id = "uart0";
    }
    for (i = 0U; i < pm->dev_cnt; i++) {
        struct lpos_pm_device *dev = &pm->devs[i];
        if (strcmp(dev->id, dev_id) != 0) {
            continue;
        }
        if (!dev->present || !dev->has_wakeup) {
            return -EOPNOTSUPP;
        }
        if (lpos_write_str(dev->wakeup_path, val) != 0) {
            return -EIO;
        }
        if (strcmp(dev->id, "usb2_phy") == 0) {
            pm->usb_wakeup_en = enable ? 1 : 0;
            (void)apply_usb_bus_devices(NULL, -1, pm->usb_wakeup_en);
        } else if (strcmp(dev->id, "uart0") == 0) {
            pm->uart_wakeup_en = enable ? 1 : 0;
        }
        dev_pm_refresh(pm);
        return 0;
    }
    return -ENOENT;
}

size_t dev_pm_format_json(const struct lpos_dev_pm *pm, int m0_online, char *buf, size_t cap)
{
    size_t off = 0U;
    size_t i;

    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
        "{\"ok\":true,\"policy_applies\":%u,\"usb_host_attached\":%u,"
        "\"eth_eco_autodown\":%s,\"wakeup_matrix\":{"
        "\"m0_gpio0_b7\":\"%s\",\"usb_phy\":\"%s\",\"uart0\":\"%s\","
        "\"eth0_wol_hw\":\"optee_v2.10_unsupported_use_gpio0_intb\"},"
        "\"devices\":[",
        (unsigned int)pm->policy_applies,
        (unsigned int)pm->usb_host_attached,
        pm->eth_eco_autodown ? "true" : "false",
        m0_online ? "enabled" : "offline",
        pm->usb_wakeup_en ? "enabled" : "disabled",
        pm->uart_wakeup_en ? "enabled" : "disabled");

    for (i = 0U; i < pm->dev_cnt; i++) {
        const struct lpos_pm_device *d = &pm->devs[i];
        char l_esc[80], ip_esc[48];

        lpos_json_escape(d->label_zh, l_esc, sizeof(l_esc));
        lpos_json_escape(d->net_ip, ip_esc, sizeof(ip_esc));
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
            "%s{\"id\":\"%s\",\"label\":\"%s\",\"present\":%s,"
            "\"has_runtime_pm\":%s,\"has_wakeup\":%s,"
            "\"control\":\"%s\",\"runtime_status\":\"%s\","
            "\"susp_ms\":%llu,\"act_ms\":%llu,\"residency_pct\":%.1f,"
            "\"wakeup\":\"%s\",\"autosuspend_ms\":%d",
            (i == 0U) ? "" : ",",
            d->id, l_esc,
            d->present ? "true" : "false",
            d->has_runtime_pm ? "true" : "false",
            d->has_wakeup ? "true" : "false",
            d->control, d->runtime_status,
            (unsigned long long)d->susp_time_ms,
            (unsigned long long)d->act_time_ms,
            d->residency_pct,
            d->wakeup_state,
            d->autosuspend_ms);
        if (d->is_net) {
            const char *c_json = (d->net_carrier > 0) ? "true" : ((d->net_carrier == 0) ? "false" : "null");
            const char *c_str  = (d->net_carrier > 0) ? "linked" : ((d->net_carrier == 0) ? "disconnected" : "unknown");
            off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U,
                ",\"net\":{\"up\":%s,\"carrier\":%s,\"carrier_state\":\"%s\","
                "\"autodown_by_lpos\":%s,\"speed_mbps\":%d,"
                "\"eee\":%s,\"wol_supported\":%u,\"wol_opts\":%u,\"ip\":\"%s\"}",
                d->net_up ? "true" : "false",
                c_json,
                c_str,
                pm->eth_autodown_by_us ? "true" : "false",
                d->net_speed_mbps,
                d->net_eee_enabled ? "true" : "false",
                (unsigned int)d->net_wol_supported,
                (unsigned int)d->net_wol_opts,
                ip_esc);
        }
        off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "}");
    }
    off += (size_t)snprintf(buf + off, (off < cap) ? (cap - off) : 0U, "]}\n");
    return (off < cap) ? off : (cap - 1U);
}
