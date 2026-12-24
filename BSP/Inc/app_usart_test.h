/**
 * @file    app_usart_test.h
 * @brief   USART1 + 环形队列演示应用接口（回显 / 内建自检 / 统计）
 * @details 应用层只通过 My_Usart 的环形队列接口收发数据，
 *          不在中断里做任何业务逻辑。
 */

#ifndef __APP_USART_TEST_H__
#define __APP_USART_TEST_H__

#include <stdint.h>

typedef struct {
    volatile uint8_t  echo_enabled;     /* 1=回显打开；0=关闭（默认，适配 VOFA+） */
    volatile uint8_t  selftest_done;    /* 是否执行过自检 */
    volatile uint8_t  selftest_pass;    /* 最近一次自检结果 1=通过 */
    volatile uint16_t selftest_errors;  /* 最近一次自检错误数 */
    volatile uint32_t echo_bytes;       /* 累计回显字节数 */
    volatile uint32_t selftest_runs;    /* 自检执行次数 */
    volatile uint32_t selftest_passes;  /* 自检通过次数 */
    volatile uint32_t selftest_fails;   /* 自检失败次数 */
} AppUsartTest_Status_t;

extern AppUsartTest_Status_t g_usart_test;

/** @brief 应用初始化：关闭回显（VOFA+ 默认）、执行自检、发送 FireWater 启动帧 */
void App_USART_Test_Init(void);

/** @brief 主循环任务：搬运 DMA 数据 + 回显（非阻塞，TX 满时反压） */
void App_USART_Test_Task(void);

/** @brief 开/关回显 */
void App_USART_Test_SetEcho(uint8_t enable);

/** @brief 清空统计（不影响环形队列中尚未处理的数据） */
void App_USART_Test_ClearStats(void);

/** @brief 丢弃 RX 环中尚未读取的数据 */
void App_USART_Test_FlushRx(void);

/**
 * @brief 对 ring_buffer 库做一次完整自检（不占用 USART，不阻塞）
 * @return 1=全部通过，0=存在错误；结果同步写入 g_usart_test
 */
uint8_t App_USART_Test_RunSelfTest(void);

#endif /* __APP_USART_TEST_H__ */
