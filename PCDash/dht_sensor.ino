// dht_sensor.ino — DHT11 室内温湿度采样（GPIO19，由 P8 飞线接入；GPIO37 开 OPI PSRAM 后不可用）
// 驱动：sensor_dhtxx（替代 DHT11 库），原因与方案见 docs/DHT11读取失败分析与驱动替换方案.md
//
// 采样策略（非阻塞状态机，不在 loop 中 delay）：
//   - 正常每 DHT11_INTERVAL_MS 读取一次
//   - 失败后间隔 DHT11_RETRY_GAP_MS（≥1s，DHT11 最小采样间隔）重试，每轮最多重试 DHT11_MAX_RETRY 次
//   - 连续 DHT11_INVALID_CYCLES 轮失败后将 roomValid 置 false，界面显示 "--"，避免长期显示旧数据

#include "sensor_dhtxx.h"
#include "config.h"
#include "data_model.h"
#include "camera_server.h"

extern AppState app;

#define DHT11_RETRY_GAP_MS    1500   // 重试间隔（DHT11 两次采样至少间隔 1s）
#define DHT11_MAX_RETRY       2      // 每轮最多重试次数
#define DHT11_INVALID_CYCLES  3      // 连续失败多少轮后标记数据无效

static DHTxxSensor   s_dht(DHT11_PIN, DHTxxSensor::DHT11);
static unsigned long s_nextMs     = 0;   // 下次读取时刻
static uint8_t       s_retry      = 0;   // 本轮已重试次数
static uint8_t       s_failCycles = 0;   // 连续失败轮数
static uint32_t      s_okCount    = 0;   // 累计成功次数
static uint32_t      s_failCount  = 0;   // 累计失败次数（含重试）

void dht_sensor_setup(void) {
    app.roomValid    = false;
    app.roomTemp     = 0;
    app.roomHumidity = 0;
    s_dht.begin();
    s_nextMs = millis() + 2000;          // 上电后等待传感器稳定（DHT11 上电需约 1s）
    Serial.printf("[DHT11] 初始化，引脚 GPIO%d（驱动 sensor_dhtxx）\n", DHT11_PIN);
}

void dht_sensor_poll(void) {
    // 摄像头运行时临时避让，避免 8ms 临界区关中断干扰摄像头 DMA
    if (camera_server_is_cam_active()) return;

    const unsigned long now = millis();
    if ((long)(now - s_nextMs) < 0) return;

    float t = NAN, h = NAN;
    const DHTxxSensor::Error err = s_dht.read(t, h);   // 阻塞约 25ms（含 20ms 起始信号），关中断最长约 8ms

    if (err == DHTxxSensor::OK) {
        s_okCount++;
        app.roomTemp     = (int)lroundf(t) - 2;   // DHT11 偏高修正（沿用原逻辑）
        app.roomHumidity = (int)lroundf(h);
        app.roomValid    = true;
        s_retry      = 0;
        s_failCycles = 0;
        s_nextMs     = now + DHT11_INTERVAL_MS;
        return;
    }

    s_failCount++;
    if (s_retry < DHT11_MAX_RETRY) {     // 本轮内重试：等待 ≥1s 后再读，不阻塞 loop
        s_retry++;
        s_nextMs = now + DHT11_RETRY_GAP_MS;
        return;
    }

    // 本轮全部失败
    s_retry = 0;
    if (s_failCycles < 255) s_failCycles++;
    if (s_failCycles >= DHT11_INVALID_CYCLES) app.roomValid = false;
    Serial.printf("[DHT11] 读取失败 %s（连续失败 %u 轮，累计 成功 %lu / 失败 %lu）\n",
                  DHTxxSensor::errorText(err), s_failCycles,
                  (unsigned long)s_okCount, (unsigned long)s_failCount);
    s_nextMs = now + DHT11_INTERVAL_MS;
}
