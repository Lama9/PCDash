/**
 * cc_screen.cpp — CC 会话详情屏幕（纯 LVGL，不依赖 SquareLine）
 *
 * 布局（320×240）：
 *   0..16    标题栏：Claude Code | 模型名 | <Back
 *   18..100  焦点会话卡片：名称/状态、当前动作、TODO 进度条、CTX 进度条、ID/更新时间
 *   104..148 额度区：5H / 7D 已用 % 横条 + 重置倒计时（配色同 claude-hud）
 *   152..240 其他会话列表（可滚动，每行 18px）
 *
 * 生命周期（与旧版一致）：
 *   cc_screen_create()  — 点击主屏 [CC-N] 按钮时创建；返回时 auto_del 销毁
 *   cc_screen_update()  — 由 app_binddata_update() 每 200ms 在 g_data_mutex 内调用；_scr==NULL 立即返回
 *
 * 刷新策略：所有 set_text / set_value / set_style 均先比较，值不变不调用，避免每 200ms 标脏重绘。
 * 内存：约 40 个对象，样式使用静态共享 lv_style_t，减少 LV_MEM 占用。
 */

#include <lvgl.h>
#include "ui/ui.h"
#include "data_model.h"
#include "config.h"
#include "ui_palette.h"

// 会话名/动作用中文字库（GB2312 一级 + ASCII，14px 2bpp，Tools\fonts\gen_cjk_font.ps1 生成）
LV_FONT_DECLARE(font_cjk14);

extern CCStatus ccStatus;

// ── 布局常量
#define TITLE_H     16
#define CARD_X      4
#define CARD_Y      18
#define CARD_W      (SCREEN_W - 8)
#define CARD_H      82
#define QUOTA_Y     104
#define QUOTA_ROW_H 22
#define LIST_Y      152
#define LIST_H      (SCREEN_H - LIST_Y)
#define LIST_ROW_H  18
#define LIST_ROWS   (MAX_CC_SESSIONS - 1)   // 焦点会话之外最多 5 行
#define QUOTA_STALE_SEC 600                 // 额度数据超过 10 分钟未更新视为陈旧

// ── 颜色
// 颜色统一取自 ui_palette.h（纯黑底高对比度方案）

// ── 屏幕级控件
static lv_obj_t* _scr = NULL;
static lv_obj_t* _lbl_mdl = NULL;

// ── 焦点卡片控件
static struct {
    lv_obj_t* dot;
    lv_obj_t* name;
    lv_obj_t* state;
    lv_obj_t* act;
    lv_obj_t* todo_tag;   // "TODO" 标签（无任务时与进度条一起隐藏）
    lv_obj_t* todo_bar;
    lv_obj_t* todo_txt;
    lv_obj_t* ctx_bar;
    lv_obj_t* ctx_txt;
    int       ctx_clr;    // CTX 当前颜色档位（-1=未设置），变化时才改样式
    lv_obj_t* meta;
} _card;

// ── 额度区控件（0=5H, 1=7D）
static struct {
    lv_obj_t* pct;
    lv_obj_t* bar;
    lv_obj_t* cd;
    int       clr_idx;   // 当前指示条颜色档位缓存（-1=未设置）
} _quota[2];

// ── 其他会话列表
static lv_obj_t* _list = NULL;
static lv_obj_t* _list_hint = NULL;
// 每行按列拆成独立标签，固定 x 坐标对齐（比例字体下用空格补齐无法对齐）
static struct {
    lv_obj_t* dot;
    lv_obj_t* name;    // "#2 名称"
    lv_obj_t* state;   // 状态（带状态色）
    lv_obj_t* prog;    // 任务进度 "1/4" 或 "--"
    lv_obj_t* age;     // 最近事件时间（右对齐）
} _rows[LIST_ROWS];
static int  _row_map[LIST_ROWS];   // 列表第 i 行对应 ccStatus.sessions 的下标

// ── 手动焦点：点击列表行把该会话钉为焦点（按 session id 记忆，列表重排也不丢）
//    空串=自动（取优先级最高的 sessions[0]）；被钉会话消失后自动退回；点卡片取消
static char _focus_id[sizeof(((CCSession*)0)->id)] = "";

// ── 状态颜色缓存（避免重复 set_style）
static char _last_card_state[12];
static char _last_row_state[LIST_ROWS][12];

// ── 共享样式（只初始化一次，屏幕销毁后仍保留供下次复用）
static bool       _styles_ready = false;
static lv_style_t _st_plain;   // 无边框、无圆角、无内边距
static lv_style_t _st_bar_bg;  // 进度条底色
static lv_style_t _st_dot;     // 圆点

// ════════════════════════════════════════════════════════════
// 工具函数
// ════════════════════════════════════════════════════════════

// 状态 → 颜色（与主屏按钮 / LED 一致）
static lv_color_t _state_color(const char* st) {
    return pal_state(st);
}

// 已用额度 → 颜色档位（与 claude-hud getQuotaColor 一致）：
//   0=亮蓝(<75%) 1=亮品红(75~89%) 2=红(≥90%) 3=灰(无效/陈旧)
static lv_color_t _quota_color(int idx) {
    switch (idx) {
        case 0:  return lv_color_hex(PAL_Q_NORMAL);
        case 1:  return lv_color_hex(PAL_Q_WARN);
        case 2:  return lv_color_hex(PAL_Q_CRIT);
        default: return lv_color_hex(PAL_Q_STALE);
    }
}

// 上下文用量 → 颜色档位（与 claude-hud getContextColor 一致）：
//   0=绿(<70%) 1=黄(70~84%) 2=红(≥85%)
static int _ctx_level(int pct) {
    return pct >= 85 ? 2 : (pct >= 70 ? 1 : 0);
}
static lv_color_t _ctx_color(int idx) {
    switch (idx) {
        case 2:  return lv_color_hex(PAL_LVL_CRIT);
        case 1:  return lv_color_hex(PAL_LVL_WARN);
        default: return lv_color_hex(PAL_LVL_OK);
    }
}

// 文本不同才更新（LVGL v9 set_text 每次都会重绘）
static void _set_text(lv_obj_t* lbl, const char* txt) {
    if (!lbl) return;
    const char* cur = lv_label_get_text(lbl);
    if (cur && strcmp(cur, txt) == 0) return;
    lv_label_set_text(lbl, txt);
}

static void _set_bar(lv_obj_t* bar, int v) {
    if (!bar) return;
    if (lv_bar_get_value(bar) != v) lv_bar_set_value(bar, v, LV_ANIM_OFF);
}

static void _set_hidden(lv_obj_t* obj, bool hidden) {
    if (!obj) return;
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN) == hidden) return;
    if (hidden) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

// 秒数 → "3d04h" / "2h13m" / "45m" / "<1m"
static void _fmt_left(char* buf, size_t n, uint32_t sec) {
    uint32_t d = sec / 86400, h = (sec % 86400) / 3600, m = (sec % 3600) / 60;
    if (d > 0)       snprintf(buf, n, "%lud%02luh", (unsigned long)d, (unsigned long)h);
    else if (h > 0)  snprintf(buf, n, "%luh%02lum", (unsigned long)h, (unsigned long)m);
    else if (m > 0)  snprintf(buf, n, "%lum", (unsigned long)m);
    else             snprintf(buf, n, "<1m");
}

// 秒数 → "12s" / "5m" / "2h"
static void _fmt_age(char* buf, size_t n, uint32_t sec) {
    if (sec < 60)        snprintf(buf, n, "%lus", (unsigned long)sec);
    else if (sec < 3600) snprintf(buf, n, "%lum", (unsigned long)(sec / 60));
    else                 snprintf(buf, n, "%luh", (unsigned long)(sec / 3600));
}

static void _init_styles(void) {
    if (_styles_ready) return;
    lv_style_init(&_st_plain);
    lv_style_set_border_width(&_st_plain, 0);
    lv_style_set_radius(&_st_plain, 0);
    lv_style_set_pad_all(&_st_plain, 0);

    lv_style_init(&_st_bar_bg);
    lv_style_set_bg_color(&_st_bar_bg, lv_color_hex(PAL_TRACK));
    lv_style_set_bg_opa(&_st_bar_bg, LV_OPA_COVER);
    lv_style_set_radius(&_st_bar_bg, 2);

    lv_style_init(&_st_dot);
    lv_style_set_border_width(&_st_dot, 0);
    lv_style_set_radius(&_st_dot, LV_RADIUS_CIRCLE);
    lv_style_set_bg_opa(&_st_dot, LV_OPA_COVER);
    lv_style_set_pad_all(&_st_dot, 0);
    _styles_ready = true;
}

// 创建标签
static lv_obj_t* _mk_label(lv_obj_t* parent, const lv_font_t* font, uint32_t clr,
                           int x, int y, int w) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(l, lv_color_hex(clr), LV_PART_MAIN);
    lv_obj_set_pos(l, x, y);
    if (w > 0) {
        // LONG_DOT 只在高度固定时生效：高度设为单行，超宽文字显示省略号而不是换行溢出到下一行
        lv_obj_set_size(l, w, lv_font_get_line_height(font));
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
    lv_label_set_text(l, "");
    return l;
}

// 创建进度条
static lv_obj_t* _mk_bar(lv_obj_t* parent, int x, int y, int w, int h) {
    lv_obj_t* b = lv_bar_create(parent);
    lv_obj_add_style(b, &_st_bar_bg, LV_PART_MAIN);
    lv_obj_set_style_radius(b, 2, LV_PART_INDICATOR);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_bar_set_range(b, 0, 100);
    lv_bar_set_value(b, 0, LV_ANIM_OFF);
    // lv_bar 默认可点击，会吞掉卡片上的点击；去掉后点击落到父对象
    lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);
    return b;
}

static lv_obj_t* _mk_dot(lv_obj_t* parent, int x, int y, int d) {
    lv_obj_t* o = lv_obj_create(parent);
    lv_obj_add_style(o, &_st_dot, LV_PART_MAIN);
    lv_obj_remove_flag(o, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_set_size(o, d, d);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_style_bg_color(o, lv_color_hex(PAL_OFF), LV_PART_MAIN);
    return o;
}

// ════════════════════════════════════════════════════════════
// 事件回调
// ════════════════════════════════════════════════════════════

// 屏幕删除时清空所有指针
static void scr_del_cb(lv_event_t* e) {
    _scr = NULL;
    _lbl_mdl = NULL;
    _list = NULL;
    _list_hint = NULL;
    memset(&_card, 0, sizeof(_card));
    memset(_quota, 0, sizeof(_quota));
    memset(_rows, 0, sizeof(_rows));
    _focus_id[0] = '\0';
    memset(_last_card_state, 0, sizeof(_last_card_state));
    memset(_last_row_state, 0, sizeof(_last_row_state));
}

static void back_btn_cb(lv_event_t* e) {
    lv_screen_load_anim(ui_scrmain, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 200, 0, true);
}

static void back_gesture_cb(lv_event_t* e) {
    lv_indev_t* indev = lv_indev_get_act();
    if (!indev) return;
    if (lv_indev_get_gesture_dir(indev) == LV_DIR_RIGHT) {
        lv_screen_load_anim(ui_scrmain, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 200, 0, true);
    }
}

void cc_screen_update(void);
bool cc_screen_focus_row(int row);

// 本次触摸是否为滑动手势（LVGL 在手势后仍会发 CLICKED，需过滤，避免右滑返回时误切焦点）
static bool _is_gesture(void) {
    lv_indev_t* indev = lv_indev_get_act();
    return indev && lv_indev_get_gesture_dir(indev) != LV_DIR_NONE;
}

// 点击列表行 → 把该行会话钉为焦点
static void list_click_cb(lv_event_t* e) {
    if (_is_gesture()) return;
    lv_indev_t* indev = lv_indev_get_act();
    if (!indev || !_list) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t a;
    lv_obj_get_coords(_list, &a);
    cc_screen_focus_row((p.y - a.y1 + lv_obj_get_scroll_y(_list)) / LIST_ROW_H);
}

// 把列表第 row 行（0 起）的会话钉为焦点；row<0 取消钉选。
// 供触摸回调与串口命令 CC:FOCUS:n 共用，须在 LVGL 所在线程（loop）调用。
bool cc_screen_focus_row(int row) {
    if (!_scr) return false;
    if (row >= LIST_ROWS) return false;
    if (row >= 0 && lv_obj_has_flag(_rows[row].name, LV_OBJ_FLAG_HIDDEN)) return false;  // 空行

    // ccStatus 由网络任务写入，读取时加锁；LVGL 事件不在 app_binddata_update 的锁内，不会死锁
    if (xSemaphoreTake(g_data_mutex, pdMS_TO_TICKS(50)) != pdTRUE) return false;
    bool ok = true;
    if (row < 0) {
        _focus_id[0] = '\0';
    } else {
        int idx = _row_map[row];
        ok = idx >= 0 && idx < MAX_CC_SESSIONS;
        if (ok) strlcpy(_focus_id, ccStatus.sessions[idx].id, sizeof(_focus_id));
    }
    if (ok) cc_screen_update();   // 立即刷新，不等下一轮数据
    xSemaphoreGive(g_data_mutex);
    return ok;
}

// 点击焦点卡片 → 取消钉选，恢复自动焦点
static void card_click_cb(lv_event_t* e) {
    if (_is_gesture() || !_focus_id[0]) return;
    cc_screen_focus_row(-1);
}

// ════════════════════════════════════════════════════════════
// 分区刷新
// ════════════════════════════════════════════════════════════

static void _update_card(int cnt, int f) {
    char buf[48];

    if (cnt <= 0) {
        _set_text(_card.name, "No active CC session");
        _set_text(_card.state, "");
        _set_text(_card.act, "");
        _set_text(_card.todo_txt, "");
        _set_text(_card.ctx_txt, "");
        _set_text(_card.meta, "");
        _set_hidden(_card.todo_tag, true);
        _set_hidden(_card.todo_bar, true);
        _set_hidden(_card.ctx_bar, true);
        _set_text(_lbl_mdl, "");
        if (strcmp(_last_card_state, "off") != 0) {
            strlcpy(_last_card_state, "off", sizeof(_last_card_state));
            lv_obj_set_style_bg_color(_card.dot, _state_color("off"), LV_PART_MAIN);
        }
        return;
    }

    const CCSession& s = ccStatus.sessions[f];

    _set_text(_card.name, s.name[0] ? s.name : s.id);
    _set_text(_lbl_mdl, s.mdl);

    // 状态文字大写显示
    char st_up[12];
    size_t i = 0;
    for (; s.state[i] && i < sizeof(st_up) - 1; i++) st_up[i] = toupper((unsigned char)s.state[i]);
    st_up[i] = '\0';
    _set_text(_card.state, st_up);

    if (strcmp(_last_card_state, s.state) != 0) {
        strlcpy(_last_card_state, s.state, sizeof(_last_card_state));
        lv_color_t c = _state_color(s.state);
        lv_obj_set_style_bg_color(_card.dot, c, LV_PART_MAIN);
        lv_obj_set_style_text_color(_card.state, c, LV_PART_MAIN);
    }

    _set_text(_card.act, s.act[0] ? s.act : (ccStatus.ver >= 2 ? "-" : ""));

    // TODO 进度：无任务时整组（标签+进度条+数字）隐藏，不留孤立的 "--"
    bool has_todo = s.tt > 0;
    _set_hidden(_card.todo_tag, !has_todo);
    _set_hidden(_card.todo_bar, !has_todo);
    _set_hidden(_card.todo_txt, !has_todo);
    if (has_todo) {
        _set_bar(_card.todo_bar, (int)s.td * 100 / s.tt);
        snprintf(buf, sizeof(buf), "%u/%u", s.td, s.tt);
        _set_text(_card.todo_txt, buf);
    }

    // 上下文占用
    if (s.ctx >= 0) {
        _set_hidden(_card.ctx_bar, false);
        _set_bar(_card.ctx_bar, s.ctx);
        snprintf(buf, sizeof(buf), "%d%%", s.ctx);
        _set_text(_card.ctx_txt, buf);
        int lv = _ctx_level(s.ctx);
        if (_card.ctx_clr != lv) {
            _card.ctx_clr = lv;
            lv_obj_set_style_bg_color(_card.ctx_bar, _ctx_color(lv), LV_PART_INDICATOR);
            lv_obj_set_style_text_color(_card.ctx_txt, _ctx_color(lv), LV_PART_MAIN);
        }
    } else {
        _set_hidden(_card.ctx_bar, true);
        _set_text(_card.ctx_txt, "--");
        if (_card.ctx_clr != -1) {   // 无数据时用灰色，不沿用上一个会话的档位色
            _card.ctx_clr = -1;
            lv_obj_set_style_text_color(_card.ctx_txt, lv_color_hex(PAL_TEXT3), LV_PART_MAIN);
        }
    }

    // ID + 最近事件时间 + 会话总数
    char age[8];
    _fmt_age(age, sizeof(age), s.age);
    // 手动钉选时标 PIN（点卡片可取消）
    snprintf(buf, sizeof(buf), "#%.8s  %s ago   %d session(s)%s", s.id, age, ccStatus.count,
             _focus_id[0] ? "   PIN" : "");
    _set_text(_card.meta, buf);
}

static void _update_quota(void) {
    const CCQuota& q = ccStatus.quota;
    uint32_t elapsed = q.valid ? (millis() - q.recvMs) / 1000 : 0;
    bool stale = !q.valid || (q.age + elapsed) > QUOTA_STALE_SEC;

    for (int k = 0; k < 2; k++) {
        if (!_quota[k].bar) continue;
        char pct[12], cd[12];
        int  clr = 3;

        if (!q.valid) {
            strlcpy(pct, "--", sizeof(pct));
            strlcpy(cd, "", sizeof(cd));
            _set_bar(_quota[k].bar, 0);
        } else {
            int used = (k == 0) ? q.h5 : q.d7;
            uint32_t s = (k == 0) ? q.h5s : q.d7s;
            uint32_t left = (s > elapsed) ? s - elapsed : 0;
            if (left == 0 && s > 0) used = 0;    // 本地倒计时已到重置时间，窗口清零
            snprintf(pct, sizeof(pct), "%d%%", used);
            if (stale)         strlcpy(cd, "stale", sizeof(cd));
            else if (s == 0)   strlcpy(cd, "", sizeof(cd));
            else               _fmt_left(cd, sizeof(cd), left);
            _set_bar(_quota[k].bar, used);
            clr = stale ? 3 : (used >= 90 ? 2 : (used >= 75 ? 1 : 0));
        }
        _set_text(_quota[k].pct, pct);
        _set_text(_quota[k].cd, cd);
        if (_quota[k].clr_idx != clr) {
            _quota[k].clr_idx = clr;
            lv_obj_set_style_bg_color(_quota[k].bar, _quota_color(clr), LV_PART_INDICATOR);
            lv_obj_set_style_text_color(_quota[k].pct, _quota_color(clr), LV_PART_MAIN);
        }
    }
}

static void _update_list(int cnt, int f) {
    int others = cnt - 1;
    if (others < 0) others = 0;
    if (others > LIST_ROWS) others = LIST_ROWS;

    _set_hidden(_list_hint, others > 0);

    for (int i = 0; i < LIST_ROWS; i++) {
        bool show = i < others;
        _set_hidden(_rows[i].dot,   !show);
        _set_hidden(_rows[i].name,  !show);
        _set_hidden(_rows[i].state, !show);
        _set_hidden(_rows[i].prog,  !show);
        _set_hidden(_rows[i].age,   !show);
        if (!show) { _row_map[i] = -1; continue; }

        // 跳过焦点会话，其余按服务端优先级顺序排列；"#N" 保持服务端序号，切换焦点时不变
        int idx = (i < f) ? i : i + 1;
        _row_map[i] = idx;
        const CCSession& s = ccStatus.sessions[idx];
        char buf[48];
        snprintf(buf, sizeof(buf), "#%d %s", idx + 1, s.name[0] ? s.name : s.id);
        _set_text(_rows[i].name, buf);
        _set_text(_rows[i].state, s.state);
        if (s.tt > 0) snprintf(buf, sizeof(buf), "%u/%u", s.td, s.tt);
        else          strlcpy(buf, "--", sizeof(buf));
        _set_text(_rows[i].prog, buf);
        _fmt_age(buf, sizeof(buf), s.age);
        _set_text(_rows[i].age, buf);

        // 状态色同时用于圆点与状态文字
        if (strcmp(_last_row_state[i], s.state) != 0) {
            strlcpy(_last_row_state[i], s.state, sizeof(_last_row_state[i]));
            lv_color_t c = _state_color(s.state);
            lv_obj_set_style_bg_color(_rows[i].dot, c, LV_PART_MAIN);
            lv_obj_set_style_text_color(_rows[i].state, c, LV_PART_MAIN);
        }
    }
}

// ── 热刷新（每 200ms 由 app_binddata_update 在 g_data_mutex 内调用）
void cc_screen_update(void) {
    if (!_scr) return;
    int cnt = ccStatus.session_count;
    if (cnt > MAX_CC_SESSIONS) cnt = MAX_CC_SESSIONS;
    // 解析焦点：钉选的会话仍在则用它，否则退回自动（sessions[0]）
    int f = 0;
    if (_focus_id[0]) {
        int i = 0;
        while (i < cnt && strcmp(ccStatus.sessions[i].id, _focus_id) != 0) i++;
        if (i < cnt) f = i;
        else         _focus_id[0] = '\0';
    }
    _update_card(cnt, f);
    _update_quota();
    _update_list(cnt, f);
}

// ════════════════════════════════════════════════════════════
// 创建
// ════════════════════════════════════════════════════════════

lv_obj_t* cc_screen_create(void) {
    if (_scr) {
        lv_obj_delete(_scr);
        _scr = NULL;
    }
    _init_styles();

    // ── 根屏幕
    _scr = lv_obj_create(NULL);
    lv_obj_add_event_cb(_scr, scr_del_cb, LV_EVENT_DELETE, NULL);
    lv_obj_set_size(_scr, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(_scr, lv_color_hex(PAL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_remove_flag(_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_scr, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(_scr, back_gesture_cb, LV_EVENT_GESTURE, NULL);

    // ── 标题栏
    _mk_label(_scr, &lv_font_montserrat_14, 0xFFFFFF, 4, 1, 0);
    lv_label_set_text(lv_obj_get_child(_scr, -1), "Claude Code");
    _lbl_mdl = _mk_label(_scr, &lv_font_montserrat_12, 0x80B0FF, 150, 2, 110);

    lv_obj_t* btn_back = lv_btn_create(_scr);
    lv_obj_add_style(btn_back, &_st_plain, LV_PART_MAIN);
    lv_obj_set_size(btn_back, 42, 14);
    lv_obj_set_pos(btn_back, SCREEN_W - 44, 1);
    lv_obj_set_style_bg_color(btn_back, lv_color_hex(PAL_BTN), LV_PART_MAIN);
    lv_obj_set_style_border_width(btn_back, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(btn_back, lv_color_hex(PAL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_radius(btn_back, 2, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(btn_back, 0, LV_PART_MAIN);
    lv_obj_add_event_cb(btn_back, back_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* lbl_back = lv_label_create(btn_back);
    lv_label_set_text(lbl_back, "< Back");
    lv_obj_set_style_text_color(lbl_back, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_text_font(lbl_back, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_center(lbl_back);

    // ── 焦点会话卡片
    lv_obj_t* card = lv_obj_create(_scr);
    lv_obj_add_style(card, &_st_plain, LV_PART_MAIN);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_GESTURE_BUBBLE));
    lv_obj_add_event_cb(card, card_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_pos(card, CARD_X, CARD_Y);
    lv_obj_set_size(card, CARD_W, CARD_H);
    lv_obj_set_style_bg_color(card, lv_color_hex(PAL_BG), LV_PART_MAIN);
    // 卡片靠中灰边框区分层次（深色与深色的差异在 TN 屏斜视/反光时会消失）
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(PAL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_radius(card, 4, LV_PART_MAIN);

    _card.dot   = _mk_dot(card, 6, 7, 10);
    _card.name  = _mk_label(card, &font_cjk14, 0xFFFFFF, 22, 2, 200);
    _card.state = _mk_label(card, &lv_font_montserrat_14, PAL_OFF, 226, 3, 80);
    lv_obj_set_style_text_align(_card.state, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    _card.act   = _mk_label(card, &font_cjk14, PAL_TEXT2, 22, 22, CARD_W - 30);

    _card.todo_tag = _mk_label(card, &lv_font_montserrat_12, PAL_TEXT3, 6, 43, 0);
    lv_label_set_text(_card.todo_tag, "TODO");
    _card.todo_bar = _mk_bar(card, 44, 47, 100, 8);
    lv_obj_set_style_bg_color(_card.todo_bar, lv_color_hex(PAL_TODO), LV_PART_INDICATOR);
    _card.todo_txt = _mk_label(card, &lv_font_montserrat_12, 0xFFFFFF, 150, 43, 44);

    lv_label_set_text(_mk_label(card, &lv_font_montserrat_12, PAL_TEXT3, 198, 43, 0), "CTX");
    _card.ctx_bar = _mk_bar(card, 228, 47, 46, 8);
    lv_obj_set_style_bg_color(_card.ctx_bar, lv_color_hex(PAL_LVL_OK), LV_PART_INDICATOR);
    _card.ctx_clr = -1;
    _card.ctx_txt = _mk_label(card, &lv_font_montserrat_12, PAL_TEXT3, 278, 43, 30);

    _card.meta = _mk_label(card, &lv_font_montserrat_12, PAL_TEXT3, 6, 63, CARD_W - 12);

    // ── 额度区
    static const char* const qtag[2] = { "5H", "7D" };
    for (int k = 0; k < 2; k++) {
        int y = QUOTA_Y + k * QUOTA_ROW_H;
        lv_label_set_text(_mk_label(_scr, &lv_font_montserrat_14, 0xFFFFFF, 8, y + 2, 0), qtag[k]);
        _quota[k].pct = _mk_label(_scr, &lv_font_montserrat_14, 0xFFFFFF, 34, y + 2, 44);
        lv_label_set_text(_mk_label(_scr, &lv_font_montserrat_12, PAL_TEXT3, 78, y + 3, 0), "used");
        _quota[k].bar = _mk_bar(_scr, 108, y + 6, 136, 10);
        _quota[k].cd  = _mk_label(_scr, &lv_font_montserrat_12, PAL_TEXT2, 250, y + 3, 66);
        lv_obj_set_style_text_align(_quota[k].cd, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
        _quota[k].clr_idx = -1;
    }

    // ── 分隔线
    lv_obj_t* div = lv_obj_create(_scr);
    lv_obj_add_style(div, &_st_plain, LV_PART_MAIN);
    lv_obj_set_size(div, SCREEN_W, 1);
    lv_obj_set_pos(div, 0, LIST_Y - 2);
    lv_obj_set_style_bg_color(div, lv_color_hex(PAL_DIVIDER), LV_PART_MAIN);

    // ── 其他会话列表（可垂直滚动）
    _list = lv_obj_create(_scr);
    lv_obj_add_style(_list, &_st_plain, LV_PART_MAIN);
    lv_obj_set_pos(_list, 0, LIST_Y);
    lv_obj_set_size(_list, SCREEN_W, LIST_H);
    lv_obj_set_style_bg_color(_list, lv_color_hex(PAL_BG), LV_PART_MAIN);
    lv_obj_set_scroll_dir(_list, LV_DIR_VER);
    lv_obj_add_flag(_list, (lv_obj_flag_t)(LV_OBJ_FLAG_GESTURE_BUBBLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_add_event_cb(_list, list_click_cb, LV_EVENT_CLICKED, NULL);

    _list_hint = _mk_label(_list, &lv_font_montserrat_12, PAL_TEXT3, 8, 4, 0);
    lv_label_set_text(_list_hint, "No other sessions");

    for (int i = 0; i < LIST_ROWS; i++) {
        int y = i * LIST_ROW_H;
        // 列：圆点 x8 | 名称 x22 w130 | 状态 x158 w72 | 进度 x234 w44 | 时间 x280 w34（右对齐）
        _rows[i].dot   = _mk_dot(_list, 8, y + 5, 8);
        _rows[i].name  = _mk_label(_list, &font_cjk14, PAL_TEXT2, 22,  y, 130);
        _rows[i].state = _mk_label(_list, &lv_font_montserrat_12, PAL_OFF,   158, y + 2, 72);
        _rows[i].prog  = _mk_label(_list, &lv_font_montserrat_12, PAL_TEXT2, 234, y + 2, 44);
        _rows[i].age   = _mk_label(_list, &lv_font_montserrat_12, PAL_TEXT3, 280, y + 2, 34);
        lv_obj_set_style_text_align(_rows[i].age, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
        lv_obj_add_flag(_rows[i].dot,   LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_rows[i].name,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_rows[i].state, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_rows[i].prog,  LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_rows[i].age,   LV_OBJ_FLAG_HIDDEN);
    }

    // 不在此处读取 ccStatus（事件回调不持有 g_data_mutex）；由下一次 200ms 刷新填充
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    Serial.printf("[CC_SCR] 创建完成 LV_MEM: used=%u%% free=%u biggest=%u\n",
                  (unsigned)mon.used_pct, (unsigned)mon.free_size, (unsigned)mon.free_biggest_size);
    return _scr;
}
