// pc_discovery.h — 局域网 PC 自动发现（mDNS 查询 _pcdash._tcp）接口
#pragma once
#include <stdint.h>

#define DISC_MAX 8              // 单次查询最多保留的结果数

// 一条发现结果
struct DiscPC {
  char     id[24];              // PC 设备名（TXT id，缺省取实例名）
  char     ip[16];
  uint16_t port;
};

void     disc_begin();                          // setup：读取 NVS 开关
void     disc_poll();                           // loop：定时发起查询、合并结果
bool     disc_enabled();
void     disc_setEnabled(bool on);              // 保存到 NVS，开启后立即搜索一次
void     disc_requestNow();                     // 立即搜索（关闭时只打印结果、不改列表）
bool     disc_busy();
int      disc_snapshot(DiscPC* out, int max);   // 复制最近一次结果（线程安全），返回条数
int32_t  disc_lastAgo();                        // 距上次搜索完成的秒数，-1=从未搜索
