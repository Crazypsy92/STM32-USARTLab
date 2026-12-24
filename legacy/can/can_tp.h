/**
 * @file    can_tp.h
 * @brief   轻量自定义多帧拆包/重组传输层（CAN-TP，参考 ISO-TP 思想）。
 *
 * @details
 *          **本模块不是 ISO 15765-2 实现**：只借用了“首帧/连续帧/流控帧”
 *          的分层思想，帧格式、流控语义、超时参数均为本项目自定义，
 *          不声明与任何 ISO-TP 实现互通。
 *
 *          ---- 传输参数 ----
 *          - 标准帧 ID：A→B `0x120`，B→A `0x121`；所有 TP 帧 DLC 固定 8。
 *          - 单包载荷上限：`CAN_TP_MAX_PAYLOAD` = 64 B；板级测试默认 32 B。
 *          - 整包校验：CRC-8/ATM（复用 can_proto 的 CAN_Proto_Crc8），
 *            发送端在 FF 头携带，接收端对“完整重组后的载荷”重算比对。
 *          - 帧间/会话超时：接收端 120 ms，发送端 190 ms（发送端更晚超时，
 *            保证“丢帧”场景下接收端先计数并复位，不会被新 FF 掩盖）。
 *
 *          ---- FF 首帧（DLC=8）----
 *          Byte0 [7:4] = 0x1（FF）；[3:0] = 总长度 bit[11:8]
 *          Byte1        总长度 bit[7:0]（1..64 有效）
 *          Byte2        session / msg_id（8-bit，每包 +1，FC 原样回显）
 *          Byte3        整包 CRC-8（覆盖 Byte4.. 及后续 CF 拼出的完整载荷）
 *          Byte4..7     载荷 Byte0..3（4 B）
 *
 *          ---- CF 连续帧（DLC=8）----
 *          Byte0 [7:4] = 0x2（CF）；[3:0] = sn（4-bit，首帧 CF 从 1 开始递增回绕）
 *          Byte1..7     载荷后续 7 B；最后一帧不足 7 B 时补 0，不参与 CRC。
 *
 *          ---- FC 流控/应答帧（DLC=8）----
 *          Byte0 [7:4] = 0x3（FC）；[3:0] = 子类型：
 *                        0=CTS 允许续发，1=ACK 整包完成，2=ABORT 中止
 *          Byte1        session（回显 FF 的 session）
 *          Byte2        状态：0=OK，1=CRC 错，2=序号错，3=长度错，4=状态错
 *          Byte3        接收端最近接受的 sn（CTS 时为期望的下一个 sn）
 *          Byte4..7     保留 0
 *
 *          ---- 可靠性规则 ----
 *          1) CRC 失败：`tp_crc_err_count++`，回 ABORT(CRC)，丢弃重组缓存，
 *             **绝不上交坏包**；
 *          2) CF 序号不等于期望值：`tp_seq_err_count++`，回 ABORT(SEQ) 并中止；
 *             空闲态收到 CF 同样按“非预期 CF”计入该计数；
 *          3) 接收端超时：`tp_timeout_count++`，立即清状态机并回到 IDLE，
 *             不交付任何截断数据；下一包 FF 可正常接收；
 *          4) 发送端等待 CTS/ACK 超时：`tp_tx_timeout_count++`、`tp_tx_fail++`，
 *             回到 IDLE 后由上层决定是否重试。
 *
 * @note 计数器集中在全局 `g_can_tp_stats`，便于 SWD 非停机采样与 OLED 显示。
 *       本工程同一时刻只有一个 TP 会话（A 发 / B 收），因此计数器不做多实例。
 */
#ifndef CAN_TP_H
#define CAN_TP_H

#include <stdint.h>
#include "can_frame.h"

/** @brief 单包载荷上限（字节）。 */
#define CAN_TP_MAX_PAYLOAD        (64U)
/** @brief 板级测试默认载荷长度（字节）。 */
#define CAN_TP_DEFAULT_PAYLOAD    (32U)
/** @brief 所有 TP 帧固定 DLC。 */
#define CAN_TP_FRAME_DLC          (8U)

/** @brief A→B 方向 TP 发送 ID（标准帧）。 */
#define CAN_TP_ID_A_TX            (0x120U)
/** @brief B→A 方向 TP 发送 ID（标准帧）。 */
#define CAN_TP_ID_B_TX            (0x121U)
/** @brief 本节点 TP 发送 ID：role=0(A)→0x120，role=1(B)→0x121。 */
#define CAN_TP_TX_ID(role)        (CAN_TP_ID_A_TX + (uint32_t)(role))
/** @brief 对端 TP 发送 ID（本节点接收）：A→0x121，B→0x120。 */
#define CAN_TP_PEER_ID(role)      (CAN_TP_ID_A_TX + (uint32_t)(1U - (role)))

/** @brief 接收端重组超时（ms）：帧间/会话超时。 */
#define CAN_TP_RX_TIMEOUT_MS      (120U)
/** @brief 发送端等待 CTS/ACK 超时（ms）：必须大于接收端，避免新 FF 抢先复位。 */
#define CAN_TP_TX_TIMEOUT_MS      (190U)

/** @brief 帧类型（Byte0 高 4 位）。 */
#define CAN_TP_FT_FF              (0x1U)
#define CAN_TP_FT_CF              (0x2U)
#define CAN_TP_FT_FC              (0x3U)

/** @brief FC 子类型（Byte0 低 4 位）。 */
#define CAN_TP_FC_CTS             (0x0U)
#define CAN_TP_FC_ACK             (0x1U)
#define CAN_TP_FC_ABORT           (0x2U)

/** @brief FC 状态码（Byte2）。 */
#define CAN_TP_ST_OK              (0x0U)
#define CAN_TP_ST_CRC             (0x1U)
#define CAN_TP_ST_SEQ             (0x2U)
#define CAN_TP_ST_LEN             (0x3U)
#define CAN_TP_ST_STATE           (0x4U)

/** @brief FF 携带的载荷字节数（Byte4..7）。 */
#define CAN_TP_FF_CHUNK           (4U)
/** @brief 每个 CF 携带的载荷字节数（Byte1..7）。 */
#define CAN_TP_CF_CHUNK           (7U)

/** @brief 发送状态机状态。 */
typedef uint8_t can_tp_tx_state_t;
enum
{
    CAN_TP_TX_IDLE = 0U, /**< 空闲，可发起新传输。 */
    CAN_TP_TX_SEND_FF,   /**< 待入队/重试首帧。 */
    CAN_TP_TX_WAIT_CTS,  /**< 首帧已发，等待对端 CTS。 */
    CAN_TP_TX_SEND_CF,   /**< 已获 CTS，正在续发连续帧。 */
    CAN_TP_TX_WAIT_ACK   /**< 连续帧已发完，等待整包 ACK/ABORT。 */
};

/** @brief 接收状态机状态。 */
typedef uint8_t can_tp_rx_state_t;
enum
{
    CAN_TP_RX_IDLE = 0U, /**< 空闲，等待 FF。 */
    CAN_TP_RX_WAIT_CF    /**< 已收到 FF，等待连续帧。 */
};

/**
 * @brief TP 全局计数器/调试快照。
 * @note 单实例模块；所有字段 32 位对齐，SWD 可逐字读取。
 */
typedef struct
{
    uint32_t tx_ok;            /**< 发送端：收到整包 ACK 的完成次数。 */
    uint32_t rx_ok;            /**< 接收端：完整重组且 CRC 通过的上交次数。 */
    uint32_t tx_fail;          /**< 发送端：ABORT/超时导致的失败次数。 */
    uint32_t crc_err_count;    /**< 接收端：整包 CRC 失败次数。 */
    uint32_t seq_err_count;    /**< 接收端：CF 错序/非预期次数。 */
    uint32_t timeout_count;    /**< 接收端：重组超时中止次数。 */
    uint32_t tx_timeout_count; /**< 发送端：等待 CTS/ACK 超时次数。 */
    uint32_t abort_count;      /**< 本端发出的 ABORT 帧总数。 */
    uint32_t drop_cf_count;    /**< 已执行的“丢弃中间 CF”注入次数。 */
    uint32_t corrupt_count;    /**< 已执行的“CF 载荷翻 1 bit”注入次数。 */
    uint32_t fc_tx_fail;       /**< 接收端：CTS/ACK/ABORT 入队失败次数。 */
    uint32_t elapsed_ms;       /**< 发送端：最近一轮 N 次成功传输的总耗时（ms）。 */
    uint8_t  tx_state;         /**< 当前发送状态机状态（调试）。 */
    uint8_t  rx_state;         /**< 当前接收状态机状态（调试）。 */
    uint8_t  inject;           /**< 测试触发位：bit0=TpDropCF，bit1=TpCorrupt。 */
    uint8_t  run_done;         /**< 发送端：本轮目标次数已完成。 */
} can_tp_stats_t;

/** @brief TP 全局计数器，SWD/OLED 观察入口。 */
extern volatile can_tp_stats_t g_can_tp_stats;

/**
 * @brief TP 协议上下文（发送/接收缓存 + 状态机）。
 * @note 由应用静态分配；`CAN_TP_Init()` 清零并写入本节点 ID。
 */
typedef struct
{
    uint32_t tx_id;                     /**< 本节点 TP 发送 ID。 */
    uint32_t rx_id;                     /**< 对端 TP 发送 ID（本节点接收）。 */
    uint8_t  tx_state;                  /**< can_tp_tx_state_t。 */
    uint8_t  tx_session;                /**< 当前发送 session。 */
    uint8_t  tx_next_sn;                /**< 下一个 CF 的 sn（1..15）。 */
    uint8_t  tx_len;                    /**< 当前发送载荷长度。 */
    uint8_t  tx_offset;                 /**< 已发送载荷偏移。 */
    uint8_t  inject_drop_sn;            /**< >0：在该 sn 丢弃并停止续发（一次性）。 */
    uint8_t  inject_corrupt_sn;         /**< >0：翻转该 sn 载荷 1 bit（一次性）。 */
    uint8_t  tx_buf[CAN_TP_MAX_PAYLOAD];/**< 待发送载荷。 */
    uint32_t tx_deadline_ms;            /**< 发送超时时刻（ms）。 */

    uint8_t  rx_state;                  /**< can_tp_rx_state_t。 */
    uint8_t  rx_session;                /**< 当前重组 session。 */
    uint8_t  rx_len;                    /**< 本包总长度。 */
    uint8_t  rx_received;               /**< 已重组字节数。 */
    uint8_t  rx_next_sn;                /**< 期望的下一个 CF sn。 */
    uint8_t  rx_last_sn;                /**< 最近接受的 CF sn。 */
    uint8_t  rx_crc;                    /**< FF 携带的整包 CRC-8。 */
    uint8_t  rx_delivered;              /**< 1=有一包完整载荷待上层取走。 */
    uint8_t  rx_buf[CAN_TP_MAX_PAYLOAD];/**< 重组载荷缓存。 */
    uint32_t rx_deadline_ms;            /**< 重组超时时刻（ms）。 */
} can_tp_ctx_t;

/** @brief 清零 TP 全局计数器（不改动 CAN 控制器/软件队列）。 */
void CAN_TP_ResetStats(void);

/**
 * @brief 初始化 TP 上下文并绑定本节点收发 ID。
 * @param[out] ctx   协议上下文。
 * @param[in]  tx_id 本节点发送 ID（A=0x120，B=0x121）。
 * @param[in]  rx_id 对端发送 ID（A=0x121，B=0x120）。
 * @note 不清零 `g_can_tp_stats`；如需从零统计请调用 CAN_TP_ResetStats()。
 */
void CAN_TP_Init(can_tp_ctx_t *ctx, uint32_t tx_id, uint32_t rx_id);

/**
 * @brief 非阻塞发起一次多帧传输（FF 立即尝试入队）。
 * @param[in,out] ctx 协议上下文。
 * @param[in]     data 载荷缓冲区。
 * @param[in]     len  载荷长度，1..CAN_TP_MAX_PAYLOAD。
 * @param[in]     now_ms 当前毫秒时基。
 * @return can_status_t
 * @retval CAN_STATUS_OK            FF 已入队/已开始传输。
 * @retval CAN_STATUS_ERROR_BUSY    上一包尚未结束（tx_state != IDLE）。
 * @retval CAN_STATUS_ERROR_PARAM  len 越界或 data 为 NULL。
 * @retval CAN_STATUS_ERROR_STATE  BSP CAN 未就绪/发送队列忙，可下轮重试。
 * @note 本函数只发首帧；后续由 CAN_TP_Task() 驱动。
 */
can_status_t CAN_TP_Send(can_tp_ctx_t *ctx, const uint8_t *data,
                         uint8_t len, uint32_t now_ms);

/**
 * @brief 处理一帧属于本节点 TP 接收 ID 的 CAN 帧（FF/CF/FC）。
 * @param[in,out] ctx   协议上下文。
 * @param[in]     frame 收到的帧（DLC 必须为 8）。
 * @param[in]     now_ms 当前毫秒时基。
 * @note 接收端在合法 FF 后自动回 CTS，整包校验后回 ACK 或 ABORT；
 *       发送端在此处理 CTS/ACK/ABORT。非 TP 帧请勿传入。
 */
void CAN_TP_OnFrame(can_tp_ctx_t *ctx, const can_frame_t *frame,
                    uint32_t now_ms);

/**
 * @brief 周期服务：发送续帧、接收/发送超时中止。
 * @param[in,out] ctx 协议上下文。
 * @param[in]     now_ms 当前毫秒时基。
 * @note 主循环每轮调用；不阻塞。
 */
void CAN_TP_Task(can_tp_ctx_t *ctx, uint32_t now_ms);

/**
 * @brief 查询发送状态机是否空闲（IDLE 才可发起下一包）。
 * @return 1=空闲，0=传输中。
 */
uint8_t CAN_TP_IsIdle(const can_tp_ctx_t *ctx);

/**
 * @brief 取走最近一包已完整重组并通过 CRC 的载荷（可选上层接口）。
 * @param[in,out] ctx  协议上下文。
 * @param[out]    out  输出缓冲区，至少 len 字节。
 * @param[in]     cap  输出缓冲区容量。
 * @param[out]    len  实际载荷长度；可为 NULL。
 * @return 1=取到一包；0=当前无可取载荷或参数非法。
 * @note 读取后清除 rx_delivered 标志；不会返回 CRC/序号/超时失败的数据。
 */
uint8_t CAN_TP_TakeDelivered(can_tp_ctx_t *ctx, uint8_t *out,
                             uint8_t cap, uint8_t *len);

#endif /* CAN_TP_H */
