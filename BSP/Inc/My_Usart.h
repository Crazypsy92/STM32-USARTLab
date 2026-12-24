/**
  ******************************************************************************
  * @file    My_Usart.h
  * @brief   STM32F1 LL 串口驱动：RX 策略（3 种 DMA + RXNE/IDLE）+ 中断发送
  * @details 硬件配置：
  *          - USART1：PA9 = TX（复用推挽），PA10 = RX（浮空输入），115200 8N1
  *          - RX：默认 Ring（DMA1 Channel 5 循环模式 + HT/TC + USART IDLE；
  *                1024 B 软件环）；可切 PingPong / SimDouble / RxneIdle
  *                （RxneIdle 关闭 DMA，用 RXNE + IDLE 中断逐字节入 1024 B 软环）
  *          - TX：512 B 环形队列 + TXE 中断，非阻塞写入，不再使用线性忙等缓冲
  *          环形队列实现见 ring_buffer.h（SPSC 无锁，2 的幂容量）。
  ******************************************************************************
  */

#ifndef __MY_USART_H_
#define __MY_USART_H_

#include "main.h"
#include "ring_buffer.h"

/* ================= 用户配置区 ================= */
#define MY_USART_INSTANCE       USART1               /* 使用的串口号 */
#define MY_USART_BAUDRATE       115200U              /* 波特率 8N1 */

#define MY_DMA_INSTANCE         DMA1                 /* 接收 DMA 控制器 */
#define MY_DMA_CH_RX            LL_DMA_CHANNEL_5     /* USART1_RX = DMA1_Channel5 */
#define MY_DMA_RX_IRQn          DMA1_Channel5_IRQn
#define MY_USART_IRQn           USART1_IRQn

#define UART_RX_DMA_SIZE        64U                  /* DMA 硬件缓存（2 的幂） */
#define UART_RX_RING_SIZE       1024U                /* 软件 RX 环形队列（2 的幂） */
#define UART_TX_RING_SIZE       512U                 /* 软件 TX 环形队列（2 的幂） */

/* ================= 运行统计（OLED 监控用） ================= */
typedef struct {
    uint32_t rx_total;          /* 成功进入 RX 环的字节数 */
    uint32_t rx_dropped;        /* RX 环满丢弃的字节数 */
    uint32_t tx_total;          /* 成功进入 TX 环的字节数 */
    uint32_t tx_dropped;        /* TX 环满拒绝的字节数 */
    uint32_t tx_sent;           /* 实际写入 USART DR 的字节数 */
    uint32_t rx_ore;            /* USART 溢出错误 ORE 次数 */
    uint32_t rx_fe;             /* 帧错误 FE 次数 */
    uint32_t rx_ne;             /* 噪声错误 NE 次数 */
    uint32_t rx_pe;             /* 校验错误 PE 次数 */
    uint32_t rx_idle_events;    /* IDLE 中断次数（帧结束事件） */
    uint32_t rx_isr_cnt;        /* RXNE 单字节事件计数（RxneIdle 每取 1 字节 +1） */
    uint32_t rx_dma_wrap;       /* DMA 循环缓冲回卷次数 */
    uint32_t rx_dma_err;        /* DMA 传输错误次数 */
    uint16_t rx_peak;           /* RX 环历史最高水位 */
    uint16_t tx_peak;           /* TX 环历史最高水位 */
    uint8_t  last_rx_byte;      /* 最近收到的字节（便于 OLED/调试观测） */
} MyUart_Stats_t;

/**
 * @brief 串口驱动句柄
 * @note  所有运行态集中在一个句柄里，中断与主循环共享；
 *        统计字段为 16/32 位对齐访问，Cortex-M3 上读写是原子的。
 */
typedef struct {
    USART_TypeDef *Usart;
    DMA_TypeDef   *Dma;
    uint32_t       DmaChannel;

    uint16_t RxDmaPos;                        /* 菜单显示用：当前策略 DMA 位置 */
    uint8_t  TxRingStorage[UART_TX_RING_SIZE];
    ring_buffer_t TxRing;                     /* 软件 TX 环形队列 */
    MyUart_Stats_t Stats;
} MyUart_Handle_t;

/* ================= 全局变量声明 ================= */
extern MyUart_Handle_t hMyUart;

/* ================= 函数接口声明 ================= */

/**
 * @brief 初始化驱动（必须在 MX_DMA_Init()、MX_USART1_UART_Init() 之后调用）
 * @note  配置并启动 DMA1_Channel5 循环接收、开启 IDLE/HT/TC 中断。
 */
void MyUart_Init(void);

/**
 * @brief 主循环轮询搬运 DMA 数据到 RX 环（非阻塞、可重入保护）
 * @note  IDLE 与 DMA HT/TC 中断里也会自动搬运；主循环调用用于保证
 *        短帧/无 IDLE 场景下的低延迟。内部用短临界区防止与中断重入。
 */
void MyUart_Poll_Rx(void);

/** @brief 从 RX 环批量读取，返回实际读取字节数（无数据返回 0） */
uint16_t MyUart_Read(uint8_t *dst, uint16_t len);

/** @brief 从 RX 环读取一个字节，1=成功，0=空 */
uint8_t MyUart_Read_Byte(uint8_t *pByte);

/** @brief RX 环当前可读字节数 */
uint16_t MyUart_Available(void);

/**
 * @brief 非阻塞写入 TX 环（生产者=主循环）
 * @param src 数据指针
 * @param len 数据长度
 * @return 实际入队字节数（TX 环满时只接受能放下的部分）
 */
uint16_t MyUart_Write(const uint8_t *src, uint16_t len);

/**
 * @brief 兼容旧接口：整帧入队，空间不足则整帧拒绝
 * @return 1=全部入队成功，0=失败（长度非法或 TX 环空间不足）
 */
uint8_t MyUart_Send_Async(const uint8_t *pData, uint16_t len);

/** @brief TX 环剩余可写字节数 */
uint16_t MyUart_TxSpace(void);

/** @brief TX 环当前已用字节数 */
uint16_t MyUart_TxUsed(void);

/** @brief 清空 RX 环（丢弃未读数据；不停止 DMA） */
void MyUart_FlushRx(void);

/** @brief 清空全部统计（不清环形队列数据） */
void MyUart_ClearStats(void);

/** @brief 读取统计快照（主循环调用，内部短临界区） */
void MyUart_GetStats(MyUart_Stats_t *out);

/* ================= 中断入口（在 stm32f1xx_it.c 中调用） ================= */
/** @brief USART1 全局中断：错误标志 / TXE / IDLE */
void MyUart_USART_IRQHandler(void);

/** @brief DMA1_Channel5 中断：HT / TC / TE */
void MyUart_DMA_IRQHandler(void);

/* ================= RX 策略层使用的硬件控制 ================= */
/**
 * @brief 停止 USART1/DMA1_Ch5 接收并清挂起标志
 * @note  调用者必须已在 PRIMASK 临界区或单线程初始化阶段。
 */
void MyUart_RxHwShutdown(void);

/**
 * @brief 配置 DMA1_Ch5 并恢复 USART1 接收（DMA 策略 init 使用）
 * @param buf        接收目标缓存
 * @param len        DMA 传输长度（字节）
 * @param circular   1=循环模式，0=Normal 模式
 * @param enable_ht  1=使能半传输中断，0=不使能
 * @note  进入时先关闭 RXNEIE/IDLEIE/DMAR，再配置 DMA、清残留并重开 DMAR+IDLEIE。
 */
void MyUart_RxHwConfigure(uint8_t *buf, uint16_t len,
                          uint8_t circular, uint8_t enable_ht);

/**
 * @brief 无 DMA 的 RXNE+IDLE 接收配置（RxneIdle init 使用）
 * @note  关闭 DMA1_Ch5 及其中断、清 CR3.DMAR、清 DMA/USART/NVIC 挂起标志，
 *        再使能 RXNEIE + IDLEIE。调用者已处于 PRIMASK 临界区。
 */
void MyUart_RxHwConfigureRxne(void);

/**
 * @brief 仅重新武装 DMA（保持 USART 的 DMA/IDLE 使能）
 * @note  TC/IDLE 中断内调用，用于 Normal 模式换缓冲区或重新启动。
 */
void MyUart_RxDmaRestart(uint8_t *buf, uint16_t len,
                         uint8_t circular, uint8_t enable_ht);

/* 兼容旧命名 */
#define MyUart_ISR_Handler MyUart_USART_IRQHandler

#endif /* __MY_USART_H_ */
