# DHT11 读取失败分析与驱动替换方案

## 变更记录

| 日期 | 版本 | 内容 | 编写模型 |
|---|---|---|---|
| 2026-12-21 | v1.0 | 初版：err=253 原因分析；sensor_dhtxx 驱动替换方案与执行步骤 | Claude Opus 5.5 |

> 本文档供执行人（Gemini）按步骤实施。待复制的文件已放在 `docs/tmp/`，**无需重新编写驱动**。

---

## 1. 现象

PCDash 运行中 DHT11 持续读取失败，界面室温/湿度不再更新：

```
[DHT11] 读取失败 err=253（已重试3次）
[DHT11] 读取失败 err=253（已重试3次）
[DHT11] 读取失败 err=253（已重试3次）
[DIAG] T=523963s ESP:free=86600,max=45044 LVGL:free=43208/62268,frag=1%
```

- `err=253` 为 `DHT11` 库（Dhruba Saha 版）的 `ERROR_TIMEOUT`。
- 内存正常（free 86KB，LVGL 碎片 1%），与内存无关。
- 历史验证（见 `temp.md` 第 1141~1177 行）：**同一个库在 demo 中单独运行，GPIO2 和 GPIO37 都能正常读取** → 传感器、接线、GPIO37 均正常。

**结论：问题出在软件（驱动库 + 调用方式），不是硬件。**

---

## 2. 原因分析

```mermaid
graph TD
    A[DHT11 读取失败 err=253] --> B[原因1: 重试间隔 100ms]
    A --> C[原因2: 库无中断保护, 固定延时踩点]
    A --> D[问题3: 失败时不置 roomValid=false]
    B --> B1[DHT11 两次采样需 ≥1s<br/>100ms 内重试传感器不应答]
    B1 --> B2[首次失败后 3 次重试必然全部失败]
    C --> C1[完整应用中 WiFi/LVGL 刷屏 DMA/I2S/系统 tick<br/>在 4ms 数据帧期间打断几十 µs]
    C1 --> C2[应答阶段错位 → 253 超时<br/>数据阶段错位 → 254 校验错]
    D --> D1[界面长期显示最后一次成功的旧值]
```

### 2.1 原因 1：重试间隔过短（代码可见，确定）

`dht_sensor.ino` 原代码：

```cpp
for (int retry = 0; retry < 3; retry++) {
    err = s_dht.readTemperatureHumidity(temp, hum);
    if (err == 0) break;
    delay(100);  // ← 问题：DHT11 两次采样至少间隔 1s
}
```

DHT11 规格要求两次采样间隔 ≥1s。100ms 后重试时传感器尚未就绪、不应答，库返回 253。因此**只要首次失败，后续两次重试几乎必然失败**，日志表现为每次都“已重试3次”仍是 253。同时 `delay(100)` × 2 阻塞了 `loop()`（LVGL 刷新）。

### 2.2 原因 2：DHT11 库缺乏时序保护（主因）

DHT11 以脉冲宽度区分 0/1（高电平约 27µs 为 0，约 70µs 为 1），整帧 40 位约 4ms。该库的实现方式：

- 用 `digitalRead` + 固定 `delayMicroseconds` **踩点采样**，而非测量边沿间隔；
- 读取期间**不屏蔽中断，也不禁止任务调度**。

单独运行 demo 时系统空闲，所以能读成功；在 PCDash 中，WiFi（Core0 的 Poll Task）、LVGL 刷屏的 SPI DMA 中断、I2S 音频、FreeRTOS tick 等，只要在 4ms 内打断几十微秒，踩点就会错位：

| 错位发生阶段 | 库返回 |
|---|---|
| 起始应答检测（固定延时 80µs 后检查电平） | 253 ERROR_TIMEOUT |
| 40 位数据 | 254 ERROR_CHECKSUM |

日志全部为 253，说明多数在应答阶段就失步。

### 2.3 问题 3：失败时未标记数据无效（显示问题）

失败分支不修改 `app.roomValid`，`app_binddata.cpp` 会持续显示**最后一次成功的旧数据**，用户无法察觉传感器已失效。

### 2.4 与另一种常见库问题的对比（供参考）

| 库 | 中断处理 | 问题 |
|---|---|---|
| DHT11（Dhruba Saha，PCDash 当前使用） | 完全不关中断 | 繁忙系统中时序被打乱，频繁 253/254 |
| DHT sensor library（Adafruit） | 读取全程关中断，单脉冲超时按循环次数计算（80MHz 下约 100ms） | 传输中途出错时连续关中断数秒，触发中断看门狗崩溃（DHTMonitor 项目 v0.4.1 实测 coredump 确认） |
| **sensor_dhtxx（本方案）** | 仅应答 + 40 位数据在临界区内，单电平超时 100µs | 关中断最长约 8ms，有上限；测边沿间隔判 0/1，抗抖动 |

---

## 3. 解决方案

用 **sensor_dhtxx** 驱动（DHTMonitor 项目中实测：DHT22 连续 12 小时 17254 次读取 0 失败）替换 DHT11 库，并把采样改为**非阻塞状态机**。

### 3.1 驱动工作原理

```mermaid
sequenceDiagram
    participant M as ESP32-S3
    participant S as DHT11
    Note over M: 临界区外
    M->>S: 拉低 20ms（起始信号，被中断打断只会变长，无影响）
    Note over M: 进入临界区（最长约 8ms）
    M->>S: 释放总线
    S-->>M: 应答：低 80µs + 高 80µs（每个电平超时 100µs）
    loop 40 位
        S-->>M: 低 50µs + 高 27µs(0) / 70µs(1)
        Note over M: 记录低、高电平宽度（esp_timer 计时）
    end
    Note over M: 退出临界区
    Note over M: 高电平宽度 > 前一低电平宽度 → 1<br/>校验和 → 量程检查
```

- 引脚配置为**开漏 + 内部上拉**（模块自带上拉时两者并联无影响）。
- 0/1 判定用“高电平宽度 vs 前一个低电平宽度”相对比较，对计时偏差不敏感。
- 任何异常（无应答、中途超时、校验错误、超量程）都在有限时间内返回错误码，不会长时间关中断。

### 3.2 采样状态机（新 dht_sensor.ino）

```mermaid
stateDiagram-v2
    [*] --> 等待: setup 后延时 2s
    等待 --> 读取: 到达 s_nextMs
    读取 --> 等待: 成功 → 更新 app.room*, roomValid=true，下次 +10s
    读取 --> 重试等待: 失败且本轮重试 < 2 次 → 下次 +1.5s
    重试等待 --> 读取
    读取 --> 等待: 本轮失败 → 连续失败轮数+1，≥3 轮置 roomValid=false，下次 +10s
```

- 不再在 `loop()` 中 `delay`；单次读取阻塞约 25ms（含 20ms 起始信号），其中关中断最长约 8ms。
- 保留原有 `temp - 2` 偏高修正（float 先四舍五入再减 2）。
- 日志输出错误类型和累计成功/失败次数，便于统计成功率。

---

## 4. 执行步骤（Gemini 按此实施）

### 4.1 文件清单（`docs/tmp/`）

| 文件 | 操作 | 说明 |
|---|---|---|
| `sensor_dhtxx.h` | **新增**，复制到 `PCDash/` 根目录（与 `PCDash.ino` 同级） | 驱动头文件，原样复制，不要修改 |
| `sensor_dhtxx.cpp` | **新增**，复制到 `PCDash/` 根目录 | 驱动实现，原样复制，不要修改 |
| `dht_sensor.ino` | **替换** `PCDash/dht_sensor.ino` | 新的采样逻辑，接口不变（`dht_sensor_setup()` / `dht_sensor_poll()`） |

### 4.2 步骤

1. 备份原 `PCDash/dht_sensor.ino`（如另存为 `docs/tmp/dht_sensor.ino.bak`，**不要放在 PCDash 根目录**，否则 Arduino 会一起编译）。
2. 将 `docs/tmp/sensor_dhtxx.h`、`docs/tmp/sensor_dhtxx.cpp` 复制到 `PCDash/` 根目录。
3. 用 `docs/tmp/dht_sensor.ino` 覆盖 `PCDash/dht_sensor.ino`。
4. 全工程搜索 `#include <DHT11.h>` / `DHT11 ` 类型的引用，确认只有原 `dht_sensor.ino` 使用（已核对：`PCDash.ino` 只调用 `dht_sensor_setup()`、`dht_sensor_poll()`，`app_binddata.cpp`、`wifi_client.ino` 只读取 `app.roomTemp / roomHumidity / roomValid`，均无需修改）。
5. **无需修改** `config.h`（继续使用 `DHT11_PIN 37`、`DHT11_INTERVAL_MS 10000`）、`data_model.h`、`PCDash.ino`。
6. 编译。不再依赖 `DHT11` 库，可在 Arduino 库管理器中保留或卸载（不影响）。
7. 烧录并按第 5 节验收。

### 4.3 注意事项

- **不要修改 `sensor_dhtxx.cpp` 中的时序常量**（`T_LEVEL_TIMEOUT_US 100` 等）。
- 驱动使用 ESP-IDF 接口（`driver/gpio.h`、`esp_timer.h`、`esp_rom_sys.h`），arduino-esp32 3.x 环境可直接编译。
- `DHTxxSensor::read()` 内部有 `delay(20)`，只能在任务上下文中调用（`loop()` 中调用没有问题），不能在中断或定时器回调中调用。
- **GPIO37 与 PSRAM 的关系**：当前工程运行时 `PSRAM=0`（见 `temp.md` 第 1076~1081 行）。若以后在开发板菜单中开启 **OPI PSRAM**（N8R8/N16R8 模组），GPIO35/36/37 会被 Octal PSRAM 占用，**届时 DHT11（GPIO37）以及 I2S（GPIO35/36）都必须换引脚**。开启 QSPI PSRAM 不受影响。

---

## 5. 验收标准

| 项 | 标准 |
|---|---|
| 编译 | 无错误、无新增警告 |
| 启动日志 | 出现 `[DHT11] 初始化，引脚 GPIO37（驱动 sensor_dhtxx）` |
| 读取成功率 | 运行 1 小时，失败日志出现次数 ≤ 1 次（每次失败日志会打印累计 成功/失败 次数） |
| 显示 | 室温、湿度正常刷新；拔掉 P8 跳帽后约 30~40s 内界面变为 `--`，插回后 10s 左右恢复 |
| 流畅度 | LVGL 刷新无明显卡顿（单次读取只占用 loop 约 25ms，每 10s 一次） |
| 稳定性 | 长时间运行无 Interrupt WDT / Task WDT 重启 |

若仍偶发失败，可在失败日志中看到具体错误类型：

| 错误 | 含义 | 排查方向 |
|---|---|---|
| `NO RESPONSE` | 传感器不应答 | 跳帽 / 接线 / 供电 |
| `TIMEOUT` | 数据传输中途超时 | 线过长、上拉不足、干扰 |
| `CHECKSUM ERROR` | 数据位误判 | 干扰；可反馈给原作者分析 |
| `OUT OF RANGE` | 数值超出 DHT11 量程 | 传感器损坏或型号不符 |

---

## 6. 回滚

恢复备份的 `dht_sensor.ino`，删除 `PCDash/` 根目录下的 `sensor_dhtxx.h`、`sensor_dhtxx.cpp`，重新编译即可。

---

## 附：驱动来源

- 来源：DHTProject（`D:\esp\DHTProject\firmware\DHTMonitor\sensor_dhtxx.*`），v0.4.3 起使用。
- 实测：DHT22 连续 12 小时、17254 次读取 0 失败，单次读取 5ms（DHT22 起始信号 1.1ms；DHT11 起始信号 20ms，单次约 25ms）。DHT11 模式在该项目中未做实测，但协议与 DHT22 仅数据格式不同，驱动已分别处理。
