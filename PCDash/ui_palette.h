/**
 * ui_palette.h — 全局 UI 配色（高对比度，针对 TN 面板视角/反光优化）
 *
 * 原则：纯黑底 + 高亮前景；不依赖"深色与深色"的差异区分层次（改用边框/中灰线条）；
 *       文字对比度 ≥ 4.5:1（主要文字 ≥ 7:1），图形元素（底槽/分隔线/圆点）≥ 3:1；
 *       状态色同时配文字，不只靠颜色表达。
 * 对比度均按 WCAG 公式相对黑底计算（Tools 下截图 + 对比度脚本可复核）。
 */
#ifndef UI_PALETTE_H
#define UI_PALETTE_H

#include <lvgl.h>
#include <string.h>

// ── 基础色
#define PAL_BG          0x000000   // 背景：纯黑
#define PAL_TEXT        0xFFFFFF   // 主要文字 21:1
#define PAL_TEXT2       0xC8C8C8   // 次要文字 12.6:1
#define PAL_TEXT3       0xA0A8B8   // 辅助信息（最低档）8.8:1
#define PAL_BORDER      0x6A7A90   // 卡片边框 4.8:1
#define PAL_TRACK       0x5A5A5A   // 进度条底槽 3.0:1
#define PAL_DIVIDER     0x707070   // 分隔线 / 非当前分页点 4.2:1
#define PAL_BTN         0x2A4A80   // 普通按钮底（配白字 8.8:1）

// ── 状态色（与 LED 语义一致，整体提亮）
#define PAL_ALARM       0xFF4040   // 6.1:1
#define PAL_ERROR       0xFF5A5A   // 6.9:1
#define PAL_BUSY        0xFFD400   // 14.7:1
#define PAL_THINKING    0xFFB000   // 11.5:1
#define PAL_SUCCESS     0x40FF70   // 15.8:1
#define PAL_IDLE        0x30D060   // 10.3:1
#define PAL_OFF         0xA8A8A8   // 8.8:1
#define PAL_OFF_BTN     0x505050   // 主屏按钮"无会话"底色（配白字 8.1:1）

// ── 数值等级色（进度条前景）
#define PAL_LVL_OK      0x40E070   // 正常
#define PAL_LVL_WARN    0xFFD400   // 警告
#define PAL_LVL_CRIT    0xFF4848   // 超限

// ── 额度色（规则同 claude-hud：<75 蓝 / 75~89 品红 / ≥90 红）
#define PAL_Q_NORMAL    0x70AAFF   // 8.9:1
#define PAL_Q_WARN      0xFF70FF   // 9.0:1
#define PAL_Q_CRIT      0xFF4848   // 6.3:1
#define PAL_Q_STALE     0xA8A8A8   // 陈旧/无效

// ── CC 详情卡片里的 TODO / CTX 指示条
#define PAL_TODO        0x50A0FF
#define PAL_CTX         0xB080FF

// 状态 → 前景色（用于黑底上的文字/圆点）
static inline lv_color_t pal_state(const char* st) {
    if (strcmp(st, "alarm")    == 0) return lv_color_hex(PAL_ALARM);
    if (strcmp(st, "error")    == 0) return lv_color_hex(PAL_ERROR);
    if (strcmp(st, "busy")     == 0) return lv_color_hex(PAL_BUSY);
    if (strcmp(st, "thinking") == 0) return lv_color_hex(PAL_THINKING);
    if (strcmp(st, "success")  == 0) return lv_color_hex(PAL_SUCCESS);
    if (strcmp(st, "idle")     == 0) return lv_color_hex(PAL_IDLE);
    return lv_color_hex(PAL_OFF);
}

// 状态按钮：底色 + 自动选择黑/白字（亮底配黑字，暗底配白字）
static inline void pal_state_button(const char* st, lv_color_t* bg, lv_color_t* fg) {
    bool off = !(strcmp(st, "alarm") == 0 || strcmp(st, "error") == 0 ||
                 strcmp(st, "busy") == 0 || strcmp(st, "thinking") == 0 ||
                 strcmp(st, "success") == 0 || strcmp(st, "idle") == 0);
    *bg = off ? lv_color_hex(PAL_OFF_BTN) : pal_state(st);
    *fg = off ? lv_color_hex(PAL_TEXT) : lv_color_hex(PAL_BG);   // 彩色底上黑字 ≥5.8:1
}

#endif // UI_PALETTE_H
