/**
 * @file    vofa_plot.h
 * @brief   VOFA+ FireWater 文本协议数据输出（演示波形 + 环形队列水位）
 * @details 每 VOFA_PLOT_PERIOD_MS 通过 USART1 TX 环发送一行：
 *          "wave,rx_used,rx_drop,tx_drop\n"
 *          - wave   : 0..1024 演示波（默认 4 s 周期）；图案随当前 RX 策略变化：
 *                     Ring=三角波、PingPong=方波、SimDouble=锯齿波、
 *                     RxneIdle=25% 占空比脉冲波，便于 VOFA+ 区分模式
 *          - rx_used: RX 环当前可读字节数（0..1024）
 *          - rx_drop: RX 环满丢弃累计字节数
 *          - tx_drop: TX 环满丢弃累计字节数
 *          由 VOFA+ 选择 FireWater 引擎接收；TX 环空间不足时整行丢弃，
 *          不会拆帧阻塞。
 */

#ifndef __VOFA_PLOT_H__
#define __VOFA_PLOT_H__

#include <stdint.h>

/* 发送周期（ms）；10 Hz，115200 波特率下约 350 B/s，波形清晰且不刷屏 */
#ifndef VOFA_PLOT_PERIOD_MS
#define VOFA_PLOT_PERIOD_MS   100U
#endif

/* 默认上电即开启；OLED Ring Monitor 页的 "Vofa Plot" 可随时开关 */
#ifndef VOFA_PLOT_DEFAULT_ENABLED
#define VOFA_PLOT_DEFAULT_ENABLED 1U
#endif

/** @brief 初始化模块（记录起始节拍） */
void VofaPlot_Init(void);

/** @brief 主循环任务：按周期发送一行 FireWater 数据（非阻塞） */
void VofaPlot_Task(void);

/** @brief 开/关 VOFA+ 数据流 */
void VofaPlot_SetEnabled(uint8_t enable);

/** @brief 当前是否开启 */
uint8_t VofaPlot_IsEnabled(void);

/**
 * @brief 运行期修改演示三角波（用于串口指令下行验证）
 * @param freq_hz 频率 1..20 Hz；0 = 恢复默认 0.25 Hz（4 s 周期）
 * @param amp     峰值 1..1024（默认 1024）
 * @return 1=参数合法并生效；0=参数非法（保持原配置）
 */
uint8_t VofaPlot_SetWave(uint32_t freq_hz, uint16_t amp);

/** @brief 读回当前三角波周期与幅值（返回 1=成功，0=空指针） */
uint8_t VofaPlot_GetWave(uint32_t *period_ms, uint16_t *amp);

/** @brief 重置 ch0 波形相位原点（策略切换瞬间调用，让新图案从起点显形） */
void VofaPlot_ResetWavePhase(void);

/* FireWater 波形参数边界（供指令解析器复用，不散落魔法数字） */
#define VOFA_WAVE_FREQ_MIN_HZ     1U
#define VOFA_WAVE_FREQ_MAX_HZ     20U
#define VOFA_WAVE_AMP_MIN         1U
#define VOFA_WAVE_AMP_MAX         1024U

#endif /* __VOFA_PLOT_H__ */
