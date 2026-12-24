/**
 * @file    uart_cmd.c
 * @brief   解耦式极简串口指令解析器实现
 * @details 只通过 uart_strategy.h 的统一接口读 RX 字节、查询当前策略统计和
 *          发起策略切换，不接触 Ring/PingPong/SimDouble 内部结构或共享池。
 *          行协议：以 '\n' 为帧尾（兼容 "\r\n"），单行最长 UART_CMD_LINE_MAX-1
 *          字节；超长行进入丢弃态直到下一个 '\n'，随后自动恢复。
 *
 *          支持指令（默认 Echo=OFF 时生效）：
 *            mode=ring|pingpong|simdouble|rxne
 *            wave=<freq_hz>,<amp>
 *            plot=0|1   echo=0|1   flush   stat?
 */

#include "uart_cmd.h"
#include "uart_strategy.h"
#include "My_Usart.h"
#include "app_usart_test.h"
#include "vofa_plot.h"

#include <stdio.h>
#include <string.h>

#define UART_CMD_LINE_MAX   64U    /* 远小于 128 B，便于验证超长行保护 */
#define UART_CMD_REPLY_MAX  144U   /* stat? 最长回复约 131 B + NUL */
#define UART_CMD_DIGIT_MAX  6U     /* 指令整数参数位数上限（防溢出） */

volatile uint8_t g_uart_cmd_enabled = 1U;

static char    s_line[UART_CMD_LINE_MAX + 1U];
static char    s_reply[UART_CMD_REPLY_MAX];
static uint16_t s_line_len;
static uint8_t  s_line_overflow;

/** @brief 整行发送回复；TX 环空间不足时整行放弃，绝不发半帧 */
static void uart_cmd_reply(const char *text)
{
    size_t len = strlen(text);

    if (len == 0U || len > 0xFFFFU) {
        return;
    }
    (void)MyUart_Send_Async((const uint8_t *)text, (uint16_t)len);
}

/** @brief 解析 "a,b" 两个非负整数（最多 UART_CMD_DIGIT_MAX 位） */
static uint8_t uart_cmd_parse_pair(const char *s, uint32_t *first, uint32_t *second)
{
    uint32_t a = 0U;
    uint32_t b = 0U;
    uint8_t digits = 0U;

    while (*s >= '0' && *s <= '9') {
        if (digits >= UART_CMD_DIGIT_MAX) {
            return 0U;
        }
        a = a * 10U + (uint32_t)(*s - '0');
        digits++;
        s++;
    }
    if (digits == 0U || *s != ',') {
        return 0U;
    }
    s++;
    digits = 0U;

    while (*s >= '0' && *s <= '9') {
        if (digits >= UART_CMD_DIGIT_MAX) {
            return 0U;
        }
        b = b * 10U + (uint32_t)(*s - '0');
        digits++;
        s++;
    }
    if (digits == 0U || *s != '\0') {
        return 0U;
    }

    *first = a;
    *second = b;
    return 1U;
}

/** @brief 解析单个 0/1 开关参数 */
static uint8_t uart_cmd_parse_switch(const char *s, uint8_t *out)
{
    if (s[0] != '0' && s[0] != '1') {
        return 0U;
    }
    if (s[1] != '\0') {
        return 0U;
    }
    *out = (uint8_t)(s[0] - '0');
    return 1U;
}

/** @brief 返回当前策略名（无策略时安全回退） */
static const char *uart_cmd_mode_name(void)
{
    const uart_buf_strategy_t *cur = uart_strategy_current();

    return (cur != NULL && cur->name != NULL) ? cur->name : "none";
}

/** @brief 执行 stat?：策略名 + RX/TX 计数与三个 USART 错误计数 */
static void uart_cmd_stat(void)
{
    uart_strategy_stats_t ss = {0};
    MyUart_Stats_t st = {0};
    const uart_buf_strategy_t *cur = uart_strategy_current();
    int len;

    if (cur != NULL && cur->get_stats != NULL) {
        cur->get_stats(&ss);
    }
    MyUart_GetStats(&st);

    len = snprintf(s_reply, sizeof(s_reply),
                   "#stat mode=%s rx_total=%lu rx_drop=%lu tx_drop=%lu "
                   "rx_ne=%lu rx_fe=%lu rx_ore=%lu\n",
                   uart_cmd_mode_name(),
                   (unsigned long)ss.rx_total,
                   (unsigned long)ss.rx_dropped,
                   (unsigned long)st.tx_dropped,
                   (unsigned long)st.rx_ne,
                   (unsigned long)st.rx_fe,
                   (unsigned long)st.rx_ore);
    if (len > 0 && (size_t)len < sizeof(s_reply)) {
        uart_cmd_reply(s_reply);
    }
}

/** @brief 解析并执行一条已去掉行尾的指令 */
static void uart_cmd_execute(const char *line)
{
    if (strcmp(line, "stat?") == 0) {
        uart_cmd_stat();
        return;
    }

    if (strcmp(line, "flush") == 0) {
        MyUart_FlushRx();
        uart_cmd_reply("#ok flush\n");
        return;
    }

    if (strncmp(line, "mode=", 5U) == 0) {
        const char *arg = line + 5;
        uart_buf_mode_t mode;

        if (strcmp(arg, "ring") == 0) {
            mode = UART_BUF_MODE_RING;
        } else if (strcmp(arg, "pingpong") == 0) {
            mode = UART_BUF_MODE_PINGPONG;
        } else if (strcmp(arg, "simdouble") == 0) {
            mode = UART_BUF_MODE_SIMDOUBLE;
        } else if (strcmp(arg, "rxne") == 0) {
            mode = UART_BUF_MODE_RXNEIDLE;
        } else {
            uart_cmd_reply("#err mode\n");
            return;
        }
        uart_strategy_request(mode);     /* 主循环 uart_strategy_task 异步执行切换 */
        (void)snprintf(s_reply, sizeof(s_reply), "#ok mode=%s\n", arg);
        uart_cmd_reply(s_reply);
        return;
    }

    if (strncmp(line, "wave=", 5U) == 0) {
        uint32_t freq = 0U;
        uint32_t amp = 0U;

        if (!uart_cmd_parse_pair(line + 5, &freq, &amp) ||
            amp > VOFA_WAVE_AMP_MAX ||
            !VofaPlot_SetWave(freq, (uint16_t)amp)) {
            uart_cmd_reply("#err wave\n");
            return;
        }
        (void)snprintf(s_reply, sizeof(s_reply), "#ok wave=%lu,%lu\n",
                       (unsigned long)freq, (unsigned long)amp);
        uart_cmd_reply(s_reply);
        return;
    }

    if (strncmp(line, "plot=", 5U) == 0) {
        uint8_t on = 0U;

        if (!uart_cmd_parse_switch(line + 5, &on)) {
            uart_cmd_reply("#err plot\n");
            return;
        }
        VofaPlot_SetEnabled(on);
        if (on != 0U) {
            App_USART_Test_SetEcho(0U);  /* 与 Echo 互斥 */
        }
        uart_cmd_reply(on ? "#ok plot=1\n" : "#ok plot=0\n");
        return;
    }

    if (strncmp(line, "echo=", 5U) == 0) {
        uint8_t on = 0U;

        if (!uart_cmd_parse_switch(line + 5, &on)) {
            uart_cmd_reply("#err echo\n");
            return;
        }
        App_USART_Test_SetEcho(on);
        if (on != 0U) {
            VofaPlot_SetEnabled(0U);     /* 与 Vofa Plot 互斥 */
        }
        uart_cmd_reply(on ? "#ok echo=1\n" : "#ok echo=0\n");
        return;
    }

    /* 未知/乱码行静默丢弃，不产生回复也不影响下一行 */
}

/** @brief 逐字节行缓冲：处理拆包、粘包、\r\n 与超长行丢弃 */
static void uart_cmd_consume(uint8_t byte)
{
    if (byte == (uint8_t)'\n') {
        if (s_line_overflow == 0U) {
            while (s_line_len > 0U &&
                   (s_line[s_line_len - 1U] == '\r' ||
                    s_line[s_line_len - 1U] == ' ' ||
                    s_line[s_line_len - 1U] == '\t')) {
                s_line_len--;
            }
            s_line[s_line_len] = '\0';
            {
                const char *line = s_line;
                while (*line == ' ' || *line == '\t') {
                    line++;
                }
                if (*line != '\0') {
                    uart_cmd_execute(line);
                }
            }
        }
        s_line_len = 0U;
        s_line_overflow = 0U;
        return;
    }

    if (s_line_overflow != 0U) {
        return;      /* 丢弃超长行剩余字节，等待下一个 '\n' 重新同步 */
    }
    if (s_line_len >= UART_CMD_LINE_MAX) {
        s_line_len = 0U;
        s_line_overflow = 1U;
        return;
    }
    s_line[s_line_len++] = (char)byte;
}

void UartCmd_Init(void)
{
    memset(s_line, 0, sizeof(s_line));
    s_line_len = 0U;
    s_line_overflow = 0U;
    g_uart_cmd_enabled = 1U;
}

void UartCmd_Task(void)
{
    uint8_t byte;

    if (g_uart_cmd_enabled == 0U) {
        return;      /* SWD 台架暂停：模拟无消费者 */
    }

    /* Echo ON 时 RX 由回显路径消费，并通过 UartCmd_Feed() 旁路观察 */
    if (g_usart_test.echo_enabled != 0U) {
        return;
    }

    /* 逐字节读取：若本字节使能了 Echo，剩余字节留给回显路径，不吞数据 */
    while (uart_strategy_read(&byte, 1U) == 1U) {
        uart_cmd_consume(byte);
        if (g_usart_test.echo_enabled != 0U) {
            break;
        }
    }
}

void UartCmd_Feed(const uint8_t *data, uint16_t len)
{
    if (data == NULL || g_uart_cmd_enabled == 0U) {
        return;
    }
    for (uint16_t i = 0U; i < len; i++) {
        uart_cmd_consume(data[i]);
    }
}
