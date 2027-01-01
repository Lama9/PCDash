// net_manager.ino — 网络管理：STA/AP 配网状态机 + 强制门户 + 主机名 + mDNS
// 设计参考 DHTProject net.cpp，接口见 net_manager.h。
// 配置保存在 NVS 命名空间 "net"：host / ssid / pass（密码最长 63 字符）。
// 旧版本 EEPROM 中的 SSID/密码在首次启动时自动迁移到 NVS。

#include <ESPmDNS.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <esp_mac.h>
#include "net_manager.h"

#define NET_CONNECT_TIMEOUT  20000UL    // 开机连接超时 → 开启配网热点
#define NET_LOST_TIMEOUT     60000UL    // 已连接后断线超过该时间 → 开启配网热点
#define NET_RETRY_MS         60000UL    // 热点模式下重试路由器的间隔
#define NET_AP_LINGER_MS     15000UL    // 连上路由器后热点保留时间（便于配网页显示新地址）
#define NET_MANUAL_AP_MS    180000UL    // 手动打开的热点：无人连接时保留时间
#define NET_AP_PREFIX        "PCDash-"

extern char wifi_ssid[33];              // settings.ino：STATUS 打印用，与 NVS 保持同步
extern char wifi_pass[33];

static DNSServer s_dns;
static char      s_hostname[33] = NET_DEFAULT_HOST;
static char      s_ssid[33]     = "";
static char      s_pass[65]     = "";
static char      s_apSsid[24]   = "";
static bool      s_mdnsStarted  = false;
static bool      s_apActive     = false;
static bool      s_apManual     = false;
static bool      s_wasConnected = false;
static NetMode   s_mode         = NET_CONNECTING;
static uint32_t  s_connStart    = 0;    // 本轮连接开始时刻
static uint32_t  s_lostAt       = 0;    // 断线时刻（0=开机后从未连上）
static uint32_t  s_lastRetry    = 0;    // 热点模式下上次重试时刻
static uint32_t  s_connectedAt  = 0;    // 连上路由器的时刻
static uint32_t  s_apStart      = 0;

// 跨线程请求（网页线程写，loop 读）
static portMUX_TYPE  s_reqMux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_reqWifi = false, s_reqForget = false, s_reqPortal = false, s_reqScan = false;
static char          s_reqSsid[33] = "", s_reqPass[65] = "";

// ── 主机名 ──────────────────────────────────────────────────────
// 主机名只允许小写字母、数字和连字符（mDNS / DHCP 主机名规则），1~32 字符
static bool net_validHostname(const char* h) {
  size_t n = strlen(h);
  if (n == 0 || n > 32 || h[0] == '-' || h[n - 1] == '-') return false;
  for (size_t i = 0; i < n; i++) {
    char c = h[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
  }
  return true;
}

const char* net_hostname() { return s_hostname; }

// mDNS 已启动且 STA 已连接（PC 自动发现据此决定能否查询）
bool net_mdnsReady() { return s_mdnsStarted && WiFi.status() == WL_CONNECTED; }

static void net_startMdns() {
  if (MDNS.begin(s_hostname)) {
    MDNS.addService("http", "tcp", 80);
    s_mdnsStarted = true;
    Serial.printf("[NET] mDNS 已启动: http://%s.local\n", s_hostname);
  } else {
    Serial.println("[NET] mDNS 启动失败");
  }
}

// 修改主机名：mDNS 立即生效；路由器里显示的 DHCP 主机名需重启后更新
bool net_setHostname(const char* h) {
  char buf[33];
  strlcpy(buf, h ? h : "", sizeof(buf));
  for (char* c = buf; *c; c++) *c = tolower(*c);
  if (!net_validHostname(buf)) return false;
  strlcpy(s_hostname, buf, sizeof(s_hostname));
  Preferences p;
  p.begin("net", false);
  p.putString("host", s_hostname);
  p.end();
  WiFi.setHostname(s_hostname);
  if (s_mdnsStarted) {
    MDNS.end();
    s_mdnsStarted = false;
    if (WiFi.status() == WL_CONNECTED) net_startMdns();
  }
  Serial.printf("[NET] 主机名已保存: %s\n", s_hostname);
  return true;
}

// ── WiFi 凭据 ───────────────────────────────────────────────────
static void net_saveCreds(const char* ssid, const char* pass) {
  strlcpy(s_ssid, ssid ? ssid : "", sizeof(s_ssid));
  strlcpy(s_pass, pass ? pass : "", sizeof(s_pass));
  Preferences p;
  p.begin("net", false);
  p.putString("ssid", s_ssid);
  p.putString("pass", s_pass);
  p.end();
  strlcpy(wifi_ssid, s_ssid, sizeof(wifi_ssid));
  strlcpy(wifi_pass, s_pass, sizeof(wifi_pass));   // 仅供旧代码判断"是否配置"，可能被截断
}

// ── 热点（强制门户）────────────────────────────────────────────
static void net_startPortal(bool manual) {
  if (s_apActive) { if (manual) { s_apManual = true; s_apStart = millis(); } return; }
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(s_apSsid);                                // 开放热点，无密码（同 DHTProject）
  s_dns.setErrorReplyCode(DNSReplyCode::NoError);
  s_dns.start(53, "*", WiFi.softAPIP());                // 所有域名解析到本机 → 手机弹出配网页
  s_apActive  = true;
  s_apManual  = manual;
  s_apStart   = millis();
  s_lastRetry = millis();
  if (WiFi.status() != WL_CONNECTED) s_mode = NET_PORTAL;
  Serial.printf("[NET] 配网热点已开启%s: %s  http://%s/\n", manual ? "（手动）" : "",
                s_apSsid, WiFi.softAPIP().toString().c_str());
}

static void net_stopPortal() {
  if (!s_apActive) return;
  s_dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  s_apActive = false;
  s_apManual = false;
  Serial.println("[NET] 配网热点已关闭");
}

static void net_connectSta() {
  if (!s_ssid[0]) return;
  WiFi.disconnect(false, false);
  WiFi.begin(s_ssid, s_pass);
  s_connStart = millis();
  if (!s_apActive) s_mode = NET_CONNECTING;
  Serial.printf("[NET] 连接 WiFi: %s ...\n", s_ssid);
}

// ── 公共接口 ────────────────────────────────────────────────────
// setup() 中、wifi_init() 之前调用：加载配置、设置主机名
void net_begin() {
  Preferences p;
  p.begin("net", false);
  char buf[33] = "";
  p.getString("host", buf, sizeof(buf));
  if (net_validHostname(buf)) strlcpy(s_hostname, buf, sizeof(s_hostname));
  if (p.isKey("ssid")) {
    p.getString("ssid", s_ssid, sizeof(s_ssid));
    p.getString("pass", s_pass, sizeof(s_pass));
  } else if (wifi_ssid[0]) {
    // 旧版本凭据在 EEPROM：迁移到 NVS（之后以 NVS 为准）
    strlcpy(s_ssid, wifi_ssid, sizeof(s_ssid));
    strlcpy(s_pass, wifi_pass, sizeof(s_pass));
    p.putString("ssid", s_ssid);
    p.putString("pass", s_pass);
    Serial.println("[NET] 已将 EEPROM 中的 WiFi 凭据迁移到 NVS");
  }
  p.end();
  strlcpy(wifi_ssid, s_ssid, sizeof(wifi_ssid));

  // 直接读 eFuse 中的 STA MAC（WiFi 启动前 WiFi.macAddress() 返回全 0）
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(s_apSsid, sizeof(s_apSsid), NET_AP_PREFIX "%02X%02X", mac[4], mac[5]);
  Serial.printf("[NET] 主机名: %s (http://%s.local)  配网热点名: %s\n", s_hostname, s_hostname, s_apSsid);
}

// wifi_init() 中调用：启动 STA（非阻塞）；无 SSID 时直接开配网热点
void net_start() {
  WiFi.persistent(false);
  WiFi.setHostname(s_hostname);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  if (s_ssid[0]) net_connectSta();
  else net_startPortal(false);
}

// loop() 中调用
void net_poll() {
  const uint32_t now = millis();
  if (s_apActive) s_dns.processNextRequest();

  // 处理网页 / 串口提交的请求
  if (s_reqWifi) {
    char ssid[33], pass[65];
    portENTER_CRITICAL(&s_reqMux);
    strlcpy(ssid, s_reqSsid, sizeof(ssid));
    strlcpy(pass, s_reqPass, sizeof(pass));
    s_reqWifi = false;
    portEXIT_CRITICAL(&s_reqMux);
    net_saveCreds(ssid, pass);
    s_lostAt = 0;
    Serial.printf("[NET] WiFi 已保存: %s\n", ssid);
    net_connectSta();
  }
  if (s_reqForget) {
    s_reqForget = false;
    net_saveCreds("", "");
    WiFi.disconnect(false, true);
    Serial.println("[NET] 已清除 WiFi 配置");
    net_startPortal(false);
  }
  if (s_reqPortal) {
    s_reqPortal = false;
    net_startPortal(true);
  }
  if (s_reqScan) {
    s_reqScan = false;
    WiFi.scanNetworks(true);    // 异步扫描，结果由网页轮询 /api/scan 读取
  }

  static uint32_t lastCheck = 0;
  if (now - lastCheck < 200) return;
  lastCheck = now;

  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !s_wasConnected) {
    s_wasConnected = true;
    s_connectedAt  = now;
    s_mode         = NET_CONNECTED;
    Serial.printf("[NET] 已连接 %s  IP %s  RSSI %d\n", s_ssid, WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
    if (!s_mdnsStarted) net_startMdns();
    ntp_init();          // 重复调用无副作用
  } else if (!connected && s_wasConnected) {
    s_wasConnected = false;
    s_lostAt       = now;
    if (!s_apActive) s_mode = NET_CONNECTING;
    Serial.println("[NET] 连接断开");
  }

  if (connected) {
    // 连上后延迟关闭热点：有手机连着热点时保留（手动打开的热点保留更久）
    if (s_apActive && WiFi.softAPgetStationNum() == 0) {
      const bool expired = s_apManual ? (now - s_apStart > NET_MANUAL_AP_MS)
                                      : (now - s_connectedAt > NET_AP_LINGER_MS);
      if (expired) net_stopPortal();
    }
    s_mode = NET_CONNECTED;
    return;
  }

  if (!s_ssid[0]) { net_startPortal(false); return; }

  if (!s_apActive) {
    // 首次连接超时，或断线时间过长 → 开启配网热点
    const bool timeout = s_lostAt ? (now - s_lostAt > NET_LOST_TIMEOUT) : (now - s_connStart > NET_CONNECT_TIMEOUT);
    if (timeout) net_startPortal(false);
  } else {
    s_mode = NET_PORTAL;
    // 热点模式下定期重试路由器（有手机连着热点时不重试，避免信道切换打断配网）
    if (now - s_lastRetry > NET_RETRY_MS && WiFi.softAPgetStationNum() == 0) {
      s_lastRetry = now;
      net_connectSta();
    }
  }
}

bool net_isPortal() { return s_apActive; }
bool net_isUp()     { return s_apActive || WiFi.status() == WL_CONNECTED; }

void net_getStatus(NetStatus& s) {
  s.mode         = s_mode;
  s.staConnected = WiFi.status() == WL_CONNECTED;
  s.apActive     = s_apActive;
  strlcpy(s.ssid, s_ssid, sizeof(s.ssid));
  strlcpy(s.ip, s.staConnected ? WiFi.localIP().toString().c_str() : "", sizeof(s.ip));
  s.rssi = s.staConnected ? WiFi.RSSI() : 0;
  strlcpy(s.apSsid, s_apSsid, sizeof(s.apSsid));
  strlcpy(s.apIp, s_apActive ? WiFi.softAPIP().toString().c_str() : "", sizeof(s.apIp));
  s.apClients = s_apActive ? WiFi.softAPgetStationNum() : 0;
  strlcpy(s.hostname, s_hostname, sizeof(s.hostname));
}

void net_requestWifi(const char* ssid, const char* pass) {
  portENTER_CRITICAL(&s_reqMux);
  strlcpy(s_reqSsid, ssid ? ssid : "", sizeof(s_reqSsid));
  strlcpy(s_reqPass, pass ? pass : "", sizeof(s_reqPass));
  s_reqWifi = true;
  portEXIT_CRITICAL(&s_reqMux);
}
void net_requestForget() { s_reqForget = true; }
void net_requestPortal() { s_reqPortal = true; }
void net_requestScan()   { s_reqScan = true; }
