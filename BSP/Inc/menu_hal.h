/**
 * @file menu_hal.h
 * @brief 菜单显示平台抽象层（零 MCU/驱动强依赖，跨平台多屏适配）
 * @details
 *   - 仅依赖标准 C 头文件（stdint.h / stdbool.h），可直接移植到任意 MCU 与屏幕。
 *   - 通过 MenuDisplay（几何布局 + 交互配置 + 驱动函数表 + 设备上下文）统一适配
 *     单色 OLED（SSD1306/SH1106）、TFT 彩屏（ST7735/ST7789/ILI9341）或串口屏。
 */

#ifndef __MENU_HAL_H__
#define __MENU_HAL_H__

#include <stdint.h>
#include <stdbool.h>

/** @brief 是否启用内置 SSD1306 OLED 适配器（移植到其他屏幕/工程时可设为 0） */
#ifndef MENU_HAL_ENABLE_OLED
#define MENU_HAL_ENABLE_OLED  1
#endif

/* ===================== 屏幕与菜单区几何/交互配置 ===================== */

typedef struct
{
    uint16_t width;          /**< 屏幕总宽度（像素），如 128 / 240 */
    uint16_t height;         /**< 屏幕总高度（像素），如 64 / 240 */
    uint16_t menu_y;         /**< 菜单区起始 Y 坐标（像素） */
    uint16_t menu_height;    /**< 菜单区高度（像素） */
    uint8_t  item_height;    /**< 单行高度（像素），如 16 / 24 */
    uint8_t  item_x_offset;  /**< 左侧文字 X 边距（像素） */
    uint8_t  font_width;     /**< 等宽字符宽度（像素），如 8 / 12 */
    uint8_t  font_height;    /**< 字符高度（像素），如 16 / 24 */
    uint8_t  scroll_width;   /**< 右侧滚动条宽度（像素，0 表示关闭） */
    bool     wrap_scroll;    /**< 列表首尾循环滚动：false=到边界停止，true=首尾循环 */
    float    anim_speed;     /**< 动画平滑系数 (0, 1]，1.0f 表示立即到位无动画 */
} MenuDisplayConfig;

/* ===================== 底层显示驱动操作函数表 ===================== */

typedef struct
{
    void (*clear)(void *ctx);
    void (*clear_area)(void *ctx, int16_t x, int16_t y, uint16_t w, uint16_t h);
    void (*draw_string)(void *ctx, int16_t x, int16_t y, const char *str);
    void (*draw_cursor)(void *ctx, int16_t x, int16_t y, uint16_t w, uint16_t h, int cursor_type);
    void (*draw_rect)(void *ctx, int16_t x, int16_t y, uint16_t w, uint16_t h, bool filled);
    void (*flush)(void *ctx);
    void (*flush_area)(void *ctx, int16_t x, int16_t y, uint16_t w, uint16_t h);
} MenuDisplayOps;

/* ===================== 显示设备抽象对象 ===================== */

typedef struct
{
    void                 *ctx;  /**< 具体屏幕驱动句柄，如 &g_oled / &g_tft */
    MenuDisplayConfig     cfg;  /**< 屏幕与菜单区配置 */
    const MenuDisplayOps *ops;  /**< 底层驱动操作函数表 */
} MenuDisplay;

/* ===================== 平台管理与刷新原语 ===================== */

void               menu_hal_bind(const MenuDisplay *disp);
const MenuDisplay *menu_hal_get_display(void);

void menu_hal_clear(void);
void menu_hal_clear_area(int16_t x, int16_t y, uint16_t w, uint16_t h);
void menu_hal_flush(void);
void menu_hal_flush_area(int16_t x, int16_t y, uint16_t w, uint16_t h);

/* ===================== free_menu 底层绘制回调 ===================== */

void menu_hal_draw_string(int x, int y, const char *str);
void menu_hal_draw_cursor(int x, int y, int w, int h, int cursor_type);
void menu_hal_draw_scroll(int numerator, int denominator);

#if MENU_HAL_ENABLE_OLED
/**
 * @brief 绑定内置 SSD1306 128x64 OLED 适配器（参数为 OLED_Device*，传 NULL 默认用 &g_oled）
 */
void menu_hal_init_oled(void *oled_dev);
void menu_hal_init(void);
#endif

#endif /* __MENU_HAL_H__ */
