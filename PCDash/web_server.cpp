// web_server.cpp — 统一的 HTTP 服务实现
// 网页资源由 tools/web_gen/gen_web.py 生成（gzip 压缩后内嵌为 C 数组），浏览器自行解压。
// 线程模型：httpd 在自己的任务中运行；需要改动系统状态的请求（重启等）只置标志，
//           由 loop() 中的 web_server_poll() 执行。

#include <Arduino.h>
#include <WiFi.h>
#include <TimeLib.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <stdarg.h>

#include "config.h"
#include "data_model.h"
#include "web_server.h"
#include "camera_server.h"
#include "screenshot.h"
#include "src/web/web_assets.h"

extern MonitorData pcData[MAX_PC_COUNT];
extern AppState    app;
extern CCStatus    ccStatus;
extern char        pc_ips[MAX_PC_COUNT][16];
extern bool        wifi_isConnected();

static httpd_handle_t    s_httpd    = NULL;
static volatile uint32_t s_rebootAt = 0;     // 延时重启时刻（0 = 无）

// ── JSON 拼接工具（缓冲区优先放 PSRAM）──────────────────────────
struct JBuf {
    char*  p   = nullptr;
    size_t n   = 0;
    size_t cap = 0;
    explicit JBuf(size_t c) : cap(c) {
        p = (char*)heap_caps_malloc(c, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!p) p = (char*)malloc(c);
        if (p) p[0] = '\0'; else cap = 0;
    }
    ~JBuf() { free(p); }
    bool ok() const { return p && n < cap; }
    void add(const char* fmt, ...) {
        if (!p || n >= cap) return;
        va_list ap;
        va_start(ap, fmt);
        int w = vsnprintf(p + n, cap - n, fmt, ap);
        va_end(ap);
        if (w > 0) n += (size_t)w;
    }
    // 输出带引号并转义的 JSON 字符串（UTF-8 原样保留）
    void str(const char* v) {
        add("\"");
        for (const char* s = v ? v : ""; *s && n + 2 < cap; s++) {
            if (*s == '"' || *s == '\\') { p[n++] = '\\'; p[n++] = *s; }
            else if ((uint8_t)*s < 0x20) p[n++] = ' ';
            else p[n++] = *s;
        }
        if (n < cap) p[n] = '\0';
        add("\"");
    }
};

esp_err_t web_send_json(httpd_req_t* req, const char* status, const char* json) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    return httpd_resp_sendstr(req, json);
}

static esp_err_t _send_jbuf(httpd_req_t* req, JBuf& j) {
    if (!j.ok()) return web_send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"no memory\"}");
    return web_send_json(req, "200 OK", j.p);
}

void web_server_register(const char* uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t*)) {
    if (!s_httpd) return;
    httpd_uri_t u = {};
    u.uri      = uri;
    u.method   = method;
    u.handler  = handler;
    u.user_ctx = NULL;
    if (httpd_register_uri_handler(s_httpd, &u) != ESP_OK) {
        Serial.printf("[WEB] 路由注册失败: %s\n", uri);
    }
}

bool web_server_is_running(void) { return s_httpd != NULL; }

// ── 静态资源 ────────────────────────────────────────────────────
static esp_err_t _index_handler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, (const char*)WEB_INDEX_HTML_GZ, sizeof(WEB_INDEX_HTML_GZ));
}

// ── /api/now：当前数据快照 ───────────────────────────────────────
static void _pc_json(JBuf& j, int i, const MonitorData& d) {
    const unsigned long ageMs = millis() - d.lastUpdate;
    j.add("{\"slot\":%d,\"id\":", i);            j.str(d.id);
    j.add(",\"src\":%u,\"ip\":", (unsigned)d.source); j.str(d.sourceIP);
    j.add(",\"online\":%s,\"age\":%ld", d.connected ? "true" : "false", d.lastUpdate ? (long)(ageMs / 1000) : -1L);
    j.add(",\"cpuName\":");                      j.str(d.cpuName);
    j.add(",\"cpu\":%.1f,\"cpuTemp\":%d,\"cpuFreq\":%d,\"cpuPower\":%d", d.cpu, d.cpuTemp, d.cpuFreq, d.cpuPower);
    j.add(",\"mem\":{\"pct\":%.1f,\"used\":%.2f,\"total\":%.2f}", d.mem.pct, d.mem.used, d.mem.total);
    j.add(",\"net\":{\"up\":%ld,\"dn\":%ld}", d.net.up, d.net.dn);
    j.add(",\"gpu\":{\"valid\":%s,\"name\":", d.gpuValid ? "true" : "false"); j.str(d.gpu.name);
    j.add(",\"usage\":%d,\"temp\":%d,\"mem\":%d,\"power\":%d}", d.gpu.usage, d.gpu.temp, d.gpu.mem_pct, d.gpu.gpuPower);
    j.add(",\"wth\":{\"valid\":%s,\"city\":", d.wthValid ? "true" : "false"); j.str(d.wth.city);
    j.add(",\"desc\":"); j.str(d.wth.desc);
    j.add(",\"temp\":%d,\"hum\":%d,\"wind\":", d.wth.temp, d.wth.humidity); j.str(d.wth.wind);
    j.add("},\"lun\":{\"valid\":%s,\"gz_y\":", d.lunValid ? "true" : "false"); j.str(d.lun.gz_y);
    j.add(",\"mo\":"); j.str(d.lun.mo);
    j.add(",\"dy\":"); j.str(d.lun.dy);
    j.add(",\"jq\":"); j.str(d.lun.jq);
    j.add("}}");
}

static esp_err_t _now_handler(httpd_req_t* req) {
    JBuf j(8192);
    j.add("{\"uptime\":%lu", (unsigned long)(millis() / 1000));
    if (timeStatus() != timeNotSet) {
        time_t t = now();
        j.add(",\"time\":\"%02d:%02d:%02d\",\"date\":\"%04d-%02d-%02d\"",
              hour(t), minute(t), second(t), year(t), month(t), day(t));
    } else {
        j.add(",\"time\":\"\",\"date\":\"\"");
    }
    j.add(",\"room\":{\"valid\":%s,\"t\":%d,\"h\":%d}", app.roomValid ? "true" : "false", app.roomTemp, app.roomHumidity);

    // 锁内拼接，保证 pcData/ccStatus 与 Poll Task 写入互斥（拼接耗时 <1ms）
    xSemaphoreTake(g_data_mutex, portMAX_DELAY);
    j.add(",\"cur\":%u,\"pcs\":[", (unsigned)app.currentPC);
    bool first = true;
    for (int i = 0; i < MAX_PC_COUNT; i++) {
        const MonitorData& d = pcData[i];
        if (d.lastUpdate == 0 && d.source == 0) continue;   // 从未收到过数据的槽位
        if (!first) j.add(",");
        first = false;
        _pc_json(j, i, d);
    }
    const CCStatus& c = ccStatus;
    j.add("],\"cc\":{\"valid\":%s,\"state\":", c.valid ? "true" : "false"); j.str(c.state);
    j.add(",\"count\":%d,\"quota\":{\"valid\":%s", c.count, c.quota.valid ? "true" : "false");
    if (c.quota.valid) {
        // 本地按收到时刻倒计时
        const uint32_t el = (uint32_t)((millis() - c.quota.recvMs) / 1000);
        j.add(",\"h5\":%u,\"d7\":%u,\"h5s\":%lu,\"d7s\":%lu", c.quota.h5, c.quota.d7,
              (unsigned long)(c.quota.h5s > el ? c.quota.h5s - el : 0),
              (unsigned long)(c.quota.d7s > el ? c.quota.d7s - el : 0));
    }
    j.add("},\"sessions\":[");
    for (int i = 0; i < c.session_count && i < MAX_CC_SESSIONS; i++) {
        const CCSession& s = c.sessions[i];
        j.add("%s{\"id\":", i ? "," : ""); j.str(s.id);
        j.add(",\"name\":");  j.str(s.name);
        j.add(",\"state\":"); j.str(s.state);
        j.add(",\"act\":");   j.str(s.act);
        j.add(",\"mdl\":");   j.str(s.mdl);
        j.add(",\"ctx\":%d,\"td\":%u,\"tt\":%u,\"age\":%u}", s.ctx, s.td, s.tt, s.age);
    }
    xSemaphoreGive(g_data_mutex);
    j.add("]}}");
    return _send_jbuf(req, j);
}

// ── /api/info：设备信息 ──────────────────────────────────────────
static const char* _reset_reason(void) {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:  return "POWERON";
        case ESP_RST_SW:       return "SW";
        case ESP_RST_PANIC:    return "PANIC";
        case ESP_RST_INT_WDT:  return "INT_WDT";
        case ESP_RST_TASK_WDT: return "TASK_WDT";
        case ESP_RST_WDT:      return "WDT";
        case ESP_RST_BROWNOUT: return "BROWNOUT";
        case ESP_RST_DEEPSLEEP:return "DEEPSLEEP";
        case ESP_RST_EXT:      return "EXT";
        default:               return "UNKNOWN";
    }
}

static esp_err_t _info_handler(httpd_req_t* req) {
    JBuf j(1536);
    j.add("{\"app\":\"PCDash\",\"version\":\"%s\",\"build\":\"%s %s\"", APP_VERSION, __DATE__, __TIME__);
    j.add(",\"uptime\":%lu,\"cpuMHz\":%u", (unsigned long)(millis() / 1000), (unsigned)getCpuFrequencyMhz());
    j.add(",\"heap\":%u,\"heapMin\":%u,\"heapMaxBlock\":%u", (unsigned)ESP.getFreeHeap(),
          (unsigned)ESP.getMinFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
    j.add(",\"psram\":%u,\"psramTotal\":%u", (unsigned)ESP.getFreePsram(), (unsigned)ESP.getPsramSize());
    j.add(",\"mac\":\"%s\",\"hostname\":", WiFi.macAddress().c_str());
    j.str(WiFi.getHostname());
    j.add(",\"reset\":\"%s\"", _reset_reason());
    const bool conn = wifi_isConnected();
    j.add(",\"wifi\":{\"connected\":%s,\"ssid\":", conn ? "true" : "false");
    j.str(conn ? WiFi.SSID().c_str() : "");
    j.add(",\"ip\":\"%s\",\"rssi\":%d}}", conn ? WiFi.localIP().toString().c_str() : "", conn ? (int)WiFi.RSSI() : 0);
    return _send_jbuf(req, j);
}

static esp_err_t _reboot_handler(httpd_req_t* req) {
    s_rebootAt = millis() + 800;          // 留时间把响应发出去
    if (s_rebootAt == 0) s_rebootAt = 1;
    return web_send_json(req, "200 OK", "{\"ok\":true}");
}

// ── 启动与轮询 ──────────────────────────────────────────────────
static void _start(void) {
    httpd_config_t config   = HTTPD_DEFAULT_CONFIG();
    config.server_port      = CAM_HTTP_PORT;
    config.stack_size       = 8192;
    config.max_uri_handlers = 32;
    config.max_open_sockets = 5;
    config.lru_purge_enable = true;
    config.core_id          = 0;

    esp_err_t err = httpd_start(&s_httpd, &config);
    if (err != ESP_OK) {
        s_httpd = NULL;
        Serial.printf("[WEB] HTTP 服务启动失败: 0x%x\n", (unsigned)err);
        return;
    }

    web_server_register("/",               HTTP_GET,  _index_handler);
    web_server_register("/api/now",        HTTP_GET,  _now_handler);
    web_server_register("/api/info",       HTTP_GET,  _info_handler);
    web_server_register("/api/reboot",     HTTP_POST, _reboot_handler);
    web_server_register("/screenshot.bmp", HTTP_GET,  screenshot_http_handler);
    camera_server_register_routes();

    Serial.printf("[WEB] 网页已就绪: http://%s/ (页面 %u 字节 gzip)\n",
                  WiFi.localIP().toString().c_str(), (unsigned)sizeof(WEB_INDEX_HTML_GZ));
}

void web_server_poll(void) {
    if (s_httpd == NULL && wifi_isConnected()) _start();

    if (s_rebootAt && (int32_t)(millis() - s_rebootAt) >= 0) {
        Serial.println("[WEB] 网页请求重启...");
        Serial.flush();
        delay(100);
        ESP.restart();
    }
}
