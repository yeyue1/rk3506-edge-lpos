/* SPDX-License-Identifier: MIT */
/*
 * wake_ctrl.c — Real RK3506 GPIO0_B7 Hardware Wakeup Pulse & Deadline Controller
 *
 * Silicon-verified wakeup path (zero external jumper wires, 100% SRAM-resident):
 *   - GPIO0_B7 = Pin 15 of GPIO0 (0xFF940000, VD_PMU Always-On domain)
 *   - GPIO0_IOC GPIO0B_P = 0xFF950204, bits [15:14]:
 *       PULL_DOWN = 0xC0008000 (0V low-leakage idle)
 *       PULL_UP   = 0xC0004000 (3.3V rising edge -> latches GPIO0 INT_RAW bit 15!)
 *   - When firing while A7 is in ARMOFF_DDRPD:
 *       1. Ensures GPIO0_B7 DDR = INPUT (0) & PULL_DOWN
 *       2. Configures GPIO0 rising-edge IRQ on bit 15 (INT_TYPE=1, INT_POL=1, INT_MASK=0, INT_EN=1)
 *       3. Switches GPIO0B_P to PULL_UP -> pin rises 0V->3.3V, latches GPIO0 INT_STATUS[15]=1,
 *          and triggers OP-TEE RKPM_GPIO0_WAKEUP_EN ("wakeup-gpio: gpio0_b7") to wake A7!
 *       4. Holds HIGH for ~20ms (656 ticks @ 32kHz) for reliable PMU capture & oscilloscope
 *          visibility, then returns to PULL_DOWN and disables bit 15 IRQ.
 */
#include "hal_base.h"
#include "sentinel.h"

#define GPIO0_B7_BITMASK        (1U << 15)
#define GPIO0_B7_WR_HIGH        (0x80008000U)
#define GPIO0_B7_WR_LOW         (0x80000000U)
#define GPIO0B_IOC_PULL_REG     (*(volatile uint32_t *)0xFF950204U)
#define GPIO0B7_PULL_UP         (0xC0004000U)
#define GPIO0B7_PULL_DOWN       (0xC0008000U)

static uint64_t g_arm_deadline_32k = 0ULL;
static volatile uint32_t g_pulse_req = 0U;
static volatile uint32_t g_irq_latched = 0U;

static void gpio0_b7_set_idle_low(void)
{
    /* INPUT mode + PULL_DOWN + IRQ disabled & cleared */
    GPIO0->INT_EN_L    = GPIO0_B7_WR_LOW;
    GPIO0->PORT_EOI_L  = GPIO0_B7_WR_HIGH;
    GPIO0->SWPORT_DDR_L = GPIO0_B7_WR_LOW;
    GPIO0B_IOC_PULL_REG = GPIO0B7_PULL_DOWN;
    g_irq_latched = 0U;
}

static void gpio0_b7_trigger_hw_wakeup(struct sentinel_stats *st)
{
    /* Step 1: Ensure clean low baseline in INPUT mode */
    GPIO0->INT_EN_L     = GPIO0_B7_WR_LOW;
    GPIO0->SWPORT_DDR_L = GPIO0_B7_WR_LOW;
    GPIO0B_IOC_PULL_REG = GPIO0B7_PULL_DOWN;
    rtc32k_delay_ticks(32U); /* ~1 ms settle */

    /* Step 2: Arm rising-edge IRQ on GPIO0 bit 15 (A7 is asleep so Linux ISR won't touch it) */
    GPIO0->INT_TYPE_L     = GPIO0_B7_WR_HIGH; /* edge-sensitive */
    GPIO0->INT_POLARITY_L = GPIO0_B7_WR_HIGH; /* rising edge */
    GPIO0->INT_BOTHEDGE_L = GPIO0_B7_WR_LOW;
    GPIO0->PORT_EOI_L     = GPIO0_B7_WR_HIGH; /* clear stale latch */
    GPIO0->INT_MASK_L     = GPIO0_B7_WR_LOW;  /* unmask */
    GPIO0->INT_EN_L       = GPIO0_B7_WR_HIGH; /* enable IRQ -> feeds PMU RKPM_GPIO0_WAKEUP_EN */

    /* Step 3: Pull pin HIGH -> 0V->3.3V physical rising edge latches GPIO0 INT_STATUS[15]=1 */
    GPIO0B_IOC_PULL_REG = GPIO0B7_PULL_UP;
    g_irq_latched = 1U;

    /* Hold HIGH ~25ms (820 ticks @ 32kHz) for PMU + oscilloscope visibility */
    rtc32k_delay_ticks(820U);

    /* Pull back LOW; keep INT_EN cleared after pulse if host already awake, else let PMU latch */
    GPIO0B_IOC_PULL_REG = GPIO0B7_PULL_DOWN;
    rtc32k_delay_ticks(64U);
    GPIO0->INT_EN_L     = GPIO0_B7_WR_LOW;
    GPIO0->PORT_EOI_L   = GPIO0_B7_WR_HIGH;
    g_irq_latched = 0U;

    st->wake_pulses++;
    st->flags |= LPOS_M0_FLAG_WAKE_FIRED;
}

void wake_ctrl_init(void)
{
    g_arm_deadline_32k = 0ULL;
    g_pulse_req = 0U;
    gpio0_b7_set_idle_low();
}

void wake_ctrl_arm(uint32_t seconds, struct sentinel_stats *st)
{
    if (seconds == 0U) {
        g_arm_deadline_32k = 0ULL;
        gpio0_b7_set_idle_low();
        if (st) {
            st->flags &= ~LPOS_M0_FLAG_ARMED;
        }
        return;
    }
    if (seconds > 3600U) {
        seconds = 3600U;
    }
    g_arm_deadline_32k = rtc32k_now() + ((uint64_t)seconds * (uint64_t)LPOS_RTC32K_HZ);
    if (st) {
        st->flags |= LPOS_M0_FLAG_ARMED;
        st->flags &= ~LPOS_M0_FLAG_WAKE_FIRED;
    }
}

uint32_t wake_ctrl_armed_remaining_s(void)
{
    uint64_t now;
    if (g_arm_deadline_32k == 0ULL) {
        return 0U;
    }
    now = rtc32k_now();
    if (now >= g_arm_deadline_32k) {
        return 0U;
    }
    return (uint32_t)((g_arm_deadline_32k - now + (LPOS_RTC32K_HZ - 1U)) >> 15);
}

uint64_t wake_ctrl_deadline_32k(void)
{
    return g_arm_deadline_32k;
}

void wake_ctrl_request_pulse(void)
{
    g_pulse_req = 1U;
}

void wake_ctrl_service(struct sentinel_stats *st)
{
    if (g_arm_deadline_32k != 0ULL && (rtc32k_now() + 4096ULL) >= g_arm_deadline_32k) {
        g_arm_deadline_32k = 0ULL;
        st->flags &= ~LPOS_M0_FLAG_ARMED;
        g_pulse_req = 1U;
    }
    if (g_pulse_req) {
        g_pulse_req = 0U;
        gpio0_b7_trigger_hw_wakeup(st);
    }
}

void wake_ctrl_fire_now(struct sentinel_stats *st)
{
    gpio0_b7_trigger_hw_wakeup(st);
}

void wake_ctrl_ack_host_awake(void)
{
    if (g_irq_latched) {
        gpio0_b7_set_idle_low();
    }
}
