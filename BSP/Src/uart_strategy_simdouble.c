/**
 * @file    uart_strategy_simdouble.c
 * @brief   模拟双缓存策略：两个独立 512 B 缓冲区，DMA Normal 模式按事件切换
 * @details 来源：PingQong_Cache/UART_Double_Buffer.c 与 DMA_Dual_Cache_Area_Test
 *          的“DMA 目标地址切换”写法（非循环硬件半区）。
 *          老工程的单槽 ready_buf 会被新事件直接覆盖且不计数；本实现改为：
 *          - 一个缓冲由 DMA 填充（active），另一个作为 ready 交给消费者；
 *          - ready 未取走时，新块按到达字节计入 rx_dropped（丢新不覆盖旧）；
 *          - TC（满 512 B）与 IDLE（尾部不足 512 B）都会提交并切换/重启 DMA。
 *          双缓冲与状态来自 uart_strategy.c 的共享 union 池。
 */

#include "uart_strategy.h"
#include "My_Usart.h"

#include <string.h>

#define SD_BLOCK_SIZE   512U
#define SD_TOTAL_SIZE   (SD_BLOCK_SIZE * 2U)

#define SD_POOL()       uart_strategy_pool_simdouble()

/** @brief 当前 active 缓冲区中 DMA 已写入的字节数 */
static uint16_t sd_filled(void)
{
    uint32_t remaining = LL_DMA_GetDataLength(hMyUart.Dma, hMyUart.DmaChannel);

    if (remaining > SD_BLOCK_SIZE) {
        return 0U;
    }
    return (uint16_t)(SD_BLOCK_SIZE - remaining);
}

/** @brief 把 active 中 filled 字节发布为 ready，并切换到另一个缓冲区收数 */
static void sd_publish(uint16_t filled)
{
    uart_strategy_simdouble_pool_t *p = SD_POOL();
    uart_strategy_simdouble_state_t *s = &p->state;

    s->ready_valid    = 1U;
    s->ready_idx      = s->active;
    s->ready_len      = filled;
    s->ready_pos      = 0U;
    s->active_pending = 0U;
    s->dropping       = 0U;

    hMyUart.Stats.rx_total += filled;
    if (filled > hMyUart.Stats.rx_peak) {
        hMyUart.Stats.rx_peak = filled;
    }

    s->active ^= 1U;
    hMyUart.RxDmaPos = s->active;
    MyUart_RxDmaRestart(p->buf[s->active], SD_BLOCK_SIZE, 0U, 0U);
}

/**
 * @brief TC/IDLE 事件：提交 active 中的有效数据并重新武装 DMA
 * @note  调用者处于 USART1/DMA1_Ch5 中断或 PRIMASK 临界区。
 *        若 ready 尚未释放，只把不足 512 B 的尾包暂存在 active 里等待
 *        （DMA 保持原配置继续收，不再立刻丢弃）；只有 active 满 512 B 或
 *        已进入 dropping 状态时才丢新块并计数，防止 1025 B 这类
 *        512 + 512 + 1 B 尾包被误丢。
 */
static void sd_commit(void)
{
    uart_strategy_simdouble_pool_t *p = SD_POOL();
    uart_strategy_simdouble_state_t *s = &p->state;
    uint16_t filled = sd_filled();

    if (filled == 0U) {
        return;   /* IDLE 但没有新字节：保持 DMA 当前配置 */
    }

    if (s->ready_valid != 0U) {
        if (s->dropping != 0U || filled >= SD_BLOCK_SIZE) {
            /* ready 未释放且 active 已满：丢新块，按到达字节计数，继续收 */
            s->dropping = 1U;
            s->active_pending = 0U;
            hMyUart.Stats.rx_dropped += filled;
            MyUart_RxDmaRestart(p->buf[s->active], SD_BLOCK_SIZE, 0U, 0U);
        } else {
            /* 不足一块的尾包先留在 active，等消费者释放 ready 后由 poll 提交 */
            s->active_pending = 1U;
        }
        return;
    }

    sd_publish(filled);
}

static uint8_t sd_init(void)
{
    uart_strategy_simdouble_pool_t *p = SD_POOL();

    memset(p->buf, 0, sizeof(p->buf));
    memset(&p->state, 0, sizeof(p->state));
    p->state.active = 0U;

    /* 单缓冲 Normal 模式，仅 TC/IDLE 提交；不使用 HT */
    MyUart_RxHwConfigure(p->buf[0], SD_BLOCK_SIZE, 0U, 0U);
    return 1U;
}

static void sd_deinit(void)
{
    uart_strategy_simdouble_state_t *s = &SD_POOL()->state;

    s->ready_valid    = 0U;
    s->active_pending = 0U;
    s->dropping       = 0U;
    s->ready_len      = 0U;
    s->ready_pos      = 0U;
}

static void sd_on_dma_ht(void)
{
    /* Normal 模式未使能 HT */
}

static void sd_on_dma_tc(void)
{
    sd_commit();
}

static void sd_on_uart_idle(void)
{
    hMyUart.Stats.rx_idle_events++;
    sd_commit();
}

static void sd_on_dma_err(void)
{
    uart_strategy_simdouble_pool_t *p = SD_POOL();

    hMyUart.Stats.rx_dma_err++;
    /* 传输出错后重新武装当前 active 缓冲区，避免通道停在关闭状态 */
    MyUart_RxDmaRestart(p->buf[p->state.active], SD_BLOCK_SIZE, 0U, 0U);
}

static void sd_poll(void)
{
    uart_strategy_simdouble_pool_t *p = SD_POOL();
    uart_strategy_simdouble_state_t *s = &p->state;
    uint16_t filled;

    if (s->ready_valid == 0U && s->dropping != 0U) {
        s->dropping = 0U;
    }
    if (s->active_pending == 0U || s->ready_valid != 0U) {
        return;
    }

    /* 消费者已释放 ready：把暂存在 active 的尾包提交出去并切缓冲 */
    filled = sd_filled();
    s->active_pending = 0U;
    if (filled > 0U) {
        sd_publish(filled);
    }
}

static uint16_t sd_read(uint8_t *dst, uint16_t len)
{
    uart_strategy_simdouble_pool_t *p = SD_POOL();
    uart_strategy_simdouble_state_t *s = &p->state;
    uint16_t avail;
    uint16_t n;

    if (dst == NULL || len == 0U || s->ready_valid == 0U) {
        return 0U;
    }

    avail = (uint16_t)(s->ready_len - s->ready_pos);
    n = (len < avail) ? len : avail;
    if (n == 0U) {
        return 0U;
    }

    memcpy(dst, &p->buf[s->ready_idx][s->ready_pos], n);
    s->ready_pos = (uint16_t)(s->ready_pos + n);
    if (s->ready_pos >= s->ready_len) {
        s->ready_valid = 0U;   /* 读完释放 ready 槽 */
        s->dropping    = 0U;
    }
    return n;
}

static void sd_flush(void)
{
    uart_strategy_simdouble_pool_t *p = SD_POOL();
    uart_strategy_simdouble_state_t *s = &p->state;

    s->ready_valid    = 0U;
    s->active_pending = 0U;
    s->dropping       = 0U;
    s->ready_len      = 0U;
    s->ready_pos      = 0U;

    /* 丢弃 active 中尚未提交的字节，从头重新收 */
    MyUart_RxDmaRestart(p->buf[s->active], SD_BLOCK_SIZE, 0U, 0U);
}

static void sd_get_stats(uart_strategy_stats_t *out)
{
    uart_strategy_simdouble_state_t *s = &SD_POOL()->state;

    if (out == NULL) {
        return;
    }
    out->rx_total        = hMyUart.Stats.rx_total;
    out->rx_dropped      = hMyUart.Stats.rx_dropped;
    out->rx_idle_events  = hMyUart.Stats.rx_idle_events;
    out->rx_dma_wrap     = hMyUart.Stats.rx_dma_wrap;
    out->rx_dma_err      = hMyUart.Stats.rx_dma_err;
    out->rx_peak         = hMyUart.Stats.rx_peak;
    out->rx_available    = (s->ready_valid != 0U)
                             ? (uint16_t)(s->ready_len - s->ready_pos) : 0U;
    out->rx_capacity     = SD_TOTAL_SIZE;
    out->last_rx_byte    = hMyUart.Stats.last_rx_byte;
}

const uart_buf_strategy_t uart_strategy_simdouble = {
    .name = "SimDouble",
    .mode = UART_BUF_MODE_SIMDOUBLE,
    .rx_capacity = SD_TOTAL_SIZE,
    .rx_ram_bytes = (uint16_t)sizeof(uart_strategy_simdouble_pool_t),
    .init = sd_init,
    .deinit = sd_deinit,
    .on_dma_ht = sd_on_dma_ht,
    .on_dma_tc = sd_on_dma_tc,
    .on_uart_idle = sd_on_uart_idle,
    .on_dma_err = sd_on_dma_err,
    .poll = sd_poll,
    .read = sd_read,
    .flush = sd_flush,
    .get_stats = sd_get_stats,
};
