#ifndef CAMERA_SERVER_H
#define CAMERA_SERVER_H

#include <stddef.h>
#include <stdint.h>

void camera_server_register_routes(void);   // 由 web_server 在 httpd 启动后调用
void camera_server_poll(void);
bool camera_server_is_httpd_running(void);
bool camera_server_is_cam_active(void);
bool camera_server_start_cam(char* errBuf = nullptr, size_t errBufSize = 0);
void camera_server_stop_cam(const char* reason = nullptr);
void camera_server_print_status(void);

#endif // CAMERA_SERVER_H
