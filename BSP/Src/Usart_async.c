/**
 * @file    Usart_async.c
 * @brief   基于 My_Usart TX 环形队列的非阻塞格式化输出实现
 */

#include "Usart_async.h"
#include "My_Usart.h"

#include <stdio.h>

/* 单条日志的格式化暂存区（可被 TX 环形队列满截断，不阻塞等待） */
#define PRINTF_ASYNC_TMP_SIZE 96U

int printf_async(const char *fmt, ...)
{
    char tmp[PRINTF_ASYNC_TMP_SIZE];
    va_list ap;
    int len;

    if (fmt == NULL) {
        return 0;
    }

    va_start(ap, fmt);
    len = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);

    if (len <= 0) {
        return 0;
    }
    if ((size_t)len >= sizeof(tmp)) {
        len = (int)(sizeof(tmp) - 1U);   /* vsnprintf 只保证写入 size-1 字节 */
    }

    (void)MyUart_Write((const uint8_t *)tmp, (uint16_t)len);
    return len;
}

/* 让 newlib 的 printf 也走同一条非阻塞 TX 队列（syscalls.c 中 _write 调用此弱符号） */
int __io_putchar(int ch)
{
    uint8_t byte = (uint8_t)ch;
    (void)MyUart_Write(&byte, 1U);
    return ch;
}
