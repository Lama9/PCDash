// net_manager.ino — 网络管理：主机名 + mDNS（http://<主机名>.local）
// 配置保存在 NVS 命名空间 "net"（host）。P2 将在此加入 STA/AP 配网状态机。

#include <ESPmDNS.h>
#include <Preferences.h>

static char s_hostname[33] = NET_DEFAULT_HOST;
static bool s_mdnsStarted  = false;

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

// setup() 中、wifi_init() 之前调用：加载主机名并设置给 WiFi（DHCP 主机名）
void net_begin() {
  Preferences p;
  p.begin("net", true);
  char buf[33] = "";
  p.getString("host", buf, sizeof(buf));
  p.end();
  if (net_validHostname(buf)) strlcpy(s_hostname, buf, sizeof(s_hostname));
  WiFi.setHostname(s_hostname);
  Serial.printf("[NET] 主机名: %s (http://%s.local)\n", s_hostname, s_hostname);
}

const char* net_hostname() { return s_hostname; }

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

// loop() 中调用：连上 WiFi 后启动 mDNS 与时间同步
void net_poll() {
  static uint32_t last = 0;
  if (millis() - last < 500) return;
  last = millis();
  if (WiFi.status() == WL_CONNECTED) {
    if (!s_mdnsStarted) net_startMdns();
    ntp_init();          // 开机时未联网的情况下，联网后补启动（重复调用无副作用）
  }
}
