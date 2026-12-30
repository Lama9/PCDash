# 任务追踪表 (Task Tracking)

> **变更记录**  
> 日期：2026-12-22  
> 修改模型：Google Gemini (High)  

- [x] 1. 方案设计与计划制定 (创建 `implementation_plan.md` 和 `task.md`) <!-- id: 0 -->
- [x] 2. 串口控制翻页与自动轮播支持 (已交付) <!-- id: 1 -->
- [x] 3. 跨模块声明与编译警告修复 (已交付) <!-- id: 2 -->
- [x] 4. 实现 5 大硬件模式与指令矩阵 (已交付) <!-- id: 3 -->
- [x] 5. CX-SP5T 模块全功能适配与双向串口升级 <!-- id: 4 -->
  - [x] 5.1 生成 3 个预设音频（`00001.mp3`, `00002.mp3`, 3 轮循环告警音 `00003.mp3`） <!-- id: 5 -->
  - [x] 5.2 在 `data_model.h` 和 `settings.ino` 中增加音量配置持久化（EEPROM 地址 8，默认 25） <!-- id: 6 -->
  - [x] 5.3 升级 `audio_driver.ino`：实现 CX-SP5T 专有 `FE ... BE` 协议帧封包、单曲播放停止模式初始化（`0x18 0x06`）、双向 RX 状态解析与音量控制 <!-- id: 7 -->
  - [x] 5.4 升级 `wifi_client.ino`：增加 `VOLUME:0~30`（或 `VOL:`）命令，更新 `STATUS` 和 `HELP` <!-- id: 8 -->
  - [x] 5.5 本地 `arduino-cli` 全量编译验证，确保 0 报错 0 警告 <!-- id: 9 -->
- [x] 6. 同步更新文档 (`readme.md` 与 `docs/PRD/PCDash_PRD_v1.5.md`) <!-- id: 10 -->
- [x] 7. 最终验证与交付 <!-- id: 11 -->
- [x] 8. 按需 Web 摄像头功能支持（方案 A - 零改线） <!-- id: 12 -->
  - [x] 8.1 更新 `implementation_plan.md` 与 `task.md` <!-- id: 13 -->
  - [x] 8.2 调整 `PCDash/lv_conf.h` 释放 28KB 连续 DRAM (`LV_MEM_SIZE = 36KB`) <!-- id: 14 -->
  - [x] 8.3 在 `PCDash/config.h` 中新增摄像头引脚与服务参数宏 <!-- id: 15 -->
  - [x] 8.4 创建 `PCDash/camera_server.h` 与 `PCDash/camera_server.cpp`（按需启停、LEDC_TIMER_3/CH7 隔离、极简深色单页 UI、3 分钟自动休眠） <!-- id: 16 -->
  - [x] 8.5 接入 `PCDash.ino`、`audio_driver.ino`、`dht_sensor.ino`、`bg_loader.ino`、`wifi_client.ino` <!-- id: 17 -->
  - [x] 8.6 本地 `arduino-cli` 全量编译验证并核对内存/Flash 占用 <!-- id: 18 -->
  - [x] 8.7 同步更新 `readme.md` 与任务状态 <!-- id: 19 -->
- [ ] 9. OV5640 画质、对焦与旋转软件层优化（方案 A） <!-- id: 20 -->
  - [x] 9.1 修复 `framesize_t` 前端枚举值偏差，新增 `CIF (400x296)` 优先并自动降级 `QVGA` 策略 <!-- id: 21 -->
  - [x] 9.2 接入传感器型号识别、OV5640 AF 自动/手动对焦（`POST /api/camera/af` + `focus`）及全套 ISP 调优 <!-- id: 22 -->
  - [x] 9.3 升级 Web 前端为 `<canvas>` 0°/90°/180°/270° 旋转（`localStorage` 记忆）与转正保存，补全画质控制面板 <!-- id: 23 -->
  - [x] 9.4 本地 `arduino-cli` 全量编译验证 <!-- id: 24 -->
