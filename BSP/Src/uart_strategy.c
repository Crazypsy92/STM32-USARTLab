/**
 * @file    uart_strategy.c
 * @brief   策略工厂、安全热切换、运行期邮箱与 SWD 快照
 * @details 切换时序（PRIMASK 临界区内，全程不可被 USART/DMA 中断打断）：
 *            1) 关 USART1 RXNEIE/IDLEIE / DMA RX 请求；
 *            2) 关 DMA1_Ch5 的 HT/TC/TE 中断与通道，等待 EN 清零；
 *            3) 清除 DMA 与 USART 的挂起标志/错误标志/RXNE（读 SR 再读 DR）；
 *            4) 清 NVIC 的 USART1 / DMA1_Ch5 挂起位；
 *            5) 旧策略 deinit -> 清 RX 统计/共享池 -> 新策略 init（DMA 或
 *               RXNE+IDLE，按策略恢复接收）；
 *            6) 恢复 PRIMASK。
 *          切换窗口内到达的线上字节会随清标志被丢弃，故本函数只应在主循环调用，
 *          且调用方应在切换完成后再开始期望接收的数据。
 */

#include "uart_strategy.h"
#include "vofa_plot.h"
#include "My_Usart.h"

#include <string.h>

static const uart_buf_strategy_t *s_active;

/**
 * @brief 四种互斥策略共享的唯一静态 RX 内存池
 * @note  DMA 目标缓存位于前三个成员偏移 0；4 字节对齐满足 STM32F1 DMA 访问。
 *        大小由最大视图（PingPong 2x512 DMA + 1024 就绪环）决定；
 *        RxneIdle 仅含 1024 B 软环，不增大 union。
 */
static union {
    uart_strategy_ring_pool_t      ring;
    uart_strategy_pingpong_pool_t  pingpong;
    uart_strategy_simdouble_pool_t simdouble;
    uart_strategy_rxne_pool_t      rxne;
} s_rx_pool __attribute__((aligned(4)));

uart_strategy_ring_pool_t *uart_strategy_pool_ring(void)
{
    return &s_rx_pool.ring;
}

uart_strategy_pingpong_pool_t *uart_strategy_pool_pingpong(void)
{
    return &s_rx_pool.pingpong;
}

uart_strategy_simdouble_pool_t *uart_strategy_pool_simdouble(void)
{
    return &s_rx_pool.simdouble;
}

uart_strategy_rxne_pool_t *uart_strategy_pool_rxne(void)
{
    return &s_rx_pool.rxne;
}

void uart_strategy_pool_reset(void)
{
    memset(&s_rx_pool, 0, sizeof(s_rx_pool));
}

volatile uint8_t  g_uart_strategy_mode = UART_BUF_MODE_RING;
volatile uint8_t  g_uart_strategy_req = UART_BUF_MODE_NONE;
volatile uint8_t  g_uart_strategy_cmd = 0U;
volatile uint8_t  g_uart_strategy_ack = 0U;
volatile uint32_t g_uart_strategy_switch_count = 0U;
volatile uint8_t  g_uart_strategy_last_result = 0U;

UartBench_Snapshot_t g_uart_bench;

/** @brief 清 RX 侧统计（TX 统计保留，避免热切换打断在途发送计数） */
static void strategy_reset_rx_stats(void)
{
    hMyUart.Stats.rx_total       = 0U;
    hMyUart.Stats.rx_dropped     = 0U;
    hMyUart.Stats.rx_ore         = 0U;
    hMyUart.Stats.rx_fe          = 0U;
    hMyUart.Stats.rx_ne          = 0U;
    hMyUart.Stats.rx_pe          = 0U;
    hMyUart.Stats.rx_idle_events = 0U;
    hMyUart.Stats.rx_isr_cnt     = 0U;
    hMyUart.Stats.rx_dma_wrap    = 0U;
    hMyUart.Stats.rx_dma_err     = 0U;
    hMyUart.Stats.rx_peak        = 0U;
    hMyUart.Stats.last_rx_byte   = 0U;
}

const uart_buf_strategy_t *uart_strategy_get(uart_buf_mode_t mode)
{
    switch (mode) {
    case UART_BUF_MODE_RING:
        return &uart_strategy_ring;
    case UART_BUF_MODE_PINGPONG:
        return &uart_strategy_pingpong;
    case UART_BUF_MODE_SIMDOUBLE:
        return &uart_strategy_simdouble;
    case UART_BUF_MODE_RXNEIDLE:
        return &uart_strategy_rxne;
    default:
        return NULL;
    }
}

const uart_buf_strategy_t *uart_strategy_current(void)
{
    return s_active;
}

uint8_t uart_strategy_switch(uart_buf_mode_t mode)
{
    const uart_buf_strategy_t *next = uart_strategy_get(mode);
    uint32_t primask;

    if (next == NULL) {
        g_uart_strategy_last_result = 0U;
        return 0U;
    }

    primask = __get_PRIMASK();
    __disable_irq();

    if (s_active == next) {
        g_uart_strategy_mode = (uint8_t)mode;
        g_uart_strategy_last_result = 1U;
        __set_PRIMASK(primask);
        return 1U;
    }

    /* 1~4：先让 USART1/DMA1_Ch5 彻底停收并清挂起标志 */
    MyUart_RxHwShutdown();

    /* 5：重置旧策略软件状态与 RX 统计，整体清零共享池，再初始化新策略 */
    if (s_active != NULL) {
        s_active->deinit();
    }
    uart_strategy_pool_reset();
    strategy_reset_rx_stats();
    hMyUart.RxDmaPos = 0U;

    if (next->init() != 0U) {
        s_active = next;
        g_uart_strategy_mode = (uint8_t)mode;
        g_uart_strategy_switch_count++;
        g_uart_strategy_last_result = 1U;
        VofaPlot_ResetWavePhase();   /* 新策略图案从 ch0 相位 0 立即显形 */
        __set_PRIMASK(primask);
        return 1U;
    }

    /* 初始化失败的安全兜底：回到 Ring 基线，保持接收可用 */
    g_uart_strategy_last_result = 0U;
    (void)uart_strategy_ring.init();
    s_active = &uart_strategy_ring;
    g_uart_strategy_mode = UART_BUF_MODE_RING;
    VofaPlot_ResetWavePhase();

    __set_PRIMASK(primask);
    return 0U;
}

void uart_strategy_request(uart_buf_mode_t mode)
{
    g_uart_strategy_req = (uint8_t)mode;
}

void uart_strategy_task(void)
{
    uint8_t req = g_uart_strategy_req;
    uint8_t cmd = g_uart_strategy_cmd;
    UartBench_Snapshot_t snap;

    if (req != UART_BUF_MODE_NONE) {
        if (req < (uint8_t)UART_BUF_MODE_COUNT) {
            (void)uart_strategy_switch((uart_buf_mode_t)req);
        } else {
            g_uart_strategy_last_result = 0U;
        }
        g_uart_strategy_req = UART_BUF_MODE_NONE;
    }

    if (cmd != 0U) {
        if ((cmd & UART_STRATEGY_CMD_FLUSH_RX) != 0U) {
            MyUart_FlushRx();
        }
        if ((cmd & UART_STRATEGY_CMD_CLEAR_STATS) != 0U) {
            MyUart_ClearStats();
        }
        g_uart_strategy_cmd = 0U;
        g_uart_strategy_ack++;
    }

    /* 刷新 SWD 只读快照，供 r4/r7 基准脚本读取 */
    {
        MyUart_Stats_t st = {0};
        uart_strategy_stats_t ss = {0};

        MyUart_GetStats(&st);
        {
            uint32_t primask = __get_PRIMASK();
            __disable_irq();
            if (s_active != NULL) {
                s_active->get_stats(&ss);
            }
            __set_PRIMASK(primask);
        }

        snap.rx_total           = st.rx_total;
        snap.rx_dropped         = st.rx_dropped;
        snap.tx_total           = st.tx_total;
        snap.tx_dropped         = st.tx_dropped;
        snap.tx_sent            = st.tx_sent;
        snap.rx_ore             = st.rx_ore;
        snap.rx_fe              = st.rx_fe;
        snap.rx_ne              = st.rx_ne;
        snap.rx_pe              = st.rx_pe;
        snap.rx_idle_events     = st.rx_idle_events;
        snap.rx_dma_wrap        = st.rx_dma_wrap;
        snap.rx_dma_err         = st.rx_dma_err;
        snap.switch_count       = g_uart_strategy_switch_count;
        snap.switch_last_result = g_uart_strategy_last_result;
        snap.rx_available       = ss.rx_available;
        snap.rx_capacity        = ss.rx_capacity;
        snap.rx_peak            = st.rx_peak;
        snap.tx_peak            = st.tx_peak;
        snap.last_rx_byte       = st.last_rx_byte;
        snap.active_mode        = g_uart_strategy_mode;
        snap.req_mode           = g_uart_strategy_req;
        snap.cmd_ack            = g_uart_strategy_ack;
        snap.rx_isr_cnt         = st.rx_isr_cnt;

        g_uart_bench = snap;
    }
}

/* ================= 供 My_Usart 中断/主循环分发 ================= */

void uart_strategy_poll(void)
{
    if (s_active != NULL && s_active->poll != NULL) {
        s_active->poll();
    }
}

void uart_strategy_on_dma_ht(void)
{
    if (s_active != NULL && s_active->on_dma_ht != NULL) {
        s_active->on_dma_ht();
    }
}

void uart_strategy_on_dma_tc(void)
{
    if (s_active != NULL && s_active->on_dma_tc != NULL) {
        s_active->on_dma_tc();
    }
}

void uart_strategy_on_uart_idle(void)
{
    if (s_active != NULL && s_active->on_uart_idle != NULL) {
        s_active->on_uart_idle();
    }
}

void uart_strategy_on_rxne(uint8_t byte)
{
    if (s_active != NULL && s_active->on_rxne != NULL) {
        s_active->on_rxne(byte);
    }
}

void uart_strategy_on_dma_err(void)
{
    if (s_active != NULL && s_active->on_dma_err != NULL) {
        s_active->on_dma_err();
    }
}

uint16_t uart_strategy_read(uint8_t *dst, uint16_t len)
{
    if (s_active == NULL || s_active->read == NULL) {
        return 0U;
    }
    return s_active->read(dst, len);
}

void uart_strategy_flush_rx(void)
{
    if (s_active != NULL) {
        s_active->flush();
    }
}
