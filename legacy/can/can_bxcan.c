/**
 * @file    can_bxcan.c
 * @brief   STM32 bxCAN 寄存器级驱动实现。
 * @details 寄存器字段使用 CMSIS 设备头文件提供的位掩码和位偏移定义。
 */
#include "can_bxcan.h"
#include "delay.h"
#include <stddef.h>
#include <string.h>

#define BXCAN_FILTER_BANK1       CAN_FA1R_FACT1
#define BXCAN_FILTER_BANK2       CAN_FA1R_FACT2

/**
 * @brief bxCAN 三个发送邮箱的状态掩码。
 * @details 使用 CMSIS 定义的位掩码，避免手工计算 TSR 位偏移。
 */
typedef struct
{
    uint32_t tme;
    uint32_t rqcp;
    uint32_t txok;
} can_bxcan_tx_flags_t;

static const can_bxcan_tx_flags_t s_tx_flags[3] =
{
    {CAN_TSR_TME0, CAN_TSR_RQCP0, CAN_TSR_TXOK0},
    {CAN_TSR_TME1, CAN_TSR_RQCP1, CAN_TSR_TXOK1},
    {CAN_TSR_TME2, CAN_TSR_RQCP2, CAN_TSR_TXOK2}
};

/** @brief 检查驱动句柄是否有效且处于 READY 状态。 */
static uint8_t driver_is_ready(const can_bxcan_t *driver)
{
    return (driver != NULL && driver->instance != NULL &&
            driver->state == CAN_BXCAN_STATE_READY) ? 1U : 0U;
}

/** @brief 在超时时间内等待寄存器掩码达到指定状态。 */
static can_status_t wait_register_bit(volatile uint32_t *reg,
                                      uint32_t mask,
                                      uint8_t expected_set,
                                      uint32_t timeout_ms)
{
    const uint32_t start = GetTick_ms();

    do
    {
        const uint8_t is_set = ((*reg & mask) != 0U) ? 1U : 0U;
        if (is_set == expected_set)
        {
            return CAN_STATUS_OK;
        }
    } while ((GetTick_ms() - start) < timeout_ms);

    return CAN_STATUS_ERROR_TIMEOUT;
}

/**
 * @brief 把通用过滤器编码为 bxCAN 32 位掩码模式的 FR1/FR2 字。
 * @note 调用者必须保证 filter/id_word/mask_word 非空。
 */
static can_status_t build_filter_words(const can_filter_t *filter,
                                       uint32_t *id_word,
                                       uint32_t *mask_word)
{
    if (filter->id_type == CAN_ID_STANDARD)
    {
        if (filter->id > CAN_STD_ID_MASK || filter->id_mask > CAN_STD_ID_MASK)
        {
            return CAN_STATUS_ERROR_PARAM;
        }
        *id_word = (filter->id & CAN_STD_ID_MASK) << CAN_RI0R_STID_Pos;
        *mask_word = ((filter->id_mask & CAN_STD_ID_MASK) << CAN_RI0R_STID_Pos) |
                     CAN_RI0R_IDE;
        return CAN_STATUS_OK;
    }
    if (filter->id_type == CAN_ID_EXTENDED)
    {
        if (filter->id > CAN_EXT_ID_MASK || filter->id_mask > CAN_EXT_ID_MASK)
        {
            return CAN_STATUS_ERROR_PARAM;
        }
        *id_word = ((filter->id & CAN_EXT_ID_MASK) << CAN_RI0R_EXID_Pos) | CAN_RI0R_IDE;
        *mask_word = (filter->id_mask & CAN_EXT_ID_MASK) << CAN_RI0R_EXID_Pos;
        return CAN_STATUS_OK;
    }
    return CAN_STATUS_ERROR_PARAM;
}

/**
 * @brief 在 FINIT 窗口内写入一个 Filter Bank（32 位掩码，路由 FIFO0）。
 * @note 调用者必须先置位 FMR.FINIT；当前使用 bank 0..2（业务/心跳/TP）。
 *       FA1R/FM1R/FS1R/FFA1R 的每个 Bank 控制位都位于 bit(bank)，
 *       因此用 1<<bank 统一寻址，避免多份重复的寄存器序列。
 */
static void write_filter_bank(CAN_TypeDef *can, uint8_t bank,
                              uint32_t id_word, uint32_t mask_word)
{
    const uint32_t bit = 1UL << bank;

    can->FA1R &= ~bit;
    can->FM1R &= ~bit;
    can->FS1R |= bit;
    can->FFA1R &= ~bit;
    can->sFilterRegister[bank].FR1 = id_word;
    can->sFilterRegister[bank].FR2 = mask_word;
    can->FA1R |= bit;
}

/** @brief 检查帧 ID、帧类型和 DLC 是否符合 Classical CAN 约束。 */
static uint8_t validate_frame(const can_frame_t *frame)
{
    if (frame == NULL || frame->dlc > CAN_MAX_DLC)
    {
        return 0U;
    }

    if (frame->frame_type != CAN_FRAME_DATA &&
        frame->frame_type != CAN_FRAME_REMOTE)
    {
        return 0U;
    }

    if (frame->id_type == CAN_ID_STANDARD)
    {
        return (frame->id <= CAN_STD_ID_MASK) ? 1U : 0U;
    }

    if (frame->id_type == CAN_ID_EXTENDED)
    {
        return (frame->id <= CAN_EXT_ID_MASK) ? 1U : 0U;
    }

    return 0U;
}

/** @brief 初始化 bxCAN 控制器、位时序和默认接收过滤器。 */
can_status_t CAN_BxCAN_Init(can_bxcan_t *driver,
                            CAN_TypeDef *instance,
                            const can_bxcan_config_t *config)
{
    uint32_t tq_total;
    uint32_t divisor;
    uint32_t btr = 0U;

    if (driver == NULL || instance == NULL || config == NULL)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    if (config->pclk1_hz == 0U || config->bitrate_hz == 0U ||
        config->prescaler < 1U || config->prescaler > 1024U ||
        config->sjw_tq < 1U || config->sjw_tq > 4U ||
        config->bs1_tq < 1U || config->bs1_tq > 16U ||
        config->bs2_tq < 1U || config->bs2_tq > 8U ||
        config->sjw_tq > config->bs2_tq ||
        config->auto_bus_off > 1U ||
        config->auto_retransmit > 1U ||
        config->fifo_locked > 1U)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    /* Validate enum values explicitly; do not rely on enum range assumptions. */
    switch (config->mode)
    {
        case CAN_BXCAN_MODE_NORMAL:
        case CAN_BXCAN_MODE_LOOPBACK:
        case CAN_BXCAN_MODE_SILENT:
        case CAN_BXCAN_MODE_SILENT_LOOPBACK:
            break;

        default:
            return CAN_STATUS_ERROR_PARAM;
    }

    tq_total = 1U + (uint32_t)config->bs1_tq + (uint32_t)config->bs2_tq;
    divisor = (uint32_t)config->prescaler * tq_total;
    if (divisor == 0U || (config->pclk1_hz % divisor) != 0U ||
        (config->pclk1_hz / divisor) != config->bitrate_hz)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    driver->instance = instance;
    driver->state = CAN_BXCAN_STATE_INITIALIZING;

    instance->MCR |= CAN_MCR_INRQ;
    if (wait_register_bit(&instance->MSR, CAN_MSR_INAK, 1U, 10U) != CAN_STATUS_OK)
    {
        driver->state = CAN_BXCAN_STATE_FAULT;
        return CAN_STATUS_ERROR_TIMEOUT;
    }

    instance->IER = 0U;
    instance->MCR &= ~(CAN_MCR_SLEEP | CAN_MCR_AWUM | CAN_MCR_ABOM |
                       CAN_MCR_RFLM | CAN_MCR_NART | CAN_MCR_TXFP);

    /* 发送邮箱按“请求顺序”仲裁（FIFO），而非默认的 ID/邮箱号优先级。
     * 同 ID 连发（如 24 帧 Tx Burst）时，若邮箱 0 先空出并装入新帧，
     * 默认优先级会让新帧抢在仍在排队的邮箱 1/2 旧帧之前发出，造成总线乱序
     * （实测 T3：每轮突发 A 侧 SeqGap/SeqDup 各 +2、B 侧各 +1）。
     * TXFP=1 保证三个邮箱严格按请求时间发送，与上层 32 帧 FIFO 语义一致。 */
    instance->MCR |= CAN_MCR_TXFP;

    if (config->auto_bus_off != 0U)
    {
        instance->MCR |= CAN_MCR_ABOM;
    }
    if (config->auto_retransmit == 0U)
    {
        instance->MCR |= CAN_MCR_NART;
    }
    if (config->fifo_locked != 0U)
    {
        instance->MCR |= CAN_MCR_RFLM;
    }

    /* Encode bit timing with CMSIS field positions and masks, not magic shifts. */
    btr = (((uint32_t)(config->prescaler - 1U) << CAN_BTR_BRP_Pos) & CAN_BTR_BRP_Msk) |
          (((uint32_t)(config->bs1_tq - 1U) << CAN_BTR_TS1_Pos) & CAN_BTR_TS1_Msk) |
          (((uint32_t)(config->bs2_tq - 1U) << CAN_BTR_TS2_Pos) & CAN_BTR_TS2_Msk) |
          (((uint32_t)(config->sjw_tq - 1U) << CAN_BTR_SJW_Pos) & CAN_BTR_SJW_Msk);

    if (config->mode == CAN_BXCAN_MODE_LOOPBACK ||
        config->mode == CAN_BXCAN_MODE_SILENT_LOOPBACK)
    {
        btr |= CAN_BTR_LBKM;
    }
    if (config->mode == CAN_BXCAN_MODE_SILENT ||
        config->mode == CAN_BXCAN_MODE_SILENT_LOOPBACK)
    {
        btr |= CAN_BTR_SILM;
    }

    instance->BTR = btr;

    /* 初始化阶段先放开 Bank0 接收全部 ID（上层随后按角色精确重配）。
     * Bank1（心跳）/ Bank2（TP）保持关闭，等 BSP 在同一 FINIT 窗口内三路一起开。 */
    instance->FMR |= CAN_FMR_FINIT;
    write_filter_bank(instance, 0U, 0U, 0U);
    instance->FA1R &= ~(BXCAN_FILTER_BANK1 | BXCAN_FILTER_BANK2);
    instance->FMR &= ~CAN_FMR_FINIT;

    instance->MCR &= ~CAN_MCR_INRQ;
    /* 退出初始化模式需要总线空闲（11 个连续隐性位）。
     * 若 INAK 在超时后仍为 1，控制器很可能仍停留在初始化模式：
     * 此时发送请求永远不会置位 RQCP。这里绝不能置 READY（“假就绪”），
     * 必须返回明确错误码并保持 FAULT，由上层（OLED/BSP）显式暴露。 */
    if (wait_register_bit(&instance->MSR, CAN_MSR_INAK, 0U, 100U) != CAN_STATUS_OK)
    {
        driver->state = CAN_BXCAN_STATE_FAULT;
        return CAN_STATUS_ERROR_TIMEOUT;
    }

    driver->state = CAN_BXCAN_STATE_READY;
    return CAN_STATUS_OK;
}

/** @brief 停止 bxCAN 控制器并请求进入初始化模式。 */
can_status_t CAN_BxCAN_Stop(can_bxcan_t *driver)
{
    if (driver_is_ready(driver) == 0U)
    {
        return CAN_STATUS_ERROR_STATE;
    }

    driver->state = CAN_BXCAN_STATE_STOPPING;
    driver->instance->IER = 0U;
    driver->instance->MCR |= CAN_MCR_INRQ;

    /* 等 INAK=1（进入初始化模式）。
     * 如果控制器正在处理收发/中断，可能来不及响应，
     * 超时后直接 ForceReset 即可（调用方会处理）。 */
    if (wait_register_bit(&driver->instance->MSR, CAN_MSR_INAK, 1U, 10U) != CAN_STATUS_OK)
    {
        /* 超时不致命，调用方会 ForceReset 复位外设 */
        driver->state = CAN_BXCAN_STATE_STOPPED;
        return CAN_STATUS_OK;
    }

    driver->state = CAN_BXCAN_STATE_STOPPED;
    return CAN_STATUS_OK;
}

/** @brief 更新 bxCAN Filter Bank 0 的接收条件。 */
can_status_t CAN_BxCAN_SetFilter(can_bxcan_t *driver,
                                 const can_filter_t *filter)
{
    if (driver_is_ready(driver) == 0U)
    {
        return CAN_STATUS_ERROR_STATE;
    }
    if (filter == NULL)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    return CAN_BxCAN_SetFilterDual(driver, filter, NULL);
}

/** @brief 同时配置 Bank0（业务帧）与 Bank1（对端心跳帧）。 */
can_status_t CAN_BxCAN_SetFilterDual(can_bxcan_t *driver,
                                     const can_filter_t *primary,
                                     const can_filter_t *secondary)
{
    return CAN_BxCAN_SetFilterTriple(driver, primary, secondary, NULL);
}

/**
 * @brief 同一 FINIT 窗口内配置三路接收过滤器（业务/心跳/TP）。
 * @note 任何一路参数非法都在进入 FINIT 前返回，避免半配置状态。
 */
can_status_t CAN_BxCAN_SetFilterTriple(can_bxcan_t *driver,
                                       const can_filter_t *primary,
                                       const can_filter_t *secondary,
                                       const can_filter_t *tertiary)
{
    uint32_t id0;
    uint32_t mask0;
    uint32_t id1 = 0U;
    uint32_t mask1 = 0U;
    uint32_t id2 = 0U;
    uint32_t mask2 = 0U;

    if (driver_is_ready(driver) == 0U)
    {
        return CAN_STATUS_ERROR_STATE;
    }
    if ((primary == NULL) ||
        (build_filter_words(primary, &id0, &mask0) != CAN_STATUS_OK))
    {
        return CAN_STATUS_ERROR_PARAM;
    }
    if ((secondary != NULL) &&
        (build_filter_words(secondary, &id1, &mask1) != CAN_STATUS_OK))
    {
        return CAN_STATUS_ERROR_PARAM;
    }
    if ((tertiary != NULL) &&
        (build_filter_words(tertiary, &id2, &mask2) != CAN_STATUS_OK))
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    driver->instance->FMR |= CAN_FMR_FINIT;
    write_filter_bank(driver->instance, 0U, id0, mask0);
    if (secondary != NULL)
    {
        write_filter_bank(driver->instance, 1U, id1, mask1);
    }
    else
    {
        driver->instance->FA1R &= ~BXCAN_FILTER_BANK1;
    }
    if (tertiary != NULL)
    {
        write_filter_bank(driver->instance, 2U, id2, mask2);
    }
    else
    {
        driver->instance->FA1R &= ~BXCAN_FILTER_BANK2;
    }
    driver->instance->FMR &= ~CAN_FMR_FINIT;

    return CAN_STATUS_OK;
}

/** @brief 非阻塞发送：只装填空闲邮箱，不等待 RQCP/TXOK。 */
can_status_t CAN_BxCAN_TransmitNonBlocking(can_bxcan_t *driver,
                                           const can_frame_t *frame)
{
    CAN_TypeDef *can;
    CAN_TxMailBox_TypeDef *mailbox;
    uint32_t tsr;
    uint32_t tir;
    uint32_t low = 0U;
    uint32_t high = 0U;
    const can_bxcan_tx_flags_t *tx_flags;
    uint8_t mailbox_index;
    uint8_t i;

    if (driver_is_ready(driver) == 0U)
    {
        return CAN_STATUS_ERROR_STATE;
    }
    if (validate_frame(frame) == 0U)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    can = driver->instance;
    tsr = can->TSR;

    if ((tsr & s_tx_flags[0].tme) != 0U)
    {
        mailbox_index = 0U;
    }
    else if ((tsr & s_tx_flags[1].tme) != 0U)
    {
        mailbox_index = 1U;
    }
    else if ((tsr & s_tx_flags[2].tme) != 0U)
    {
        mailbox_index = 2U;
    }
    else
    {
        return CAN_STATUS_ERROR_BUSY;
    }

    tx_flags = &s_tx_flags[mailbox_index];

    /* RQCPx is write-one-to-clear; clear stale completion before reusing mailbox. */
    can->TSR = tx_flags->rqcp;

    mailbox = &can->sTxMailBox[mailbox_index];
    mailbox->TDTR = (uint32_t)frame->dlc & CAN_TDT0R_DLC;

    if (frame->frame_type == CAN_FRAME_DATA)
    {
        for (i = 0U; i < frame->dlc; ++i)
        {
            if (i < 4U)
            {
                low |= (uint32_t)frame->data[i] << ((uint32_t)i * 8U);
            }
            else
            {
                high |= (uint32_t)frame->data[i] << (((uint32_t)i - 4U) * 8U);
            }
        }
    }

    mailbox->TDLR = low;
    mailbox->TDHR = high;

    if (frame->id_type == CAN_ID_STANDARD)
    {
        tir = (frame->id & CAN_STD_ID_MASK) << CAN_TI0R_STID_Pos;
    }
    else
    {
        tir = ((frame->id & CAN_EXT_ID_MASK) << CAN_TI0R_EXID_Pos) | CAN_TI0R_IDE;
    }

    if (frame->frame_type == CAN_FRAME_REMOTE)
    {
        tir |= CAN_TI0R_RTR;
    }

    mailbox->TIR = tir | CAN_TI0R_TXRQ;
    return CAN_STATUS_OK;
}

/** @brief 回收三个邮箱的 RQCP 完成事件并返回成功/失败位图。 */
uint8_t CAN_BxCAN_ServiceTx(can_bxcan_t *driver)
{
    CAN_TypeDef *can;
    uint32_t tsr;
    uint32_t clear = 0U;
    uint8_t result = 0U;
    uint8_t i;

    if (driver_is_ready(driver) == 0U)
    {
        return 0U;
    }

    can = driver->instance;
    tsr = can->TSR;

    for (i = 0U; i < 3U; ++i)
    {
        const can_bxcan_tx_flags_t *f = &s_tx_flags[i];

        if ((tsr & f->rqcp) != 0U)
        {
            /* TXOK=成功；ALST/TERR=仲裁丢失或总线错误。 */
            if ((tsr & f->txok) != 0U)
            {
                result |= (uint8_t)(1U << i);
            }
            else
            {
                result |= (uint8_t)(1U << (3U + i));
            }
            clear |= f->rqcp;
        }
    }

    if (clear != 0U)
    {
        can->TSR = clear;
    }

    return result;
}

/** @brief 查询三个发送邮箱是否全部为空。 */
uint8_t CAN_BxCAN_IsTxIdle(const can_bxcan_t *driver)
{
    if (driver_is_ready(driver) == 0U)
    {
        return 1U;
    }

    return ((driver->instance->TSR & CAN_TSR_TME) == CAN_TSR_TME) ? 1U : 0U;
}

/** @brief 从 FIFO0 读取一帧并解码为通用 CAN 帧结构。 */
can_status_t CAN_BxCAN_Receive(can_bxcan_t *driver,
                               can_frame_t *frame,
                               uint32_t timeout_ms)
{
    CAN_TypeDef *can;
    CAN_FIFOMailBox_TypeDef *mailbox;
    uint32_t start;
    uint32_t rir;
    uint32_t rdtr;
    uint32_t low;
    uint32_t high;
    uint8_t i;

    if (driver_is_ready(driver) == 0U)
    {
        return CAN_STATUS_ERROR_STATE;
    }
    if (frame == NULL)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    can = driver->instance;
    start = GetTick_ms();

    while ((can->RF0R & CAN_RF0R_FMP0) == 0U)
    {
        if (timeout_ms == 0U)
        {
            return CAN_STATUS_NO_MESSAGE;
        }

        if ((GetTick_ms() - start) >= timeout_ms)
        {
            return CAN_STATUS_ERROR_TIMEOUT;
        }
    }

    mailbox = &can->sFIFOMailBox[0];
    rir = mailbox->RIR;
    rdtr = mailbox->RDTR;
    low = mailbox->RDLR;
    high = mailbox->RDHR;

    memset(frame, 0, sizeof(*frame));

    if ((rir & CAN_RI0R_IDE) != 0U)
    {
        frame->id_type = CAN_ID_EXTENDED;
        frame->id = (rir >> CAN_RI0R_EXID_Pos) & CAN_EXT_ID_MASK;
    }
    else
    {
        frame->id_type = CAN_ID_STANDARD;
        frame->id = (rir >> CAN_RI0R_STID_Pos) & CAN_STD_ID_MASK;
    }

    frame->frame_type = ((rir & CAN_RI0R_RTR) != 0U) ?
                        CAN_FRAME_REMOTE : CAN_FRAME_DATA;

    if ((rdtr & CAN_RDT0R_DLC) > CAN_MAX_DLC)
    {
        can->RF0R = CAN_RF0R_RFOM0;
        return CAN_STATUS_ERROR_PROTOCOL;
    }

    frame->dlc = (uint8_t)(rdtr & CAN_RDT0R_DLC);

    if (frame->frame_type == CAN_FRAME_DATA)
    {
        for (i = 0U; i < frame->dlc; ++i)
        {
            if (i < 4U)
            {
                frame->data[i] = (uint8_t)(low >> ((uint32_t)i * 8U));
            }
            else
            {
                frame->data[i] = (uint8_t)(high >> (((uint32_t)i - 4U) * 8U));
            }
        }
    }

    can->RF0R = CAN_RF0R_RFOM0;
    return CAN_STATUS_OK;
}

/**
 * @brief 将 bxCAN LEC 寄存器编码转换为通用 CAN 错误类别。
 * @param[in] lec bxCAN ESR.LEC 字段。
 * @return can_error_code_t 通用错误类别。
 */
static can_error_code_t decode_last_error(uint32_t lec)
{
    switch (lec)
    {
        case 0U:
            return CAN_ERROR_CODE_NONE;
        case 1U:
            return CAN_ERROR_CODE_STUFF;
        case 2U:
            return CAN_ERROR_CODE_FORM;
        case 3U:
            return CAN_ERROR_CODE_ACK;
        case 4U:
            return CAN_ERROR_CODE_BIT_RECESSIVE;
        case 5U:
            return CAN_ERROR_CODE_BIT_DOMINANT;
        case 6U:
            return CAN_ERROR_CODE_CRC;
        default:
            return CAN_ERROR_CODE_NOT_REPORTED;
    }
}

/** @brief 读取 TEC、REC、LEC、错误状态和 FIFO0 溢出标志。 */
can_status_t CAN_BxCAN_GetErrorStatus(can_bxcan_t *driver,
                                      can_error_status_t *status)
{
    uint32_t esr;
    uint32_t rf0r;

    if (driver_is_ready(driver) == 0U)
    {
        return CAN_STATUS_ERROR_STATE;
    }
    if (status == NULL)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    esr = driver->instance->ESR;
    rf0r = driver->instance->RF0R;

    status->tec = (uint16_t)((esr & CAN_ESR_TEC) >> CAN_ESR_TEC_Pos);
    status->rec = (uint16_t)((esr & CAN_ESR_REC) >> CAN_ESR_REC_Pos);
    status->last_error_code = decode_last_error((esr & CAN_ESR_LEC) >> CAN_ESR_LEC_Pos);
    status->last_error_lec = (uint8_t)((esr & CAN_ESR_LEC) >> CAN_ESR_LEC_Pos);
    status->error_warning = ((esr & CAN_ESR_EWGF) != 0U) ? 1U : 0U;
    status->error_passive = ((esr & CAN_ESR_EPVF) != 0U) ? 1U : 0U;
    status->bus_off = ((esr & CAN_ESR_BOFF) != 0U) ? 1U : 0U;
    status->fifo0_overrun = ((rf0r & CAN_RF0R_FOVR0) != 0U) ? 1U : 0U;

    return CAN_STATUS_OK;
}

/**
 * @brief 使能或关闭指定 bxCAN 中断源。
 * @note 强制屏蔽 LECIE：总线短接/断线时 LEC 会持续更新，
 *       开启 LECIE 会形成中断风暴。错误状态变化由 ERRIE+EWGIE/EPVIE/BOFIE 覆盖。
 */
can_status_t CAN_BxCAN_ConfigInterrupts(can_bxcan_t *driver,
                                        uint32_t mask,
                                        uint8_t enable)
{
    if (driver == NULL || driver->instance == NULL)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    mask &= ~CAN_IER_LECIE;

    if (enable != 0U)
    {
        driver->instance->IER |= mask;
    }
    else
    {
        driver->instance->IER &= ~mask;
    }

    return CAN_STATUS_OK;
}

/** @brief 清除 SCE 中断源（MSR.ERRI 写 1 清除）。 */
can_status_t CAN_BxCAN_ClearSceInterrupt(can_bxcan_t *driver)
{
    if (driver == NULL || driver->instance == NULL)
    {
        return CAN_STATUS_ERROR_PARAM;
    }

    driver->instance->MSR = CAN_MSR_ERRI;
    return CAN_STATUS_OK;
}

/** @brief 读取并清除 FIFO0 溢出标志（FOVR0 写 1 清除）。 */
uint8_t CAN_BxCAN_TakeFifo0Overrun(can_bxcan_t *driver)
{
    uint32_t rf0r;

    if (driver == NULL || driver->instance == NULL)
    {
        return 0U;
    }

    rf0r = driver->instance->RF0R;
    if ((rf0r & CAN_RF0R_FOVR0) == 0U)
    {
        return 0U;
    }

    driver->instance->RF0R = CAN_RF0R_FOVR0;
    return 1U;
}
