/**
 * @file    can_proto.c
 * @brief   E7 应用层最小帧协议实现（8 字节帧 + 4-bit 滚动计数 + CRC-8/ATM）。
 */
#include "can_proto.h"
#include <stddef.h>
#include <string.h>

/** @brief 清空协议上下文。 */
void CAN_Proto_Init(can_proto_ctx_t *ctx)
{
    if (ctx == NULL)
    {
        return;
    }
    memset(ctx, 0, sizeof(*ctx));
}

/** @brief CRC-8/ATM：poly=0x07，init=0x00，无反射，无 xorout。 */
uint8_t CAN_Proto_Crc8(const uint8_t *data, uint8_t len)
{
    uint8_t crc = CAN_PROTO_CRC8_INIT;
    uint8_t i;
    uint8_t bit;

    for (i = 0U; i < len; ++i)
    {
        crc ^= data[i];
        for (bit = 0U; bit < 8U; ++bit)
        {
            if ((crc & 0x80U) != 0U)
            {
                crc = (uint8_t)((uint8_t)(crc << 1) ^ CAN_PROTO_CRC8_POLY);
            }
            else
            {
                crc = (uint8_t)(crc << 1);
            }
        }
    }
    return crc;
}

/** @brief 组帧、计算 CRC，并按需注入 1-bit 错误；成功后滚动计数 +1。 */
can_status_t CAN_Proto_Encode(can_proto_ctx_t *ctx, can_frame_t *frame,
                              uint32_t id, can_id_type_t id_type,
                              uint8_t msg_type,
                              const can_proto_payload_t *payload,
                              uint8_t inject_one_bit)
{
    frame->id = id;
    frame->id_type = id_type;
    frame->frame_type = CAN_FRAME_DATA;
    frame->dlc = CAN_PROTO_FRAME_LEN;

    frame->data[0] = (uint8_t)(((ctx->tx_roll & 0x0FU) << 4) | (msg_type & 0x0FU));
    frame->data[1] = (uint8_t)(payload->seq & 0xFFU);
    frame->data[2] = (uint8_t)((payload->seq >> 8) & 0xFFU);
    frame->data[3] = (uint8_t)(payload->val & 0xFFU);
    frame->data[4] = (uint8_t)((payload->val >> 8) & 0xFFU);
    frame->data[5] = payload->info;
    frame->data[6] = payload->aux;
    frame->data[7] = CAN_Proto_Crc8(frame->data, (uint8_t)(CAN_PROTO_FRAME_LEN - 1U));

    if (inject_one_bit != 0U)
    {
        /* 偶数滚动计数翻转载荷位、奇数翻转 CRC 位：两种都必然导致对端 CRC 失败，
         * 用于验证“校验错误帧不会污染有效计数/滚动基线”。 */
        if ((ctx->tx_roll & 0x01U) != 0U)
        {
            frame->data[7] ^= CAN_PROTO_INJECT_CRC_BIT;
        }
        else
        {
            frame->data[6] ^= CAN_PROTO_INJECT_PAYLOAD_BIT;
        }
    }

    ctx->tx_roll = (uint8_t)((ctx->tx_roll + 1U) & 0x0FU);
    return CAN_STATUS_OK;
}

/** @brief 校验 DLC/CRC，CRC 通过后检查 4-bit 滚动计数连续性并解析载荷。 */
can_proto_result_t CAN_Proto_Decode(can_proto_ctx_t *ctx,
                                    const can_frame_t *frame,
                                    can_proto_payload_t *payload,
                                    uint8_t *msg_type)
{
    uint8_t roll;
    uint8_t expected;

    if ((frame->dlc != CAN_PROTO_FRAME_LEN) ||
        (frame->frame_type != CAN_FRAME_DATA))
    {
        return CAN_PROTO_ERR_DLC;
    }

    if (CAN_Proto_Crc8(frame->data, (uint8_t)(CAN_PROTO_FRAME_LEN - 1U)) !=
        frame->data[7])
    {
        /* CRC 失败：只累计错误，不触碰滚动基线/载荷/链路活性。 */
        ctx->crc_err_count++;
        return CAN_PROTO_ERR_CRC;
    }

    roll = (uint8_t)((frame->data[0] >> 4) & 0x0FU);
    if (ctx->rx_roll_valid != 0U)
    {
        expected = (uint8_t)((ctx->rx_roll + 1U) & 0x0FU);
        if (roll != expected)
        {
            ctx->roll_err_count++;
        }
    }
    ctx->rx_roll = roll;
    ctx->rx_roll_valid = 1U;

    if (payload != NULL)
    {
        payload->seq = (uint16_t)((uint16_t)frame->data[1] |
                                  ((uint16_t)frame->data[2] << 8));
        payload->val = (uint16_t)((uint16_t)frame->data[3] |
                                  ((uint16_t)frame->data[4] << 8));
        payload->info = frame->data[5];
        payload->aux = frame->data[6];
    }
    if (msg_type != NULL)
    {
        *msg_type = (uint8_t)(frame->data[0] & 0x0FU);
    }

    return CAN_PROTO_OK;
}
