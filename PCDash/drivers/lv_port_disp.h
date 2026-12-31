#ifndef LV_PORT_DISP_H
#define LV_PORT_DISP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void lv_port_disp_init(void);

/* 刷新性能统计（PERF 命令用）：累计 flush 次数、推屏像素数、flush 耗时（微秒），读取后清零 */
typedef struct {
    uint32_t flush_cnt;
    uint32_t flush_us;
    uint32_t flush_px;
    uint32_t refr_cnt;      /* 屏幕刷新（REFR_START→REFR_READY）次数 */
    uint32_t refr_us;       /* 屏幕刷新累计耗时（含渲染 + flush） */
    uint32_t refr_max_us;   /* 单次刷新最大耗时 */
} lv_port_disp_stats_t;
void lv_port_disp_take_stats(lv_port_disp_stats_t* out);
const char* lv_port_disp_mode_name(void);

#ifdef __cplusplus
}
#endif

#endif /* LV_PORT_DISP_H */
