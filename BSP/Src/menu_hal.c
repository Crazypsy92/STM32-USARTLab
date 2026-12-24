/**
 * @file menu_hal.c
 * @brief 菜单显示平台抽象层实现 + 可选内置 SSD1306 128x64 OLED 适配器
 */

#include "menu_hal.h"
#include "free_menu.h"

#include <stddef.h>

#if MENU_HAL_ENABLE_OLED
#include "oled.h"
#endif

/* ===================== 当前绑定的显示设备 ===================== */

static const MenuDisplay *s_disp = NULL;

void menu_hal_bind(const MenuDisplay *disp)
{
    s_disp = disp;
}

const MenuDisplay *menu_hal_get_display(void)
{
    return s_disp;
}

void menu_hal_clear(void)
{
    if (s_disp && s_disp->ops && s_disp->ops->clear)
        s_disp->ops->clear(s_disp->ctx);
}

void menu_hal_clear_area(int16_t x, int16_t y, uint16_t w, uint16_t h)
{
    if (s_disp == NULL || s_disp->ops == NULL || w == 0U || h == 0U)
        return;

    if (s_disp->ops->clear_area)
        s_disp->ops->clear_area(s_disp->ctx, x, y, w, h);
    else if (s_disp->ops->clear)
        s_disp->ops->clear(s_disp->ctx);
}

void menu_hal_flush(void)
{
    if (s_disp && s_disp->ops && s_disp->ops->flush)
        s_disp->ops->flush(s_disp->ctx);
}

void menu_hal_flush_area(int16_t x, int16_t y, uint16_t w, uint16_t h)
{
    if (s_disp == NULL || s_disp->ops == NULL || w == 0U || h == 0U)
        return;

    if (s_disp->ops->flush_area)
        s_disp->ops->flush_area(s_disp->ctx, x, y, w, h);
    else if (s_disp->ops->flush)
        s_disp->ops->flush(s_disp->ctx);
}

/* ===================== free_menu 绘制回调分发 ===================== */

void menu_hal_draw_string(int x, int y, const char *str)
{
    if (s_disp == NULL || s_disp->ops == NULL || s_disp->ops->draw_string == NULL || str == NULL)
        return;

    /* 按可用宽度安全截断，防止超长文本覆盖右侧滚动条 */
    uint16_t limit_x = s_disp->cfg.width;
    if (s_disp->cfg.scroll_width > 0U && limit_x > s_disp->cfg.scroll_width + 1U)
        limit_x = (uint16_t)(limit_x - s_disp->cfg.scroll_width - 1U);

    if (x >= (int)limit_x || s_disp->cfg.font_width == 0U)
        return;

    size_t max_chars = (size_t)((limit_x - (uint16_t)x) / s_disp->cfg.font_width);
    if (max_chars == 0U)
        return;

    size_t len = strlen(str);
    if (len <= max_chars)
    {
        s_disp->ops->draw_string(s_disp->ctx, (int16_t)x, (int16_t)y, str);
    }
    else
    {
        char clipped[40];
        if (max_chars >= sizeof(clipped))
            max_chars = sizeof(clipped) - 1U;
        memcpy(clipped, str, max_chars);
        clipped[max_chars] = '\0';
        s_disp->ops->draw_string(s_disp->ctx, (int16_t)x, (int16_t)y, clipped);
    }
}

void menu_hal_draw_cursor(int x, int y, int w, int h, int cursor_type)
{
    if (s_disp == NULL || s_disp->ops == NULL || s_disp->ops->draw_cursor == NULL)
        return;

    uint16_t max_w = s_disp->cfg.width;
    if (s_disp->cfg.scroll_width > 0U && max_w > s_disp->cfg.scroll_width + 1U)
        max_w = (uint16_t)(max_w - s_disp->cfg.scroll_width - 1U);

    int16_t  draw_x = (cursor_type == MENU_CURSOR_TYPE_NORMAL) ? 0 : (int16_t)x;
    uint16_t draw_w = (cursor_type == MENU_CURSOR_TYPE_NORMAL) ? max_w : (uint16_t)w;

    if (draw_x < 0) draw_x = 0;
    if ((uint16_t)draw_x + draw_w > max_w)
        draw_w = ((uint16_t)draw_x < max_w) ? (uint16_t)(max_w - (uint16_t)draw_x) : 0U;

    if (draw_w > 0U && h > 0)
        s_disp->ops->draw_cursor(s_disp->ctx, draw_x, (int16_t)y, draw_w, (uint16_t)h, cursor_type);
}

void menu_hal_draw_scroll(int numerator, int denominator)
{
    if (s_disp == NULL || s_disp->ops == NULL || s_disp->ops->draw_rect == NULL)
        return;

    uint8_t sw = s_disp->cfg.scroll_width;
    if (sw == 0U || denominator <= 0)
        return;

    if (numerator < 1) numerator = 1;
    if (numerator > denominator) numerator = denominator;

    int16_t  track_x = (int16_t)(s_disp->cfg.width - sw);
    int16_t  track_y = (int16_t)s_disp->cfg.menu_y;
    uint16_t track_h = s_disp->cfg.menu_height;
    if (track_h == 0U)
        return;

    s_disp->ops->draw_rect(s_disp->ctx, track_x, track_y, sw, track_h, false);

    uint16_t bar_y1 = (uint16_t)(track_y + ((uint32_t)track_h * (uint32_t)(numerator - 1) / (uint32_t)denominator));
    uint16_t bar_y2 = (uint16_t)(track_y + ((uint32_t)track_h * (uint32_t)numerator / (uint32_t)denominator));
    uint16_t bar_h  = (bar_y2 > bar_y1) ? (uint16_t)(bar_y2 - bar_y1) : 1U;
    if (bar_h < 2U && track_h >= 2U)
        bar_h = 2U;
    if (bar_y1 + bar_h > (uint16_t)(track_y + track_h))
        bar_y1 = (uint16_t)(track_y + track_h - bar_h);

    s_disp->ops->draw_rect(s_disp->ctx, track_x, (int16_t)bar_y1, sw, bar_h, true);
}

/* ========================================================================== */
/* 可选内置适配器：SSD1306 128x64 单色 OLED                                   */
/* ========================================================================== */
#if MENU_HAL_ENABLE_OLED

static void oled_adapter_clear(void *ctx)
{
    OLED_Clear((OLED_Device *)ctx);
}

static void oled_adapter_clear_area(void *ctx, int16_t x, int16_t y, uint16_t w, uint16_t h)
{
    OLED_Device *dev = (OLED_Device *)ctx;
    int16_t x0 = (x < 0) ? 0 : x;
    int16_t y0 = (y < 0) ? 0 : y;
    int16_t x1 = (int16_t)(x + (int16_t)w);
    int16_t y1 = (int16_t)(y + (int16_t)h);

    if (x1 > 128) x1 = 128;
    if (y1 > 64)  y1 = 64;
    if (x0 >= x1 || y0 >= y1) return;

    for (int16_t py = y0; py < y1; py++)
    {
        uint8_t page = (uint8_t)(py / 8);
        uint8_t mask = (uint8_t)~(1U << (py % 8));
        for (int16_t px = x0; px < x1; px++)
        {
            dev->DisplayBuf[page][px] &= mask;
        }
    }
}

static void oled_adapter_draw_string(void *ctx, int16_t x, int16_t y, const char *str)
{
    OLED_ShowString((OLED_Device *)ctx, x, y, (char *)str, OLED_8X16);
}

static void oled_adapter_draw_cursor(void *ctx, int16_t x, int16_t y, uint16_t w, uint16_t h, int cursor_type)
{
    (void)cursor_type;
    OLED_ReverseArea((OLED_Device *)ctx, x, y, (uint8_t)w, (uint8_t)h);
}

static void oled_adapter_draw_rect(void *ctx, int16_t x, int16_t y, uint16_t w, uint16_t h, bool filled)
{
    OLED_DrawRectangle((OLED_Device *)ctx, x, y, (uint8_t)w, (uint8_t)h,
                       filled ? OLED_FILLED : OLED_UNFILLED);
}

/* 影子显存：用于逐页逐列差分刷新，只通过 I2C 发送实际变化的像素区间 */
static uint8_t s_oled_shadow[8][128];
static bool    s_oled_shadow_valid = false;

static void oled_adapter_flush(void *ctx)
{
    OLED_Device *dev = (OLED_Device *)ctx;
    OLED_Update(dev);
    memcpy(s_oled_shadow, dev->DisplayBuf, sizeof(s_oled_shadow));
    s_oled_shadow_valid = true;
}

static void oled_adapter_flush_area(void *ctx, int16_t x, int16_t y, uint16_t w, uint16_t h)
{
    OLED_Device *dev = (OLED_Device *)ctx;
    if (!s_oled_shadow_valid)
    {
        oled_adapter_flush(ctx);
        return;
    }

    int16_t x0 = (x < 0) ? 0 : x;
    int16_t y0 = (y < 0) ? 0 : y;
    int16_t x1 = (int16_t)(x + (int16_t)w);
    int16_t y1 = (int16_t)(y + (int16_t)h);
    if (x1 > 128) x1 = 128;
    if (y1 > 64)  y1 = 64;
    if (x0 >= x1 || y0 >= y1) return;

    int16_t page0 = y0 / 8;
    int16_t page1 = (y1 - 1) / 8;

    for (int16_t p = page0; p <= page1; p++)
    {
        int16_t col_min = -1;
        int16_t col_max = -1;
        for (int16_t col = x0; col < x1; col++)
        {
            if (dev->DisplayBuf[p][col] != s_oled_shadow[p][col])
            {
                if (col_min < 0) col_min = col;
                col_max = col;
            }
        }
        if (col_min >= 0)
        {
            uint8_t span = (uint8_t)(col_max - col_min + 1);
            OLED_UpdateArea(dev, col_min, (int16_t)(p * 8), span, 8);
            memcpy(&s_oled_shadow[p][col_min], &dev->DisplayBuf[p][col_min], span);
        }
    }
}

static const MenuDisplayOps s_oled_ops = {
    .clear       = oled_adapter_clear,
    .clear_area  = oled_adapter_clear_area,
    .draw_string = oled_adapter_draw_string,
    .draw_cursor = oled_adapter_draw_cursor,
    .draw_rect   = oled_adapter_draw_rect,
    .flush       = oled_adapter_flush,
    .flush_area  = oled_adapter_flush_area,
};

static MenuDisplay s_oled_display = {
    .ctx = &g_oled,
    .cfg = {
        .width         = 128,
        .height        = 64,
        .menu_y        = 0,
        .menu_height   = 64,
        .item_height   = 16,
        .item_x_offset = 4,
        .font_width    = 8,
        .font_height   = 16,
        .scroll_width  = 2,
        .wrap_scroll   = false,
        .anim_speed    = 1.0f,
    },
    .ops = &s_oled_ops,
};

void menu_hal_init_oled(void *oled_dev)
{
    s_oled_display.ctx  = (oled_dev != NULL) ? oled_dev : (void *)&g_oled;
    s_oled_shadow_valid = false;
    menu_hal_bind(&s_oled_display);
}

void menu_hal_init(void)
{
    menu_hal_init_oled(&g_oled);
}

#endif /* MENU_HAL_ENABLE_OLED */
