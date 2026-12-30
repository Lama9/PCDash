/**
 * screenshot.h — 屏幕截图（无 PSRAM 方案：拦截 LVGL flush 分条流式输出）
 *
 * 原理：强制整屏重绘一次（lv_obj_invalidate + lv_refr_now），在 flush 回调里把
 *       每条 10 行的 RGB565 像素同时转发给截图输出端，不需要 150KB 整帧缓冲。
 *
 * 输出通道：
 *   HTTP   GET http://<ESP_IP>/screenshot.bmp   16 位 RGB565 BMP（自顶向下）
 *   串口   SHOT 命令 → 与 DHTProject 相同的协议：
 *            <<<SHOT_BEGIN w=320 h=240 fmt=rle565 len=N crc=XXXXXXXX>>>
 *            Base64 行 ...（中间可能夹杂日志行，PC 端按 Base64 字符集过滤）
 *            <<<SHOT_END>>>
 *   PC 工具：Tools\screenshot\pcdash_shot.py
 *
 * 线程模型：渲染只在 loop()（LVGL 线程）中进行；HTTP 处理线程只投递请求并经 StreamBuffer 取数据。
 */
#ifndef SCREENSHOT_H
#define SCREENSHOT_H

#include <lvgl.h>
#include <esp_http_server.h>

// 由 lv_port_disp.cpp 的 flush 回调调用（截图未进行时立即返回）
void screenshot_flush_tap(const lv_area_t* area, const uint8_t* px_map);

// 串口 SHOT 命令（必须在 loop 线程调用）
void screenshot_serial(void);

// loop() 中每轮调用：处理 HTTP 截图请求
void screenshot_service(void);

// HTTP 处理函数（注册到 camera_server 的 httpd：/screenshot.bmp）
esp_err_t screenshot_http_handler(httpd_req_t* req);

#endif // SCREENSHOT_H
