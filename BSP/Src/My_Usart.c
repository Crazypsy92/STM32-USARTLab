/**
  ******************************************************************************
  * @file    My_Usart.c
  * @brief   USART1（PA9/PA10）+ DMA1_Channel5 接收 + 环形 TX 驱动
  * @details RX 缓冲内核由 uart_strategy_* 策略表提供（默认 Ring = 原 R1~R3
  *          基线）；本文件只保留公共硬件入口、USART 错误处理、TX 路径与
  *          USART/DMA 中断到策略的分发。
  ******************************************************************************
  */

#include "My_Usart.h"
#include "uart_strategy.h"

#include <string.h>

/* 编译期检查：环形队列/DMA 缓存必须是 2 的幂 */
_Static_assert((UART_RX_DMA_SIZE  & (UART_RX_DMA_SIZE  - 1U)) == 0U, "UART_RX_DMA_SIZE must be power of two");
_Static_assert((UART_RX_RING_SIZE & (UART_RX_RING_SIZE - 1U)) == 0U, "UART_RX_RING_SIZE must be power of two");
_Static_assert((UART_TX_RING_SIZE & (UART_TX_RING_SIZE - 1U)) == 0U, "UART_TX_RING_SIZE must be power of two");

#define UART_SR_ERROR_MASK (USART_SR_ORE | USART_SR_FE | USART_SR_NE | USART_SR_PE)

/* 全局句柄实例 */
MyUart_Handle_t hMyUart;

/* ================= 私有函数 ================= */

/** @brief 清 DMA1_Ch5 的 HT/TC/TE 标志（固定 USART1_RX 通道） */
static void myuart_dma_clear_flags(void)
{
    LL_DMA_ClearFlag_HT5(hMyUart.Dma);
    LL_DMA_ClearFlag_TC5(hMyUart.Dma);
    LL_DMA_ClearFlag_TE5(hMyUart.Dma);
}

/** @brief 关闭 DMA 通道并等待硬件 EN 清零（有限自旋，绝不无限等待） */
static void myuart_dma_disable_wait(void)
{
    uint32_t spin = 100000U;

    LL_DMA_DisableChannel(hMyUart.Dma, hMyUart.DmaChannel);
    while ((LL_DMA_IsEnabledChannel(hMyUart.Dma, hMyUart.DmaChannel) != 0U) &&
           (spin-- != 0U)) {
    }
}

/**
 * @brief 按策略要求配置/重启 DMA1_Ch5 接收
 * @note  不改 USART 的 DMA 请求/IDLE 中断使能；重启路径（中断里）也安全。
 */
static void myuart_dma_program(uint8_t *buf, uint16_t len,
                               uint8_t circular, uint8_t enable_ht)
{
    DMA_TypeDef *dma = hMyUart.Dma;
    uint32_t ch = hMyUart.DmaChannel;

    myuart_dma_disable_wait();

    LL_DMA_SetDataTransferDirection(dma, ch, LL_DMA_DIRECTION_PERIPH_TO_MEMORY);
    LL_DMA_SetChannelPriorityLevel(dma, ch, LL_DMA_PRIORITY_MEDIUM);
    LL_DMA_SetMode(dma, ch, (circular != 0U) ? LL_DMA_MODE_CIRCULAR : LL_DMA_MODE_NORMAL);
    LL_DMA_SetPeriphIncMode(dma, ch, LL_DMA_PERIPH_NOINCREMENT);
    LL_DMA_SetMemoryIncMode(dma, ch, LL_DMA_MEMORY_INCREMENT);
    LL_DMA_SetPeriphSize(dma, ch, LL_DMA_PDATAALIGN_BYTE);
    LL_DMA_SetMemorySize(dma, ch, LL_DMA_MDATAALIGN_BYTE);
    LL_DMA_ConfigAddresses(dma, ch,
                           LL_USART_DMA_GetRegAddr(hMyUart.Usart),
                           (uint32_t)buf,
                           LL_DMA_DIRECTION_PERIPH_TO_MEMORY);
    LL_DMA_SetDataLength(dma, ch, len);

    myuart_dma_clear_flags();
    if (enable_ht != 0U) {
        LL_DMA_EnableIT_HT(dma, ch);
    } else {
        LL_DMA_DisableIT_HT(dma, ch);
    }
    LL_DMA_EnableIT_TC(dma, ch);
    LL_DMA_EnableIT_TE(dma, ch);
    LL_DMA_EnableChannel(dma, ch);
}

/** @brief 发送中断处理：从 TX 环取一个字节写入 DR，环空则关闭 TXEIE */
static void myuart_tx_isr(void)
{
    uint8_t byte;

    if (ring_buffer_get(&hMyUart.TxRing, &byte)) {
        LL_USART_TransmitData8(hMyUart.Usart, byte);
        hMyUart.Stats.tx_sent++;
    } else {
        LL_USART_DisableIT_TXE(hMyUart.Usart);
    }
}

/** @brief 只统计 USART 错误标志（清标志由调用方的 SR/DR 读序列完成） */
static void myuart_count_errors(uint32_t sr)
{
    if ((sr & USART_SR_ORE) != 0U) { hMyUart.Stats.rx_ore++; }
    if ((sr & USART_SR_FE)  != 0U) { hMyUart.Stats.rx_fe++;  }
    if ((sr & USART_SR_NE)  != 0U) { hMyUart.Stats.rx_ne++;  }
    if ((sr & USART_SR_PE)  != 0U) { hMyUart.Stats.rx_pe++;  }
}

/* ================= RX 策略使用的硬件控制 ================= */

/**
 * @brief 彻底停止 USART1/DMA1_Ch5 接收并清挂起标志
 * @note  调用者必须已关闭全局中断（PRIMASK）或在初始化阶段单线程调用。
 *        不清 TXE/UE，未发送完的 TX 环数据在切换后继续发送。
 */
void MyUart_RxHwShutdown(void)
{
    USART_TypeDef *u = hMyUart.Usart;
    DMA_TypeDef *dma = hMyUart.Dma;
    uint32_t ch = hMyUart.DmaChannel;

    LL_USART_DisableIT_RXNE(u);      /* 从 RxneIdle 切回 DMA：先关 RXNEIE */
    LL_USART_DisableIT_IDLE(u);
    LL_USART_DisableDMAReq_RX(u);
    LL_DMA_DisableIT_HT(dma, ch);
    LL_DMA_DisableIT_TC(dma, ch);
    LL_DMA_DisableIT_TE(dma, ch);
    myuart_dma_disable_wait();
    myuart_dma_clear_flags();

    /* 读 SR 再读 DR：清除 IDLE/RXNE 及 ORE/FE/NE/PE 挂起位 */
    (void)u->SR;
    (void)u->DR;

    NVIC_ClearPendingIRQ(USART1_IRQn);
    NVIC_ClearPendingIRQ(DMA1_Channel5_IRQn);
}

/**
 * @brief 初始化新策略时配置 DMA 并恢复 USART1 接收
 * @note  必须在关中断状态下调用；先清 USART 残留标志再打开 DMA 请求/IDLE。
 */
void MyUart_RxHwConfigure(uint8_t *buf, uint16_t len,
                          uint8_t circular, uint8_t enable_ht)
{
    USART_TypeDef *u = hMyUart.Usart;

    LL_USART_DisableIT_RXNE(u);      /* 从 RxneIdle 切回 DMA：先关 RXNEIE */
    LL_USART_DisableIT_IDLE(u);
    LL_USART_DisableDMAReq_RX(u);
    myuart_dma_program(buf, len, circular, enable_ht);

    (void)u->SR;                     /* 读 SR 再读 DR 清残留字节/错误/IDLE */
    (void)u->DR;
    NVIC_ClearPendingIRQ(USART1_IRQn);
    NVIC_ClearPendingIRQ(DMA1_Channel5_IRQn);

    LL_USART_EnableDMAReq_RX(u);     /* 重开 CR3.DMAR */
    LL_USART_EnableIT_IDLE(u);
}

/**
 * @brief 无 DMA 的 RXNE+IDLE 接收配置（RxneIdle init 使用）
 * @note  关 DMA 通道/中断、清 CR3.DMAR 与所有挂起标志后再开 RXNEIE+IDLEIE。
 */
void MyUart_RxHwConfigureRxne(void)
{
    USART_TypeDef *u = hMyUart.Usart;
    DMA_TypeDef *dma = hMyUart.Dma;
    uint32_t ch = hMyUart.DmaChannel;

    LL_USART_DisableIT_RXNE(u);
    LL_USART_DisableIT_IDLE(u);
    LL_USART_DisableDMAReq_RX(u);

    LL_DMA_DisableIT_HT(dma, ch);
    LL_DMA_DisableIT_TC(dma, ch);
    LL_DMA_DisableIT_TE(dma, ch);
    myuart_dma_disable_wait();
    myuart_dma_clear_flags();

    (void)u->SR;                     /* 读 SR 再读 DR 清 IDLE/RXNE/错误 */
    (void)u->DR;
    NVIC_ClearPendingIRQ(USART1_IRQn);
    NVIC_ClearPendingIRQ(DMA1_Channel5_IRQn);

    LL_USART_EnableIT_RXNE(u);
    LL_USART_EnableIT_IDLE(u);
}

/**
 * @brief 仅重新武装 DMA（USART 的 DMA/IDLE 使能保持不动）
 * @note  TC/IDLE 中断内直接调用：用于 Normal 模式切换缓冲区或重启循环 DMA。
 */
void MyUart_RxDmaRestart(uint8_t *buf, uint16_t len,
                         uint8_t circular, uint8_t enable_ht)
{
    myuart_dma_program(buf, len, circular, enable_ht);
}

/* ================= 初始化 ================= */

void MyUart_Init(void)
{
    /* 1. 绑定硬件实例 */
    hMyUart.Usart      = MY_USART_INSTANCE;
    hMyUart.Dma        = MY_DMA_INSTANCE;
    hMyUart.DmaChannel = MY_DMA_CH_RX;

    /* 2. 清零运行态（RX 缓冲与策略状态由共享 union 池在切换时重置） */
    memset(&hMyUart.Stats, 0, sizeof(hMyUart.Stats));
    hMyUart.RxDmaPos = 0U;

    ring_buffer_init(&hMyUart.TxRing, hMyUart.TxRingStorage, UART_TX_RING_SIZE);

    /* 3. 清掉上电/复位后残留的 USART 标志，避免一开中断就误触发 */
    (void)MY_USART_INSTANCE->SR;
    (void)MY_USART_INSTANCE->DR;

    /* 4. 默认上电策略：Ring（保持 R1~R3 基线与 VOFA+ 兼容） */
    LL_USART_DisableIT_TXE(hMyUart.Usart);
    (void)uart_strategy_switch(UART_BUF_MODE_RING);
}

/* ================= RX 轮询/读取 ================= */

void MyUart_Poll_Rx(void)
{
    uint32_t primask;

    primask = __get_PRIMASK();
    __disable_irq();
    uart_strategy_poll();
    __set_PRIMASK(primask);
}

uint16_t MyUart_Read(uint8_t *dst, uint16_t len)
{
    if (dst == NULL || len == 0U) {
        return 0U;
    }
    return uart_strategy_read(dst, len);
}

uint8_t MyUart_Read_Byte(uint8_t *pByte)
{
    if (pByte == NULL) {
        return 0U;
    }
    return (uart_strategy_read(pByte, 1U) == 1U) ? 1U : 0U;
}

uint16_t MyUart_Available(void)
{
    uart_strategy_stats_t ss;
    uint32_t primask;

    memset(&ss, 0, sizeof(ss));
    primask = __get_PRIMASK();
    __disable_irq();
    if (uart_strategy_current() != NULL) {
        uart_strategy_current()->get_stats(&ss);
    }
    __set_PRIMASK(primask);
    return ss.rx_available;
}

/* ================= TX ================= */

uint16_t MyUart_Write(const uint8_t *src, uint16_t len)
{
    uint16_t accepted;

    if (src == NULL || len == 0U) {
        return 0U;
    }

    accepted = ring_buffer_write(&hMyUart.TxRing, src, len);
    hMyUart.Stats.tx_total   += accepted;
    hMyUart.Stats.tx_dropped += (uint32_t)(len - accepted);

    if (ring_buffer_used(&hMyUart.TxRing) > hMyUart.Stats.tx_peak) {
        hMyUart.Stats.tx_peak = ring_buffer_used(&hMyUart.TxRing);
    }

    if (accepted > 0U) {
        /* TXE 中断里会续发；重复使能是幂等的 */
        LL_USART_EnableIT_TXE(hMyUart.Usart);
    }
    return accepted;
}

uint8_t MyUart_Send_Async(const uint8_t *pData, uint16_t len)
{
    if (pData == NULL || len == 0U) {
        return 0U;
    }
    if (ring_buffer_free(&hMyUart.TxRing) < len) {
        hMyUart.Stats.tx_dropped += len;
        return 0U;
    }
    return (MyUart_Write(pData, len) == len) ? 1U : 0U;
}

uint16_t MyUart_TxSpace(void)
{
    return ring_buffer_free(&hMyUart.TxRing);
}

uint16_t MyUart_TxUsed(void)
{
    return ring_buffer_used(&hMyUart.TxRing);
}

void MyUart_FlushRx(void)
{
    uint32_t primask = __get_PRIMASK();

    __disable_irq();
    uart_strategy_flush_rx();
    __set_PRIMASK(primask);
}

void MyUart_ClearStats(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    memset(&hMyUart.Stats, 0, sizeof(hMyUart.Stats));
    __set_PRIMASK(primask);
}

void MyUart_GetStats(MyUart_Stats_t *out)
{
    uint32_t primask;

    if (out == NULL) {
        return;
    }
    primask = __get_PRIMASK();
    __disable_irq();
    *out = hMyUart.Stats;
    __set_PRIMASK(primask);
}

/* ================= 中断处理 ================= */

void MyUart_USART_IRQHandler(void)
{
    USART_TypeDef *u = hMyUart.Usart;
    uint32_t sr = u->SR;
    uint8_t idle_event = ((sr & USART_SR_IDLE) != 0U) ? 1U : 0U;
    uint8_t rx_event = 0U;
    uint8_t rxne_mode = (LL_USART_IsEnabledIT_RXNE(u) != 0U) ? 1U : 0U;

    /* 1. 错误标志：ORE/FE/NE/PE。读 SR 再读 DR 清除；RXNE 模式下若同一次
     *    中断里 DR 有有效字节，交给策略而不是丢弃。 */
    if ((sr & UART_SR_ERROR_MASK) != 0U) {
        myuart_count_errors(sr);
        rx_event = 1U;
        if (rxne_mode != 0U && (sr & USART_SR_RXNE) != 0U) {
            uart_strategy_on_rxne((uint8_t)(u->DR & 0xFFU));
        } else {
            (void)u->SR;
            (void)u->DR;
        }
    }

    /* 2. TXE：继续发 TX 环里的数据 */
    if (LL_USART_IsEnabledIT_TXE(u) && LL_USART_IsActiveFlag_TXE(u)) {
        myuart_tx_isr();
    }

    /* 3. RXNE 单字节进环（RxneIdle）。每次中断最多搬 16 字节，避免连续
     *    数据流长时间占用 ISR，其余字节由下一次中断或主循环 poll 兜底。 */
    if (rxne_mode != 0U) {
        for (uint8_t n = 0U; n < 16U; n++) {
            uint32_t s2 = u->SR;

            if ((s2 & UART_SR_ERROR_MASK) != 0U) {
                myuart_count_errors(s2);
                if ((s2 & USART_SR_RXNE) == 0U) {
                    (void)u->SR;
                    (void)u->DR;
                    continue;
                }
            }
            if ((s2 & USART_SR_RXNE) == 0U) {
                break;
            }
            uart_strategy_on_rxne((uint8_t)(u->DR & 0xFFU));
        }
    }

    /* 4. IDLE：清标志（读 SR 再读 DR）；若 RXNE 数据尚未取走则先交给策略 */
    if (idle_event != 0U) {
        uint32_t s3 = u->SR;

        if ((s3 & USART_SR_IDLE) != 0U) {
            if (rxne_mode != 0U && (s3 & USART_SR_RXNE) != 0U) {
                uart_strategy_on_rxne((uint8_t)(u->DR & 0xFFU));
            } else {
                (void)u->DR;
            }
        }
        uart_strategy_on_uart_idle();
    } else if (rx_event != 0U) {
        uart_strategy_poll();   /* 纯错误事件：仍搬运一次 DMA 增量 */
    }
}

void MyUart_DMA_IRQHandler(void)
{
    DMA_TypeDef *dma = hMyUart.Dma;

    if (LL_DMA_IsActiveFlag_HT5(dma)) {
        LL_DMA_ClearFlag_HT5(dma);
        uart_strategy_on_dma_ht();
    }
    if (LL_DMA_IsActiveFlag_TC5(dma)) {
        LL_DMA_ClearFlag_TC5(dma);
        uart_strategy_on_dma_tc();
    }
    if (LL_DMA_IsActiveFlag_TE5(dma)) {
        LL_DMA_ClearFlag_TE5(dma);
        uart_strategy_on_dma_err();
    }
}
