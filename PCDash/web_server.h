// web_server.h — 统一的 HTTP 服务（esp_http_server，80 端口）
// 职责：启停 httpd、提供网页（gzip 内嵌单页应用）与公共接口，
//       各功能模块（摄像头、截图……）通过 web_server_register() 挂载自己的路由。
#ifndef WEB_SERVER_H
#define WEB_SERVER_H

#include <esp_http_server.h>

// loop() 中调用：网络就绪后启动 httpd；处理延时重启等请求
void web_server_poll(void);

bool web_server_is_running(void);

// 注册路由（仅在 httpd 启动回调期间调用有效）
void web_server_register(const char* uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t*));

// 发送 JSON 响应（status 形如 "200 OK"）
esp_err_t web_send_json(httpd_req_t* req, const char* status, const char* json);

#endif // WEB_SERVER_H
