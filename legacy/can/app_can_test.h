/**
 * @file app_can_test.h
 * @brief CAN 双节点乒乓回传测试应用接口（OLED 菜单适配版）
 * @details 基于同一份代码，通过 PB7 电平自动区分节点 A/B：
 *          - 节点 A（PB7=GND）：每 200ms 发送 ID=0x101，等待对端回传 ID=0x102
 *          - 节点 B（PB7=悬空/上拉）：收到 ID=0x101 后立刻回传 ID=0x102
 *          硬件滤波器按节点角色分别只允许对应 ID 通过，减少总线噪声干扰。
 *          所有统计写入 g_can_test_stats，供 OLED Monitor 菜单实时查看。
 */
#ifndef __APP_CAN_TEST_H__
#define __APP_CAN_TEST_H__

#include "can_frame.h"
#include "bsp_can.h"
#include <stdint.h>

/** @brief CAN 测试应用状态机 */
typedef uint8_t app_can_test_state_t;
enum
{
    APP_CAN_TEST_STATE_RESET = 0U,     /**< 尚未初始化 */
    APP_CAN_TEST_STATE_INITIALIZING,   /**< 正在初始化 CAN */
    APP_CAN_TEST_STATE_RUNNING,        /**< 测试任务正常运行 */
    APP_CAN_TEST_STATE_ERROR           /**< 初始化失败 */
};

/** @brief 节点角色枚举 */
typedef uint8_t app_node_role_t;
enum
{
    APP_NODE_ROLE_A = 0U,   /**< 主动发起方：发送 ID=0x101，接收应答 ID=0x102 */
    APP_NODE_ROLE_B = 1U    /**< 应答回传方：接收 ID=0x101，回传 ID=0x102 */
};

/** @brief 链路状态枚举 */
typedef uint8_t app_link_state_t;
enum
{
    APP_LINK_OK    = 0U,   /**< 节点 A: [OK] 收到应答；节点 B: [LINK] 收到请求；复位后默认值 */
    APP_LINK_LOST  = 1U,   /**< 节点 A: [LOST] 超时无应答；节点 B: [WAIT] 超时无请求 */
    APP_LINK_BOFF  = 2U    /**< 保留值；当前实现用 BOFF/BoffMs 单独观测 Bus-Off，不写入 Link */
};

/** @brief 测试场景枚举（菜单 ENUM 绑定） */
typedef uint8_t app_can_test_mode_t;
enum
{
    APP_TEST_MODE_PINGPONG = 0U,  /**< 基础乒乓：标准帧，固定 8 字节，200ms */
    APP_TEST_MODE_DLC_SCAN  = 1U,  /**< DLC 扫描：A 节点 DLC 在 0..8 循环，B 节点逐字节回显比对 */
    APP_TEST_MODE_EXT_FRAME = 2U,  /**< 扩展帧：换用 29-bit ID，验证扩展格式滤波器 */
    APP_TEST_MODE_STRESS    = 3U,  /**< 总线压力：默认 10ms；切高负载档后按 30%/50% 负载发送 */
    APP_TEST_MODE_CAN_TP    = 4U   /**< E8 多帧传输：A 连续发 N×32B，B 重组/校验/回 ACK */
};

/* ---- P1-R3/E10 高负载压测：STRESS 模式的发包档位 ----
 * 500 kbit/s、8 字节标准帧（含位填充约 112~120 bit/帧 + 3 bit IFS）：
 *   - 档位 1（~30%）：每节点 650 帧/s，双向业务 ~1,300 帧/s；
 *   - 档位 2（~50%）：每节点 1,100 帧/s，双向业务 ~2,200 帧/s；
 *   - 档位 0（Legacy）：沿用 10 ms 周期（约 100 帧/s/节点），保持历史语义。
 * 心跳 100 ms 独立运行，不占上述业务配额。 */
#define APP_STRESS_LEVEL_LEGACY (0U)
#define APP_STRESS_LEVEL_30PCT  (1U)
#define APP_STRESS_LEVEL_50PCT  (2U)
#define APP_HL_PPS_30PCT        (650U)   /**< 档位 1 每节点业务帧率（帧/s） */
#define APP_HL_PPS_50PCT        (1100U)  /**< 档位 2 每节点业务帧率（帧/s） */
#define APP_HL_MAX_BURST_PER_RUN (8U)    /**< 单轮最多补发帧数，防长阻塞后灌爆队列 */

/* ---- P1-R3 轻量 RTT 微秒直方图（离线算 p50/p99） ----
 * 32 个桶：0..15 为 64 µs 线性桶（0~1023 µs），16..31 为分段桶
 * （1.28/1.536/1.792/2/2.56/3.07/3.58/4.1/5.12/6.14/8.19/10.24/12.29/16.38/24.58 ms，
 *  最后一桶为 ≥24.58 ms）。桶计数 uint16 饱和，RAM 64 B。
 * 同时维护精确 rtt_us_min / rtt_us_max。 */
#define APP_RTT_HIST_BUCKETS    (32U)
#define APP_RTT_HIST_LINEAR_MAX (1024U)
#define APP_RTT_HIST_LINEAR_STEP (64U)
#define APP_RTT_RING_LEN        (32U)   /**< 流水线待匹配时间戳环（2 的幂） */

/** @brief E8 TP 测试：A 节点目标成功传输次数（TP-1 验收值）。 */
#define APP_TP_TARGET_TRANSFERS   (1000U)
/** @brief E8 TP 测试载荷长度（字节）。 */
#define APP_TP_TEST_PAYLOAD       (32U)

/** @brief 双节点回传测试使用的标准帧 ID */
#define APP_CAN_ID_A_TX   (0x101U)   /**< 节点 A 发送帧 ID（标准帧模式） */
#define APP_CAN_ID_B_TX   (0x102U)   /**< 节点 B 发送帧 ID（标准帧模式） */

/** @brief 扩展帧测试使用的 29-bit ID（CAN ID 掩码自动截断到 29 位） */
#define APP_CAN_EXT_ID_A_TX  (0x18DA0F11UL)   /**< 节点 A 发送帧 ID（扩展帧模式） */
#define APP_CAN_EXT_ID_B_TX  (0x18DA0F12UL)   /**< 节点 B 发送帧 ID（扩展帧模式） */

/* ---- E7 双节点独立心跳：每节点各自发送，标准帧，与业务帧独立 ID ---- */
#define APP_CAN_HB_ID_A_TX   (0x110U)  /**< 节点 A 心跳发送 ID（标准帧） */
#define APP_CAN_HB_ID_B_TX   (0x111U)  /**< 节点 B 心跳发送 ID（标准帧） */
#define APP_CAN_HB_PERIOD_MS (100U)    /**< 心跳发送周期 */
#define APP_CAN_HB_TIMEOUT_MS (300U)   /**< 对端心跳超时阈值 = 3 × 100 ms */
/** @brief 本端心跳发送 ID：A(role=0)→0x110，B(role=1)→0x111。 */
#define APP_CAN_HB_TX_ID(role)   ((uint32_t)APP_CAN_HB_ID_A_TX + (uint32_t)(role))
/** @brief 对端心跳接收 ID：A→0x111，B→0x110。 */
#define APP_CAN_HB_PEER_ID(role) ((uint32_t)APP_CAN_HB_ID_A_TX + (uint32_t)(1U - (role)))

/* ---- E7 协议帧载荷约定 ---- */
#define APP_CAN_DATA_AUX     (0xA5U)   /**< 业务帧 Byte6 固定辅助码（回显比对用） */
#define APP_CAN_INJECT_EVERY (4U)      /**< 单 bit 注入：每 N 个业务协议帧注入 1 帧 */

/** @brief 双节点回传测试参数 */
#define APP_CAN_TX_PERIOD_MS     (200U)   /**< 节点 A 发送周期（乒乓模式） */
#define APP_CAN_TX_PERIOD_DLC_MS (300U)   /**< DLC 扫描模式每档发送周期 */
#define APP_CAN_TX_PERIOD_STRESS_MS (10U) /**< 总线压力模式发送周期 */
#define APP_CAN_DLC_STEP_MS      (800U)   /**< DLC 扫描模式每档切换间隔 */
#define APP_CAN_TIMEOUT_PERIOD_FACTOR (3U) /**< 链路超时 = 3 × 当前发送周期（E2） */
/** @brief 链路超时下限：Stress 模式 3×10ms 过紧，抬到 100ms */
#define APP_CAN_TIMEOUT_MIN_MS   (100U)
/** @brief Bus-Off 重新武装窗口：持续无 Bus-Off 满该时长才统计下一次事件 */
#define APP_CAN_BOFF_REARM_MS    (500U)
/** @brief Tx Burst：单次背靠背连续入队帧数与完成超时（R2） */
#define APP_CAN_BURST_FRAMES     (24U)
#define APP_CAN_BURST_TIMEOUT_MS (200U)
#define APP_CAN_PATTERN_5        (0x55U)  /**< 位填充测试码 [5] */
#define APP_CAN_PATTERN_6        (0xAAU)  /**< 位填充测试码 [6] */
#define APP_CAN_PATTERN_7        (0xF0U)   /**< 位填充测试码 [7] */

/**
 * @brief CAN 双节点乒乓回传测试统计信息。
 * @note 全局统计对象声明为 volatile，菜单/调试器可直接观察。
 */
typedef struct
{
    /* ---- 通用状态（保留原有字段，向后兼容） ---- */
    app_can_test_state_t state;     /**< 当前测试应用状态 */
    int32_t  init_status;           /**< BSP_CAN_Init() 返回状态 */
    uint32_t tx_ok;                 /**< 发送成功次数 */
    uint32_t tx_error;              /**< 发送失败次数 */
    uint32_t rx_ok;                 /**< 成功接收次数 */
    uint32_t rx_match;              /**< 收发内容匹配次数（=ACK 数，仅 A 节点） */
    uint32_t rx_mismatch;           /**< 收发内容不匹配次数 */
    uint32_t last_tx_id;            /**< 最近一次发送帧 ID */
    uint32_t last_rx_id;            /**< 最近一次接收帧 ID */
    uint8_t  last_tx_dlc;           /**< 最近一次发送帧 DLC */
    uint8_t  last_rx_dlc;           /**< 最近一次接收帧 DLC */
    uint16_t tec;                   /**< 发送错误计数器 */
    uint16_t rec;                   /**< 接收错误计数器 */
    uint8_t  error_warning;         /**< Error Warning 状态 */
    uint8_t  error_passive;         /**< Error Passive 状态 */
    uint8_t  bus_off;               /**< Bus-Off 状态 */
    uint8_t  fifo0_overrun;         /**< FIFO0 溢出标志 */

    /* ---- 双节点乒乓回传新增字段 ---- */
    app_node_role_t node_role;      /**< 本节点角色：A 或 B */
    app_link_state_t link_state;    /**< 链路状态：OK / LOST / BOFF */
    uint32_t ack_count;             /**< A 节点：收到正确应答的次数 */
    uint32_t timeout_count;         /**< 超时断连次数累计 */
    uint16_t last_seq;              /**< 最近收发的序列号 */
    uint16_t last_val;              /**< 最近收发的校验值 */
    uint8_t  peer_rec;              /**< 对端最近上报的 REC（节点 B 回传自身 REC） */
    uint32_t rx_valid;              /**< B 节点：收到的有效请求帧数 */
    uint32_t rx_dropped;           /**< 丢弃帧数：FIFO0 溢出事件（每次+1）+ 应用层拒收的非法帧 */

    /* ---- 多测试场景扩展字段 ---- */
    app_can_test_mode_t test_mode;  /**< 当前测试模式（PINGPONG/DLC/EXT/STRESS） */
    uint8_t  current_dlc;            /**< 当前正在扫描的 DLC（DLC 扫描模式） */
    uint32_t dlc_match;             /**< DLC 扫描：逐字节比对通过的帧数 */
    uint32_t payload_mismatch;      /**< 逐字节比对失败次数（载荷不一致） */

    /* ---- P0-R1 可靠性观测字段（E2/E4/E5） ---- */
    uint32_t link_lost_count;        /**< 链路进入 LOST/WAIT 的次数（边沿计数） */
    uint32_t link_recover_count;     /**< 链路从 LOST/BOFF 恢复到 OK 的次数 */
    uint32_t fifo_overrun_count;     /**< FIFO0 溢出事件次数（FOVR0 置位边沿） */
    uint32_t ew_count;               /**< Error Warning 进入次数 */
    uint32_t ep_count;               /**< Error Passive 进入次数 */
    uint32_t boff_count;             /**< Bus-Off 进入次数 */
    uint8_t  last_lec;               /**< 最近读取的 ESR.LEC 原始编码（0..7） */
    uint8_t  reply_suppress;         /**< 测试开关：1=B 抑制应用层回复（硬件仍 ACK） */
    uint32_t reply_suppressed_count; /**< B 被抑制而未发送的应答帧数 */

    /* ---- P0-R2 非阻塞队列 / DWT 延迟 / 序号连续性（E3/E6 轻量版） ---- */
    uint32_t tx_dropped;             /**< BSP 发送队列满丢弃帧数 */
    uint32_t tx_queue_peak;          /**< 发送队列历史最大占用 */
    uint32_t rtt_us_last;            /**< 最近一次入队→ACK 的 DWT 微秒延迟 */
    uint32_t rtt_us_min;             /**< 最小 RTT（µs）；0xFFFFFFFF=尚无样本 */
    uint32_t rtt_us_max;             /**< 最大 RTT（µs） */
    uint32_t seq_gap_count;          /**< 接收方向连续序号跳号丢失帧数 */
    uint32_t seq_dup_or_ooo_count;   /**< 接收方向重复/乱序帧数 */
    uint32_t boff_recover_us;        /**< Bus-Off 进入→退出耗时（µs） */

    /* ---- E7 应用层协议（滚动计数 + CRC-8）与独立心跳 ---- */
    uint32_t crc_err_count;          /**< CRC-8 失败丢弃帧数（不含有效计数/链路刷新） */
    uint32_t roll_err_count;         /**< 4-bit 滚动计数跳号/重复次数 */
    uint32_t hb_rx_ok;               /**< 收到的对端有效心跳帧数 */
    uint32_t hb_tx_ok;               /**< 本端成功入队的心跳帧数 */
    uint32_t hb_timeout_count;       /**< 对端心跳超时进入次数（边沿计数） */
    uint32_t hb_recover_count;       /**< 对端心跳由超时恢复的次数（边沿计数） */
    uint32_t inject_count;           /**< 本端已注入单 bit 错误的业务帧数 */
    uint8_t  hb_timeout;             /**< 对端心跳超时状态：1=超过 300 ms 无有效心跳 */
    uint8_t  hb_pause;               /**< 本端暂停心跳发送开关 */
    uint8_t  inject_enable;          /**< 本端单 bit 错误注入开关 */

    /* ---- P1-R3 高负载压测 / 波特率切换 / 防挂死观测（追加字段，偏移向后兼容） ---- */
    uint32_t can_bitrate;            /**< 当前生效的 CAN 波特率 (bit/s) */
    uint32_t rtt_samples;            /**< RTT 直方图累计样本数（含全部测试模式） */
    uint32_t hl_tx_frames;           /**< 高负载档位下本端已入队业务帧数 */
    uint32_t rtt_pending_miss;       /**< 高负载流水线下回包找不到待匹配时间戳次数 */
    uint8_t  stress_level;           /**< 0=Legacy(10ms)，1=~30%，2=~50% */
    uint8_t  hl_active;              /**< 1=高负载节拍运行中 */
    uint8_t  rst_iwdg;               /**< 本次复位是否由 IWDG 触发（上电写入） */
    uint8_t  clk_degraded;           /**< HSE/PLL 超时降级到 HSI 的标志（上电写入） */
} app_can_test_stats_t;

/** @brief CAN 测试统计信息全局对象，菜单/调试器观察入口 */
extern volatile app_can_test_stats_t g_can_test_stats;

/**
 * @brief RTT 微秒直方图（32 桶，uint16 饱和计数），SWD 离线读取算 p50/p99。
 * @note 桶边界定义见 APP_RTT_HIST_* 宏与 tools/hw/rtt_hist.py。
 */
extern volatile uint16_t g_rtt_hist[APP_RTT_HIST_BUCKETS];

/**
 * @brief RAM 注入入口（tools/hw 非停机写 RAM，无需改菜单/固件）。
 * @note 写入后由 App_CAN_Test_Task() 消费并自动清零：
 *       - g_can_mode_req：0=无请求，N=切换到 test_mode (N-1)，合法 1..5；
 *       - g_can_stress_level_req：0=无请求，1=30%，2=50%，3=恢复 Legacy；
 *       - g_can_bitrate_req：0=无请求，1=切 250 kbit/s，2=切 500 kbit/s。
 */
extern volatile uint8_t g_can_mode_req;
extern volatile uint8_t g_can_stress_level_req;
extern volatile uint8_t g_can_bitrate_req;

/**
 * @brief 初始化 CAN 双节点回传测试。
 * @details 读取 PB7 电平确定节点角色 → 初始化 CAN(NORMAL 模式) →
 *          按角色配置硬件滤波器 → 清零统计。
 */
void App_CAN_Test_Init(void);

/**
 * @brief 运行时切换 CAN 工作模式（菜单 ENUM 回调用）
 * @param mode 目标模式：BSP_CAN_MODE_NORMAL / LOOPBACK / SILENT / SILENT_LOOPBACK
 * @note 内部会先 DeInit 再用新模式 Init，并清零统计与发送序列
 */
void App_CAN_Test_ChangeMode(bsp_can_mode_t mode);

/**
 * @brief 运行时切换测试场景（菜单 ENUM 回调用）
 * @param mode 目标测试场景：APP_TEST_MODE_PINGPONG / DLC_SCAN / EXT_FRAME / STRESS
 * @note 不清零 CAN 控制器，只重置应用层状态、重配滤波器（扩展帧模式）和统计
 */
void App_CAN_Test_ChangeTestMode(app_can_test_mode_t mode);

/**
 * @brief 设置节点 B 的“只 ACK 不回复”测试开关（E2）。
 * @param enable 1=抑制 B 的应用层回传（硬件 ACK 仍由控制器自动完成），0=正常回复
 * @note 该开关只影响节点 B；复位/切换模式后仍保持。用于复现
 *       “对端物理在线但应用层失联”，验证 A 节点能否按 3×周期检出 LOST。
 */
void App_CAN_Test_SetReplySuppress(uint8_t enable);

/**
 * @brief 设置“单 bit 错误注入”开关（E7）。
 * @param enable 1=每 APP_CAN_INJECT_EVERY 个业务协议帧，在 CRC 计算后翻转 1 个 bit
 * @note 只注入业务数据帧（周期帧/Burst/回显），不影响心跳帧；
 *       注入后 CRC 必然失败，用于验证对端 crc_err_count 递增且有效计数不变。
 */
void App_CAN_Test_SetInjectFault(uint8_t enable);

/**
 * @brief 设置“暂停本端心跳发送”开关（E7）。
 * @param enable 1=停止发送本端心跳（业务帧不受影响），0=恢复 100 ms 心跳
 * @note 用于验证对端在约 300 ms 内检出心跳超时，恢复后自动清除超时。
 */
void App_CAN_Test_SetHeartbeatPause(uint8_t enable);

/**
 * @brief 设置 STRESS 模式发包档位（E10 高负载压测）。
 * @param level 0=Legacy(10 ms 周期)；1=~30% 总线负载（650 帧/s/节点）；
 *              2=~50% 总线负载（1,100 帧/s/节点）。
 * @note 档位只在 STRESS 测试模式下生效；切档时清空 RTT 直方图与流水线时间戳环。
 */
void App_CAN_Test_SetStressLevel(uint8_t level);

/**
 * @brief 运行时切换 CAN 波特率（E9 波特率失配注入/自恢复）。
 * @param bitrate_hz 目标波特率，参数表支持 250000 / 500000。
 * @return can_status_t 重初始化结果；成功时无需重启即恢复收发。
 * @note 内部复用 BSP_CAN_InitWithBitrate()：DeInit → 按新 BTR 重初始化 →
 *       重建 3-Bank 过滤器（Bank0 业务 / Bank1 心跳 / Bank2 TP）并清零统计。
 */
can_status_t App_CAN_Test_SetBitrate(uint32_t bitrate_hz);

/**
 * @brief 模拟 RX 中断阻塞 stall_ms 毫秒（E4 FIFO 溢出复现用）。
 * @param stall_ms 屏蔽时长，单位 ms；期间 BSP 临时关闭 RX0 的 FMPIE0/FOVIE0，
 *                 到期由 BSP_CAN_Task() 自动恢复并使能。
 * @note 典型用法：在节点 B 上触发 50ms，同时把 A 设为 STRESS(10ms)。
 *       B 的 3 帧 FIFO 会被灌满并置位 FOVR0，恢复中断后由 RX0 ISR 自动计数、
 *       清除并继续搬帧，用于验证“溢出可检测、可恢复”。
 */
void App_CAN_Test_StallRx(uint32_t stall_ms);

/**
 * @brief 一次性触发 TpDropCF 故障注入（E8）。
 * @note 仅对 CAN_TP 测试模式、节点 A 生效；下一包发送时丢掉 1 个中间 CF
 *       并停止续发，模拟“半包丢失”，用于验证接收端 120 ms 超时中止与恢复。
 *       触发位在消费后自动清除，不会影响后续正常包。
 */
void App_CAN_Test_TriggerTpDropCF(void);

/**
 * @brief 一次性触发 TpCorrupt 故障注入（E8）。
 * @note 仅对 CAN_TP 测试模式、节点 A 生效；下一包发送时把某 CF 的载荷
 *       翻转 1 bit（帧本身仍是合法 CAN 帧），用于验证接收端整包 CRC 拦截。
 *       触发位在消费后自动清除。
 */
void App_CAN_Test_TriggerTpCorrupt(void);

/**
 * @brief 触发一次 Tx Burst：节点 A 背靠背入队 24 帧（节点 B 调用无效）。
 * @note 用于验证发送队列削峰、TxDrop=0、SeqGap=0、无乱序。
 *       菜单 Monitor -> "Tx Burst" 调用；结果由 burst_enqueued/burst_acked 观测。
 */
void App_CAN_Test_StartTxBurst(void);

/**
 * @brief 执行一次 CAN 双节点回传测试轮询（主循环周期调用）。
 * @details 节点 A：每 200ms 发送一帧，检查应答，计算 RTT，判定超时。
 *          节点 B：非阻塞接收请求帧，立刻回传应答帧。
 */
void App_CAN_Test_Task(void);

#endif /* __APP_CAN_TEST_H__ */
