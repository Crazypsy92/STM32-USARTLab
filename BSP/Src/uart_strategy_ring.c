/**
 * @file    uart_strategy_ring.c
 * @brief   R1~R3 基线策略：64 B DMA 循环接收 -> 1024 B 软件环形队列
 * @details 逻辑与原 My_Usart.c 的 RX 路径完全一致（只搬移位置，不改统计语义），
 *          作为默认上电策略保持 VOFA+/Echo 行为兼容。RX 缓冲/环控制块来自
 *          uart_strategy.c 的共享 union 池，运行期与其他策略严格互斥。
 */

#include "uart_strategy.h"
#include "My_Usart.h"

#include <string.h>

#define RING_DMA_SIZE   UART_RX_DMA_SIZE
#define RING_CAPACITY   UART_RX_RING_SIZE

#define RING_POOL()     uart_strategy_pool_ring()

/** @brief 记录 RX 写入后的水位峰值 */
static void ring_note_peak(void)
{
    uint16_t used = ring_buffer_used(&RING_POOL()->ring);
    if (used > hMyUart.Stats.rx_peak) {
        hMyUart.Stats.rx_peak = used;
    }
}

/**
 * @brief 把 DMA 循环缓存中新增的数据搬进软件 RX 环
 * @note  调用者保证不可重入：主循环走 PRIMASK 临界区，中断里 USART1 与
 *        DMA1_Channel5 同为抢占优先级 3，不会互相打断。
 */
static void ring_poll_locked(void)
{
    uart_strategy_ring_pool_t *p = RING_POOL();
    uint16_t remaining;
    uint16_t pos;
    uint16_t total;
    uint16_t first;
    uint16_t accepted;

    remaining = (uint16_t)LL_DMA_GetDataLength(hMyUart.Dma, hMyUart.DmaChannel);
    pos = (uint16_t)((RING_DMA_SIZE - remaining) & (RING_DMA_SIZE - 1U));

    if (pos == p->dma_pos) {
        return;
    }
    if (pos < p->dma_pos) {
        hMyUart.Stats.rx_dma_wrap++;
    }

    total = (uint16_t)((pos - p->dma_pos) & (RING_DMA_SIZE - 1U));
    if (total == 0U) {
        return;
    }

    first = (uint16_t)(RING_DMA_SIZE - p->dma_pos);
    if (first > total) {
        first = total;
    }

    accepted = ring_buffer_write(&p->ring, &p->dma[p->dma_pos], first);
    hMyUart.Stats.rx_total   += accepted;
    hMyUart.Stats.rx_dropped += (uint32_t)(first - accepted);
    ring_note_peak();

    if (total > first) {
        accepted = ring_buffer_write(&p->ring, &p->dma[0],
                                     (uint16_t)(total - first));
        hMyUart.Stats.rx_total   += accepted;
        hMyUart.Stats.rx_dropped += (uint32_t)((total - first) - accepted);
        ring_note_peak();
    }

    hMyUart.Stats.last_rx_byte =
        p->dma[(uint16_t)((pos - 1U) & (RING_DMA_SIZE - 1U))];
    p->dma_pos = pos;
    hMyUart.RxDmaPos = pos;     /* 菜单 DMA Pos 显示 */
}

static uint8_t ring_init(void)
{
    uart_strategy_ring_pool_t *p = RING_POOL();

    if (!ring_buffer_init(&p->ring, p->ring_storage, RING_CAPACITY)) {
        return 0U;
    }

    memset(p->dma, 0, sizeof(p->dma));
    p->dma_pos = 0U;

    /* 64 B 循环 DMA，HT/TC/IDLE 均会触发增量搬运 */
    MyUart_RxHwConfigure(p->dma, RING_DMA_SIZE, 1U, 1U);
    return 1U;
}

static void ring_deinit(void)
{
    uart_strategy_ring_pool_t *p = RING_POOL();

    ring_buffer_reset(&p->ring);
    p->dma_pos = 0U;
}

static void ring_on_dma_ht(void)
{
    ring_poll_locked();
}

static void ring_on_dma_tc(void)
{
    ring_poll_locked();
}

static void ring_on_uart_idle(void)
{
    hMyUart.Stats.rx_idle_events++;
    ring_poll_locked();
}

static void ring_on_dma_err(void)
{
    hMyUart.Stats.rx_dma_err++;
}

static void ring_poll(void)
{
    ring_poll_locked();
}

static uint16_t ring_read(uint8_t *dst, uint16_t len)
{
    return ring_buffer_read(&RING_POOL()->ring, dst, len);
}

static void ring_flush(void)
{
    uart_strategy_ring_pool_t *p = RING_POOL();
    uint16_t remaining;

    ring_buffer_reset(&p->ring);

    /* 丢弃硬件里已收但尚未搬入环的字节：把位置对齐到 DMA 当前写指针 */
    remaining = (uint16_t)LL_DMA_GetDataLength(hMyUart.Dma, hMyUart.DmaChannel);
    p->dma_pos = (uint16_t)((RING_DMA_SIZE - remaining) & (RING_DMA_SIZE - 1U));
    hMyUart.RxDmaPos = p->dma_pos;
}

static void ring_get_stats(uart_strategy_stats_t *out)
{
    uart_strategy_ring_pool_t *p = RING_POOL();

    if (out == NULL) {
        return;
    }
    out->rx_total        = hMyUart.Stats.rx_total;
    out->rx_dropped      = hMyUart.Stats.rx_dropped;
    out->rx_idle_events  = hMyUart.Stats.rx_idle_events;
    out->rx_dma_wrap     = hMyUart.Stats.rx_dma_wrap;
    out->rx_dma_err      = hMyUart.Stats.rx_dma_err;
    out->rx_peak         = hMyUart.Stats.rx_peak;
    out->rx_available    = (uint16_t)ring_buffer_used(&p->ring);
    out->rx_capacity     = RING_CAPACITY;
    out->last_rx_byte    = hMyUart.Stats.last_rx_byte;
}

const uart_buf_strategy_t uart_strategy_ring = {
    .name = "Ring",
    .mode = UART_BUF_MODE_RING,
    .rx_capacity = RING_CAPACITY,
    .rx_ram_bytes = (uint16_t)sizeof(uart_strategy_ring_pool_t),
    .init = ring_init,
    .deinit = ring_deinit,
    .on_dma_ht = ring_on_dma_ht,
    .on_dma_tc = ring_on_dma_tc,
    .on_uart_idle = ring_on_uart_idle,
    .on_dma_err = ring_on_dma_err,
    .poll = ring_poll,
    .read = ring_read,
    .flush = ring_flush,
    .get_stats = ring_get_stats,
};
