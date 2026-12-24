/**
 * @file    uart_cmd.h
 * @brief   解耦式极简串口指令解析器（行缓冲，仅通过统一策略接口读取 RX）
 * @details 默认在 Echo=OFF 时由主循环主动读取 RX；Echo=ON 时回显路径把同一批
 *          字节旁路给 UartCmd_Feed()，因此 echo=0 仍可用于切回指令模式，
 *          同时不影响字节级回显。回复行以 '#' 开头，VOFA+ FireWater 忽略。
 */

#ifndef __UART_CMD_H__
#define __UART_CMD_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief SWD 台架暂停开关（默认 1=运行）
 * @note  仅用于板级测试构造“无消费者”场景（Echo/Vofa 关闭且不解析指令），
 *        不通过串口暴露；正常固件始终为 1。
 */
extern volatile uint8_t g_uart_cmd_enabled;

/** @brief 清空行缓冲与丢弃状态（上电初始化调用） */
void UartCmd_Init(void);

/** @brief 主循环任务：Echo=OFF 时从当前策略读字节并解析 */
void UartCmd_Task(void);

/**
 * @brief Echo=ON 时由回显路径旁路喂入已读字节（只观察，不影响回显数据）
 * @param data 本次回显读到的原始字节
 * @param len  字节数
 */
void UartCmd_Feed(const uint8_t *data, uint16_t len);

#ifdef __cplusplus
}
#endif

#endif /* __UART_CMD_H__ */
