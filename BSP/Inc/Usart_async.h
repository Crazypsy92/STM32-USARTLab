/**
 * @file    Usart_async.h
 * @brief   基于 My_Usart 环形 TX 队列的非阻塞格式化输出
 * @note    与 My_Usart 共用同一个 USART1（PA9/PA10），不再单独维护
 *          “Usart_async 的 txbuf + USART_PRINTF_IRQ” 第二套驱动。
 */

#ifndef __USART_ASYNC_H_
#define __USART_ASYNC_H_

#include <stdarg.h>
#include <stdint.h>

/**
 * @brief 非阻塞格式化输出（格式化结果写入 USART1 TX 环形队列）
 * @return 尝试入队的字节数（环形队列满时会截断，返回实际格式化长度上限）
 * @note   仅限主循环/线程上下文调用；不要在中断里调用。
 */
int printf_async(const char *fmt, ...);

#endif /* __USART_ASYNC_H_ */
