/**
 * @file    bsp_can.h
 * @brief   当前 STM32F103C8T6 板级 CAN 接口（中断 + 非阻塞发送队列）。
 * @details 本层封装 CAN1 时钟、PB8/PB9 引脚复用、板级位时序，
 *          并管理 32 帧发送队列、32 帧接收队列及 TX/RX0/SCE 中断。
 *          应用层只依赖本头文件，不直接访问 bxCAN 寄存器。
 */
#ifndef BSP_CAN_H
#define BSP_CAN_H

#include <stdint.h>
#include "can_frame.h"

/** @brief 板级 CAN 工作模式。 */
typedef enum
{
    BSP_CAN_MODE_NORMAL = 0,     /**< 真实 CAN 总线通信。 */
    BSP_CAN_MODE_LOOPBACK,       /**< 内部回环。 */
    BSP_CAN_MODE_SILENT,         /**< 静默监听总线。 */
    BSP_CAN_MODE_SILENT_LOOPBACK /**< 静默内部回环，不主动驱动 CAN_TX。 */
} bsp_can_mode_t;

/** @brief 默认 CAN 模式；双节点总线测试使用 NORMAL 模式。 */
#ifndef BSP_CAN_DEFAULT_MODE
#define BSP_CAN_DEFAULT_MODE BSP_CAN_MODE_NORMAL
#endif

/** @brief 当前板级 CAN 默认波特率，单位 bit/s。 */
#define BSP_CAN_DEFAULT_BITRATE_HZ (500000U)

/** @brief 发送队列深度：32 帧，可完整吸收 24 帧背靠背突发。 */
#define BSP_CAN_TX_QUEUE_LEN (32U)
/** @brief 软件接收队列深度：32 帧（含 DWT 时间戳）。 */
#define BSP_CAN_RX_QUEUE_LEN (32U)

/**
 * @brief 板级 CAN 运行统计（队列、FIFO 溢出、错误状态机）。
 * @note 所有字段均为 32 位或更窄的自然对齐值，单核上单次读取原子。
 *       通过 BSP_CAN_GetStats() 取得只读快照指针。
 */
typedef struct
{
    uint32_t tx_enqueued;   /**< 成功入队帧数 */
    uint32_t tx_sent;       /**< TX 中断确认发送成功（TXOK）帧数 */
    uint32_t tx_failed;     /**< 发送失败/仲裁丢失帧数 */
    uint32_t tx_dropped;    /**< 队列满丢弃帧数 */
    uint32_t tx_queue_peak; /**< 发送队列历史最大占用 */
    uint32_t rx_received;   /**< RX0 中断搬入软件队列的帧数 */
    uint32_t rx_dropped;    /**< FIFO 溢出事件 + 软件接收队列满丢弃 */
    uint32_t fifo_overrun_count; /**< FOVR0 置位事件次数 */
    uint32_t ew_count;      /**< Error Warning 上升沿次数 */
    uint32_t ep_count;      /**< Error Passive 上升沿次数 */
    uint32_t boff_count;    /**< Bus-Off 上升沿次数 */
    uint32_t boff_recover_us; /**< 最近一次 Bus-Off 进入→退出耗时（µs） */
    uint16_t tec;           /**< 发送错误计数器 */
    uint16_t rec;           /**< 接收错误计数器 */
    uint8_t  last_lec;      /**< 最近 ESR.LEC 原始编码 */
    uint8_t  error_warning; /**< 当前 Error Warning 状态 */
    uint8_t  error_passive; /**< 当前 Error Passive 状态 */
    uint8_t  bus_off;       /**< 当前 Bus-Off 状态 */
    uint8_t  fifo0_overrun; /**< 自复位以来是否发生过 FIFO0 溢出 */
} bsp_can_stats_t;

/**
 * @brief 按板级默认参数（500 kbit/s）初始化 CAN1。
 * @return can_status_t 操作结果。
 */
can_status_t BSP_CAN_Init(void);

/**
 * @brief 按指定工作模式和默认 500 kbit/s 初始化 CAN1。
 * @param[in] mode CAN 工作模式。
 * @return can_status_t 操作结果。
 */
can_status_t BSP_CAN_InitWithMode(bsp_can_mode_t mode);

/**
 * @brief 按指定工作模式和波特率初始化 CAN1。
 * @param[in] mode CAN 工作模式。
 * @param[in] bitrate_hz 目标波特率，当前参数表支持 250000 / 500000。
 * @return can_status_t 操作结果；不支持的波特率返回 PARAM。
 * @note 250 kbit/s 为后续双板波特率失配故障注入预留。
 */
can_status_t BSP_CAN_InitWithBitrate(bsp_can_mode_t mode, uint32_t bitrate_hz);

/**
 * @brief 停止 CAN1 并关闭 CAN1 外设时钟与 NVIC 中断。
 * @return can_status_t 操作结果。
 */
can_status_t BSP_CAN_DeInit(void);

/**
 * @brief 非阻塞发送：立即装填空闲邮箱，否则入队；队列满返回 BUSY。
 * @param[in] frame 待发送报文。
 * @return can_status_t
 * @retval CAN_STATUS_OK 已装入邮箱或已入队，不存在阻塞等待。
 * @retval CAN_STATUS_ERROR_BUSY 32 帧队列已满，帧被丢弃且 tx_dropped 已累加。
 * @retval CAN_STATUS_ERROR_STATE CAN 未就绪。
 * @retval CAN_STATUS_ERROR_PARAM 帧参数非法（由底层装填时丢弃并计 tx_failed）。
 * @note 最坏入队耗时为一次短临界区（微秒级），远小于 1 ms。
 */
can_status_t BSP_CAN_Transmit(const can_frame_t *frame);

/**
 * @brief 从软件接收队列取一帧（非阻塞）。
 * @param[out] frame 接收帧输出缓冲区。
 * @param[out] timestamp_cycles RX0 中断搬运时刻的 DWT 周期戳；可为 NULL。
 * @return can_status_t
 * @retval CAN_STATUS_OK 成功取出一帧。
 * @retval CAN_STATUS_NO_MESSAGE 软件队列为空。
 * @retval CAN_STATUS_ERROR_STATE CAN 未就绪。
 * @retval CAN_STATUS_ERROR_PARAM frame 为 NULL。
 */
can_status_t BSP_CAN_Receive(can_frame_t *frame, uint32_t *timestamp_cycles);

/**
 * @brief 设置 CAN 接收 ID 掩码过滤器。
 * @param[in] filter ID、ID 掩码和 ID 格式。
 * @return can_status_t 操作结果。
 * @note 当前仅实现一个 32 位过滤器，匹配成功的帧进入 FIFO0；
 *       Bank1/Bank2 会被关闭。需要多 ID 请用 BSP_CAN_SetFilterDual/Triple。
 */
can_status_t BSP_CAN_SetFilter(const can_filter_t *filter);

/**
 * @brief 同时设置业务帧（Bank0）与对端心跳帧（Bank1）接收过滤器。
 * @param[in] primary   Bank0 过滤条件（业务 ID），不能为 NULL。
 * @param[in] secondary Bank1 过滤条件（对端心跳 ID）；NULL 表示关闭 Bank1。
 * @return can_status_t 操作结果。
 * @note 两个 Bank 均路由 FIFO0，整段切换在关中断 + FINIT 内完成。
 *       等价于 BSP_CAN_SetFilterTriple(primary, secondary, NULL)。
 */
can_status_t BSP_CAN_SetFilterDual(const can_filter_t *primary,
                                   const can_filter_t *secondary);

/**
 * @brief 同时设置 Bank0（业务）/ Bank1（心跳）/ Bank2（TP）三路接收过滤器。
 * @param[in] primary   Bank0 过滤条件（业务 ID），不能为 NULL。
 * @param[in] secondary Bank1 过滤条件（对端心跳 ID）；NULL 表示关闭 Bank1。
 * @param[in] tertiary  Bank2 过滤条件（对端 TP ID）；NULL 表示关闭 Bank2。
 * @return can_status_t 操作结果。
 * @note 三路均路由 FIFO0，整段切换在关中断 + FINIT 内原子完成，
 *       避免运行中出现“只收到其中一类 ID”的半配置状态。
 */
can_status_t BSP_CAN_SetFilterTriple(const can_filter_t *primary,
                                     const can_filter_t *secondary,
                                     const can_filter_t *tertiary);

/**
 * @brief 读取 CAN 控制器错误状态（寄存器实时快照）。
 * @param[out] status 错误状态输出结构体。
 * @return can_status_t 操作结果。
 */
can_status_t BSP_CAN_GetErrorStatus(can_error_status_t *status);

/**
 * @brief 获取板级 CAN 运行统计只读快照。
 * @return 统计结构体指针；CAN 未初始化时仍可读取队列计数。
 */
const volatile bsp_can_stats_t *BSP_CAN_GetStats(void);

/**
 * @brief 复位统计计数并清空软件收发队列与 FOVR0 标志（测试重启用）。
 * @note 会短暂关闭全局中断，只允许在主循环上下文调用。
 */
void BSP_CAN_ResetStats(void);

/**
 * @brief 板级 CAN 周期服务：处理 Rx Stall 到期恢复与错误状态轮询。
 * @note 主循环每轮调用；不阻塞。
 */
void BSP_CAN_Task(void);

/**
 * @brief 临时屏蔽 RX0 中断（FMPIE0/FOVIE0），到期由 BSP_CAN_Task() 自动恢复。
 * @param[in] stall_ms 屏蔽时长，单位 ms。
 * @note 仅用于复现 FIFO0 溢出；正常业务禁止调用。
 */
void BSP_CAN_StallRx(uint32_t stall_ms);

/**
 * @brief 获取当前板级 CAN 波特率。
 * @return 当前波特率，单位 bit/s。
 */
uint32_t BSP_CAN_GetBitrate(void);

/* 中断入口：由 Core/Src/stm32f1xx_it.c 的向量处理函数调用。 */
void BSP_CAN_TX_IRQHandler(void);   /**< USB_HP_CAN1_TX_IRQHandler */
void BSP_CAN_RX0_IRQHandler(void);  /**< USB_LP_CAN1_RX0_IRQHandler */
void BSP_CAN_SCE_IRQHandler(void);  /**< CAN1_SCE_IRQHandler */

#endif /* BSP_CAN_H */
