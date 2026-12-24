/**
 * @file ec11_port.c
 * @brief EC11 旋转编码器硬件适配层实现（TIM3 硬件编码器接口模式）
 * @details 使用 TIM3 TI1(PA6) / TI2(PA7) 4 倍频硬件正交解码，配合硬件输入滤波，
 *          无需软件轮询或定时器中断，CPU 占用率为 0%。
 * @version 2.0
 */

#include "ec11_port.h"
#include "stm32f1xx_ll_tim.h"
#include "stm32f1xx_ll_bus.h"

/* 初始偏置设为 2（4 倍频半格居中），避免上电临界位置微抖直接跳格 */
static int32_t s_total_count = 2;
static int32_t s_last_step   = 0;

/**
 * @brief 从 TIM3 CNT 同步增量到 32 位累计计数（防 16 位计数器溢出）
 */
static void ec11_sync_counter(void)
{
    int16_t delta = (int16_t)LL_TIM_GetCounter(EC11_TIM);
    if (delta != 0)
    {
        LL_TIM_SetCounter(EC11_TIM, 0);
#if EC11_DIR_INVERT
        s_total_count -= (int32_t)delta;
#else
        s_total_count += (int32_t)delta;
#endif
    }
}

void EC11_Init(void)
{
    /* 1. 使能 GPIOA / GPIOB / TIM3 时钟 */
    LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_GPIOA);
    LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_GPIOB);
    LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_TIM3);

    /* 2. 配置 PA6(TIM3_CH1) 和 PA7(TIM3_CH2) 为上拉输入 */
    LL_GPIO_InitTypeDef GPIO_InitStruct = {0};
    GPIO_InitStruct.Pin  = EC11_A_Pin | EC11_B_Pin;
    GPIO_InitStruct.Mode = LL_GPIO_MODE_INPUT;
    GPIO_InitStruct.Pull = LL_GPIO_PULL_UP;
    LL_GPIO_Init(EC11_A_Port, &GPIO_InitStruct);

    /* 2.5 配置 PB13(EC11 按键) 为上拉输入：不初始化会处于浮空状态，
       电平随干扰随机跳变，被 multi_button 误判为周期性按键事件 */
    GPIO_InitStruct.Pin  = EC11_KEY_Pin;
    GPIO_InitStruct.Mode = LL_GPIO_MODE_INPUT;
    GPIO_InitStruct.Pull = LL_GPIO_PULL_UP;
    LL_GPIO_Init(EC11_KEY_Port, &GPIO_InitStruct);

    /* 3. 配置 TIM3 时基：ARR=65535，PSC=0 */
    LL_TIM_InitTypeDef TIM_InitStruct = {0};
    LL_TIM_StructInit(&TIM_InitStruct);
    TIM_InitStruct.Prescaler     = 0;
    TIM_InitStruct.CounterMode   = LL_TIM_COUNTERMODE_UP;
    TIM_InitStruct.Autoreload    = 65535;
    TIM_InitStruct.ClockDivision = LL_TIM_CLOCKDIVISION_DIV1;
    LL_TIM_Init(EC11_TIM, &TIM_InitStruct);

    /* 4. 配置硬件正交编码器接口模式：TI1/TI2 双边沿 4 倍频 + 硬件数字滤波 */
    LL_TIM_ENCODER_InitTypeDef ENC_InitStruct = {0};
    LL_TIM_ENCODER_StructInit(&ENC_InitStruct);
    ENC_InitStruct.EncoderMode    = LL_TIM_ENCODERMODE_X4_TI12;
    ENC_InitStruct.IC1Polarity    = LL_TIM_IC_POLARITY_RISING;
    ENC_InitStruct.IC1ActiveInput = LL_TIM_ACTIVEINPUT_DIRECTTI;
    ENC_InitStruct.IC1Prescaler   = LL_TIM_ICPSC_DIV1;
    ENC_InitStruct.IC1Filter      = LL_TIM_IC_FILTER_FDIV32_N8;
    ENC_InitStruct.IC2Polarity    = LL_TIM_IC_POLARITY_RISING;
    ENC_InitStruct.IC2ActiveInput = LL_TIM_ACTIVEINPUT_DIRECTTI;
    ENC_InitStruct.IC2Prescaler   = LL_TIM_ICPSC_DIV1;
    ENC_InitStruct.IC2Filter      = LL_TIM_IC_FILTER_FDIV32_N8;
    LL_TIM_ENCODER_Init(EC11_TIM, &ENC_InitStruct);

    /* 5. 清零计数器并启动 TIM3 */
    LL_TIM_SetCounter(EC11_TIM, 0);
    s_total_count = 2;
    s_last_step   = 0;
    LL_TIM_EnableCounter(EC11_TIM);
}

int32_t EC11_GetCount(void)
{
    ec11_sync_counter();
    return s_total_count;
}

int32_t EC11_GetSteps(void)
{
    return EC11_GetCount() >> 2;
}

int32_t EC11_GetDiff(void)
{
    int32_t step = EC11_GetSteps();
    int32_t diff = step - s_last_step;
    s_last_step  = step;
    return diff;
}

void EC11_Reset(void)
{
    LL_TIM_SetCounter(EC11_TIM, 0);
    s_total_count = 2;
    s_last_step   = 0;
}

uint8_t EC11_Read_KeyLevel(void)
{
    return LL_GPIO_IsInputPinSet(EC11_KEY_Port, EC11_KEY_Pin);
}
