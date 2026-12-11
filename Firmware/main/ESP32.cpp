#include "ESP32.h"

#include <cmath>


#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_system.h"
#include "esp_chip_info.h"
#include "driver/temperature_sensor.h"


const char *ESP32_model_str(void)
{
    esp_chip_info_t chip_info;
    esp_chip_info(&chip_info);

    switch (chip_info.model)
    {
        case CHIP_ESP32:    return "ESP32";
        case CHIP_ESP32S2:  return "ESP32-S2";
        case CHIP_ESP32S3:  return "ESP32-S3";
        case CHIP_ESP32C3:  return "ESP32-C3";
        case CHIP_ESP32C2:  return "ESP32-C2";
        case CHIP_ESP32C6:  return "ESP32-C6";
        case CHIP_ESP32H2:  return "ESP32-H2";
        case CHIP_ESP32S31: return "ESP32-S31";
        default:            return "Unknown";
    }
}

const char *ESP32_reset_reason_str(void)
{
    switch (esp_reset_reason())
    {
        case ESP_RST_UNKNOWN:   return "Unknown";
        case ESP_RST_POWERON:   return "Power-on";
        case ESP_RST_EXT:       return "External reset";
        case ESP_RST_SW:        return "Software reset";
        case ESP_RST_PANIC:     return "Exception/panic";
        case ESP_RST_INT_WDT:   return "Interrupt watchdog";
        case ESP_RST_TASK_WDT:  return "Task watchdog";
        case ESP_RST_WDT:       return "Other watchdog";
        case ESP_RST_DEEPSLEEP: return "Wake from deep sleep";
        case ESP_RST_BROWNOUT:  return "Brownout reset";
        case ESP_RST_SDIO:      return "SDIO reset";
        default:                return "Unknown reason";
    }
}

float ESP32_ReadTemp(void)
{
    // A sensor failure returns NAN (shown as "--") instead of restarting the board
    static temperature_sensor_handle_t sensor = nullptr;
    if (sensor == nullptr) {
        const temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 50);
        temperature_sensor_handle_t handle = nullptr;
        if (temperature_sensor_install(&config, &handle) != ESP_OK) return NAN;
        if (temperature_sensor_enable(handle) != ESP_OK) {
            temperature_sensor_uninstall(handle);
            return NAN;
        }
        sensor = handle;
    }

    float celsius = 0.0f;
    if (temperature_sensor_get_celsius(sensor, &celsius) != ESP_OK) return NAN;
    return celsius;
}
