/* SPDX-License-Identifier: MIT */
/*
 * tickless_rtc.c — RK3506 Always-On 32kHz Hardware RTC (TIMER3) + Tickless TIMER4
 *
 * Silicon-verified on RK3506G2:
 *   - CRU_CLKSEL_CON23 (0xFF9A035C):
 *       bits [2:0] = CLK_TIMER0_CH3_SEL -> 2 (clk_32k)
 *       bits [5:3] = CLK_TIMER0_CH4_SEL -> 2 (clk_32k)
 *   - CRU_CLKGATE_CON06 (0xFF9A0818):
 *       bit 2 = PCLK_TIMER (0 = ungate)
 *       bit 6 = CLK_TIMER0_CH3 (0 = ungate)
 *       bit 7 = CLK_TIMER0_CH4 (0 = ungate)
 *   - TIMER3 (0xFF253000): 64-bit free-running up-counter @ 32,768 Hz (NO IRQ),
 *     continues ticking seamlessly across ARMOFF_DDRPD + 24M_OSC_DIS (clk_32k_rc ~30.8 kHz).
 *   - TIMER4 (0xFF254000, TIMER4_IRQn = 18 direct M0 NVIC):
 *     one-shot Tickless compare timer — replaces 1000 Hz SysTick completely!
 */
#include "hal_base.h"
#include "sentinel.h"

#define CRU_CLKSEL_CON23_REG   (*(volatile uint32_t *)0xFF9A035CU)
#define CRU_CLKGATE_CON06_REG  (*(volatile uint32_t *)0xFF9A0818U)

static struct sentinel_stats *g_st_ptr = NULL;
static volatile uint32_t g_timer4_fired = 0U;
static uint32_t g_t4_period_ticks = 0U;
static volatile uint32_t g_rtc_self_test = 0U;
volatile uint32_t g_t4_dbg[8] = {0};

static void timer4_tickless_isr(void)
{
    uint32_t guard = 20000U;
    uint32_t loops = 0U;

    /* Hardware auto-reload Tickless mode (USER_DEFINED=1, ENABLE=1, INT_UNMASK=1):
     * NEVER touch CONTROLREG or CRU during ARMOFF_DDRPD — only W1C INTSTATUS! */
    TIMER4->INTSTATUS = 0x1U;
    while ((TIMER4->INTSTATUS & 0x1U) && guard--) {
        loops++;
        __asm volatile ("nop");
    }
    NVIC_ClearPendingIRQ(TIMER4_IRQn);

    if (g_st_ptr && (g_st_ptr->flags & LPOS_M0_FLAG_ARMED)) {
        /* Snapshot the timer/CRU state once on the first armed tick; later ticks only
         * count the IRQ, keeping ISR work minimal in deep sleep. */
        if (g_t4_dbg[7] == 0U) {
            g_t4_dbg[0] = CRU_CLKGATE_CON06_REG;
            g_t4_dbg[1] = CRU_CLKSEL_CON23_REG;
            g_t4_dbg[2] = TIMER4->CONTROLREG;
            g_t4_dbg[3] = g_t4_period_ticks;
            g_t4_dbg[7] = (rtc32k_sec() & 0xFFFFU);
        }
        if (loops > g_t4_dbg[4]) {
            g_t4_dbg[4] = loops;
        }
    }

    g_timer4_fired = 1U;
    __asm volatile("" ::: "memory");
    if (g_st_ptr) {
        g_st_ptr->timer_irqs++;
    }
}

void rtc32k_init(struct sentinel_stats *st)
{
    g_st_ptr = st;
    g_timer4_fired = 0U;

    /* Ensure SysTick is completely off (100% Tickless — zero 1kHz overhead) */
    SysTick->CTRL = 0UL;

    /* Select clk_32k (mux=2) for TIMER0_CH3 (bits[2:0]) and TIMER0_CH4 (bits[5:3]) */
    CRU_CLKSEL_CON23_REG = (0x003FU << 16) | (2U << 0) | (2U << 3);
    /* Ungate PCLK_TIMER (bit 2), CLK_TIMER0_CH3 (bit 6), CLK_TIMER0_CH4 (bit 7) */
    CRU_CLKGATE_CON06_REG = ((1U << 2) | (1U << 6) | (1U << 7)) << 16;

    /* Configure TIMER3 (0xFF253000) as 64-bit free-running 32kHz RTC, IRQ masked */
    TIMER3->CONTROLREG    = 0x0U;
    TIMER3->INTSTATUS     = 0x1U;
    TIMER3->LOAD_COUNT[0] = 0xFFFFFFFFU;
    TIMER3->LOAD_COUNT[1] = 0xFFFFFFFFU;
    TIMER3->CONTROLREG    = 0x1U; /* ENABLE=1, MODE=free-running(0), INT_MASK=0 */

    /* Startup self-test: verify the 64-bit RTC counter actually advances before the
     * firmware trusts timestamps. Poll until the value changes or a guard bound expires;
     * failing this flags the RTC clock/gate as suspect. */
    {
        uint32_t h1, l1, h2, l2;
        uint32_t guard = 100000U;
        uint64_t v1, v2;
        h1 = TIMER3->CURRENT_VALUE[1];
        l1 = TIMER3->CURRENT_VALUE[0];
        v1 = (((uint64_t)h1) << 32) | (uint64_t)l1;
        do {
            h2 = TIMER3->CURRENT_VALUE[1];
            l2 = TIMER3->CURRENT_VALUE[0];
            v2 = (((uint64_t)h2) << 32) | (uint64_t)l2;
        } while (v2 == v1 && guard--);
        g_rtc_self_test = (v2 != v1) ? 1U : 0U;
    }

    /* Configure TIMER4 (0xFF254000) for one-shot Tickless IRQ on M0 NVIC IRQ 18 */
    TIMER4->CONTROLREG    = 0x0U;
    TIMER4->INTSTATUS     = 0x1U;
    HAL_NVIC_SetIRQHandler(TIMER4_IRQn, (NVIC_IRQHandler)timer4_tickless_isr);
    NVIC_SetPriority(TIMER4_IRQn, 2UL);
    NVIC_ClearPendingIRQ(TIMER4_IRQn);
    NVIC_EnableIRQ(TIMER4_IRQn);
}

uint64_t rtc32k_now(void)
{
    uint32_t hi1, lo, hi2;
    do {
        hi1 = TIMER3->CURRENT_VALUE[1];
        lo  = TIMER3->CURRENT_VALUE[0];
        hi2 = TIMER3->CURRENT_VALUE[1];
    } while (hi1 != hi2);
    return (((uint64_t)hi1) << 32) | (uint64_t)lo;
}

uint32_t rtc32k_ms(void)
{
    /* (ticks * 1000) >> 15  (exact for 32768 Hz, fits 32-bit for >49 days) */
    uint64_t t = rtc32k_now();
    return (uint32_t)((t * 1000ULL) >> 15);
}

uint32_t rtc32k_sec(void)
{
    return (uint32_t)(rtc32k_now() >> 15);
}

void rtc32k_delay_ticks(uint32_t ticks)
{
    uint64_t start = rtc32k_now();
    while ((rtc32k_now() - start) < (uint64_t)ticks) {
        __asm volatile ("nop");
    }
}

void rtc32k_set_interval(uint32_t period_ticks, int force_reset)
{
    uint32_t guard = 4096U;

    /* Clamp to safe range [500ms .. 60s] */
    if (period_ticks < (LPOS_RTC32K_HZ / 2U)) {
        period_ticks = LPOS_RTC32K_HZ / 2U;
    }
    if (period_ticks > (LPOS_RTC32K_HZ * 60U)) {
        period_ticks = LPOS_RTC32K_HZ * 60U;
    }
    if (!force_reset && g_t4_period_ticks == period_ticks && (TIMER4->CONTROLREG & 0x1U)) {
        return;
    }

    /* Keep CH3/CH4 on clk_32k and ungated */
    CRU_CLKSEL_CON23_REG  = (0x003FU << 16) | (2U << 0) | (2U << 3);
    CRU_CLKGATE_CON06_REG = ((1U << 2) | (1U << 6) | (1U << 7)) << 16;

    NVIC_DisableIRQ(TIMER4_IRQn);
    if (TIMER4->INTSTATUS & 0x1U) {
        TIMER4->INTSTATUS = 0x1U;
        while ((TIMER4->INTSTATUS & 0x1U) && guard--) {
            __asm volatile ("nop");
        }
    }

    /* Hold CONTROLREG=0 across >=6 cycles of 32kHz (~183us) so 32kHz CDC resets CURRENT_VALUE to 0 */
    TIMER4->CONTROLREG    = 0x0U;
    rtc32k_delay_ticks(6U);
    TIMER4->INTSTATUS     = 0x1U;
    TIMER4->LOAD_COUNT[0] = period_ticks;
    TIMER4->LOAD_COUNT[1] = 0U;
    NVIC_ClearPendingIRQ(TIMER4_IRQn);
    /* Hardware auto-reload Tickless interval (Rockchip rk_timer: bit1=0 FREE_RUNNING is periodic!):
     * ENABLE=1 (bit 0) | FREE_RUNNING_PERIODIC=0 (bit 1) | INT_UNMASK=1 (bit 2) = 0x5 */
    TIMER4->CONTROLREG    = 0x5U;
    g_t4_period_ticks     = period_ticks;
    NVIC_EnableIRQ(TIMER4_IRQn);
}

int rtc32k_consume_irq_flag(void)
{
    if (g_timer4_fired) {
        g_timer4_fired = 0U;
        return 1;
    }
    return 0;
}

uint32_t rtc32k_self_test_ok(void)
{
    return g_rtc_self_test;
}
