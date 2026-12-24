/**
 * @file ec11_port.h
 * @brief EC11 旋转编码器硬件适配层（TIM3 硬件正交编码器模式）
 * @details 采用方案 B：STM32 TIM3 硬件编码器接口（PA6=TIM3_CH1, PA7=TIM3_CH2），
 *          4 倍频计数 + 硬件数字滤波，0% CPU 占用、不占用额外定时器中断。
 *          按键 PB0 由 ec11_port.c 初始化（上拉输入），本模块提供电平读取接口。
 * @version 2.0
 */

#ifndef __EC11_PORT_H__
#define __EC11_PORT_H__

#include "main.h"
#include <stdint.h>

/* ===================== 引脚与定时器配置 ===================== */
#define EC11_A_Pin       LL_GPIO_PIN_6
#define EC11_A_Port      GPIOA

#define EC11_B_Pin       LL_GPIO_PIN_7
#define EC11_B_Port      GPIOA

#define EC11_KEY_Pin     LL_GPIO_PIN_0
#define EC11_KEY_Port    GPIOB

#define EC11_TIM         TIM3
#define EC11_DIR_INVERT  0   /**< 0: 默认方向，1: 反转旋转方向 */

/* ===================== 接口函数 ===================== */

/**
 * @brief 初始化 EC11 GPIO（PA6/PA7 上拉输入）与 TIM3 硬件正交编码器模式
 */
void EC11_Init(void);

/**
 * @brief 获取累计原始脉冲计数（4 倍频）
 */
int32_t EC11_GetCount(void);

/**
 * @brief 获取累计机械步数（原始计数 >> 2）
 */
int32_t EC11_GetSteps(void);

/**
 * @brief 获取自上次调用以来的机械步数增量
 */
int32_t EC11_GetDiff(void);

/**
 * @brief 清零编码器计数与步数
 */
void EC11_Reset(void);

/**
 * @brief 读取 EC11 按键引脚电平（供 multi_button 回调）
 * @return 0 = 按下（低电平），1 = 释放（高电平）
 */
uint8_t EC11_Read_KeyLevel(void);

#endif /* __EC11_PORT_H__ */
