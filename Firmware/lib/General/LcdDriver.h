#ifndef LCD_DRIVER_H
    #define LCD_DRIVER_H

    #include "Config.h"
    #include "driver/i2c_master.h"
    #include "esp_err.h"

    esp_err_t LcdDriver_init(void);


    void my_flush_cb(void * disp, const void * area, uint8_t * px_map);
    void LcdDriver_touch_read(void * indev, void * data);
    void LcdDriver_touch_calibrate(void);
    void LcdDriver_touch_test_10s(void);

    // Touch I2C bus, shared with the MAX17055 battery gauge (nullptr before LcdDriver_init)
    i2c_master_bus_handle_t LcdDriver_get_i2c_bus(void);
    // Backlight only (GPIO)
    void LcdDriver_set_backlight(bool on);
    // Full screen sleep (LVGL task only): LVGL rendering suspended, backlight off, ST7701 asleep, reduced pixel
    // clock. A touch wakes it up (that touch is not passed to the UI).
    void LcdDriver_screen_sleep(bool sleep);
    bool LcdDriver_screen_is_asleep(void);
    // Triple buffering since the last call: frames queued, frames replaced before being shown, pixels copied
    // to bring buffers up to date (thousands) and time spent (ms), full-buffer copies. LVGL task only.
    void LcdDriver_fb_stats(uint32_t *frames, uint32_t *dropped, uint32_t *sync_kpx, uint32_t *sync_ms,
                            uint32_t *full);


#endif // LCD_DRIVER_H
