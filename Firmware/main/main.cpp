#pragma GCC diagnostic ignored "-Wdeprecated-enum-enum-conversion"
#pragma GCC diagnostic ignored "-Wenum-conversion"

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "esp_log.h"

#include "Config.h"
#include "Console.h"
#include "MyWifi.h"
#include "SdCard.h"
#include "GuiEngine.h"
#include "AudioOut.h"
#include "BtAudio.h"
#include "WebRadio.h"
#include "SdPlayer.h"


extern "C" void app_main(void)
{
    // NVS (WiFi networks, console tests): before the UI and the WiFi
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Display and LVGL. First: their render buffers must be allocated in internal SRAM before the WiFi
    GuiEngine_init();

    // Console prepared (commands registered), opened by console_start at the end of the initialisation
    console_init();

    // End of the initialisation, on core 1 (ESP-IDF attaches the SDMMC and WiFi interrupts to the calling core):
    // 1. µSD card mounted;
    // 1b. audio output and Bluetooth (task on core 0);
    // 2. WiFi prepared (NVS, network, SNTP), radio off: the time is synced at the next WiFi connection (WiFi/lwIP
    //    buffers in PSRAM, CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP, to save internal SRAM);
    // 3. console banner and prompt.
    xTaskCreatePinnedToCore([](void *) {
        SdCard_mount();
        // Audio output and Bluetooth A2DP sink on core 0 (I2S and Bluetooth interrupts away from LVGL), before the
        // WiFi takes its share of the internal SRAM
        TaskHandle_t self = xTaskGetCurrentTaskHandle();
        xTaskCreatePinnedToCore([](void *arg) {
            AudioOut_init();
            BtAudio_init();
            xTaskNotifyGive((TaskHandle_t)arg);
            vTaskDelete(NULL);
        }, "audio_init", 4096, self, 5, NULL, 0);
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        WebRadio_init();   // Radio mode on request only: the board starts in Bluetooth mode
        SdPlayer_init();   // µSD player: idle until a file is chosen
        MyWifiInit();
        console_start();
        console_blTestAtBoot();   // Battery-current measurement armed by "bl test" (on battery only)
        vTaskDelete(NULL);
    }, "init_end", 4096, NULL, 5, NULL, 1);
}
