/**
 * @file    uart_strategy_rxne.c
 * @brief   第 4 策略 RxneIdle：无 DMA，RXNE 逐字节中断 + IDLE 帧分界
 * @details 硬件机制：
 *          - 完全关闭 DMA1_Ch5（CCR.EN=0）并清 USART1 CR3.DMAR；
 *          - 使能 USART1 RXNEIE + IDLEIE；
 *          - 每收到 1 字节在 USART1 ISR 中读 DR，写入共享 union 池里的
 *            1024 B 软件环；环满则按到达字节计入 rx_dropped；
 *          - IDLE 中断只累计帧到达次数（rx_idle_events），不做阻塞操作；
 *          - rx_isr_cnt 记录从 DR 取出的单字节事件数（约等于到达字节数），
 *            rx_ore/rx_fe/rx_ne/rx_pe 由公共 USART 错误处理统计。
 *          安全热切换：切入时由 uart_strategy_switch() 先停 DMA、清挂起标志、
 *          清共享池，再由本策略 init 调用 MyUart_RxHwConfigureRxne() 开
 *          RXNEIE+IDLEIE；切回 DMA 策略时公共 shutdown 先关 RXNEIE、读
 *          SR/DR 清残留，再由 DMA 策略重开 DMAR 与 DMA 通道。
 */

#include "uart_strategy.h"
#include "My_Usart.h"

#define RXNE_RING_SIZE   UART_RX_RING_SIZE
#define RXNE_POOL()      uart_strategy_pool_rxne()
#define RXNE_DRAIN_MAX   16U

/** @brief 把 1 个 RXNE 字节写入软件环并维护统计（满则计入 rx_dropped） */
static void rxne_accept_byte(uint8_t byte)
{
    uart_strategy_rxne_pool_t *p = RXNE_POOL();
    uint16_t used;

    hMyUart.Stats.rx_isr_cnt++;
    hMyUart.Stats.last_rx_byte = byte;

    if (ring_buffer_put(&p->ring, byte)) {
        hMyUart.Stats.rx_total++;
    } else {
        hMyUart.Stats.rx_dropped++;
    }

    used = ring_buffer_used(&p->ring);
    if (used > hMyUart.Stats.rx_peak) {
        hMyUart.Stats.rx_peak = used;
    }
}

/** @brief 主循环 poll 兜底：只有 RXNE 置位时才读 DR（不消费空数据） */
static void rxne_poll_locked(void)
{
    USART_TypeDef *u = hMyUart.Usart;

    for (uint8_t i = 0U; i < RXNE_DRAIN_MAX; i++) {
        if (LL_USART_IsActiveFlag_RXNE(u) == 0U) {
            break;
        }
        rxne_accept_byte((uint8_t)(u->DR & 0xFFU));
    }
}

static uint8_t rxne_init(void)
{
    uart_strategy_rxne_pool_t *p = RXNE_POOL();

    if (!ring_buffer_init(&p->ring, p->ring_storage, RXNE_RING_SIZE)) {
        return 0U;
    }

    hMyUart.RxDmaPos = 0U;
    MyUart_RxHwConfigureRxne();   /* 关 DMA / 清 DMAR / 开 RXNEIE+IDLEIE */
    return 1U;
}

static void rxne_deinit(void)
{
    ring_buffer_reset(&RXNE_POOL()->ring);
}

static void rxne_on_rxne(uint8_t byte)
{
    rxne_accept_byte(byte);
}

static void rxne_on_uart_idle(void)
{
    hMyUart.Stats.rx_idle_events++;
}

static void rxne_poll(void)
{
    rxne_poll_locked();
}

static uint16_t rxne_read(uint8_t *dst, uint16_t len)
{
    return ring_buffer_read(&RXNE_POOL()->ring, dst, len);
}

static void rxne_flush(void)
{
    USART_TypeDef *u = hMyUart.Usart;
    uart_strategy_rxne_pool_t *p = RXNE_POOL();

    ring_buffer_reset(&p->ring);

    /* 丢弃仍留在 DR 里的已收字节（调用者已在 PRIMASK 临界区） */
    while (LL_USART_IsActiveFlag_RXNE(u) != 0U) {
        (void)u->DR;
    }
    if (LL_USART_IsActiveFlag_IDLE(u) != 0U) {
        LL_USART_ClearFlag_IDLE(u);
    }
}

static void rxne_get_stats(uart_strategy_stats_t *out)
{
    uart_strategy_rxne_pool_t *p = RXNE_POOL();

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
    out->rx_capacity     = RXNE_RING_SIZE;
    out->last_rx_byte    = hMyUart.Stats.last_rx_byte;
}

const uart_buf_strategy_t uart_strategy_rxne = {
    .name = "RxneIdle",
    .mode = UART_BUF_MODE_RXNEIDLE,
    .rx_capacity = RXNE_RING_SIZE,
    .rx_ram_bytes = (uint16_t)sizeof(uart_strategy_rxne_pool_t),
    .init = rxne_init,
    .deinit = rxne_deinit,
    .on_dma_ht = NULL,            /* 本策略不使用 DMA */
    .on_dma_tc = NULL,
    .on_uart_idle = rxne_on_uart_idle,
    .on_rxne = rxne_on_rxne,
    .on_dma_err = NULL,
    .poll = rxne_poll,
    .read = rxne_read,
    .flush = rxne_flush,
    .get_stats = rxne_get_stats,
};
