/**
 * @file    vofa_plot.c
 * @brief   VOFA+ FireWater 文本协议数据输出实现
 * @details 适配 VOFA+ 默认 0..1024 量程：
 *          ch0 = 演示三角波（4 s 周期，0..1024）
 *          ch1 = RX 环用于字节数（0..1024）
 *          ch2 = RX Drop 累计
 *          ch3 = TX Drop 累计
 */

#include "vofa_plot.h"
#include "bsp_includes.h"

/* 一行最长约 4 个 10 位数字 + 分隔符 + 换行，留足余量 */
#define VOFA_PLOT_LINE_MAX 64U

/* 默认演示三角波：0.25 Hz（4 s 周期）、0..1024，与 R1~R4 基线一致 */
#define VOFA_WAVE_DEFAULT_PERIOD_MS 4000U
#define VOFA_WAVE_DEFAULT_AMP       1024U

static volatile uint8_t g_vofa_plot_enabled = VOFA_PLOT_DEFAULT_ENABLED;
static char     s_vofa_line[VOFA_PLOT_LINE_MAX];
static uint32_t s_vofa_last_ms;
static uint8_t  s_vofa_inited;
static uint32_t s_vofa_wave_period_ms = VOFA_WAVE_DEFAULT_PERIOD_MS;
static uint16_t s_vofa_wave_amp = VOFA_WAVE_DEFAULT_AMP;
static uint32_t s_vofa_wave_phase_origin_ms = 0U;

/**
 * @brief 演示波形输出（0..amp），周期由 s_vofa_wave_period_ms 决定
 * @details 图案随当前 RX 策略变化，便于 VOFA+ 肉眼区分模式：
 *            Ring      = 三角波（默认基线，与原实现逐值一致）
 *            PingPong  = 方波（前半周期 amp、后半周期 0）
 *            SimDouble = 锯齿波（0 线性上升到 amp 后回绕）
 *            RxneIdle  = 脉冲波（前 1/4 周期 amp，其余 0，与 50% 方波可区分）
 */
static uint16_t vofa_wave_value(uint32_t now_ms)
{
    uint32_t period = s_vofa_wave_period_ms;
    uint32_t half = period / 2U;
    uint32_t phase = (now_ms - s_vofa_wave_phase_origin_ms) % period;
    const uart_buf_strategy_t *cur = uart_strategy_current();
    uint8_t mode = (cur != NULL) ? cur->mode : (uint8_t)UART_BUF_MODE_RING;

    if (mode == (uint8_t)UART_BUF_MODE_PINGPONG) {
        return (phase < half) ? s_vofa_wave_amp : 0U;
    }
    if (mode == (uint8_t)UART_BUF_MODE_SIMDOUBLE) {
        return (uint16_t)((phase * (uint32_t)s_vofa_wave_amp) / period);
    }
    if (mode == (uint8_t)UART_BUF_MODE_RXNEIDLE) {
        return (phase < (period / 4U)) ? s_vofa_wave_amp : 0U;
    }

    if (phase >= half) {
        phase = period - phase;
    }
    return (uint16_t)((phase * (uint32_t)s_vofa_wave_amp) / half);
}

void VofaPlot_Init(void)
{
    s_vofa_last_ms = GetTick_ms();
    s_vofa_wave_phase_origin_ms = s_vofa_last_ms;
    s_vofa_inited  = 1U;
}

void VofaPlot_ResetWavePhase(void)
{
    s_vofa_wave_phase_origin_ms = GetTick_ms();
}

void VofaPlot_Task(void)
{
    MyUart_Stats_t st;
    uint32_t now;
    int len;

    if (g_vofa_plot_enabled == 0U) {
        return;
    }

    now = GetTick_ms();
    if (s_vofa_inited != 0U &&
        (now - s_vofa_last_ms) < VOFA_PLOT_PERIOD_MS) {
        return;
    }
    s_vofa_last_ms = now;
    s_vofa_inited  = 1U;

    MyUart_GetStats(&st);

    /* FireWater 一行一帧：ch0,ch1,...,chN\n */
    len = snprintf(s_vofa_line, sizeof(s_vofa_line),
                   "%u,%u,%u,%u\n",
                   (unsigned)vofa_wave_value(now),
                   (unsigned)MyUart_Available(),
                   (unsigned)st.rx_dropped,
                   (unsigned)st.tx_dropped);
    if (len <= 0) {
        return;
    }
    if ((size_t)len >= sizeof(s_vofa_line)) {
        len = (int)(sizeof(s_vofa_line) - 1U);
    }

    /* TX 环空间不足时整行放弃，绝不发送半帧；等待下一周期重发 */
    if (MyUart_TxSpace() < (uint16_t)len) {
        return;
    }
    (void)MyUart_Send_Async((const uint8_t *)s_vofa_line, (uint16_t)len);
}

void VofaPlot_SetEnabled(uint8_t enable)
{
    g_vofa_plot_enabled = (enable != 0U) ? 1U : 0U;
}

uint8_t VofaPlot_IsEnabled(void)
{
    return g_vofa_plot_enabled;
}

uint8_t VofaPlot_SetWave(uint32_t freq_hz, uint16_t amp)
{
    if (amp < VOFA_WAVE_AMP_MIN || amp > VOFA_WAVE_AMP_MAX) {
        return 0U;
    }
    if (freq_hz == 0U) {
        /* 0 = 恢复上电默认 0.25 Hz（4 s 周期） */
        s_vofa_wave_period_ms = VOFA_WAVE_DEFAULT_PERIOD_MS;
        s_vofa_wave_amp = amp;
        return 1U;
    }
    if (freq_hz < VOFA_WAVE_FREQ_MIN_HZ || freq_hz > VOFA_WAVE_FREQ_MAX_HZ) {
        return 0U;
    }
    s_vofa_wave_period_ms = 1000U / freq_hz;
    s_vofa_wave_amp = amp;
    return 1U;
}

uint8_t VofaPlot_GetWave(uint32_t *period_ms, uint16_t *amp)
{
    if (period_ms == NULL || amp == NULL) {
        return 0U;
    }
    *period_ms = s_vofa_wave_period_ms;
    *amp = s_vofa_wave_amp;
    return 1U;
}
