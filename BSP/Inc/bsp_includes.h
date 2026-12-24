/**
 * @file bsp_includes.h
 * @brief BSP 总头文件（原 MyApplication.h）
 * @details 裸机版统一头文件入口：包含系统基础头文件、标准库头文件及全部 BSP 模块头文件。
 *          当前工程为 USART1 环形队列演示：CAN 模块已归档到 legacy/can，不再参与编译。
 * @author 西伯利亚小菜狗
 * @version 3.0 (USART ring queue)
 */
#ifndef __BSP_INCLUDES_H__
#define __BSP_INCLUDES_H__

/* Includes ------------------------------------------------------------------*/
#include "main.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>

/* BSP 模块 */
#include "delay.h"          /* 统一时间基准 Timebase */
#include "multi_button.h"   /* MultiButton 状态机（裸机） */
#include "key_port.h"       /* 按键硬件适配层 */
#include "i2c_interface.h"  /* 软件 / 硬件 IIC 接口 */
#include "oled_port.h"      /* OLED 移植层（引脚/地址配置 + 底层收发） */
#include "oled.h"           /* OLED 设备驱动 */
#include "ec11_port.h"      /* EC11 硬件编码器适配（TIM3） */
#include "free_menu.h"      /* 菜单核心库 */
#include "menu_hal.h"       /* 菜单 OLED 绘制抽象层 */
#include "app_menu_test.h"  /* 菜单应用层 */
#include "ring_buffer.h"    /* 通用环形缓冲区（SPSC，无锁） */
#include "My_Usart.h"       /* USART1 驱动（DMA 循环 RX + 环形 TX） */
#include "uart_strategy.h"  /* RX 多缓冲策略（Ring/PingPong/SimDouble） */
#include "uart_cmd.h"       /* 解耦式串口指令解析器 */
#include "Usart_async.h"    /* 非阻塞 printf_async */
#include "app_usart_test.h" /* USART 回显 / 环形队列自检应用 */
#include "vofa_plot.h"      /* VOFA+ FireWater 周期数据输出 */
#include "sys_guard.h"      /* IWDG 看门狗 / 复位原因 / 时钟降级标志 */

#ifndef DEBUG
#define DEBUG 0
#endif
#if DEBUG
#define DEBUG_PRINTF(fmt, ...) printf(fmt, ##__VA_ARGS__)
#else
#define DEBUG_PRINTF(fmt, ...) do {} while (0)
#endif

#ifndef App_Printf
#define App_Printf(...) printf_async(__VA_ARGS__)
#endif

#endif /* __BSP_INCLUDES_H__ */
