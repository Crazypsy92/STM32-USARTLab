/**
 * @file    sys_guard.h
 * @brief   节点级防挂死底线：IWDG 独立看门狗 + 复位原因记录 + 时钟降级标志。
 * @details P1-R3/E14 精简版：
 *          - IWDG 超时约 1.28 s（LSI≈40 kHz / 64 / 800），主循环正常喂狗；
 *          - 置位 DBGMCU_CR_DBG_IWDG_STOP，SWD 调试器 halt 时不误复位；
 *          - 复位后最先读 RCC->CSR 并记录 IWDGRSTF 等标志，再写 RMVF 清除；
 *          - 预留 RAM 注入触发标志 g_sys_crash_trigger，写 1 后主循环自旋
 *            2.5 s 且不喂狗，用于板级实测“卡死 → IWDG 复位自救”。
 *
 *          本模块不依赖 CAN / OLED / 菜单，可单独移植。
 */
#ifndef SYS_GUARD_H
#define SYS_GUARD_H

#include <stdint.h>

/** @brief IWDG 预分频编码：LSI/64。 */
#define SYS_GUARD_IWDG_PRESCALER (4U)
/** @brief IWDG 重装值：LSI≈40 kHz 时约 1.28 s。 */
#define SYS_GUARD_IWDG_RELOAD    (800U)
/** @brief 卡死注入自旋时长 (ms)；必须大于 IWDG 标称超时，便于观察复位。 */
#define SYS_GUARD_CRASH_SPIN_MS  (2500U)

/** @brief RCC->CSR 复位标志位（供 SWD 读取 g_sys_reset_cause 解码）。 */
#define SYS_RESET_CAUSE_IWDG (0x01U)  /**< IWDGRSTF：独立看门狗复位 */
#define SYS_RESET_CAUSE_POR  (0x02U)  /**< PORRSTF：上电/掉电复位 */
#define SYS_RESET_CAUSE_SW   (0x04U)  /**< SFTRSTF：软件复位 */
#define SYS_RESET_CAUSE_PIN  (0x08U)  /**< PINRSTF：NRST 引脚复位 */
#define SYS_RESET_CAUSE_WWDG (0x10U)  /**< WWDGRSTF：窗口看门狗复位 */
#define SYS_RESET_CAUSE_LPWR (0x20U)  /**< LPWRRSTF：低功耗复位 */

/** @brief 上电时 RCC->CSR 原始值（在清 RMVF 之前采样，只读）。 */
extern volatile uint32_t g_sys_reset_csr_raw;
/** @brief 复位原因位图（SYS_RESET_CAUSE_*，只读）。 */
extern volatile uint8_t  g_sys_reset_cause;
/** @brief HSE/PLL 超时降级标志：1=当前运行在 HSI 8 MHz 安全降级时钟。 */
extern volatile uint8_t  g_sys_clock_degraded;
/** @brief 卡死注入触发：SWD 写 1 后主循环自旋等待 IWDG 复位（触发后自动清）。 */
extern volatile uint8_t  g_sys_crash_trigger;
/** @brief 卡死注入进行中标志（只读，便于采样确认触发已生效）。 */
extern volatile uint8_t  g_sys_crash_active;
/** @brief IWDG 是否已启动（只读）。 */
extern volatile uint8_t  g_sys_iwdg_enabled;

/**
 * @brief 记录复位原因并启动 IWDG（含 DBGMCU halt 保护）。
 * @note 必须在主循环开始前调用一次；会清除 RCC->CSR 复位标志。
 */
void SysGuard_Init(void);

/** @brief 喂狗（写 IWDG->KR = 0xAAAA）；未启动时为空操作。 */
void SysGuard_Feed(void);

/**
 * @brief 主循环服务：处理卡死注入触发。
 * @note 正常路径只读一个字节；触发后阻塞自旋 SYS_GUARD_CRASH_SPIN_MS 且不喂狗。
 */
void SysGuard_Task(void);

#endif /* SYS_GUARD_H */
