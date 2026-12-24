/**
 * @file    uart_strategy_pingpong.c
 * @brief   Ping-Pong 策略：物理 2x512 B 循环 DMA（HT/TC 标记 A/B 半区）
 *          + 1024 B 就绪环
 * @details 老工程（DMA_2FIFO / Ring_Dma）用 HT/TC 把 A/B 半区直接交给消费者，
 *          但 pending 队列只存“半区指针+长度”，消费者未及时取走时 DMA 会覆盖
 *          同一物理半区，造成静默错字节且无计数。本实现保留“物理半区 + HT/TC”
 *          的结构，在事件点把半区新增字节复制进独立就绪环，写满则按到达字节
 *          计入 rx_dropped，保证 rx_total + rx_dropped == 实际收到的字节数。
 *          DMA 半区与就绪环来自 uart_strategy.c 的共享 union 池。
 */

#include "uart_strategy.h"
#include "My_Usart.h"

#include <string.h>

#define PP_BLOCK_SIZE   512U
#define PP_DMA_SIZE     (PP_BLOCK_SIZE * 2U)   /* A/B 半区，总 1024 B */
#define PP_RING_SIZE    1024U

#define PP_POOL()       uart_strategy_pool_pingpong()

_Static_assert((PP_DMA_SIZE & (PP_DMA_SIZE - 1U)) == 0U, "PP_DMA_SIZE must be power of two");
_Static_assert((PP_RING_SIZE & (PP_RING_SIZE - 1U)) == 0U, "PP_RING_SIZE must be power of two");

static void pp_note_peak(void)
{
    uint16_t used = ring_buffer_used(&PP_POOL()->ring);
    if (used > hMyUart.Stats.rx_peak) {
        hMyUart.Stats.rx_peak = used;
    }
}

/**
 * @brief 把 DMA 2x512 循环缓存中自上次位置以来的新增字节复制进就绪环
 * @note  半区只是 DMA 的中转；就绪环才是提交给消费者的数据，避免覆盖。
 */
static void pp_poll_locked(void)
{
    uart_strategy_pingpong_pool_t *p = PP_POOL();
    uint16_t remaining;
    uint16_t pos;
    uint16_t total;
    uint16_t first;
    uint16_t accepted;

    remaining = (uint16_t)LL_DMA_GetDataLength(hMyUart.Dma, hMyUart.DmaChannel);
    pos = (uint16_t)((PP_DMA_SIZE - remaining) & (PP_DMA_SIZE - 1U));

    if (pos == p->dma_pos) {
        return;
    }
    if (pos < p->dma_pos) {
        hMyUart.Stats.rx_dma_wrap++;   /* 跨过 2xN 末尾，即完成一次 A/B 回卷 */
    }

    total = (uint16_t)((pos - p->dma_pos) & (PP_DMA_SIZE - 1U));
    if (total == 0U) {
        return;
    }

    first = (uint16_t)(PP_DMA_SIZE - p->dma_pos);
    if (first > total) {
        first = total;
    }

    accepted = ring_buffer_write(&p->ring, &p->dma[p->dma_pos], first);
    hMyUart.Stats.rx_total   += accepted;
    hMyUart.Stats.rx_dropped += (uint32_t)(first - accepted);
    pp_note_peak();

    if (total > first) {
        accepted = ring_buffer_write(&p->ring, &p->dma[0],
                                     (uint16_t)(total - first));
        hMyUart.Stats.rx_total   += accepted;
        hMyUart.Stats.rx_dropped += (uint32_t)((total - first) - accepted);
        pp_note_peak();
    }

    hMyUart.Stats.last_rx_byte =
        p->dma[(uint16_t)((pos - 1U) & (PP_DMA_SIZE - 1U))];
    p->dma_pos = pos;
    hMyUart.RxDmaPos = pos;     /* 菜单 DMA Pos 显示 */
}

static uint8_t pp_init(void)
{
    uart_strategy_pingpong_pool_t *p = PP_POOL();

    if (!ring_buffer_init(&p->ring, p->ring_storage, PP_RING_SIZE)) {
        return 0U;
    }

    memset(p->dma, 0, sizeof(p->dma));
    p->dma_pos = 0U;

    /* 2x512 循环 DMA：HT = A 半区满，TC = B 半区满（回卷到 A 起点） */
    MyUart_RxHwConfigure(p->dma, PP_DMA_SIZE, 1U, 1U);
    return 1U;
}

static void pp_deinit(void)
{
    uart_strategy_pingpong_pool_t *p = PP_POOL();

    ring_buffer_reset(&p->ring);
    p->dma_pos = 0U;
}

static void pp_on_dma_ht(void)
{
    pp_poll_locked();
}

static void pp_on_dma_tc(void)
{
    pp_poll_locked();
}

static void pp_on_uart_idle(void)
{
    hMyUart.Stats.rx_idle_events++;
    pp_poll_locked();
}

static void pp_on_dma_err(void)
{
    hMyUart.Stats.rx_dma_err++;
}

static void pp_poll(void)
{
    pp_poll_locked();
}

static uint16_t pp_read(uint8_t *dst, uint16_t len)
{
    return ring_buffer_read(&PP_POOL()->ring, dst, len);
}

static void pp_flush(void)
{
    uart_strategy_pingpong_pool_t *p = PP_POOL();
    uint16_t remaining;

    ring_buffer_reset(&p->ring);
    remaining = (uint16_t)LL_DMA_GetDataLength(hMyUart.Dma, hMyUart.DmaChannel);
    p->dma_pos = (uint16_t)((PP_DMA_SIZE - remaining) & (PP_DMA_SIZE - 1U));
    hMyUart.RxDmaPos = p->dma_pos;
}

static void pp_get_stats(uart_strategy_stats_t *out)
{
    uart_strategy_pingpong_pool_t *p = PP_POOL();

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
    out->rx_capacity     = PP_RING_SIZE;
    out->last_rx_byte    = hMyUart.Stats.last_rx_byte;
}

const uart_buf_strategy_t uart_strategy_pingpong = {
    .name = "PingPong",
    .mode = UART_BUF_MODE_PINGPONG,
    .rx_capacity = PP_RING_SIZE,
    .rx_ram_bytes = (uint16_t)sizeof(uart_strategy_pingpong_pool_t),
    .init = pp_init,
    .deinit = pp_deinit,
    .on_dma_ht = pp_on_dma_ht,
    .on_dma_tc = pp_on_dma_tc,
    .on_uart_idle = pp_on_uart_idle,
    .on_dma_err = pp_on_dma_err,
    .poll = pp_poll,
    .read = pp_read,
    .flush = pp_flush,
    .get_stats = pp_get_stats,
};
