/**
 * @file    can_tp.c
 * @brief   轻量自定义 CAN 多帧传输层实现（非 ISO 15765-2）。
 * @details 帧格式、状态机、超时与故障注入语义见 can_tp.h 顶部说明。
 *          本文件按 -Os 单独编译，以控制单轮 Flash 增量。
 */
#include "can_tp.h"
#include "bsp_can.h"
#include "can_proto.h"

#include <stddef.h>
#include <string.h>

volatile can_tp_stats_t g_can_tp_stats;

/** @brief 清空全局 TP 计数器与测试触发位。 */
void CAN_TP_ResetStats(void)
{
    memset((void *)&g_can_tp_stats, 0, sizeof(g_can_tp_stats));
}

/** @brief 清零上下文并绑定本节点收发 ID。 */
void CAN_TP_Init(can_tp_ctx_t *ctx, uint32_t tx_id, uint32_t rx_id)
{
    if (ctx == NULL)
    {
        return;
    }

    memset(ctx, 0, sizeof(*ctx));
    ctx->tx_id = tx_id;
    ctx->rx_id = rx_id;
    ctx->tx_state = CAN_TP_TX_IDLE;
    ctx->rx_state = CAN_TP_RX_IDLE;
}

/** @brief 发送端是否空闲。 */
uint8_t CAN_TP_IsIdle(const can_tp_ctx_t *ctx)
{
    if (ctx == NULL)
    {
        return 1U;
    }
    return (ctx->tx_state == CAN_TP_TX_IDLE) ? 1U : 0U;
}

/**
 * @brief 组一帧 FC（CTS/ACK/ABORT）并入队；失败只计数，不阻塞。
 * @note 只有接收端调用。FC 丢失时由发送端超时重试兜底。
 */
static void tp_send_fc(can_tp_ctx_t *ctx, uint8_t subtype, uint8_t status,
                       uint8_t sn, uint8_t session)
{
    can_frame_t frame;
    uint8_t i;

    frame.id = ctx->tx_id;
    frame.id_type = CAN_ID_STANDARD;
    frame.frame_type = CAN_FRAME_DATA;
    frame.dlc = CAN_TP_FRAME_DLC;

    frame.data[0] = (uint8_t)((CAN_TP_FT_FC << 4) | (subtype & 0x0FU));
    frame.data[1] = session;
    frame.data[2] = status;
    frame.data[3] = sn;
    for (i = 4U; i < CAN_MAX_DLC; ++i)
    {
        frame.data[i] = 0U;
    }

    if (BSP_CAN_Transmit(&frame) != CAN_STATUS_OK)
    {
        g_can_tp_stats.fc_tx_fail++;
    }
}

/**
 * @brief 整包重组完成：重算 CRC 决定回 ACK 还是 ABORT(CRC)。
 * @note 失败时不置 rx_delivered，绝不向上层交付坏包。
 */
static void tp_rx_finish(can_tp_ctx_t *ctx)
{
    uint8_t crc = CAN_Proto_Crc8(ctx->rx_buf, ctx->rx_len);

    if (crc != ctx->rx_crc)
    {
        g_can_tp_stats.crc_err_count++;
        g_can_tp_stats.abort_count++;
        tp_send_fc(ctx, CAN_TP_FC_ABORT, CAN_TP_ST_CRC,
                   ctx->rx_next_sn, ctx->rx_session);
        ctx->rx_state = CAN_TP_RX_IDLE;
        return;
    }

    g_can_tp_stats.rx_ok++;
    ctx->rx_delivered = 1U;
    tp_send_fc(ctx, CAN_TP_FC_ACK, CAN_TP_ST_OK,
               ctx->rx_last_sn, ctx->rx_session);
    ctx->rx_state = CAN_TP_RX_IDLE;
}

/** @brief 处理 FF：长度/CRC 头校验，拷入首段载荷，需要时回 CTS。 */
static void tp_rx_ff(can_tp_ctx_t *ctx, const can_frame_t *frame, uint32_t now_ms)
{
    uint8_t len = (uint8_t)(((uint16_t)(frame->data[0] & 0x0FU) << 8) |
                            (uint16_t)frame->data[1]);
    uint8_t i;

    /* 主循环可能被 OLED 刷新阻塞，上一包的超时来不及由 Task 计数；
     * 新 FF 到达时若旧会话已过期，这里补记一次超时，保证“丢帧必计数”。 */
    if ((ctx->rx_state == CAN_TP_RX_WAIT_CF) &&
        ((int32_t)(now_ms - ctx->rx_deadline_ms) >= 0))
    {
        g_can_tp_stats.timeout_count++;
    }

    if ((len == 0U) || (len > CAN_TP_MAX_PAYLOAD))
    {
        g_can_tp_stats.abort_count++;
        tp_send_fc(ctx, CAN_TP_FC_ABORT, CAN_TP_ST_LEN, 0U, frame->data[2]);
        return;
    }

    ctx->rx_len = len;
    ctx->rx_session = frame->data[2];
    ctx->rx_crc = frame->data[3];
    ctx->rx_received = (uint8_t)((len < CAN_TP_FF_CHUNK) ? len : CAN_TP_FF_CHUNK);
    for (i = 0U; i < ctx->rx_received; ++i)
    {
        ctx->rx_buf[i] = frame->data[4U + i];
    }
    ctx->rx_next_sn = 1U;
    ctx->rx_last_sn = 0U;
    ctx->rx_delivered = 0U;
    ctx->rx_deadline_ms = now_ms + CAN_TP_RX_TIMEOUT_MS;

    if (ctx->rx_received >= ctx->rx_len)
    {
        tp_rx_finish(ctx);
        return;
    }

    ctx->rx_state = CAN_TP_RX_WAIT_CF;
    tp_send_fc(ctx, CAN_TP_FC_CTS, CAN_TP_ST_OK, ctx->rx_next_sn, ctx->rx_session);
}

/** @brief 处理 CF：严格检查 sn，错误即中止并回 ABORT(SEQ)。 */
static void tp_rx_cf(can_tp_ctx_t *ctx, const can_frame_t *frame, uint32_t now_ms)
{
    uint8_t sn = (uint8_t)(frame->data[0] & 0x0FU);
    uint8_t chunk;
    uint8_t i;

    if (ctx->rx_state != CAN_TP_RX_WAIT_CF)
    {
        /* 空闲态收到 CF：属于“非预期 CF”，计入序号错误但不回帧。 */
        g_can_tp_stats.seq_err_count++;
        return;
    }

    if (sn != ctx->rx_next_sn)
    {
        g_can_tp_stats.seq_err_count++;
        g_can_tp_stats.abort_count++;
        tp_send_fc(ctx, CAN_TP_FC_ABORT, CAN_TP_ST_SEQ,
                   ctx->rx_next_sn, ctx->rx_session);
        ctx->rx_state = CAN_TP_RX_IDLE;
        return;
    }

    chunk = (uint8_t)(ctx->rx_len - ctx->rx_received);
    if (chunk > CAN_TP_CF_CHUNK)
    {
        chunk = CAN_TP_CF_CHUNK;
    }
    for (i = 0U; i < chunk; ++i)
    {
        ctx->rx_buf[ctx->rx_received + i] = frame->data[1U + i];
    }
    ctx->rx_received = (uint8_t)(ctx->rx_received + chunk);
    ctx->rx_last_sn = sn;
    ctx->rx_next_sn = (uint8_t)((sn + 1U) & 0x0FU);
    ctx->rx_deadline_ms = now_ms + CAN_TP_RX_TIMEOUT_MS;

    if (ctx->rx_received >= ctx->rx_len)
    {
        tp_rx_finish(ctx);
    }
}

/** @brief 发送端处理 FC：CTS 触发续发，ACK 完成，ABORT 失败。 */
static void tp_rx_fc(can_tp_ctx_t *ctx, const can_frame_t *frame, uint32_t now_ms)
{
    uint8_t subtype = (uint8_t)(frame->data[0] & 0x0FU);
    uint8_t session = frame->data[1];

    if (session != ctx->tx_session)
    {
        return;   /* 旧会话/串扰 FC，直接忽略 */
    }

    if (ctx->tx_state == CAN_TP_TX_WAIT_CTS)
    {
        if (subtype == CAN_TP_FC_CTS)
        {
            ctx->tx_state = CAN_TP_TX_SEND_CF;
            ctx->tx_deadline_ms = now_ms + CAN_TP_TX_TIMEOUT_MS;
            (void)CAN_TP_Task(ctx, now_ms);   /* 立即续发，缩短往返延迟 */
        }
        else if (subtype == CAN_TP_FC_ABORT)
        {
            ctx->tx_state = CAN_TP_TX_IDLE;
            g_can_tp_stats.tx_fail++;
        }
    }
    else if (ctx->tx_state == CAN_TP_TX_WAIT_ACK)
    {
        if (subtype == CAN_TP_FC_ACK)
        {
            if (frame->data[2] == CAN_TP_ST_OK)
            {
                ctx->tx_state = CAN_TP_TX_IDLE;
                g_can_tp_stats.tx_ok++;
            }
            else
            {
                ctx->tx_state = CAN_TP_TX_IDLE;
                g_can_tp_stats.tx_fail++;
            }
        }
        else if (subtype == CAN_TP_FC_ABORT)
        {
            ctx->tx_state = CAN_TP_TX_IDLE;
            g_can_tp_stats.tx_fail++;
        }
    }
    else
    {
        /* 非等待态收到 FC：忽略。 */
    }
}

/**
 * @brief 发送泵：按状态机把 FF/CF 装入 BSP 发送队列。
 * @return CAN_STATUS_OK 有进展或已完成；ERROR_BUSY 队列满可重试；
 *         ERROR_STATE BSP 未就绪（已中止本包并计失败）。
 * @note 每次成功入队都刷新发送超时；CF 入队失败时不推进 offset/sn，下轮重试同一帧。
 */
static can_status_t tp_tx_pump(can_tp_ctx_t *ctx, uint32_t now_ms)
{
    while ((ctx->tx_state == CAN_TP_TX_SEND_FF) ||
           (ctx->tx_state == CAN_TP_TX_SEND_CF))
    {
        can_frame_t frame;
        can_status_t status;
        uint8_t i;
        uint8_t chunk;
        uint8_t sn;

        frame.id = ctx->tx_id;
        frame.id_type = CAN_ID_STANDARD;
        frame.frame_type = CAN_FRAME_DATA;
        frame.dlc = CAN_TP_FRAME_DLC;
        for (i = 0U; i < CAN_MAX_DLC; ++i)
        {
            frame.data[i] = 0U;
        }

        if (ctx->tx_state == CAN_TP_TX_SEND_FF)
        {
            frame.data[0] = (uint8_t)((CAN_TP_FT_FF << 4) |
                                      ((ctx->tx_len >> 8) & 0x0FU));
            frame.data[1] = ctx->tx_len;
            frame.data[2] = ctx->tx_session;
            frame.data[3] = CAN_Proto_Crc8(ctx->tx_buf, ctx->tx_len);
            for (i = 0U; i < CAN_TP_FF_CHUNK; ++i)
            {
                frame.data[4U + i] = (i < ctx->tx_len) ? ctx->tx_buf[i] : 0U;
            }

            status = BSP_CAN_Transmit(&frame);
            if (status == CAN_STATUS_ERROR_STATE)
            {
                ctx->tx_state = CAN_TP_TX_IDLE;
                g_can_tp_stats.tx_fail++;
                return status;
            }
            if (status != CAN_STATUS_OK)
            {
                return status;   /* BUSY：保持 SEND_FF，下轮重试 */
            }

            ctx->tx_offset = (uint8_t)((ctx->tx_len < CAN_TP_FF_CHUNK)
                                           ? ctx->tx_len : CAN_TP_FF_CHUNK);
            ctx->tx_next_sn = 1U;
            ctx->tx_deadline_ms = now_ms + CAN_TP_TX_TIMEOUT_MS;
            ctx->tx_state = (ctx->tx_offset >= ctx->tx_len)
                                ? CAN_TP_TX_WAIT_ACK : CAN_TP_TX_WAIT_CTS;
            continue;
        }

        /* SEND_CF */
        sn = ctx->tx_next_sn;

        if (ctx->inject_drop_sn == sn)
        {
            /* 故障注入：丢掉该中间 CF 且不再续发后续 CF，模拟“半包丢失”，
             * 让接收端在帧间超时后中止；本端也因等不到 ACK 而超时重试。 */
            ctx->inject_drop_sn = 0U;
            g_can_tp_stats.drop_cf_count++;
            ctx->tx_state = CAN_TP_TX_WAIT_ACK;
            ctx->tx_deadline_ms = now_ms + CAN_TP_TX_TIMEOUT_MS;
            return CAN_STATUS_OK;
        }

        chunk = (uint8_t)(ctx->tx_len - ctx->tx_offset);
        if (chunk > CAN_TP_CF_CHUNK)
        {
            chunk = CAN_TP_CF_CHUNK;
        }
        frame.data[0] = (uint8_t)((CAN_TP_FT_CF << 4) | (sn & 0x0FU));
        for (i = 0U; i < chunk; ++i)
        {
            frame.data[1U + i] = ctx->tx_buf[ctx->tx_offset + i];
        }

        if (ctx->inject_corrupt_sn == sn)
        {
            /* 故障注入：翻转载荷 1 bit。帧在总线上仍满足硬件 CRC，
             * 只有接收端整包 CRC-8 能检出。 */
            ctx->inject_corrupt_sn = 0U;
            if (chunk > 0U)
            {
                frame.data[1] ^= 0x01U;
                g_can_tp_stats.corrupt_count++;
            }
        }

        status = BSP_CAN_Transmit(&frame);
        if (status == CAN_STATUS_ERROR_STATE)
        {
            ctx->tx_state = CAN_TP_TX_IDLE;
            g_can_tp_stats.tx_fail++;
            return status;
        }
        if (status != CAN_STATUS_OK)
        {
            return status;   /* BUSY：offset/sn 未推进，下轮重试同一 CF */
        }

        ctx->tx_offset = (uint8_t)(ctx->tx_offset + chunk);
        ctx->tx_next_sn = (uint8_t)((sn + 1U) & 0x0FU);
        ctx->tx_deadline_ms = now_ms + CAN_TP_TX_TIMEOUT_MS;

        if (ctx->tx_offset >= ctx->tx_len)
        {
            ctx->tx_state = CAN_TP_TX_WAIT_ACK;
        }
    }

    return CAN_STATUS_OK;
}

/** @brief 非阻塞发起一包多帧传输（只装首帧，后续由 Task 驱动）。 */
can_status_t CAN_TP_Send(can_tp_ctx_t *ctx, const uint8_t *data,
                         uint8_t len, uint32_t now_ms)
{
    can_status_t status;

    if ((ctx == NULL) || (data == NULL) || (len == 0U) ||
        (len > CAN_TP_MAX_PAYLOAD))
    {
        return CAN_STATUS_ERROR_PARAM;
    }
    if (ctx->tx_state != CAN_TP_TX_IDLE)
    {
        return CAN_STATUS_ERROR_BUSY;
    }

    memcpy(ctx->tx_buf, data, len);
    ctx->tx_len = len;
    ctx->tx_offset = 0U;
    ctx->tx_next_sn = 1U;
    ctx->tx_session = (uint8_t)(ctx->tx_session + 1U);
    ctx->tx_state = CAN_TP_TX_SEND_FF;
    ctx->tx_deadline_ms = now_ms + CAN_TP_TX_TIMEOUT_MS;

    status = tp_tx_pump(ctx, now_ms);
    if (status == CAN_STATUS_ERROR_STATE)
    {
        return status;
    }
    return CAN_STATUS_OK;
}

/** @brief 按帧类型分发一帧 TP 帧。 */
void CAN_TP_OnFrame(can_tp_ctx_t *ctx, const can_frame_t *frame,
                    uint32_t now_ms)
{
    uint8_t frame_type;

    if ((ctx == NULL) || (frame == NULL))
    {
        return;
    }
    if ((frame->id != ctx->rx_id) ||
        (frame->frame_type != CAN_FRAME_DATA) ||
        (frame->dlc != CAN_TP_FRAME_DLC))
    {
        return;
    }

    frame_type = (uint8_t)(frame->data[0] >> 4);
    switch (frame_type)
    {
        case CAN_TP_FT_FF:
            tp_rx_ff(ctx, frame, now_ms);
            break;

        case CAN_TP_FT_CF:
            tp_rx_cf(ctx, frame, now_ms);
            break;

        case CAN_TP_FT_FC:
            tp_rx_fc(ctx, frame, now_ms);
            break;

        default:
            break;
    }
}

/** @brief 周期服务：超时中止 + 发送续帧。 */
void CAN_TP_Task(can_tp_ctx_t *ctx, uint32_t now_ms)
{
    if (ctx == NULL)
    {
        return;
    }

    g_can_tp_stats.tx_state = ctx->tx_state;
    g_can_tp_stats.rx_state = ctx->rx_state;

    /* 接收端超时必须先于发送端触发（120 ms < 190 ms），
     * 保证“丢中间 CF”场景下接收端先计数并复位，不会被新 FF 掩盖。 */
    if ((ctx->rx_state != CAN_TP_RX_IDLE) &&
        ((int32_t)(now_ms - ctx->rx_deadline_ms) >= 0))
    {
        ctx->rx_state = CAN_TP_RX_IDLE;
        g_can_tp_stats.timeout_count++;
        g_can_tp_stats.rx_state = ctx->rx_state;
    }

    if ((ctx->tx_state != CAN_TP_TX_IDLE) &&
        ((int32_t)(now_ms - ctx->tx_deadline_ms) >= 0))
    {
        ctx->tx_state = CAN_TP_TX_IDLE;
        g_can_tp_stats.tx_fail++;
        g_can_tp_stats.tx_timeout_count++;
        g_can_tp_stats.tx_state = ctx->tx_state;
        return;
    }

    if ((ctx->tx_state == CAN_TP_TX_SEND_FF) ||
        (ctx->tx_state == CAN_TP_TX_SEND_CF))
    {
        (void)tp_tx_pump(ctx, now_ms);
        g_can_tp_stats.tx_state = ctx->tx_state;
    }
}

/** @brief 取走一包已完整重组并通过 CRC 的载荷。 */
uint8_t CAN_TP_TakeDelivered(can_tp_ctx_t *ctx, uint8_t *out,
                             uint8_t cap, uint8_t *len)
{
    if ((ctx == NULL) || (out == NULL) || (ctx->rx_delivered == 0U))
    {
        return 0U;
    }
    if (cap < ctx->rx_len)
    {
        return 0U;
    }

    memcpy(out, ctx->rx_buf, ctx->rx_len);
    if (len != NULL)
    {
        *len = ctx->rx_len;
    }
    ctx->rx_delivered = 0U;
    return 1U;
}
