// camera_server.cpp — 按需启停轻量级 Web 摄像头服务（方案 A：单端口 + 串行抓拍）
// 设计要点：
//   1. WiFi 连接后仅启动 80 端口控制页，默认不初始化摄像头（0 帧缓冲、0 带宽、0 额外发热）；
//   2. 仅在网页手动点击开启或串口 CAM:ON 时才执行 esp_camera_init()；
//   3. 强制隔离至 LEDC_TIMER_3 / LEDC_CHANNEL_7，避免与 cc_led.ino analogWrite() / tone() 冲突；
//   4. 无 PSRAM 时优先尝试 CIF (400x296)，失败自动降级 QVGA (320x240)，默认 Q=10；
//      有 PSRAM 时 JPEG 双缓冲放 PSRAM（各 1MB），预览最高 HD，「高清截图」最高到传感器上限（OV5640=5MP）；
//   5. 自动识别传感器型号（如 OV5640），开启全套 ISP 调优与 AF 自动/手动对焦支持；
//   6. Web 前端使用 <canvas> 实现 0°/90°/180°/270° 旋转渲染与转正保存（0 额外 MCU 开销）。

#include <Arduino.h>
#include <WiFi.h>
#include <esp_camera.h>
#include <esp_http_server.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "config.h"
#include "data_model.h"
#include "camera_server.h"
#include "screenshot.h"

extern AppState app;
extern bool wifi_isConnected();

// ── 内部状态与互斥锁 ──────────────────────────────────────────
static portMUX_TYPE      s_mutex_init_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_cam_mutex      = NULL;
static httpd_handle_t    s_httpd          = NULL;

static volatile bool     s_cam_active     = false;
static unsigned long     s_last_active_ms = 0;

static char              s_sensor_name[20] = "--";
static bool              s_af_supported    = false;
static bool              s_af_ready        = false;

static framesize_t       s_cur_framesize   = FRAMESIZE_QVGA;
static framesize_t       s_max_framesize   = FRAMESIZE_QVGA;
static int               s_cur_quality     = 10;
static int               s_cur_vflip       = 1;
static int               s_cur_hmirror     = 0;
static int               s_cur_brightness  = 0;
static int               s_cur_contrast    = 0;
static int               s_cur_saturation  = 0;
static int               s_cur_sharpness   = 1;
static int               s_cur_ae_level    = 0;
static int               s_cur_wb_mode     = 0;
static int               s_cur_lenc        = 1;
static int               s_cur_aec2        = 1;
static int               s_cur_focus       = 0;
static char              s_last_error[128] = "";

// 确保互斥锁在多任务首次并发访问前安全创建
static void _ensure_mutex(void) {
    if (s_cam_mutex != NULL) return;
    portENTER_CRITICAL(&s_mutex_init_mux);
    if (s_cam_mutex == NULL) {
        s_cam_mutex = xSemaphoreCreateMutex();
    }
    portEXIT_CRITICAL(&s_mutex_init_mux);
}

static void _set_err(const char* msg, char* errBuf, size_t errBufSize) {
    strlcpy(s_last_error, msg ? msg : "", sizeof(s_last_error));
    if (errBuf && errBufSize > 0) {
        strlcpy(errBuf, s_last_error, errBufSize);
    }
}

// 支持的分辨率档位表（按像素数递增；网页下拉框由 /status 的 fs_opts 动态生成，避免前端写死枚举值）
typedef struct { framesize_t fs; const char* name; } cam_fs_opt_t;
static const cam_fs_opt_t CAM_FS_TABLE[] = {
    { FRAMESIZE_QQVGA,   "QQVGA (160x120)"  },
    { FRAMESIZE_240X240, "240x240"          },
    { FRAMESIZE_QVGA,    "QVGA (320x240)"   },
    { FRAMESIZE_CIF,     "CIF (400x296)"    },
    { FRAMESIZE_VGA,     "VGA (640x480)"    },
    { FRAMESIZE_SVGA,    "SVGA (800x600)"   },
    { FRAMESIZE_XGA,     "XGA (1024x768)"   },
    { FRAMESIZE_HD,      "HD (1280x720)"    },
    { FRAMESIZE_SXGA,    "SXGA (1280x1024)" },
    { FRAMESIZE_UXGA,    "UXGA (1600x1200)" },
    { FRAMESIZE_FHD,     "FHD (1920x1080)"  },
    { FRAMESIZE_QXGA,    "QXGA (2048x1536)" },
    { FRAMESIZE_QSXGA,   "QSXGA (2560x1920)" },   // OV5640 驱动上报的 max_size
    { FRAMESIZE_5MP,     "5MP (2592x1944)"  },
};
static const size_t CAM_FS_COUNT = sizeof(CAM_FS_TABLE) / sizeof(CAM_FS_TABLE[0]);

// 有 PSRAM 时的预览上限（再高则 WiFi 逐帧拉取过慢，高分辨率走「高清截图」）
#define CAM_PREVIEW_MAX_PSRAM   FRAMESIZE_HD
// 有 PSRAM 时的 JPEG 帧缓冲大小（×fb_count=2 → 约 2MB PSRAM），足以容纳 5MP Q≥10 的 JPEG
#define CAM_PSRAM_JPEG_BUF      (1024U * 1024U)

static framesize_t       s_preview_max     = FRAMESIZE_QVGA;   // 预览允许的最高档
// s_max_framesize 表示截图允许的最高档（无 PSRAM 时与预览上限相同）

static const char* _framesize_name(framesize_t fs) {
    for (size_t i = 0; i < CAM_FS_COUNT; i++) {
        if (CAM_FS_TABLE[i].fs == fs) return CAM_FS_TABLE[i].name;
    }
    return "UNKNOWN";
}

static bool _is_supported_framesize(int val) {
    for (size_t i = 0; i < CAM_FS_COUNT; i++) {
        if ((int)CAM_FS_TABLE[i].fs == val) return true;
    }
    return false;
}

// 输出不超过 maxFs 的档位 JSON 数组：[[枚举值,"名称"],...]
static size_t _append_fs_opts(char* buf, size_t bufSize, framesize_t maxFs) {
    size_t n = 0;
    n += snprintf(buf + n, bufSize - n, "[");
    bool first = true;
    for (size_t i = 0; i < CAM_FS_COUNT && n < bufSize; i++) {
        if (CAM_FS_TABLE[i].fs > maxFs) continue;
        n += snprintf(buf + n, bufSize - n, "%s[%d,\"%s\"]", first ? "" : ",",
                      (int)CAM_FS_TABLE[i].fs, CAM_FS_TABLE[i].name);
        first = false;
    }
    if (n < bufSize) n += snprintf(buf + n, bufSize - n, "]");
    return n;
}

static uint32_t _idle_left_sec(void) {
    if (!s_cam_active) return 0;
    unsigned long elapsed = millis() - s_last_active_ms;
    if (elapsed >= CAM_IDLE_TIMEOUT_MS) return 0;
    return (uint32_t)((CAM_IDLE_TIMEOUT_MS - elapsed) / 1000UL);
}

static esp_err_t _send_json(httpd_req_t* req, const char* status, const char* json) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    return httpd_resp_sendstr(req, json);
}

static void _build_status_json(char* buf, size_t bufSize, bool ok, const char* errMsg) {
    const char* err = errMsg ? errMsg : s_last_error;
    int n = snprintf(
        buf, bufSize,
        "{\"ok\":%s,\"active\":%s,\"mode\":%u,\"psram\":%s,"
        "\"sensor\":\"%s\",\"af_supported\":%s,\"af_ready\":%s,"
        "\"free_heap\":%u,\"max_block\":%u,"
        "\"framesize\":%d,\"max_framesize\":%d,\"framesize_name\":\"%s\","
        "\"quality\":%d,\"vflip\":%d,\"hmirror\":%d,"
        "\"brightness\":%d,\"contrast\":%d,\"saturation\":%d,\"sharpness\":%d,"
        "\"ae_level\":%d,\"wb_mode\":%d,\"lenc\":%d,\"aec2\":%d,\"focus\":%d,"
        "\"idle_left_s\":%lu,\"error\":\"%s\",\"preview_max\":%d,\"fs_opts\":",
        ok ? "true" : "false",
        s_cam_active ? "true" : "false",
        (unsigned)app.hardwareMode,
        psramFound() ? "true" : "false",
        s_sensor_name,
        s_af_supported ? "true" : "false",
        s_af_ready ? "true" : "false",
        (unsigned)ESP.getFreeHeap(),
        (unsigned)ESP.getMaxAllocHeap(),
        (int)s_cur_framesize,
        (int)s_max_framesize,
        _framesize_name(s_cur_framesize),
        s_cur_quality,
        s_cur_vflip,
        s_cur_hmirror,
        s_cur_brightness,
        s_cur_contrast,
        s_cur_saturation,
        s_cur_sharpness,
        s_cur_ae_level,
        s_cur_wb_mode,
        s_cur_lenc,
        s_cur_aec2,
        s_cur_focus,
        (unsigned long)_idle_left_sec(),
        err,
        (int)s_preview_max
    );
    if (n < 0 || (size_t)n >= bufSize) return;
    // 追加截图可用档位列表（预览档位由前端按 preview_max 过滤）
    size_t m = (size_t)n + _append_fs_opts(buf + n, bufSize - n, s_max_framesize);
    if (m + 1 < bufSize) {
        buf[m] = '}';
        buf[m + 1] = '\0';
    }
}

// ── 传感器 ISP 调优与 AF 辅助 ─────────────────────────────────
static void _apply_sensor_isp_defaults(sensor_t* s) {
    if (s == NULL) return;

    // 每次重新初始化摄像头时应用默认 ISP 增强参数（每个函数指针先判空，兼容多型号传感器）
    if (s->set_whitebal)      s->set_whitebal(s, 1);
    if (s->set_awb_gain)      s->set_awb_gain(s, 1);
    if (s->set_wb_mode)       s->set_wb_mode(s, s_cur_wb_mode);

    if (s->set_exposure_ctrl) s->set_exposure_ctrl(s, 1);
    if (s->set_aec2)          s->set_aec2(s, s_cur_aec2);
    if (s->set_ae_level)      s->set_ae_level(s, s_cur_ae_level);

    if (s->set_gain_ctrl)     s->set_gain_ctrl(s, 1);
    if (s->set_gainceiling)   s->set_gainceiling(s, GAINCEILING_4X);

    if (s->set_lenc)          s->set_lenc(s, s_cur_lenc);
    if (s->set_bpc)           s->set_bpc(s, 1);
    if (s->set_wpc)           s->set_wpc(s, 1);
    if (s->set_raw_gma)       s->set_raw_gma(s, 1);

    if (s->set_sharpness)     s->set_sharpness(s, s_cur_sharpness);
    if (s->set_contrast)      s->set_contrast(s, s_cur_contrast);
    if (s->set_saturation)    s->set_saturation(s, s_cur_saturation);
    if (s->set_brightness)    s->set_brightness(s, s_cur_brightness);

    if (s->set_vflip)         s->set_vflip(s, s_cur_vflip);
    if (s->set_hmirror)       s->set_hmirror(s, s_cur_hmirror);

    // OV3660 传感器默认饱和度偏高，做温和修正
    if (s->id.PID == OV3660_PID && s->set_saturation) {
        s_cur_saturation = -1;
        s->set_saturation(s, s_cur_saturation);
    }
}

static void _wait_af_settle(sensor_t* s, uint32_t timeoutMs, bool* outFocused, bool* outBusy, uint8_t* outRaw) {
    bool focused = false;
    bool busy = false;
    uint8_t raw = 0;

    if (s != NULL && s->af_get_status != NULL) {
        unsigned long start = millis();
        while (millis() - start < timeoutMs) {
            if (s->af_get_status(s, &raw, &focused, &busy) == 0 && !busy) {
                break;
            }
            delay(40);
        }
    }

    if (outFocused) *outFocused = focused;
    if (outBusy)    *outBusy    = busy;
    if (outRaw)     *outRaw     = raw;
}

static void _init_camera_config(camera_config_t* cfg, framesize_t fs, int quality, bool hasPsram) {
    *cfg = {};
    cfg->pin_pwdn         = CAM_PIN_PWDN;
    cfg->pin_reset        = CAM_PIN_RESET;
    cfg->pin_xclk         = CAM_PIN_XCLK;
    cfg->pin_sccb_sda     = CAM_PIN_SIOD;
    cfg->pin_sccb_scl     = CAM_PIN_SIOC;
    cfg->pin_d0           = CAM_PIN_Y2;
    cfg->pin_d1           = CAM_PIN_Y3;
    cfg->pin_d2           = CAM_PIN_Y4;
    cfg->pin_d3           = CAM_PIN_Y5;
    cfg->pin_d4           = CAM_PIN_Y6;
    cfg->pin_d5           = CAM_PIN_Y7;
    cfg->pin_d6           = CAM_PIN_Y8;
    cfg->pin_d7           = CAM_PIN_Y9;
    cfg->pin_vsync        = CAM_PIN_VSYNC;
    cfg->pin_href         = CAM_PIN_HREF;
    cfg->pin_pclk         = CAM_PIN_PCLK;

    cfg->xclk_freq_hz     = 20000000;
    // 严格隔离到高位 LEDC 资源，避免与 cc_led.ino analogWrite() / tone() 抢占 TIMER_0/CHANNEL_0
    cfg->ledc_timer       = LEDC_TIMER_3;
    cfg->ledc_channel     = LEDC_CHANNEL_7;
    cfg->sccb_i2c_port    = 0;
    cfg->pixel_format     = PIXFORMAT_JPEG;
    cfg->frame_size       = fs;
    cfg->jpeg_quality     = quality;
    cfg->jpeg_buffer_size = 0;

    if (hasPsram) {
        cfg->fb_count     = 2;
        cfg->fb_location  = CAMERA_FB_IN_PSRAM;
        cfg->grab_mode    = CAMERA_GRAB_LATEST;
        // 显式指定 JPEG 帧缓冲大小：默认按初始化分辨率分配，之后切到更高档会溢出 (FB-OVF)
        cfg->jpeg_buffer_size = CAM_PSRAM_JPEG_BUF;
    } else {
        cfg->fb_count     = 1;
        cfg->fb_location  = CAMERA_FB_IN_DRAM;
        cfg->grab_mode    = CAMERA_GRAB_WHEN_EMPTY;
    }
}

// ── 深色玻璃拟态响应式管理页（存入 Flash PROGMEM，0 RAM 驻留）──
static const char CAM_INDEX_HTML[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1">
<title>PCDash Web 摄像头</title>
<style>
:root{color-scheme:dark;--bg:#020617;--card:rgba(15,23,42,.82);--bd:rgba(148,163,184,.18);--tx:#e2e8f0;--mut:#94a3b8;--pri:#38bdf8;--ok:#22c55e;--err:#ef4444;--warn:#f59e0b}
*{box-sizing:border-box;margin:0;padding:0}
body{font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,"Microsoft YaHei",sans-serif;background:radial-gradient(circle at top,#0f172a 0%,var(--bg) 55%);color:var(--tx);min-height:100vh;padding:16px}
.wrap{max-width:760px;margin:0 auto;display:flex;flex-direction:column;gap:14px}
.card{background:var(--card);backdrop-filter:blur(12px);border:1px solid var(--bd);border-radius:16px;padding:16px;box-shadow:0 12px 32px rgba(2,6,23,.45)}
.hdr{display:flex;align-items:center;justify-content:space-between;gap:10px;flex-wrap:wrap}
.title{font-size:1.15rem;font-weight:700;letter-spacing:.3px}
.badge{display:inline-flex;align-items:center;gap:6px;padding:5px 12px;border-radius:999px;font-size:.82rem;font-weight:600;border:1px solid var(--bd);background:rgba(30,41,59,.8);transition:.2s}
.dot{width:8px;height:8px;border-radius:50%;background:var(--mut);transition:.2s}
.badge.on{color:#86efac;border-color:rgba(34,197,94,.4);background:rgba(20,83,45,.35)}
.badge.on .dot{background:var(--ok);box-shadow:0 0 8px var(--ok)}
.metrics{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-top:12px}
.m{background:rgba(2,6,23,.55);border:1px solid rgba(148,163,184,.12);border-radius:10px;padding:8px 10px}
.mk{font-size:.72rem;color:var(--mut);margin-bottom:2px}
.mv{font-size:.86rem;font-weight:600;font-variant-numeric:tabular-nums;word-break:break-word}
.btns{display:flex;gap:8px;flex-wrap:wrap;margin-bottom:12px}
button{flex:1;min-width:96px;border:none;border-radius:11px;padding:10px 12px;font-size:.88rem;font-weight:600;color:#fff;cursor:pointer;transition:transform .12s,opacity .15s,background .15s}
button:active{transform:scale(.97)}
button:disabled{opacity:.4;cursor:not-allowed}
.b-start{background:linear-gradient(135deg,#0284c7,#2563eb)}
.b-stop{background:linear-gradient(135deg,#dc2626,#991b1b)}
.b-af{background:linear-gradient(135deg,#7c3aed,#4f46e5)}
.b-save{background:linear-gradient(135deg,#0f766e,#0d9488)}
.view{position:relative;width:100%;max-width:640px;margin:0 auto;aspect-ratio:4/3;border-radius:12px;overflow:hidden;background:#020617;border:1px solid rgba(148,163,184,.15);display:flex;align-items:center;justify-content:center;transition:aspect-ratio .2s ease}
.view canvas{max-width:100%;max-height:100%;width:100%;height:100%;object-fit:contain;display:none}
.ph{padding:24px;text-align:center;color:var(--mut);font-size:.92rem;line-height:1.6}
.msg{margin-top:10px;min-height:1.2em;font-size:.84rem;color:var(--warn);word-break:break-word}
.msg.ok{color:#86efac}
.msg.err{color:#fca5a5}
.sec{font-size:.78rem;color:var(--mut);font-weight:600;margin-bottom:8px;letter-spacing:.3px}
.rot-grp{display:flex;gap:8px;margin-bottom:14px}
.rot-btn{flex:1;min-width:0;padding:8px 0;border-radius:9px;background:rgba(30,41,59,.75);border:1px solid var(--bd);color:var(--tx);font-size:.85rem}
.rot-btn.act{background:linear-gradient(135deg,#0284c7,#0ea5e9);border-color:rgba(56,189,248,.6);color:#fff}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:12px}
.ctrl{display:flex;flex-direction:column;gap:6px}
.ctrl.full{grid-column:1/-1}
.ctrl label{font-size:.8rem;color:var(--mut);display:flex;justify-content:space-between}
select,input[type=range]{width:100%;accent-color:var(--pri)}
select{background:#0f172a;color:var(--tx);border:1px solid var(--bd);border-radius:9px;padding:8px 10px;font-size:.86rem}
.toggles{display:grid;grid-template-columns:repeat(2,1fr);gap:8px;grid-column:1/-1}
.tg{display:flex;align-items:center;justify-content:space-between;background:rgba(2,6,23,.48);border:1px solid rgba(148,163,184,.14);border-radius:10px;padding:9px 12px;font-size:.84rem}
.tg input{width:18px;height:18px;accent-color:var(--pri)}
.note{font-size:.76rem;color:var(--mut);line-height:1.5;text-align:center}
@media(max-width:520px){.metrics{grid-template-columns:1fr 1fr}.grid{grid-template-columns:1fr}.toggles{grid-template-columns:1fr}}
</style>
</head>
<body>
<div class="wrap">
  <div class="card">
    <div class="hdr">
      <div class="title">PCDash Web 摄像头</div>
      <div id="badge" class="badge"><span class="dot"></span><span id="badgeTxt">已关闭</span></div>
    </div>
    <div class="metrics">
      <div class="m"><div class="mk">传感器 / 分辨率</div><div id="mRes" class="mv">--</div></div>
      <div class="m"><div class="mk">空闲堆内存</div><div id="mHeap" class="mv">--</div></div>
      <div class="m"><div class="mk">单帧耗时</div><div id="mLat" class="mv">--</div></div>
    </div>
  </div>

  <div class="card">
    <div class="btns">
      <button id="btnStart" class="b-start" onclick="startCam()">开启摄像头</button>
      <button id="btnStop" class="b-stop" onclick="stopCam()" disabled>关闭摄像头</button>
      <button id="btnAF" class="b-af" onclick="triggerAF()" disabled style="display:none">自动对焦</button>
      <button id="btnSave" class="b-save" onclick="saveFrame()" disabled>高清截图</button>
    </div>
    <div id="viewBox" class="view">
      <canvas id="viewCanvas"></canvas>
      <div id="ph" class="ph">摄像头未开启（省电待机中）<br>点击上方「开启摄像头」启动画面</div>
    </div>
    <div id="msg" class="msg"></div>
  </div>

  <div class="card">
    <div class="sec">画面旋转（前端 Canvas 实时旋转，保存同步转正，浏览器自动记忆）</div>
    <div class="rot-grp">
      <button class="rot-btn" data-rot="0" onclick="setRot(0)">0°</button>
      <button class="rot-btn" data-rot="90" onclick="setRot(90)">90°</button>
      <button class="rot-btn" data-rot="180" onclick="setRot(180)">180°</button>
      <button class="rot-btn" data-rot="270" onclick="setRot(270)">270°</button>
    </div>
    <div class="grid">
      <div class="ctrl">
        <label for="fps"><span>刷新速率</span></label>
        <select id="fps">
          <option value="500">2 FPS（省流量 / 500ms）</option>
          <option value="250" selected>4 FPS（默认 / 250ms）</option>
          <option value="160">6 FPS（流畅 / 160ms）</option>
        </select>
      </div>
      <div class="ctrl">
        <label for="framesize"><span>预览分辨率</span></label>
        <select id="framesize" onchange="setParam('framesize',this.value)"></select>
      </div>
      <div class="ctrl">
        <label for="snapfs"><span>截图分辨率（原始 JPEG）</span></label>
        <select id="snapfs" onchange="saveSnapFs()"></select>
      </div>
      <div class="ctrl">
        <label for="wb_mode"><span>白平衡模式</span></label>
        <select id="wb_mode" onchange="setParam('wb_mode',this.value)">
          <option value="0">自动 (Auto)</option>
          <option value="1">晴天 (Sunny)</option>
          <option value="2">阴天 (Cloudy)</option>
          <option value="3">办公室日光灯 (Office)</option>
          <option value="4">居家暖光 (Home)</option>
        </select>
      </div>
      <div class="ctrl">
        <label for="quality"><span>JPEG 画质（越小越清晰）</span><span id="qVal">10</span></label>
        <input id="quality" type="range" min="6" max="35" value="10" oninput="qVal.textContent=this.value" onchange="setParam('quality',this.value)">
      </div>
      <div class="ctrl">
        <label for="ae_level"><span>曝光补偿 (AE)</span><span id="aeVal">0</span></label>
        <input id="ae_level" type="range" min="-2" max="2" value="0" oninput="aeVal.textContent=this.value" onchange="setParam('ae_level',this.value)">
      </div>
      <div class="ctrl">
        <label for="brightness"><span>亮度</span><span id="bVal">0</span></label>
        <input id="brightness" type="range" min="-2" max="2" value="0" oninput="bVal.textContent=this.value" onchange="setParam('brightness',this.value)">
      </div>
      <div class="ctrl">
        <label for="contrast"><span>对比度</span><span id="cVal">0</span></label>
        <input id="contrast" type="range" min="-2" max="2" value="0" oninput="cVal.textContent=this.value" onchange="setParam('contrast',this.value)">
      </div>
      <div class="ctrl">
        <label for="saturation"><span>饱和度</span><span id="satVal">0</span></label>
        <input id="saturation" type="range" min="-2" max="2" value="0" oninput="satVal.textContent=this.value" onchange="setParam('saturation',this.value)">
      </div>
      <div class="ctrl">
        <label for="sharpness"><span>锐度</span><span id="shVal">1</span></label>
        <input id="sharpness" type="range" min="-2" max="2" value="1" oninput="shVal.textContent=this.value" onchange="setParam('sharpness',this.value)">
      </div>
      <div class="ctrl" id="focusWrap" style="display:none">
        <label for="focus"><span>手动对焦 (0~255)</span><span id="fVal">0</span></label>
        <input id="focus" type="range" min="0" max="255" value="0" oninput="fVal.textContent=this.value" onchange="setParam('focus',this.value)">
      </div>
      <div class="toggles">
        <label class="tg"><span>镜头校正 (LENC)</span><input id="lenc" type="checkbox" checked onchange="setParam('lenc',this.checked?1:0)"></label>
        <label class="tg"><span>进阶曝光 (AEC2)</span><input id="aec2" type="checkbox" checked onchange="setParam('aec2',this.checked?1:0)"></label>
        <label class="tg"><span>垂直翻转</span><input id="vflip" type="checkbox" checked onchange="setParam('vflip',this.checked?1:0)"></label>
        <label class="tg"><span>水平镜像</span><input id="hmirror" type="checkbox" onchange="setParam('hmirror',this.checked?1:0)"></label>
      </div>
    </div>
  </div>
  <div class="note">按需架构：关闭页面或闲置 3 分钟自动释放摄像头硬件与内存 · 单端口串行抓拍 · 0 额外 MCU 旋转开销</div>
</div>
<script>
const $=id=>document.getElementById(id);
// 档位列表由 /status 的 fs_opts 下发（[[枚举值,'名称'],...]），不在前端写死枚举值
let FS_OPTS=[];
let active=false,afReady=false,timer=null,loading=false,reqAt=0,lastImg=null,snapping=false;
let rot=0;
try{
  const saved=Number(localStorage.getItem('pcdash_cam_rot'));
  if([0,90,180,270].includes(saved)) rot=saved;
}catch(e){}

function showMsg(txt,cls){
  const el=$('msg');
  el.textContent=txt||'';
  el.className='msg'+(cls?' '+cls:'');
}

function updateRotUI(){
  document.querySelectorAll('.rot-btn').forEach(b=>{
    b.classList.toggle('act',Number(b.dataset.rot)===rot);
  });
}

function drawFrame(img){
  if(!img||!img.naturalWidth) return;
  const cvs=$('viewCanvas');
  const ctx=cvs.getContext('2d');
  const w=img.naturalWidth,h=img.naturalHeight;
  const swap=(rot===90||rot===270);
  const cw=swap?h:w,ch=swap?w:h;
  if(cvs.width!==cw) cvs.width=cw;
  if(cvs.height!==ch) cvs.height=ch;
  $('viewBox').style.aspectRatio=`${cw}/${ch}`;
  ctx.save();
  ctx.clearRect(0,0,cw,ch);
  ctx.translate(cw/2,ch/2);
  ctx.rotate(rot*Math.PI/180);
  ctx.drawImage(img,-w/2,-h/2);
  ctx.restore();
}

function setRot(deg){
  rot=deg;
  try{localStorage.setItem('pcdash_cam_rot',String(deg));}catch(e){}
  updateRotUI();
  if(lastImg) drawFrame(lastImg);
  else $('viewBox').style.aspectRatio=(deg===90||deg===270)?'3/4':'4/3';
}

function fillFramesizes(maxFs,cur){
  const sel=$('framesize');
  const key=maxFs+'|'+FS_OPTS.length;
  if(sel.dataset.max!==key){
    const opts=FS_OPTS.filter(([v])=>v<=maxFs);
    sel.innerHTML=opts.map(([v,t])=>`<option value="${v}">${t}</option>`).join('');
    sel.dataset.max=key;
  }
  sel.value=String(cur);
}

// 截图分辨率下拉框：全部可用档位，默认选最高档，浏览器记忆上次选择
function fillSnapFs(){
  const sel=$('snapfs');
  const key=String(FS_OPTS.length?FS_OPTS[FS_OPTS.length-1][0]:0);
  if(sel.dataset.max===key) return;
  const opts=FS_OPTS.filter(([v])=>v>=(FS_OPTS.find(([,t])=>t.startsWith('VGA'))||[0])[0]);
  sel.innerHTML=opts.map(([v,t])=>`<option value="${v}">${t}</option>`).join('');
  sel.dataset.max=key;
  let saved=null;
  try{saved=localStorage.getItem('pcdash_cam_snapfs');}catch(e){}
  if(saved&&opts.some(([v])=>String(v)===saved)) sel.value=saved;
  else if(opts.length) sel.value=String(opts[opts.length-1][0]);
}

function saveSnapFs(){
  try{localStorage.setItem('pcdash_cam_snapfs',$('snapfs').value);}catch(e){}
}

function syncRange(id,valId,v){
  const el=$(id);
  if(document.activeElement!==el){
    el.value=v;
    $(valId).textContent=v;
  }
}

function applyStatus(d){
  active=!!d.active;
  afReady=!!d.af_ready;
  $('badge').className='badge'+(active?' on':'');
  $('badgeTxt').textContent=active?`运行中 · 休眠倒计时 ${d.idle_left_s||0}s`:'已关闭';
  const sName=(d.sensor&&d.sensor!=='--')?`${d.sensor} · `:'';
  $('mRes').textContent=sName+(d.framesize_name||'--');
  $('mHeap').textContent=d.free_heap?`${(d.free_heap/1024).toFixed(1)} KB`:'--';
  $('btnStart').disabled=active;
  $('btnStop').disabled=!active;
  $('btnSave').disabled=!active||snapping;
  const btnAF=$('btnAF');
  if(afReady){
    btnAF.style.display='';
    btnAF.disabled=!active;
    $('focusWrap').style.display='';
  }else{
    btnAF.style.display='none';
    btnAF.disabled=true;
    $('focusWrap').style.display='none';
  }
  syncRange('quality','qVal',d.quality);
  syncRange('ae_level','aeVal',d.ae_level??0);
  syncRange('brightness','bVal',d.brightness??0);
  syncRange('contrast','cVal',d.contrast??0);
  syncRange('saturation','satVal',d.saturation??0);
  syncRange('sharpness','shVal',d.sharpness??1);
  syncRange('focus','fVal',d.focus??0);
  $('wb_mode').value=String(d.wb_mode??0);
  $('lenc').checked=!!d.lenc;
  $('aec2').checked=!!d.aec2;
  $('vflip').checked=!!d.vflip;
  $('hmirror').checked=!!d.hmirror;
  if(Array.isArray(d.fs_opts)&&d.fs_opts.length) FS_OPTS=d.fs_opts;
  fillFramesizes(d.preview_max??d.max_framesize??6,d.framesize??6);
  fillSnapFs();
  if(active){
    $('viewCanvas').style.display='block';
    $('ph').style.display='none';
  }else{
    $('viewCanvas').style.display='none';
    $('ph').style.display='block';
    $('mLat').textContent='--';
    lastImg=null;
    $('btnSave').disabled=true;
  }
}

async function fetchStatus(){
  try{
    const r=await fetch('/api/camera/status',{cache:'no-store'});
    const d=await r.json();
    applyStatus(d);
    if(d.active&&!loading&&!timer&&!document.hidden) scheduleNext(50);
    if(!d.active) stopLoop();
  }catch(e){}
}

function stopLoop(){
  if(timer){clearTimeout(timer);timer=null;}
  loading=false;
}

function scheduleNext(ms){
  if(timer) clearTimeout(timer);
  if(!active||document.hidden||snapping) return;
  timer=setTimeout(loadFrame,ms);
}

function loadFrame(){
  timer=null;
  if(!active||document.hidden||loading) return;
  loading=true;
  reqAt=performance.now();
  const fail=()=>{
    loading=false;
    $('mLat').textContent='错误';
    if(active) fetchStatus().then(()=>{if(active) scheduleNext(800);});
  };
  // 以 blob 方式拉取，便于显示单帧大小（KB）；请求串行，上一帧未完成不会发下一帧
  fetch(`/api/camera/capture?t=${Date.now()}`,{cache:'no-store'}).then(r=>{
    if(!r.ok) throw new Error(r.status);
    return r.blob();
  }).then(blob=>{
    const url=URL.createObjectURL(blob);
    const img=new Image();
    img.onload=()=>{
      URL.revokeObjectURL(url);
      loading=false;
      lastImg=img;
      drawFrame(img);
      if(!snapping) $('btnSave').disabled=!active;
      const dt=Math.round(performance.now()-reqAt);
      $('mLat').textContent=`${dt} ms · ${(blob.size/1024).toFixed(0)} KB`;
      scheduleNext(Number($('fps').value)||250);
    };
    img.onerror=()=>{URL.revokeObjectURL(url);fail();};
    img.src=url;
  }).catch(fail);
}

async function startCam(){
  $('btnStart').disabled=true;
  showMsg('正在初始化摄像头与 ISP 参数...','');
  try{
    const r=await fetch('/api/camera/start',{method:'POST',cache:'no-store'});
    const d=await r.json();
    applyStatus(d);
    if(r.ok&&d.ok){
      const afTip=d.af_ready?'（自动对焦已就绪）':(d.af_supported?'（AF固件未响应，按定焦运行）':'');
      showMsg(`摄像头已开启 ${d.sensor||''} ${d.framesize_name||''}${afTip}`,'ok');
      scheduleNext(60);
    }else{
      showMsg(d.error||'开启失败','err');
    }
  }catch(e){
    $('btnStart').disabled=false;
    showMsg('请求失败，请检查设备连接','err');
  }
}

async function stopCam(){
  stopLoop();
  $('btnStop').disabled=true;
  showMsg('正在关闭摄像头并释放内存...','');
  try{
    const r=await fetch('/api/camera/stop',{method:'POST',cache:'no-store'});
    const d=await r.json();
    applyStatus(d);
    showMsg('已关闭，内存已回收','ok');
  }catch(e){
    showMsg('关闭请求失败','err');
  }
}

async function triggerAF(){
  if(!active||!afReady) return;
  $('btnAF').disabled=true;
  showMsg('正在自动对焦...','');
  try{
    const r=await fetch('/api/camera/af',{method:'POST',cache:'no-store'});
    const d=await r.json();
    if(r.ok&&d.ok){
      showMsg(d.af_focused?'自动对焦完成（已合焦）':'对焦指令已执行（如仍虚可微调手动对焦）','ok');
    }else{
      showMsg(d.error||'自动对焦失败','err');
    }
  }catch(e){
    showMsg('自动对焦请求失败','err');
  }finally{
    $('btnAF').disabled=!active||!afReady;
  }
}

function downloadBlob(blob,name){
  const url=URL.createObjectURL(blob);
  const a=document.createElement('a');
  a.href=url;
  a.download=name;
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(()=>URL.revokeObjectURL(url),1500);
}

// 高清截图：设备端临时切到截图档位抓一帧原始 JPEG；0° 时直接保存原图（不经 canvas 二次编码），
// 其他角度在浏览器内旋转后以 0.95 画质重新编码
async function saveFrame(){
  if(!active||snapping) return;
  const fs=$('snapfs').value;
  const fsName=($('snapfs').selectedOptions[0]||{}).textContent||fs;
  snapping=true;
  stopLoop();
  $('btnSave').disabled=true;
  showMsg(`正在拍摄 ${fsName} 高清截图...`,'');
  const t0=performance.now();
  try{
    const r=await fetch(`/api/camera/snapshot?fs=${encodeURIComponent(fs)}&t=${Date.now()}`,{cache:'no-store'});
    if(!r.ok){
      let err='截图失败';
      try{err=(await r.json()).error||err;}catch(e){}
      throw new Error(err);
    }
    const blob=await r.blob();
    const dims=r.headers.get('X-Frame-Size')||'';
    const dt=Math.round(performance.now()-t0);
    const stamp=Date.now();
    const tag=dims?`_${dims}`:'';
    if(rot===0){
      downloadBlob(blob,`pcdash_cam${tag}_${stamp}.jpg`);
    }else{
      const url=URL.createObjectURL(blob);
      const img=new Image();
      await new Promise((ok,ng)=>{img.onload=ok;img.onerror=ng;img.src=url;});
      URL.revokeObjectURL(url);
      const w=img.naturalWidth,h=img.naturalHeight,swap=(rot===90||rot===270);
      const cvs=document.createElement('canvas');
      cvs.width=swap?h:w;cvs.height=swap?w:h;
      const ctx=cvs.getContext('2d');
      ctx.translate(cvs.width/2,cvs.height/2);
      ctx.rotate(rot*Math.PI/180);
      ctx.drawImage(img,-w/2,-h/2);
      const out=await new Promise(res=>cvs.toBlob(res,'image/jpeg',0.95));
      if(!out) throw new Error('旋转编码失败');
      downloadBlob(out,`pcdash_cam${tag}_${rot}deg_${stamp}.jpg`);
    }
    showMsg(`已保存 ${dims||fsName} 截图（${(blob.size/1024).toFixed(0)} KB，耗时 ${dt} ms）`,'ok');
  }catch(e){
    showMsg(e.message||'截图请求失败','err');
  }finally{
    snapping=false;
    $('btnSave').disabled=!active;
    if(active) scheduleNext(100);
  }
}

async function setParam(k,v){
  try{
    const r=await fetch(`/api/camera/control?var=${encodeURIComponent(k)}&val=${encodeURIComponent(v)}`,{cache:'no-store'});
    const d=await r.json();
    if(!r.ok||!d.ok){showMsg(d.error||'参数设置失败','err');}
    else{showMsg(`已更新 ${k}=${v}`,'ok');applyStatus(d);}
  }catch(e){showMsg('参数请求失败','err');}
}

document.addEventListener('visibilitychange',()=>{
  if(document.hidden){stopLoop();}
  else if(active){scheduleNext(100);}
});

updateRotUI();
$('viewBox').style.aspectRatio=(rot===90||rot===270)?'3/4':'4/3';
fetchStatus();
setInterval(fetchStatus,5000);
</script>
</body>
</html>
)rawliteral";

// ── 摄像头启停与状态管理 ──────────────────────────────────────
bool camera_server_is_httpd_running(void) {
    return (s_httpd != NULL);
}

bool camera_server_is_cam_active(void) {
    return s_cam_active;
}

bool camera_server_start_cam(char* errBuf, size_t errBufSize) {
    _ensure_mutex();
    if (s_cam_mutex == NULL) {
        _set_err("互斥锁创建失败", errBuf, errBufSize);
        return false;
    }

    if (xSemaphoreTake(s_cam_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
        _set_err("摄像头正忙，请稍后重试", errBuf, errBufSize);
        return false;
    }

    if (s_cam_active) {
        s_last_active_ms = millis();
        xSemaphoreGive(s_cam_mutex);
        return true;
    }

    // MODE 3 (MAX98357A I2S) 借用 GPIO13 (CAM_PCLK)，硬件互斥
    if (app.hardwareMode == HW_MODE_I2S_LEGACY) {
        _set_err("MODE 3 占用 GPIO13 (CAM_PCLK)，请先切换至 MODE 1/2/4/5", errBuf, errBufSize);
        Serial.printf("[CAM] 拒绝启动: %s\n", s_last_error);
        xSemaphoreGive(s_cam_mutex);
        return false;
    }

    const bool hasPsram = psramFound();
    if (!hasPsram) {
        const uint32_t freeHeap = ESP.getFreeHeap();
        const uint32_t maxBlock = ESP.getMaxAllocHeap();
        if (freeHeap < CAM_MIN_FREE_HEAP_DRAM || maxBlock < CAM_MIN_MAX_BLK_DRAM) {
            char msg[128];
            snprintf(msg, sizeof(msg), "内存不足 (free=%u max=%u)，请关闭其他占用或稍后再试",
                     (unsigned)freeHeap, (unsigned)maxBlock);
            _set_err(msg, errBuf, errBufSize);
            Serial.printf("[CAM] 拒绝启动: %s\n", s_last_error);
            xSemaphoreGive(s_cam_mutex);
            return false;
        }
    }

    Serial.printf("[CAM] 初始化前堆状态: free=%u max=%u PSRAM=%s\n",
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getMaxAllocHeap(),
                  hasPsram ? "ON" : "OFF");

    camera_config_t config = {};
    esp_err_t err = ESP_FAIL;

    if (hasPsram) {
        s_cur_framesize = FRAMESIZE_VGA;
        s_max_framesize = FRAMESIZE_5MP;            // 初始化后按传感器实际能力收窄
        s_preview_max   = CAM_PREVIEW_MAX_PSRAM;
        s_cur_quality   = 10;
        _init_camera_config(&config, s_cur_framesize, s_cur_quality, true);
        err = esp_camera_init(&config);
    } else {
        // 无 PSRAM 下优先尝试 CIF (400x296，像素较 QVGA 提升 54%)，失败自动降级回 QVGA
        s_cur_quality = 10;
        _init_camera_config(&config, FRAMESIZE_CIF, s_cur_quality, false);
        err = esp_camera_init(&config);
        if (err == ESP_OK) {
            s_cur_framesize = FRAMESIZE_CIF;
            s_max_framesize = FRAMESIZE_CIF;
            s_preview_max   = FRAMESIZE_CIF;
        } else {
            Serial.printf("[CAM] CIF 初始化失败 (0x%x)，自动降级至 QVGA 重试...\n", (unsigned)err);
            esp_camera_deinit();
            _init_camera_config(&config, FRAMESIZE_QVGA, s_cur_quality, false);
            err = esp_camera_init(&config);
            s_cur_framesize = FRAMESIZE_QVGA;
            s_max_framesize = FRAMESIZE_QVGA;
            s_preview_max   = FRAMESIZE_QVGA;
        }
    }

    if (err != ESP_OK) {
        char msg[128];
        snprintf(msg, sizeof(msg), "初始化失败 0x%x (请检查摄像头FPC排线接触或供电)", (unsigned)err);
        _set_err(msg, errBuf, errBufSize);
        Serial.printf("[CAM] %s\n", s_last_error);
        xSemaphoreGive(s_cam_mutex);
        return false;
    }

    s_af_supported = false;
    s_af_ready     = false;
    strlcpy(s_sensor_name, "UNKNOWN", sizeof(s_sensor_name));

    sensor_t* s = esp_camera_sensor_get();
    if (s != NULL) {
        camera_sensor_info_t* info = esp_camera_sensor_get_info(&s->id);
        if (info != NULL && info->name != NULL) {
            strlcpy(s_sensor_name, info->name, sizeof(s_sensor_name));
            // 截图上限按传感器能力收窄（OV2640=UXGA, OV3660=QXGA, OV5640=5MP）
            if (hasPsram && info->max_size < s_max_framesize) s_max_framesize = info->max_size;
            if (s_preview_max > s_max_framesize) s_preview_max = s_max_framesize;
        } else {
            snprintf(s_sensor_name, sizeof(s_sensor_name), "PID_0x%04X", (unsigned)s->id.PID);
        }

        // 重置运行期默认 ISP 参数，避免残留上次异常值
        s_cur_vflip      = 1;
        s_cur_hmirror    = 0;
        s_cur_brightness = 0;
        s_cur_contrast   = 0;
        s_cur_saturation = 0;
        s_cur_sharpness  = 1;
        s_cur_ae_level   = 0;
        s_cur_wb_mode    = 0;
        s_cur_lenc       = 1;
        s_cur_aec2       = 1;
        s_cur_focus      = 0;
        _apply_sensor_isp_defaults(s);

        // 自动对焦（AF）探测与固件初始化（OV5640 VCM 模组）
        if (s->af_is_supported != NULL && s->af_is_supported(s)) {
            s_af_supported = true;
            if (s->af_init != NULL) {
                int afErr = s->af_init(s, 2000);
                if (afErr == 0) {
                    s_af_ready = true;
                    if (s->af_set_mode != NULL) s->af_set_mode(s, 0);
                    if (s->af_trigger != NULL)  s->af_trigger(s);
                    bool focused = false, busy = false;
                    uint8_t raw = 0;
                    _wait_af_settle(s, 800, &focused, &busy, &raw);
                    Serial.printf("[CAM] AF 自动对焦已就绪 (focused=%d, busy=%d, raw=0x%02X)\n",
                                  focused ? 1 : 0, busy ? 1 : 0, (unsigned)raw);
                } else {
                    Serial.printf("[CAM] 检测到支持 AF，但 af_init 返回 %d (按定焦继续运行)\n", afErr);
                }
            }
        } else {
            Serial.println("[CAM] 当前传感器/驱动未启用 AF");
        }
    }

    // 丢弃 5 帧预热，使自动曝光、自动白平衡与对焦充分收敛
    for (int i = 0; i < 5; i++) {
        camera_fb_t* warmup = esp_camera_fb_get();
        if (warmup != NULL) {
            esp_camera_fb_return(warmup);
        }
        delay(30);
    }

    s_cam_active = true;
    s_last_active_ms = millis();
    s_last_error[0] = '\0';
    Serial.printf("[CAM] 已开启 (%s, %s, Q=%d, AF=%s, free=%u, max=%u)\n",
                  s_sensor_name,
                  _framesize_name(s_cur_framesize),
                  s_cur_quality,
                  s_af_ready ? "READY" : (s_af_supported ? "INIT_FAIL" : "NO"),
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getMaxAllocHeap());

    xSemaphoreGive(s_cam_mutex);
    return true;
}

void camera_server_stop_cam(const char* reason) {
    _ensure_mutex();
    if (s_cam_mutex == NULL) return;
    if (xSemaphoreTake(s_cam_mutex, pdMS_TO_TICKS(3000)) != pdTRUE) {
        Serial.println("[CAM] 等待互斥锁超时，跳过本次关闭");
        return;
    }
    if (!s_cam_active) {
        xSemaphoreGive(s_cam_mutex);
        return;
    }

    // 先清状态标志，防止其他任务在 deinit 期间继续抓帧
    s_cam_active   = false;
    s_af_supported = false;
    s_af_ready     = false;
    strlcpy(s_sensor_name, "--", sizeof(s_sensor_name));

    esp_err_t err = esp_camera_deinit();
    Serial.printf("[CAM] 已关闭 (原因=%s, err=0x%x, 释放后 free=%u, max=%u)\n",
                  reason ? reason : "手动关闭",
                  (unsigned)err,
                  (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getMaxAllocHeap());

    xSemaphoreGive(s_cam_mutex);
}

// ── HTTP 路由回调 ─────────────────────────────────────────────
static esp_err_t _index_handler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache");
    return httpd_resp_send(req, CAM_INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t _status_handler(httpd_req_t* req) {
    char json[1024];   // 含 fs_opts 档位列表
    _build_status_json(json, sizeof(json), true, s_last_error);
    return _send_json(req, "200 OK", json);
}

static esp_err_t _start_handler(httpd_req_t* req) {
    char errMsg[128] = "";
    bool ok = camera_server_start_cam(errMsg, sizeof(errMsg));
    char json[1024];   // 含 fs_opts 档位列表
    _build_status_json(json, sizeof(json), ok, ok ? "" : errMsg);
    if (ok) {
        return _send_json(req, "200 OK", json);
    }
    const char* status = (app.hardwareMode == HW_MODE_I2S_LEGACY)
                         ? "409 Conflict" : "503 Service Unavailable";
    return _send_json(req, status, json);
}

static esp_err_t _stop_handler(httpd_req_t* req) {
    camera_server_stop_cam("网页手动关闭");
    char json[1024];   // 含 fs_opts 档位列表
    _build_status_json(json, sizeof(json), true, "");
    return _send_json(req, "200 OK", json);
}

static esp_err_t _af_handler(httpd_req_t* req) {
    if (!s_cam_active) {
        return _send_json(req, "409 Conflict",
                          "{\"ok\":false,\"error\":\"摄像头未开启\"}");
    }
    if (!s_af_ready) {
        return _send_json(req, "400 Bad Request",
                          "{\"ok\":false,\"error\":\"当前摄像头不支持或未就绪 AF 自动对焦\"}");
    }

    _ensure_mutex();
    if (s_cam_mutex == NULL || xSemaphoreTake(s_cam_mutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return _send_json(req, "503 Service Unavailable",
                          "{\"ok\":false,\"error\":\"摄像头正忙\"}");
    }
    if (!s_cam_active || !s_af_ready) {
        xSemaphoreGive(s_cam_mutex);
        return _send_json(req, "409 Conflict",
                          "{\"ok\":false,\"error\":\"摄像头已关闭或 AF 不可用\"}");
    }

    sensor_t* s = esp_camera_sensor_get();
    bool focused = false, busy = false;
    uint8_t raw = 0;
    int ret = -1;
    if (s != NULL && s->af_trigger != NULL) {
        if (s->af_set_mode != NULL) s->af_set_mode(s, 0);
        ret = s->af_trigger(s);
        if (ret == 0) {
            _wait_af_settle(s, 1500, &focused, &busy, &raw);
        }
    }
    s_last_active_ms = millis();
    xSemaphoreGive(s_cam_mutex);

    Serial.printf("[CAM] 触发 AF: ret=%d focused=%d busy=%d raw=0x%02X\n",
                  ret, focused ? 1 : 0, busy ? 1 : 0, (unsigned)raw);

    char json[192];
    snprintf(json, sizeof(json),
             "{\"ok\":%s,\"af_focused\":%s,\"af_busy\":%s,\"af_raw\":%u,\"error\":\"%s\"}",
             ret == 0 ? "true" : "false",
             focused ? "true" : "false",
             busy ? "true" : "false",
             (unsigned)raw,
             ret == 0 ? "" : "自动对焦触发失败");
    return _send_json(req, ret == 0 ? "200 OK" : "500 Internal Server Error", json);
}

static esp_err_t _capture_handler(httpd_req_t* req) {
    if (!s_cam_active) {
        return _send_json(req, "409 Conflict",
                          "{\"ok\":false,\"error\":\"摄像头未开启\"}");
    }

    _ensure_mutex();
    if (s_cam_mutex == NULL || xSemaphoreTake(s_cam_mutex, pdMS_TO_TICKS(1500)) != pdTRUE) {
        return _send_json(req, "503 Service Unavailable",
                          "{\"ok\":false,\"error\":\"摄像头正忙\"}");
    }
    if (!s_cam_active) {
        xSemaphoreGive(s_cam_mutex);
        return _send_json(req, "409 Conflict",
                          "{\"ok\":false,\"error\":\"摄像头已关闭\"}");
    }

    s_last_active_ms = millis();
    camera_fb_t* fb = esp_camera_fb_get();
    if (fb == NULL) {
        xSemaphoreGive(s_cam_mutex);
        return _send_json(req, "500 Internal Server Error",
                          "{\"ok\":false,\"error\":\"获取图像帧失败\"}");
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    esp_err_t res = httpd_resp_send(req, (const char*)fb->buf, fb->len);
    esp_camera_fb_return(fb);
    xSemaphoreGive(s_cam_mutex);
    return res;
}

// 高清截图：临时切到指定档位 → 丢弃过渡帧 → 抓一帧原始 JPEG 返回 → 恢复预览档位
// GET /api/camera/snapshot?fs=<framesize 枚举值>
static esp_err_t _snapshot_handler(httpd_req_t* req) {
    if (!s_cam_active) {
        return _send_json(req, "409 Conflict",
                          "{\"ok\":false,\"error\":\"摄像头未开启\"}");
    }

    char query[64] = "";
    char valStr[16] = "";
    int fs = (int)s_max_framesize;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "fs", valStr, sizeof(valStr)) == ESP_OK) {
        fs = atoi(valStr);
    }
    if (!_is_supported_framesize(fs) || fs > (int)s_max_framesize) {
        return _send_json(req, "400 Bad Request",
                          "{\"ok\":false,\"error\":\"不支持或超出上限的截图分辨率\"}");
    }

    _ensure_mutex();
    if (s_cam_mutex == NULL || xSemaphoreTake(s_cam_mutex, pdMS_TO_TICKS(3000)) != pdTRUE) {
        return _send_json(req, "503 Service Unavailable",
                          "{\"ok\":false,\"error\":\"摄像头正忙\"}");
    }
    sensor_t* s = esp_camera_sensor_get();
    if (!s_cam_active || s == NULL || s->set_framesize == NULL) {
        xSemaphoreGive(s_cam_mutex);
        return _send_json(req, "409 Conflict",
                          "{\"ok\":false,\"error\":\"摄像头已关闭\"}");
    }

    const unsigned long t0 = millis();
    const framesize_t previewFs = s_cur_framesize;
    const bool needSwitch = (fs != (int)previewFs);
    if (needSwitch && s->set_framesize(s, (framesize_t)fs) != 0) {
        xSemaphoreGive(s_cam_mutex);
        return _send_json(req, "500 Internal Server Error",
                          "{\"ok\":false,\"error\":\"切换截图分辨率失败\"}");
    }
    // 丢弃双缓冲中残留的旧分辨率帧，并给 AE/AWB 一点收敛时间
    if (needSwitch) {
        for (int i = 0; i < 3; i++) {
            camera_fb_t* d = esp_camera_fb_get();
            if (d != NULL) esp_camera_fb_return(d);
        }
    }

    camera_fb_t* fb = esp_camera_fb_get();
    esp_err_t res = ESP_FAIL;
    if (fb == NULL) {
        _send_json(req, "500 Internal Server Error",
                   "{\"ok\":false,\"error\":\"获取截图帧失败（可尝试降低分辨率或调大 JPEG 画质数值）\"}");
    } else {
        char hdr[24];
        snprintf(hdr, sizeof(hdr), "%ux%u", (unsigned)fb->width, (unsigned)fb->height);
        httpd_resp_set_type(req, "image/jpeg");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
        httpd_resp_set_hdr(req, "X-Frame-Size", hdr);
        res = httpd_resp_send(req, (const char*)fb->buf, fb->len);
        Serial.printf("[CAM] 高清截图 %s %s, %u KB, 耗时 %lums\n", _framesize_name((framesize_t)fs), hdr,
                      (unsigned)(fb->len / 1024), millis() - t0);
        esp_camera_fb_return(fb);
    }

    // 恢复预览分辨率，并丢弃过渡帧，避免下一次预览拿到大尺寸旧帧
    if (needSwitch) {
        s->set_framesize(s, previewFs);
        for (int i = 0; i < 2; i++) {
            camera_fb_t* d = esp_camera_fb_get();
            if (d != NULL) esp_camera_fb_return(d);
        }
    }
    s_last_active_ms = millis();
    xSemaphoreGive(s_cam_mutex);
    return (fb == NULL) ? ESP_OK : res;
}

static esp_err_t _control_handler(httpd_req_t* req) {
    char query[128] = "";
    char var[24] = "";
    char valStr[16] = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "var", var, sizeof(var)) != ESP_OK ||
        httpd_query_key_value(query, "val", valStr, sizeof(valStr)) != ESP_OK) {
        return _send_json(req, "400 Bad Request",
                          "{\"ok\":false,\"error\":\"缺少 var 或 val 参数\"}");
    }

    int val = atoi(valStr);

    // 先校验参数名与范围，避免未开启摄像头时误设非法值
    if (strcmp(var, "framesize") == 0) {
        if (!_is_supported_framesize(val)) {
            return _send_json(req, "400 Bad Request",
                              "{\"ok\":false,\"error\":\"不支持的分辨率档位\"}");
        }
        if (val > (int)s_preview_max) {
            return _send_json(req, "400 Bad Request",
                              "{\"ok\":false,\"error\":\"超出预览分辨率上限，更高分辨率请使用「高清截图」\"}");
        }
    } else if (strcmp(var, "quality") == 0) {
        if (val < 6)  val = 6;
        if (val > 35) val = 35;
    } else if (strcmp(var, "brightness") == 0 || strcmp(var, "contrast") == 0 ||
               strcmp(var, "saturation") == 0 || strcmp(var, "sharpness") == 0 ||
               strcmp(var, "ae_level") == 0) {
        if (val < -2) val = -2;
        if (val > 2)  val = 2;
    } else if (strcmp(var, "wb_mode") == 0) {
        if (val < 0) val = 0;
        if (val > 4) val = 4;
    } else if (strcmp(var, "vflip") == 0 || strcmp(var, "hmirror") == 0 ||
               strcmp(var, "lenc") == 0  || strcmp(var, "aec2") == 0) {
        val = val ? 1 : 0;
    } else if (strcmp(var, "focus") == 0) {
        if (val < 0)   val = 0;
        if (val > 255) val = 255;
    } else {
        return _send_json(req, "400 Bad Request",
                          "{\"ok\":false,\"error\":\"不支持的参数名\"}");
    }

    if (!s_cam_active) {
        return _send_json(req, "409 Conflict",
                          "{\"ok\":false,\"error\":\"请先开启摄像头后再调节参数\"}");
    }

    _ensure_mutex();
    if (s_cam_mutex == NULL || xSemaphoreTake(s_cam_mutex, pdMS_TO_TICKS(1500)) != pdTRUE) {
        return _send_json(req, "503 Service Unavailable",
                          "{\"ok\":false,\"error\":\"摄像头正忙\"}");
    }
    if (!s_cam_active) {
        xSemaphoreGive(s_cam_mutex);
        return _send_json(req, "409 Conflict",
                          "{\"ok\":false,\"error\":\"摄像头已关闭\"}");
    }

    sensor_t* s = esp_camera_sensor_get();
    int ret = -1;
    const char* errMsg = "传感器参数设置失败";
    if (s != NULL) {
        if (strcmp(var, "framesize") == 0 && s->set_framesize) {
            ret = s->set_framesize(s, (framesize_t)val);
            if (ret == 0) s_cur_framesize = (framesize_t)val;
        } else if (strcmp(var, "quality") == 0 && s->set_quality) {
            ret = s->set_quality(s, val);
            if (ret == 0) s_cur_quality = val;
        } else if (strcmp(var, "brightness") == 0 && s->set_brightness) {
            ret = s->set_brightness(s, val);
            if (ret == 0) s_cur_brightness = val;
        } else if (strcmp(var, "contrast") == 0 && s->set_contrast) {
            ret = s->set_contrast(s, val);
            if (ret == 0) s_cur_contrast = val;
        } else if (strcmp(var, "saturation") == 0 && s->set_saturation) {
            ret = s->set_saturation(s, val);
            if (ret == 0) s_cur_saturation = val;
        } else if (strcmp(var, "sharpness") == 0 && s->set_sharpness) {
            ret = s->set_sharpness(s, val);
            if (ret == 0) s_cur_sharpness = val;
        } else if (strcmp(var, "ae_level") == 0 && s->set_ae_level) {
            ret = s->set_ae_level(s, val);
            if (ret == 0) s_cur_ae_level = val;
        } else if (strcmp(var, "wb_mode") == 0 && s->set_wb_mode) {
            ret = s->set_wb_mode(s, val);
            if (ret == 0) s_cur_wb_mode = val;
        } else if (strcmp(var, "vflip") == 0 && s->set_vflip) {
            ret = s->set_vflip(s, val);
            if (ret == 0) s_cur_vflip = val;
        } else if (strcmp(var, "hmirror") == 0 && s->set_hmirror) {
            ret = s->set_hmirror(s, val);
            if (ret == 0) s_cur_hmirror = val;
        } else if (strcmp(var, "lenc") == 0 && s->set_lenc) {
            ret = s->set_lenc(s, val);
            if (ret == 0) s_cur_lenc = val;
        } else if (strcmp(var, "aec2") == 0 && s->set_aec2) {
            ret = s->set_aec2(s, val);
            if (ret == 0) s_cur_aec2 = val;
        } else if (strcmp(var, "focus") == 0) {
            if (s_af_ready && s->af_set_manual_position != NULL) {
                if (s->af_set_mode != NULL) s->af_set_mode(s, 1);
                ret = s->af_set_manual_position(s, (uint16_t)val);
                if (ret == 0) s_cur_focus = val;
            } else {
                errMsg = "当前摄像头未启用手动对焦";
            }
        }
    }
    s_last_active_ms = millis();
    xSemaphoreGive(s_cam_mutex);

    char json[1024];   // 含 fs_opts 档位列表
    _build_status_json(json, sizeof(json), ret == 0, ret == 0 ? "" : errMsg);
    return _send_json(req, ret == 0 ? "200 OK" : "500 Internal Server Error", json);
}

// ── 服务启动、轮询与状态输出 ──────────────────────────────────
static void _register_uri(const char* uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t*)) {
    httpd_uri_t u = {};
    u.uri      = uri;
    u.method   = method;
    u.handler  = handler;
    u.user_ctx = NULL;
    httpd_register_uri_handler(s_httpd, &u);
}

void camera_server_start_httpd(void) {
    _ensure_mutex();
    if (s_httpd != NULL || !wifi_isConnected()) return;

    httpd_config_t config   = HTTPD_DEFAULT_CONFIG();
    config.server_port      = CAM_HTTP_PORT;
    config.stack_size       = 5120;
    config.max_uri_handlers = 10;
    config.max_open_sockets = 4;
    config.lru_purge_enable = true;
    config.core_id          = 0;

    esp_err_t err = httpd_start(&s_httpd, &config);
    if (err != ESP_OK) {
        s_httpd = NULL;
        Serial.printf("[CAM] HTTP 服务启动失败: 0x%x\n", (unsigned)err);
        return;
    }

    _register_uri("/",                   HTTP_GET,  _index_handler);
    _register_uri("/api/camera/status",  HTTP_GET,  _status_handler);
    _register_uri("/api/camera/start",   HTTP_POST, _start_handler);
    _register_uri("/api/camera/stop",    HTTP_POST, _stop_handler);
    _register_uri("/api/camera/af",      HTTP_POST, _af_handler);
    _register_uri("/api/camera/capture", HTTP_GET,  _capture_handler);
    _register_uri("/api/camera/control", HTTP_GET,  _control_handler);
    _register_uri("/api/camera/snapshot", HTTP_GET, _snapshot_handler);   // 高清截图
    _register_uri("/screenshot.bmp",     HTTP_GET,  screenshot_http_handler);   // 屏幕截图

    Serial.printf("[CAM] Web 控制页已就绪: http://%s/ (按需待机，未开启摄像头)\n",
                  WiFi.localIP().toString().c_str());
}

void camera_server_poll(void) {
    if (wifi_isConnected() && s_httpd == NULL) {
        camera_server_start_httpd();
    }
    if (s_cam_active && (millis() - s_last_active_ms >= CAM_IDLE_TIMEOUT_MS)) {
        camera_server_stop_cam("空闲3分钟自动休眠");
    }
}

void camera_server_print_status(void) {
    if (s_httpd != NULL && wifi_isConnected()) {
        Serial.printf("  Web 服务: 已就绪 (http://%s/)\n", WiFi.localIP().toString().c_str());
    } else if (s_httpd != NULL) {
        Serial.println("  Web 服务: 已启动 (WiFi 断开)");
    } else {
        Serial.println("  Web 服务: 未启动 (等待 WiFi 连接)");
    }

    if (s_cam_active) {
        Serial.printf("  摄像头状态: 运行中 [%s, %s, Q=%d, AF=%s, PSRAM=%s, 休眠倒计时=%lus]\n",
                      s_sensor_name,
                      _framesize_name(s_cur_framesize),
                      s_cur_quality,
                      s_af_ready ? "READY" : (s_af_supported ? "INIT_FAIL" : "NO"),
                      psramFound() ? "ON" : "OFF",
                      (unsigned long)_idle_left_sec());
    } else {
        Serial.printf("  摄像头状态: 待机关闭 (PSRAM=%s%s)\n",
                      psramFound() ? "ON" : "OFF",
                      (app.hardwareMode == HW_MODE_I2S_LEGACY) ? ", MODE 3占用GPIO13不可用" : "");
    }
    if (s_last_error[0] != '\0') {
        Serial.printf("  上次错误: %s\n", s_last_error);
    }
}
