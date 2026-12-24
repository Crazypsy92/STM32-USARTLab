/*
    Author:     Adam (original free_menu V4.0.0, MIT License)
    Enhanced:   Multi-display MenuDisplay HAL + Declarative Widget Engine
*/

#include "free_menu.h"

Menu *hmenu = NULL;

/* ===================== 内部状态结构体 ===================== */
typedef struct
{
    int     item_smooth;
    int16_t ibase_prev;
    int     cursor_x;
    int     cursor_y;
    int     cursor_w;
    int     cursor_h;
} MenuAnimState;

static MenuAnimState s_anim      = {0, -1, 0, 0, 0, 0};
static bool          s_editing   = false;
static bool          s_dirty     = true;
static uint8_t       s_edit_col  = 0;
static uint8_t       s_edit_len  = 0;
static char          s_line_buf[40];

/* ===================== 编辑草稿（确认后才生效） =====================
 * 进入编辑态时把当前值快照到 s_edit_draft，滚轮只改草稿不调 on_change；
 * 退出编辑态（ENTER/BACK）时把草稿写回 *val 并触发 on_change。
 * 这样 Test/CAN Mode/Anim/Brightness 等所有 INT/ENUM 控件都变成“滚到目标值按确认才生效”。
 */
static int32_t       s_edit_draft     = 0;       /**< 当前编辑项的草稿值 */
static bool          s_edit_draft_dirty = false; /**< 草稿相对原始值是否被改过 */
static int32_t       s_edit_orig_val  = 0;       /**< 进入编辑态时的原始值（用于判断是否有改动） */

static void menu_anim_reset(void)
{
    s_anim.item_smooth = 0;
    s_anim.ibase_prev  = -1;
}

/* ===================== 动态获取当前屏幕配置 ===================== */
static MenuDisplayConfig menu_get_cfg(void)
{
    const MenuDisplay *disp = menu_hal_get_display();
    if (disp != NULL)
        return disp->cfg;

    MenuDisplayConfig fallback = {
        .width         = MENU_PANEL_WIDTH,
        .height        = MENU_PANEL_HEIGHT,
        .menu_y        = 0,
        .menu_height   = MENU_PANEL_HEIGHT,
        .item_height   = MENU_ITEM_HEIGHT,
        .item_x_offset = MENU_ITEM_XOFFSET,
        .font_width    = MENU_FONT_WIDTH,
        .font_height   = MENU_FONT_HEIGHT,
        .scroll_width  = 2,
        .wrap_scroll   = false,
        .anim_speed    = MENU_ANIMATION_SPEED,
    };
    return fallback;
}

static uint8_t menu_calc_cols(const MenuDisplayConfig *cfg)
{
    uint16_t usable_w = cfg->width;
    if (cfg->scroll_width > 0U && usable_w > cfg->scroll_width + 1U)
        usable_w = (uint16_t)(usable_w - cfg->scroll_width - 1U);
    if (usable_w > cfg->item_x_offset)
        usable_w = (uint16_t)(usable_w - cfg->item_x_offset);

    uint8_t fw = (cfg->font_width > 0U) ? cfg->font_width : 8U;
    uint8_t cols = (uint8_t)(usable_w / fw);
    if (cols >= sizeof(s_line_buf))
        cols = (uint8_t)(sizeof(s_line_buf) - 1U);
    return (cols > 0U) ? cols : 1U;
}

static int menu_calc_center_x(const MenuDisplayConfig *cfg, const char *str)
{
    int usable_w = (int)cfg->width - (int)cfg->scroll_width;
    int text_w   = (int)strlen(str) * (int)cfg->font_width;
    int x        = (usable_w - text_w) / 2;
    return (x > 0) ? x : 0;
}

static int menu_calc_item_y(const MenuDisplayConfig *cfg, int row_index)
{
    return (int)cfg->menu_y
         + row_index * (int)cfg->item_height
         + (((int)cfg->item_height - (int)cfg->font_height) / 2);
}

static bool smooth_transition(int *value, int target, float speed)
{
    int diff = target - *value;
    if (diff == 0)
        return false;

    if (speed >= 1.0f || speed <= 0.0f || (diff >= -1 && diff <= 1))
    {
        *value = target;
        return false;
    }

    int step = (int)(diff * speed);
    if (step == 0) step = (diff > 0) ? 1 : -1;
    *value += step;
    return (*value != target);
}

/** @brief 组合左对齐标签 + 右对齐值文本（自动适配不同屏幕宽度） */
static char *format_lr_line(const MenuDisplayConfig *cfg, const char *left, const char *right,
                            bool record_edit_span)
{
    uint8_t cols = menu_calc_cols(cfg);
    memset(s_line_buf, ' ', cols);
    s_line_buf[cols] = '\0';

    size_t l_len = (left != NULL) ? strlen(left) : 0U;
    size_t r_len = (right != NULL) ? strlen(right) : 0U;

    if (r_len > cols) r_len = cols;
    size_t r_pos = cols - r_len;

    /* 给左右之间留至少 1 个空格间距 */
    size_t l_max = (r_len > 0U && r_pos > 0U) ? (r_pos - 1U) : cols;
    if (l_len > l_max) l_len = l_max;

    if (l_len > 0U) memcpy(s_line_buf, left, l_len);
    if (r_len > 0U) memcpy(s_line_buf + r_pos, right, r_len);

    if (record_edit_span)
    {
        s_edit_col = (uint8_t)r_pos;
        s_edit_len = (uint8_t)r_len;
    }
    return s_line_buf;
}

/* ===================== 核心初始化与事件处理 ===================== */

void menu_init(Menu *menu, void *items, MenuItemHandler item_cb)
{
    if (menu == NULL) return;

    MenuDisplayConfig cfg = menu_get_cfg();
    uint8_t item_h = (cfg.item_height > 0U) ? cfg.item_height : 16U;

    menu->items = items;
    menu->item_cb = item_cb;
    menu->item_count = (int16_t)(intptr_t)menu->item_cb(menu->items, 1, MENU_ITEM_CMD_COUNT);

    menu->item_index = 0;
    menu->cursor_index = 0;

    menu->cursor_limit = (int8_t)(cfg.menu_height / item_h);
    if (menu->cursor_limit < 1)
        menu->cursor_limit = 1;
    if (menu->cursor_limit > menu->item_count)
        menu->cursor_limit = (int8_t)menu->item_count;

    menu_event_wheel(menu, 1);
}

void menu_init_widgets(Menu *menu, MenuItem *items)
{
    menu_init(menu, items, menu_item_handler_widget);
}

static void menu_edit_step(Menu *menu, int dir)
{
    if (menu == NULL || menu->item_cb != menu_item_handler_widget) return;

    MenuItem *items = (MenuItem *)menu->items;
    MenuItem *it    = &items[menu->item_index];
    if (it->type == MENU_WIDGET_INT && it->u.num.val != NULL)
    {
        int32_t next = s_edit_draft + (int32_t)dir * it->u.num.step;
        if (next < it->u.num.min) next = it->u.num.min;
        if (next > it->u.num.max) next = it->u.num.max;
        if (next != s_edit_draft)
        {
            s_edit_draft = next;
            s_edit_draft_dirty = (next != s_edit_orig_val);
            s_dirty = true;
        }
    }
    else if (it->type == MENU_WIDGET_ENUM && it->u.choice.val != NULL && it->u.choice.count > 0U)
    {
        int32_t cnt  = (int32_t)it->u.choice.count;
        int32_t next = (s_edit_draft + dir) % cnt;
        if (next < 0) next += cnt;
        if (next != s_edit_draft)
        {
            s_edit_draft = next;
            s_edit_draft_dirty = (next != s_edit_orig_val);
            s_dirty = true;
        }
    }
}

/**
 * @brief 进入编辑态时调用：把当前 *val 快照到草稿。
 */
static void menu_edit_enter_snapshot(Menu *menu)
{
    if (menu == NULL || menu->item_cb != menu_item_handler_widget) return;

    MenuItem *items = (MenuItem *)menu->items;
    MenuItem *it    = &items[menu->item_index];

    s_edit_draft_dirty = false;
    if (it->type == MENU_WIDGET_INT && it->u.num.val != NULL)
    {
        s_edit_draft     = *it->u.num.val;
        s_edit_orig_val  = *it->u.num.val;
    }
    else if (it->type == MENU_WIDGET_ENUM && it->u.choice.val != NULL)
    {
        s_edit_draft     = *it->u.choice.val;
        s_edit_orig_val  = *it->u.choice.val;
    }
}

/**
 * @brief 退出编辑态时调用：把草稿写回 *val 并在有改动时触发 on_change。
 * @return 1=应用了新值，0=草稿与原值一致未触发回调。
 */
static uint8_t menu_edit_commit_draft(Menu *menu)
{
    if (menu == NULL || menu->item_cb != menu_item_handler_widget) return 0U;

    MenuItem *items = (MenuItem *)menu->items;
    MenuItem *it    = &items[menu->item_index];

    if (!s_edit_draft_dirty)
    {
        return 0U;   /* 草稿与原值一致，无需回调 */
    }

    if (it->type == MENU_WIDGET_INT && it->u.num.val != NULL)
    {
        *it->u.num.val = s_edit_draft;
        if (it->u.num.on_change) it->u.num.on_change(s_edit_draft);
        return 1U;
    }
    if (it->type == MENU_WIDGET_ENUM && it->u.choice.val != NULL)
    {
        *it->u.choice.val = s_edit_draft;
        if (it->u.choice.on_change) it->u.choice.on_change(s_edit_draft);
        return 1U;
    }
    return 0U;
}

void menu_event_inject(Menu *menu, uint32_t event)
{
    if (menu == NULL) return;

    /* 编辑态拦截滚轮与返回事件 */
    if (s_editing)
    {
        switch (event)
        {
        case MENU_EVENT_WHEEL_UP:
            menu_edit_step(menu, -1);
            return;
        case MENU_EVENT_WHEEL_DOWN:
            menu_edit_step(menu, +1);
            return;
        case MENU_EVENT_ENTER:
        case MENU_EVENT_BACK:
            /* 退出编辑态：把草稿写回 *val 并触发 on_change */
            menu_edit_commit_draft(menu);
            s_editing = false;
            s_dirty   = true;
            return;
        default:
            return;
        }
    }

    switch (event)
    {
    case MENU_EVENT_ENTER:
        if (menu->item_index < MENU_TITLE || menu->item_index >= menu->item_count)
            menu->item_cb(menu->items, 0, MENU_ITEM_CMD_BACK);
        else
            menu->item_cb(menu->items, menu->item_index, MENU_ITEM_CMD_ENTER);
        s_dirty = true;
        break;

    case MENU_EVENT_BACK:
        menu->item_cb(menu->items, 0, MENU_ITEM_CMD_BACK);
        s_dirty = true;
        break;

    case MENU_EVENT_WHEEL_UP:
        menu_event_wheel(menu, -1);
        break;

    case MENU_EVENT_WHEEL_DOWN:
        menu_event_wheel(menu, +1);
        break;

    default:
        break;
    }
}

void menu_event_wheel(Menu *menu, int wheel)
{
    if (menu == NULL || menu->item_count <= 0) return;

    MenuDisplayConfig cfg = menu_get_cfg();
    int16_t old_item   = menu->item_index;
    int8_t  old_cursor = menu->cursor_index;

    menu->item_index   += (int16_t)wheel;
    menu->cursor_index += (int8_t)wheel;

    if (cfg.wrap_scroll && menu->item_count > MENU_TITLE)
    {
        /* 子菜单允许循环经过第 0 行 "<<" 标题以便单击返回；顶层菜单仅在内容项间循环 */
        int16_t first_idx = (menu->next != NULL) ? 0 : MENU_TITLE;
        if (menu->item_index >= menu->item_count)
        {
            menu->item_index   = first_idx;
            menu->cursor_index = (int8_t)first_idx;
        }
        else if (menu->item_index < first_idx)
        {
            menu->item_index   = (int16_t)(menu->item_count - 1);
            menu->cursor_index = (int8_t)(menu->cursor_limit - 1);
        }
    }
    else
    {
        if (menu->item_index >= menu->item_count)
            menu->item_index = (int16_t)(menu->item_count - 1);
        else if (menu->item_index < MENU_TITLE)
            menu->item_index = (menu->cursor_index < MENU_TITLE) ? 0 : MENU_TITLE;
    }

    if (menu->cursor_index >= menu->cursor_limit)
        menu->cursor_index = (int8_t)(menu->cursor_limit - 1);
    else if (menu->cursor_index < MENU_TITLE)
        menu->cursor_index = MENU_TITLE;

    if (menu->cursor_index > menu->item_index)
        menu->cursor_index = (int8_t)menu->item_index;

    if (menu->item_index != old_item || menu->cursor_index != old_cursor)
        s_dirty = true;
}

/* ===================== 渲染与动画 ===================== */

static bool menu_show_items(Menu *menu, const MenuDisplayConfig *cfg)
{
    if (menu == NULL) return false;

    int16_t ibase, inum, icnt;

    inum  = MENU_TITLE;
    ibase = (int16_t)(menu->item_index - menu->cursor_index);
    if (ibase < 0)
    {
        ibase = 0;
        menu->cursor_index = (int8_t)menu->item_index;
    }
    icnt = (ibase + menu->cursor_limit > menu->item_count)
           ? (int16_t)(menu->item_count - ibase)
           : (int16_t)menu->cursor_limit;

    if (ibase != s_anim.ibase_prev)
    {
        if (s_anim.ibase_prev >= 0 && cfg->anim_speed < 1.0f)
            s_anim.item_smooth = (ibase - s_anim.ibase_prev) > 0 ? (int)cfg->item_height : -(int)cfg->item_height;
        else
            s_anim.item_smooth = 0;
        s_anim.ibase_prev = ibase;
    }

    bool animating = smooth_transition(&s_anim.item_smooth, 0, cfg->anim_speed);

    if (s_anim.item_smooth != 0)
    {
        if (s_anim.item_smooth < 0) inum++;
        else                        icnt--;
    }

    while (inum < icnt)
    {
        char *name = (char *)menu->item_cb(menu->items, ibase + inum, MENU_ITEM_CMD_NAME);

        if (ibase + inum == menu->item_index)
            menu->cursor_width = (int16_t)(strlen(name) * cfg->font_width + cfg->item_x_offset * 2);

        menu_hal_draw_string(cfg->item_x_offset, menu_calc_item_y(cfg, inum) + s_anim.item_smooth, name);
        inum++;
    }

    if (MENU_TITLE)
    {
        char *name = (char *)menu->item_cb(menu->items, 0, MENU_ITEM_CMD_NAME);
        menu_hal_draw_string(menu_calc_center_x(cfg, name), menu_calc_item_y(cfg, 0), name);
        if (menu->cursor_index == 0)
            menu_hal_draw_string(0, menu_calc_item_y(cfg, 0), "<<");
    }

    return animating;
}

static bool menu_show_cursor(int x, int y, int w, int h, int cursor_style, float speed)
{
    bool a1 = smooth_transition(&s_anim.cursor_x, x, speed);
    bool a2 = smooth_transition(&s_anim.cursor_y, y, speed);
    bool a3 = smooth_transition(&s_anim.cursor_w, w, speed);
    s_anim.cursor_h = h;

    menu_hal_draw_cursor(s_anim.cursor_x, s_anim.cursor_y, s_anim.cursor_w, s_anim.cursor_h, cursor_style);
    return (a1 || a2 || a3);
}

Menu *menu_show(Menu *menu)
{
    if (menu == NULL) return hmenu;

    MenuDisplayConfig cfg = menu_get_cfg();
    int scroll_den = (menu->item_count > 1) ? (menu->item_count - 1) : 1;

    bool a1 = menu_show_items(menu, &cfg);
    bool a2 = menu_show_cursor(0,
                               (int)cfg.menu_y + menu->cursor_index * (int)cfg.item_height,
                               (MENU_TITLE && menu->item_index == 0) ? (int)cfg.width : menu->cursor_width,
                               (int)cfg.item_height,
                               MENU_CURSOR_TYPE_NORMAL,
                               cfg.anim_speed);

    menu_hal_draw_scroll(menu->item_index > 1 ? menu->item_index : 1, scroll_den);
    if (a1 || a2) s_dirty = true;

    return hmenu;
}

Menu *menu_show_edit_cursor(Menu *menu, int edit_offset, int edit_w)
{
    if (menu == NULL) return hmenu;

    MenuDisplayConfig cfg = menu_get_cfg();
    int scroll_den = (menu->item_count > 1) ? (menu->item_count - 1) : 1;

    bool a1 = menu_show_items(menu, &cfg);
    bool a2 = menu_show_cursor((int)cfg.item_x_offset + edit_offset * (int)cfg.font_width,
                               (int)cfg.menu_y + menu->cursor_index * (int)cfg.item_height,
                               (MENU_TITLE && menu->item_index == 0) ? (int)cfg.width : edit_w * (int)cfg.font_width,
                               (int)cfg.item_height,
                               MENU_CURSOR_TYPE_EDIT,
                               cfg.anim_speed);

    menu_hal_draw_scroll(menu->item_index > 1 ? menu->item_index : 1, scroll_den);
    if (a1 || a2) s_dirty = true;

    return hmenu;
}

void menu_render(void)
{
    if (hmenu == NULL) return;

    const MenuDisplay *disp = menu_hal_get_display();
    MenuDisplayConfig  cfg  = menu_get_cfg();

    s_dirty = false;
    menu_hal_clear_area(0, (int16_t)cfg.menu_y, cfg.width, cfg.menu_height);

    if (s_editing && hmenu->item_cb == menu_item_handler_widget)
    {
        /* 先格式化当前选中项以获得精确右侧编辑列范围 */
        (void)menu_item_handler_widget(hmenu->items, hmenu->item_index, MENU_ITEM_CMD_NAME);
        menu_show_edit_cursor(hmenu, s_edit_col, s_edit_len);
    }
    else
    {
        menu_show(hmenu);
    }

    if (disp != NULL)
        menu_hal_flush_area(0, (int16_t)cfg.menu_y, cfg.width, cfg.menu_height);
}

bool menu_is_editing(void) { return s_editing; }
bool menu_is_dirty(void)   { return s_dirty; }
void menu_mark_dirty(void) { s_dirty = true; }

void menu_select_item(Menu *menu, int item_index)
{
    if (menu == NULL) return;
    menu->item_index = 0;
    menu_event_wheel(menu, item_index);
}

void menu_set_focus(Menu *menu)
{
    s_editing = false;
    s_dirty   = true;
    menu_anim_reset();

    if (menu == NULL)
    {
        hmenu = NULL;
        return;
    }

    Menu *p = hmenu;
    while (p)
    {
        if (p == menu) break;
        p = p->next;
    }
    if (p == NULL)
        menu->next = hmenu;
    hmenu = menu;
}

void menu_back_focus(void)
{
    s_editing = false;
    s_dirty   = true;
    menu_anim_reset();
    if (hmenu)
        hmenu = hmenu->next;
}

/* ===================== 声明式标准控件处理器 ===================== */

void *menu_item_handler_widget(void *items_, int index, int cmd)
{
    MenuItem *items = (MenuItem *)items_;
    if (items == NULL || index < 0) return "null";

    switch (cmd)
    {
    case MENU_ITEM_CMD_COUNT:
    {
        int count = 0;
        while (items[count].type != MENU_WIDGET_END) count++;
        return (void *)(intptr_t)count;
    }

    case MENU_ITEM_CMD_BACK:
        menu_back_focus();
        return NULL;

    case MENU_ITEM_CMD_ENTER:
    {
        MenuItem *it = &items[index];
        switch (it->type)
        {
        case MENU_WIDGET_TITLE:
            if (hmenu && hmenu->next != NULL)
                menu_back_focus();
            break;

        case MENU_WIDGET_SUBMENU:
            if (it->u.submenu.target != NULL)
                menu_set_focus(it->u.submenu.target);
            break;

        case MENU_WIDGET_ACTION:
            if (it->u.action.cb != NULL)
                it->u.action.cb();
            break;

        case MENU_WIDGET_TOGGLE:
            if (it->u.toggle.val != NULL)
            {
                *it->u.toggle.val = !(*it->u.toggle.val);
                if (it->u.toggle.on_change)
                    it->u.toggle.on_change(*it->u.toggle.val);
            }
            break;

        case MENU_WIDGET_INT:
        case MENU_WIDGET_ENUM:
            /* 进入编辑态：把当前值快照到草稿，滚轮只改草稿不立刻回调 */
            s_editing = true;
            menu_edit_enter_snapshot(hmenu);
            break;

        case MENU_WIDGET_VALUE:
            if (it->u.value.on_enter != NULL)
                it->u.value.on_enter();
            break;

        case MENU_WIDGET_DYNTEXT:
            if (it->u.dyn.on_enter != NULL)
                it->u.dyn.on_enter();
            break;

        default:
            break;
        }
        return NULL;
    }

    case MENU_ITEM_CMD_NAME:
    {
        MenuItem         *it  = &items[index];
        MenuDisplayConfig cfg = menu_get_cfg();
        char val_buf[16];
        bool is_cur_edit = (s_editing && hmenu != NULL && hmenu->items == items_ && hmenu->item_index == index);

        switch (it->type)
        {
        case MENU_WIDGET_TITLE:
            return (void *)(it->label ? it->label : "");

        case MENU_WIDGET_SUBMENU:
            return format_lr_line(&cfg, it->label, ">", false);

        case MENU_WIDGET_ACTION:
            return format_lr_line(&cfg, it->label, "", false);

        case MENU_WIDGET_TOGGLE:
        {
            bool v = (it->u.toggle.val != NULL) ? *it->u.toggle.val : false;
            return format_lr_line(&cfg, it->label, v ? "[ON ]" : "[OFF]", false);
        }

        case MENU_WIDGET_INT:
        {
            /* 编辑态下显示草稿值（滚轮改的是草稿，不是 *val） */
            int32_t v = (it->u.num.val != NULL)
                            ? (is_cur_edit ? s_edit_draft : *it->u.num.val)
                            : 0;
            if (is_cur_edit)
                snprintf(val_buf, sizeof(val_buf), "<%ld>", (long)v);
            else
                snprintf(val_buf, sizeof(val_buf), "%ld", (long)v);
            return format_lr_line(&cfg, it->label, val_buf, is_cur_edit);
        }

        case MENU_WIDGET_ENUM:
        {
            const char *opt = "?";
            /* 编辑态下用草稿索引查选项字符串 */
            int32_t idx = (it->u.choice.val != NULL)
                              ? (is_cur_edit ? s_edit_draft : *it->u.choice.val)
                              : 0;
            if (it->u.choice.options != NULL && it->u.choice.count > 0U)
            {
                if (idx >= 0 && idx < (int32_t)it->u.choice.count)
                    opt = it->u.choice.options[idx];
            }
            if (is_cur_edit)
                snprintf(val_buf, sizeof(val_buf), "<%s>", opt);
            else
                snprintf(val_buf, sizeof(val_buf), "%s", opt);
            return format_lr_line(&cfg, it->label, val_buf, is_cur_edit);
        }

        case MENU_WIDGET_VALUE:
        {
            int32_t v = (it->u.value.getter != NULL) ? it->u.value.getter() : 0;
            const char *unit = (it->u.value.unit != NULL) ? it->u.value.unit : "";
            snprintf(val_buf, sizeof(val_buf), "%ld%s", (long)v, unit);
            return format_lr_line(&cfg, it->label, val_buf, false);
        }

        case MENU_WIDGET_TEXT:
            return format_lr_line(&cfg, it->label, it->u.info.text ? it->u.info.text : "", false);

        case MENU_WIDGET_DYNTEXT:
        {
            const char *txt = (it->u.dyn.get_text != NULL) ? it->u.dyn.get_text() : "";
            return format_lr_line(&cfg, it->label, txt ? txt : "", false);
        }

        default:
            return "";
        }
    }

    default:
        return NULL;
    }
}

/* ===================== 兼容原有内置项处理器 ===================== */

void *menu_item_handler_func(void *items_, int index, int cmd)
{
    MenuItemTypeFunc *items = (MenuItemTypeFunc *)items_;
    if (items == NULL || index < 0) return "null";

    void *ret = NULL;
    switch (cmd)
    {
    case MENU_ITEM_CMD_NAME:
        ret = items[index](false);
        break;
    case MENU_ITEM_CMD_ENTER:
        if (index == 0) menu_back_focus();
        else            items[index](true);
        break;
    case MENU_ITEM_CMD_BACK:
        menu_back_focus();
        break;
    case MENU_ITEM_CMD_COUNT:
    {
        int count = 0;
        while (items[count]) count++;
        ret = (void *)(intptr_t)count;
        break;
    }
    }
    return ret;
}

void *menu_item_handler_stru(void *items_, int index, int cmd)
{
    MenuItemTypeStru *items = (MenuItemTypeStru *)items_;
    if (items == NULL || index < 0) return "null";

    void *ret = NULL;
    switch (cmd)
    {
    case MENU_ITEM_CMD_NAME:
        ret = items[index].name;
        break;
    case MENU_ITEM_CMD_ENTER:
        if (items[index].func) items[index].func();
        break;
    case MENU_ITEM_CMD_BACK:
        menu_back_focus();
        break;
    case MENU_ITEM_CMD_COUNT:
    {
        int count = 0;
        while (items[count].name) count++;
        ret = (void *)(intptr_t)count;
        break;
    }
    }
    return ret;
}

void *menu_item_handler_list(void *items_, int index, int cmd)
{
    volatile MenuItemTypeList *items = (MenuItemTypeList *)items_;
    if (items == NULL || index < 0) return "null";

    void *ret = NULL;
    switch (cmd)
    {
    case MENU_ITEM_CMD_NAME:
        while (items && index--) items = items->next;
        ret = items ? items->name : "null";
        break;
    case MENU_ITEM_CMD_ENTER:
        while (items && index--) items = items->next;
        if (items && items->func) items->func();
        break;
    case MENU_ITEM_CMD_BACK:
        menu_back_focus();
        break;
    case MENU_ITEM_CMD_COUNT:
    {
        int count = 0;
        while (items) { items = items->next; count++; }
        ret = (void *)(intptr_t)count;
        break;
    }
    }
    return ret;
}

void *menu_item_handler_char(void *items_, int index, int cmd)
{
    char **items = (char **)items_;
    if (items == NULL || index < 0) return "null";

    void *ret = NULL;
    switch (cmd)
    {
    case MENU_ITEM_CMD_NAME:
        ret = items[index];
        break;
    case MENU_ITEM_CMD_ENTER:
        break;
    case MENU_ITEM_CMD_BACK:
        menu_back_focus();
        break;
    case MENU_ITEM_CMD_COUNT:
    {
        int count = 0;
        while (items[count]) count++;
        ret = (void *)(intptr_t)count;
        break;
    }
    }
    return ret;
}

void menu_item_list_add(Menu *menu, char *name, void (*func)(void))
{
    if (menu == NULL) return;
    MenuItemTypeList *item = (MenuItemTypeList *)malloc(sizeof(MenuItemTypeList));
    if (item == NULL) return;
    item->name = name;
    item->func = func;
    item->next = NULL;

    MenuItemTypeList *p = (MenuItemTypeList *)menu->items;
    if (p == NULL)
        menu->items = item;
    else
    {
        while (p->next) p = p->next;
        p->next = item;
    }

    menu_init(menu, menu->items, menu_item_handler_list);
}
