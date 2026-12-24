/**
 * @file    bsp_can.c
 * @brief   STM32F103C8T6 板级 CAN1 配置与接口封装。
 * @details 发送：32 帧环形队列 + TX 邮箱空中断（TMEIE）续发；
 *          接收：RX0 中断把 FIFO0 搬到 32 帧软件队列并打 DWT 时间戳；
 *          错误：SCE 中断（ERRIE/EWGIE/EPVIE/BOFIE，严禁 LECIE）捕获边沿。
 */
#include <stddef.h>
#include <string.h>

#include "bsp_can.h"
#include "can_bxcan.h"
#include "delay.h"
#include "sys_guard.h"
#include "stm32f1xx_ll_bus.h"
#include "stm32f1xx_ll_gpio.h"

/*
 * HSE=8 MHz, SYSCLK=72 MHz, APB1 divider=2, PCLK1=36 MHz.
 * 18 TQ/bit, TQ=111.11 ns, bit time=2.000 us.
 */
#define BSP_CAN_PCLK1_HZ (36000000U)

/** @brief 常用波特率参数表：BRP/BS1/BS2/SJW 均使用实际 TQ 数。 */
typedef struct
{
    uint32_t bitrate_hz;
    uint16_t prescaler;
    uint8_t  bs1_tq;
    uint8_t  bs2_tq;
    uint8_t  sjw_tq;
} bsp_can_timing_t;

/*
 * 500k 默认：36MHz/(4*18)=500k，SP=(1+14)/18=83.33%，SJW=2TQ。
 * 250k 预留：36MHz/(8*18)=250k，同一采样点，用于后续波特率失配注入。
 */
static const bsp_can_timing_t s_timing_table[] =
{
    {250000U, 8U, 14U, 3U, 2U},
    {500000U, 4U, 14U, 3U, 2U}
};

#define BSP_CAN_TIMING_COUNT (sizeof(s_timing_table) / sizeof(s_timing_table[0]))

#define BSP_CAN_TX_MASK (BSP_CAN_TX_QUEUE_LEN - 1U)
#define BSP_CAN_RX_MASK (BSP_CAN_RX_QUEUE_LEN - 1U)

#if ((BSP_CAN_TX_QUEUE_LEN & BSP_CAN_TX_MASK) != 0U) || \
    ((BSP_CAN_RX_QUEUE_LEN & BSP_CAN_RX_MASK) != 0U)
#error "CAN queue length must be a power of two"
#endif

typedef struct
{
    can_frame_t frame;
    uint32_t timestamp_cycles;
} bsp_can_rx_item_t;

static can_bxcan_t s_can1;
static uint32_t s_bitrate_hz = BSP_CAN_DEFAULT_BITRATE_HZ;

static can_frame_t s_tx_queue[BSP_CAN_TX_QUEUE_LEN];
static volatile uint8_t s_tx_head;
static volatile uint8_t s_tx_tail;

static bsp_can_rx_item_t s_rx_queue[BSP_CAN_RX_QUEUE_LEN];
static volatile uint8_t s_rx_head;
static volatile uint8_t s_rx_tail;

static volatile bsp_can_stats_t s_stats;

/* ---- SCE 错误状态机边沿检测（所有写入均在中断关闭或 SCE ISR 内完成） ---- */
static uint8_t  s_prev_ew;
static uint8_t  s_prev_ep;
static uint8_t  s_prev_boff;
static uint8_t  s_boff_armed = 1U;
static uint8_t  s_boff_episode;
static uint32_t s_boff_start_cycles;
static uint32_t s_boff_clear_ms;

/* ---- Rx Stall 测试开关 ---- */
static uint32_t s_rx_stall_until_ms;

/** @brief 将 BSP 工作模式映射为 bxCAN 后端模式。 */
static can_status_t map_mode(bsp_can_mode_t mode, can_bxcan_mode_t *mapped)
{
    if (mapped == NULL)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    switch (mode)
    {
        case BSP_CAN_MODE_NORMAL:
            *mapped = CAN_BXCAN_MODE_NORMAL;
            break;
        case BSP_CAN_MODE_LOOPBACK:
            *mapped = CAN_BXCAN_MODE_LOOPBACK;
            break;
        case BSP_CAN_MODE_SILENT:
            *mapped = CAN_BXCAN_MODE_SILENT;
            break;
        case BSP_CAN_MODE_SILENT_LOOPBACK:
            *mapped = CAN_BXCAN_MODE_SILENT_LOOPBACK;
            break;
        default:
            return CAN_STATUS_ERROR_PARAM;
    }

    return CAN_STATUS_OK;
}

/** @brief 在参数表中查找目标波特率。 */
static const bsp_can_timing_t *find_timing(uint32_t bitrate_hz)
{
    uint32_t i;

    for (i = 0U; i < BSP_CAN_TIMING_COUNT; ++i)
    {
        if (s_timing_table[i].bitrate_hz == bitrate_hz)
        {
            return &s_timing_table[i];
        }
    }
    return NULL;
}

/** @brief 配置 CAN1 部分重映射 2：PB8=RX、PB9=TX，并保留 SWD。 */
static void configure_can_pins(void)
{
    LL_GPIO_InitTypeDef tx = {0};
    LL_GPIO_InitTypeDef rx = {0};

    LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_AFIO |
                             LL_APB2_GRP1_PERIPH_GPIOB);

    /* CAN1 partial remap 2: PB8=RX, PB9=TX.
     * SWJ_CFG is write-only on STM32F1, so re-apply NOJTAG while changing
     * CAN_REMAP; this keeps SWD enabled and releases the JTAG-only pins. */
    MODIFY_REG(AFIO->MAPR,
               (AFIO_MAPR_CAN_REMAP | AFIO_MAPR_SWJ_CFG),
               (AFIO_MAPR_CAN_REMAP_REMAP2 | AFIO_MAPR_SWJ_CFG_JTAGDISABLE));

    LL_GPIO_SetOutputPin(GPIOB, LL_GPIO_PIN_9);

    tx.Pin = LL_GPIO_PIN_9;
    tx.Mode = LL_GPIO_MODE_ALTERNATE;
    tx.Speed = LL_GPIO_SPEED_FREQ_HIGH;
    tx.OutputType = LL_GPIO_OUTPUT_PUSHPULL;
    tx.Pull = LL_GPIO_PULL_UP;
    LL_GPIO_Init(GPIOB, &tx);

    rx.Pin = LL_GPIO_PIN_8;
    rx.Mode = LL_GPIO_MODE_FLOATING;
    LL_GPIO_Init(GPIOB, &rx);
}

/** @brief 清零软件队列与统计（调用者已关中断）。 */
static void clear_state_data_locked(void)
{
    s_tx_head = 0U;
    s_tx_tail = 0U;
    s_rx_head = 0U;
    s_rx_tail = 0U;
    memset((void *)&s_stats, 0, sizeof(s_stats));

    s_prev_ew = 0U;
    s_prev_ep = 0U;
    s_prev_boff = 0U;
    s_boff_armed = 1U;
    s_boff_episode = 0U;
    s_boff_start_cycles = 0U;
    s_boff_clear_ms = GetTick_ms();
}

/** @brief 清零软件状态（带短临界区），不访问 CAN 寄存器。 */
static void clear_software_state(void)
{
    uint32_t primask = __get_PRIMASK();

    __disable_irq();
    clear_state_data_locked();
    __set_PRIMASK(primask);
}

/** @brief 回收 TX 完成事件并更新统计（调用者已关中断或在 TX ISR 内）。 */
static void tx_harvest_locked(void)
{
    uint8_t mask = CAN_BxCAN_ServiceTx(&s_can1);
    uint8_t i;

    for (i = 0U; i < 3U; ++i)
    {
        if ((mask & (uint8_t)(1U << i)) != 0U)
        {
            s_stats.tx_sent++;
        }
        if ((mask & (uint8_t)(1U << (3U + i))) != 0U)
        {
            s_stats.tx_failed++;
        }
    }
}

/**
 * @brief 从发送队列续装硬件邮箱，并按“队列非空或邮箱仍忙”动态开关 TMEIE。
 * @note 调用者必须已关中断（主循环临界区）或正处于 TX ISR。
 */
static void tx_kick_locked(void)
{
    can_status_t status;

    tx_harvest_locked();

    while (s_tx_tail != s_tx_head)
    {
        status = CAN_BxCAN_TransmitNonBlocking(&s_can1, &s_tx_queue[s_tx_tail]);
        if (status == CAN_STATUS_ERROR_BUSY)
        {
            break;
        }

        s_tx_tail = (uint8_t)((s_tx_tail + 1U) & BSP_CAN_TX_MASK);
        if (status != CAN_STATUS_OK)
        {
            s_stats.tx_failed++;   /* 非法帧/状态异常：丢弃并计数，绝不静默丢失 */
        }
    }

    if ((s_tx_tail != s_tx_head) || (CAN_BxCAN_IsTxIdle(&s_can1) == 0U))
    {
        (void)CAN_BxCAN_ConfigInterrupts(&s_can1, CAN_IER_TMEIE, 1U);
    }
    else
    {
        (void)CAN_BxCAN_ConfigInterrupts(&s_can1, CAN_IER_TMEIE, 0U);
    }
}

/** @brief 错误状态轮询与 EW/EP/BOFF 边沿捕获（调用者已关中断或在 SCE ISR 内）。 */
static void update_error_state_locked(void)
{
    can_error_status_t status;
    uint32_t now_ms;
    uint32_t now_cycles;

    if (CAN_BxCAN_GetErrorStatus(&s_can1, &status) != CAN_STATUS_OK)
    {
        return;
    }

    now_ms = GetTick_ms();
    now_cycles = GetCycles();

    s_stats.tec = status.tec;
    s_stats.rec = status.rec;
    /* 读取 ESR 会清 LEC；主循环轮询可能先于 SCE 读到 0，
     * 因此只在 LEC 非 0（确有错误码）时更新，保留最近一次真实错误码。 */
    if (status.last_error_lec != 0U)
    {
        s_stats.last_lec = status.last_error_lec;
    }
    s_stats.error_warning = status.error_warning;
    s_stats.error_passive = status.error_passive;
    s_stats.bus_off = status.bus_off;
    if (status.fifo0_overrun != 0U)
    {
        s_stats.fifo0_overrun = 1U;   /* 粘滞：自复位以来是否发生过溢出 */
    }

    if ((status.error_warning != 0U) && (s_prev_ew == 0U))
    {
        s_stats.ew_count++;
    }
    s_prev_ew = status.error_warning;

    if ((status.error_passive != 0U) && (s_prev_ep == 0U))
    {
        s_stats.ep_count++;
    }
    s_prev_ep = status.error_passive;

    if ((status.bus_off != 0U) && (s_prev_boff == 0U))
    {
        if (s_boff_armed != 0U)
        {
            s_stats.boff_count++;
            s_boff_start_cycles = now_cycles;
            s_boff_episode = 1U;
            s_boff_armed = 0U;
        }
    }
    else if ((status.bus_off == 0U) && (s_prev_boff != 0U))
    {
        s_boff_clear_ms = now_ms;
        if (s_boff_episode != 0U)
        {
            s_stats.boff_recover_us = CyclesToUs(now_cycles - s_boff_start_cycles);
            s_boff_episode = 0U;
        }
    }
    else if ((status.bus_off == 0U) && (s_boff_armed == 0U))
    {
        if ((now_ms - s_boff_clear_ms) >= 500U)
        {
            s_boff_armed = 1U;
        }
    }
    s_prev_boff = status.bus_off;
}

/** @brief 使用板级默认模式初始化 CAN1。 */
can_status_t BSP_CAN_Init(void)
{
    return BSP_CAN_InitWithMode(BSP_CAN_DEFAULT_MODE);
}

/** @brief 使用指定工作模式和板级默认波特率初始化 CAN1。 */
can_status_t BSP_CAN_InitWithMode(bsp_can_mode_t mode)
{
    return BSP_CAN_InitWithBitrate(mode, BSP_CAN_DEFAULT_BITRATE_HZ);
}

/** @brief 使用指定工作模式和参数表波特率初始化 CAN1。 */
can_status_t BSP_CAN_InitWithBitrate(bsp_can_mode_t mode, uint32_t bitrate_hz)
{
    can_bxcan_config_t config;
    can_bxcan_mode_t controller_mode;
    const bsp_can_timing_t *timing;
    can_status_t result;

    timing = find_timing(bitrate_hz);
    if (timing == NULL)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    /* HSE/PLL 启动超时已降级到 HSI 8 MHz 时，PCLK1 不再是 36 MHz，
     * 位时序参数全部失效。此时必须拒绝初始化，由上层显示明确错误态。 */
    if (g_sys_clock_degraded != 0U)
    {
        return CAN_STATUS_ERROR_TIMEOUT;
    }

    result = map_mode(mode, &controller_mode);
    if (result != CAN_STATUS_OK)
    {
        return result;
    }

    if (s_can1.state == CAN_BXCAN_STATE_READY)
    {
        result = BSP_CAN_DeInit();
        if (result != CAN_STATUS_OK)
        {
            return result;
        }
    }

    configure_can_pins();

    LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_CAN1);
    LL_APB1_GRP1_ForceReset(LL_APB1_GRP1_PERIPH_CAN1);
    LL_APB1_GRP1_ReleaseReset(LL_APB1_GRP1_PERIPH_CAN1);

    config.pclk1_hz = BSP_CAN_PCLK1_HZ;
    config.bitrate_hz = timing->bitrate_hz;
    config.prescaler = timing->prescaler;
    config.sjw_tq = timing->sjw_tq;
    config.bs1_tq = timing->bs1_tq;
    config.bs2_tq = timing->bs2_tq;
    config.mode = controller_mode;
    config.auto_bus_off = 1U;
    config.auto_retransmit = 1U;   /* 双节点总线：开启自动重传，避免无 ACK 时帧被丢弃 */
    config.fifo_locked = 1U;

    result = CAN_BxCAN_Init(&s_can1, CAN1, &config);
    if (result != CAN_STATUS_OK)
    {
        LL_APB1_GRP1_DisableClock(LL_APB1_GRP1_PERIPH_CAN1);
        return result;
    }

    clear_software_state();
    s_bitrate_hz = timing->bitrate_hz;

    /* RX0 优先级高于 TX 与 SCE，保证 3 帧硬件 FIFO 被及时搬走。 */
    NVIC_SetPriority(USB_LP_CAN1_RX0_IRQn, 5U);
    NVIC_SetPriority(USB_HP_CAN1_TX_IRQn, 6U);
    NVIC_SetPriority(CAN1_SCE_IRQn, 7U);
    NVIC_ClearPendingIRQ(USB_LP_CAN1_RX0_IRQn);
    NVIC_ClearPendingIRQ(USB_HP_CAN1_TX_IRQn);
    NVIC_ClearPendingIRQ(CAN1_SCE_IRQn);
    NVIC_EnableIRQ(USB_LP_CAN1_RX0_IRQn);
    NVIC_EnableIRQ(USB_HP_CAN1_TX_IRQn);
    NVIC_EnableIRQ(CAN1_SCE_IRQn);

    (void)CAN_BxCAN_ConfigInterrupts(&s_can1, CAN_IER_FMPIE0 | CAN_IER_FOVIE0, 1U);
    (void)CAN_BxCAN_ConfigInterrupts(&s_can1,
                                     CAN_IER_ERRIE | CAN_IER_EWGIE |
                                     CAN_IER_EPVIE | CAN_IER_BOFIE, 1U);

    return CAN_STATUS_OK;
}

/**
 * @brief 停止 CAN1 并关闭 CAN1 外设时钟。
 * @return can_status_t 操作结果。
 */
can_status_t BSP_CAN_DeInit(void)
{
    can_status_t result;

    if (s_can1.state != CAN_BXCAN_STATE_READY)
    {
        return CAN_STATUS_ERROR_STATE;
    }

    NVIC_DisableIRQ(USB_LP_CAN1_RX0_IRQn);
    NVIC_DisableIRQ(USB_HP_CAN1_TX_IRQn);
    NVIC_DisableIRQ(CAN1_SCE_IRQn);
    NVIC_ClearPendingIRQ(USB_LP_CAN1_RX0_IRQn);
    NVIC_ClearPendingIRQ(USB_HP_CAN1_TX_IRQn);
    NVIC_ClearPendingIRQ(CAN1_SCE_IRQn);
    s_rx_stall_until_ms = 0U;

    result = CAN_BxCAN_Stop(&s_can1);
    if (result != CAN_STATUS_OK)
    {
        return result;
    }

    LL_APB1_GRP1_DisableClock(LL_APB1_GRP1_PERIPH_CAN1);
    return CAN_STATUS_OK;
}

/** @brief 非阻塞发送：立即装填空闲邮箱，否则入队；队列满返回 BUSY。 */
can_status_t BSP_CAN_Transmit(const can_frame_t *frame)
{
    uint32_t primask;
    uint8_t next;
    uint8_t used;

    if (s_can1.state != CAN_BXCAN_STATE_READY)
    {
        return CAN_STATUS_ERROR_STATE;
    }
    if (frame == NULL)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    primask = __get_PRIMASK();
    __disable_irq();

    next = (uint8_t)((s_tx_head + 1U) & BSP_CAN_TX_MASK);
    if (next == s_tx_tail)
    {
        s_stats.tx_dropped++;
        __set_PRIMASK(primask);
        return CAN_STATUS_ERROR_BUSY;
    }

    s_tx_queue[s_tx_head] = *frame;
    s_tx_head = next;
    s_stats.tx_enqueued++;

    used = (uint8_t)((s_tx_head - s_tx_tail) & BSP_CAN_TX_MASK);
    if (used > s_stats.tx_queue_peak)
    {
        s_stats.tx_queue_peak = used;
    }

    tx_kick_locked();
    __set_PRIMASK(primask);
    return CAN_STATUS_OK;
}

/** @brief 从软件接收队列取一帧（非阻塞），同时返回 RX0 中断时间戳。 */
can_status_t BSP_CAN_Receive(can_frame_t *frame, uint32_t *timestamp_cycles)
{
    if (s_can1.state != CAN_BXCAN_STATE_READY)
    {
        return CAN_STATUS_ERROR_STATE;
    }
    if (frame == NULL)
    {
        return CAN_STATUS_ERROR_PARAM;
    }
    if (s_rx_tail == s_rx_head)
    {
        return CAN_STATUS_NO_MESSAGE;
    }

    *frame = s_rx_queue[s_rx_tail].frame;
    if (timestamp_cycles != NULL)
    {
        *timestamp_cycles = s_rx_queue[s_rx_tail].timestamp_cycles;
    }
    s_rx_tail = (uint8_t)((s_rx_tail + 1U) & BSP_CAN_RX_MASK);
    return CAN_STATUS_OK;
}

/** @brief 设置当前板级 CAN 接收过滤器（仅 Bank0，关闭 Bank1/Bank2）。 */
can_status_t BSP_CAN_SetFilter(const can_filter_t *filter)
{
    return BSP_CAN_SetFilterDual(filter, NULL);
}

/** @brief 同时设置 Bank0（业务帧）与 Bank1（对端心跳帧）。 */
can_status_t BSP_CAN_SetFilterDual(const can_filter_t *primary,
                                   const can_filter_t *secondary)
{
    return BSP_CAN_SetFilterTriple(primary, secondary, NULL);
}

/** @brief 同一 FINIT 窗口内设置 Bank0（业务）/ Bank1（心跳）/ Bank2（TP）。 */
can_status_t BSP_CAN_SetFilterTriple(const can_filter_t *primary,
                                     const can_filter_t *secondary,
                                     const can_filter_t *tertiary)
{
    uint32_t primask;
    can_status_t result;

    if (s_can1.state != CAN_BXCAN_STATE_READY)
    {
        return CAN_STATUS_ERROR_STATE;
    }

    /* 过滤器进入 FINIT 期间禁止 RX0 中断访问 FIFO，避免切换瞬间搬入半配置帧。 */
    primask = __get_PRIMASK();
    __disable_irq();
    result = CAN_BxCAN_SetFilterTriple(&s_can1, primary, secondary, tertiary);
    __set_PRIMASK(primask);
    return result;
}

/** @brief 读取 CAN 控制器错误状态。 */
can_status_t BSP_CAN_GetErrorStatus(can_error_status_t *status)
{
    if (s_can1.state != CAN_BXCAN_STATE_READY)
    {
        return CAN_STATUS_ERROR_STATE;
    }
    return CAN_BxCAN_GetErrorStatus(&s_can1, status);
}

/** @brief 获取板级 CAN 运行统计只读快照。 */
const volatile bsp_can_stats_t *BSP_CAN_GetStats(void)
{
    return &s_stats;
}

/** @brief 复位统计并清空软件队列；运行中还额外清 FOVR0 和硬件 FIFO。 */
void BSP_CAN_ResetStats(void)
{
    uint32_t primask = __get_PRIMASK();
    can_frame_t discard;

    __disable_irq();

    clear_state_data_locked();
    s_rx_stall_until_ms = 0U;

    if (s_can1.state == CAN_BXCAN_STATE_READY)
    {
        (void)CAN_BxCAN_ConfigInterrupts(&s_can1, CAN_IER_TMEIE, 0U);
        (void)CAN_BxCAN_ServiceTx(&s_can1);
        while (CAN_BxCAN_Receive(&s_can1, &discard, 0U) == CAN_STATUS_OK)
        {
            /* 丢弃旧用例残留帧 */
        }
        (void)CAN_BxCAN_TakeFifo0Overrun(&s_can1);
        (void)CAN_BxCAN_ConfigInterrupts(&s_can1, CAN_IER_FMPIE0 | CAN_IER_FOVIE0, 1U);
    }

    __set_PRIMASK(primask);
}

/** @brief 板级 CAN 周期服务：恢复 Rx Stall、轮询错误状态。 */
void BSP_CAN_Task(void)
{
    uint32_t primask;

    if (s_can1.state != CAN_BXCAN_STATE_READY)
    {
        return;
    }

    if (s_rx_stall_until_ms != 0U)
    {
        if ((int32_t)(GetTick_ms() - s_rx_stall_until_ms) >= 0)
        {
            uint32_t primask = __get_PRIMASK();

            __disable_irq();
            s_rx_stall_until_ms = 0U;
            (void)CAN_BxCAN_ConfigInterrupts(&s_can1,
                                             CAN_IER_FMPIE0 | CAN_IER_FOVIE0, 1U);
            __set_PRIMASK(primask);
        }
    }

    primask = __get_PRIMASK();
    __disable_irq();
    update_error_state_locked();
    __set_PRIMASK(primask);
}

/** @brief 临时屏蔽 RX0 中断，用于复现 FIFO0 溢出。 */
void BSP_CAN_StallRx(uint32_t stall_ms)
{
    uint32_t primask;

    if ((s_can1.state != CAN_BXCAN_STATE_READY) || (stall_ms == 0U))
    {
        return;
    }

    primask = __get_PRIMASK();
    __disable_irq();
    s_rx_stall_until_ms = GetTick_ms() + stall_ms;
    (void)CAN_BxCAN_ConfigInterrupts(&s_can1, CAN_IER_FMPIE0 | CAN_IER_FOVIE0, 0U);
    __set_PRIMASK(primask);
}

/** @brief 获取当前板级 CAN 波特率。 */
uint32_t BSP_CAN_GetBitrate(void)
{
    return s_bitrate_hz;
}

/** @brief TX 邮箱空中断：回收完成事件并继续从队列装填。 */
void BSP_CAN_TX_IRQHandler(void)
{
    if (s_can1.state != CAN_BXCAN_STATE_READY)
    {
        return;
    }
    tx_kick_locked();
}

/** @brief RX0 中断：FIFO0 -> 软件队列（含 DWT 时间戳），并计数/清除 FOVR0。 */
void BSP_CAN_RX0_IRQHandler(void)
{
    can_frame_t frame;
    uint8_t next;

    if (s_can1.state != CAN_BXCAN_STATE_READY)
    {
        return;
    }

    while (CAN_BxCAN_Receive(&s_can1, &frame, 0U) == CAN_STATUS_OK)
    {
        next = (uint8_t)((s_rx_head + 1U) & BSP_CAN_RX_MASK);
        if (next == s_rx_tail)
        {
            s_stats.rx_dropped++;   /* 软件队列满：丢弃但继续排空硬件 FIFO */
        }
        else
        {
            s_rx_queue[s_rx_head].frame = frame;
            s_rx_queue[s_rx_head].timestamp_cycles = GetCycles();
            s_rx_head = next;
            s_stats.rx_received++;
        }
    }

    if (CAN_BxCAN_TakeFifo0Overrun(&s_can1) != 0U)
    {
        s_stats.fifo_overrun_count++;
        s_stats.rx_dropped++;
        s_stats.fifo0_overrun = 1U;
    }
}

/** @brief SCE 中断：捕获 EW/EP/BOFF 边沿与精确时间戳，然后清 ERRI。 */
void BSP_CAN_SCE_IRQHandler(void)
{
    if (s_can1.state != CAN_BXCAN_STATE_READY)
    {
        return;
    }

    update_error_state_locked();
    (void)CAN_BxCAN_ClearSceInterrupt(&s_can1);
}
