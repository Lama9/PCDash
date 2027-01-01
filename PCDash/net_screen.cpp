/**
 * net_screen.cpp — NETWORK 网络页（纯 LVGL，参考 DHTProject ui_network.cpp）
 *
 * 布局（320×240）：
 *   ┌──────────────────────────────────────────┐
 *   │ NETWORK                         [< Back] │
 *   │ ┌──────────┐  STATUS   Connected          │
 *   │ │  QR CODE │  WIFI     MyRouter           │
 *   │ │  132x132 │  IP       192.168.1.23       │
 *   │ │          │  SIGNAL   -58 dBm            │
 *   │ └──────────┘  TIME     12-31 14:32:05     │
 *   │ Scan to open  WEB      pcdash.local       │
 *   │ pcdash.local  VER      1.6.0              │
 *   └──────────────────────────────────────────┘
 *   配网热点模式：二维码为"加入热点"（WIFI:T:nopass），提示连接后访问 192.168.4.1
 *
 * 进入：点击主屏右上角连接类型标签；或进入配网模式时自动进入（USB 数据源在线时不打扰）
 * 退出：< Back / 右滑；自动进入的，联网成功 15 秒后自动返回主屏
 * 刷新：net_screen_tick() 每 200ms 调用，文字/颜色/二维码均在变化时才更新
 */

#include <lvgl.h>
#include <TimeLib.h>
#include "ui/ui.h"
#include "data_model.h"
#include "config.h"
#include "ui_palette.h"
#include "net_manager.h"

LV_FONT_DECLARE(font_cjk14);   // SSID 可能含中文

#define QR_X        8
#define QR_Y        26
#define QR_W        132
#define INFO_X      150
#define VAL_X       206
#define ROW_Y0      30
#define ROW_H       25
#define ROWS        7
#define AUTO_BACK_MS 15000UL

static lv_obj_t* _scr = NULL;
static lv_obj_t* _qr = NULL;
static lv_obj_t* _qr_ph = NULL;          // 无二维码时的占位文字
static lv_obj_t* _hint1 = NULL;
static lv_obj_t* _hint2 = NULL;
static lv_obj_t* _lbl[ROWS];
static lv_obj_t* _val[ROWS];
static uint32_t  _val_clr[ROWS];
static char      _qr_text[96];
static bool      _auto = false;          // 本次是否为自动进入
static uint32_t  _conn_since = 0;
static bool      _portal_seen = false;   // 本轮配网是否已自动弹出过

// ── 工具 ────────────────────────────────────────────────────────
static lv_obj_t* _mk_label(lv_obj_t* parent, const lv_font_t* font, uint32_t clr, int x, int y, int w) {
    lv_obj_t* l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(l, lv_color_hex(clr), LV_PART_MAIN);
    lv_obj_set_pos(l, x, y);
    if (w > 0) {
        lv_obj_set_size(l, w, lv_font_get_line_height(font));
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
    lv_label_set_text(l, "");
    return l;
}

static void _set_text(lv_obj_t* l, const char* t) {
    if (l && strcmp(lv_label_get_text(l), t) != 0) lv_label_set_text(l, t);
}

static void _set_row(int i, const char* label, const char* value, uint32_t clr) {
    _set_text(_lbl[i], label);
    _set_text(_val[i], value);
    if (_val_clr[i] != clr) {
        _val_clr[i] = clr;
        lv_obj_set_style_text_color(_val[i], lv_color_hex(clr), LV_PART_MAIN);
    }
}

// ── 事件 ────────────────────────────────────────────────────────
static void _go_back(void) {
    if (_scr && lv_screen_active() == _scr)
        lv_screen_load_anim(ui_scrmain, LV_SCR_LOAD_ANIM_MOVE_RIGHT, 200, 0, true);
}

static void _del_cb(lv_event_t* e) {
    _scr = NULL; _qr = NULL; _qr_ph = NULL; _hint1 = NULL; _hint2 = NULL;
    memset(_lbl, 0, sizeof(_lbl));
    memset(_val, 0, sizeof(_val));
    _qr_text[0] = '\0';
    _auto = false;
    _conn_since = 0;
}

static void _back_cb(lv_event_t* e) { _go_back(); }

static void _gesture_cb(lv_event_t* e) {
    lv_indev_t* indev = lv_indev_get_act();
    if (indev && lv_indev_get_gesture_dir(indev) == LV_DIR_RIGHT) _go_back();
}

// ── 创建 ────────────────────────────────────────────────────────
static void _create(void) {
    _scr = lv_obj_create(NULL);
    lv_obj_add_event_cb(_scr, _del_cb, LV_EVENT_DELETE, NULL);
    lv_obj_set_size(_scr, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(_scr, lv_color_hex(PAL_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(_scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_remove_flag(_scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(_scr, _gesture_cb, LV_EVENT_GESTURE, NULL);

    // 标题栏
    lv_label_set_text(_mk_label(_scr, &lv_font_montserrat_14, PAL_TEXT, 8, 4, 0), "NETWORK");
    lv_obj_t* btn = lv_button_create(_scr);
    lv_obj_set_size(btn, 50, 18);
    lv_obj_set_pos(btn, SCREEN_W - 54, 3);
    lv_obj_set_style_bg_color(btn, lv_color_hex(PAL_BTN), LV_PART_MAIN);
    lv_obj_set_style_border_width(btn, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(btn, lv_color_hex(PAL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_radius(btn, 3, LV_PART_MAIN);
    lv_obj_set_style_shadow_width(btn, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(btn, 0, LV_PART_MAIN);
    lv_obj_set_ext_click_area(btn, 8);
    lv_obj_add_event_cb(btn, _back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t* bl = lv_label_create(btn);
    lv_label_set_text(bl, "< Back");
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(bl, lv_color_white(), LV_PART_MAIN);
    lv_obj_center(bl);

    // 二维码底板（白底，保证手机识别）
    lv_obj_t* box = lv_obj_create(_scr);
    lv_obj_remove_flag(box, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_set_pos(box, QR_X, QR_Y);
    lv_obj_set_size(box, QR_W, QR_W);
    lv_obj_set_style_radius(box, 6, LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(box, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(box, lv_color_white(), LV_PART_MAIN);
    _qr = lv_qrcode_create(box);
    lv_qrcode_set_size(_qr, QR_W - 10);
    lv_qrcode_set_dark_color(_qr, lv_color_black());
    lv_qrcode_set_light_color(_qr, lv_color_white());
    lv_obj_center(_qr);
    lv_obj_add_flag(_qr, LV_OBJ_FLAG_HIDDEN);
    _qr_ph = lv_label_create(box);
    lv_obj_set_style_text_font(_qr_ph, &lv_font_montserrat_12, LV_PART_MAIN);
    lv_obj_set_style_text_color(_qr_ph, lv_color_hex(0x606060), LV_PART_MAIN);
    lv_label_set_text(_qr_ph, "...");
    lv_obj_center(_qr_ph);

    // 二维码下方提示（居中）
    _hint1 = _mk_label(_scr, &lv_font_montserrat_12, PAL_TEXT3, QR_X, QR_Y + QR_W + 8, QR_W);
    _hint2 = _mk_label(_scr, &lv_font_montserrat_14, 0x2EC5FF, QR_X, QR_Y + QR_W + 26, QR_W);
    lv_obj_set_style_text_align(_hint1, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_align(_hint2, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    // 状态信息行
    for (int i = 0; i < ROWS; i++) {
        const int y = ROW_Y0 + i * ROW_H;
        _lbl[i] = _mk_label(_scr, &lv_font_montserrat_12, PAL_TEXT3, INFO_X, y + 2, 0);
        // WIFI 行用中文字库（SSID 可能含中文），其余用 Montserrat
        _val[i] = _mk_label(_scr, i == 1 ? &font_cjk14 : &lv_font_montserrat_14, PAL_TEXT, VAL_X, y, SCREEN_W - VAL_X - 4);
        _val_clr[i] = PAL_TEXT;
    }
    _qr_text[0] = '\0';
}

// ── 刷新 ────────────────────────────────────────────────────────
static void _update(const NetStatus& s) {
    char buf[48];
    char qr[96] = "";
    const char *h1, *h2;

    if (s.staConnected) {
        snprintf(qr, sizeof(qr), "http://%s/", s.ip);
        h1 = "Scan to open web";
        snprintf(buf, sizeof(buf), "%s.local", s.hostname);
        h2 = buf;
    } else if (s.apActive) {
        snprintf(qr, sizeof(qr), "WIFI:T:nopass;S:%s;;", s.apSsid);
        h1 = "Scan to join WiFi";
        h2 = "then 192.168.4.1";
    } else {
        h1 = "Connecting to WiFi...";
        h2 = "";
    }
    _set_text(_hint1, h1);
    _set_text(_hint2, h2);

    // 二维码内容变化时才重新编码
    if (strcmp(qr, _qr_text) != 0) {
        strlcpy(_qr_text, qr, sizeof(_qr_text));
        if (qr[0]) {
            lv_qrcode_update(_qr, qr, strlen(qr));
            lv_obj_remove_flag(_qr, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(_qr_ph, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(_qr, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(_qr_ph, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // 状态行
    if (s.staConnected)  _set_row(0, "STATUS", "Connected", PAL_SUCCESS);
    else if (s.apActive) _set_row(0, "STATUS", "Setup hotspot", PAL_BUSY);
    else                 _set_row(0, "STATUS", "Connecting", PAL_TEXT2);
    _set_row(1, "WIFI", s.ssid[0] ? s.ssid : "(not set)", s.ssid[0] ? PAL_TEXT : PAL_BUSY);
    if (s.staConnected) {
        _set_row(2, "IP", s.ip, PAL_TEXT);
        snprintf(buf, sizeof(buf), "%d dBm", s.rssi);
        _set_row(3, "SIGNAL", buf, PAL_TEXT);
    } else if (s.apActive) {
        _set_row(2, "AP", s.apSsid, PAL_BUSY);
        snprintf(buf, sizeof(buf), "%s (%d)", s.apIp, s.apClients);
        _set_row(3, "AP IP", buf, PAL_TEXT);
    } else {
        _set_row(2, "IP", "-", PAL_TEXT2);
        _set_row(3, "SIGNAL", "-", PAL_TEXT2);
    }
    if (timeStatus() != timeNotSet) {
        time_t t = now();
        snprintf(buf, sizeof(buf), "%02d-%02d %02d:%02d:%02d", month(t), day(t), hour(t), minute(t), second(t));
        _set_row(4, "TIME", buf, PAL_TEXT);
    } else {
        _set_row(4, "TIME", "not synced", PAL_BUSY);
    }
    if (s.staConnected) {
        snprintf(buf, sizeof(buf), "%s.local", s.hostname);
        _set_row(5, "WEB", buf, 0x2EC5FF);
    } else {
        _set_row(5, "WEB", s.apActive ? "192.168.4.1" : "-", 0x2EC5FF);
    }
    _set_row(6, "VER", APP_VERSION, PAL_TEXT2);
}

// ── 公共接口 ────────────────────────────────────────────────────
// 打开 NETWORK 页（autoEntered=true 表示配网时自动进入，联网后自动返回）
void net_screen_open(bool autoEntered) {
    lv_obj_t* cur = lv_screen_active();
    if (_scr && cur == _scr) return;
    if (_scr) { lv_obj_delete(_scr); _scr = NULL; }
    _create();
    _auto = autoEntered;
    NetStatus s;
    net_getStatus(s);
    _update(s);
    // 当前不是主屏（如 CC 详情页）时由 LVGL 在切换完成后删除旧屏
    lv_screen_load_anim(_scr, LV_SCR_LOAD_ANIM_MOVE_LEFT, 200, 0, cur != ui_scrmain);
}

bool net_screen_is_active(void) { return _scr && lv_screen_active() == _scr; }

// 每 200ms 调用（app_binddata_update 中，持有 g_data_mutex）
void net_screen_tick(const MonitorData* d) {
    NetStatus s;
    net_getStatus(s);

    // 无网络进入配网模式 → 自动打开一次（USB 数据源在线时只在状态栏显示 AP，不打扰）
    const bool portalOnly = s.apActive && !s.staConnected;
    if (portalOnly) {
        const bool usbActive = d && d->connected && d->source == 2;
        if (!_portal_seen && !usbActive) {
            _portal_seen = true;
            if (!net_screen_is_active()) net_screen_open(true);
        }
    } else if (s.staConnected) {
        _portal_seen = false;
    }

    if (!_scr) return;

    // 自动进入的：联网成功 15 秒后返回主屏
    if (_auto && s.staConnected) {
        if (!_conn_since) _conn_since = millis();
        else if (millis() - _conn_since > AUTO_BACK_MS) { _go_back(); return; }
    } else {
        _conn_since = 0;
    }
    _update(s);
}
