// wifi_client.ino — WiFi 连接、HTTP 轮询多 PC
#include "camera_server.h"
#include "pc_discovery.h"

extern CCStatus ccStatus;
extern AppState app;
extern void datahub_prevPC();
extern void datahub_nextPC();
extern bool datahub_selectPC(int idx);
extern void settings_save();
extern void settings_saveAudioEnabled(bool en);
extern void settings_saveVoicePack(bool enable);
extern void settings_saveVoiceCounts(uint8_t okCnt, uint8_t busyCnt, uint8_t alarmCnt);
extern void audio_driver_switchMode(uint8_t mode);
extern void audio_driver_notify(AudioNotifyType type);
extern void audio_driver_setVolume(uint8_t vol);
extern void audio_driver_getMP3Status(bool* online, uint8_t* play_state, uint8_t* disk, uint8_t* vol);
extern void audio_driver_testMP3();
extern void audio_driver_playTrack(uint16_t track);
extern void audio_driver_resetShufflers();

static bool wifiEnabled = false;
static bool wifiConnected = false;
static unsigned long wifiDisconnectTime = 0;  // WiFi 断开时刻
static unsigned long httpFailCount = 0;       // HTTP 连续失败计数

bool wifi_isConnected() { return wifiConnected; }

static TaskHandle_t s_pollHandles[MAX_PC_COUNT];  // Poll Task 句柄

// 启动网络（非阻塞）：连接 / 重连 / 配网热点均由 net_manager 的状态机负责
void wifi_init() {
  wifiEnabled = true;
  app.sysState = STATE_WIFI_CONNECTING;
  net_start();
}

// 只跟踪 STA 连接状态，供 Poll Task 与网页判断（重连由 net_manager 处理）
void wifi_poll() {
  const bool c = (WiFi.status() == WL_CONNECTED);
  if (c && !wifiConnected) {
    wifiConnected = true;
    httpFailCount = 0;
    Serial.printf("[WiFi] 已连接，IP: %s%s\n", WiFi.localIP().toString().c_str(),
                  wifiDisconnectTime ? "（重连）" : "");
  } else if (!c && wifiConnected) {
    wifiConnected = false;
    wifiDisconnectTime = millis();
    Serial.println("[WiFi] 连接断开");
  }
}

void wifi_pollPC(byte index) {
  if (index >= pc_ip_count) return;
  if (strlen(pc_ips[index]) == 0) return;

  String url = "http://" + String(pc_ips[index]) + ":" + String(pc_ports[index]) + "/api/status";

  WiFiClient wifiClient;
  HTTPClient http;
  http.begin(wifiClient, url);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.setConnectTimeout(HTTP_CONNECT_TIMEOUT_MS);   // 离线 PC 快速失败（默认 5s）

  int httpCode = http.GET();
  if (httpCode == HTTP_CODE_OK) {
    httpFailCount = 0;
    String payload = http.getString();
    int pcIdx = serial_parseJSON(payload.c_str(), 1, pc_ips[index]);  // 传入 IP 供 sourceIP 存储
    if (pcIdx >= 0) {
      bg_checkAndDownload(pc_ips[index], pc_ports[index], pcData[pcIdx].bgHash);
    }
  } else {
    httpFailCount++;
    Serial.printf("[WiFi] PC%d (%s) HTTP失败: %d (连续%lu次, RSSI=%d)\n",
                  index, pc_ips[index], httpCode,
                  httpFailCount, WiFi.RSSI());
    if (index == app.currentPC) {
      memset(&ccStatus, 0, sizeof(CCStatus));
      strcpy(ccStatus.state, "off");
    }
  }
  http.end();
}

// 串口命令处理（配置 WiFi 和 PC IP）
void wifi_handleCommand(const String &cmd) {
  // WIFI:ssid,password
  if (cmd.startsWith("WIFI:")) {
    String params = cmd.substring(5);
    int comma = params.indexOf(',');
    if (comma > 0) {
      String ssid = params.substring(0, comma);
      String pass = params.substring(comma + 1);
      net_requestWifi(ssid.c_str(), pass.c_str());   // 保存到 NVS 并立即重连（无需重启）
      Serial.printf("[CMD] WIFI OK: ssid=%s，正在连接\n", ssid.c_str());
    } else {
      Serial.println("[CMD] WIFI 格式错误，应为 WIFI:ssid,password");
    }
    Serial.flush();
  }
  // PORTAL — 手动打开配网热点（无人连接 3 分钟后自动关闭）
  else if (cmd.equalsIgnoreCase("PORTAL")) {
    net_requestPortal();
    Serial.println("[CMD] PORTAL OK: 正在开启配网热点");
    Serial.flush();
  }
  // FORGET — 清除 WiFi 配置并进入配网
  else if (cmd.equalsIgnoreCase("FORGET")) {
    net_requestForget();
    Serial.println("[CMD] FORGET OK: 已清除 WiFi，进入配网");
    Serial.flush();
  }
  // PCIP:index,ip
  else if (cmd.startsWith("PCIP:")) {
    String params = cmd.substring(5);
    int comma = params.indexOf(',');
    if (comma > 0) {
      int idx = params.substring(0, comma).toInt();
      String ip = params.substring(comma + 1);
      settings_savePC_IP(idx, ip.c_str());
      Serial.printf("[CMD] PCIP OK: PC%d=%s\n", idx, ip.c_str());
    } else {
      Serial.println("[CMD] PCIP 格式错误，应为 PCIP:0,192.168.1.x");
    }
    Serial.flush();
  }
  // PORT:index,port — 设置槽位端口（如 PORT:0,18266）
  else if (cmd.startsWith("PORT:")) {
    String params = cmd.substring(5);
    int comma = params.indexOf(',');
    if (comma > 0) {
      int idx = params.substring(0, comma).toInt();
      uint16_t port = params.substring(comma + 1).toInt();
      if (idx < 0 || idx >= MAX_PC_COUNT) {
        Serial.printf("[CMD] PORT 槽位超范围 (0-%d)\n", MAX_PC_COUNT - 1);
      } else if (port == 0) {
        Serial.println("[CMD] PORT 端口号无效");
      } else {
        settings_savePort(idx, port);
        Serial.printf("[CMD] PORT OK: PC%d=%d\n", idx, port);
      }
    } else {
      Serial.println("[CMD] PORT 格式: PORT:index,port (如 PORT:0,18266)");
    }
    Serial.flush();
  }
  // DELPC:index — 删除槽位（IP+PORT 同步清除，后续槽位前移，Task 重启）
  else if (cmd.startsWith("DELPC:")) {
    String idxStr = cmd.substring(6);
    if (idxStr.length() == 0 || !isDigit(idxStr[0])) {
      Serial.println("[CMD] DELPC 格式错误，应为 DELPC:index (如 DELPC:0)");
      Serial.flush();
      return;
    }
    int idx = idxStr.toInt();
    if (pc_ip_count == 0) {
      Serial.println("[CMD] DELPC 无已配置设备");
    } else if (idx < 0 || idx >= (int)pc_ip_count) {
      Serial.printf("[CMD] DELPC 槽位超范围，当前 0-%d\n", pc_ip_count - 1);
    } else {
      char delIP[16];
      strlcpy(delIP, pc_ips[idx], sizeof(delIP));  // 在删除前记录 IP
      Serial.printf("[CMD] 删除 PC%d: %s:%d\n", idx, delIP, pc_ports[idx]);
      wifi_stopPollTasks();                         // 先停所有 Task
      settings_deletePC((byte)idx);                 // 更新 EEPROM 和 pc_ips[]
      xSemaphoreTake(g_data_mutex, portMAX_DELAY);
      datahub_deleteByIP(delIP);                    // 按 IP 精准匹配 pcData 槽位
      xSemaphoreGive(g_data_mutex);
      wifi_startPollTasks();                        // 按新配置重启 Task
      Serial.printf("[CMD] DELPC OK: 剩余 %d 台\n", pc_ip_count);
    }
    Serial.flush();
  }
  // PCLIST:ip[:port],ip[:port],... — 整体替换 PC 槽位列表并重启 Poll Task（网页设置用；PCLIST: 清空）
  else if (cmd.startsWith("PCLIST:")) {
    char ips[MAX_PC_COUNT][16] = {};
    uint16_t ports[MAX_PC_COUNT] = {};
    byte n = 0;
    bool ok = true;
    String s = cmd.substring(7);
    int start = 0;
    while (start < (int)s.length()) {
      int c = s.indexOf(',', start);
      if (c < 0) c = s.length();
      String item = s.substring(start, c);
      item.trim();
      start = c + 1;
      if (item.length() == 0) continue;
      if (n >= MAX_PC_COUNT) { ok = false; break; }
      int colon = item.indexOf(':');
      String ip = colon > 0 ? item.substring(0, colon) : item;
      long port = colon > 0 ? item.substring(colon + 1).toInt() : DEFAULT_HTTP_PORT;
      IPAddress tmp;
      if (!tmp.fromString(ip) || port <= 0 || port > 65535) { ok = false; break; }
      strlcpy(ips[n], ip.c_str(), 16);
      ports[n] = (uint16_t)port;
      n++;
    }
    if (!ok) {
      Serial.printf("[CMD] PCLIST 格式错误（最多 %d 台），应为 PCLIST:192.168.1.10:18266,192.168.1.11\n", MAX_PC_COUNT);
    } else {
      wifi_stopPollTasks();
      // 被移除的 IP：清理其运行时数据槽
      xSemaphoreTake(g_data_mutex, portMAX_DELAY);
      for (byte i = 0; i < pc_ip_count; i++) {
        bool keep = false;
        for (byte j = 0; j < n; j++) if (strcmp(pc_ips[i], ips[j]) == 0) keep = true;
        if (!keep && pc_ips[i][0]) datahub_deleteByIP(pc_ips[i]);
      }
      xSemaphoreGive(g_data_mutex);
      settings_savePCList(ips, ports, n);
      wifi_startPollTasks();
      Serial.printf("[CMD] PCLIST OK: %d 台\n", n);
    }
    Serial.flush();
  }
  // DISCOVER:1/0 — 开关局域网 PC 自动发现（mDNS）；DISCOVER / DISCOVER:NOW — 立即搜索一次
  else if (cmd.equalsIgnoreCase("DISCOVER") || (cmd.length() > 9 && cmd.substring(0, 9).equalsIgnoreCase("DISCOVER:"))) {
    String v = cmd.length() > 9 ? cmd.substring(9) : String("NOW");
    if (v.equalsIgnoreCase("NOW")) {
      disc_requestNow();
      Serial.printf("[CMD] DISCOVER: 开始搜索（自动发现%s，%s）\n", disc_enabled() ? "已开启" : "已关闭",
                    disc_enabled() ? "结果会合并进 PC 列表" : "仅打印结果");
    } else if (v == "1" || v.equalsIgnoreCase("ON") || v == "0" || v.equalsIgnoreCase("OFF")) {
      disc_setEnabled(v == "1" || v.equalsIgnoreCase("ON"));
      Serial.printf("[CMD] DISCOVER OK: 自动发现%s\n", disc_enabled() ? "已开启" : "已关闭");
    } else {
      Serial.println("[CMD] DISCOVER 格式: DISCOVER:1 / DISCOVER:0 / DISCOVER:NOW");
    }
    Serial.flush();
  }
  // HOSTNAME:name — 设置主机名（mDNS http://name.local）
  else if (cmd.length() >= 9 && cmd.substring(0, 9).equalsIgnoreCase("HOSTNAME:")) {
    String h = cmd.substring(9);
    h.trim();
    if (net_setHostname(h.c_str())) Serial.printf("[CMD] HOSTNAME OK: http://%s.local\n", net_hostname());
    else Serial.println("[CMD] HOSTNAME 无效：只允许小写字母、数字、连字符，1~32 字符");
    Serial.flush();
  }
  // TIMECFG:tz|ntp1|ntp2 — 设置时区（POSIX 格式）与 NTP 服务器（用 | 分隔，因 TZ 串可能含逗号）
  else if (cmd.length() >= 8 && cmd.substring(0, 8).equalsIgnoreCase("TIMECFG:")) {
    String s = cmd.substring(8);
    int a = s.indexOf('|');
    int b = (a >= 0) ? s.indexOf('|', a + 1) : -1;
    String tz   = (a >= 0) ? s.substring(0, a) : s;
    String ntp1 = (a >= 0) ? s.substring(a + 1, b >= 0 ? b : s.length()) : "";
    String ntp2 = (b >= 0) ? s.substring(b + 1) : "";
    tz.trim(); ntp1.trim(); ntp2.trim();
    if (tz.length() == 0 || tz.length() > 47 || ntp1.length() > 47 || ntp2.length() > 47) {
      Serial.println("[CMD] TIMECFG 格式错误，应为 TIMECFG:CST-8|ntp.aliyun.com|cn.pool.ntp.org");
    } else {
      ntp_setConfig(tz.c_str(), ntp1.c_str(), b >= 0 ? ntp2.c_str() : nullptr);
      Serial.println("[CMD] TIMECFG OK");
    }
    Serial.flush();
  }
  // TIMESYNC — 立即重新同步 NTP
  else if (cmd.equalsIgnoreCase("TIMESYNC")) {
    ntp_syncNow();
    Serial.flush();
  }
  // STATUS — 打印系统全状态
  else if (cmd.equalsIgnoreCase("STATUS")) {
    unsigned long sec = millis() / 1000;
    unsigned long h = sec / 3600, m = (sec % 3600) / 60, s = sec % 60;

    static const char* stateNames[] = {
      "BOOT", "WIFI_CONNECTING", "WAITING_DATA", "RUNNING", "DATA_TIMEOUT"
    };
    const char* stName = (app.sysState <= STATE_DATA_TIMEOUT)
                         ? stateNames[app.sysState] : "UNKNOWN";

    Serial.println("\n====== PCDash STATUS ======");
    Serial.printf("  运行时长: %luh%lum%lus\n", h, m, s);
    Serial.printf("  系统状态: %s (%d)\n", stName, app.sysState);
    Serial.printf("  自动切换: %s (间隔: %u秒)\n", app.autoScroll ? "ON" : "OFF", app.autoScrollSec > 0 ? app.autoScrollSec : 3);

    static const char* hwModeDescs[] = {
      "",
      "模式1: 现有无声 (3色LED: 38/39/40, CAM完好)",
      "模式2: 蜂鸣器 (PWM:" PIN_STR(PIN_BUZZER_PWM) ", 3色LED: 38/39/40, CAM完好)",
      "模式3: I2S功放 (BCLK:" PIN_STR(PIN_I2S_BCLK) ", LRC:" PIN_STR(PIN_I2S_LRC) ", DIN:13, 3色LED, CAM占用)",
      "模式4: I2S功放+单线灯 (BCLK:" PIN_STR(PIN_I2S_BCLK) ", LRC:" PIN_STR(PIN_I2S_LRC) ", DIN:39, WS2812:38, CAM完好)",
      "模式5: 串口MP3 (TX:" PIN_STR(PIN_MP3_TX) ", RX:" PIN_STR(PIN_MP3_RX) ", 3色LED: 38/39/40, CAM完好)"
    };
    uint8_t hw_m = (app.hardwareMode >= 1 && app.hardwareMode <= 5) ? app.hardwareMode : 1;
    Serial.printf("  硬件模式: [%d] %s\n", hw_m, hwModeDescs[hw_m]);
    Serial.printf("  全局发声: %s (音量: %d/30)\n", app.audioEnabled ? "ON (播报中)" : "OFF (全局静音)", app.audioVolume);
    if (app.hardwareMode == HW_MODE_UART_MP3) {
      bool mp3_online = false;
      uint8_t play_st = 0, disk = 0xFF, vol = 0;
      audio_driver_getMP3Status(&mp3_online, &play_st, &disk, &vol);
      const char* stStr = (play_st == 1) ? "播放中" : (play_st == 2) ? "暂停" : "停止";
      const char* diskStr = (disk == 0) ? "U盘" : (disk == 1) ? "TF卡" : (disk == 2) ? "FLASH" : "无介质";
      Serial.printf("  MP3 模块: %s [存储: %s, 状态: %s, 模块音量: %d]\n",
                    mp3_online ? "在线 (双向正常)" : "未收到模块回复 (请检查RX/TX接线或供电)",
                    diskStr, stStr, vol);
      Serial.printf("  MP3 语音包: %s [随机池条数: 成功=%u, 工作=%u, 告警=%u]\n",
                    app.mp3VoicePack ? "趣味语音包 (ON)" : "防社死极简音 (OFF)",
                    app.voiceCntSuccess, app.voiceCntBusy, app.voiceCntAlarm);
    }

    // WiFi
    Serial.println("------ WiFi ------");
    Serial.printf("  SSID: %s\n", wifi_ssid);
    Serial.printf("  状态: %s\n", wifiConnected ? "已连接" : "断开");
    if (wifiConnected) {
      Serial.printf("  IP:   %s\n", WiFi.localIP().toString().c_str());
      Serial.printf("  RSSI: %d dBm\n", WiFi.RSSI());
    }
    {
      NetStatus ns;
      net_getStatus(ns);
      Serial.printf("  网络模式: %s  主机名: %s.local\n",
                    ns.mode == NET_CONNECTED ? "已连接" : ns.mode == NET_PORTAL ? "配网热点" : "连接中", ns.hostname);
      if (ns.apActive) Serial.printf("  配网热点: %s  http://%s/  已连接 %d 台\n", ns.apSsid, ns.apIp, ns.apClients);
      Serial.printf("  PC 自动发现: %s  上次搜索: %ld 秒前%s\n", disc_enabled() ? "开启" : "关闭", (long)disc_lastAgo(), disc_busy() ? "（搜索中）" : "");
    }
    Serial.printf("  HTTP连续失败: %lu\n", httpFailCount);

    // NTP
    Serial.println("------ NTP ------");
    if (timeStatus() != timeNotSet) {
      Serial.printf("  状态: 已同步  %04d-%02d-%02d %02d:%02d:%02d\n",
                    year(), month(), day(), hour(), minute(), second());
    } else {
      Serial.println("  状态: 未同步");
    }

    // EEPROM 配置（DELPC:N 操作的是此表）
    Serial.println("------ EEPROM 配置（DELPC:N 删此行）------");
    for (int i = 0; i < MAX_PC_COUNT; i++) {
      if (i < pc_ip_count && strlen(pc_ips[i]) > 0) {
        Serial.printf("  [%d] IP=%-16s 端口=%d\n", i, pc_ips[i], pc_ports[i]);
      } else {
        Serial.printf("  [%d] (空)\n", i);
      }
    }
    // 运行时设备（pcData 顺序 = 首次响应顺序，与 EEPROM 索引无关）
    Serial.println("------ 运行时设备 ------");
    Serial.printf("  已注册: %d  当前显示: PC%d\n", app.pcCount, app.currentPC);
    for (int i = 0; i < app.pcCount; i++) {
      unsigned long age = millis() - pcData[i].lastUpdate;
      const char* src = pcData[i].source == 1 ? "WiFi" :
                        pcData[i].source == 2 ? "Serial" : "无";
      Serial.printf("  [%d] ID=%-12s 连接=%s 来源=%-6s IP=%-16s 年龄=%lus%s\n",
                    i, pcData[i].id,
                    pcData[i].connected ? "ON " : "OFF",
                    src,
                    pcData[i].sourceIP[0] ? pcData[i].sourceIP : "-",
                    age / 1000,
                    (i == app.currentPC) ? " ★当前" : "");
    }

    // DHT11
    Serial.println("------ DHT11 ------");
    if (app.roomValid) {
      Serial.printf("  温度: %d°C  湿度: %d%%\n", app.roomTemp, app.roomHumidity);
    } else {
      Serial.println("  状态: 无效");
    }

    // 摄像头
    Serial.println("------ 摄像头 ------");
    camera_server_print_status();

    // 内存
    Serial.println("------ 内存 ------");
    Serial.printf("  ESP堆: free=%u max_block=%u\n",
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
#if DIAG_USE_LV_MEM_MONITOR
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    Serial.printf("  LVGL: free=%u/%u frag=%u%%\n",
                  mon.free_size, mon.total_size, (unsigned)mon.frag_pct);
#endif

    Serial.println("===========================\n");
    Serial.flush();
  }
  // PREV / PAGE:PREV — 上一页 / 上一台 PC
  else if (cmd.equalsIgnoreCase("PREV") || cmd.equalsIgnoreCase("PAGE:PREV")) {
    if (app.pcCount <= 1) {
      Serial.println("[CMD] PREV: 仅有 1 台设备或无在线设备，无需翻页");
    } else {
      datahub_prevPC();
      app.lastManualSwitch = millis();
      Serial.printf("[CMD] PREV OK: 当前显示 PC%d (%s)\n", app.currentPC, pcData[app.currentPC].id);
    }
    Serial.flush();
  }
  // NEXT / PAGE:NEXT — 下一页 / 下一台 PC
  else if (cmd.equalsIgnoreCase("NEXT") || cmd.equalsIgnoreCase("PAGE:NEXT")) {
    if (app.pcCount <= 1) {
      Serial.println("[CMD] NEXT: 仅有 1 台设备或无在线设备，无需翻页");
    } else {
      datahub_nextPC();
      app.lastManualSwitch = millis();
      Serial.printf("[CMD] NEXT OK: 当前显示 PC%d (%s)\n", app.currentPC, pcData[app.currentPC].id);
    }
    Serial.flush();
  }
  // SELECT:n — 直接切换到槽位 n 的 PC（网页数据源表点选）
  else if (cmd.length() > 7 && cmd.substring(0, 7).equalsIgnoreCase("SELECT:")) {
    const int idx = cmd.substring(7).toInt();
    if (datahub_selectPC(idx)) {
      app.lastManualSwitch = millis();   // 与手动滑动一致：重置自动轮换计时
      Serial.printf("[CMD] SELECT OK: 当前显示 PC%d (%s)\n", app.currentPC, pcData[app.currentPC].id);
    } else {
      Serial.printf("[CMD] SELECT 失败: 槽位 %d 无效或离线\n", idx);
    }
    Serial.flush();
  }
  // AUTOSCROLL:1/0/ON/OFF — 开启/关闭设备自动轮换
  else if (cmd.length() >= 11 && cmd.substring(0, 11).equalsIgnoreCase("AUTOSCROLL:")) {
    String val = cmd.substring(11);
    val.trim();
    if (val.equalsIgnoreCase("1") || val.equalsIgnoreCase("ON") || val.equalsIgnoreCase("TRUE")) {
      app.autoScroll = true;
      app.lastPageSwitch = millis();
      app.lastManualSwitch = millis();
      settings_save();
      Serial.println("[CMD] AUTOSCROLL OK: 自动轮播已开启 (ON)");
    } else if (val.equalsIgnoreCase("0") || val.equalsIgnoreCase("OFF") || val.equalsIgnoreCase("FALSE")) {
      app.autoScroll = false;
      settings_save();
      Serial.println("[CMD] AUTOSCROLL OK: 自动轮播已关闭 (OFF)");
    } else {
      Serial.println("[CMD] AUTOSCROLL 格式错误，应为 AUTOSCROLL:1 或 AUTOSCROLL:0 (支持 ON/OFF)");
    }
    Serial.flush();
  }
  // SCROLLTIME:sec — 设置自动轮换间隔时间（秒）
  else if (cmd.length() >= 11 && cmd.substring(0, 11).equalsIgnoreCase("SCROLLTIME:")) {
    String val = cmd.substring(11);
    val.trim();
    int sec = val.toInt();
    if (sec >= 1 && sec <= 3600) {
      app.autoScrollSec = (uint16_t)sec;
      app.lastPageSwitch = millis();
      app.lastManualSwitch = millis();
      settings_save();
      Serial.printf("[CMD] SCROLLTIME OK: 自动轮换间隔设置为 %d 秒\n", sec);
    } else {
      Serial.println("[CMD] SCROLLTIME 范围无效，应为 1-3600 秒 (如 SCROLLTIME:5)");
    }
    Serial.flush();
  }
  // MODE:1~5 — 设置硬件外设模式
  else if (cmd.length() >= 5 && cmd.substring(0, 5).equalsIgnoreCase("MODE:")) {
    String val = cmd.substring(5);
    val.trim();
    int mode = val.toInt();
    if (mode >= 1 && mode <= 5) {
      audio_driver_switchMode((uint8_t)mode);
      static const char* modeNames[] = {
        "",
        "模式1: 现有无声模式 (3色分立灯, CAM完好)",
        "模式2: 蜂鸣器模式 (PWM GPIO" PIN_STR(PIN_BUZZER_PWM) " + 3色分立灯, CAM完好)",
        "模式3: I2S功放模式 (MAX98357A DIN=13, 借用CAM_PCLK)",
        "模式4: I2S功放+单线灯 (MAX98357A DIN=39 + WS2812 DIN=38, CAM完好)",
        "模式5: 串口MP3模式 (CX-SP5T TX=" PIN_STR(PIN_MP3_TX) " RX=" PIN_STR(PIN_MP3_RX) " + 3色分立灯, CAM完好)"
      };
      Serial.printf("[CMD] MODE OK: 已切换为 %s\n", modeNames[mode]);
    } else {
      Serial.println("[CMD] MODE 无效，可选范围 1~5 (如 MODE:2)");
    }
    Serial.flush();
  }
  // AUDIO:1/0/ON/OFF / MUTE:1/0 — 全局发声开关
  else if ((cmd.length() >= 6 && cmd.substring(0, 6).equalsIgnoreCase("AUDIO:")) ||
           (cmd.length() >= 5 && cmd.substring(0, 5).equalsIgnoreCase("MUTE:"))) {
    bool isMuteCmd = cmd.substring(0, 5).equalsIgnoreCase("MUTE:");
    String val = isMuteCmd ? cmd.substring(5) : cmd.substring(6);
    val.trim();
    bool enable = false;
    bool valid = false;
    if (val.equalsIgnoreCase("1") || val.equalsIgnoreCase("ON") || val.equalsIgnoreCase("TRUE")) {
      enable = !isMuteCmd;
      valid = true;
    } else if (val.equalsIgnoreCase("0") || val.equalsIgnoreCase("OFF") || val.equalsIgnoreCase("FALSE")) {
      enable = isMuteCmd;
      valid = true;
    }
    if (valid) {
      settings_saveAudioEnabled(enable);
      Serial.printf("[CMD] AUDIO OK: 语音与提示音已%s\n", enable ? "开启 (ON)" : "关闭 (OFF/静音)");
      if (enable) {
        audio_driver_notify(NOTIFY_SUCCESS);
      }
    } else {
      Serial.println("[CMD] AUDIO 格式错误，应为 AUDIO:1 或 AUDIO:0 (支持 ON/OFF)");
    }
    Serial.flush();
  }
  // VOLUME:level / VOL:level — 设置系统音量 (0~30)
  else if ((cmd.length() >= 7 && cmd.substring(0, 7).equalsIgnoreCase("VOLUME:")) ||
           (cmd.length() >= 4 && cmd.substring(0, 4).equalsIgnoreCase("VOL:"))) {
    bool isShort = cmd.substring(0, 4).equalsIgnoreCase("VOL:");
    String val = isShort ? cmd.substring(4) : cmd.substring(7);
    val.trim();
    int v = val.toInt();
    if (v >= 0 && v <= 30) {
      audio_driver_setVolume((uint8_t)v);
      Serial.printf("[CMD] VOLUME OK: 系统播报音量设置为 %d/30\n", v);
    } else {
      Serial.println("[CMD] VOLUME 范围错误，可选 0~30 (如 VOL:25)");
    }
    Serial.flush();
  }
  // VOICE:1/0/ON/OFF/PACK/BEEP — 防社死模式与趣味语音包一键切换
  else if (cmd.length() >= 6 && cmd.substring(0, 6).equalsIgnoreCase("VOICE:")) {
    String val = cmd.substring(6);
    val.trim();
    if (val.equalsIgnoreCase("1") || val.equalsIgnoreCase("ON") ||
        val.equalsIgnoreCase("TRUE") || val.equalsIgnoreCase("PACK")) {
      settings_saveVoicePack(true);
      Serial.println("[CMD] VOICE OK: 已开启趣味随机语音包模式 (PACK)");
      audio_driver_notify(NOTIFY_SUCCESS);
    } else if (val.equalsIgnoreCase("0") || val.equalsIgnoreCase("OFF") ||
               val.equalsIgnoreCase("FALSE") || val.equalsIgnoreCase("BEEP")) {
      settings_saveVoicePack(false);
      Serial.println("[CMD] VOICE OK: 已切换为防社死极简提示音模式 (BEEP)");
      audio_driver_notify(NOTIFY_SUCCESS);
    } else {
      Serial.println("[CMD] VOICE 格式错误，应为 VOICE:1 (语音包) 或 VOICE:0 (防社死极简音)");
    }
    Serial.flush();
  }
  // VOICECOUNT:ok,busy,alarm — 动态配置各场景 MP3 语音条数 (1~99)
  else if (cmd.length() >= 11 && cmd.substring(0, 11).equalsIgnoreCase("VOICECOUNT:")) {
    String params = cmd.substring(11);
    params.trim();
    int c1 = params.indexOf(',');
    int c2 = (c1 > 0) ? params.indexOf(',', c1 + 1) : -1;
    if (c1 > 0 && c2 > c1 + 1 && params.indexOf(',', c2 + 1) < 0) {
      int okCnt    = params.substring(0, c1).toInt();
      int busyCnt  = params.substring(c1 + 1, c2).toInt();
      int alarmCnt = params.substring(c2 + 1).toInt();
      if (okCnt >= 1 && okCnt <= MP3_VOICE_MAX_COUNT &&
          busyCnt >= 1 && busyCnt <= MP3_VOICE_MAX_COUNT &&
          alarmCnt >= 1 && alarmCnt <= MP3_VOICE_MAX_COUNT) {
        settings_saveVoiceCounts((uint8_t)okCnt, (uint8_t)busyCnt, (uint8_t)alarmCnt);
        audio_driver_resetShufflers();
        Serial.printf("[CMD] VOICECOUNT OK: 成功=%d, 工作=%d, 告警=%d (洗牌池已重置)\n",
                      okCnt, busyCnt, alarmCnt);
      } else {
        Serial.printf("[CMD] VOICECOUNT 数值越界，每段允许 1~%d\n", MP3_VOICE_MAX_COUNT);
      }
    } else {
      Serial.println("[CMD] VOICECOUNT 格式错误，应为 VOICECOUNT:ok,busy,alarm (如 VOICECOUNT:8,8,8)");
    }
    Serial.flush();
  }
  // TEST:MP3 — 专门测试 CX-SP5T 模块硬件通信
  else if (cmd.equalsIgnoreCase("TEST:MP3") || cmd.equalsIgnoreCase("TESTMP3")) {
    audio_driver_testMP3();
    Serial.flush();
  }
  // PLAY:OK/BUSY/ALARM 或 PLAY:1~65535 — 手动点播测试场景或指定编号曲目
  else if (cmd.length() >= 5 && cmd.substring(0, 5).equalsIgnoreCase("PLAY:")) {
    String val = cmd.substring(5);
    val.trim();
    if (val.equalsIgnoreCase("OK") || val.equalsIgnoreCase("SUCCESS")) {
      Serial.println("[CMD] 手动触发场景试听: SUCCESS");
      audio_driver_notify(NOTIFY_SUCCESS);
    } else if (val.equalsIgnoreCase("BUSY")) {
      Serial.println("[CMD] 手动触发场景试听: BUSY");
      audio_driver_notify(NOTIFY_BUSY);
    } else if (val.equalsIgnoreCase("ALARM")) {
      Serial.println("[CMD] 手动触发场景试听: ALARM");
      audio_driver_notify(NOTIFY_ALARM);
    } else {
      bool allDigits = val.length() > 0;
      for (int i = 0; i < (int)val.length(); i++) {
        if (!isDigit(val[i])) {
          allDigits = false;
          break;
        }
      }
      long track = allDigits ? val.toInt() : 0;
      if (track >= 1 && track <= 65535) {
        audio_driver_playTrack((uint16_t)track);
      } else {
        Serial.println("[CMD] PLAY 格式错误，应为 PLAY:OK/BUSY/ALARM 或 PLAY:1~65535 (如 PLAY:102)");
      }
    }
    Serial.flush();
  }
  // CAM:ON/OFF/STATUS — 按需 Web 摄像头控制
  else if (cmd.length() >= 4 && cmd.substring(0, 4).equalsIgnoreCase("CAM:")) {
    String val = cmd.substring(4);
    val.trim();
    if (val.equalsIgnoreCase("ON") || val.equalsIgnoreCase("1")) {
      char errMsg[96] = "";
      if (camera_server_start_cam(errMsg, sizeof(errMsg))) {
        Serial.printf("[CMD] CAM OK: 摄像头已开启，访问 http://%s/\n",
                      wifiConnected ? WiFi.localIP().toString().c_str() : "<等待WiFi>");
      } else {
        Serial.printf("[CMD] CAM 失败: %s\n", errMsg);
      }
    } else if (val.equalsIgnoreCase("OFF") || val.equalsIgnoreCase("0")) {
      camera_server_stop_cam("串口指令关闭");
      Serial.println("[CMD] CAM OK: 摄像头已关闭");
    } else if (val.equalsIgnoreCase("STATUS")) {
      Serial.println("------ 摄像头 ------");
      camera_server_print_status();
    } else {
      Serial.println("[CMD] CAM 格式错误，应为 CAM:ON / CAM:OFF / CAM:STATUS");
    }
    Serial.flush();
  }
  // SHOT — 串口截屏（RLE565 + Base64 + CRC32，PC 端用 Tools\screenshot\pcdash_shot.py 接收）
  else if (cmd.equalsIgnoreCase("SHOT") || cmd.equalsIgnoreCase("SHOT PC")) {
    screenshot_serial();
  }
  // SCREEN:CC / SCREEN:MAIN — 远程切换屏幕（便于截图调试 CC 详情页）
  else if (cmd.length() >= 7 && cmd.substring(0, 7).equalsIgnoreCase("SCREEN:")) {
    String val = cmd.substring(7);
    val.trim();
    extern lv_obj_t* cc_screen_create(void);
    if (val.equalsIgnoreCase("CC")) {
      // 已在 CC 页时不重建（cc_screen_create 会删除旧屏，不能删除正在显示的屏幕）
      if (lv_screen_active() == ui_scrmain) {
        lv_obj_t* scr = cc_screen_create();
        if (scr) lv_screen_load_anim(scr, LV_SCR_LOAD_ANIM_NONE, 0, 0, false);
      }
      Serial.println("[CMD] SCREEN OK: CC 详情页");
    } else if (val.equalsIgnoreCase("NET")) {
      extern void net_screen_open(bool autoEntered);
      net_screen_open(false);
      Serial.println("[CMD] SCREEN OK: NETWORK 页");
    } else if (val.equalsIgnoreCase("MAIN")) {
      // 从 CC 页返回时自动删除 CC 屏（与返回按钮行为一致）
      bool fromCC = lv_screen_active() != ui_scrmain;
      lv_screen_load_anim(ui_scrmain, LV_SCR_LOAD_ANIM_NONE, 0, 0, fromCC);
      Serial.println("[CMD] SCREEN OK: 主屏");
    } else {
      Serial.println("[CMD] SCREEN 格式错误，应为 SCREEN:CC / SCREEN:NET / SCREEN:MAIN");
    }
  }
  // CC:FOCUS:n — 模拟点击 CC 页列表第 n 行（1 起）切换焦点；n=0 取消钉选（远程调试用）
  else if (cmd.length() >= 9 && cmd.substring(0, 9).equalsIgnoreCase("CC:FOCUS:")) {
    extern bool cc_screen_focus_row(int row);
    int n = cmd.substring(9).toInt();
    bool ok = cc_screen_focus_row(n - 1);
    Serial.printf("[CMD] CC:FOCUS:%d %s\n", n, ok ? "OK" : "失败（不在 CC 页或该行为空）");
  }
  // PERF — 输出并清零 LVGL 渲染/推屏性能统计（两次 PERF 之间为统计窗口）
  else if (cmd.equalsIgnoreCase("PERF")) {
    extern void diag_perf_report(void);
    diag_perf_report();
  }
  // HELP / ? — 打印配置命令说明
  else if (cmd.equalsIgnoreCase("HELP") || cmd.equals("?")) {
    Serial.println("\n====== PCDash 串口配置命令帮助 ======");
    Serial.println("  WIFI:ssid,password       - 配置 WiFi SSID 与密码（写入 NVS，立即重连）");
    Serial.println("  PORTAL                   - 手动开启配网热点 PCDash-XXXX（http://192.168.4.1）");
    Serial.println("  FORGET                   - 清除 WiFi 配置并进入配网");
    Serial.println("  PCIP:index,ip            - 设置槽位 PC IP (0-2, 如 PCIP:0,192.168.1.100)");
    Serial.println("  PORT:index,port          - 设置槽位 HTTP 轮询端口 (0-2, 默认 18266, 如 PORT:0,18266)");
    Serial.println("  DELPC:index              - 删除槽位 PC 配置并重排 (如 DELPC:0)");
    Serial.println("  PCLIST:ip[:port],...     - 整体替换 PC 列表并重启轮询 (如 PCLIST:192.168.1.10,192.168.1.11:18266)");
    Serial.println("  HOSTNAME:name            - 设置主机名 (mDNS: http://name.local，默认 pcdash)");
    Serial.println("  TIMECFG:tz|ntp1|ntp2     - 设置 POSIX 时区与 NTP 服务器 (如 TIMECFG:CST-8|ntp.aliyun.com|cn.pool.ntp.org)");
    Serial.println("  TIMESYNC                 - 立即重新同步 NTP 时间");
    Serial.println("  DISCOVER:1/0             - 开关局域网 PC 自动发现 (mDNS _pcdash._tcp，默认关)");
    Serial.println("  DISCOVER[:NOW]           - 立即搜索一次局域网 PC");
    Serial.println("  STATUS                   - 打印系统全量运行状态与诊断信息");
    Serial.println("  PREV / PAGE:PREV         - 翻到上一页（上一台设备）");
    Serial.println("  NEXT / PAGE:NEXT         - 翻到下一页（下一台设备）");
    Serial.println("  SELECT:n                 - 直接切换到槽位 n 的设备（需在线）");
    Serial.println("  AUTOSCROLL:1/0           - 开启/关闭设备自动轮换 (支持 ON/OFF，写入 EEPROM)");
    Serial.println("  SCROLLTIME:sec           - 设置自动轮换时间间隔 (秒，默认 3，范围 1-3600，写入 EEPROM)");
    Serial.println("  MODE:1~5                 - 设置硬件模式 (1:无声, 2:蜂鸣器, 3:I2S+3色灯, 4:I2S+单线灯, 5:串口MP3)");
    Serial.println("  AUDIO:1/0                - 开启/关闭语音与声音播报 (支持 ON/OFF，写入 EEPROM)");
    Serial.println("  VOLUME:0~30 / VOL:0~30   - 设置系统播报音量 (默认 25，写入 EEPROM)");
    Serial.println("  VOICE:1/0                - 模式5防社死切换 (1/ON/PACK=随机语音包, 0/OFF/BEEP=极简提示音)");
    Serial.println("  VOICECOUNT:ok,busy,alarm - 设置各场景 MP3 语音总数 (默认 8,8,8，写入 EEPROM)");
    Serial.println("  PLAY:OK/BUSY/ALARM|编号  - 手动触发场景抽签试听或直接点播指定编号 MP3 (如 PLAY:102)");
    Serial.println("  TEST:MP3                 - 专用 CX-SP5T 硬件串口双向通信诊断");
    Serial.println("  CAM:ON/OFF/STATUS        - 按需开启/关闭摄像头或查看 Web 摄像头状态");
    Serial.println("  SHOT                     - 截屏并经串口发送 (Tools\\screenshot\\pcdash_shot.py 接收；WiFi 下也可访问 /screenshot.bmp)");
    Serial.println("  PERF                     - 输出 LVGL 渲染/推屏性能统计（两次 PERF 之间为统计窗口）");
    Serial.println("  SCREEN:CC/NET/MAIN      - 远程切换到 CC 详情页 / NETWORK 页 / 主屏");
    Serial.println("  CC:FOCUS:n               - CC 页焦点切到列表第 n 行（0=恢复自动）");
    Serial.println("  HELP                     - 打印此配置命令帮助说明");
    Serial.println("  注: 直接发送以 '{' 开头的 JSON 数据帧将通过串口直推通道解析上屏");
    Serial.println("=====================================\n");
    Serial.flush();
  }
  else {
    Serial.printf("[CMD] 未知命令: %s\n", cmd.c_str());
    Serial.flush();
  }
}

// 停止所有 Poll Task（重配置槽位前调用）
// 协作式停止：置停止标志，等各任务做完当前请求后自行退出。
// 不能直接 vTaskDelete 运行中的任务——它可能正持有 g_data_mutex 或 socket，被删后永不释放，
// 导致主循环与网页卡死（离线 PC 的任务常卡在 TCP 连接中，台数多时极易触发）。
static volatile bool s_pollStop = false;
static volatile bool s_pollAlive[MAX_PC_COUNT];

static void wifi_stopPollTasks() {
  s_pollStop = true;
  const uint32_t t0 = millis();
  for (;;) {
    bool any = false;
    for (byte i = 0; i < MAX_PC_COUNT; i++) if (s_pollAlive[i]) any = true;
    if (!any || millis() - t0 > 4000) break;   // 连接超时 1.5s + 读超时 0.8s，4s 足够
    delay(20);
  }
  for (byte i = 0; i < MAX_PC_COUNT; i++) {
    if (s_pollAlive[i] && s_pollHandles[i] != nullptr) {
      Serial.printf("[WiFi] Poll Task PC%d 未按时退出，强制删除\n", i);   // 兜底，正常不应出现
      vTaskDelete(s_pollHandles[i]);
    }
    s_pollAlive[i]   = false;
    s_pollHandles[i] = nullptr;
  }
  s_pollStop = false;
}

// ── FreeRTOS Poll Task：每台 PC 独立运行于 Core 0 ─────────────
static void poll_task(void* param) {
  byte idx = (byte)(uintptr_t)param;
  while (!s_pollStop) {
    if (wifi_isConnected() && idx < pc_ip_count && strlen(pc_ips[idx]) > 0) {
      wifi_pollPC(idx);
    }
    // 分段休眠，停止请求最多延迟 50ms 响应
    for (uint32_t t = 0; t < POLL_INTERVAL_MS && !s_pollStop; t += 50) vTaskDelay(pdMS_TO_TICKS(50));
  }
  s_pollAlive[idx] = false;
  vTaskDelete(nullptr);
}

// 为每台已配置 PC 启动独立 Poll Task（在 wifi_init 之后调用）
void wifi_startPollTasks() {
  memset(s_pollHandles, 0, sizeof(s_pollHandles));
  if (!wifiEnabled || pc_ip_count == 0) {
    Serial.println("[WiFi] Poll Task 未启动（WiFi未启用或无IP配置）");
    return;
  }
  s_pollStop = false;
  for (byte i = 0; i < pc_ip_count && i < MAX_PC_COUNT; i++) {
    s_pollAlive[i] = true;
    char name[16];
    snprintf(name, sizeof(name), "poll_pc%d", i);
    xTaskCreatePinnedToCore(
      poll_task, name, POLL_TASK_STACK,
      (void*)(uintptr_t)i,
      1, &s_pollHandles[i], 0  // Core 0，优先级 1
    );
    Serial.printf("[WiFi] Poll Task PC%d 已启动 (Core0 栈=%dB)\n", i, POLL_TASK_STACK);
  }
}
