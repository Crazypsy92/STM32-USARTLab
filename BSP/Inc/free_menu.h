/*
    Author:     Adam (original free_menu V4.0.0, MIT License)
    Enhanced:   Multi-display MenuDisplay HAL + Declarative Widget Engine
*/

#ifndef _FREE_MENU_H_
#define _FREE_MENU_H_

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>

#include "menu_hal.h"

/* ===================== 默认布局参数（未绑定 MenuDisplay 时的回退值） ===================== */
#define MENU_PANEL_WIDTH     (128)
#define MENU_PANEL_HEIGHT    (64)
#define MENU_ITEM_XOFFSET    (4)
#define MENU_ITEM_HEIGHT     (16)
#define MENU_FONT_WIDTH      (8)
#define MENU_FONT_HEIGHT     (16)
#define MENU_ANIMATION_SPEED (1.0f)
#define MENU_TITLE           (1)

/* ===================== 菜单事件 ===================== */
#define MENU_EVENT_ENTER      1   /**< 确认/进入/编辑 */
#define MENU_EVENT_BACK       2   /**< 返回/退出编辑 */
#define MENU_EVENT_WHEEL_UP   3   /**< 滚轮上 / 上一项 */
#define MENU_EVENT_WHEEL_DOWN 4   /**< 滚轮下 / 下一项 */

/* ===================== 菜单项命令 ===================== */
#define MENU_ITEM_CMD_NAME    0   /**< 获取名称 */
#define MENU_ITEM_CMD_ENTER   1   /**< 执行 */
#define MENU_ITEM_CMD_BACK    2   /**< 退出 */
#define MENU_ITEM_CMD_COUNT   3   /**< 获取项数 */

/* ===================== 光标类型 ===================== */
#define MENU_CURSOR_TYPE_NORMAL 0 /**< 普通选中态 */
#define MENU_CURSOR_TYPE_EDIT   1 /**< 参数编辑态 */
#define MENU_CURSOR_TYPE_NONE   2 /**< 无光标 */

/* ===================== 基础数据结构 ===================== */

typedef void *(*MenuItemHandler)(void *items, int index, int cmd);
typedef char *(*MenuItemTypeFunc)(bool action);

typedef struct _MenuItemTypeStru
{
    char *name;
    void (*func)(void);
} MenuItemTypeStru;

typedef struct _MenuItemTypeList
{
    struct _MenuItemTypeList *next;
    char *name;
    void (*func)(void);
} MenuItemTypeList;

typedef struct _Menu
{
    struct _Menu   *next;          /**< 上一级菜单（焦点栈） */
    void           *items;         /**< 项数组 */
    MenuItemHandler item_cb;       /**< 项处理回调 */

    int16_t         item_count;    /**< 项总数 */
    int16_t         item_index;    /**< 当前选中项 */

    int16_t         cursor_width;  /**< 光标宽度 */
    int8_t          cursor_limit;  /**< 可见行数 */
    int8_t          cursor_index;  /**< 光标在屏幕上的行号 */
} Menu;

/* ===================== 声明式标准控件（推荐用法） ===================== */

typedef enum
{
    MENU_WIDGET_END = 0,  /**< 结束哨兵 */
    MENU_WIDGET_TITLE,    /**< 菜单标题（第 0 项） */
    MENU_WIDGET_SUBMENU,  /**< 跳转子菜单 */
    MENU_WIDGET_ACTION,   /**< 执行动作回调 */
    MENU_WIDGET_TOGGLE,   /**< 布尔开关（绑定 bool*） */
    MENU_WIDGET_INT,      /**< 整数调节（绑定 int32_t*，内置编辑态） */
    MENU_WIDGET_ENUM,     /**< 枚举选择（绑定 int32_t* + 字符串表） */
    MENU_WIDGET_VALUE,    /**< 只读实时监控值（getter 回调） */
    MENU_WIDGET_TEXT,     /**< 静态信息行（左标签 + 右数值文本） */
    MENU_WIDGET_DYNTEXT,  /**< 动态文本行（右文本由回调生成，可附单击动作） */
} MenuWidgetType;

typedef struct _MenuItem
{
    MenuWidgetType type;
    const char    *label;
    union
    {
        struct { Menu *target; } submenu;
        struct { void (*cb)(void); } action;
        struct { bool *val; void (*on_change)(bool val); } toggle;
        struct { int32_t *val; int32_t min; int32_t max; int32_t step; void (*on_change)(int32_t val); } num;
        struct { int32_t *val; const char *const *options; uint8_t count; void (*on_change)(int32_t val); } choice;
        struct { int32_t (*getter)(void); const char *unit; void (*on_enter)(void); } value;
        struct { const char *text; } info;
        struct { const char *(*get_text)(void); void (*on_enter)(void); } dyn;
    } u;
} MenuItem;

/* 声明式控件构造宏（零胶水代码定义菜单） */
#define MENU_TITLE_ITEM(title) \
    { .type = MENU_WIDGET_TITLE, .label = (title) }

#define MENU_SUBMENU_ITEM(text, sub_ptr) \
    { .type = MENU_WIDGET_SUBMENU, .label = (text), .u.submenu = { (sub_ptr) } }

#define MENU_ACTION_ITEM(text, fn) \
    { .type = MENU_WIDGET_ACTION, .label = (text), .u.action = { (fn) } }

#define MENU_TOGGLE_ITEM(text, bool_ptr, cb) \
    { .type = MENU_WIDGET_TOGGLE, .label = (text), .u.toggle = { (bool_ptr), (cb) } }

#define MENU_INT_ITEM(text, int_ptr, min_v, max_v, step_v, cb) \
    { .type = MENU_WIDGET_INT, .label = (text), .u.num = { (int_ptr), (min_v), (max_v), (step_v), (cb) } }

#define MENU_ENUM_ITEM(text, int_ptr, opts, cnt, cb) \
    { .type = MENU_WIDGET_ENUM, .label = (text), .u.choice = { (int_ptr), (opts), (cnt), (cb) } }

#define MENU_VALUE_ITEM(text, get_fn, unit_str, enter_fn) \
    { .type = MENU_WIDGET_VALUE, .label = (text), .u.value = { (get_fn), (unit_str), (enter_fn) } }

#define MENU_TEXT_ITEM(text, val_str) \
    { .type = MENU_WIDGET_TEXT, .label = (text), .u.info = { (val_str) } }

#define MENU_DYN_ITEM(text, get_fn, enter_fn) \
    { .type = MENU_WIDGET_DYNTEXT, .label = (text), .u.dyn = { (get_fn), (enter_fn) } }

#define MENU_END_ITEM() \
    { .type = MENU_WIDGET_END, .label = NULL }

/** @brief 当前焦点菜单 */
extern Menu *hmenu;

/* ===================== 核心 API ===================== */
void  menu_init(Menu *menu, void *items, MenuItemHandler item_cb);
void  menu_init_widgets(Menu *menu, MenuItem *items);
void  menu_event_inject(Menu *menu, uint32_t event);
void  menu_event_wheel(Menu *menu, int wheel);
Menu *menu_show(Menu *menu);
Menu *menu_show_edit_cursor(Menu *menu, int edit_offset, int edit_w);
void  menu_select_item(Menu *menu, int item_index);

void  menu_set_focus(Menu *menu);
void  menu_back_focus(void);

/* 标准化状态与一站式渲染 API */
bool  menu_is_editing(void);
bool  menu_is_dirty(void);
void  menu_mark_dirty(void);
void  menu_render(void);

#define menu_get_focus()                    (hmenu)
#define menu_show_focus()                   (menu_show(menu_get_focus()))
#define menu_show_focus_edit_cursor(off, w) (menu_show_edit_cursor(menu_get_focus(), off, w))
#define menu_event_inject_focus(e)          (menu_event_inject(menu_get_focus(), e))
#define menu_event_wheel_focus(w)           (menu_event_wheel(menu_get_focus(), w))

/* ===================== 内置项处理器 ===================== */
void *menu_item_handler_widget(void *items, int index, int cmd);
void *menu_item_handler_func(void *items, int index, int cmd);
void *menu_item_handler_stru(void *items, int index, int cmd);
void *menu_item_handler_char(void *items, int index, int cmd);
void *menu_item_handler_list(void *items, int index, int cmd);
void  menu_item_list_add(Menu *menu, char *name, void (*func)(void));

#endif /* _FREE_MENU_H_ */
