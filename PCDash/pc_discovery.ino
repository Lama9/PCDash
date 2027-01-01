// pc_discovery.ino — 局域网 PC 自动发现（mDNS 查询 _pcdash._tcp）
// PC 端 pcdash-server 用 zeroconf 广播 _pcdash._tcp 服务（TXT: id=设备名）。
// 开关保存在 NVS "net"/"mdisc"，默认关闭。开启后联网状态下每 2 分钟查询一次，合并规则：
//   · IP 已在列表 → 端口不同则更新端口；
//   · 设备名与列表中某台离线 PC 相同（DHCP 换了 IP）→ 替换为新 IP；
//   · 其它新 PC → 列表有空位就追加，满了忽略。
// 合并结果拼成 PCLIST: 命令交给 wifi_handleCommand()，与网页/串口修改列表走同一路径。

#include <ESPmDNS.h>
#include <mdns.h>
#include <Preferences.h>
#include "net_manager.h"
#include "pc_discovery.h"

#define DISC_INTERVAL_MS  120000UL   // 自动搜索间隔
#define DISC_FIRST_DELAY    5000UL   // mDNS 就绪后首次搜索的延时
#define DISC_QUERY_MS       3000     // 单次查询等待时间

extern char     pc_ips[MAX_PC_COUNT][16];
extern byte     pc_ip_count;
extern uint16_t pc_ports[MAX_PC_COUNT];
extern void     wifi_handleCommand(const String &cmd);

static bool          s_discEnabled = false;
static portMUX_TYPE  s_discMux     = portMUX_INITIALIZER_UNLOCKED;
static DiscPC        s_found[DISC_MAX];        // 最近一次结果（任务写、loop/网页读，均在 s_discMux 内拷贝）
static int           s_foundN      = 0;
static volatile bool s_discBusy    = false;    // 查询任务运行中
static volatile bool s_discDone    = false;    // 查询完成，待 loop 处理
static volatile esp_err_t s_discErr = ESP_OK;
static volatile bool s_discReq     = false;    // 立即搜索请求（网页线程可写）
static bool          s_discMerge   = false;    // 本轮结果是否合并进列表
static bool          s_wasReady    = false;
static uint32_t      s_discNextAt  = 0;        // 下次自动搜索时刻
static uint32_t      s_discLastAt  = 0;        // 上次完成时刻（0=从未）

// ── 查询任务（一次性，跑完自删；mdns_query_ptr 会阻塞 DISC_QUERY_MS）────
static void disc_task(void*) {
  DiscPC tmp[DISC_MAX];
  int n = 0;
  mdns_result_t* res = nullptr;
  const esp_err_t err = mdns_query_ptr("_pcdash", "_tcp", DISC_QUERY_MS, DISC_MAX, &res);
  if (err == ESP_OK) {
    const uint32_t me = (uint32_t)WiFi.localIP(), mask = (uint32_t)WiFi.subnetMask();
    for (mdns_result_t* r = res; r && n < DISC_MAX; r = r->next) {
      if (!r->port) continue;
      // PC 可能有多块网卡（WSL/Hyper-V/虚拟机网卡等）：按匹配度打分挑地址
      //   3 = 与本机同网段；2 = 前两段相同（如同为 192.168.x.x 的相邻网段）；1 = 其它
      // （lwIP 地址为网络字节序，低字节是第一段，故前两段掩码为 0x0000FFFF）
      uint32_t pick = 0;
      int best = 0;
      for (mdns_ip_addr_t* a = r->addr; a; a = a->next) {
        if (a->addr.type != ESP_IPADDR_TYPE_V4) continue;
        const uint32_t v = a->addr.u_addr.ip4.addr;
        const int score = ((v & mask) == (me & mask)) ? 3 : ((v & 0x0000FFFFu) == (me & 0x0000FFFFu)) ? 2 : 1;
        if (score > best) { best = score; pick = v; }
      }
      if (!pick) continue;
      DiscPC& d = tmp[n];
      d.id[0] = '\0';
      for (size_t i = 0; i < r->txt_count; i++)
        if (r->txt[i].key && r->txt[i].value && strcmp(r->txt[i].key, "id") == 0)
          strlcpy(d.id, r->txt[i].value, sizeof(d.id));
      if (!d.id[0] && r->instance_name) strlcpy(d.id, r->instance_name, sizeof(d.id));
      strlcpy(d.ip, IPAddress(pick).toString().c_str(), sizeof(d.ip));
      d.port = r->port;
      // 同一服务会从多个接口重复返回：按 IP+端口去重
      bool dup = false;
      for (int k = 0; k < n; k++) if (tmp[k].port == d.port && strcmp(tmp[k].ip, d.ip) == 0) dup = true;
      if (!dup) n++;
    }
    mdns_query_results_free(res);
  }
  portENTER_CRITICAL(&s_discMux);
  memcpy(s_found, tmp, sizeof(DiscPC) * n);
  s_foundN = n;
  portEXIT_CRITICAL(&s_discMux);
  s_discErr  = err;
  s_discDone = true;
  s_discBusy = false;
  vTaskDelete(nullptr);
}

// ── 合并到 PC 列表（loop 上下文）───────────────────────────────
static void disc_merge() {
  DiscPC f[DISC_MAX];
  const int n = disc_snapshot(f, DISC_MAX);
  char     ips[MAX_PC_COUNT][16] = {};
  uint16_t ports[MAX_PC_COUNT]   = {};
  byte     cnt = pc_ip_count;
  for (byte i = 0; i < cnt; i++) { strlcpy(ips[i], pc_ips[i], 16); ports[i] = pc_ports[i]; }

  bool changed = false;
  int  ignored = 0;
  for (int k = 0; k < n; k++) {
    int slot = -1;
    for (byte i = 0; i < cnt; i++) if (strcmp(ips[i], f[k].ip) == 0) slot = i;
    if (slot >= 0) {
      if (ports[slot] != f[k].port) {
        Serial.printf("[DISC] %s 端口更新 %u → %u\n", f[k].ip, ports[slot], f[k].port);
        ports[slot] = f[k].port;
        changed = true;
      }
      continue;
    }
    // 按设备名匹配列表中离线的 PC（pcData.id 最长 15 字符，按此长度比较）
    int byId = -1;
    xSemaphoreTake(g_data_mutex, portMAX_DELAY);
    for (byte i = 0; i < cnt && byId < 0; i++)
      for (int j = 0; j < MAX_PC_COUNT; j++)
        if (pcData[j].sourceIP[0] && strcmp(pcData[j].sourceIP, ips[i]) == 0) {
          if (!pcData[j].connected && strncmp(pcData[j].id, f[k].id, sizeof(pcData[j].id) - 1) == 0) byId = i;
          break;
        }
    xSemaphoreGive(g_data_mutex);
    if (byId >= 0) {
      Serial.printf("[DISC] %s IP 变更 %s → %s\n", f[k].id, ips[byId], f[k].ip);
      strlcpy(ips[byId], f[k].ip, 16);
      ports[byId] = f[k].port;
      changed = true;
    } else if (cnt < MAX_PC_COUNT) {
      Serial.printf("[DISC] 新增 %s %s:%u\n", f[k].id, f[k].ip, f[k].port);
      strlcpy(ips[cnt], f[k].ip, 16);
      ports[cnt] = f[k].port;
      cnt++;
      changed = true;
    } else {
      ignored++;
    }
  }
  if (ignored) Serial.printf("[DISC] 列表已满（%d 台），忽略 %d 台新 PC\n", MAX_PC_COUNT, ignored);
  if (!changed) return;
  String c = "PCLIST:";
  for (byte i = 0; i < cnt; i++) {
    if (i) c += ",";
    c += ips[i]; c += ":"; c += ports[i];
  }
  wifi_handleCommand(c);
}

// ── 公共接口 ────────────────────────────────────────────────────
void disc_begin() {
  Preferences p;
  p.begin("net", true);
  s_discEnabled = p.getBool("mdisc", false);
  p.end();
}

bool disc_enabled()   { return s_discEnabled; }
bool disc_busy()      { return s_discBusy; }
void disc_requestNow() { s_discReq = true; }

void disc_setEnabled(bool on) {
  s_discEnabled = on;
  Preferences p;
  p.begin("net", false);
  p.putBool("mdisc", on);
  p.end();
  if (on) s_discReq = true;
  Serial.printf("[DISC] 自动发现已%s\n", on ? "开启" : "关闭");
}

int disc_snapshot(DiscPC* out, int max) {
  portENTER_CRITICAL(&s_discMux);
  const int n = s_foundN < max ? s_foundN : max;
  memcpy(out, s_found, sizeof(DiscPC) * n);
  portEXIT_CRITICAL(&s_discMux);
  return n;
}

int32_t disc_lastAgo() { return s_discLastAt ? (int32_t)((millis() - s_discLastAt) / 1000) : -1; }

void disc_poll() {
  const bool ready = net_mdnsReady();
  if (ready && !s_wasReady) s_discNextAt = millis() + DISC_FIRST_DELAY;
  s_wasReady = ready;

  if (s_discDone) {
    s_discDone   = false;
    s_discLastAt = millis();
    s_discNextAt = millis() + DISC_INTERVAL_MS;
    if (s_discErr != ESP_OK) {
      Serial.printf("[DISC] 查询失败: %s\n", esp_err_to_name(s_discErr));
    } else {
      DiscPC f[DISC_MAX];
      const int n = disc_snapshot(f, DISC_MAX);
      Serial.printf("[DISC] 发现 %d 台 PC\n", n);
      for (int i = 0; i < n; i++) Serial.printf("  %-16s %s:%u\n", f[i].id, f[i].ip, f[i].port);
      if (s_discMerge && s_discEnabled) disc_merge();
    }
  }

  if (!ready || s_discBusy) return;
  const bool due = s_discReq || (s_discEnabled && (int32_t)(millis() - s_discNextAt) >= 0);
  if (!due) return;
  s_discMerge = s_discEnabled;
  s_discReq   = false;
  s_discBusy  = true;
  if (xTaskCreatePinnedToCore(disc_task, "disc", 4096, nullptr, 1, nullptr, 0) != pdPASS) {
    s_discBusy   = false;
    s_discNextAt = millis() + DISC_INTERVAL_MS;
    Serial.println("[DISC] 创建查询任务失败");
  }
}
