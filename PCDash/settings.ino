// settings.ino — 配置持久化（EEPROM；PC 列表在 NVS）
#include <Preferences.h>

// EEPROM 存储布局
#define EEPROM_MAGIC_ADDR    0     // 有效标记 (0xAB)
#define EEPROM_BL_ADDR       1     // 背光亮度
#define EEPROM_THEME_ADDR    2     // 主题 (0=暗, 1=亮)
#define EEPROM_AUTOSCRL_ADDR 3     // 自动轮播 (0/1)
#define EEPROM_SCRLTIME_ADDR 4     // 自动轮播时间 (uint16_t，秒，地址 4-5)
#define EEPROM_HWMODE_ADDR   6     // 硬件模式 (1~5: 1=无声, 2=蜂鸣器, 3=I2S+3色, 4=I2S+单线, 5=MP3)
#define EEPROM_AUDIOEN_ADDR    7     // 全局发声开关 (0=关/静音, 1=开)
#define EEPROM_VOLUME_ADDR     8     // 提示音音量 (0~30，默认 25)
#define EEPROM_VOICEPACK_ADDR  9     // 串口MP3语音包开关 (0=防社死极简, 1/0xFF=趣味语音包)
#define EEPROM_SSID_ADDR       10    // WiFi SSID (32 bytes)
#define EEPROM_PASS_ADDR       42    // WiFi 密码 (32 bytes)
#define EEPROM_PC1_IP_ADDR     80    // PC1 IP (16 bytes)
#define EEPROM_PC2_IP_ADDR     96    // PC2 IP
#define EEPROM_PC3_IP_ADDR     112   // PC3 IP
#define EEPROM_PCCOUNT_ADDR    128   // PC 数量
#define EEPROM_PORTS_ADDR      129   // 每槽位 HTTP 端口 (旧版 3 槽 × 2 bytes，现仅用于迁移)
#define EEPROM_VOICE_CNT_OK    150   // MP3 成功语音池数量 (1~99)
#define EEPROM_VOICE_CNT_BUSY  151   // MP3 工作语音池数量 (1~99)
#define EEPROM_VOICE_CNT_ALARM 152   // MP3 告警语音池数量 (1~99)

#define EEPROM_MAGIC_VALUE   0xAB

// WiFi 凭据（从 EEPROM 加载）
char wifi_ssid[33] = "";
char wifi_pass[33] = "";

// PC IP 列表（WiFi 模式下轮询用）；持久化在 NVS "pcs"/"list"，格式 "ip:port,ip:port"
// （空槽写成 ":port" 以保留槽位顺序；上限 MAX_PC_COUNT 变化时无需改存储格式）
char pc_ips[MAX_PC_COUNT][16] = {};
byte pc_ip_count = 0;
uint16_t pc_ports[MAX_PC_COUNT] = {};

#define EEPROM_LEGACY_PC_SLOTS 3   // 旧版 EEPROM 只有 3 个 PC 槽位（地址 80~134），仅用于首次迁移

// 把当前 PC 列表写入 NVS
static void pcs_persist() {
  String s;
  for (byte i = 0; i < pc_ip_count; i++) {
    if (i) s += ",";
    s += pc_ips[i]; s += ":"; s += pc_ports[i];
  }
  Preferences p;
  p.begin("pcs", false);
  p.putString("list", s);
  p.end();
}

// 读取旧版 EEPROM 中的 3 个槽位（迁移用）
static void pcs_loadLegacyEeprom() {
  for (int p = 0; p < EEPROM_LEGACY_PC_SLOTS; p++) {
    int base = EEPROM_PC1_IP_ADDR + p * 16;
    for (int i = 0; i < 15; i++) pc_ips[p][i] = EEPROM.read(base + i);
    pc_ips[p][15] = '\0';
    // IP 必须以数字开头（如 192.x / 10.x），否则是垃圾数据
    if (pc_ips[p][0] < '0' || pc_ips[p][0] > '9') memset(pc_ips[p], 0, 16);
    int addr = EEPROM_PORTS_ADDR + p * 2;
    uint16_t port = EEPROM.read(addr) | (EEPROM.read(addr + 1) << 8);
    pc_ports[p] = (port == 0 || port == 0xFFFF) ? DEFAULT_HTTP_PORT : port;
    if (pc_ips[p][0]) pc_ip_count = p + 1;   // 有效槽位数 = 最后一个非空槽下标+1
  }
}

// 加载 PC 列表：优先 NVS；NVS 没有时从旧版 EEPROM 迁移（eepromValid=EEPROM 有有效标记）
static void pcs_load(bool eepromValid) {
  for (int p = 0; p < MAX_PC_COUNT; p++) { memset(pc_ips[p], 0, 16); pc_ports[p] = DEFAULT_HTTP_PORT; }
  pc_ip_count = 0;
  Preferences pr;
  pr.begin("pcs", false);
  const bool has = pr.isKey("list");
  String s = has ? pr.getString("list", "") : String();
  pr.end();
  if (has) {
    int start = 0, p = 0;
    while (start <= (int)s.length() && p < MAX_PC_COUNT && s.length() > 0) {
      int c = s.indexOf(',', start);
      if (c < 0) c = s.length();
      String item = s.substring(start, c);
      start = c + 1;
      int colon = item.indexOf(':');
      String ip = colon >= 0 ? item.substring(0, colon) : item;
      long port = colon >= 0 ? item.substring(colon + 1).toInt() : DEFAULT_HTTP_PORT;
      if (ip.length() > 0 && ip.length() < 16 && isDigit(ip[0])) {
        strlcpy(pc_ips[p], ip.c_str(), 16);
        pc_ip_count = p + 1;
      }
      pc_ports[p] = (port > 0 && port <= 65535) ? (uint16_t)port : DEFAULT_HTTP_PORT;
      p++;
    }
  } else if (eepromValid) {
    pcs_loadLegacyEeprom();
    pcs_persist();
    Serial.printf("[Settings] 已将 EEPROM 中的 PC 列表迁移到 NVS (%d 台)\n", pc_ip_count);
  }
}

void settings_load() {
  // 检查 EEPROM 有效标记
  if (EEPROM.read(EEPROM_MAGIC_ADDR) != EEPROM_MAGIC_VALUE) {
    Serial.println("[Settings] EEPROM 无有效数据，使用默认配置");
    app.darkTheme = true;
    app.autoScroll = false;
    app.autoScrollSec = 3;
    app.hardwareMode = HW_MODE_LEGACY;
    app.audioEnabled = true;
    app.audioVolume = 25;
    app.mp3VoicePack = true;
    app.voiceCntSuccess = MP3_VOICE_DEF_SUCCESS;
    app.voiceCntBusy    = MP3_VOICE_DEF_BUSY;
    app.voiceCntAlarm   = MP3_VOICE_DEF_ALARM;
    pcs_load(false);
    return;
  }

  app.darkTheme   = (EEPROM.read(EEPROM_THEME_ADDR) == 0);
  app.autoScroll  = (EEPROM.read(EEPROM_AUTOSCRL_ADDR) == 1);
  uint16_t scrlSec = EEPROM.read(EEPROM_SCRLTIME_ADDR) | (EEPROM.read(EEPROM_SCRLTIME_ADDR + 1) << 8);
  app.autoScrollSec = (scrlSec == 0 || scrlSec == 0xFFFF) ? 3 : scrlSec;

  uint8_t hwMode = EEPROM.read(EEPROM_HWMODE_ADDR);
  if (hwMode < 1 || hwMode > 5) hwMode = HW_MODE_LEGACY;
  app.hardwareMode = hwMode;

  uint8_t audioEn = EEPROM.read(EEPROM_AUDIOEN_ADDR);
  // 0xFF (未初始化) 或 1 均默认为开，仅显式写入 0 为静音
  app.audioEnabled = (audioEn != 0);

  uint8_t vol = EEPROM.read(EEPROM_VOLUME_ADDR);
  app.audioVolume = (vol > 30) ? 25 : vol;

  uint8_t voicePack = EEPROM.read(EEPROM_VOICEPACK_ADDR);
  // 0xFF (旧版升级未初始化) 或 1 均默认开启趣味语音包，仅显式写入 0 为防社死极简音
  app.mp3VoicePack = (voicePack != 0);

  uint8_t cOk = EEPROM.read(EEPROM_VOICE_CNT_OK);
  uint8_t cBusy = EEPROM.read(EEPROM_VOICE_CNT_BUSY);
  uint8_t cAlarm = EEPROM.read(EEPROM_VOICE_CNT_ALARM);
  app.voiceCntSuccess = (cOk >= 1 && cOk <= MP3_VOICE_MAX_COUNT) ? cOk : MP3_VOICE_DEF_SUCCESS;
  app.voiceCntBusy    = (cBusy >= 1 && cBusy <= MP3_VOICE_MAX_COUNT) ? cBusy : MP3_VOICE_DEF_BUSY;
  app.voiceCntAlarm   = (cAlarm >= 1 && cAlarm <= MP3_VOICE_MAX_COUNT) ? cAlarm : MP3_VOICE_DEF_ALARM;

  // 读取 WiFi 凭据
  for (int i = 0; i < 32; i++) {
    wifi_ssid[i] = EEPROM.read(EEPROM_SSID_ADDR + i);
    wifi_pass[i] = EEPROM.read(EEPROM_PASS_ADDR + i);
  }
  wifi_ssid[32] = '\0';
  wifi_pass[32] = '\0';

  // 读取 PC 列表（NVS，首次从 EEPROM 迁移）
  pcs_load(true);


  Serial.printf("[Settings] 已加载: 主题=%s 轮播=%s (间隔%u秒) 模式=%d 发声=%s 音量=%d 语音包=%s (%u/%u/%u)\n",
                app.darkTheme ? "暗" : "亮",
                app.autoScroll ? "开" : "关",
                app.autoScrollSec,
                app.hardwareMode,
                app.audioEnabled ? "开" : "静音",
                app.audioVolume,
                app.mp3VoicePack ? "趣味随机" : "防社死极简",
                app.voiceCntSuccess, app.voiceCntBusy, app.voiceCntAlarm);
  Serial.printf("[Settings] WiFi SSID: [%s]\n", wifi_ssid);
  Serial.printf("[Settings] WiFi PASS: [%s]\n", strlen(wifi_pass) > 0 ? "****" : "");
  Serial.printf("[Settings] PC IP 数量: %d\n", pc_ip_count);
  for (int i = 0; i < MAX_PC_COUNT; i++) {
    Serial.printf("[Settings] PC%d: IP=[%s] 端口=%d%s\n",
                  i, pc_ips[i], pc_ports[i],
                  (i < pc_ip_count) ? "" : " (未配置)");
  }
}

void settings_save() {
  EEPROM.write(EEPROM_MAGIC_ADDR, EEPROM_MAGIC_VALUE);
  EEPROM.write(EEPROM_THEME_ADDR, app.darkTheme ? 0 : 1);
  EEPROM.write(EEPROM_AUTOSCRL_ADDR, app.autoScroll ? 1 : 0);
  EEPROM.write(EEPROM_SCRLTIME_ADDR,     app.autoScrollSec & 0xFF);
  EEPROM.write(EEPROM_SCRLTIME_ADDR + 1, (app.autoScrollSec >> 8) & 0xFF);
  EEPROM.write(EEPROM_HWMODE_ADDR,       app.hardwareMode);
  EEPROM.write(EEPROM_AUDIOEN_ADDR,      app.audioEnabled ? 1 : 0);
  EEPROM.write(EEPROM_VOLUME_ADDR,       app.audioVolume);
  EEPROM.write(EEPROM_VOICEPACK_ADDR,    app.mp3VoicePack ? 1 : 0);
  EEPROM.write(EEPROM_VOICE_CNT_OK,      app.voiceCntSuccess);
  EEPROM.write(EEPROM_VOICE_CNT_BUSY,    app.voiceCntBusy);
  EEPROM.write(EEPROM_VOICE_CNT_ALARM,   app.voiceCntAlarm);
  EEPROM.commit();
  yield();
  Serial.println("[Settings] 配置已保存");
}

void settings_saveHardwareMode(uint8_t mode) {
  if (mode < 1 || mode > 5) return;
  app.hardwareMode = mode;
  EEPROM.write(EEPROM_MAGIC_ADDR,  EEPROM_MAGIC_VALUE);
  EEPROM.write(EEPROM_HWMODE_ADDR, mode);
  EEPROM.commit();
  yield();
  Serial.printf("[Settings] 硬件模式已保存: %d\n", mode);
}

void settings_saveAudioEnabled(bool en) {
  app.audioEnabled = en;
  EEPROM.write(EEPROM_MAGIC_ADDR,   EEPROM_MAGIC_VALUE);
  EEPROM.write(EEPROM_AUDIOEN_ADDR, en ? 1 : 0);
  EEPROM.commit();
  yield();
  Serial.printf("[Settings] 全局发声开关已保存: %s\n", en ? "开" : "静音");
}

void settings_saveAudioVolume(uint8_t vol) {
  if (vol > 30) vol = 30;
  app.audioVolume = vol;
  EEPROM.write(EEPROM_MAGIC_ADDR,   EEPROM_MAGIC_VALUE);
  EEPROM.write(EEPROM_VOLUME_ADDR,  vol);
  EEPROM.commit();
  yield();
  Serial.printf("[Settings] 音量已保存: %d/30\n", vol);
}

void settings_saveVoicePack(bool enable) {
  app.mp3VoicePack = enable;
  EEPROM.write(EEPROM_MAGIC_ADDR,     EEPROM_MAGIC_VALUE);
  EEPROM.write(EEPROM_VOICEPACK_ADDR, enable ? 1 : 0);
  EEPROM.commit();
  yield();
  Serial.printf("[Settings] MP3 语音包模式已保存: %s\n", enable ? "趣味随机语音包" : "防社死极简提示音");
}

void settings_saveVoiceCounts(uint8_t okCnt, uint8_t busyCnt, uint8_t alarmCnt) {
  app.voiceCntSuccess = constrain(okCnt, 1, MP3_VOICE_MAX_COUNT);
  app.voiceCntBusy    = constrain(busyCnt, 1, MP3_VOICE_MAX_COUNT);
  app.voiceCntAlarm   = constrain(alarmCnt, 1, MP3_VOICE_MAX_COUNT);
  EEPROM.write(EEPROM_MAGIC_ADDR,      EEPROM_MAGIC_VALUE);
  EEPROM.write(EEPROM_VOICE_CNT_OK,    app.voiceCntSuccess);
  EEPROM.write(EEPROM_VOICE_CNT_BUSY,  app.voiceCntBusy);
  EEPROM.write(EEPROM_VOICE_CNT_ALARM, app.voiceCntAlarm);
  EEPROM.commit();
  yield();
  Serial.printf("[Settings] MP3 语音条数已保存: 成功=%u, 工作=%u, 告警=%u\n",
                app.voiceCntSuccess, app.voiceCntBusy, app.voiceCntAlarm);
}

void settings_saveWiFi(const char* ssid, const char* pass) {
  for (int i = 0; i < 32; i++) {
    EEPROM.write(EEPROM_SSID_ADDR + i, (i < strlen(ssid)) ? ssid[i] : 0);
    EEPROM.write(EEPROM_PASS_ADDR + i, (i < strlen(pass)) ? pass[i] : 0);
  }
  // 首次写入时初始化所有字段，防止未初始化区域残留垃圾值
  if (EEPROM.read(EEPROM_MAGIC_ADDR) != EEPROM_MAGIC_VALUE) {
    // 旧版 PC 区固定 3 个槽位（地址 80~134），不能按 MAX_PC_COUNT 写，否则会覆盖 150 起的其它字段
    EEPROM.write(EEPROM_PCCOUNT_ADDR, 0);
    for (int p = 0; p < EEPROM_LEGACY_PC_SLOTS; p++) {
      int base = EEPROM_PC1_IP_ADDR + p * 16;
      for (int i = 0; i < 16; i++) EEPROM.write(base + i, 0);
    }
    for (int p = 0; p < EEPROM_LEGACY_PC_SLOTS; p++) {
      int addr = EEPROM_PORTS_ADDR + p * 2;
      EEPROM.write(addr,     DEFAULT_HTTP_PORT & 0xFF);
      EEPROM.write(addr + 1, (DEFAULT_HTTP_PORT >> 8) & 0xFF);
    }
  }
  EEPROM.write(EEPROM_MAGIC_ADDR, EEPROM_MAGIC_VALUE);
  EEPROM.commit();
  yield();

  strlcpy(wifi_ssid, ssid, sizeof(wifi_ssid));
  strlcpy(wifi_pass, pass, sizeof(wifi_pass));
  Serial.printf("[Settings] WiFi 已保存: %s\n", ssid);
  Serial.flush();
}

void settings_savePC_IP(byte index, const char* ip) {
  if (index >= MAX_PC_COUNT) return;
  strlcpy(pc_ips[index], ip, 16);
  // 写 IP 时同步将端口重置为当前默认值，清除 DELPC 移位可能遗留的旧端口
  pc_ports[index] = DEFAULT_HTTP_PORT;
  if (index >= pc_ip_count) pc_ip_count = index + 1;
  pcs_persist();
}

void settings_savePort(byte index, uint16_t port) {
  if (index >= MAX_PC_COUNT) return;
  pc_ports[index] = port;
  pcs_persist();
}

// 整体替换 PC 槽位列表（网页设置用，n=0 表示清空）
void settings_savePCList(const char ips[][16], const uint16_t* ports, byte n) {
  if (n > MAX_PC_COUNT) n = MAX_PC_COUNT;
  for (byte p = 0; p < MAX_PC_COUNT; p++) {
    if (p < n) {
      strlcpy(pc_ips[p], ips[p], 16);
      pc_ports[p] = ports[p] ? ports[p] : DEFAULT_HTTP_PORT;
    } else {
      memset(pc_ips[p], 0, 16);
      pc_ports[p] = DEFAULT_HTTP_PORT;
    }
  }
  pc_ip_count = n;
  pcs_persist();
  Serial.printf("[Settings] PC 列表已保存: %d 台\n", pc_ip_count);
}

// 删除指定槽位，后续槽位前移，同步更新 IP / PORT / NVS
void settings_deletePC(byte index) {
  if (index >= pc_ip_count) return;

  // 内存前移
  for (byte i = index; i < MAX_PC_COUNT - 1; i++) {
    strlcpy(pc_ips[i], pc_ips[i + 1], 16);
    pc_ports[i] = pc_ports[i + 1];
  }
  // 清空末位槽
  memset(pc_ips[MAX_PC_COUNT - 1], 0, 16);
  pc_ports[MAX_PC_COUNT - 1] = DEFAULT_HTTP_PORT;
  if (pc_ip_count > 0) pc_ip_count--;

  pcs_persist();
  Serial.printf("[Settings] 已删除槽位 %d，剩余 %d 台\n", index, pc_ip_count);
}
