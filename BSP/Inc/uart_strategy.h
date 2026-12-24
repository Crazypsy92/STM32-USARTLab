/**
 * @file    uart_strategy.h
 * @brief   USART1 RX 多缓冲策略接口（工厂 + 策略模式，零动态分配）
 * @details 每个策略是一张 const 函数指针表，只负责 RX 环形/双缓存内核；
 *          TX 路径、USART 错误标志、IDLE/RXNE/DMA 中断入口仍由 My_Usart 统一管理。
 *          运行期切换通过 uart_strategy_switch() 完成：关中断 -> 停 USART/DMA
 *          接收 -> 清挂起标志 -> 旧策略 deinit -> 新策略 init -> 恢复中断。
 *          第 4 策略 RxneIdle 完全不使用 DMA，改由 RXNE + IDLE 中断逐字节收数。
 */

#ifndef __UART_STRATEGY_H__
#define __UART_STRATEGY_H__

#include <stdint.h>
#include "ring_buffer.h"
#include "My_Usart.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UART_BUF_MODE_RING      = 0,  /**< 现有基线：64 B DMA + 1024 B 软件环 */
    UART_BUF_MODE_PINGPONG  = 1,  /**< 物理 2x512 B 循环 DMA + 1024 B 就绪环 */
    UART_BUF_MODE_SIMDOUBLE = 2,  /**< 2x512 B 模拟双缓存（DMA Normal 切换） */
    UART_BUF_MODE_RXNEIDLE  = 3,  /**< 无 DMA：RXNE 逐字节中断 + IDLE 帧分界 + 1024 B 软环 */
    UART_BUF_MODE_COUNT     = 4,
    UART_BUF_MODE_NONE      = 0xFF
} uart_buf_mode_t;

/** @brief 策略自身维护的 RX 视图（统计数值同时镜像在 hMyUart.Stats） */
typedef struct {
    uint32_t rx_total;        /**< 已成功进入本策略缓冲的字节数 */
    uint32_t rx_dropped;      /**< 因缓冲满被拒绝的字节数 */
    uint32_t rx_idle_events;  /**< 空闲中断次数 */
    uint32_t rx_dma_wrap;     /**< DMA 缓冲回卷次数 */
    uint32_t rx_dma_err;      /**< DMA 传输错误次数 */
    uint16_t rx_peak;         /**< 历史最高水位 */
    uint16_t rx_available;    /**< 当前可读字节数 */
    uint16_t rx_capacity;     /**< 策略声明的总接收容量 */
    uint8_t  last_rx_byte;    /**< 最近收到的字节 */
} uart_strategy_stats_t;

/**
 * @brief 统一 RX 缓冲策略接口（const 函数指针表，零 malloc）
 * @note  init 负责按本策略配置 DMA1_Channel5 并恢复接收；deinit 只清软件状态。
 *        所有 on_* 均在 USART1/DMA1_Ch5 中断（同为抢占优先级 3）里调用。
 */
typedef struct {
    const char *name;                     /**< 显示/日志名 */
    uint8_t     mode;                     /**< uart_buf_mode_t */
    uint16_t    rx_capacity;              /**< 逻辑接收容量（字节） */
    uint16_t    rx_ram_bytes;             /**< RX 专用静态 RAM 估算（字节） */

    uint8_t  (*init)(void);
    void     (*deinit)(void);
    void     (*on_dma_ht)(void);
    void     (*on_dma_tc)(void);
    void     (*on_uart_idle)(void);
    void     (*on_rxne)(uint8_t byte);    /**< RXNE 单字节事件（仅 RxneIdle，可为 NULL） */
    void     (*on_dma_err)(void);
    void     (*poll)(void);               /**< 主循环兜底搬运（可为空操作） */
    uint16_t (*read)(uint8_t *dst, uint16_t len);
    void     (*flush)(void);
    void     (*get_stats)(uart_strategy_stats_t *out);
} uart_buf_strategy_t;

/* 四个独立策略实例（const 表） */
extern const uart_buf_strategy_t uart_strategy_ring;
extern const uart_buf_strategy_t uart_strategy_pingpong;
extern const uart_buf_strategy_t uart_strategy_simdouble;
extern const uart_buf_strategy_t uart_strategy_rxne;

/* ================= 共享 RX union 内存池（仅策略实现使用） =================
 * 四个策略运行期严格互斥，全部静态可写 RX 状态都落在 uart_strategy.c
 * 内的同一个 union 中；切换时在关中断/停 DMA 后整体清零，避免跨策略残留。
 * 前三个视图的第一个成员是 DMA 目标缓存（union 基址 4 字节对齐）；
 * RxneIdle 不用 DMA，仅包含 1024 B 软环。
 */
typedef struct {
    uint8_t       dma[UART_RX_DMA_SIZE];
    uint16_t      dma_pos;
    ring_buffer_t ring;
    uint8_t       ring_storage[UART_RX_RING_SIZE];
} uart_strategy_ring_pool_t;

typedef struct {
    uint8_t       dma[2U * 512U];
    uint16_t      dma_pos;
    ring_buffer_t ring;
    uint8_t       ring_storage[1024U];
} uart_strategy_pingpong_pool_t;

typedef struct {
    uint8_t  active;
    uint8_t  ready_valid;
    uint8_t  active_pending;
    uint8_t  dropping;
    uint8_t  ready_idx;
    uint16_t ready_len;
    uint16_t ready_pos;
} uart_strategy_simdouble_state_t;

typedef struct {
    uint8_t buf[2U][512U];
    uart_strategy_simdouble_state_t state;
} uart_strategy_simdouble_pool_t;

typedef struct {
    ring_buffer_t ring;
    uint8_t       ring_storage[UART_RX_RING_SIZE];
} uart_strategy_rxne_pool_t;

uart_strategy_ring_pool_t      *uart_strategy_pool_ring(void);
uart_strategy_pingpong_pool_t  *uart_strategy_pool_pingpong(void);
uart_strategy_simdouble_pool_t *uart_strategy_pool_simdouble(void);
uart_strategy_rxne_pool_t      *uart_strategy_pool_rxne(void);
void uart_strategy_pool_reset(void);

/* 工厂 + 安全切换 */
const uart_buf_strategy_t *uart_strategy_get(uart_buf_mode_t mode);
uint8_t uart_strategy_switch(uart_buf_mode_t mode);
const uart_buf_strategy_t *uart_strategy_current(void);

/* 供 My_Usart 中断/主循环分发使用 */
void     uart_strategy_poll(void);
void     uart_strategy_on_dma_ht(void);
void     uart_strategy_on_dma_tc(void);
void     uart_strategy_on_uart_idle(void);
void     uart_strategy_on_rxne(uint8_t byte);
void     uart_strategy_on_dma_err(void);
uint16_t uart_strategy_read(uint8_t *dst, uint16_t len);
void     uart_strategy_flush_rx(void);

/* ================= 运行期入口 / 板级测试邮箱 ================= */
/* 菜单与 SWD 都只写 g_uart_strategy_req；主循环 uart_strategy_task() 执行切换。 */
extern volatile uint8_t  g_uart_strategy_mode;      /**< 当前生效策略 */
extern volatile uint8_t  g_uart_strategy_req;       /**< 请求切换（NONE=无） */
extern volatile uint8_t  g_uart_strategy_cmd;       /**< 命令位图（FLUSH/CLEAR） */
extern volatile uint8_t  g_uart_strategy_ack;       /**< 命令完成计数 */
extern volatile uint32_t g_uart_strategy_switch_count;
extern volatile uint8_t  g_uart_strategy_last_result;

#define UART_STRATEGY_CMD_FLUSH_RX    0x01U
#define UART_STRATEGY_CMD_CLEAR_STATS 0x02U

/** @brief 菜单/应用发起切换请求（异步，由主循环执行） */
void uart_strategy_request(uart_buf_mode_t mode);

/** @brief 主循环任务：处理切换/Flush/Clear 请求并刷新 SWD 快照 */
void uart_strategy_task(void);

/**
 * @brief SWD 只读快照（全部 uint32，固定 92 B，脚本按字解码）
 * @note  g_uart_bench 由主循环刷新；addr 运行时从 ELF 符号解析。
 */
typedef struct {
    uint32_t rx_total;
    uint32_t rx_dropped;
    uint32_t tx_total;
    uint32_t tx_dropped;
    uint32_t tx_sent;
    uint32_t rx_ore;
    uint32_t rx_fe;
    uint32_t rx_ne;
    uint32_t rx_pe;
    uint32_t rx_idle_events;
    uint32_t rx_dma_wrap;
    uint32_t rx_dma_err;
    uint32_t switch_count;
    uint32_t switch_last_result;
    uint32_t rx_available;
    uint32_t rx_capacity;
    uint32_t rx_peak;
    uint32_t tx_peak;
    uint32_t last_rx_byte;
    uint32_t active_mode;
    uint32_t req_mode;
    uint32_t cmd_ack;
    uint32_t rx_isr_cnt;      /* RXNE 单字节事件计数（仅 RxneIdle 递增；占原 reserved 字） */
} UartBench_Snapshot_t;

extern UartBench_Snapshot_t g_uart_bench;

#ifdef __cplusplus
}
#endif

#endif /* __UART_STRATEGY_H__ */
