/**
 * @file    can_proto.h
 * @brief   E7 应用层最小帧协议：8 字节帧 + 4-bit 滚动计数 + CRC-8/ATM。
 * @details 本模块不依赖具体 MCU，只依赖 can_frame.h 的通用帧结构。
 *
 *          ---- 8 字节数据帧布局（DLC 固定为 8） ----
 *          Byte0  [7:4] roll_cnt  4-bit 滚动计数器，每发送一帧 +1，0..15 回绕
 *                 [3:0] msg_type  消息类型（CAN_PROTO_MSG_*）
 *          Byte1  seq LSB          16-bit 应用序号（小端）
 *          Byte2  seq MSB
 *          Byte3  val LSB          16-bit 应用载荷（小端）
 *          Byte4  val MSB
 *          Byte5  info             8-bit 应用信息（当前放对端 REC 等）
 *          Byte6  aux              8-bit 应用辅助（当前放固定测试码）
 *          Byte7  crc8             CRC-8/ATM 校验
 *
 *          CRC-8/ATM 参数：poly=0x07，init=0x00，refin=false，refout=false，
 *          xorout=0x00；覆盖 Byte0..Byte6 共 7 字节；标准校验值 "123456789"=0xF4。
 *
 *          ---- 接收规则 ----
 *          1) DLC != 8 → 返回 ERR_DLC，由调用方丢弃（不计 CRC 错误）；
 *          2) CRC 不匹配 → crc_err_count++ 并返回 ERR_CRC；
 *             **不更新**滚动计数基线、不解析载荷、不刷新链路活性/序号；
 *          3) CRC 通过 → 校验 4-bit 滚动计数是否为“上次+1”：
 *             不连续（跳号/重复）→ roll_err_count++，随后仍以本帧重建基线。
 *
 * @note 发送侧滚动计数由 can_proto_ctx_t.tx_roll 维护，业务帧与心跳帧共用
 *       同一条计数流（同一发送方的所有协议帧连续编号）。
 */
#ifndef CAN_PROTO_H
#define CAN_PROTO_H

#include <stdint.h>
#include "can_frame.h"

/** @brief 协议帧固定长度（字节）。 */
#define CAN_PROTO_FRAME_LEN   (8U)

/** @brief 协议消息类型（Byte0 低 4 位）。 */
#define CAN_PROTO_MSG_DATA    (0x1U)  /**< 业务数据帧 */
#define CAN_PROTO_MSG_HB      (0x2U)  /**< 独立心跳帧 */

/** @brief CRC-8/ATM 参数。 */
#define CAN_PROTO_CRC8_POLY   (0x07U)
#define CAN_PROTO_CRC8_INIT   (0x00U)

/** @brief 单 bit 注入时的目标字节选择：偶数帧翻转载荷 Byte6，奇数帧翻转校验 Byte7。 */
#define CAN_PROTO_INJECT_PAYLOAD_BIT  (0x01U)
#define CAN_PROTO_INJECT_CRC_BIT      (0x01U)

/** @brief 协议层接收结果。 */
typedef uint8_t can_proto_result_t;
enum
{
    CAN_PROTO_OK = 0U,      /**< 校验通过。 */
    CAN_PROTO_ERR_DLC = 1U, /**< DLC 不是 8，非协议帧。 */
    CAN_PROTO_ERR_CRC = 2U  /**< CRC-8 校验失败。 */
};

/** @brief 解码后的应用载荷。 */
typedef struct
{
    uint16_t seq;   /**< 16-bit 应用序号。 */
    uint16_t val;   /**< 16-bit 应用载荷。 */
    uint8_t  info;  /**< Byte5 应用信息。 */
    uint8_t  aux;   /**< Byte6 应用辅助。 */
} can_proto_payload_t;

/**
 * @brief 协议上下文：发送滚动计数、接收滚动基线/错误计数。
 * @note 每个节点一个实例；计数由 can_proto 模块维护，应用层只读。
 */
typedef struct
{
    uint8_t  tx_roll;        /**< 下一帧使用的滚动计数（0..15）。 */
    uint8_t  rx_roll;        /**< 最近一次 CRC 通过帧的滚动计数。 */
    uint8_t  rx_roll_valid;  /**< 接收滚动基线是否已建立。 */
    uint32_t crc_err_count;  /**< CRC-8 失败丢弃帧数。 */
    uint32_t roll_err_count; /**< 滚动计数跳号/重复次数。 */
} can_proto_ctx_t;

/** @brief 清空协议上下文（发送/接收计数归零）。 */
void CAN_Proto_Init(can_proto_ctx_t *ctx);

/**
 * @brief 计算 CRC-8/ATM（poly=0x07，init=0，无反射，无 xorout）。
 * @param[in] data 数据缓冲区。
 * @param[in] len  字节数。
 * @return 8-bit CRC。
 */
uint8_t CAN_Proto_Crc8(const uint8_t *data, uint8_t len);

/**
 * @brief 组帧并计算 CRC（调用后 tx_roll 自动 +1）。
 * @param[in,out] ctx            协议上下文。
 * @param[out]    frame          输出帧（DLC=8，数据帧）。
 * @param[in]     id             CAN ID。
 * @param[in]     id_type        标准/扩展帧。
 * @param[in]     msg_type       消息类型（低 4 位有效）。
 * @param[in]     payload        应用载荷。
 * @param[in]     inject_one_bit 1=CRC 计算后故意翻转 1 个 bit（故障注入），0=正常。
 * @return CAN_STATUS_OK / CAN_STATUS_ERROR_PARAM。
 */
can_status_t CAN_Proto_Encode(can_proto_ctx_t *ctx, can_frame_t *frame,
                              uint32_t id, can_id_type_t id_type,
                              uint8_t msg_type,
                              const can_proto_payload_t *payload,
                              uint8_t inject_one_bit);

/**
 * @brief 解码并校验一帧。
 * @param[in,out] ctx      协议上下文（失败时累加 crc_err_count/roll_err_count）。
 * @param[in]     frame    接收帧。
 * @param[out]    payload  校验通过后的载荷输出；可为 NULL。
 * @param[out]    msg_type 校验通过后的消息类型输出；可为 NULL。
 * @return CAN_PROTO_OK / CAN_PROTO_ERR_DLC / CAN_PROTO_ERR_CRC。
 * @note 只有 CAN_PROTO_OK 才会更新 rx_roll 基线与载荷输出。
 */
can_proto_result_t CAN_Proto_Decode(can_proto_ctx_t *ctx,
                                    const can_frame_t *frame,
                                    can_proto_payload_t *payload,
                                    uint8_t *msg_type);

#endif /* CAN_PROTO_H */
