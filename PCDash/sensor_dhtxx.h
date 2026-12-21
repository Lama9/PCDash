/**
 * @file    sensor_dhtxx.h
 * @brief   DHT22 / DHT11 单总线温湿度传感器驱动（替代 DHT sensor library）
 *
 * 替换原因：DHT sensor library 在 ESP32 上读取全程关中断，且超时按“循环次数”计算，
 * 80MHz 下单个脉冲实际超时约 100ms；数据传输中途出错时会连续关中断数秒，
 * 触发中断看门狗导致系统崩溃（v0.4.1 实测 coredump：DHT::expectPulse）。
 *
 * 本驱动：
 *  1. 主机启动信号（拉低 1.1ms / 20ms）在临界区外完成
 *  2. 应答与 40 位数据在临界区内读取，每个电平最长等待 100us（硬件定时器计时），
 *     整次读取最长约 8ms，任何情况下都不会长时间关中断
 *  3. 0/1 判定：高电平宽度与前一个低电平宽度比较（与原库一致，对时钟误差不敏感）
 */
#pragma once

#include <Arduino.h>

class DHTxxSensor {
public:
    enum Model : uint8_t { DHT11 = 11, DHT22 = 22 };
    enum Error : uint8_t {
        OK = 0,
        ERR_NO_RESPONSE,    /* 无应答：传感器不存在或接线问题 */
        ERR_TIMEOUT,        /* 数据传输中途超时 */
        ERR_CHECKSUM,       /* 校验和错误 */
        ERR_RANGE,          /* 数值超出量程 */
    };

    DHTxxSensor(uint8_t pin, Model model) : _pin(pin), _model(model) {}

    /* 初始化引脚（开漏 + 上拉，空闲为高） */
    void begin();
    /* 读取一次温湿度（两次读取间隔需 ≥ 2s），耗时约 5~25ms */
    Error read(float &tempC, float &rh);

    static const char *errorText(Error e);

private:
    int32_t waitLevel(int level, uint32_t timeoutUs);

    uint8_t _pin;
    Model   _model;
};
