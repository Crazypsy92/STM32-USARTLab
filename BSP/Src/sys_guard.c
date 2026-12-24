/**
 * @file    sys_guard.c
 * @brief   IWDG 看门狗 + 复位原因记录 + 卡死自救注入（P1-R3/E14 精简版）。
 */
#include "sys_guard.h"
#include "delay.h"
#include "stm32f1xx.h"

volatile uint32_t g_sys_reset_csr_raw = 0U;
volatile uint8_t  g_sys_reset_cause = 0U;
volatile uint8_t  g_sys_clock_degraded = 0U;
volatile uint8_t  g_sys_crash_trigger = 0U;
volatile uint8_t  g_sys_crash_active = 0U;
volatile uint8_t  g_sys_iwdg_enabled = 0U;

/**
 * @brief 等待 IWDG_SR 的 PVU/RVU 更新完成，带有限次超时（绝不死等）。
 */
static void iwdg_wait_update(void)
{
    uint32_t spin = 20000U;

    while (((IWDG->SR & (IWDG_SR_PVU | IWDG_SR_RVU)) != 0U) && (spin-- != 0U))
    {
    }
}

/** @brief 启动 IWDG 并置 DBGMCU halt 保护。 */
static void iwdg_start(void)
{
    /* 调试器 halt 内核时冻结 IWDG，避免 OpenOCD 连接/烧录期间误复位。 */
    DBGMCU->CR |= DBGMCU_CR_DBG_IWDG_STOP;

    IWDG->KR = 0x0000CCCCU;   /* 启动 LSI 与 IWDG */
    IWDG->KR = 0x00005555U;   /* 使能 PR/RLR 写访问 */
    IWDG->PR = SYS_GUARD_IWDG_PRESCALER;
    IWDG->RLR = SYS_GUARD_IWDG_RELOAD;
    iwdg_wait_update();
    IWDG->KR = 0x0000AAAAU;   /* 首次重装 */

    g_sys_iwdg_enabled = 1U;
}

/** @brief 采样并清除 RCC 复位标志。 */
static void capture_reset_cause(void)
{
    const uint32_t csr = RCC->CSR;

    g_sys_reset_csr_raw = csr;

    if ((csr & RCC_CSR_IWDGRSTF) != 0U) { g_sys_reset_cause |= SYS_RESET_CAUSE_IWDG; }
    if ((csr & RCC_CSR_PORRSTF)  != 0U) { g_sys_reset_cause |= SYS_RESET_CAUSE_POR; }
    if ((csr & RCC_CSR_SFTRSTF)  != 0U) { g_sys_reset_cause |= SYS_RESET_CAUSE_SW; }
    if ((csr & RCC_CSR_PINRSTF)  != 0U) { g_sys_reset_cause |= SYS_RESET_CAUSE_PIN; }
    if ((csr & RCC_CSR_WWDGRSTF) != 0U) { g_sys_reset_cause |= SYS_RESET_CAUSE_WWDG; }
    if ((csr & RCC_CSR_LPWRRSTF) != 0U) { g_sys_reset_cause |= SYS_RESET_CAUSE_LPWR; }

    RCC->CSR |= RCC_CSR_RMVF;   /* W1C：清全部复位标志，避免下次误读 */
}

void SysGuard_Init(void)
{
    capture_reset_cause();
    iwdg_start();
}

void SysGuard_Feed(void)
{
    if (g_sys_iwdg_enabled != 0U)
    {
        IWDG->KR = 0x0000AAAAU;
    }
}

void SysGuard_Task(void)
{
    uint32_t t0;

    if (g_sys_crash_trigger == 0U)
    {
        return;
    }

    g_sys_crash_trigger = 0U;
    g_sys_crash_active = 1U;
    t0 = GetTick_ms();

    /* 人为卡死主循环：不喂狗，等 IWDG 复位；若看门狗未生效则 2.5 s 后退出，
     * 保证该注入不会把板子永久锁死。 */
    while ((GetTick_ms() - t0) < SYS_GUARD_CRASH_SPIN_MS)
    {
        __NOP();
    }

    g_sys_crash_active = 0U;
}
