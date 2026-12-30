/**
 * screenshot.cpp — 屏幕截图实现（说明见 screenshot.h）
 */
#include "screenshot.h"
#include "config.h"
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>
#include <freertos/semphr.h>
#include <rom/crc.h>

#define SHOT_PIXELS     ((size_t)SCREEN_W * SCREEN_H)
#define SHOT_SB_SIZE    8192        // HTTP 通道 StreamBuffer 大小
#define SHOT_SEND_MS    3000        // 写 StreamBuffer 单次最长等待
#define SHOT_RECV_MS    500         // HTTP 线程读取单次等待
#define SHOT_HTTP_MS    15000       // HTTP 整体超时

// ════════════════════════════════════════════════════════════
// 采集核心：flush 拦截
// ════════════════════════════════════════════════════════════
typedef void (*shot_sink_t)(const uint16_t* px, size_t n);

static volatile shot_sink_t s_sink = nullptr;
static int  s_next_row = 0;
static bool s_err      = false;

void screenshot_flush_tap(const lv_area_t* area, const uint8_t* px_map) {
    shot_sink_t sink = s_sink;
    if (!sink || s_err) return;
    // 整屏重绘时 LVGL 按整行宽度、自上而下分条刷新；不符合则判定本次采集失败
    if (area->x1 != 0 || area->x2 != SCREEN_W - 1 || area->y1 != s_next_row) {
        s_err = true;
        return;
    }
    int h = area->y2 - area->y1 + 1;
    sink((const uint16_t*)px_map, (size_t)h * SCREEN_W);
    s_next_row += h;
}

// 强制整屏重绘一次，期间每条像素交给 sink；返回是否完整采集 240 行
static bool _capture(shot_sink_t sink) {
    s_next_row = 0;
    s_err = false;
    s_sink = sink;
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(NULL);
    s_sink = nullptr;
    return !s_err && s_next_row == SCREEN_H;
}

// ════════════════════════════════════════════════════════════
// 串口通道：RLE565 + Base64 + CRC32（两遍渲染，无整帧缓冲）
// ════════════════════════════════════════════════════════════

// 与 DHTProject encodeRle565 相同的 PackBits 风格编码（逐条编码，条间不跨越游程）
static size_t _rle565(const uint16_t* px, size_t n, uint8_t* out) {
    size_t o = 0, i = 0;
    while (i < n) {
        size_t run = 1;
        while (i + run < n && run < 128 && px[i + run] == px[i]) run++;
        if (run >= 2) {
            out[o++] = (uint8_t)(0x80 | (run - 1));
            out[o++] = (uint8_t)(px[i] & 0xFF);
            out[o++] = (uint8_t)(px[i] >> 8);
            i += run;
        } else {
            size_t lit = 1;
            while (i + lit < n && lit < 128) {
                if (i + lit + 1 < n && px[i + lit] == px[i + lit + 1]) break;
                lit++;
            }
            out[o++] = (uint8_t)(lit - 1);
            for (size_t k = 0; k < lit; k++) {
                out[o++] = (uint8_t)(px[i + k] & 0xFF);
                out[o++] = (uint8_t)(px[i + k] >> 8);
            }
            i += lit;
        }
    }
    return o;
}

static uint8_t* s_rle_buf  = nullptr;   // 单条编码缓冲（采集期间临时分配）
static size_t   s_rle_cap  = 0;
static size_t   s_rle_len  = 0;         // 累计编码长度
static uint32_t s_rle_crc  = 0;         // 累计 CRC32（与 zlib.crc32 兼容）

// Base64 流式编码状态
static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static uint8_t s_b64_carry[3];
static int     s_b64_nc = 0;
static char    s_b64_line[80];
static int     s_b64_nl = 0;

static void _b64_emit_line(void) {
    if (s_b64_nl == 0) return;
    s_b64_line[s_b64_nl++] = '\r';
    s_b64_line[s_b64_nl++] = '\n';
    Serial.write((const uint8_t*)s_b64_line, s_b64_nl);   // 整行一次写出，避免与日志行交错
    s_b64_nl = 0;
}

static void _b64_quad(const uint8_t* b, int n) {
    uint32_t v = ((uint32_t)b[0] << 16) | ((n > 1 ? b[1] : 0) << 8) | (n > 2 ? b[2] : 0);
    s_b64_line[s_b64_nl++] = kB64[(v >> 18) & 0x3F];
    s_b64_line[s_b64_nl++] = kB64[(v >> 12) & 0x3F];
    s_b64_line[s_b64_nl++] = n > 1 ? kB64[(v >> 6) & 0x3F] : '=';
    s_b64_line[s_b64_nl++] = n > 2 ? kB64[v & 0x3F] : '=';
    if (s_b64_nl >= 76) _b64_emit_line();
}

static void _b64_feed(const uint8_t* d, size_t n) {
    for (size_t i = 0; i < n; i++) {
        s_b64_carry[s_b64_nc++] = d[i];
        if (s_b64_nc == 3) { _b64_quad(s_b64_carry, 3); s_b64_nc = 0; }
    }
}

static void _b64_finish(void) {
    if (s_b64_nc > 0) { _b64_quad(s_b64_carry, s_b64_nc); s_b64_nc = 0; }
    _b64_emit_line();
}

// 第 1 遍：只统计长度与 CRC
static void _sink_count(const uint16_t* px, size_t n) {
    size_t len = _rle565(px, n, s_rle_buf);
    s_rle_crc = crc32_le(s_rle_crc, s_rle_buf, len);
    s_rle_len += len;
}

// 第 2 遍：编码并以 Base64 输出，同时再算一次 CRC 用于确认两遍一致
static void _sink_emit(const uint16_t* px, size_t n) {
    size_t len = _rle565(px, n, s_rle_buf);
    s_rle_crc = crc32_le(s_rle_crc, s_rle_buf, len);
    s_rle_len += len;
    _b64_feed(s_rle_buf, len);
}

void screenshot_serial(void) {
    // 单条最多 SCREEN_W*10 像素；最坏情况每 128 像素多 1 字节控制码
    s_rle_cap = (size_t)SCREEN_W * 10 * 2 + (SCREEN_W * 10) / 64 + 16;
    s_rle_buf = (uint8_t*)malloc(s_rle_cap);
    if (!s_rle_buf) { Serial.println("ERR: shot malloc failed"); return; }

    s_rle_len = 0; s_rle_crc = 0;
    bool ok = _capture(_sink_count);
    size_t   len1 = s_rle_len;
    uint32_t crc1 = s_rle_crc;
    if (!ok) {
        free(s_rle_buf); s_rle_buf = nullptr;
        Serial.println("ERR: capture failed");
        return;
    }

    Serial.flush();
    Serial.printf("<<<SHOT_BEGIN w=%d h=%d fmt=rle565 len=%u crc=%08lX>>>\r\n",
                  SCREEN_W, SCREEN_H, (unsigned)len1, (unsigned long)crc1);
    s_rle_len = 0; s_rle_crc = 0; s_b64_nc = 0; s_b64_nl = 0;
    ok = _capture(_sink_emit);
    _b64_finish();
    Serial.println("<<<SHOT_END>>>");
    Serial.flush();
    if (!ok || s_rle_len != len1 || s_rle_crc != crc1) {
        // 两遍之间画面发生变化（如时钟跳秒）——PC 端 CRC 校验会失败，重试即可
        Serial.println("ERR: frame changed between passes, retry");
    }
    free(s_rle_buf); s_rle_buf = nullptr;
}

// ════════════════════════════════════════════════════════════
// HTTP 通道：/screenshot.bmp（16 位 RGB565 BMP，自顶向下）
// ════════════════════════════════════════════════════════════
enum { SHOT_IDLE = 0, SHOT_REQUESTED, SHOT_RUNNING };

static volatile int     s_http_state = SHOT_IDLE;
static volatile bool    s_http_abort = false;
static StreamBufferHandle_t s_sb     = nullptr;
static SemaphoreHandle_t    s_done   = nullptr;

static void _sink_http(const uint16_t* px, size_t n) {
    if (s_http_abort || !s_sb) return;
    const uint8_t* p = (const uint8_t*)px;
    size_t left = n * 2;
    while (left > 0) {
        size_t sent = xStreamBufferSend(s_sb, p, left, pdMS_TO_TICKS(SHOT_SEND_MS));
        if (sent == 0) { s_http_abort = true; return; }   // 客户端过慢/断开
        p += sent; left -= sent;
    }
}

void screenshot_service(void) {
    if (s_http_state != SHOT_REQUESTED) return;
    s_http_state = SHOT_RUNNING;
    bool ok = _capture(_sink_http);
    if (!ok) s_http_abort = true;
    xSemaphoreGive(s_done);
}

static void _le16(uint8_t* p, uint16_t v) { p[0] = v & 0xFF; p[1] = v >> 8; }
static void _le32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (v >> (8 * i)) & 0xFF; }

esp_err_t screenshot_http_handler(httpd_req_t* req) {
    if (s_http_state != SHOT_IDLE) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "screenshot busy");
    }
    s_sb   = xStreamBufferCreate(SHOT_SB_SIZE, 1);
    s_done = xSemaphoreCreateBinary();
    if (!s_sb || !s_done) {
        if (s_sb)   { vStreamBufferDelete(s_sb); s_sb = nullptr; }
        if (s_done) { vSemaphoreDelete(s_done); s_done = nullptr; }
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "no memory");
    }
    s_http_abort = false;
    s_http_state = SHOT_REQUESTED;   // 交给 loop 线程渲染

    // BMP 头：14 + 40 + 12（BI_BITFIELDS 掩码），高度取负 = 自顶向下
    const uint32_t img = (uint32_t)SHOT_PIXELS * 2, off = 14 + 40 + 12;
    uint8_t hdr[off] = {'B', 'M'};
    _le32(hdr + 2, off + img); _le32(hdr + 10, off);
    _le32(hdr + 14, 40); _le32(hdr + 18, SCREEN_W); _le32(hdr + 22, (uint32_t)(-SCREEN_H));
    _le16(hdr + 26, 1); _le16(hdr + 28, 16); _le32(hdr + 30, 3); _le32(hdr + 34, img);
    _le32(hdr + 54, 0xF800); _le32(hdr + 58, 0x07E0); _le32(hdr + 62, 0x001F);

    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=\"pcdash_screen.bmp\"");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    bool ok = httpd_resp_send_chunk(req, (const char*)hdr, off) == ESP_OK;

    static uint8_t buf[2048];   // 同一时刻只有一个截图请求（state 互斥）
    size_t left = img;
    unsigned long t0 = millis();
    while (ok && left > 0 && !s_http_abort) {
        size_t n = xStreamBufferReceive(s_sb, buf, left < sizeof(buf) ? left : sizeof(buf),
                                        pdMS_TO_TICKS(SHOT_RECV_MS));
        if (n == 0) {
            if (millis() - t0 > SHOT_HTTP_MS) ok = false;
            continue;
        }
        if (httpd_resp_send_chunk(req, (const char*)buf, n) != ESP_OK) ok = false;
        left -= n;
    }
    if (!ok || left > 0) s_http_abort = true;

    // 始终等 loop 线程发出完成信号后再释放资源（loop 每轮都会接单，abort 后写端立即返回）
    unsigned long tw = millis();
    while (xSemaphoreTake(s_done, pdMS_TO_TICKS(50)) != pdTRUE) {
        while (xStreamBufferReceive(s_sb, buf, sizeof(buf), 0) > 0) {}   // 排空，避免写端阻塞
        if (millis() - tw > SHOT_HTTP_MS) {
            // loop 线程长时间未响应：宁可泄漏也不释放正在使用的资源，后续请求返回 busy
            Serial.println("[SHOT] 等待渲染线程超时，截图服务锁定");
            return ESP_FAIL;
        }
    }
    vStreamBufferDelete(s_sb); s_sb = nullptr;
    vSemaphoreDelete(s_done);  s_done = nullptr;
    s_http_state = SHOT_IDLE;

    if (ok && left == 0) return httpd_resp_send_chunk(req, NULL, 0);
    Serial.println("[SHOT] HTTP 截图中断");
    return ESP_FAIL;
}
