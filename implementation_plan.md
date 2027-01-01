# 实施计划：按需启停 Web 摄像头功能支持（方案 A 零改线 → 方案 B 开启 OPI PSRAM）

> **变更记录**  
> 日期：2027-01-01  
> 修改模型：Claude Opus 5.5  
> 变更内容：新增第 8 节，记录 v1.6 Web 配置与配网（P0~P3）、PC 上限扩至 6 台、服务端版本号的分阶段实施、实测与问题修复（提交 `2eaf120`~`1c26eb6`）。  
>
> 日期：2026-12-31  
> 修改模型：Claude Opus 5.5  
> 变更内容：新增第 7 节，记录 PSRAM 启用后的 LVGL 刷新与截图优化（提交 `09028a6`）。  
>
> 日期：2026-12-31  
> 修改模型：Claude Opus 5.5  
> 变更内容：方案 B（开启 OPI PSRAM）已落地——外设引脚迁至 GPIO19/20/48，摄像头帧缓冲迁入 PSRAM，新增高清截图接口；新增第 6 节记录方案 B 的根因、改动与实测；第 1、3 节中方案 A 的描述标注为历史。  
>
> 日期：2026-12-22  
> 修改模型：Google Gemini (High)  
> 变更内容：补充 OV5640 软件层优化（Web Canvas `0°/90°/180°/270°` 旋转与转正保存、AF 自动/手动对焦支持、全套 ISP 调优、无 PSRAM 下 `CIF` 优先并自动降级 `QVGA`、修复 `framesize_t` 枚举偏差）。

## 1. 背景与约束

- **硬件平台**：ESP32-S3-N16R8 核心板 + EXB 扩展底板 + ILI9341 320×240 TFT + XPT2046 电阻触摸 + DHT11（GPIO37）+ MODE 5 串口 MP3（CX-SP5T, TX=35, RX=36）+ 三色分立 LED（GPIO38/39/40）。
- **为什么暂不开 PSRAM**：N16R8 板载为 Octal (OPI) PSRAM，开启后硬件会锁死 GPIO35/36/37，与现有 DHT11 和 CX-SP5T 引脚冲突。因此本轮先采用**方案 A（零改线，`PSRAM=disabled`）**，同时代码自动兼容未来开启 PSRAM 的升级路径。
- **⚠️ 现状（2026-12-31）**：已切换到**方案 B**（`PSRAM=opi`，DHT11=GPIO19、MP3 TX/RX=GPIO20/48），见第 6 节。本节及第 3 节中关于 GPIO35/36/37、`PSRAM=disabled` 的描述仅作历史记录。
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
| `GPIO35/36/37` | MODE 5 MP3 + DHT11（方案 A）；方案 B 起为 OPI PSRAM 专用 | 不占用 | 方案 B 起外设已迁至 GPIO19/20/48 |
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

## 6. 方案 B：开启 OPI PSRAM（2026-12-31 已落地）

对应提交：`a7b69b1`（引脚迁移 + PSRAM）、`22b2bbf`（摄像头高清截图）。

### 6.1 根因与验证过程

```mermaid
flowchart TD
    A[efuse 确认: Embedded PSRAM 8MB AP_3v3] --> B[仅改 FQBN PSRAM=opi, 引脚不动]
    B --> C{结果}
    C -->|WiFi 连接时 TG1WDT_SYS_RST 循环复位<br/>PC 落在 panic_enable_cache| D[根因: 固件在 35/36 开 MP3 串口<br/>在 37 初始化 DHT11, 破坏 PSRAM 数据线]
    D --> E[临时工程把引脚移到 19/20/48]
    E --> F[稳定运行, PSRAM=ON, SVGA 抓拍正常]
    F --> G[用户改线 + 正式改代码]
```

PRD 早先记录的"Core 3.x OPI 兼容性问题（RTCWDT_RTC_RST）"应为同一原因，并非 Core 缺陷。**只拔外部接线无效**，固件本身必须不触碰 GPIO35~37。

### 6.2 引脚迁移

| 信号 | 方案 A | 方案 B | 说明 |
|---|---|---|---|
| DHT11 DATA | GPIO37 | **GPIO19**（USB D-） | 开漏总线避开 D+ 上拉；从 P8 飞线，保留 4.7K 上拉 |
| MP3_TX / 蜂鸣器 / I2S BCLK | GPIO35 | **GPIO20**（USB D+） | 推挽输出，不受上拉影响 |
| MP3_RX / I2S LRC | GPIO36 | **GPIO48** | 同网络有底板 D2 指示灯与核心板 WS2812 DI，推挽信号无碍；模块回包时 D2 微亮 |
| 三色灯 / 摄像头 / TFT / 触摸 | 不变 | 不变 | — |

### 6.3 代码改动

- `config.h`：新引脚；`PIN_STR()` 宏；`static_assert` 禁止任何外设引脚落在 35~37。
- `PCDash.ino`：`setup()` 开头置 `USB_SERIAL_JTAG_PAD_PULL_OVERRIDE`，清 `DP_PULLUP / DM_PULLUP / USB_PAD_ENABLE`，释放 GPIO19/20（原生 USB 口运行期不可用，CH340 口不受影响）。
- `audio_driver.ino` / `wifi_client.ino` / `data_model.h` / `dht_sensor.ino`：写死的引脚提示改为宏或同步注释。
- `camera_server.cpp`：
  - PSRAM 下 `jpeg_buffer_size=1MB`，`fb_count=2`；
  - 档位表扩展到 QSXGA，截图上限按 `esp_camera_sensor_get_info()->max_size` 收窄；
  - 预览上限 HD；新增 `/api/camera/snapshot?fs=N`；
  - `/status` 下发 `preview_max` 与 `fs_opts`，网页下拉框动态生成；
  - 网页拆分预览和截图两个分辨率，「保存当前帧」改为「高清截图」。
- 编译 FQBN：`PSRAM=disabled` → `PSRAM=opi`（`FlashMode=dio` 不变）。

### 6.4 实测结果

- [x] 启动稳定，`PSRAM=ON`；内部堆 free≈151KB（摄像头开启时≈122KB）
- [x] DHT11（GPIO19）读数正常
- [x] MP3（TX=20/RX=48）回包正常（首次接反 TX/RX 导致不回包，对调后恢复）
- [x] 预览 VGA/HD，截图 XGA/UXGA/FHD/QXGA/QSXGA 全部成功，QSXGA 约 335KB / 2~2.7s
- [x] 网页实测：截图下载、分辨率下拉框正常
- [ ] 遗留：画面偏绿，调白平衡模式无改善，暂不处理

## 7. PSRAM 启用后的 LVGL 与截图优化（2026-12-31 已落地）

对应提交：`09028a6`。详细设计见 PRD v1.5 §6.5、§6.7~6.9。

### 7.1 问题定位

```mermaid
flowchart TD
    A[PERF: 主屏 LVGL 约 750ms/s, 推屏 860KB/s] --> B{FULL 模式整屏渲染?}
    B -->|改 PARTIAL 后仍 766KB/s| C[app_binddata 每 200ms 无条件 set_text / set_bar 动画]
    C --> D[改为值变化才设置 → 约 6KB/s]
    A --> E[触摸 Pressed 内两次 delay 1ms]
    E --> F[先读原始坐标预判 → 3.7ms/s]
```

### 7.2 改动清单

| 步骤 | 文件 | 改动 |
|------|------|------|
| 1 | `drivers/lv_port_disp.cpp` | FULL → PARTIAL，40 行内部 RAM 单缓冲同步推屏；SPI DMA 路径保留，`ENABLE_SPI_DMA=false` |
| 2 | `app_binddata.cpp` | 新增 `set_text_if_changed` / `set_bar_if_changed` / `set_bg_color_if_changed`，替换全部 setter 调用 |
| 3 | `drivers/lv_port_indev.cpp` | `ReadRawX/ReadRawY` 快速预判未按下 |
| 4 | `lv_conf.h` | `BOARD_HAS_PSRAM` 时 LVGL 池 128KB 放 PSRAM |
| 5 | `screenshot.cpp/.h` | PSRAM 150KB 影子帧缓冲；HTTP/串口截图不再强制重绘 |
| 6 | `diag.ino` / `PCDash.ino` / `wifi_client.ino` | 新增 `PERF` 串口命令 |

### 7.3 实测结果

- [x] 主屏推屏 860KB/s → 约 6KB/s，真实渲染约 460ms/s → 约 17ms/s，loop 单次最长 174ms → 约 60ms
- [x] 静态 RAM 114.8KB → 约 70KB；LVGL 池（PSRAM）使用约 19KB/128KB
- [x] HTTP 截图约 0.5s；串口 SHOT 一遍完成，PC 端解码 CRC 一致
- [x] 摄像头 QSXGA 截图、预览、启停回归正常
- [x] 实物屏整屏显示、触摸滑动、CC 详情页进入/返回正常（用户确认）
- [ ] SPI DMA 推屏：实测屏幕只显示前两个条带，下半屏空白（HTTP 截图却完整，因为取自影子缓冲），原因未定位，暂时关闭

---

## 8. v1.6 Web 配置与配网（2027-01-01 已落地）

采用"方案 B"：在现有 `esp_http_server` 上自建，不引入 WiFiManager；网页风格与组织方式参考 DHTProject（单页、gzip 内嵌、生成脚本 + 模拟服务器）。每个阶段都按 **编译 → 备份 NVS → 远程烧录 → 实测 → 汇报 → 用户确认后提交** 推进。

### 8.1 阶段与提交

```mermaid
flowchart LR
  P0[P0 统一 Web 服务<br/>2eaf120] --> P1[P1 设置页 + mDNS + 时区<br/>d1d8d9b]
  P1 --> P2[P2 配网 + 门户 + NETWORK 页<br/>1488d16]
  P2 --> S[点选切换设备<br/>8a35835]
  S --> P3[P3 PC 自动发现<br/>31e61aa]
  P3 --> X6[6 台扩充 + 轮询修复<br/>309504f]
  X6 --> V[服务端版本号<br/>1c26eb6]
```

| 阶段 | 主要改动 | 关键文件 |
|------|---------|---------|
| P0 | 一个 httpd 承载网页与全部接口；摄像头内联 HTML 移除，页签默认关、离开即关；截图接口并入 | `web_server.cpp`、`camera_server.cpp`、`Tools/web_gen/*` |
| P1 | 设置页；网页修改翻译成串口命令经队列在 `loop()` 执行；NTP 改 SNTP + POSIX 时区（NVS）；mDNS；EEPROM 背景哈希 131→160 修复与端口表重叠 | `ntp.ino`、`settings.ino`、`wifi_client.ino` |
| P2 | STA/AP 状态机（20s 连接超时、60s 断线、60s 重试、15s 热点保留、手动热点 3 分钟）；DNS 通配 + 404 跳转实现强制门户；NETWORK 页（lv_qrcode）；凭据迁 NVS | `net_manager.ino/.h`、`net_screen.cpp`、`lv_conf.h` |
| 点选切换 | 概览数据源表在线行可点，离线置灰；`SELECT:n` | `data_hub.ino`、`index.html` |
| P3 | PC 端 zeroconf 广播；ESP 独立任务查询、打分选址、合并后拼 `PCLIST:`；默认关闭 | `pc_discovery.ino/.h`、`pcdash-server/transport/mdns_announce.py` |
| 6 台 | `MAX_PC_COUNT` 6；PC 列表存 NVS `pcs/list` 并迁移；圆点补建；JSON 缓冲加大 | `settings.ino`、`app_binddata.cpp`、`config.h` |
| 版本号 | `version.py` v1.6.0；启动日志/`/api/ping`/托盘显示；启动期 503 + ESP 丢弃无 id 数据 | `pcdash-server/*`、`serial_recv.ino` |

### 8.2 实测结果（节选）

| 项目 | 结果 |
|------|------|
| 网页 | 首页约 19KB gzip；`/api/now` 约 0.1s；截图 BMP 约 0.4s |
| 开机联网 | 非阻塞，约 13 秒连上并完成 NTP；旧 EEPROM 凭据与 PC 列表自动迁移 |
| 强制门户 | 模拟安卓/苹果联网检测请求均 302 到 `http://192.168.4.1/`；局域网不存在地址仍 404 |
| 手动热点 | 无人连接 3 分钟自动关闭 |
| 自动发现 | 三台 PC 均被发现；WSL/Hyper-V 多网卡时正确选中 192.168.x 地址；列表满时忽略新 PC |
| 6 台 | 3↔6 台（含 3 个离线 IP）反复保存 10 次不卡死；堆余约 180KB |
| 用户设备前实测 | 点右上角 WiFi 标签进入 NETWORK 页、完整配网流程、点选切换均通过 |

### 8.3 过程中发现并修复的问题

| 问题 | 根因 | 修复 |
|------|------|------|
| 修改 PC 列表后主循环与网页卡死 | `vTaskDelete` 删除了正持有 `g_data_mutex`/socket 的轮询任务（离线 PC 常卡在 5s TCP 连接中） | 协作式停止（停止标志 + 等待自行退出，4s 兜底）；连接超时 1.5s |
| 设备出现 `Unknown` 幽灵设备 | PC 服务首轮采集前 `/api/status` 返回无 `id` 的空数据 | 服务端首轮前返回 503；ESP 丢弃 WiFi 来源无 `id` 数据 |
| Linux PC 开机后搜不到 | zeroconf 创建时网卡尚无 IP，socket 绑定落空，`update_service` 无法补救 | 无 IP 先等待；IP 变化整体重建实例 |
| 195 更新后 GPU 显示 `--` | 系统自动升级 NVIDIA 用户态库（595.112.13）未重启，与已加载内核模块（.07）不一致；旧进程内存中仍是旧库故未暴露 | 重启 195（非代码问题） |
| 某 PC 搜不到但版本正确 | 该 PC 运行服务的 Python 未安装 zeroconf | 安装 zeroconf 后重启服务 |
| 6 台上限会覆盖 EEPROM 其它字段 | `saveWiFi` 初始化时按 `MAX_PC_COUNT` 循环写旧 PC 区 | 旧区固定按 3 槽处理 |

### 8.4 部署说明

- **ESP 固件：** arduino-cli 编译（`PSRAM=opi`），经 11.66 的 COM8 烧录；烧录前备份 NVS（`read-flash 0x9000 0x5000`）。
- **PC 服务：** 各 PC 需 `pip install zeroconf`（阿里云镜像），更新代码后重启；用 `curl http://<pc-ip>:18266/api/ping` 确认版本。
- **Linux（systemd）：** `sudo systemctl restart pcdash.service`；不要用 `pkill -f "pcdash-server/main.py"`，会误杀执行该命令的 ssh 会话。
