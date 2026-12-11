#ifndef _WIFI_SCREEN_H_
    #define _WIFI_SCREEN_H_

    #include "lvgl.h"

    #ifdef __cplusplus
        extern "C" {
    #endif

    // Wi-Fi screen (SquareLine screen "Wifi"): call in the LVGL task, after ui_Wifi_screen_init(). Starts the wifi_ui
    // task (core 1) and returns the LVGL timer of the screen (to pause during the LVGL benchmark), or NULL.
    lv_timer_t *WifiScreen_init(void);

    #ifdef __cplusplus
    }
    #endif

#endif // _WIFI_SCREEN_H_
