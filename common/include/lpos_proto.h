/* SPDX-License-Identifier: MIT */
/*
 * rk3506-edge-lpos — Cross-Architecture Shared Protocol & Telemetry Contract (v3)
 * Shared verbatim between Cortex-M0 (ARMv6-M, 32KB SRAM) and Cortex-A7 (ARMv7-A, Linux).
 *
 * Frame wire format over /dev/ttyRPMSG0 (endpoint "rpmsg-tty", addr 0x4005):
 *   $<CMD>,<SEQ>[,<ARG1>,<ARG2>...]*<CRC16_HEX>\n
 *
 * CRC16-CCITT (poly=0x1021, init=0xFFFF) is computed over all bytes strictly
 * between '$' and '*' (exclusive).
 *
 * v3 enhancements:
 *   - Always-on 32.768 kHz hardware RTC (TIMER3) + phase-aligned Tickless TIMER4
 *   - Monotonic (boot_id, sample_seq) + frozen batch window + idempotent ACK (zero loss/dup)
 *   - Stale-temperature guard (never re-alerts or pollutes dT/dt while ARMED/gated)
 *   - Real GPIO0_B7 INPUT+PULL_UP hardware IRQ wakeup of A7 from ARMOFF_DDRPD
 */
#ifndef LPOS_PROTO_H
#define LPOS_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LPOS_VERSION_STR          "3.3.0"
#define LPOS_PROTO_VERSION        (3U)
#define LPOS_FRAME_MAX_LEN        (160U)
#define LPOS_RPMSG_EPT_ADDR       (0x4005U)
#define LPOS_RPMSG_EPT_NAME       "rpmsg-tty"

/* Reserved AMP shared-memory diagnostic page (amp-shmem@0x03b00000, no-map) */
#define LPOS_SHMEM_PHYS_BASE      (0x03B00000U)
#define LPOS_SHMEM_MAGIC          (0x4C504F53U) /* "LPOS" */

/* RK3506 hardware TSADC read-only data register */
#define LPOS_TSADC_DATA0_PHYS     (0xFF65002CU)
#define LPOS_TSADC_DATA_MASK      (0x3FFU)

/* Always-on 32kHz timer frequency (32768 Hz awake, ~30770 Hz in 24M_OSC_DIS RC mode) */
#define LPOS_RTC32K_HZ            (32768U)

/* M0 status / sample flags */
#define LPOS_M0_FLAG_ARMED        (1U << 0)
#define LPOS_M0_FLAG_TEMP_ALERT   (1U << 1)
#define LPOS_M0_FLAG_SENSOR_STALE (1U << 2)
#define LPOS_M0_FLAG_RING_OVR     (1U << 3)
#define LPOS_M0_FLAG_SIM_ALERT    (1U << 4)
#define LPOS_M0_FLAG_WAKE_FIRED   (1U << 5)
#define LPOS_M0_FLAG_RATE_ALERT   (1U << 6) /* Rapid dT/dt temperature rise detected */
#define LPOS_M0_FLAG_WATERMARK    (1U << 7) /* SRAM ring >= 75% full */

/* Shared-memory header written by M0 ONLY while A7/DDR is awake */
struct lpos_m0_shmem {
    uint32_t magic;
    uint32_t proto_ver;
    uint32_t boot_stage;
    uint32_t rpmsg_inst;
    uint32_t rpmsg_ept;
    uint32_t ticks_s;
    uint32_t ms_ticks;
    uint32_t temp_mc;
    uint32_t temp_raw;
    uint32_t flags;
    uint32_t wake_pulses;
    uint32_t alert_count;
    uint32_t rx_frames;
    uint32_t crc_errors;
    uint32_t ring_count;
    uint32_t wfi_loops;
    uint32_t timer_irqs;
    uint32_t rtc32k_lo;
    uint32_t boot_id;
    uint32_t ring_overwrites;
};

/*
 * CRC16-CCITT (poly 0x1021, init 0xFFFF, no reflection, no final XOR)
 * Shared bit-for-bit across M0 firmware and A7 Linux libraries.
 */
static inline uint16_t lpos_crc16_ccitt(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFU;
    size_t i;
    int b;

    for (i = 0; i < len; i++) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (b = 0; b < 8; b++) {
            if (crc & 0x8000U) {
                crc = (uint16_t)((crc << 1) ^ 0x1021U);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

/*
 * RK3506 TSADC raw ADC code -> millidegrees Celsius (mC)
 * Matches Linux drivers/thermal/rockchip_thermal.c rk3506_code_table:
 *   {395, -40000}, {503, 25000}, {528, 40000}, {679, 125000}
 */
static inline int32_t lpos_tsadc_raw_to_mc(uint32_t raw)
{
    if (raw <= 395U) {
        return -40000;
    }
    if (raw <= 503U) {
        return -40000 + (int32_t)((raw - 395U) * 65000U / (503U - 395U));
    }
    if (raw <= 528U) {
        return 25000 + (int32_t)((raw - 503U) * 15000U / (528U - 503U));
    }
    if (raw <= 679U) {
        return 40000 + (int32_t)((raw - 528U) * 85000U / (679U - 528U));
    }
    return 125000;
}

#ifdef __cplusplus
}
#endif

#endif /* LPOS_PROTO_H */
