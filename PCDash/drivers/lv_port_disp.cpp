/**
 * lv_port_disp.cpp — LVGL v9 显示驱动适配层
 * 硬件: ESP32-S3 + TFT_eSPI + ILI9341 320×240
 *
 * 绘制缓冲策略（PARTIAL 局部刷新，只渲染/推送脏区）:
 *   默认 → 内部 RAM 单缓冲 40 行 + CPU 同步推屏
 *   可选 → ENABLE_SPI_DMA=true 时双缓冲 + SPI DMA 异步推屏
 *          （实测 S3 上屏幕只显示前两个条带，暂不启用）
 *
 * 不再使用 PSRAM 全屏 FULL 模式：实测每次刷新都整屏渲染+推送 150KB，
 * LVGL 占用约 750ms/s（单次最长 167ms），远差于局部刷新。
 */
#include <esp_heap_caps.h>

#include "lv_port_disp.h"
#include <lvgl.h>
#include <TFT_eSPI.h>
#include "../config.h"
#include "../screenshot.h"

/* 外部 TFT 对象（在 PCDash.ino 中定义） */
extern TFT_eSPI tft;

/* =================== 绘制缓冲区 =================== */
/* DMA 双缓冲行数：320×40×2B = 25.6KB/块，单次 DMA ≤ 0x4000 像素，不触发 TFT_eSPI 的阻塞分包 */
static const uint32_t DMA_BUF_LINES   = 40;
static const uint32_t DMA_BUF_PIXELS  = SCREEN_W * DMA_BUF_LINES;
/* 同步推屏单缓冲行数（内部 RAM，25.6KB） */
static const uint32_t FALLBACK_LINES  = 40;
/* SPI DMA 开关：实测 TFT_eSPI 在 S3 上 DMA 推屏只显示前两个条带（屏幕下半部空白），
 * 局部刷新后推屏量很小，同步推送已足够，故默认关闭 */
static const bool ENABLE_SPI_DMA = false;

static lv_color_t *draw_buf1 = nullptr;
static lv_color_t *draw_buf2 = nullptr;
static bool s_use_dma = false;

static lv_display_t *disp = nullptr;

/* 刷新性能统计（仅在 LVGL 线程中累加，PERF 命令在同一线程读取） */
static lv_port_disp_stats_t s_stats = {};
static const char* s_mode_name = "未初始化";
static uint32_t s_refr_t0 = 0;

void lv_port_disp_take_stats(lv_port_disp_stats_t* out)
{
    if (out) *out = s_stats;
    s_stats = {};
}

/* 统计每次屏幕刷新（渲染 + 推屏）的耗时 */
static void disp_refr_event_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_REFR_START) {
        s_refr_t0 = micros();
    } else if (code == LV_EVENT_REFR_READY && s_refr_t0 != 0) {
        const uint32_t dt = micros() - s_refr_t0;
        s_stats.refr_cnt++;
        s_stats.refr_us += dt;
        if (dt > s_stats.refr_max_us) s_stats.refr_max_us = dt;
        s_refr_t0 = 0;
    }
}

const char* lv_port_disp_mode_name(void)
{
    return s_mode_name;
}

/* =================== flush 回调 =================== */
/* LVGL 渲染完成后调用此函数，将像素推送到屏幕 */
static void disp_flush_cb(lv_display_t *display,
                          const lv_area_t *area,
                          uint8_t *px_map)
{
    uint32_t w = area->x2 - area->x1 + 1;
    uint32_t h = area->y2 - area->y1 + 1;
    const uint32_t t0 = micros();

    /* 截图转发必须在推屏之前：DMA 路径下 pushPixelsDMA 会原地交换字节序 */
    screenshot_flush_tap(area, px_map);

    if (s_use_dma) {
        /* 首条带开启事务（CS 保持拉低）；窗口命令与 DMA 共用 SPI，须先等上一条带传完 */
        tft.startWrite();
        tft.dmaWait();
        tft.setAddrWindow(area->x1, area->y1, w, h);
        tft.pushPixelsDMA((uint16_t *)px_map, w * h);   // 异步：立即返回
        if (lv_display_flush_is_last(display)) {
            /* 本次刷新最后一条带：等 DMA 完成后结束事务，释放 SPI 给其他代码 */
            tft.dmaWait();
            tft.endWrite();
        }
    } else {
        tft.startWrite();
        tft.setAddrWindow(area->x1, area->y1, w, h);
        /* px_map 是 lv_color_t 数组，RGB565 格式，CPU 同步推送 */
        tft.pushColors((uint16_t *)px_map, w * h, true);
        tft.endWrite();
    }

    s_stats.flush_cnt++;
    s_stats.flush_px += w * h;
    s_stats.flush_us += micros() - t0;

    /* 通知 LVGL 本缓冲可复用：DMA 模式下另一块缓冲正被传输，LVGL 渲染的是空闲那块，
     * 下次 flush 进入时先 dmaWait，保证不会覆盖仍在传输的数据 */
    lv_display_flush_ready(display);
}

/* =================== 初始化入口 =================== */
void lv_port_disp_init(void)
{
    /* 背光常亮（GPIO0 是 strapping pin，硬件无调光电路，仅做开关） */
    pinMode(TFT_BL_PIN, OUTPUT);
    digitalWrite(TFT_BL_PIN, HIGH);

    /* TFT 初始化 */
    tft.begin();
    tft.setRotation(SCREEN_ROTATION);
#if INVERT_DISPLAY
    tft.invertDisplay(true);
#endif
    tft.fillScreen(TFT_BLACK);
    tft.setSwapBytes(true);

    /* 分配缓冲区：优先内部 DMA 内存双缓冲（SPI DMA 不能可靠地直接读 PSRAM） */
    const size_t dmaBytes = DMA_BUF_PIXELS * sizeof(lv_color_t);
    if (ENABLE_SPI_DMA) {
        draw_buf1 = (lv_color_t *)heap_caps_malloc(dmaBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        draw_buf2 = (lv_color_t *)heap_caps_malloc(dmaBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    }
    if (ENABLE_SPI_DMA && draw_buf1 && draw_buf2 && tft.initDMA()) {
        s_use_dma = true;
    } else {
        if (ENABLE_SPI_DMA) Serial.println("[DISP] DMA 双缓冲不可用，回退单缓冲同步推屏");
        if (draw_buf1) heap_caps_free(draw_buf1);
        if (draw_buf2) heap_caps_free(draw_buf2);
        draw_buf2 = nullptr;
        draw_buf1 = (lv_color_t *)malloc(SCREEN_W * FALLBACK_LINES * sizeof(lv_color_t));
    }

    /* 创建 LVGL 显示对象 */
    disp = lv_display_create(SCREEN_W, SCREEN_H);
    lv_display_set_flush_cb(disp, disp_flush_cb);
    lv_display_add_event_cb(disp, disp_refr_event_cb, LV_EVENT_REFR_START, NULL);
    lv_display_add_event_cb(disp, disp_refr_event_cb, LV_EVENT_REFR_READY, NULL);

    if (s_use_dma) {
        lv_display_set_buffers(disp, draw_buf1, draw_buf2, dmaBytes,
                               LV_DISPLAY_RENDER_MODE_PARTIAL);
        s_mode_name = "PARTIAL 双缓冲 40 行 + SPI DMA";
    } else {
        lv_display_set_buffers(disp, draw_buf1, nullptr,
                               SCREEN_W * FALLBACK_LINES * sizeof(lv_color_t),
                               LV_DISPLAY_RENDER_MODE_PARTIAL);
        s_mode_name = "PARTIAL 单缓冲 40 行（同步）";
    }
    Serial.printf("[DISP] 刷新模式: %s\n", s_mode_name);

    Serial.printf("[DISP] 初始化完成: %dx%d\n", SCREEN_W, SCREEN_H);
}
