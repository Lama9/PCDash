// net_manager.h — 网络管理接口（实现在 net_manager.ino）
// 状态机参考 DHTProject net.cpp：
//   Connecting → 连上路由器 → Connected
//   首次连接超时 / 断线过久 / 无 SSID → Portal（AP+STA 开放热点 + DNS 劫持，强制门户）
//   Portal 下定期重试路由器；连上后热点保留一段时间再关闭
// 线程模型：网页（httpd 线程）只提交请求，所有 WiFi 操作都在 loop() 的 net_poll() 中执行。
#ifndef NET_MANAGER_H
#define NET_MANAGER_H

#include <stdint.h>

enum NetMode : uint8_t { NET_CONNECTING = 0, NET_CONNECTED = 1, NET_PORTAL = 2 };

struct NetStatus {
    NetMode  mode;
    bool     staConnected;
    bool     apActive;
    char     ssid[33];      // 已配置的路由器 SSID
    char     ip[16];        // STA IP（未连接为空）
    int      rssi;
    char     apSsid[24];    // 配网热点名 PCDash-XXXX
    char     apIp[16];
    int      apClients;
    char     hostname[33];
};

void        net_getStatus(NetStatus& s);
const char* net_hostname(void);
bool        net_isPortal(void);          // 配网热点是否开启
bool        net_isUp(void);              // STA 已连接或热点已开启（网页服务可用）
bool        net_mdnsReady(void);         // mDNS 已启动且 STA 已连接

// 以下由网页 / 串口调用：只登记请求，loop 中执行
void net_requestWifi(const char* ssid, const char* pass);   // 保存并连接
void net_requestForget(void);                               // 清除 WiFi 并进入配网
void net_requestPortal(void);                               // 手动打开配网热点
void net_requestScan(void);                                 // 启动异步扫描

#endif // NET_MANAGER_H
