/**
 * @file    sensor_dhtxx.cpp
 * @brief   DHT22 / DHT11 驱动实现
 *
 *  时序（DHT22 / AM2302 手册）：
 *    主机拉低 ≥1ms（DHT11 ≥18ms）→ 释放
 *    传感器应答：低 80us + 高 80us
 *    40 位数据：每位低 50us，随后高电平 26~28us 表示 0、70us 表示 1
 *    数据：DHT22 = 湿度 16 位(x10) + 温度 16 位(x10，bit15 为符号) + 校验和
 *          DHT11 = 湿度整数 + 湿度小数 + 温度整数 + 温度小数(bit7 为符号) + 校验和
 */
#include "sensor_dhtxx.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#define T_LEVEL_TIMEOUT_US  100     /* 单个电平最长等待时间（最长的应答电平约 85us） */

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

void DHTxxSensor::begin()
{
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << _pin;
    io.mode         = GPIO_MODE_INPUT_OUTPUT_OD;   /* 开漏输入输出，输出 1 即释放总线 */
    io.pull_up_en   = GPIO_PULLUP_ENABLE;          /* 模块自带上拉，内部上拉作为补充 */
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type    = GPIO_INTR_DISABLE;
    gpio_config(&io);
    gpio_set_level((gpio_num_t)_pin, 1);
}

/* 等待总线离开 level 电平，返回该电平持续的微秒数；超时返回 -1 */
int32_t DHTxxSensor::waitLevel(int level, uint32_t timeoutUs)
{
    const int64_t t0 = esp_timer_get_time();
    while (gpio_get_level((gpio_num_t)_pin) == level) {
        if (esp_timer_get_time() - t0 > timeoutUs) return -1;
    }
    return (int32_t)(esp_timer_get_time() - t0);
}

DHTxxSensor::Error DHTxxSensor::read(float &tempC, float &rh)
{
    uint8_t  data[5] = {0};
    int16_t  lowUs[40], highUs[40];
    Error    err = OK;

    /* 1. 起始信号：拉低（不关中断，被打断只会让低电平更长，无影响） */
    gpio_set_level((gpio_num_t)_pin, 0);
    if (_model == DHT11) delay(20);
    else                 esp_rom_delay_us(1100);

    /* 2. 释放总线，读取应答与 40 位数据（临界区，最长约 8ms） */
    taskENTER_CRITICAL(&s_mux);
    gpio_set_level((gpio_num_t)_pin, 1);
    esp_rom_delay_us(30);                                   /* 主机释放后传感器 20~40us 内拉低 */
    if (waitLevel(1, T_LEVEL_TIMEOUT_US) < 0 ||             /* 等待传感器拉低 */
        waitLevel(0, T_LEVEL_TIMEOUT_US) < 0 ||             /* 应答低电平 80us */
        waitLevel(1, T_LEVEL_TIMEOUT_US) < 0) {             /* 应答高电平 80us */
        err = ERR_NO_RESPONSE;
    } else {
        for (int i = 0; i < 40; i++) {
            lowUs[i]  = waitLevel(0, T_LEVEL_TIMEOUT_US);
            highUs[i] = waitLevel(1, T_LEVEL_TIMEOUT_US);
            if (lowUs[i] < 0 || highUs[i] < 0) { err = ERR_TIMEOUT; break; }
        }
    }
    taskEXIT_CRITICAL(&s_mux);
    if (err != OK) return err;

    /* 3. 解码：高电平比前一个低电平长则为 1 */
    for (int i = 0; i < 40; i++)
        data[i / 8] = (data[i / 8] << 1) | (highUs[i] > lowUs[i] ? 1 : 0);
    if ((uint8_t)(data[0] + data[1] + data[2] + data[3]) != data[4]) return ERR_CHECKSUM;

    float t, h;
    if (_model == DHT11) {
        h = data[0] + data[1] * 0.1f;
        t = data[2] + (data[3] & 0x7F) * 0.1f;
        if (data[3] & 0x80) t = -t;
    } else {
        h = (((uint16_t)data[0] << 8) | data[1]) * 0.1f;
        t = ((((uint16_t)data[2] & 0x7F) << 8) | data[3]) * 0.1f;
        if (data[2] & 0x80) t = -t;
    }
    if (h < 0.0f || h > 100.0f || t < -40.0f || t > 80.0f) return ERR_RANGE;
    tempC = t;
    rh = h;
    return OK;
}

const char *DHTxxSensor::errorText(Error e)
{
    switch (e) {
        case OK:              return "OK";
        case ERR_NO_RESPONSE: return "NO RESPONSE";
        case ERR_TIMEOUT:     return "TIMEOUT";
        case ERR_CHECKSUM:    return "CHECKSUM ERROR";
        case ERR_RANGE:       return "OUT OF RANGE";
        default:              return "UNKNOWN";
    }
}
