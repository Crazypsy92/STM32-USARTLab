/**
 * @file app_menu_test.h
 * @brief EC11 + OLED 菜单测试应用接口
 * @details 基于 adam-menu V4 的菜单演示：主菜单 → 子菜单（开关/计数/选择/FPS/信息）。
 * @author  西伯利亚小菜狗
 * @version 1.0
 */

#ifndef __APP_MENU_TEST_H__
#define __APP_MENU_TEST_H__

#include "main.h"

/** @brief Run Demo Test 状态（SWD 可读；result 取值见下） */
#define APP_MENU_DEMO_RES_IDLE   0U
#define APP_MENU_DEMO_RES_RUN    1U
#define APP_MENU_DEMO_RES_PASS   2U
#define APP_MENU_DEMO_RES_FAIL   3U
#define APP_MENU_DEMO_RES_CANCEL 4U
#define APP_MENU_DEMO_STAGES     4U
#define APP_MENU_DEMO_DONE_ALL   0x0FU

typedef struct {
    volatile uint8_t  active;      /* 1=演示进行中（含恢复阶段） */
    volatile uint8_t  result;      /* APP_MENU_DEMO_RES_* */
    volatile uint8_t  stage;       /* 当前阶段 1..4，0=未开始 */
    volatile uint8_t  done_mask;   /* bit0 Ring / bit1 PingPong / bit2 SimDouble / bit3 RxneIdle 自检通过 */
    volatile uint8_t  fail_mask;   /* 对应位失败 */
    volatile uint8_t  cancelled;   /* 1=用户中途取消 */
    volatile uint8_t  saved_mode;  /* 进入前策略，测试结束恢复 */
    volatile uint32_t runs;
    volatile uint32_t passes;
    volatile uint32_t fails;
    volatile uint32_t cancels;
} AppMenuDemo_Status_t;

extern volatile AppMenuDemo_Status_t g_menu_demo;

/**
 * @brief 菜单应用初始化：OLED、按键、编码器、菜单
 */
void AppMenuTest_Init(void);

/**
 * @brief 菜单应用主任务（在 main 循环中调用）
 * @note  非阻塞：处理按键/编码器事件、绘制菜单
 */
void AppMenuTest_Task(void);

#endif /* __APP_MENU_TEST_H__ */
