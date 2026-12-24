/**
 * @file app_can_test.c
 * @brief CAN 双节点乒乓回传测试应用实现
 * @details 同一份代码烧录到两块板子：
 *          - PB7 接 GND = 节点 A（主动发起方）
 *          - PB7 悬空   = 节点 B（应答回传方）
 *          测试场景通过菜单 ENUM 动态切换：
 *          - PINGPONG  : 标准帧 0x101/0x102, 固定 8 字节, 200ms
 *          - DLC_SCAN  : A 节点 DLC 在 0..8 循环, B 节点逐字节回显比对
 *          - EXT_FRAME : 换用 29-bit ID, 验证扩展格式滤波器
 *          - STRESS    : 10ms 周期满载荷, 观察 RTT/TEC/REC 上升
 *
 *          P0-R1 可靠性补齐：
 *          - 链路超时基于独立的 last_valid_rx_tick，阈值 3×周期（E2）；
 *          - 每轮排空 FIFO0，FOVR0 置位即计数并清除（E4）；
 *          - EW/EP/BOFF 边沿计数、LEC 与 Bus-Off 恢复耗时（E5）；
 *          - 菜单 "B Mute" 抑制 B 的应用层回复（硬件 ACK 保留），
 *            "Rx Stall" 临时屏蔽 RX0 中断 50ms 以复现 FIFO0 溢出。
 *
 *          P0-R2 中断化补齐：
 *          - BSP_CAN_Transmit 改为 32 帧非阻塞队列 + TX 中断续发；
 *          - RX0 中断搬 FIFO0 到 32 帧软件队列并打 DWT 周期戳；
 *          - SCE 中断捕获 EW/EP/BOFF 边沿，BOFF 恢复耗时精确到 µs；
 *          - RTT 改用 DWT 微秒差，新增序号 gap/dup 统计与 24 帧 Tx Burst。
 *
 *          P1-R3 封版补齐：
 *          - E10 高负载档位：STRESS 模式支持 ~30% / ~50% 总线负载节拍，
 *            8 字节 CRC-8 协议帧 + 独立心跳照常运行；
 *          - 轻量 RTT µs 直方图（32 桶）+ 32 槽流水线时间戳环，
 *            离线算 p50/p99/max 与估算总线负载；
 *          - E9 运行时 250k/500k 波特率切换入口（RAM 注入，无需另编固件）；
 *          - 汇总 IWDG 复位原因 / 时钟降级标志到统计结构体。
 */
#include "app_can_test.h"
#include "bsp_can.h"
#include "can_proto.h"
#include "can_tp.h"
#include "delay.h"
#include "sys_guard.h"
#include <string.h>

/* ---- 引脚：PB7 节点身份识别（内部上拉输入） ---- */
#define NODE_ID_PORT          GPIOB
#define NODE_ID_PIN           LL_GPIO_PIN_7
#define NODE_ID_CLK_ENABLE()  LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_GPIOB)

/* ---- LED：PC13 每完成一次有效收发翻转 ---- */
#define NODE_LED_PORT         GPIOC
#define NODE_LED_PIN          LL_GPIO_PIN_13

volatile app_can_test_stats_t g_can_test_stats;

/* ---- P1-R3 RAM 注入入口（tools/hw 直接写，不经过菜单/OLED） ---- */
volatile uint8_t g_can_mode_req = 0U;
volatile uint8_t g_can_stress_level_req = 0U;
volatile uint8_t g_can_bitrate_req = 0U;

/* ---- P1-R3 RTT µs 直方图：32 桶，uint16 饱和计数（RAM 64 B） ---- */
volatile uint16_t g_rtt_hist[APP_RTT_HIST_BUCKETS];

/* 桶 16..30 的下边界；桶 16 = [1024,1280)，桶 31 = ≥24576 µs。 */
static const uint16_t k_rtt_hi_edges[15] =
{
    1280U, 1536U, 1792U, 2048U, 2560U, 3072U, 3584U, 4096U, 5120U,
    6144U, 8192U, 10240U, 12288U, 16384U, 24576U
};

/* ---- 内部状态 ---- */
static uint16_t s_sequence = 0U;          /**< 发送序列号，每成功入队一帧自增 */
static uint16_t s_last_sent_seq = 0U;     /**< 上次发出的 Seq（用于应答比对） */
static uint16_t s_last_sent_val = 0U;      /**< 上次发出的 Val */
static uint32_t s_last_tx_tick = 0U;      /**< 节点 A 上次发送时间戳（仅用于周期调度） */
static uint32_t s_last_valid_rx_tick = 0U; /**< 最近一次有效接收时刻：A=匹配 ACK，B=有效请求（E2 超时唯一依据） */
static uint8_t  s_current_dlc = CAN_MAX_DLC; /**< 当前 DLC（DLC 扫描模式自增） */
static uint32_t s_dlc_step_tick = 0U;     /**< DLC 扫描模式上次切档时间戳 */

/* ---- P1-R3 高负载节拍与流水线 RTT 时间戳环 ---- */
static uint8_t  s_stress_level = APP_STRESS_LEVEL_LEGACY;  /**< STRESS 档位（0/1/2） */
static uint32_t s_hl_acc = 0U;            /**< 高负载节拍累加器（毫帧 = 帧×1000） */
static uint32_t s_hl_last_ms = 0U;        /**< 上次节拍计算时刻 */
static uint32_t s_rt_ts[APP_RTT_RING_LEN]; /**< 各槽入队 DWT 时间戳 */
static uint16_t s_rt_seq[APP_RTT_RING_LEN];/**< 各槽对应 Seq（防覆盖后误配） */
static uint32_t s_rt_valid = 0U;          /**< 槽有效位图（bit i = 槽 i） */

/* ---- 运行时可切换的 CAN 工作模式（波特率重初始化时沿用） ---- */
static bsp_can_mode_t s_bsp_mode = BSP_CAN_MODE_NORMAL;

/* ---- E6 轻量版：接收方向连续序号检查 ---- */
static uint16_t s_ack_expected_seq = 0U;   /**< A 期望的下一个 ACK Seq */
static uint8_t  s_ack_seq_valid = 0U;      /**< A 是否已建立 ACK Seq 基线 */
static uint16_t s_req_expected_seq = 0U;   /**< B 期望的下一个请求 Seq */
static uint8_t  s_req_seq_valid = 0U;      /**< B 是否已建立请求 Seq 基线 */

/* ---- Tx Burst 状态 ---- */
static uint8_t  s_burst_active = 0U;
static uint16_t s_burst_base_seq = 0U;     /**< 本次突发首帧 Seq */
static uint16_t s_burst_enqueued = 0U;
static uint16_t s_burst_acked = 0U;
static uint32_t s_burst_start_ms = 0U;

/* ---- 应用层拒收帧（与 BSP 硬件丢帧分开统计） ---- */
static uint32_t s_app_rx_dropped = 0U;

/* ---- E2 测试开关：节点 B 抑制应用层回复（硬件 ACK 仍由控制器自动完成） ---- */
static uint8_t  s_reply_suppressed = 0U;

/* ---- E7 应用层协议（4-bit 滚动计数 + CRC-8）与双节点独立心跳 ---- */
static can_proto_ctx_t s_proto;           /**< 协议上下文（滚动计数/CRC 错误统计） */
static uint32_t s_peer_hb_tick = 0U;      /**< 对端心跳最近有效接收时刻（ms） */
static uint32_t s_last_hb_tx_tick = 0U;   /**< 本端上次心跳发送时刻（ms） */
static uint16_t s_hb_seq = 0U;            /**< 心跳序号 */
static uint8_t  s_hb_pause = 0U;          /**< 暂停本端心跳发送开关 */
static uint8_t  s_inject_fault = 0U;      /**< 单 bit 错误注入开关 */
static uint8_t  s_inj_div = 0U;           /**< 注入分频计数 */

/* ---- E8 轻量多帧传输（CAN-TP）测试状态 ---- */
static can_tp_ctx_t s_tp;                 /**< TP 协议上下文（发送/重组缓存） */
static uint32_t s_tp_t0_ms = 0U;          /**< 本轮 1000 次传输的起点时刻 */
static uint16_t s_tp_seq = 0U;           /**< 测试载荷序号（仅用于构造确定性数据） */

/**
 * @brief 初始化 PB7 为内部上拉输入，读取电平确定节点角色。
 * @return APP_NODE_ROLE_A（PB7=低）或 APP_NODE_ROLE_B（PB7=高）
 */
static app_node_role_t detect_node_role(void)
{
    LL_GPIO_InitTypeDef cfg = {0};

    NODE_ID_CLK_ENABLE();

    cfg.Pin = NODE_ID_PIN;
    cfg.Mode = LL_GPIO_MODE_INPUT;
    cfg.Pull = LL_GPIO_PULL_UP;           /* 内部上拉：悬空时读出 1 */
    LL_GPIO_Init(NODE_ID_PORT, &cfg);

    /* 稍微延时等上拉稳定后再读 */
    Delay_ms(2);

    if (LL_GPIO_IsInputPinSet(NODE_ID_PORT, NODE_ID_PIN) == 0U)
    {
        return APP_NODE_ROLE_A;           /**< PB7 接 GND → 节点 A */
    }
    return APP_NODE_ROLE_B;               /**< PB7 悬空 → 节点 B */
}

/**
 * @brief 初始化 PC13 LED 为推挽输出。
 */
static void init_led(void)
{
    LL_GPIO_InitTypeDef cfg = {0};

    LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_GPIOC);

    cfg.Pin = NODE_LED_PIN;
    cfg.Mode = LL_GPIO_MODE_OUTPUT;
    cfg.Speed = LL_GPIO_SPEED_FREQ_LOW;
    cfg.OutputType = LL_GPIO_OUTPUT_PUSHPULL;
    LL_GPIO_Init(NODE_LED_PORT, &cfg);

    LL_GPIO_SetOutputPin(NODE_LED_PORT, NODE_LED_PIN);   /* 默认熄灭（低电平点亮） */
}

/**
 * @brief 翻转板载 LED（每完成一次有效收发调用一次）。
 */
static void led_toggle(void)
{
    LL_GPIO_TogglePin(NODE_LED_PORT, NODE_LED_PIN);
}

/**
 * @brief 按当前测试模式 + 节点角色选择使用的 CAN ID。
 */
static uint32_t select_tx_id(void)
{
    if (g_can_test_stats.test_mode == APP_TEST_MODE_EXT_FRAME)
    {
        return (g_can_test_stats.node_role == APP_NODE_ROLE_A)
                   ? APP_CAN_EXT_ID_A_TX
                   : APP_CAN_EXT_ID_B_TX;
    }
    return (g_can_test_stats.node_role == APP_NODE_ROLE_A)
               ? APP_CAN_ID_A_TX
               : APP_CAN_ID_B_TX;
}

/**
 * @brief 按当前测试模式 + 节点角色选择接收方的 CAN ID（用于滤波器）。
 */
static uint32_t select_rx_id(void)
{
    if (g_can_test_stats.test_mode == APP_TEST_MODE_EXT_FRAME)
    {
        return (g_can_test_stats.node_role == APP_NODE_ROLE_A)
                   ? APP_CAN_EXT_ID_B_TX
                   : APP_CAN_EXT_ID_A_TX;
    }
    return (g_can_test_stats.node_role == APP_NODE_ROLE_A)
               ? APP_CAN_ID_B_TX
               : APP_CAN_ID_A_TX;
}

/**
 * @brief 按节点角色 + 测试模式配置三 Bank 硬件滤波器。
 * @note Bank0 = 业务帧（标准/扩展随测试模式），Bank1 = 对端心跳（标准帧），
 *       Bank2 = 对端 TP 帧（0x120/0x121，标准帧）。三路路由同一 FIFO0，
 *       应用层按 ID 分流；三路在同一 FINIT 窗口内原子生效。
 */
static void configure_filter(void)
{
    can_filter_t primary;
    can_filter_t hb;
    can_filter_t tp;
    uint32_t rx_id = select_rx_id();

    if (g_can_test_stats.test_mode == APP_TEST_MODE_EXT_FRAME)
    {
        /* 扩展帧：RX ID 29 位全比较 + IDE 位必须为 1 */
        primary.id_type = CAN_ID_EXTENDED;
        primary.id = rx_id & CAN_EXT_ID_MASK;
        primary.id_mask = CAN_EXT_ID_MASK;
    }
    else
    {
        /* 标准帧：RX ID 11 位全比较 + IDE 位必须为 0 */
        primary.id_type = CAN_ID_STANDARD;
        primary.id = rx_id & CAN_STD_ID_MASK;
        primary.id_mask = CAN_STD_ID_MASK;
    }

    /* 心跳 ID 与业务 ID 独立，必须用第二个 Bank 同时接收。 */
    hb.id_type = CAN_ID_STANDARD;
    hb.id = APP_CAN_HB_PEER_ID(g_can_test_stats.node_role) & CAN_STD_ID_MASK;
    hb.id_mask = CAN_STD_ID_MASK;

    /* TP 帧使用独立 ID（A→B 0x120 / B→A 0x121），必须用第三 Bank 接收。 */
    tp.id_type = CAN_ID_STANDARD;
    tp.id = CAN_TP_PEER_ID(g_can_test_stats.node_role) & CAN_STD_ID_MASK;
    tp.id_mask = CAN_STD_ID_MASK;

    (void)BSP_CAN_SetFilterTriple(&primary, &hb, &tp);
}

/**
 * @brief 判断本帧是否触发一次单 bit 错误注入（每 APP_CAN_INJECT_EVERY 帧一次）。
 */
static uint8_t data_inject_due(void)
{
    if (s_inject_fault == 0U)
    {
        return 0U;
    }
    s_inj_div++;
    if (s_inj_div >= APP_CAN_INJECT_EVERY)
    {
        s_inj_div = 0U;
        return 1U;
    }
    return 0U;
}

/**
 * @brief 把一个 RTT 微秒样本累加进 32 桶直方图（uint16 饱和计数）。
 * @note 0..1023 µs 每 64 µs 一桶；≥1024 µs 走 15 级分段边界。
 *       桶计数饱和到 0xFFFF，只影响 p99 尾部的极端占比，不影响 min/max。
 */
static void rtt_hist_add(uint32_t us)
{
    uint8_t idx;

    if (us < APP_RTT_HIST_LINEAR_MAX)
    {
        idx = (uint8_t)(us / APP_RTT_HIST_LINEAR_STEP);
    }
    else
    {
        idx = 16U;
        while ((idx < (APP_RTT_HIST_BUCKETS - 1U)) &&
               (us >= (uint32_t)k_rtt_hi_edges[idx - 16U]))
        {
            idx++;
        }
    }

    if (g_rtt_hist[idx] != 0xFFFFU)
    {
        g_rtt_hist[idx]++;
    }
    g_can_test_stats.rtt_samples++;
}

/** @brief 记录一帧业务的入队时间戳（按 Seq 低 5 位入环，供流水线匹配 RTT）。 */
static void rt_ring_store(uint16_t seq, uint32_t ts_cycles)
{
    const uint8_t idx = (uint8_t)(seq & (APP_RTT_RING_LEN - 1U));

    s_rt_ts[idx] = ts_cycles;
    s_rt_seq[idx] = seq;
    s_rt_valid |= (1UL << idx);
}

/**
 * @brief 按 Seq 取回待匹配的入队时间戳。
 * @return 1=命中并已消费该槽；0=无匹配（回包迟到/重复/已被覆盖）。
 */
static uint8_t rt_ring_take(uint16_t seq, uint32_t *ts_cycles)
{
    const uint8_t idx = (uint8_t)(seq & (APP_RTT_RING_LEN - 1U));

    if (((s_rt_valid >> idx) & 1UL) == 0U)
    {
        return 0U;
    }
    if (s_rt_seq[idx] != seq)
    {
        return 0U;
    }

    s_rt_valid &= ~(1UL << idx);
    *ts_cycles = s_rt_ts[idx];
    return 1U;
}

/**
 * @brief 组装一帧业务数据帧。
 * @param id       CAN ID（标准 11 位或扩展 29 位，由 id_type 决定）
 * @param id_type  CAN_ID_STANDARD / CAN_ID_EXTENDED
 * @param seq      序列号
 * @param val      测试值
 * @param rec      自身 REC（填入 Byte5/info）
 * @param dlc      数据长度（仅 DLC 扫描模式的旧格式使用）
 * @return 组装好的 can_frame_t
 * @note 非 DLC_SCAN 模式：8 字节协议帧（滚动计数 + CRC-8），按开关注入 1 bit 错误。
 *       DLC_SCAN 模式：保留旧字节布局（DLC 0..8 可变、无 CRC），维持原测试语义。
 */
static can_frame_t build_frame(uint32_t id,
                               can_id_type_t id_type,
                               uint16_t seq,
                               uint16_t val,
                               uint8_t rec,
                               uint8_t dlc)
{
    can_frame_t frame;

    memset(&frame, 0, sizeof(frame));

    if (g_can_test_stats.test_mode != APP_TEST_MODE_DLC_SCAN)
    {
        can_proto_payload_t payload;
        uint8_t inject = data_inject_due();

        payload.seq = seq;
        payload.val = val;
        payload.info = rec;
        payload.aux = APP_CAN_DATA_AUX;
        (void)CAN_Proto_Encode(&s_proto, &frame, id, id_type,
                               CAN_PROTO_MSG_DATA, &payload, inject);
        if (inject != 0U)
        {
            g_can_test_stats.inject_count++;
        }
        return frame;
    }

    frame.id = id;
    frame.id_type = id_type;
    frame.frame_type = CAN_FRAME_DATA;
    frame.dlc = dlc;

    /* 载荷填充：前 4 字节为 Seq/Val/REC，后面按模式补固定测试码。
     * DLC < 4 时只填有效字节；DLC=0 时不填任何载荷。 */
    if (dlc > 0U) frame.data[0] = (uint8_t)(seq & 0xFFU);
    if (dlc > 1U) frame.data[1] = (uint8_t)((seq >> 8) & 0xFFU);
    if (dlc > 2U) frame.data[2] = (uint8_t)(val & 0xFFU);
    if (dlc > 3U) frame.data[3] = (uint8_t)((val >> 8) & 0xFFU);
    if (dlc > 4U) frame.data[4] = rec;
    if (dlc > 5U) frame.data[5] = APP_CAN_PATTERN_5;
    if (dlc > 6U) frame.data[6] = APP_CAN_PATTERN_6;
    if (dlc > 7U) frame.data[7] = APP_CAN_PATTERN_7;

    return frame;
}

/**
 * @brief 按测试模式返回当前使用的 ID 格式（前置声明，供发送路径使用）。
 */
static can_id_type_t current_id_type(void);

/**
 * @brief 组装并入队一帧业务数据帧，同时记录流水线 RTT 时间戳。
 * @note 时间戳取“应用提交发送”时刻（含队列等待），入队成功才写环，
 *       避免发送失败后残留一个永远不会被回包消费的旧槽。
 */
static void send_business_frame(void)
{
    can_frame_t outgoing;
    uint32_t ts_cycles;

    s_last_sent_seq = s_sequence;
    s_last_sent_val = (uint16_t)(s_sequence * 0x1F8BU);  /* 模拟传感器数据 */

    outgoing = build_frame(select_tx_id(), current_id_type(),
                           s_last_sent_seq, s_last_sent_val,
                           (uint8_t)(g_can_test_stats.rec & 0xFFU),
                           s_current_dlc);

    g_can_test_stats.last_tx_id = outgoing.id;
    g_can_test_stats.last_tx_dlc = outgoing.dlc;

    ts_cycles = GetCycles();

    if (BSP_CAN_Transmit(&outgoing) == CAN_STATUS_OK)
    {
        rt_ring_store(s_last_sent_seq, ts_cycles);
        g_can_test_stats.tx_ok++;
        s_sequence++;
        if (s_stress_level != APP_STRESS_LEVEL_LEGACY)
        {
            g_can_test_stats.hl_tx_frames++;
        }
    }
    else
    {
        g_can_test_stats.tx_error++;
    }
}

/**
 * @brief 从接收到的帧中解析 Seq 和 Val（小端序），仅在前 4 字节有效时读取。
 */
static void parse_seq_val(const can_frame_t *frame, uint16_t *seq, uint16_t *val)
{
    *seq = 0U;
    *val = 0U;
    if (frame->dlc >= 2U)
    {
        *seq = (uint16_t)((uint16_t)frame->data[0] |
                          ((uint16_t)frame->data[1] << 8));
    }
    if (frame->dlc >= 4U)
    {
        *val = (uint16_t)((uint16_t)frame->data[2] |
                          ((uint16_t)frame->data[3] << 8));
    }
}

/**
 * @brief 比对应答帧与请求帧的载荷是否逐字节一致（DLC 扫描模式核心）。
 * @note data[4] 是对端上报的 REC，本身就是双向不同的字段，比对时跳过。
 * @return 1=完全一致，0=存在差异
 */
static uint8_t compare_payload(const can_frame_t *expect, const can_frame_t *actual)
{
    uint8_t i;

    if (expect->dlc != actual->dlc)
    {
        return 0U;
    }
    for (i = 0U; i < expect->dlc; ++i)
    {
        if (i == 4U)
        {
            continue;   /* data[4]=REC 是对端状态，跳过 */
        }
        if (expect->data[i] != actual->data[i])
        {
            return 0U;
        }
    }
    return 1U;
}

/**
 * @brief 每 100 ms 发送一帧本端独立心跳（A=0x110 / B=0x111，标准帧）。
 * @note 心跳与业务帧共用同一条 4-bit 滚动计数流；暂停开关只影响心跳本身。
 */
static void send_heartbeat_if_due(uint32_t now)
{
    can_frame_t frame;
    can_proto_payload_t payload;

    if (s_hb_pause != 0U)
    {
        return;
    }
    if ((now - s_last_hb_tx_tick) < APP_CAN_HB_PERIOD_MS)
    {
        return;
    }
    s_last_hb_tx_tick = now;

    payload.seq = s_hb_seq++;
    payload.val = 0U;
    payload.info = (uint8_t)(g_can_test_stats.rec & 0xFFU);
    payload.aux = 0x5AU;

    if (CAN_Proto_Encode(&s_proto, &frame,
                         APP_CAN_HB_TX_ID(g_can_test_stats.node_role), CAN_ID_STANDARD,
                         CAN_PROTO_MSG_HB, &payload, 0U) != CAN_STATUS_OK)
    {
        return;
    }
    if (BSP_CAN_Transmit(&frame) == CAN_STATUS_OK)
    {
        g_can_test_stats.hb_tx_ok++;
    }
}

/**
 * @brief 收到对端有效心跳：刷新时间戳，若此前处于超时则累计恢复次数。
 */
static void handle_peer_heartbeat(uint32_t now)
{
    g_can_test_stats.hb_rx_ok++;
    s_peer_hb_tick = now;

    if (g_can_test_stats.hb_timeout != 0U)
    {
        g_can_test_stats.hb_timeout = 0U;
        g_can_test_stats.hb_recover_count++;
    }
}

/**
 * @brief 按测试模式返回当前发送周期 (ms)。
 */
static uint32_t current_tx_period(void)
{
    switch (g_can_test_stats.test_mode)
    {
        case APP_TEST_MODE_DLC_SCAN:  return APP_CAN_TX_PERIOD_DLC_MS;
        case APP_TEST_MODE_STRESS:    return APP_CAN_TX_PERIOD_STRESS_MS;
        default:                      return APP_CAN_TX_PERIOD_MS;
    }
}

/**
 * @brief 按测试模式返回当前使用的 ID 格式。
 */
static can_id_type_t current_id_type(void)
{
    return (g_can_test_stats.test_mode == APP_TEST_MODE_EXT_FRAME)
               ? CAN_ID_EXTENDED
               : CAN_ID_STANDARD;
}

/**
 * @brief 按测试模式返回当前链路超时阈值 (ms)：3 × 发送周期，并设下限。
 * @note PingPong 200ms→600ms，DLC 300ms→900ms，Stress 10ms→100ms（下限）。
 */
static uint32_t current_link_timeout(void)
{
    uint32_t timeout = current_tx_period() * APP_CAN_TIMEOUT_PERIOD_FACTOR;

    return (timeout < APP_CAN_TIMEOUT_MIN_MS) ? APP_CAN_TIMEOUT_MIN_MS : timeout;
}

/**
 * @brief 链路状态迁移并做边沿计数（同一状态不重复累加）。
 * @note Link 只表达应用层活性：OK=3×周期内收到有效帧，LOST=超时。
 *       Bus-Off 不映射到 Link（ABOM 会导致 BOFF 快速进出循环），
 *       由独立的 bus_off / boff_count / boff_recover_us 观测。
 *       只有 A 进入 LOST 才累加 timeout_count；link_lost_count 对 A/B 都计数。
 */
static void link_set_state(app_link_state_t next)
{
    const app_link_state_t prev = g_can_test_stats.link_state;

    if (next == prev)
    {
        return;
    }

    if (next == APP_LINK_LOST)
    {
        g_can_test_stats.link_lost_count++;
        if (g_can_test_stats.node_role == APP_NODE_ROLE_A)
        {
            g_can_test_stats.timeout_count++;
        }
    }
    else if (next == APP_LINK_OK)
    {
        if (prev == APP_LINK_LOST)
        {
            g_can_test_stats.link_recover_count++;
        }
    }

    g_can_test_stats.link_state = next;
}

/**
 * @brief 把 BSP 队列/错误状态机统计同步到应用层显示结构体。
 * @note 队列计数在 BSP 中断内维护；这里只做 32 位自然对齐读取，无需关中断。
 */
static void sync_bsp_stats(void)
{
    const volatile bsp_can_stats_t *st = BSP_CAN_GetStats();

    g_can_test_stats.tx_dropped = st->tx_dropped;
    g_can_test_stats.tx_queue_peak = st->tx_queue_peak;

    g_can_test_stats.tec = st->tec;
    g_can_test_stats.rec = st->rec;
    g_can_test_stats.last_lec = st->last_lec;
    g_can_test_stats.error_warning = st->error_warning;
    g_can_test_stats.error_passive = st->error_passive;
    g_can_test_stats.bus_off = st->bus_off;
    g_can_test_stats.fifo0_overrun = st->fifo0_overrun;

    g_can_test_stats.fifo_overrun_count = st->fifo_overrun_count;
    g_can_test_stats.rx_dropped = st->rx_dropped + s_app_rx_dropped;
    g_can_test_stats.ew_count = st->ew_count;
    g_can_test_stats.ep_count = st->ep_count;
    g_can_test_stats.boff_count = st->boff_count;
    g_can_test_stats.boff_recover_us = st->boff_recover_us;

    /* E7：协议层 CRC/滚动计数错误与最近滚动值（can_proto 模块内累加）。 */
    g_can_test_stats.crc_err_count = s_proto.crc_err_count;
    g_can_test_stats.roll_err_count = s_proto.roll_err_count;
}

/**
 * @brief 16 位序号连续性检查：向前跳号计入 gap，向后/重复计入 dup。
 * @param rx_seq   收到的序号
 * @param expected 期望序号（调用后更新为 rx_seq+1）
 * @param valid    是否已建立基线（首帧只建基线，不计错）
 * @note 序号回绕用无符号减法判断方向；只有差值 <0x8000 才视为“向前跳号”。
 */
static void note_seq(uint16_t rx_seq, uint16_t *expected, uint8_t *valid)
{
    uint16_t diff;

    if (*valid == 0U)
    {
        *expected = (uint16_t)(rx_seq + 1U);
        *valid = 1U;
        return;
    }

    if (rx_seq == *expected)
    {
        *expected = (uint16_t)(rx_seq + 1U);
        return;
    }

    diff = (uint16_t)(rx_seq - *expected);
    if (diff < 0x8000U)
    {
        g_can_test_stats.seq_gap_count += diff;
        *expected = (uint16_t)(rx_seq + 1U);
    }
    else
    {
        g_can_test_stats.seq_dup_or_ooo_count++;
    }
}

/**
 * @brief E8 发送端驱动：空闲时构造 32 B 载荷并发起下一包 TP 传输。
 * @param now 本轮任务时间基准 (ms)。
 * @note 只在 CAN_TP 测试模式、节点 A 调用。达到 APP_TP_TARGET_TRANSFERS
 *       次成功后停止并发并记录总耗时；失败包不计数，由超时/ABORT 自动重试。
 */
static void tp_sender_drive(uint32_t now)
{
    uint8_t payload[APP_TP_TEST_PAYLOAD];
    uint8_t i;
    uint8_t inject;

    if (g_can_tp_stats.run_done != 0U)
    {
        return;
    }
    if (CAN_TP_IsIdle(&s_tp) == 0U)
    {
        return;
    }

    if (g_can_tp_stats.tx_ok >= APP_TP_TARGET_TRANSFERS)
    {
        if (s_tp_t0_ms != 0U)
        {
            g_can_tp_stats.elapsed_ms = now - s_tp_t0_ms;
        }
        g_can_tp_stats.run_done = 1U;
        return;
    }

    if (s_tp_t0_ms == 0U)
    {
        s_tp_t0_ms = now;
    }

    /* 32 B 确定性载荷：前 2 B 为传输序号，其余为可复现图案。 */
    payload[0] = (uint8_t)(s_tp_seq & 0xFFU);
    payload[1] = (uint8_t)((s_tp_seq >> 8) & 0xFFU);
    for (i = 2U; i < APP_TP_TEST_PAYLOAD; ++i)
    {
        payload[i] = (uint8_t)((uint8_t)(i * 7U) ^
                               (uint8_t)(s_tp_seq & 0xFFU) ^ 0xA5U);
    }
    s_tp_seq++;

    /* 一次性故障注入：优先 TpDropCF，其次 TpCorrupt，每次只消费一个。 */
    inject = g_can_tp_stats.inject;
    if ((inject & 0x01U) != 0U)
    {
        g_can_tp_stats.inject = (uint8_t)(inject & (uint8_t)~0x01U);
        s_tp.inject_drop_sn = 2U;
    }
    else if ((inject & 0x02U) != 0U)
    {
        g_can_tp_stats.inject = (uint8_t)(inject & (uint8_t)~0x02U);
        s_tp.inject_corrupt_sn = 2U;
    }
    else
    {
        /* 无注入 */
    }

    if (CAN_TP_Send(&s_tp, payload, APP_TP_TEST_PAYLOAD, now) != CAN_STATUS_OK)
    {
        /* BSP 发送队列忙：下一轮重试，注入标志保留在 ctx 中。 */
        return;
    }
}

/**
 * @brief E8 CAN_TP 测试模式的收发任务：排空 RX、驱动 TP 状态机、判链路。
 * @param now 本轮任务时间基准 (ms)。
 * @note 心跳仍由 App_CAN_Test_Task() 统一发送；这里只处理对端心跳与 TP 帧。
 *       TP 帧到达即视为对端应用层活跃，刷新 Link；TP 超时由 CAN_TP_Task 处理。
 */
static void tp_node_task(uint32_t now)
{
    can_frame_t received;
    const uint32_t hb_id = APP_CAN_HB_PEER_ID(g_can_test_stats.node_role);
    const uint32_t tp_id = CAN_TP_PEER_ID(g_can_test_stats.node_role);

    while (BSP_CAN_Receive(&received, NULL) == CAN_STATUS_OK)
    {
        if (received.id == hb_id)
        {
            can_proto_payload_t payload;
            uint8_t msg_type = 0U;

            if (CAN_Proto_Decode(&s_proto, &received, &payload, &msg_type) != CAN_PROTO_OK)
            {
                s_app_rx_dropped++;
                continue;
            }
            if (msg_type == CAN_PROTO_MSG_HB)
            {
                handle_peer_heartbeat(now);
            }
            continue;
        }

        if (received.id == tp_id)
        {
            CAN_TP_OnFrame(&s_tp, &received, now);
            s_last_valid_rx_tick = now;
            link_set_state(APP_LINK_OK);
            continue;
        }

        s_app_rx_dropped++;
    }

    /* 先排空 RX 再判超时：避免主循环短暂阻塞把已在队列里的 CTS/ACK 误判超时。 */
    CAN_TP_Task(&s_tp, now);

    if (g_can_test_stats.node_role == APP_NODE_ROLE_A)
    {
        tp_sender_drive(now);
    }

    if ((now - s_last_valid_rx_tick) >= current_link_timeout())
    {
        link_set_state(APP_LINK_LOST);
    }
}

/**
 * @brief 节点 A 任务：按模式发送 + 排空软件 RX 队列 + 独立 RX 时间戳链路判定。
 * @param now 本轮任务的时间基准 (ms)，由 App_CAN_Test_Task() 统一采样。
 */
static void node_a_task(uint32_t now)
{
    can_frame_t received;
    uint32_t rx_ts;

    /* E8：CAN_TP 测试模式走独立的多帧收发任务，不复用单帧业务路径。 */
    if (g_can_test_stats.test_mode == APP_TEST_MODE_CAN_TP)
    {
        tp_node_task(now);
        return;
    }

    /* 0. Tx Burst 超时收尾：未在窗口内收齐匹配 ACK 即判失败。 */
    if ((s_burst_active != 0U) &&
        ((now - s_burst_start_ms) >= APP_CAN_BURST_TIMEOUT_MS))
    {
        s_burst_active = 0U;
    }

    /* 1. DLC 扫描模式：每 APP_CAN_DLC_STEP_MS 切换一次目标 DLC（0..8 循环） */
    if (g_can_test_stats.test_mode == APP_TEST_MODE_DLC_SCAN)
    {
        if ((now - s_dlc_step_tick) >= APP_CAN_DLC_STEP_MS)
        {
            s_dlc_step_tick = now;
            s_current_dlc = (uint8_t)((s_current_dlc + 1U) % (CAN_MAX_DLC + 1U));
            g_can_test_stats.current_dlc = s_current_dlc;
        }
    }
    else
    {
        /* 其它模式：固定满载荷 8 字节 */
        s_current_dlc = CAN_MAX_DLC;
        g_can_test_stats.current_dlc = CAN_MAX_DLC;
    }

    /* 2. 发送节拍：
     *    - STRESS + 档位 1/2：按“每节点帧率 × 经过毫秒”积分补发（高负载压测）；
     *    - 其余情况：沿用历史周期（PingPong 200ms / DLC 300ms / Legacy Stress 10ms）。
     *    Tx Burst 进行中暂停周期帧，避免序号/队列互相干扰。 */
    if (s_burst_active == 0U)
    {
        uint32_t due = 0U;
        uint8_t i;

        if ((s_stress_level != APP_STRESS_LEVEL_LEGACY) &&
            (g_can_test_stats.test_mode == APP_TEST_MODE_STRESS))
        {
            const uint32_t pps = (s_stress_level == APP_STRESS_LEVEL_30PCT)
                                     ? APP_HL_PPS_30PCT : APP_HL_PPS_50PCT;
            uint32_t dt = now - s_hl_last_ms;

            s_hl_last_ms = now;
            if (dt > 50U)
            {
                dt = 50U;   /* 长阻塞（OLED 刷新等）后最多补发 50 ms，防灌爆 */
            }
            s_hl_acc += pps * dt;
            due = s_hl_acc / 1000U;
            s_hl_acc -= due * 1000U;
            if (due > APP_HL_MAX_BURST_PER_RUN)
            {
                due = APP_HL_MAX_BURST_PER_RUN;
            }
            g_can_test_stats.hl_active = 1U;
        }
        else if ((now - s_last_tx_tick) >= current_tx_period())
        {
            s_last_tx_tick = now;
            due = 1U;
            g_can_test_stats.hl_active = 0U;
        }
        else
        {
            /* 未到发送时刻 */
        }

        for (i = 0U; i < (uint8_t)due; ++i)
        {
            send_business_frame();
        }
    }

    /* 3. 每轮排空软件接收队列；RX0 中断已提前把 FIFO0 搬入并打时间戳。
     *    分流顺序：对端心跳（独立 ID）→ 业务帧（协议帧先过 CRC-8）→ 旧 DLC 扫描帧。 */
    while (BSP_CAN_Receive(&received, &rx_ts) == CAN_STATUS_OK)
    {
        const uint32_t expect_id = select_rx_id();
        const uint32_t expect_hb_id =
            APP_CAN_HB_PEER_ID(g_can_test_stats.node_role);
        can_proto_payload_t payload;
        uint8_t  msg_type = 0U;
        uint16_t rx_seq;
        uint16_t rx_val;
        uint16_t exp_seq;
        uint16_t exp_val;
        uint8_t  exp_dlc;
        uint8_t  burst_ok = 1U;
        uint8_t  match;
        uint8_t  rtt_have = 0U;
        uint32_t rtt_cycles = 0U;
        can_frame_t expected;

        /* 3.1 对端心跳：坏帧只累计错误，绝不刷新心跳/链路时间戳。 */
        if (received.id == expect_hb_id)
        {
            if (CAN_Proto_Decode(&s_proto, &received, &payload, &msg_type) != CAN_PROTO_OK)
            {
                s_app_rx_dropped++;
                continue;
            }
            if (msg_type == CAN_PROTO_MSG_HB)
            {
                handle_peer_heartbeat(now);
            }
            continue;
        }

        /* 3.2 只处理对端业务帧（硬件滤波器已限制 ID，这里兜底丢弃）。 */
        if ((received.id != expect_id) ||
            (received.frame_type != CAN_FRAME_DATA))
        {
            s_app_rx_dropped++;
            continue;
        }

        if (g_can_test_stats.test_mode == APP_TEST_MODE_DLC_SCAN)
        {
            /* DLC 扫描保留旧帧格式（DLC 0..8、无 CRC），维持原测试语义。 */
            parse_seq_val(&received, &rx_seq, &rx_val);
        }
        else
        {
            /* 3.3 协议帧：CRC 失败/类型不符直接丢弃，不进入任何有效统计。 */
            if (CAN_Proto_Decode(&s_proto, &received, &payload, &msg_type) != CAN_PROTO_OK)
            {
                s_app_rx_dropped++;
                continue;
            }
            if (msg_type != CAN_PROTO_MSG_DATA)
            {
                s_app_rx_dropped++;
                continue;
            }
            rx_seq = payload.seq;
            rx_val = payload.val;
        }

        g_can_test_stats.rx_ok++;
        g_can_test_stats.last_rx_id = received.id;
        g_can_test_stats.last_rx_dlc = received.dlc;
        g_can_test_stats.last_seq = rx_seq;
        g_can_test_stats.last_val = rx_val;

        if (g_can_test_stats.test_mode == APP_TEST_MODE_DLC_SCAN)
        {
            if (received.dlc >= 5U)
            {
                g_can_test_stats.peer_rec = received.data[4];
            }
        }
        else
        {
            g_can_test_stats.peer_rec = payload.info;
        }

        /* E6：先做连续序号检查，再判断载荷是否匹配。 */
        note_seq(rx_seq, &s_ack_expected_seq, &s_ack_seq_valid);

        if (s_burst_active != 0U)
        {
            uint16_t offset = (uint16_t)(rx_seq - s_burst_base_seq);

            burst_ok = (offset < s_burst_enqueued) ? 1U : 0U;
            exp_seq = rx_seq;
            exp_val = (uint16_t)(rx_seq * 0x1F8BU);
            exp_dlc = CAN_MAX_DLC;
        }
        else if ((s_stress_level != APP_STRESS_LEVEL_LEGACY) &&
                 (g_can_test_stats.test_mode == APP_TEST_MODE_STRESS))
        {
            /* 高负载流水线：A 同时有多个请求在途，按 Seq 回查时间戳环，
             * 只要该 Seq 仍是未消费的待匹配样本即可判为有效 ACK。 */
            exp_seq = rx_seq;
            exp_val = (uint16_t)(rx_seq * 0x1F8BU);
            exp_dlc = CAN_MAX_DLC;
        }
        else
        {
            exp_seq = s_last_sent_seq;
            exp_val = s_last_sent_val;
            exp_dlc = s_current_dlc;
        }

        /* 非 Burst 路径统一按 Seq 取回入队时间戳；取不到则本帧不算有效 ACK
         * （回包迟到/重复/被覆盖），避免把陈旧帧当成当前 RTT 样本。 */
        if (s_burst_active == 0U)
        {
            rtt_have = rt_ring_take(rx_seq, &rtt_cycles);
        }

        if (g_can_test_stats.test_mode == APP_TEST_MODE_DLC_SCAN)
        {
            /* 旧路径：逐字节比对（data[4] 为对端 REC，跳过）。 */
            expected = build_frame(select_tx_id(), current_id_type(),
                                   exp_seq, exp_val,
                                   (uint8_t)(g_can_test_stats.rec & 0xFFU),
                                   exp_dlc);
            match = ((burst_ok != 0U) && (rx_seq == exp_seq) &&
                     (rx_val == exp_val) &&
                     (compare_payload(&expected, &received) != 0U)) ? 1U : 0U;
        }
        else
        {
            /* 协议路径：比对应用字段（info=对端 REC，不参与比对）。 */
            match = ((burst_ok != 0U) && (rtt_have != 0U) &&
                     (rx_seq == exp_seq) && (rx_val == exp_val) &&
                     (payload.aux == APP_CAN_DATA_AUX)) ? 1U : 0U;
        }

        if ((rtt_have == 0U) && (s_burst_active == 0U) &&
            ((s_stress_level != APP_STRESS_LEVEL_LEGACY) &&
             (g_can_test_stats.test_mode == APP_TEST_MODE_STRESS)))
        {
            /* 仅高负载档位统计：流水线下找不到时间戳的回包（覆盖/迟到）。 */
            g_can_test_stats.rtt_pending_miss++;
        }

        if (match != 0U)
        {
            /* 匹配 ACK：节点 A 唯一刷新链路活性时间的条件（E2） */
            s_last_valid_rx_tick = now;
            link_set_state(APP_LINK_OK);
            g_can_test_stats.ack_count++;
            g_can_test_stats.rx_match++;

            if (s_burst_active != 0U)
            {
                s_burst_acked++;
                if (s_burst_acked >= s_burst_enqueued)
                {
                    s_burst_active = 0U;
                }
            }
            else if (rtt_have != 0U)
            {
                uint32_t rtt_us = CyclesToUs(rx_ts - rtt_cycles);

                g_can_test_stats.rtt_us_last = rtt_us;
                if (rtt_us < g_can_test_stats.rtt_us_min)
                {
                    g_can_test_stats.rtt_us_min = rtt_us;
                }
                if (rtt_us > g_can_test_stats.rtt_us_max)
                {
                    g_can_test_stats.rtt_us_max = rtt_us;
                }
                rtt_hist_add(rtt_us);
            }
            else
            {
                /* Burst 帧不做 RTT 统计 */
            }

            if ((g_can_test_stats.test_mode == APP_TEST_MODE_DLC_SCAN) &&
                (s_burst_active == 0U))
            {
                g_can_test_stats.dlc_match++;
            }
            led_toggle();
        }
        else
        {
            /* 序列号/值/载荷不匹配：不算有效 ACK，不刷新链路活性 */
            g_can_test_stats.rx_mismatch++;
            if (g_can_test_stats.test_mode == APP_TEST_MODE_DLC_SCAN)
            {
                g_can_test_stats.payload_mismatch++;
            }
        }
    }

    /* 4. 链路超时：只由 last_valid_rx_tick 判定，阈值 3×周期（E2）。
     *    Bus-Off 期间同样按接收新鲜度判 LOST，Bus-Off 本身由 BOFF 计数单独观测。 */
    if ((now - s_last_valid_rx_tick) >= current_link_timeout())
    {
        link_set_state(APP_LINK_LOST);
    }
}

/**
 * @brief 节点 B 任务：排空软件 RX 队列接收请求 + 立刻回传应答 + 独立 RX 超时判定。
 * @param now 本轮任务的时间基准 (ms)，由 App_CAN_Test_Task() 统一采样。
 * @note 开启 reply_suppress 后：仍然接收有效请求并刷新链路活性，
 *       但不发送应用层应答（硬件 ACK 由控制器自动完成），用于 E2 复现
 *       “物理在线但应用失联”。
 */
static void node_b_task(uint32_t now)
{
    can_frame_t received;

    /* E8：CAN_TP 测试模式走独立的多帧重组任务。 */
    if (g_can_test_stats.test_mode == APP_TEST_MODE_CAN_TP)
    {
        tp_node_task(now);
        return;
    }

    /* 1. 每轮排空软件接收队列；RX0 中断负责硬件 FIFO0 -> 软件队列。 */
    while (BSP_CAN_Receive(&received, NULL) == CAN_STATUS_OK)
    {
        can_frame_t reply;
        const uint32_t expect_id = select_rx_id();
        const uint32_t expect_hb_id =
            APP_CAN_HB_PEER_ID(g_can_test_stats.node_role);
        can_proto_payload_t payload;
        uint8_t  msg_type = 0U;
        uint16_t rx_seq;
        uint16_t rx_val;

        /* 1.1 对端心跳：CRC 通过才刷新心跳活性。 */
        if (received.id == expect_hb_id)
        {
            if (CAN_Proto_Decode(&s_proto, &received, &payload, &msg_type) != CAN_PROTO_OK)
            {
                s_app_rx_dropped++;
                continue;
            }
            if (msg_type == CAN_PROTO_MSG_HB)
            {
                handle_peer_heartbeat(now);
            }
            continue;
        }

        /* 1.2 非本节点期望的请求（ID/帧类型不符）：应用层丢弃 */
        if ((received.id != expect_id) ||
            (received.frame_type != CAN_FRAME_DATA))
        {
            s_app_rx_dropped++;
            continue;
        }

        if (g_can_test_stats.test_mode == APP_TEST_MODE_DLC_SCAN)
        {
            /* DLC 扫描保留旧帧格式（DLC 0..8、无 CRC）。 */
            parse_seq_val(&received, &rx_seq, &rx_val);
        }
        else
        {
            /* 1.3 协议帧：CRC 失败/类型不符直接丢弃，不刷新链路活性。 */
            if (CAN_Proto_Decode(&s_proto, &received, &payload, &msg_type) != CAN_PROTO_OK)
            {
                s_app_rx_dropped++;
                continue;
            }
            if (msg_type != CAN_PROTO_MSG_DATA)
            {
                s_app_rx_dropped++;
                continue;
            }
            rx_seq = payload.seq;
            rx_val = payload.val;
        }

        /* 有效请求：节点 B 唯一刷新链路活性时间的条件（E2） */
        g_can_test_stats.rx_ok++;
        g_can_test_stats.last_rx_id = received.id;
        g_can_test_stats.last_rx_dlc = received.dlc;
        g_can_test_stats.rx_valid++;
        g_can_test_stats.current_dlc = received.dlc;
        g_can_test_stats.last_seq = rx_seq;
        g_can_test_stats.last_val = rx_val;
        s_last_valid_rx_tick = now;
        link_set_state(APP_LINK_OK);
        note_seq(rx_seq, &s_req_expected_seq, &s_req_seq_valid);

        if (s_reply_suppressed != 0U)
        {
            /* 测试开关：抑制应用层回复，只保留控制器的硬件 ACK */
            g_can_test_stats.reply_suppressed_count++;
            continue;
        }

        if (g_can_test_stats.test_mode == APP_TEST_MODE_DLC_SCAN)
        {
            /* 2. 旧格式原样回显：仅替换 ID 与 data[4]。 */
            can_id_type_t id_type = received.id_type;
            uint32_t reply_id = (id_type == CAN_ID_EXTENDED)
                                    ? APP_CAN_EXT_ID_B_TX
                                    : APP_CAN_ID_B_TX;

            reply = received;               /* 复制原帧（含 data[] 与 DLC） */
            reply.id = reply_id;
            reply.id_type = id_type;
            reply.frame_type = CAN_FRAME_DATA;
            if (reply.dlc >= 5U)
            {
                reply.data[4] = (uint8_t)(g_can_test_stats.rec & 0xFFU);
            }
        }
        else
        {
            /* 协议帧回显：保留 Seq/Val/Aux，info 换成本端 REC，用本端滚动计数重新组帧。 */
            can_proto_payload_t rp;
            uint8_t inject = data_inject_due();

            rp.seq = payload.seq;
            rp.val = payload.val;
            rp.info = (uint8_t)(g_can_test_stats.rec & 0xFFU);
            rp.aux = payload.aux;
            (void)CAN_Proto_Encode(&s_proto, &reply, select_tx_id(), current_id_type(),
                                   CAN_PROTO_MSG_DATA, &rp, inject);
            if (inject != 0U)
            {
                g_can_test_stats.inject_count++;
            }
        }

        g_can_test_stats.last_tx_id = reply.id;
        g_can_test_stats.last_tx_dlc = reply.dlc;

        if (BSP_CAN_Transmit(&reply) == CAN_STATUS_OK)
        {
            g_can_test_stats.tx_ok++;
            led_toggle();
        }
        else
        {
            g_can_test_stats.tx_error++;
        }
    }

    /* 3. 链路超时：超过 3×周期未收到有效请求（E2） */
    if ((now - s_last_valid_rx_tick) >= current_link_timeout())
    {
        link_set_state(APP_LINK_LOST);   /* 节点 B 显示 [WAIT] */
    }
}

/** @brief 初始化内部状态（不涉及 CAN 控制器） */
static void reset_app_state(app_can_test_mode_t mode)
{
    const uint32_t now = GetTick_ms();
    const app_can_test_state_t state = g_can_test_stats.state;
    const app_node_role_t role = g_can_test_stats.node_role;
    const int32_t init_status = g_can_test_stats.init_status;

    /* 一次性清空应用层统计，避免逐字段赋值产生大量代码。 */
    memset((void *)&g_can_test_stats, 0, sizeof(g_can_test_stats));
    g_can_test_stats.state = state;
    g_can_test_stats.node_role = role;
    g_can_test_stats.init_status = init_status;
    g_can_test_stats.test_mode = mode;
    g_can_test_stats.reply_suppress = s_reply_suppressed;
    g_can_test_stats.current_dlc = CAN_MAX_DLC;
    g_can_test_stats.link_state = APP_LINK_OK;   /* 首个 3×周期内无帧才转 LOST */
    g_can_test_stats.rtt_us_min = 0xFFFFFFFFU;   /* 尚无 RTT 样本 */
    g_can_test_stats.stress_level = s_stress_level;
    g_can_test_stats.can_bitrate = BSP_CAN_GetBitrate();
    g_can_test_stats.rst_iwdg =
        ((g_sys_reset_cause & SYS_RESET_CAUSE_IWDG) != 0U) ? 1U : 0U;
    g_can_test_stats.clk_degraded = g_sys_clock_degraded;

    memset((void *)g_rtt_hist, 0, sizeof(g_rtt_hist));

    /* 序号保持单调递增：运行中切换模式/档位/波特率时若把 s_sequence 归零，
     * 切换瞬间仍在途的旧应答会把接收端的“期望序号”基准推到旧值，
     * 随后新帧会被长期误判为重复（SeqDup）。保留计数只影响连续性，
     * 不影响任何测试语义。 */
    s_last_sent_seq = 0U;
    s_last_sent_val = 0U;
    s_rt_valid = 0U;
    s_hl_acc = 0U;
    s_hl_last_ms = now;
    s_last_tx_tick = now - current_tx_period();  /* 立即触发首次发送 */
    s_last_valid_rx_tick = now;   /* 从当前时刻起算，避免上电即误报 LOST */
    s_current_dlc = CAN_MAX_DLC;
    s_dlc_step_tick = now;

    s_ack_expected_seq = 0U;
    s_ack_seq_valid = 0U;
    s_req_expected_seq = 0U;
    s_req_seq_valid = 0U;

    s_burst_active = 0U;
    s_burst_base_seq = 0U;
    s_burst_enqueued = 0U;
    s_burst_acked = 0U;

    s_app_rx_dropped = 0U;

    /* E7：复位协议上下文与双节点心跳状态；测试开关保持（与 reply_suppress 一致）。 */
    memset(&s_proto, 0, sizeof(s_proto));
    s_peer_hb_tick = now;          /* 从当前时刻起算，避免切换后立即误报超时 */
    s_last_hb_tx_tick = now - APP_CAN_HB_PERIOD_MS;  /* 立即补发首帧心跳 */
    g_can_test_stats.hb_pause = s_hb_pause;
    g_can_test_stats.inject_enable = s_inject_fault;

    /* E8：复位 TP 上下文、计数器与 1000 次测试运行状态。 */
    CAN_TP_Init(&s_tp, CAN_TP_TX_ID(role), CAN_TP_PEER_ID(role));
    CAN_TP_ResetStats();
    s_tp_t0_ms = 0U;
    s_tp_seq = 0U;

    /* 同步清空 BSP 队列/统计；CAN 未就绪时只清软件侧。 */
    BSP_CAN_ResetStats();
}

/** @brief 初始化 CAN 双节点回传测试 */
void App_CAN_Test_Init(void)
{
    can_status_t result;

    /* 清零统计结构体（volatile 需强制转换去掉限定符） */
    memset((void *)&g_can_test_stats, 0, sizeof(g_can_test_stats));

    /* 1. 硬件初始化：LED + 节点识别脚 */
    init_led();
    g_can_test_stats.node_role = detect_node_role();

    /* 2. 状态机进入初始化 */
    g_can_test_stats.state = APP_CAN_TEST_STATE_INITIALIZING;

    /* 3. 初始化 CAN（NORMAL 模式，真实总线通信） */
    s_bsp_mode = BSP_CAN_DEFAULT_MODE;
    reset_app_state(APP_TEST_MODE_PINGPONG);

    result = BSP_CAN_InitWithMode(s_bsp_mode);
    g_can_test_stats.init_status = (int32_t)result;

    if (result == CAN_STATUS_OK)
    {
        /* 4. 按节点角色配置硬件滤波器 */
        configure_filter();
        g_can_test_stats.can_bitrate = BSP_CAN_GetBitrate();
        g_can_test_stats.state = APP_CAN_TEST_STATE_RUNNING;
    }
    else
    {
        g_can_test_stats.state = APP_CAN_TEST_STATE_ERROR;
    }
}

/** @brief 运行时切换 CAN 工作模式（菜单 ENUM 回调用） */
void App_CAN_Test_ChangeMode(bsp_can_mode_t mode)
{
    can_status_t result;

    memset((void *)&g_can_test_stats, 0, sizeof(g_can_test_stats));
    g_can_test_stats.state = APP_CAN_TEST_STATE_INITIALIZING;
    g_can_test_stats.node_role = detect_node_role();   /* 保持角色不变 */

    s_bsp_mode = mode;
    reset_app_state(APP_TEST_MODE_PINGPONG);

    result = BSP_CAN_InitWithBitrate(mode, BSP_CAN_GetBitrate());
    g_can_test_stats.init_status = (int32_t)result;

    if (result == CAN_STATUS_OK)
    {
        configure_filter();
        g_can_test_stats.can_bitrate = BSP_CAN_GetBitrate();
        g_can_test_stats.state = APP_CAN_TEST_STATE_RUNNING;
    }
    else
    {
        g_can_test_stats.state = APP_CAN_TEST_STATE_ERROR;
    }
}

/** @brief 运行时切换测试场景（菜单 ENUM 回调用） */
void App_CAN_Test_ChangeTestMode(app_can_test_mode_t mode)
{
    if (mode > APP_TEST_MODE_CAN_TP)
    {
        return;
    }

    if (g_can_test_stats.state != APP_CAN_TEST_STATE_RUNNING)
    {
        return;   /* CAN 控制器未就绪，不能切 */
    }

    reset_app_state(mode);
    configure_filter();   /* 扩展帧模式需要重配滤波器 */
}

/** @brief 运行时设置节点 B 的“只 ACK 不回复”测试开关（E2） */
void App_CAN_Test_SetReplySuppress(uint8_t enable)
{
    s_reply_suppressed = (enable != 0U) ? 1U : 0U;
    g_can_test_stats.reply_suppress = s_reply_suppressed;
}

/** @brief 设置单 bit 错误注入开关（E7）：每 N 个业务协议帧注入 1 帧。 */
void App_CAN_Test_SetInjectFault(uint8_t enable)
{
    s_inject_fault = (enable != 0U) ? 1U : 0U;
    s_inj_div = 0U;
    g_can_test_stats.inject_enable = s_inject_fault;
}

/** @brief 设置“暂停本端心跳发送”开关（E7）：只停心跳，业务帧照常发送。 */
void App_CAN_Test_SetHeartbeatPause(uint8_t enable)
{
    s_hb_pause = (enable != 0U) ? 1U : 0U;
    g_can_test_stats.hb_pause = s_hb_pause;
    if (s_hb_pause == 0U)
    {
        /* 恢复后下一轮任务立即补发一帧心跳，缩短对端恢复时间。 */
        s_last_hb_tx_tick = GetTick_ms() - APP_CAN_HB_PERIOD_MS;
    }
}

/** @brief 设置 STRESS 高负载档位（0=Legacy，1=~30%，2=~50%）。 */
void App_CAN_Test_SetStressLevel(uint8_t level)
{
    if (level > APP_STRESS_LEVEL_50PCT)
    {
        return;
    }

    s_stress_level = level;
    g_can_test_stats.stress_level = level;
    g_can_test_stats.hl_tx_frames = 0U;
    g_can_test_stats.rtt_pending_miss = 0U;
    s_hl_acc = 0U;
    s_hl_last_ms = GetTick_ms();

    /* 每种档位单独统计 RTT 分布，避免与上一档混样。 */
    memset((void *)g_rtt_hist, 0, sizeof(g_rtt_hist));
    g_can_test_stats.rtt_samples = 0U;
    g_can_test_stats.rtt_us_min = 0xFFFFFFFFU;
    g_can_test_stats.rtt_us_max = 0U;
}

/**
 * @brief 复用 BSP_CAN_InitWithBitrate() 做安全重初始化并重建 3-Bank 过滤。
 * @note 重初始化会复位 CAN 控制器，TEC/REC 与队列随之清零；
 *       随后按原测试场景重建应用状态，无需 MCU 复位即可恢复收发。
 */
static can_status_t apply_can_bitrate(uint32_t bitrate_hz)
{
    can_status_t result;
    app_can_test_mode_t mode;

    if (g_can_test_stats.state != APP_CAN_TEST_STATE_RUNNING)
    {
        return CAN_STATUS_ERROR_STATE;
    }
    if ((bitrate_hz != 250000U) && (bitrate_hz != 500000U))
    {
        return CAN_STATUS_ERROR_PARAM;
    }
    if (bitrate_hz == BSP_CAN_GetBitrate())
    {
        g_can_test_stats.can_bitrate = bitrate_hz;
        return CAN_STATUS_OK;
    }

    mode = g_can_test_stats.test_mode;

    result = BSP_CAN_InitWithBitrate(s_bsp_mode, bitrate_hz);
    if (result != CAN_STATUS_OK)
    {
        g_can_test_stats.state = APP_CAN_TEST_STATE_ERROR;
        g_can_test_stats.init_status = (int32_t)result;
        return result;
    }

    /* BSP 已完成 DeInit + 新 BTR 初始化；恢复场景/滤波器/统计基线。 */
    reset_app_state(mode);
    configure_filter();
    g_can_test_stats.state = APP_CAN_TEST_STATE_RUNNING;
    g_can_test_stats.init_status = (int32_t)CAN_STATUS_OK;
    g_can_test_stats.can_bitrate = BSP_CAN_GetBitrate();
    return CAN_STATUS_OK;
}

/** @brief 运行时切换 CAN 波特率（250k / 500k），用于 E9 失配注入与自恢复。 */
can_status_t App_CAN_Test_SetBitrate(uint32_t bitrate_hz)
{
    return apply_can_bitrate(bitrate_hz);
}

/** @brief 消费 tools/hw 写入的 RAM 注入请求（模式/档位/波特率）。 */
static void service_ram_requests(void)
{
    uint8_t req;

    req = g_can_mode_req;
    if (req != 0U)
    {
        g_can_mode_req = 0U;
        App_CAN_Test_ChangeTestMode((app_can_test_mode_t)(req - 1U));
    }

    req = g_can_stress_level_req;
    if (req != 0U)
    {
        g_can_stress_level_req = 0U;
        App_CAN_Test_SetStressLevel((req == 3U) ? APP_STRESS_LEVEL_LEGACY : req);
    }

    req = g_can_bitrate_req;
    if (req != 0U)
    {
        g_can_bitrate_req = 0U;
        (void)apply_can_bitrate((req == 1U) ? 250000U : 500000U);
    }
}

/** @brief 临时屏蔽本节点 RX0 中断，用于稳定复现 FIFO0 溢出（E4） */
void App_CAN_Test_StallRx(uint32_t stall_ms)
{
    BSP_CAN_StallRx(stall_ms);
}

/** @brief 节点 A 背靠背入队 24 帧，验证发送队列削峰与序号连续性 */
void App_CAN_Test_StartTxBurst(void)
{
    uint32_t now;
    uint8_t i;

    if ((g_can_test_stats.state != APP_CAN_TEST_STATE_RUNNING) ||
        (g_can_test_stats.node_role != APP_NODE_ROLE_A) ||
        (s_burst_active != 0U))
    {
        return;   /* 只在主动节点 A 上触发，且不允许重入 */
    }

    now = GetTick_ms();
    s_burst_active = 1U;
    s_burst_base_seq = s_sequence;
    s_burst_enqueued = 0U;
    s_burst_acked = 0U;
    s_burst_start_ms = now;
    s_last_tx_tick = now;   /* 突发结束后再恢复周期发送 */
    s_rt_valid = 0U;        /* 突发帧不参与 RTT 匹配，清掉在途槽避免误配 */

    for (i = 0U; i < APP_CAN_BURST_FRAMES; ++i)
    {
        can_frame_t frame;
        uint16_t seq = s_sequence;
        uint16_t val = (uint16_t)(seq * 0x1F8BU);

        frame = build_frame(select_tx_id(), current_id_type(),
                            seq, val,
                            (uint8_t)(g_can_test_stats.rec & 0xFFU),
                            CAN_MAX_DLC);

        g_can_test_stats.last_tx_id = frame.id;
        g_can_test_stats.last_tx_dlc = frame.dlc;

        if (BSP_CAN_Transmit(&frame) == CAN_STATUS_OK)
        {
            g_can_test_stats.tx_ok++;
            s_burst_enqueued++;
            s_sequence++;
        }
        else
        {
            g_can_test_stats.tx_error++;
        }
    }

    if (s_burst_enqueued == 0U)
    {
        s_burst_active = 0U;
    }

}

/** @brief 一次性触发 TpDropCF：下一包丢 1 个中间 CF 并停止续发（E8）。 */
void App_CAN_Test_TriggerTpDropCF(void)
{
    if ((g_can_test_stats.node_role != APP_NODE_ROLE_A) ||
        (g_can_test_stats.test_mode != APP_TEST_MODE_CAN_TP))
    {
        return;
    }
    g_can_tp_stats.inject |= 0x01U;
}

/** @brief 一次性触发 TpCorrupt：下一包某 CF 载荷翻 1 bit（E8）。 */
void App_CAN_Test_TriggerTpCorrupt(void)
{
    if ((g_can_test_stats.node_role != APP_NODE_ROLE_A) ||
        (g_can_test_stats.test_mode != APP_TEST_MODE_CAN_TP))
    {
        return;
    }
    g_can_tp_stats.inject |= 0x02U;
}

/** @brief 主循环轮询入口 */
void App_CAN_Test_Task(void)
{
    uint32_t now;

    if (g_can_test_stats.state != APP_CAN_TEST_STATE_RUNNING)
    {
        return;
    }

    /* 0. 先消费 RAM 注入请求（模式/档位/波特率切换）；切换失败时状态转 ERROR，
     *    本函数立即返回，不再当可收发使用。 */
    service_ram_requests();
    if (g_can_test_stats.state != APP_CAN_TEST_STATE_RUNNING)
    {
        return;
    }

    /* 0.1 板级服务：Rx Stall 到期恢复 + 错误状态轮询/边沿捕获。 */
    BSP_CAN_Task();

    now = GetTick_ms();
    sync_bsp_stats();

    /* 1. E7 独立心跳：A/B 各自每 100 ms 发送，先于业务任务，避免被长任务拖后。 */
    send_heartbeat_if_due(now);

    /* 2. 按角色执行收发任务（内部排空软件接收队列）。 */
    if (g_can_test_stats.node_role == APP_NODE_ROLE_A)
    {
        node_a_task(now);
    }
    else
    {
        node_b_task(now);
    }

    /* 3. E7 对端心跳超时检测：300 ms 无有效心跳即置位并做边沿计数。 */
    if ((now - s_peer_hb_tick) >= APP_CAN_HB_TIMEOUT_MS)
    {
        if (g_can_test_stats.hb_timeout == 0U)
        {
            g_can_test_stats.hb_timeout = 1U;
            g_can_test_stats.hb_timeout_count++;
        }
    }

    /* 4. 任务内新增的 ACK/TX/心跳计数及时同步到 OLED。 */
    sync_bsp_stats();
}
