// ntp.ino — 时间同步（ESP-IDF SNTP + POSIX 时区，参考 DHTProject）
// 系统时钟由 SNTP 维护（UTC），TimeLib 通过 sync provider 读取本地时间，
// 现有界面代码中的 hour()/minute()/now() 无需改动。
// 时区与 NTP 服务器保存在 NVS 命名空间 "net"（tz / ntp1 / ntp2），网页「设置」可改。

#include <TimeLib.h>
#include <Preferences.h>
#include <esp_sntp.h>

static char s_tz[48]   = NET_DEFAULT_TZ;
static char s_ntp1[48] = NET_DEFAULT_NTP1;
static char s_ntp2[48] = NET_DEFAULT_NTP2;
static bool s_ntpStarted = false;
static volatile uint32_t s_lastSync = 0;      // 最近一次 SNTP 同步成功的 UTC 时间戳

// SNTP 同步完成回调（lwIP 线程中执行，只记录时间）
static void ntp_onSync(struct timeval*) {
  s_lastSync = (uint32_t)time(nullptr);
}

// TimeLib 时间源：系统 UTC → 本地时间（时钟未同步时返回 0）
static time_t ntp_localProvider() {
  time_t t = time(nullptr);
  if (t < 1700000000) return 0;
  struct tm lt;
  localtime_r(&t, &lt);
  tmElements_t e;
  e.Second = lt.tm_sec;
  e.Minute = lt.tm_min;
  e.Hour   = lt.tm_hour;
  e.Wday   = lt.tm_wday + 1;
  e.Day    = lt.tm_mday;
  e.Month  = lt.tm_mon + 1;
  e.Year   = CalendarYrToTm(lt.tm_year + 1900);
  return makeTime(e);
}

static void ntp_loadConfig() {
  Preferences p;
  p.begin("net", true);
  if (!p.getString("tz",   s_tz,   sizeof(s_tz)))   strlcpy(s_tz,   NET_DEFAULT_TZ,   sizeof(s_tz));
  if (!p.getString("ntp1", s_ntp1, sizeof(s_ntp1))) strlcpy(s_ntp1, NET_DEFAULT_NTP1, sizeof(s_ntp1));
  if (!p.getString("ntp2", s_ntp2, sizeof(s_ntp2))) strlcpy(s_ntp2, NET_DEFAULT_NTP2, sizeof(s_ntp2));
  p.end();
}

static void ntp_apply() {
  sntp_set_time_sync_notification_cb(ntp_onSync);
  configTzTime(s_tz, s_ntp1, s_ntp2[0] ? s_ntp2 : nullptr);
  setSyncProvider(ntp_localProvider);
  setSyncInterval(10);     // TimeLib 每 10 秒读一次系统时钟（不产生网络请求）
}

// WiFi 连上后调用（重复调用无副作用）
void ntp_init() {
  if (s_ntpStarted) return;
  s_ntpStarted = true;
  ntp_loadConfig();
  ntp_apply();
  Serial.printf("[NTP] 已启动: 时区=%s 服务器=%s / %s\n", s_tz, s_ntp1, s_ntp2);
}

bool ntp_ready() {
  return timeStatus() != timeNotSet;
}

// 修改并保存时区 / NTP 服务器（空串表示不修改；ntp2 可为空串清除）
void ntp_setConfig(const char* tz, const char* ntp1, const char* ntp2) {
  Preferences p;
  p.begin("net", false);
  if (tz && *tz)     { strlcpy(s_tz, tz, sizeof(s_tz));       p.putString("tz", s_tz); }
  if (ntp1 && *ntp1) { strlcpy(s_ntp1, ntp1, sizeof(s_ntp1)); p.putString("ntp1", s_ntp1); }
  if (ntp2)          { strlcpy(s_ntp2, ntp2, sizeof(s_ntp2)); p.putString("ntp2", s_ntp2); }
  p.end();
  if (s_ntpStarted) ntp_apply();
  else { setenv("TZ", s_tz, 1); tzset(); }
  now();   // 让 TimeLib 立即按新时区刷新
  Serial.printf("[NTP] 配置已保存: 时区=%s 服务器=%s / %s\n", s_tz, s_ntp1, s_ntp2);
}

// 立即重新同步
void ntp_syncNow() {
  if (!s_ntpStarted) { Serial.println("[NTP] 尚未联网，无法同步"); return; }
  sntp_restart();
  Serial.println("[NTP] 已请求立即同步");
}

const char* ntp_tz()       { return s_tz; }
const char* ntp_server1()  { return s_ntp1; }
const char* ntp_server2()  { return s_ntp2; }
uint32_t    ntp_lastSync() { return s_lastSync; }
