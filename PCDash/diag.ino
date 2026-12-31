// diag.ino — 安全守护（WDT + 死因记录 + 堆监控）

#include <esp_task_wdt.h>
#include <esp_system.h>

// LVGL 堆监控（编译失败则改为 0）
#define DIAG_USE_LV_MEM_MONITOR  1

// ── RTC 内存（重启不清零）──
RTC_NOINIT_ATTR uint32_t _rtc_death_count;

static unsigned long _diag_start     = 0;
static unsigned long _diag_last_heap = 0;

// ── 初始化：死因检查 + WDT 启用 ──
void diag_setup() {
    _diag_start = millis();

    // 检查上次重启原因
    esp_reset_reason_t reason = esp_reset_reason();
    if (reason == ESP_RST_TASK_WDT || reason == ESP_RST_PANIC ||
        reason == ESP_RST_INT_WDT  || reason == ESP_RST_WDT) {
        _rtc_death_count++;
        Serial.printf("\n[DIAG] 上次异常重启! 原因=%d 累计=%u次\n",
                      (int)reason, _rtc_death_count);
    } else if (reason == ESP_RST_POWERON) {
        _rtc_death_count = 0;
    }

    // 启用 Task WDT: 10 秒超时，触发 panic 输出调用栈
#if defined(ESP_IDF_VERSION_MAJOR) && ESP_IDF_VERSION_MAJOR >= 5
    esp_task_wdt_config_t wdt_cfg = {
        .timeout_ms     = 10000,
        .idle_core_mask = 0,
        .trigger_panic  = true
    };
    if (esp_task_wdt_reconfigure(&wdt_cfg) != ESP_OK) {
        esp_task_wdt_init(&wdt_cfg);
    }
#else
    esp_task_wdt_init(10, true);
#endif
    esp_task_wdt_add(NULL);
    Serial.println("[DIAG] WDT 已启用 (10s)");
}

// ── 堆状态（每 5 分钟）──
void diag_heap_tick() {
    unsigned long now = millis();
    if (now - _diag_last_heap < 300000) return;
    _diag_last_heap = now;

    unsigned long sec = (now - _diag_start) / 1000;

#if DIAG_USE_LV_MEM_MONITOR
    lv_mem_monitor_t mon;
    lv_mem_monitor(&mon);
    Serial.printf("[DIAG] T=%lus ESP:free=%u,max=%u LVGL:free=%u/%u,frag=%u%%\n",
                  sec, ESP.getFreeHeap(), ESP.getMaxAllocHeap(),
                  mon.free_size, mon.total_size, (unsigned)mon.frag_pct);
#else
    Serial.printf("[DIAG] T=%lus ESP:free=%u,max=%u\n",
                  sec, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
#endif

    // WiFi + 数据通道状态
    Serial.printf("[DIAG] WiFi=%s RSSI=%d State=%d PC:%d/%d",
                  wifi_isConnected() ? "OK" : "断开",
                  wifi_isConnected() ? WiFi.RSSI() : 0,
                  (int)app.sysState,
                  app.currentPC, app.pcCount);
    for (int i = 0; i < app.pcCount; i++) {
        unsigned long age = now - pcData[i].lastUpdate;
        Serial.printf(" [%d:%s:%s:%lus]", i, pcData[i].id,
                      pcData[i].connected ? "ON" : "OFF", age / 1000);
    }
    Serial.println();
}

// ── 性能统计（PERF 命令）：统计两次 PERF 之间的 LVGL 处理与推屏开销 ──
static uint32_t _perf_win_start = 0;    // 统计窗口起点（ms）
static uint32_t _perf_lv_us     = 0;    // lv_timer_handler 累计耗时
static uint32_t _perf_lv_max_us = 0;    // lv_timer_handler 单次最大耗时
static uint32_t _perf_loops     = 0;    // loop 次数
static uint32_t _perf_loop_max  = 0;    // 单次 loop 最大耗时（us）
static uint32_t _perf_loop_t0   = 0;

void diag_perf_add_lvgl(uint32_t us) {
    _perf_lv_us += us;
    if (us > _perf_lv_max_us) _perf_lv_max_us = us;
}

void diag_perf_loop_end() {
    const uint32_t now = micros();
    if (_perf_loop_t0 != 0) {
        const uint32_t dt = now - _perf_loop_t0;
        if (dt > _perf_loop_max) _perf_loop_max = dt;
    }
    _perf_loop_t0 = now;
    _perf_loops++;
}

// 输出并清零统计（每秒折算值便于对比不同窗口长度）
void diag_perf_report() {
    const uint32_t now = millis();
    const uint32_t win = (_perf_win_start == 0) ? 0 : now - _perf_win_start;
    lv_port_disp_stats_t ds;
    lv_port_disp_take_stats(&ds);
    if (win < 500) {
        Serial.println("[PERF] 统计窗口已开始，请隔几秒后再次发送 PERF");
    } else {
        const float sec = win / 1000.0f;
        Serial.printf("[PERF] 窗口 %.1fs | 显示模式: %s\n", sec, lv_port_disp_mode_name());
        Serial.printf("[PERF] LVGL 处理: %.1f ms/s (单次最大 %.1f ms) | loop: %.0f 次/s (单次最大 %.1f ms)\n",
                      _perf_lv_us / 1000.0f / sec, _perf_lv_max_us / 1000.0f,
                      _perf_loops / sec, _perf_loop_max / 1000.0f);
        Serial.printf("[PERF] 推屏: %.1f 次/s, %.1f KB/s, flush 耗时 %.1f ms/s\n",
                      ds.flush_cnt / sec, ds.flush_px * 2 / 1024.0f / sec, ds.flush_us / 1000.0f / sec);
        extern uint32_t g_indev_read_us, g_indev_read_cnt;
        Serial.printf("[PERF] 刷新: %.1f 次/s, %.1f ms/s (单次最大 %.1f ms) | 触摸读取: %.1f 次/s, %.1f ms/s\n",
                      ds.refr_cnt / sec, ds.refr_us / 1000.0f / sec, ds.refr_max_us / 1000.0f,
                      g_indev_read_cnt / sec, g_indev_read_us / 1000.0f / sec);
    }
    {
        extern uint32_t g_indev_read_us, g_indev_read_cnt;
        g_indev_read_us = g_indev_read_cnt = 0;
    }
    _perf_win_start = now;
    _perf_lv_us = _perf_lv_max_us = 0;
    _perf_loops = _perf_loop_max = 0;
}

// ── 喂狗 ──
void diag_wdt_reset() {
    esp_task_wdt_reset();
}
