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
#include <ArduinoJson.h>

#include "config.h"
#include "data_model.h"
#include "web_server.h"
#include "camera_server.h"
#include "screenshot.h"
#include "net_manager.h"
#include "pc_discovery.h"
#include "src/web/web_assets.h"

extern MonitorData pcData[MAX_PC_COUNT];
extern AppState    app;
extern CCStatus    ccStatus;
extern char        pc_ips[MAX_PC_COUNT][16];
extern bool        wifi_isConnected();
extern byte        pc_ip_count;
extern uint16_t    pc_ports[MAX_PC_COUNT];
extern void        wifi_handleCommand(const String& cmd);
extern const char* ntp_tz();
extern const char* ntp_server1();
extern const char* ntp_server2();
extern uint32_t    ntp_lastSync();

static httpd_handle_t    s_httpd    = NULL;
static volatile uint32_t s_rebootAt = 0;     // 延时重启时刻（0 = 无）

// ── 设置命令队列：httpd 线程只投递与串口相同格式的命令，由 loop() 执行 ──
#define WEB_CMD_LEN   160
#define WEB_CMD_DEPTH 16
static QueueHandle_t s_cmdQueue = NULL;

static bool _queue_cmd(const String& cmd) {
    if (!s_cmdQueue || cmd.length() >= WEB_CMD_LEN) return false;
    char buf[WEB_CMD_LEN];
    strlcpy(buf, cmd.c_str(), sizeof(buf));
    return xQueueSend(s_cmdQueue, buf, 0) == pdTRUE;
}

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
    JBuf j(16384);   // 6 台 PC + CC 会话，PSRAM 中分配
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
    j.str((String(net_hostname()) + ".local").c_str());
    j.add(",\"reset\":\"%s\"", _reset_reason());
    NetStatus ns;
    net_getStatus(ns);
    j.add(",\"wifi\":{\"mode\":\"%s\",\"connected\":%s,\"ssid\":",
          ns.mode == NET_CONNECTED ? "connected" : ns.mode == NET_PORTAL ? "portal" : "connecting",
          ns.staConnected ? "true" : "false");
    j.str(ns.ssid);
    j.add(",\"ip\":\"%s\",\"rssi\":%d,\"ap\":%s,\"apSsid\":", ns.ip, ns.rssi, ns.apActive ? "true" : "false");
    j.str(ns.apSsid);
    j.add(",\"apIp\":\"%s\",\"apClients\":%d}}", ns.apIp, ns.apClients);
    return _send_jbuf(req, j);
}

// ── /api/settings：读取 / 修改设置 ───────────────────────────────
static esp_err_t _settings_get_handler(httpd_req_t* req) {
    JBuf j(3072);
    j.add("{\"pcs\":[");
    for (int i = 0; i < pc_ip_count && i < MAX_PC_COUNT; i++) {
        j.add("%s{\"ip\":", i ? "," : ""); j.str(pc_ips[i]);
        j.add(",\"port\":%u}", (unsigned)pc_ports[i]);
    }
    j.add("],\"maxPc\":%d,\"defPort\":%d", MAX_PC_COUNT, DEFAULT_HTTP_PORT);
    j.add(",\"autoScroll\":%s,\"scrollSec\":%u", app.autoScroll ? "true" : "false", (unsigned)app.autoScrollSec);
    j.add(",\"hwMode\":%u,\"audio\":%s,\"volume\":%u,\"voicePack\":%s",
          (unsigned)app.hardwareMode, app.audioEnabled ? "true" : "false", (unsigned)app.audioVolume,
          app.mp3VoicePack ? "true" : "false");
    j.add(",\"voiceCnt\":[%u,%u,%u],\"voiceMax\":%d", app.voiceCntSuccess, app.voiceCntBusy,
          app.voiceCntAlarm, MP3_VOICE_MAX_COUNT);
    // PC 自动发现：开关 + 最近一次搜索结果
    j.add(",\"mdisc\":%s,\"discBusy\":%s,\"discAgo\":%ld,\"disc\":[", disc_enabled() ? "true" : "false",
          disc_busy() ? "true" : "false", (long)disc_lastAgo());
    {
        DiscPC f[DISC_MAX];
        const int n = disc_snapshot(f, DISC_MAX);
        for (int i = 0; i < n; i++) {
            j.add("%s{\"id\":", i ? "," : ""); j.str(f[i].id);
            j.add(",\"ip\":"); j.str(f[i].ip);
            j.add(",\"port\":%u}", (unsigned)f[i].port);
        }
    }
    j.add("]");
    j.add(",\"hostname\":"); j.str(net_hostname());
    j.add(",\"tz\":");       j.str(ntp_tz());
    j.add(",\"ntp1\":");     j.str(ntp_server1());
    j.add(",\"ntp2\":");     j.str(ntp_server2());
    const uint32_t last = ntp_lastSync();
    const time_t   utc  = time(nullptr);
    j.add(",\"timeValid\":%s,\"lastSyncAgo\":%ld", timeStatus() != timeNotSet ? "true" : "false",
          last ? (long)(utc - last) : -1L);
    if (timeStatus() != timeNotSet) {
        time_t t = now();
        j.add(",\"time\":\"%04d-%02d-%02d %02d:%02d:%02d\"", year(t), month(t), day(t), hour(t), minute(t), second(t));
    }
    j.add("}");
    return _send_jbuf(req, j);
}

// 读取请求体（上限 maxLen-1 字节）
static int _read_body(httpd_req_t* req, char* buf, size_t maxLen) {
    if (req->content_len == 0 || req->content_len >= maxLen) return -1;
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    buf[got] = '\0';
    return (int)got;
}

// POST /api/settings  body: JSON，只需包含要修改的字段。
// 每个字段翻译成与串口一致的命令投递到 loop()，值未变化的字段不投递（避免重复写 EEPROM / 播放提示音）
static esp_err_t _settings_post_handler(httpd_req_t* req) {
    char body[1024];
    if (_read_body(req, body, sizeof(body)) < 0)
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"body\"}");
    JsonDocument doc;
    if (deserializeJson(doc, body))
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"json\"}");

    int queued = 0;
    bool fail = false;
    auto q = [&](const String& c) { if (_queue_cmd(c)) queued++; else fail = true; };

    if (doc["pcs"].is<JsonArray>()) {
        String c = "PCLIST:";
        int n = 0;
        for (JsonObject o : doc["pcs"].as<JsonArray>()) {
            const char* ip = o["ip"] | "";
            if (!ip[0]) continue;
            c += (n++ ? "," : "");
            c += ip; c += ":"; c += (int)(o["port"] | DEFAULT_HTTP_PORT);
        }
        q(c);
    }
    if (doc["autoScroll"].is<bool>() && doc["autoScroll"].as<bool>() != app.autoScroll)
        q(String("AUTOSCROLL:") + (doc["autoScroll"].as<bool>() ? "1" : "0"));
    if (doc["scrollSec"].is<int>() && doc["scrollSec"].as<int>() != app.autoScrollSec)
        q(String("SCROLLTIME:") + doc["scrollSec"].as<int>());
    if (doc["hwMode"].is<int>() && doc["hwMode"].as<int>() != app.hardwareMode)
        q(String("MODE:") + doc["hwMode"].as<int>());
    if (doc["audio"].is<bool>() && doc["audio"].as<bool>() != app.audioEnabled)
        q(String("AUDIO:") + (doc["audio"].as<bool>() ? "1" : "0"));
    if (doc["volume"].is<int>() && doc["volume"].as<int>() != app.audioVolume)
        q(String("VOL:") + doc["volume"].as<int>());
    if (doc["voicePack"].is<bool>() && doc["voicePack"].as<bool>() != app.mp3VoicePack)
        q(String("VOICE:") + (doc["voicePack"].as<bool>() ? "1" : "0"));
    if (doc["voiceCnt"].is<JsonArray>() && doc["voiceCnt"].size() == 3) {
        int a = doc["voiceCnt"][0], b = doc["voiceCnt"][1], c = doc["voiceCnt"][2];
        if (a != app.voiceCntSuccess || b != app.voiceCntBusy || c != app.voiceCntAlarm)
            q(String("VOICECOUNT:") + a + "," + b + "," + c);
    }
    if (doc["mdisc"].is<bool>() && doc["mdisc"].as<bool>() != disc_enabled())
        q(String("DISCOVER:") + (doc["mdisc"].as<bool>() ? "1" : "0"));
    if (doc["hostname"].is<const char*>() && strcmp(doc["hostname"].as<const char*>(), net_hostname()) != 0)
        q(String("HOSTNAME:") + doc["hostname"].as<const char*>());
    if (doc["tz"].is<const char*>()) {
        String c = String("TIMECFG:") + doc["tz"].as<const char*>() + "|" + (doc["ntp1"] | "") + "|" + (doc["ntp2"] | "");
        if (c.indexOf('\n') < 0) q(c);
    }

    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":%s,\"queued\":%d}", fail ? "false" : "true", queued);
    return web_send_json(req, fail ? "503 Service Unavailable" : "200 OK", resp);
}

// ── 网络：扫描 / 配网 / 忘记 / 手动热点 ──────────────────────────
// GET /api/scan：首次请求启动异步扫描并返回 scanning，网页每 1.5s 轮询直到拿到列表
static esp_err_t _scan_handler(httpd_req_t* req) {
    const int n = WiFi.scanComplete();
    if (n == WIFI_SCAN_FAILED) {
        net_requestScan();
        return web_send_json(req, "200 OK", "{\"scanning\":true}");
    }
    if (n == WIFI_SCAN_RUNNING) return web_send_json(req, "200 OK", "{\"scanning\":true}");
    JBuf j(4096);
    j.add("{\"scanning\":false,\"list\":[");
    for (int i = 0; i < n; i++) {
        j.add("%s{\"ssid\":", i ? "," : ""); j.str(WiFi.SSID(i).c_str());
        j.add(",\"rssi\":%d,\"open\":%s}", (int)WiFi.RSSI(i), WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "true" : "false");
    }
    j.add("]}");
    WiFi.scanDelete();      // 下次请求重新扫描
    return _send_jbuf(req, j);
}

// POST /api/wifi  body: {"ssid":"...","pass":"..."}
static esp_err_t _wifi_handler(httpd_req_t* req) {
    char body[256];
    JsonDocument doc;
    if (_read_body(req, body, sizeof(body)) < 0 || deserializeJson(doc, body))
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"body\"}");
    const char* ssid = doc["ssid"] | "";
    const char* pass = doc["pass"] | "";
    if (!ssid[0] || strlen(ssid) > 32 || strlen(pass) > 63)
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"ssid/pass\"}");
    net_requestWifi(ssid, pass);
    return web_send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t _forget_handler(httpd_req_t* req) {
    net_requestForget();
    return web_send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t _portal_handler(httpd_req_t* req) {
    net_requestPortal();
    return web_send_json(req, "200 OK", "{\"ok\":true}");
}

// 未匹配的请求：配网热点模式下统一 302 到首页（手机系统的联网探测会因此弹出"登录网络"页）
static esp_err_t _not_found_handler(httpd_req_t* req, httpd_err_code_t err) {
    NetStatus ns;
    net_getStatus(ns);
    // 访问的是本机 STA 地址或 mDNS 名（局域网用户）→ 普通 404，不跳转
    char host[64] = "";
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    char* colon = strchr(host, ':');
    if (colon) *colon = '\0';
    char local[40];
    snprintf(local, sizeof(local), "%s.local", ns.hostname);
    const bool lanHost = (ns.ip[0] && strcmp(host, ns.ip) == 0) || strcasecmp(host, local) == 0;
    if (net_isPortal() && !lanHost) {
        char loc[40];
        snprintf(loc, sizeof(loc), "http://%s/", ns.apIp);
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", loc);
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    return ESP_FAIL;
}

// POST /api/pc/select {"slot":n}：网页点选数据源行，切换当前显示设备（实际切换在 loop() 中执行）
static esp_err_t _pc_select_handler(httpd_req_t* req) {
    char body[64];
    JsonDocument doc;
    if (_read_body(req, body, sizeof(body)) < 0 || deserializeJson(doc, body) || !doc["slot"].is<int>())
        return web_send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"body\"}");
    const int slot = doc["slot"];
    // 预检：序号越界或离线直接拒绝（loop 中执行时还会加锁复核）
    if (slot < 0 || slot >= app.pcCount || !pcData[slot].connected)
        return web_send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"offline\"}");
    return web_send_json(req, _queue_cmd("SELECT:" + String(slot)) ? "200 OK" : "503 Service Unavailable", "{\"ok\":true}");
}

// POST /api/discover：立即搜索一次局域网 PC（开关关闭时只刷新结果、不改列表）
static esp_err_t _discover_handler(httpd_req_t* req) {
    return web_send_json(req, _queue_cmd("DISCOVER:NOW") ? "200 OK" : "503 Service Unavailable", "{\"ok\":true}");
}

static esp_err_t _timesync_handler(httpd_req_t* req) {
    return web_send_json(req, _queue_cmd("TIMESYNC") ? "200 OK" : "503 Service Unavailable", "{\"ok\":true}");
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
    web_server_register("/api/settings",   HTTP_GET,  _settings_get_handler);
    web_server_register("/api/settings",   HTTP_POST, _settings_post_handler);
    web_server_register("/api/time/sync",  HTTP_POST, _timesync_handler);
    web_server_register("/api/pc/select",  HTTP_POST, _pc_select_handler);
    web_server_register("/api/discover",   HTTP_POST, _discover_handler);
    web_server_register("/api/scan",       HTTP_GET,  _scan_handler);
    web_server_register("/api/wifi",       HTTP_POST, _wifi_handler);
    web_server_register("/api/forget",     HTTP_POST, _forget_handler);
    web_server_register("/api/portal",     HTTP_POST, _portal_handler);
    httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, _not_found_handler);
    web_server_register("/screenshot.bmp", HTTP_GET,  screenshot_http_handler);
    camera_server_register_routes();

    Serial.printf("[WEB] 网页已就绪: http://%s/ (页面 %u 字节 gzip)\n",
                  wifi_isConnected() ? WiFi.localIP().toString().c_str() : WiFi.softAPIP().toString().c_str(),
                  (unsigned)sizeof(WEB_INDEX_HTML_GZ));
}

void web_server_poll(void) {
    if (!s_cmdQueue) s_cmdQueue = xQueueCreate(WEB_CMD_DEPTH, WEB_CMD_LEN);
    if (s_httpd == NULL && net_isUp()) _start();   // STA 已连接或配网热点已开启

    // 执行网页投递的设置命令（与串口命令同一入口）
    char cmd[WEB_CMD_LEN];
    while (s_cmdQueue && xQueueReceive(s_cmdQueue, cmd, 0) == pdTRUE) {
        Serial.printf("[WEB] 执行设置: %s\n", cmd);
        wifi_handleCommand(String(cmd));
    }

    if (s_rebootAt && (int32_t)(millis() - s_rebootAt) >= 0) {
        Serial.println("[WEB] 网页请求重启...");
        Serial.flush();
        delay(100);
        ESP.restart();
    }
}
