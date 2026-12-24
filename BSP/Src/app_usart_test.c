/**
 * @file    app_usart_test.c
 * @brief   USART1 + 环形队列演示应用实现
 * @details 1) 回显：从 RX 环读数据写回 TX 环，按 TX 剩余空间节流，绝不阻塞；
 *          2) 自检：在独立的小环形缓冲区上验证空/满/批量/回卷/随机流；
 *          3) 统计：echo_bytes、自检结果供 OLED 菜单显示。
 */

#include "app_usart_test.h"
#include "bsp_includes.h"

AppUsartTest_Status_t g_usart_test;

/* 自检使用独立的局部缓冲区，不碰 USART 正在使用的 RX/TX 环 */
#define SELFTEST_RING_SIZE 64U
#define SELFTEST_SCRATCH_SIZE 17U   /* 比单次 ring_buffer_read 16 B 多 1 B */
static uint8_t s_selftest_mem[SELFTEST_RING_SIZE];

/* 回显临时缓存：一次最多搬运 32 字节 */
#define ECHO_CHUNK_SIZE 32U
static uint8_t s_echo_buf[ECHO_CHUNK_SIZE];

/** @brief 记录一次自检结果 */
static uint8_t selftest_finish(uint16_t errors)
{
    g_usart_test.selftest_done   = 1U;
    g_usart_test.selftest_pass   = (errors == 0U) ? 1U : 0U;
    g_usart_test.selftest_errors = errors;
    g_usart_test.selftest_runs++;
    if (errors == 0U) {
        g_usart_test.selftest_passes++;
    } else {
        g_usart_test.selftest_fails++;
    }
    return (errors == 0U) ? 1U : 0U;
}

uint8_t App_USART_Test_RunSelfTest(void)
{
    ring_buffer_t rb;
    uint16_t errors = 0U;
    uint8_t  tmp[SELFTEST_SCRATCH_SIZE];
    uint32_t seed = 0x12345678U;
    uint32_t pushed = 0U;
    uint32_t popped = 0U;

    /* 1. 初始化参数校验 */
    if (!ring_buffer_init(&rb, s_selftest_mem, SELFTEST_RING_SIZE)) {
        return selftest_finish(1U);
    }
    if (!ring_buffer_is_empty(&rb) || ring_buffer_used(&rb) != 0U ||
        ring_buffer_free(&rb) != SELFTEST_RING_SIZE) {
        errors++;
    }
    if (ring_buffer_get(&rb, &tmp[0])) {
        errors++;   /* 空队列不应当读出数据 */
    }

    /* 2. 填满：64 字节，容量用满（不是 size-1），第 65 个被拒绝 */
    for (uint16_t i = 0; i < SELFTEST_RING_SIZE; i++) {
        if (!ring_buffer_put(&rb, (uint8_t)(i * 3U + 1U))) {
            errors++;
            break;
        }
    }
    if (!ring_buffer_is_full(&rb) || ring_buffer_used(&rb) != SELFTEST_RING_SIZE) {
        errors++;
    }
    if (ring_buffer_put(&rb, 0xEEU)) {
        errors++;   /* 满队列还必须拒绝写入 */
    }

    /* 3. peek 不消费；读 40 字节后写 40 字节，跨越回卷点 */
    if (ring_buffer_peek(&rb, tmp, 8U) != 8U) {
        errors++;
    } else {
        for (uint8_t i = 0; i < 8U; i++) {
            if (tmp[i] != (uint8_t)(i * 3U + 1U)) {
                errors++;
            }
        }
    }
    if (ring_buffer_used(&rb) != SELFTEST_RING_SIZE) {
        errors++;
    }
    if (ring_buffer_read(&rb, tmp, 16U) != 16U) {
        errors++;
    } else {
        for (uint8_t i = 0; i < 16U; i++) {
            if (tmp[i] != (uint8_t)(i * 3U + 1U)) {
                errors++;
            }
        }
    }
    /* 再读 24 字节，共读 40，腾出 40 字节空间 */
    if (ring_buffer_read(&rb, tmp, 16U) != 16U) {
        errors++;
    } else {
        for (uint8_t i = 0; i < 16U; i++) {
            if (tmp[i] != (uint8_t)((16U + i) * 3U + 1U)) {
                errors++;
            }
        }
    }
    if (ring_buffer_read(&rb, tmp, 8U) != 8U) {
        errors++;
    } else {
        for (uint8_t i = 0; i < 8U; i++) {
            if (tmp[i] != (uint8_t)((32U + i) * 3U + 1U)) {
                errors++;
            }
        }
    }
    if (ring_buffer_free(&rb) != 40U) {
        errors++;
    }

    /* 写入 40 字节，尾部跨过存储区末尾回卷到 0 */
    for (uint8_t i = 0; i < 40U; i++) {
        if (!ring_buffer_put(&rb, (uint8_t)(0xA0U + i))) {
            errors++;
            break;
        }
    }
    if (!ring_buffer_is_full(&rb)) {
        errors++;
    }

    /* 读出剩余 24 字节旧数据 + 40 字节新数据，验证回卷后的顺序 */
    for (uint8_t i = 0; i < 24U; i++) {
        uint8_t v;
        if (!ring_buffer_get(&rb, &v) || v != (uint8_t)((40U + i) * 3U + 1U)) {
            errors++;
        }
    }
    for (uint8_t i = 0; i < 40U; i++) {
        uint8_t v;
        if (!ring_buffer_get(&rb, &v) || v != (uint8_t)(0xA0U + i)) {
            errors++;
        }
    }
    if (!ring_buffer_is_empty(&rb)) {
        errors++;
    }

    /* 4. 批量 API + skip */
    ring_buffer_reset(&rb);
    for (uint8_t i = 0; i < SELFTEST_SCRATCH_SIZE; i++) {
        tmp[i] = (uint8_t)(0x50U + i);
    }
    if (ring_buffer_write(&rb, tmp, SELFTEST_SCRATCH_SIZE) != SELFTEST_SCRATCH_SIZE) {
        errors++;
    }
    if (ring_buffer_skip(&rb, 5U) != 5U) {
        errors++;
    }
    if (ring_buffer_read(&rb, tmp, 17U) != 12U) {
        errors++;
    } else {
        for (uint8_t i = 0; i < 12U; i++) {
            if (tmp[i] != (uint8_t)(0x55U + i)) {
                errors++;
            }
        }
    }

    /* 5. 4096 次伪随机单字节读写，与参考公式逐字节比对（覆盖多次回卷） */
    ring_buffer_reset(&rb);
    pushed = 0U;
    popped = 0U;
    for (uint32_t i = 0; i < 4096U; i++) {
        uint8_t v;
        seed = seed * 1664525U + 1013904223U;
        if ((seed & 1U) == 0U) {
            if (ring_buffer_put(&rb, (uint8_t)(pushed * 37U + 11U))) {
                pushed++;
            }
        } else {
            if (ring_buffer_get(&rb, &v)) {
                if (v != (uint8_t)(popped * 37U + 11U)) {
                    errors++;
                }
                popped++;
            }
        }
    }
    while (ring_buffer_get(&rb, &tmp[0])) {
        if (tmp[0] != (uint8_t)(popped * 37U + 11U)) {
            errors++;
        }
        popped++;
    }
    if (popped != pushed) {
        errors++;
    }

    /* 6. reset 后应回到空状态 */
    ring_buffer_reset(&rb);
    if (!ring_buffer_is_empty(&rb)) {
        errors++;
    }

    return selftest_finish(errors);
}

void App_USART_Test_Init(void)
{
    /* 欢迎帧用 FireWater 标签前缀格式，VOFA+ 解析时只多一帧 0 值，不产生杂波 */
    static const uint8_t banner[] = "boot: 0,0,0,0\n";

    memset(&g_usart_test, 0, sizeof(g_usart_test));
    /* 默认关闭回显：VOFA+ 独占串口看 FireWater 波形时，回显文本会污染数据帧 */
    g_usart_test.echo_enabled = 0U;

    /* 上电先跑一次环形队列自检，结果在 OLED 的 Ring Monitor 里可见 */
    (void)App_USART_Test_RunSelfTest();

    (void)MyUart_Write(banner, (uint16_t)(sizeof(banner) - 1U));
}

void App_USART_Test_Task(void)
{
    uint16_t avail;
    uint16_t space;
    uint16_t n;

    /* 主循环轮询 DMA 增量，保证短帧/无 IDLE 场景也能及时进环 */
    MyUart_Poll_Rx();

    if (g_usart_test.echo_enabled == 0U) {
        return;
    }

    avail = MyUart_Available();
    if (avail == 0U) {
        return;
    }
    space = MyUart_TxSpace();
    if (space == 0U) {
        /* TX 环满：先不读 RX 环，让数据留在 RX 环里等待反压释放 */
        return;
    }

    n = (avail < space) ? avail : space;
    if (n > ECHO_CHUNK_SIZE) {
        n = ECHO_CHUNK_SIZE;
    }

    n = MyUart_Read(s_echo_buf, n);
    if (n > 0U) {
        uint16_t queued = MyUart_Write(s_echo_buf, n);
        g_usart_test.echo_bytes += queued;
        /* 回显字节旁路给指令解析器：保持字节级回显，同时允许 echo=0 切回指令模式 */
        UartCmd_Feed(s_echo_buf, n);
    }
}

void App_USART_Test_SetEcho(uint8_t enable)
{
    g_usart_test.echo_enabled = (enable != 0U) ? 1U : 0U;
}

void App_USART_Test_ClearStats(void)
{
    MyUart_ClearStats();
    g_usart_test.echo_bytes = 0U;
}

void App_USART_Test_FlushRx(void)
{
    MyUart_FlushRx();
}
