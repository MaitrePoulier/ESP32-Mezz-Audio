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
    void LcdDriver_touch_stats(void);
    uint32_t LcdDriver_desync_count(void);   // Desyncs seen by the detector since boot
    uint32_t LcdDriver_resync_count(void);   // Panel restarts done
    void LcdDriver_touch_tap(int16_t x, int16_t y, uint32_t ms);   // Console test: simulated press at (x, y)
    void LcdDriver_touch_swipe(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint32_t ms);   // Simulated swipe   // Console: reads, I2C errors, gaps between reads, presses (then reset)

    // Touch I2C bus, shared with the MAX17055 battery gauge (nullptr before LcdDriver_init)
    i2c_master_bus_handle_t LcdDriver_get_i2c_bus(void);
    // Backlight only: LEDC PWM on the EN pin of the MT3608 boost (on = the duty cycle below, off = 0)
    void LcdDriver_set_backlight(bool on);
    // Duty cycle while on (per mille, 1000 = always on) and PWM frequency (0: unchanged). Any task.
    void LcdDriver_set_backlight_pwm(uint32_t permille, uint32_t freq_hz);
    void LcdDriver_get_backlight_pwm(uint32_t *permille, uint32_t *freq_hz);
    // Critical-battery deep sleep: PWM stopped, pin back to a GPIO driven low (the caller holds it)
    void LcdDriver_backlight_off_for_deep_sleep(void);
    // Full screen sleep (LVGL task only): LVGL rendering suspended, backlight off, ST7701 asleep (pixel clock kept).
    // A touch wakes it up (that touch is not passed to the UI).
    void LcdDriver_screen_sleep(bool sleep);
    bool LcdDriver_screen_is_asleep(void);
    // RGB output desync recovery (LVGL task, called periodically): after a desync seen by the detector, the panel is
    // initialised again (RGB transmission restarted from the first line, ST7701 settings sent again).
    void LcdDriver_resync_poll(void);
    // Test: changes the pixel clock while the panel runs (26 -> 1 -> 26 MHz), which desynchronises the RGB output
    void LcdDriver_test_desync(void);
    // Triple buffering since the last call: frames queued, frames replaced before being shown, pixels copied
    // to bring buffers up to date (thousands) and time spent (ms), full-buffer copies. LVGL task only.
    void LcdDriver_fb_stats(uint32_t *frames, uint32_t *dropped, uint32_t *sync_kpx, uint32_t *sync_ms,
                            uint32_t *full);

    // Full-screen video (VideoPlayer): pictures written straight into the frame buffers by the JPEG engine, LVGL not
    // drawing meanwhile. Pictures are rotated: LCD_VIDEO_W wide (UI height), up to LCD_VIDEO_H_MAX high (UI width).
    #define LCD_VIDEO_W 480
    #define LCD_VIDEO_H_MAX 800
    void LcdDriver_video_begin(void);            // LVGL task, nothing left to draw: black screen
    uint8_t *LcdDriver_video_buffer(int rows);   // Video task: where to write the next picture (centred, 64-byte aligned)
    void LcdDriver_video_show(void);             // Video task: shows it from the next scan
    void LcdDriver_video_end(void);              // LVGL task, video task finished: whole screen redrawn by LVGL

#endif // LCD_DRIVER_H
