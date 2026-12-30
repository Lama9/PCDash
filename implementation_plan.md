# 实施计划：按需启停 Web 摄像头功能支持（方案 A - 零改线）

> **变更记录**  
> 日期：2026-12-22  
> 修改模型：Google Gemini (High)  
> 变更内容：补充 OV5640 软件层优化（Web Canvas `0°/90°/180°/270°` 旋转与转正保存、AF 自动/手动对焦支持、全套 ISP 调优、无 PSRAM 下 `CIF` 优先并自动降级 `QVGA`、修复 `framesize_t` 枚举偏差）。

## 1. 背景与约束

- **硬件平台**：ESP32-S3-N16R8 核心板 + EXB 扩展底板 + ILI9341 320×240 TFT + XPT2046 电阻触摸 + DHT11（GPIO37）+ MODE 5 串口 MP3（CX-SP5T, TX=35, RX=36）+ 三色分立 LED（GPIO38/39/40）。
- **为什么暂不开 PSRAM**：N16R8 板载为 Octal (OPI) PSRAM，开启后硬件会锁死 GPIO35/36/37，与现有 DHT11 和 CX-SP5T 引脚冲突。因此本轮先采用**方案 A（零改线，`PSRAM=disabled`）**，同时代码自动兼容未来开启 PSRAM 的升级路径。
- **需求边界**：
  - 仅在 Web 网页明确点击开启时才初始化摄像头并在网页显示画面；
  - 不做 TFT 本地预览；
  - 不包含人脸识别/人脸检测库（兼容 Arduino-ESP32 `3.3.12`）；
  - 常用模式为 `MODE 5` + 三色分立灯（与摄像头引脚无冲突），`MODE 3` 需软件互斥保护。

## 2. 架构与按需生命周期

```mermaid
stateDiagram-v2
    [*] --> 待机: WiFi 连接后启动 80 端口控制页\n(摄像头未初始化: 0额外帧缓冲 / 0带宽 / 0发热)
    待机 --> 运行中: 网页点击「开启摄像头」或串口 CAM:ON\n(校验非 MODE 3 且堆水位达标 → esp_camera_init)
    运行中 --> 待机: 网页点击「关闭」/ 串口 CAM:OFF\n/ 切换 MODE 3 / 空闲 3 分钟自动休眠\n(esp_camera_deinit 释放全部资源)
```

```mermaid
flowchart LR
    Browser["浏览器 (移动端/PC)"] -- "GET / (PROGMEM 深色离线页)" --> HTTPD["esp_http_server (端口 80, 单实例)"]
    Browser -- "POST /api/camera/start|stop" --> HTTPD
    Browser -- "GET /api/camera/capture (串行 2/4/6 FPS)" --> HTTPD
    Browser -- "GET /api/camera/control|status" --> HTTPD
    HTTPD -- "s_cam_mutex 保护" --> Cam["esp_camera (LEDC_TIMER_3 / CH_7)"]
    Audio["audio_driver (MODE 3 互斥)"] -. "切换 MODE 3 前强制 stop" .-> Cam
    DHT["dht_sensor_poll()"] -. "运行期跳过 8ms 关中断采样" .-> Cam
    BG["bg_checkAndDownload()"] -. "运行期暂停大缓冲下载" .-> Cam
```

## 3. 内存与硬件隔离方案

### 3.1 DRAM 空间腾挪（方案 A 核心）

| 项目 | 调整前 | 调整后 | 收益 / 说明 |
|---|---|---|---|
| `LV_MEM_SIZE`（`lv_conf.h`） | `64 KB`（实测仅用 ~19 KB） | `36 KB` | **释放 28 KB 连续内部 DRAM** |
| 前端控制页（`camera_index.h`） | 原例程 150 KB 复杂页面 | 自写极简深色单页（存 Flash `PROGMEM`） | 0 RAM 驻留 |
| HTTP Server 实例数 | 2 个（80 + 81 MJPEG 流） | 1 个（仅 80 端口，串行拉取 `/capture`） | 省去一整套 Server 任务栈与 Socket 缓冲 |
| 摄像头帧缓冲（无 PSRAM） | 双缓冲 UXGA | `PIXFORMAT_JPEG` + `FRAMESIZE_QVGA` + `fb_count=1` + `CAMERA_FB_IN_DRAM` | 仅在开启期间占用约 15~25 KB DRAM，关闭即释放 |

### 3.2 引脚与 LEDC 时钟隔离

| 资源 | 现有系统占用 | 摄像头配置 | 冲突状态 |
|---|---|---|---|
| `LEDC_TIMER_0 / CH_0~2` | `cc_led.ino` `analogWrite` / Mode 2 `tone()` | **`LEDC_TIMER_3 / LEDC_CHANNEL_7`** | 完全隔离 |
| `GPIO13` (`CAM_PCLK`) | 仅 `MODE 3` (`PIN_I2S_DIN_M3`) 占用 | `CAM_PIN_PCLK = 13` | `MODE 1/2/4/5` 无冲突；`MODE 3` 软件互斥 |
| `GPIO35/36/37` | MODE 5 MP3 + DHT11 | 不占用（`PSRAM=disabled`） | 无冲突（运行期 DHT11 临时避让 8ms 关中断） |
| `GPIO38/39/40` | 三色分立 LED | 不占用 | 无冲突 |

## 4. 实施步骤

1. 更新 `implementation_plan.md` 与 `task.md`。
2. 调整 `PCDash/lv_conf.h`：`LV_MEM_SIZE` 从 `64 * 1024U` 调整为 `36 * 1024U`。
3. 更新 `PCDash/config.h`：新增 `CAM_PIN_*` 引脚定义及 `CAM_HTTP_PORT`、`CAM_IDLE_TIMEOUT_MS`、`CAM_MIN_FREE_HEAP_DRAM`、`CAM_MIN_MAX_BLK_DRAM`。
4. 新增 `PCDash/camera_server.h` 与 `PCDash/camera_server.cpp`：
   - 按需 `esp_camera_init` / `esp_camera_deinit` 与 `s_cam_mutex` 并发保护；
   - `LEDC_TIMER_3` / `LEDC_CHANNEL_7` 隔离与 `pin_sccb_sda` / `pin_sccb_scl` 新版字段；
   - 无 PSRAM 下强制限高 `FRAMESIZE_QVGA`，有 PSRAM 时自动启用 `CAMERA_FB_IN_PSRAM` + `fb_count=2` + `VGA/SVGA`；
   - 深色玻璃拟态响应式单页 Web 控制界面（开启、关闭、保存当前帧、2/4/6 FPS 串行刷新、分辨率、画质、翻转、镜像、亮度、后台暂停拉帧）；
   - 空闲 3 分钟自动休眠释放资源。
5. 接入现有模块：
   - `PCDash.ino`：`setup()` 调用 `camera_server_start_httpd()`，`loop()` 调用 `camera_server_poll()`；
   - `audio_driver.ino`：切入 `MODE 3` 前强制关闭摄像头释放 `GPIO13`；
   - `dht_sensor.ino`：摄像头开启期间跳过采样；
   - `bg_loader.ino`：摄像头开启期间跳过背景图下载；
   - `wifi_client.ino`：`STATUS` 输出摄像头状态，新增 `CAM:ON/OFF/STATUS` 命令与 `HELP` 说明。
6. 执行 `arduino-cli compile` 全量编译验证，核对 Flash/DRAM 占用与编译警告。
7. 同步更新 `readme.md` 与 `task.md`。

## 5. 验证清单

- [ ] `arduino-cli` 全量编译 0 错误，核对 Flash 与静态 DRAM 占用；
- [ ] 烧录后实测 `STATUS`、网页按需启停、3 分钟自动休眠与 `MODE:3` 互斥保护；
- [ ] 实测 OV5640 型号识别、AF 初始化/一键对焦、是否跑上 `CIF (400x296)`、Web `0°/90°/180°/270°` 旋转与转正保存、白平衡/曝光补偿画质对比。
