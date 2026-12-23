#include "LcdDriver.h"

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/i2c_master.h"
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_io_additions.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_lcd_st7701.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "display/lv_display_private.h"   // disp->inv_areas (current frame, triple buffering)

#include <cinttypes>
#include <cstdlib>

// ESP32-S31 display: ER-TFT043A1-1 (ST7701S, 16-bit RGB) with CST3240 touch, backlight and screen sleep

static const char *TAG = "S31_LCD";
// Default 7-bit address (CST3240 Application Manual §4.1)
static constexpr uint16_t CST3240_I2C_ADDRESS = 0x5A;

// The ER-TFT043A1-1 panel is natively 480x800 (portrait, max 480 columns for the ST7701S).
// The SquareLine UI is 800x480 (SCREEN_WIDTH x SCREEN_HEIGHT): each area rendered by LVGL is rotated by the PPA
// (scale-rotate-mirror) directly into the frame buffer.
static constexpr int LCD_H_RES = 480;
static constexpr int LCD_V_RES = 800;
static constexpr size_t LCD_LINE_BYTES = LCD_H_RES * sizeof(uint16_t);
static constexpr size_t LCD_FB_BYTES = LCD_LINE_BYTES * LCD_V_RES;
// UI (x, y) -> frame buffer mapping: column = 479 - y, row = 799 - x
// (checked on the board with esp_lcd_panel_swap_xy + mirror(true, true)).
// The PPA rotation/mirror order is not documented: if the image is upside down (180°), swap PPA_MIRROR_X and
// PPA_MIRROR_Y.
static constexpr ppa_srm_rotation_angle_t PPA_ROTATION = PPA_SRM_ROTATION_ANGLE_90;
static constexpr bool PPA_MIRROR_X = true;
static constexpr bool PPA_MIRROR_Y = false;
// Touch calibration: raw CST3240 coordinates (x: 480 axis, y: 800 axis) at the UI corners. The direction of the
// axes (mirrors) is given by the order of the bounds. Measured with the console command touch cal (native range:
// x 0..479, y 799..0).
static constexpr int32_t RAW_TL_X = 5;   // Top-left corner of the UI
static constexpr int32_t RAW_TL_Y = 791;
static constexpr int32_t RAW_BR_X = 478; // Bottom-right corner of the UI
static constexpr int32_t RAW_BR_Y = 9;

// Vendor init sequence (ER-TFT043A1-1_Initialization_Program.txt).
// 36h (MADCTL) and 3Ah (COLMOD) are sent by esp_lcd_st7701 from rgb_ele_order (RGB -> 0x00) and bits_per_pixel
// (16 -> 0x50, RGB565 on D[20:16], D[13:8], D[4:0] wired on the base board). The vendor sends 3A 77 (24 bits), which
// does not match the 16-bit wiring. 29h (display on) is sent by esp_lcd_panel_disp_on_off().
static const st7701_lcd_init_cmd_t lcd_init_cmds[] = {
//  {cmd, { data }, data_size, delay_ms}
    {0xFF, "\x77\x01\x00\x00\x13", 5, 0},
    {0xEF, "\x08", 1, 0},
    {0xFF, "\x77\x01\x00\x00\x10", 5, 0},
    {0xC0, "\x63\x00", 2, 0},     // (0x63+1)*8 = 800 lines
    {0xC1, "\x0A\x0C", 2, 0},     // VBP 10, VFP 12
    {0xC2, "\x37\x08", 2, 0},
    {0xCC, "\x18", 1, 0},
    {0xC7, "\x04", 1, 0},
    {0xB0, "\x00\x08\x10\x0E\x11\x07\x08\x08\x08\x25\x04\x12\x0F\x2C\x30\x1F", 16, 0},
    {0xB1, "\x00\x11\x18\x0C\x10\x05\x07\x09\x08\x24\x04\x11\x10\x2B\x30\x1F", 16, 0},
    {0xFF, "\x77\x01\x00\x00\x11", 5, 0},
    {0xB0, "\x4D\x3C", 2, 0},
    {0xB2, "\x88", 1, 0},
    {0xB3, "\x80", 1, 0},
    {0xB5, "\x47", 1, 0},
    {0xB7, "\x8A", 1, 0},
    {0xB8, "\x32", 1, 0},
    {0xB9, "\x10\x13", 2, 0},
    {0xC0, "\x09", 1, 0},
    {0xC1, "\x78", 1, 0},
    {0xC2, "\x78", 1, 0},
    {0xD0, "\x88", 1, 100},
    {0xE0, "\x00\x00\x02", 3, 0},
    {0xE1, "\x04\x00\x00\x00\x05\x00\x00\x00\x00\x20\x20", 11, 0},
    {0xE2, "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00", 13, 0},
    {0xE3, "\x00\x00\x33\x00", 4, 0},
    {0xE4, "\x22\x00", 2, 0},
    {0xE5, "\x04\x34\xAA\xAA\x06\x34\xAA\xAA\x00\x00\x00\x00\x00\x00\x00\x00", 16, 0},
    {0xE6, "\x00\x00\x33\x00", 4, 0},
    {0xE7, "\x22\x00", 2, 0},
    {0xE8, "\x05\x34\xAA\xAA\x07\x34\xAA\xAA\x00\x00\x00\x00\x00\x00\x00\x00", 16, 0},
    {0xEB, "\x02\x00\x40\x40\x00\x00\x00", 7, 0},
    {0xEC, "\x00\x00", 2, 0},
    {0xED, "\xFA\x45\x0B\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xB0\x54\xAF", 16, 0},
    {0xEF, "\x10\x0D\x04\x08\x3F\x1F", 6, 0},
    {0xFF, "\x77\x01\x00\x00\x13", 5, 0},
    {0xE8, "\x00\x0E", 2, 0},
    {0xFF, "\x77\x01\x00\x00\x00", 5, 0},
    {0x11, "\x00", 0, 120},         // Sleep out
    {0xFF, "\x77\x01\x00\x00\x13", 5, 0},
    {0xE8, "\x00\x0C", 2, 10},
    {0xE8, "\x00\x00", 2, 0},
    {0xFF, "\x77\x01\x00\x00\x00", 5, 0},
};

static esp_lcd_panel_handle_t s_panel = nullptr;
static esp_lcd_panel_io_handle_t s_panel_io = nullptr;
static i2c_master_bus_handle_t s_touch_bus = nullptr;
static i2c_master_dev_handle_t s_touch_device = nullptr;
static ppa_client_handle_t s_ppa_srm = nullptr;
static uint8_t *s_frame_buffer = nullptr;   // Frame buffer written by the current frame
// Frame buffer area written by the PPA rotation in progress (one at a time: max_pending_trans_num = 1, and LVGL
// waits for flush_ready before the next flush)
static uint8_t *volatile s_flush_inval_addr = nullptr;
static volatile size_t s_flush_inval_size = 0;

// Triple buffering (against tearing). With one frame buffer, the PPA wrote each strip into the image being sent to
// the panel: half old, half new image on the screen. With 3, LVGL's frame is written into a buffer that is neither
// shown nor waiting to be shown; at its end, esp_lcd_panel_draw_bitmap(frame buffer) only queues it: the RGB driver
// switches buffers when the bounce buffer ISR starts a new scan (no copy, no tearing). Unlike 2 buffers, no wait
// for the switch: a third buffer is always free.
// LVGL only redraws the changed areas (partial mode): before drawing into a buffer, the areas changed since its
// image (dirty areas of the frames it missed) are copied by the PPA from the latest image, except those the new frame
// redraws entirely. LCD_NUM_FBS = 1: former single-buffer behaviour.
static constexpr int LCD_NUM_FBS = 3;
// Bounce buffer lines. 0 (since 2026-12-12): the LCD DMA (AXI GDMA, like the ESP32-P4) reads the PSRAM frame buffer
// itself. With 40 lines, an ISR on core 1 copied 40 lines every 800 us (46 MB/s of CPU copy) into 2 x 38 KB of internal
// SRAM, and any ISR delay over 800 us shifted the image for good (screen sleep, heavy rendering, flash writes at
// boot, console "cpu load"). Direct mode, measured with a camera watching the screen: 0 shift in 2 h of stress tests
// (navigation, buttons, sleep, Bluetooth reconnections and codec changes, console, uSD, reboots), even with the pixel
// clock changed on purpose (only a garbled frame while it changes); 77 KB of internal SRAM back.
static constexpr int LCD_BOUNCE_LINES = 0;
static uint8_t *s_fbs[LCD_NUM_FBS] = {};
static ppa_client_handle_t s_ppa_copy = nullptr;   // Blocking copies (sync, last strip): no LVGL callback
static volatile uint8_t s_scan_idx = 0;            // Buffer scanned by the RGB driver (updated by its ISR)
static volatile uint8_t s_queued_idx = 0;          // Last buffer given to the driver
static uint8_t s_draw_idx = 0;                     // Buffer of the frame being drawn
static uint32_t s_fb_frame[LCD_NUM_FBS] = {};      // Frame whose image each buffer holds (0: black at start)
static uint32_t s_frame = 0;                       // Last completed frame
static bool s_in_frame = false;

// Dirty areas of the last frames, in frame buffer coordinates (inclusive)
struct fb_rect_t { int16_t x1, y1, x2, y2; };
static constexpr int DIRTY_FRAMES = 4;
static constexpr int DIRTY_RECTS = 24;
struct frame_dirty_t { uint32_t frame; uint8_t count; bool full; fb_rect_t rect[DIRTY_RECTS]; };
static frame_dirty_t s_dirty[DIRTY_FRAMES] = {};

// Statistics (console "ui perf"), reset by LcdDriver_fb_stats
static uint32_t s_stat_frames = 0, s_stat_dropped = 0, s_stat_sync_us = 0, s_stat_full_sync = 0;
static uint64_t s_stat_sync_px = 0;

// End of a PPA rotation (DMA2D ISR, not in IRAM: CONFIG_DMA2D_ISR_IRAM_SAFE disabled)
static bool ppa_srm_done_cb(ppa_client_handle_t, ppa_event_data_t *, void *user_data)
{
    // The bounce buffer ISR reads the frame buffer through the cache: the lines written by the PPA are invalidated
    // so that it does not read old data cached during the transfer (measured: ~8 µs for 750 KB, no effect on the
    // bounce buffer ISR). esp_cache_msync M2C is usable in an ISR (spinlock; its mutex is only taken in task context).
    esp_cache_msync(s_flush_inval_addr, s_flush_inval_size, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    lv_display_flush_ready(static_cast<lv_display_t *>(user_data));
    return false;
}

// Desync detector of the RGB output. When the bounce buffer ISR misses DMA EOF events (blocked for more than one
// 40-line buffer, 800 us), its copy position no longer matches the line the DMA sends: the image stays shifted by a
// multiple of 40 panel lines (a horizontal wrap of the landscape image), for good: on the S31 the IDF driver has no
// restart path (esp_lcd_rgb_panel_restart and the VSYNC resync are ESP32-S3 only). Seen by the user 2026-12-11.
// Detection: time from the LCD's VSYNC interrupt to the ISR's end of frame (frame buffer wrap). Constant while in
// sync; it jumps by a multiple of 800 us on a desync. Logged once a second by rgb_watch_cb, which also asks
// LcdDriver_resync_poll (LVGL task) to restart the panel.
static constexpr int32_t RGB_LINE_NS = 20000;         // 520 PCLK at 26 MHz
static volatile int64_t s_vsync_us = 0;
static volatile int32_t s_frame_us = 16520;          // VSYNC period, measured
static volatile int32_t s_phase_us = -1;             // Accepted phase
static volatile int32_t s_cand_us = 0;               // Candidate new phase
static volatile uint8_t s_cand_n = 0;
static volatile uint32_t s_desyncs = 0;
static volatile uint32_t s_resyncs = 0;
static volatile int32_t s_shift_us = 0;              // Last jump
static volatile bool s_resync_req = false;           // Desync seen: LcdDriver_resync_poll restarts the panel
static volatile int64_t s_settle_until_us = 0;       // After a restart: phase not checked until then

static IRAM_ATTR bool rgb_vsync_cb(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *)
{
    const int64_t now = esp_timer_get_time();
    const int64_t period = now - s_vsync_us;
    if (period > 10000 && period < 25000) s_frame_us = (int32_t)period;
    s_vsync_us = now;
    return false;
}

// Circular distance between two phases within one frame
static IRAM_ATTR int32_t phase_dist(int32_t a, int32_t b)
{
    int32_t d = (a - b) % s_frame_us;
    if (d < 0) d += s_frame_us;
    if (d > s_frame_us / 2) d -= s_frame_us;
    return d;
}

static IRAM_ATTR void rgb_phase_check(void)
{
    if (s_vsync_us == 0) return;
    if (esp_timer_get_time() < s_settle_until_us) {   // Restart just done: new reference afterwards
        s_phase_us = -1;
        s_cand_n = 0;
        return;
    }
    const int32_t phase = (int32_t)((esp_timer_get_time() - s_vsync_us) % s_frame_us);
    if (s_phase_us < 0) {
        s_phase_us = phase;
    } else if (abs(phase_dist(phase, s_phase_us)) < 700) {
        // Follows the ISR latency changes. A real desync moves the phase by whole bounce buffers (40 lines, 800 us);
        // jumps of about 400 us held for 3 frames were seen while playing: latency, not a shifted image.
        s_phase_us = phase;
        s_cand_n = 0;
    } else if (s_cand_n != 0 && abs(phase_dist(phase, s_cand_us)) <= 400) {
        s_cand_n = s_cand_n + 1;
        if (s_cand_n >= 5) {   // New phase kept for 5 frames: desync
            s_shift_us = phase_dist(phase, s_phase_us);
            s_phase_us = phase;
            s_cand_n = 0;
            s_desyncs = s_desyncs + 1;
        }
    } else {
        s_cand_us = phase;
        s_cand_n = 1;
    }
}

static void rgb_watch_cb(void *)
{
    static uint32_t seen = 0;
    const uint32_t n = s_desyncs;
    if (n == seen) return;
    seen = n;
    s_resync_req = true;
    const int32_t lines = s_shift_us * 1000 / RGB_LINE_NS;
    ESP_LOGW(TAG, "Écran désynchronisé (%" PRIu32 "e fois) : saut de %" PRId32 " us, environ %" PRId32 " lignes", n,
             s_shift_us, lines);
}

// RGB driver ISR (end of a frame buffer: DMA link switch, or bounce buffer wrap with bounce buffers): a new scan starts
// with the last queued buffer, the previous one is free
static IRAM_ATTR bool rgb_frame_buf_complete_cb(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *)
{
    s_scan_idx = s_queued_idx;
    rgb_phase_check();
    return false;
}

// Touch read statistics (console "touch stats"): written by the LVGL task only, read by the console (approximate)
static uint32_t s_ts_reads, s_ts_i2c_err, s_ts_pressed_reads, s_ts_presses, s_ts_gap_max_ms, s_ts_gaps_50ms;
static uint32_t s_ts_press_min_ms = UINT32_MAX, s_ts_read_max_us, s_ts_bad_frame;
static int64_t s_ts_start_us;

static esp_err_t cst3240_read_reg(uint16_t reg, uint8_t *data, size_t size)
{
    const uint8_t address[] = {
        static_cast<uint8_t>(reg >> 8),
        static_cast<uint8_t>(reg & 0xFF),
    };
    return i2c_master_transmit_receive(s_touch_device, address, sizeof(address), data, size, 100);
}

// Synchronisation command to send after each coordinate read (manual §4.1: 0xD000AB)
static esp_err_t cst3240_acknowledge(void)
{
    const uint8_t ack[] = {0xD0, 0x00, 0xAB};
    return i2c_master_transmit(s_touch_device, ack, sizeof(ack), 100);
}

// Reads the 1st finger in native touch coordinates (expected x: 0..479, y: 0..799, not verified)
static bool cst3240_read_raw(int16_t *x, int16_t *y)
{
    uint8_t data[7] = {};
    if (cst3240_read_reg(0xD000, data, sizeof(data)) != ESP_OK) {
        s_ts_i2c_err++;
        return false;
    }
    cst3240_acknowledge();
    if (data[6] != 0xAB) s_ts_bad_frame++;

    // data[6] is always 0xAB, data[5] bits 3..0 = number of fingers, data[0] bits 3..0 = 0x06 when pressed
    if (data[6] != 0xAB || (data[5] & 0x0F) == 0 || (data[0] & 0x0F) != 0x06) {
        return false;
    }
    *x = static_cast<int16_t>((data[1] << 4) | (data[3] >> 4));
    *y = static_cast<int16_t>((data[2] << 4) | (data[3] & 0x0F));
    return true;
}

// Converts to UI coordinates (800x480)
static bool cst3240_raw_to_ui(int16_t raw_x, int16_t raw_y, int16_t *x, int16_t *y)
{
    if (raw_x < 0 || raw_x >= LCD_H_RES || raw_y < 0 || raw_y >= LCD_V_RES) {
        return false;
    }
    // The 800 axis of the touch (y) gives the UI x, the 480 axis (x) gives the UI y
    int32_t ui_x = ((int32_t)(raw_y - RAW_TL_Y) * (SCREEN_WIDTH - 1)) / (RAW_BR_Y - RAW_TL_Y);
    int32_t ui_y = ((int32_t)(raw_x - RAW_TL_X) * (SCREEN_HEIGHT - 1)) / (RAW_BR_X - RAW_TL_X);

    // Screen bounds (a touch beyond the calibrated corners stays on the edge)
    if (ui_x < 0) ui_x = 0;
    if (ui_x >= SCREEN_WIDTH) ui_x = SCREEN_WIDTH - 1;
    if (ui_y < 0) ui_y = 0;
    if (ui_y >= SCREEN_HEIGHT) ui_y = SCREEN_HEIGHT - 1;

    *x = static_cast<int16_t>(ui_x);
    *y = static_cast<int16_t>(ui_y);
    return true;
}

static bool cst3240_read_point(int16_t *x, int16_t *y)
{
    int16_t raw_x = 0;
    int16_t raw_y = 0;
    return cst3240_read_raw(&raw_x, &raw_y) && cst3240_raw_to_ui(raw_x, raw_y, x, y);
}

static esp_err_t cst3240_init(void)
{
    gpio_config_t reset_gpio = {};
    reset_gpio.pin_bit_mask = 1ULL << TOUCH_RST;
    reset_gpio.mode = GPIO_MODE_OUTPUT;
    reset_gpio.pull_up_en = GPIO_PULLUP_DISABLE;
    reset_gpio.pull_down_en = GPIO_PULLDOWN_DISABLE;
    reset_gpio.intr_type = GPIO_INTR_DISABLE;
    ESP_RETURN_ON_ERROR(gpio_config(&reset_gpio), TAG, "touch reset GPIO config failed");

    gpio_config_t interrupt_gpio = {};
    interrupt_gpio.pin_bit_mask = 1ULL << TOUCH_INT;
    interrupt_gpio.mode = GPIO_MODE_INPUT;
    interrupt_gpio.pull_up_en = GPIO_PULLUP_DISABLE;
    interrupt_gpio.pull_down_en = GPIO_PULLDOWN_DISABLE;
    interrupt_gpio.intr_type = GPIO_INTR_DISABLE;
    ESP_RETURN_ON_ERROR(gpio_config(&interrupt_gpio), TAG, "touch interrupt GPIO config failed");

    ESP_RETURN_ON_ERROR(gpio_set_level(static_cast<gpio_num_t>(TOUCH_RST), 1), TAG, "touch reset high failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(gpio_set_level(static_cast<gpio_num_t>(TOUCH_RST), 0), TAG, "touch reset low failed");
    vTaskDelay(pdMS_TO_TICKS(1));
    ESP_RETURN_ON_ERROR(gpio_set_level(static_cast<gpio_num_t>(TOUCH_RST), 1), TAG, "touch reset release failed");
    vTaskDelay(pdMS_TO_TICKS(400));

    // I2C1 bus of the base board: CST3240 touch and MAX17055 battery gauge (LcdDriver_get_i2c_bus)
    i2c_master_bus_config_t bus_config = {};
    bus_config.i2c_port = -1;
    bus_config.sda_io_num = static_cast<gpio_num_t>(TOUCH_SDA);
    bus_config.scl_io_num = static_cast<gpio_num_t>(TOUCH_SCL);
    bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_config.glitch_ignore_cnt = 7;
    bus_config.flags.enable_internal_pullup = true;
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_config, &s_touch_bus), TAG, "touch I2C bus init failed");

    i2c_device_config_t device_config = {};
    device_config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    device_config.device_address = CST3240_I2C_ADDRESS;
    device_config.scl_speed_hz = 400000;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_touch_bus, &device_config, &s_touch_device), TAG, "touch I2C device add failed");

    // Normal mode, required to read valid coordinates (manual §4.1: 0xD109)
    const uint8_t normal_mode[] = {0xD1, 0x09};
    const esp_err_t error = i2c_master_transmit(s_touch_device, normal_mode, sizeof(normal_mode), 100);
    if (error != ESP_OK) {
        ESP_LOGW(TAG, "CST3240 ne répond pas à l'adresse 0x%02X: %s", CST3240_I2C_ADDRESS, esp_err_to_name(error));
    }
    return ESP_OK;
}

i2c_master_bus_handle_t LcdDriver_get_i2c_bus(void)
{
    return s_touch_bus;
}

// ============================================================================
// Backlight: LCD_BACKLIGHT_EN -> EN of the MT3608 boost (base board, U7) that feeds the panel LEDs (LEDA) with a
// fixed 14.5 V (R16 732k / R17 31.6k), without a current regulator. Dimming = PWM of that EN pin by the LEDC: each
// low period stops the converter (its output falls back to VIN through the diode, below the LED string voltage),
// each high period restarts it (internal soft start, duration not given by the MT3608 datasheet). The response of the
// brightness to the duty cycle and the frequency is measured, not assumed (console "bl pwm").
// ============================================================================
static constexpr ledc_mode_t BL_MODE = LEDC_LOW_SPEED_MODE;
static constexpr ledc_timer_t BL_TIMER = LEDC_TIMER_0;
static constexpr ledc_channel_t BL_CHANNEL = LEDC_CHANNEL_0;
static constexpr ledc_timer_bit_t BL_BITS = LEDC_TIMER_10_BIT;
static constexpr uint32_t BL_FULL = 1u << 10;            // Duty = BL_FULL: output always high
static uint32_t s_bl_freq = 25000;                       // Above the audio band
static uint32_t s_bl_permille = 1000;                    // Duty cycle while on
static bool s_bl_on = true;

static void backlight_apply(void)
{
    const uint32_t duty = s_bl_on ? (s_bl_permille * BL_FULL + 500) / 1000 : 0;
    ledc_set_duty(BL_MODE, BL_CHANNEL, duty);
    ledc_update_duty(BL_MODE, BL_CHANNEL);
}

static esp_err_t backlight_init(void)
{
    ledc_timer_config_t t = {};
    t.speed_mode = BL_MODE;
    t.duty_resolution = BL_BITS;
    t.timer_num = BL_TIMER;
    t.freq_hz = s_bl_freq;
    t.clk_cfg = LEDC_AUTO_CLK;
    ESP_RETURN_ON_ERROR(ledc_timer_config(&t), TAG, "LEDC timer");
    ledc_channel_config_t c = {};
    c.gpio_num = LCD_BACKLIGHT_EN;
    c.speed_mode = BL_MODE;
    c.channel = BL_CHANNEL;
    c.timer_sel = BL_TIMER;
    c.duty = BL_FULL;   // On at full brightness
    c.hpoint = 0;
    return ledc_channel_config(&c);
}

esp_err_t LcdDriver_init(void)
{
    spi_line_config_t line_config = {};
    line_config.cs_io_type = IO_TYPE_GPIO;
    line_config.cs_gpio_num = LCD_SPI_CS;
    line_config.scl_io_type = IO_TYPE_GPIO;
    line_config.scl_gpio_num = LCD_SPI_SCL;
    line_config.sda_io_type = IO_TYPE_GPIO;
    line_config.sda_gpio_num = LCD_SPI_SDA;

    const esp_lcd_panel_io_3wire_spi_config_t io_config = ST7701_PANEL_IO_3WIRE_SPI_CONFIG(line_config, 0);
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_3wire_spi(&io_config, &s_panel_io), TAG, "ST7701 panel IO init failed");

    esp_lcd_rgb_panel_config_t rgb_config = {};
    rgb_config.clk_src = LCD_CLK_SRC_DEFAULT;
    rgb_config.data_width = 16;
    rgb_config.in_color_format = LCD_COLOR_FMT_RGB565;
    rgb_config.out_color_format = LCD_COLOR_FMT_RGB565;
    // PSRAM frame buffers (768 KB each): see LCD_NUM_FBS (triple buffering)
    rgb_config.num_fbs = LCD_NUM_FBS;
    // LCD_BOUNCE_LINES = 0: no bounce buffer (see there). History of the ESP-IDF "bounce buffer" mode: the LCD DMA read
    // 2 small buffers in internal SRAM, filled from the PSRAM frame buffer by an ISR; 10 lines (200 µs) were not
    // enough when the PPA occupied the PSRAM (shifted content), 40 lines (800 µs) still shifted now and then.
    rgb_config.bounce_buffer_size_px = LCD_BOUNCE_LINES * LCD_H_RES;
    // Each 38 KB copy goes through the L1 cache (64 KB) and evicted LVGL's data (slower rendering): the driver
    // invalidates the lines read after the copy. Safe here: only the PPA (DMA) writes the frame buffer, the CPU never
    // has modified data of it in the cache.
    rgb_config.flags.bb_invalidate_cache = LCD_BOUNCE_LINES != 0;
    rgb_config.hsync_gpio_num = static_cast<gpio_num_t>(RGB_HSYNC);
    rgb_config.vsync_gpio_num = static_cast<gpio_num_t>(RGB_VSYNC);
    rgb_config.de_gpio_num = static_cast<gpio_num_t>(RGB_DE);
    rgb_config.pclk_gpio_num = static_cast<gpio_num_t>(RGB_PCLK);
    const gpio_num_t rgb_data_pins[16] = {
        static_cast<gpio_num_t>(RGB_DATA0), static_cast<gpio_num_t>(RGB_DATA1),
        static_cast<gpio_num_t>(RGB_DATA2), static_cast<gpio_num_t>(RGB_DATA3),
        static_cast<gpio_num_t>(RGB_DATA4), static_cast<gpio_num_t>(RGB_DATA5),
        static_cast<gpio_num_t>(RGB_DATA6), static_cast<gpio_num_t>(RGB_DATA7),
        static_cast<gpio_num_t>(RGB_DATA8), static_cast<gpio_num_t>(RGB_DATA9),
        static_cast<gpio_num_t>(RGB_DATA10), static_cast<gpio_num_t>(RGB_DATA11),
        static_cast<gpio_num_t>(RGB_DATA12), static_cast<gpio_num_t>(RGB_DATA13),
        static_cast<gpio_num_t>(RGB_DATA14), static_cast<gpio_num_t>(RGB_DATA15),
    };
    for (size_t i = 0; i < 16; i++) {
        rgb_config.data_gpio_nums[i] = rgb_data_pins[i];
    }
    // No DISP pin: otherwise {} sets it to 0 (= TOUCH_SDA). Display on goes through command 29h.
    rgb_config.disp_gpio_num = GPIO_NUM_NC;
    // 26 MHz / (520 x 826) = 60 Hz
    rgb_config.timings.pclk_hz = 26 * 1000 * 1000;
    rgb_config.timings.h_res = LCD_H_RES;
    rgb_config.timings.v_res = LCD_V_RES;
    rgb_config.timings.hsync_pulse_width = 10;
    rgb_config.timings.hsync_back_porch = 10;
    rgb_config.timings.hsync_front_porch = 20;
    // ST7701S: V back porch = Tvs + Tvbp, matching C1h (VBP 10, VFP 12)
    rgb_config.timings.vsync_pulse_width = 4;
    rgb_config.timings.vsync_back_porch = 6;
    rgb_config.timings.vsync_front_porch = 12;
    // The ST7701S reads the data on the rising edge of PCLK (C3h DP=0): the ESP must change them on the falling
    // edge so that they are stable on the rising edge.
    rgb_config.timings.flags.pclk_active_neg = true;
    rgb_config.flags.fb_in_psram = true;

    st7701_vendor_config_t vendor_config = {};
    vendor_config.rgb_config = &rgb_config;
    vendor_config.init_cmds = lcd_init_cmds;
    vendor_config.init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]);

    esp_lcd_panel_dev_config_t panel_config = {};
    panel_config.reset_gpio_num = static_cast<gpio_num_t>(LCD_RST);
    // RGB and not BGR (the vendor's 0x08, meant for its 24-bit wiring): with BGR, red and blue were swapped on this
    // RGB565 wiring (LVGL blue #2196F3 shown orange, seen 2026-11-06)
    panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panel_config.bits_per_pixel = 16;
    panel_config.vendor_config = &vendor_config;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7701(s_panel_io, &panel_config, &s_panel), TAG, "ST7701 panel create failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "ST7701 reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "ST7701 init failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), TAG, "ST7701 display enable failed");

    // 800x480 landscape on the 480x800 portrait panel: the PPA writes directly into the frame buffer (see
    // my_flush_cb), instead of the CPU copy of esp_lcd_panel_draw_bitmap with swap_xy.
    void *fb[3] = {};
    ESP_RETURN_ON_ERROR(esp_lcd_rgb_panel_get_frame_buffer(s_panel, LCD_NUM_FBS, &fb[0], &fb[1], &fb[2]), TAG,
                        "RGB frame buffer get failed");
    for (int i = 0; i < LCD_NUM_FBS; i++) s_fbs[i] = static_cast<uint8_t *>(fb[i]);
    s_frame_buffer = s_fbs[0];   // Shown first (driver index 0)
    ppa_client_config_t ppa_config = {};
    ppa_config.oper_type = PPA_OPERATION_SRM;
    ppa_config.max_pending_trans_num = 1;
    ESP_RETURN_ON_ERROR(ppa_register_client(&ppa_config, &s_ppa_srm), TAG, "PPA SRM client failed");
    if (LCD_NUM_FBS > 1) {
        ESP_RETURN_ON_ERROR(ppa_register_client(&ppa_config, &s_ppa_copy), TAG, "PPA copy client failed");
        esp_lcd_rgb_panel_event_callbacks_t rgb_cbs = {};
        rgb_cbs.on_frame_buf_complete = rgb_frame_buf_complete_cb;
        rgb_cbs.on_vsync = rgb_vsync_cb;
        ESP_RETURN_ON_ERROR(esp_lcd_rgb_panel_register_event_callbacks(s_panel, &rgb_cbs, nullptr), TAG,
                            "RGB callbacks failed");
    }
    ppa_event_callbacks_t ppa_cbs = {};
    ppa_cbs.on_trans_done = ppa_srm_done_cb;
    ESP_RETURN_ON_ERROR(ppa_client_register_event_callbacks(s_ppa_srm, &ppa_cbs), TAG, "PPA SRM callback failed");

    {
        esp_timer_handle_t resync = nullptr;
        esp_timer_create_args_t args = {};
        args.callback = rgb_watch_cb;
        args.name = "rgb_watch";
        ESP_RETURN_ON_ERROR(esp_timer_create(&args, &resync), TAG, "RGB watch timer failed");
        ESP_RETURN_ON_ERROR(esp_timer_start_periodic(resync, 1000 * 1000), TAG, "RGB watch timer failed");
    }

    gpio_hold_dis(static_cast<gpio_num_t>(LCD_BACKLIGHT_EN));   // Held low by the critical-battery deep sleep
    ESP_RETURN_ON_ERROR(backlight_init(), TAG, "backlight PWM failed");

    return cst3240_init();
}

// UI area (800x480) -> frame buffer rectangle (480x800): column = 479 - y, row = 799 - x
static fb_rect_t ui_to_fb(const lv_area_t *a)
{
    return { static_cast<int16_t>(LCD_H_RES - 1 - a->y2), static_cast<int16_t>(LCD_V_RES - 1 - a->x2),
             static_cast<int16_t>(LCD_H_RES - 1 - a->y1), static_cast<int16_t>(LCD_V_RES - 1 - a->x1) };
}

static bool rect_contains(const fb_rect_t &outer, const fb_rect_t &inner)
{
    return inner.x1 >= outer.x1 && inner.x2 <= outer.x2 && inner.y1 >= outer.y1 && inner.y2 <= outer.y2;
}

// Blocking PPA copy of a rectangle between two frame buffers (same position)
static void fb_copy(uint8_t *dst, const uint8_t *src, const fb_rect_t &r)
{
    ppa_srm_oper_config_t srm = {};
    srm.in.buffer = src;
    srm.in.pic_w = LCD_H_RES;
    srm.in.pic_h = LCD_V_RES;
    srm.in.block_w = r.x2 - r.x1 + 1;
    srm.in.block_h = r.y2 - r.y1 + 1;
    srm.in.block_offset_x = r.x1;
    srm.in.block_offset_y = r.y1;
    srm.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    srm.out.buffer = dst;
    srm.out.buffer_size = LCD_FB_BYTES;
    srm.out.pic_w = LCD_H_RES;
    srm.out.pic_h = LCD_V_RES;
    srm.out.block_offset_x = r.x1;
    srm.out.block_offset_y = r.y1;
    srm.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    srm.rotation_angle = PPA_SRM_ROTATION_ANGLE_0;
    srm.scale_x = 1.0f;
    srm.scale_y = 1.0f;
    srm.mode = PPA_TRANS_MODE_BLOCKING;
    const esp_err_t error = ppa_do_scale_rotate_mirror(s_ppa_copy, &srm);
    if (error != ESP_OK) ESP_LOGE(TAG, "PPA copy failed: %s", esp_err_to_name(error));
    s_stat_sync_px += static_cast<uint64_t>(srm.in.block_w) * srm.in.block_h;
}

// First strip of a frame: buffer chosen (neither scanned nor queued, the most recent image), then brought up to date
// with the latest image, except the areas this frame redraws entirely
static void frame_begin(lv_display_t *disp)
{
    const uint8_t scan = s_scan_idx, queued = s_queued_idx;
    int best = -1;
    for (int i = 0; i < LCD_NUM_FBS; i++) {
        if (i == scan || i == queued) continue;
        if (best < 0 || s_fb_frame[i] > s_fb_frame[best]) best = i;
    }
    s_draw_idx = static_cast<uint8_t>(best);
    s_frame_buffer = s_fbs[best];

    const uint32_t frame = s_frame + 1;
    frame_dirty_t &cur = s_dirty[frame % DIRTY_FRAMES];
    cur.frame = frame;
    cur.count = 0;
    cur.full = false;

    // Areas changed since this buffer's image: dirty areas of the frames it missed
    const uint32_t from = s_fb_frame[best] + 1;
    if (from > s_frame) return;
    const int64_t t0 = esp_timer_get_time();
    const uint8_t *src = s_fbs[queued];   // Latest image (frame s_frame)
    bool full = (s_frame - from + 1) > DIRTY_FRAMES - 1;   // History too short (the current frame uses one slot)
    static fb_rect_t todo[DIRTY_RECTS * (DIRTY_FRAMES - 1)];
    int n = 0;
    for (uint32_t f = from; f <= s_frame && !full; f++) {
        const frame_dirty_t &d = s_dirty[f % DIRTY_FRAMES];
        if (d.frame != f || d.full) {
            full = true;
            break;
        }
        for (int k = 0; k < d.count; k++) {
            const fb_rect_t &r = d.rect[k];
            bool skip = false;
            // Redrawn entirely by this frame (areas not merged into another one)
            for (uint32_t i = 0; i < disp->inv_p && !skip; i++) {
                if (!disp->inv_area_joined[i] && rect_contains(ui_to_fb(&disp->inv_areas[i]), r)) skip = true;
            }
            for (int j = 0; j < n && !skip; j++) {
                if (rect_contains(todo[j], r)) skip = true;
            }
            if (!skip) todo[n++] = r;
        }
    }
    if (full) {
        s_stat_full_sync++;
        fb_copy(s_frame_buffer, src, {0, 0, LCD_H_RES - 1, LCD_V_RES - 1});
    } else {
        for (int j = 0; j < n; j++) fb_copy(s_frame_buffer, src, todo[j]);
    }
    s_stat_sync_us += static_cast<uint32_t>(esp_timer_get_time() - t0);
}

// Dirty area of the current frame (strips of one area are merged: same rows, adjacent columns)
static void frame_add_dirty(const lv_area_t *area)
{
    frame_dirty_t &cur = s_dirty[(s_frame + 1) % DIRTY_FRAMES];
    if (cur.full) return;
    const fb_rect_t r = ui_to_fb(area);
    if (cur.count > 0) {
        fb_rect_t &last = cur.rect[cur.count - 1];
        if (last.y1 == r.y1 && last.y2 == r.y2 && (r.x2 + 1 == last.x1 || last.x2 + 1 == r.x1)) {
            if (r.x1 < last.x1) last.x1 = r.x1;
            if (r.x2 > last.x2) last.x2 = r.x2;
            return;
        }
    }
    if (cur.count >= DIRTY_RECTS) {
        cur.full = true;
        return;
    }
    cur.rect[cur.count++] = r;
}

// Last strip written: the buffer is queued, the RGB driver shows it from its next scan
static void frame_end(void)
{
    s_frame++;
    s_fb_frame[s_draw_idx] = s_frame;
    // The bounce buffer ISR reads through the cache: lines of this buffer cached when it was last shown are dropped
    esp_cache_msync(s_frame_buffer, LCD_FB_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    if (s_queued_idx != s_scan_idx) s_stat_dropped++;   // The previous frame was never shown (replaced)
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_H_RES, LCD_V_RES, s_frame_buffer);   // Switch only, no copy
    s_queued_idx = s_draw_idx;   // After the call: see rgb_frame_buf_complete_cb
    s_stat_frames++;
}

void LcdDriver_fb_stats(uint32_t *frames, uint32_t *dropped, uint32_t *sync_kpx, uint32_t *sync_ms, uint32_t *full)
{
    *frames = s_stat_frames;
    *dropped = s_stat_dropped;
    *sync_kpx = static_cast<uint32_t>(s_stat_sync_px / 1000);
    *sync_ms = s_stat_sync_us / 1000;
    *full = s_stat_full_sync;
    s_stat_frames = s_stat_dropped = s_stat_sync_us = s_stat_full_sync = 0;
    s_stat_sync_px = 0;
}

// Full-screen video: see LcdDriver.h. Same buffer rotation as LVGL's frames (neither scanned nor queued), without the
// copy of the missed areas: each picture covers the whole video area and the rest is black in the 3 buffers.
void LcdDriver_video_begin(void)
{
    static_assert(LCD_NUM_FBS == 3 && LCD_VIDEO_W == LCD_H_RES && LCD_VIDEO_H_MAX == LCD_V_RES);
    lv_display_enable_invalidation(lv_display_get_default(), false);
    for (uint8_t *fb : s_fbs) {
        memset(fb, 0, LCD_FB_BYTES);
        esp_cache_msync(fb, LCD_FB_BYTES, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }
}

uint8_t *LcdDriver_video_buffer(int rows)
{
    const uint8_t scan = s_scan_idx, queued = s_queued_idx;
    for (uint8_t i = 0; i < LCD_NUM_FBS; i++) {
        if (i != scan && i != queued) s_draw_idx = i;
    }
    return s_fbs[s_draw_idx] + (LCD_V_RES - rows) / 2 * LCD_LINE_BYTES;
}

void LcdDriver_video_show(void)
{
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_H_RES, LCD_V_RES, s_fbs[s_draw_idx]);   // Switch only, no copy
    s_queued_idx = s_draw_idx;
}

void LcdDriver_video_end(void)
{
    // Next LVGL frame: the whole screen, so no buffer has older areas to catch up
    for (uint32_t &f : s_fb_frame) f = s_frame;
    lv_display_t *disp = lv_display_get_default();
    lv_display_enable_invalidation(disp, true);
    lv_obj_invalidate(lv_screen_active());
}

void my_flush_cb(void *display, const void *area, uint8_t *pixels)
{
    const lv_area_t *flush_area = static_cast<const lv_area_t *>(area);
    const uint32_t width = lv_area_get_width(flush_area);
    const uint32_t height = lv_area_get_height(flush_area);
    lv_display_t *disp = static_cast<lv_display_t *>(display);
    const bool triple = (LCD_NUM_FBS > 1);
    const bool last = triple && lv_display_flush_is_last(disp);
    if (triple) {
        if (!s_in_frame) {
            frame_begin(disp);
            s_in_frame = true;
        }
        frame_add_dirty(flush_area);
    }

    // UI area (x1..x2, y1..y2) -> frame buffer: columns 479-y2..479-y1, rows 799-x2..799-x1
    ppa_srm_oper_config_t srm = {};
    srm.in.buffer = pixels;
    srm.in.pic_w = width;
    srm.in.pic_h = height;
    srm.in.block_w = width;
    srm.in.block_h = height;
    srm.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    srm.out.buffer = s_frame_buffer;
    srm.out.buffer_size = LCD_FB_BYTES;
    srm.out.pic_w = LCD_H_RES;
    srm.out.pic_h = LCD_V_RES;
    srm.out.block_offset_x = LCD_H_RES - 1 - flush_area->y2;
    srm.out.block_offset_y = LCD_V_RES - 1 - flush_area->x2;
    srm.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    srm.rotation_angle = PPA_ROTATION;
    srm.scale_x = 1.0f;
    srm.scale_y = 1.0f;
    srm.mirror_x = PPA_MIRROR_X;
    srm.mirror_y = PPA_MIRROR_Y;
    // Non-blocking: LVGL renders the next strip in the other buffer during the rotation; ppa_srm_done_cb (ISR)
    // releases this buffer at the end of the transfer.
    srm.mode = PPA_TRANS_MODE_NON_BLOCKING;
    srm.user_data = display;
    if (last) {
        // Last strip of the frame: blocking (LVGL waits for it anyway with one draw buffer), then the buffer is queued
        srm.mode = PPA_TRANS_MODE_BLOCKING;
        srm.user_data = nullptr;   // Required by the PPA in blocking mode
        const esp_err_t error = ppa_do_scale_rotate_mirror(s_ppa_copy, &srm);
        if (error != ESP_OK) ESP_LOGE(TAG, "LCD flush failed: %s", esp_err_to_name(error));
        frame_end();
        s_in_frame = false;
        lv_display_flush_ready(disp);
        return;
    }
    s_flush_inval_addr = s_frame_buffer + srm.out.block_offset_y * LCD_LINE_BYTES;
    s_flush_inval_size = width * LCD_LINE_BYTES;
    const esp_err_t error = ppa_do_scale_rotate_mirror(s_ppa_srm, &srm);
    if (error != ESP_OK) {
        ESP_LOGE(TAG, "LCD flush failed: %s", esp_err_to_name(error));
        lv_display_flush_ready(disp);
    }
}

static bool s_screen_asleep = false;
static bool s_wake_touch = false;   // Touch that woke the screen up: ignored until released

void LcdDriver_set_backlight(bool on)
{
    s_bl_on = on;
    backlight_apply();
}

void LcdDriver_set_backlight_pwm(uint32_t permille, uint32_t freq_hz)
{
    if (freq_hz != 0 && freq_hz != s_bl_freq) {
        const esp_err_t err = ledc_set_freq(BL_MODE, BL_TIMER, freq_hz);
        if (err == ESP_OK) s_bl_freq = freq_hz;
        else ESP_LOGW(TAG, "Fréquence du rétroéclairage %" PRIu32 " Hz refusée : %s", freq_hz, esp_err_to_name(err));
    }
    s_bl_permille = permille > 1000 ? 1000 : permille;
    backlight_apply();
}

void LcdDriver_get_backlight_pwm(uint32_t *permille, uint32_t *freq_hz)
{
    *permille = s_bl_permille;
    *freq_hz = s_bl_freq;
}

void LcdDriver_backlight_off_for_deep_sleep(void)
{
    // The LEDC stops in deep sleep: back to a plain GPIO driven low, held by the caller
    ledc_stop(BL_MODE, BL_CHANNEL, 0);
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << LCD_BACKLIGHT_EN;
    io.mode = GPIO_MODE_OUTPUT;
    gpio_config(&io);
    gpio_set_level(static_cast<gpio_num_t>(LCD_BACKLIGHT_EN), 0);
}

bool LcdDriver_screen_is_asleep(void)
{
    return s_screen_asleep;
}

// Screen sleep (LVGL task only): LVGL no longer redraws anything, backlight off, ST7701 in DISPOFF + SLPIN (its RGB
// input is then ignored). Wake-up in the reverse order.
// The pixel clock is NOT changed (it used to drop to 1 MHz while asleep): on the S31, esp_lcd_rgb_panel_set_pclk while
// the panel runs desynchronised the bounce buffers at each sleep and each wake-up (detector: jumps of about 90 lines,
// 2026-12-11, console "bl cycle"), and the IDF driver has no restart path on this target to recover.
void LcdDriver_screen_sleep(bool sleep)
{
    if (sleep == s_screen_asleep) return;
    lv_display_t *disp = lv_display_get_default();
    if (sleep) {
        lv_display_enable_invalidation(disp, false);
        LcdDriver_set_backlight(false);
        esp_lcd_panel_disp_on_off(s_panel, false);                          // 28h DISPOFF
        esp_lcd_panel_io_tx_param(s_panel_io, LCD_CMD_SLPIN, NULL, 0);      // 10h
    } else {
        esp_lcd_panel_io_tx_param(s_panel_io, LCD_CMD_SLPOUT, NULL, 0);     // 11h, 120 ms before other commands
        vTaskDelay(pdMS_TO_TICKS(120));
        esp_lcd_panel_disp_on_off(s_panel, true);                           // 29h DISPON
        lv_display_enable_invalidation(disp, true);
        lv_obj_invalidate(lv_screen_active());                             // Whole screen redrawn
        LcdDriver_set_backlight(true);
        lv_display_trigger_activity(disp);                                 // Restarts a full timeout
    }
    s_screen_asleep = sleep;
}

// Recovery: esp_lcd_panel_init again. On the S31 the IDF RGB driver has no restart path, but its init restarts the
// transmission (LCD and DMA reset, bounce position and EOF count back to 0, both bounce buffers filled again, DMA and
// LCD started). The ST7701 wrapper first sends its command list again (register settings and sleep out, no reset):
// about 150 ms, the image may blink once.
void LcdDriver_resync_poll(void)
{
    static int64_t last_us = -10000000;
    if (!s_resync_req || s_screen_asleep) return;
    if (esp_timer_get_time() - last_us < 10000000) return;   // At most once every 10 s (never a blinking loop)
    s_resync_req = false;
    s_resyncs = s_resyncs + 1;
    last_us = esp_timer_get_time();
    const int64_t t0 = esp_timer_get_time();
    s_settle_until_us = INT64_MAX;
    const esp_err_t err = esp_lcd_panel_init(s_panel);
    s_settle_until_us = esp_timer_get_time() + 500000;   // Then the detector takes the new phase as the reference
    lv_obj_invalidate(lv_screen_active());
    ESP_LOGW(TAG, "Écran resynchronisé (réinitialisation du panneau : %s, %" PRId64 " ms)", esp_err_to_name(err),
             (esp_timer_get_time() - t0) / 1000);
}

uint32_t LcdDriver_desync_count(void) { return s_desyncs; }
uint32_t LcdDriver_resync_count(void) { return s_resyncs; }

void LcdDriver_test_desync(void)
{
    esp_lcd_rgb_panel_set_pclk(s_panel, 1 * 1000 * 1000);
    vTaskDelay(pdMS_TO_TICKS(1500));   // Applied at the next VSYNC (frames of about 400 ms at 1 MHz)
    esp_lcd_rgb_panel_set_pclk(s_panel, 26 * 1000 * 1000);
}


void LcdDriver_touch_stats(void)
{
    const int64_t now = esp_timer_get_time();
    const uint32_t s_ms = (uint32_t)((now - s_ts_start_us) / 1000);
    printf("Toucher sur %" PRIu32 " ms : %" PRIu32 " lectures (%.1f ms en moyenne), écart max %" PRIu32
           " ms, %" PRIu32 " écarts >= 50 ms\n", s_ms, s_ts_reads, s_ts_reads ? (double)s_ms / s_ts_reads : 0.0,
           s_ts_gap_max_ms, s_ts_gaps_50ms);
    printf("  erreurs I2C %" PRIu32 ", trames refusées %" PRIu32 ", lecture I2C max %" PRIu32 " us\n", s_ts_i2c_err,
           s_ts_bad_frame, s_ts_read_max_us);
    printf("  %" PRIu32 " appuis, %" PRIu32 " lectures avec doigt, appui le plus court %" PRIu32 " ms\n", s_ts_presses,
           s_ts_pressed_reads, s_ts_press_min_ms == UINT32_MAX ? 0 : s_ts_press_min_ms);
    s_ts_reads = s_ts_i2c_err = s_ts_pressed_reads = s_ts_presses = s_ts_gap_max_ms = s_ts_gaps_50ms = 0;
    s_ts_read_max_us = s_ts_bad_frame = 0;
    s_ts_press_min_ms = UINT32_MAX;
    s_ts_start_us = now;
}

// Simulated press (console "touch tap" / "touch swipe"): replaces the real touch until s_fake_until_us, the point
// moving in a straight line from (x0, y0) to (x1, y1)
static volatile int16_t s_fake_x0, s_fake_y0, s_fake_x1, s_fake_y1;
static volatile int64_t s_fake_start_us = 0, s_fake_until_us = 0;

void LcdDriver_touch_swipe(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint32_t ms)
{
    s_fake_until_us = 0;
    s_fake_x0 = x0;
    s_fake_y0 = y0;
    s_fake_x1 = x1;
    s_fake_y1 = y1;
    s_fake_start_us = esp_timer_get_time();
    s_fake_until_us = s_fake_start_us + (int64_t)ms * 1000;
}

void LcdDriver_touch_tap(int16_t x, int16_t y, uint32_t ms) { LcdDriver_touch_swipe(x, y, x, y, ms); }

void LcdDriver_touch_read(void *, void *data)
{
    lv_indev_data_t *input = static_cast<lv_indev_data_t *>(data);
    int16_t x = 0;
    int16_t y = 0;
    static int64_t last_us = 0, press_start_us = 0;
    static bool was_pressed = false;
    const int64_t t0 = esp_timer_get_time();
    bool pressed = cst3240_read_point(&x, &y);
    if (t0 < s_fake_until_us) {
        const int64_t span = s_fake_until_us - s_fake_start_us;
        const int64_t done = t0 - s_fake_start_us;
        pressed = true;
        x = (int16_t)(s_fake_x0 + (s_fake_x1 - s_fake_x0) * done / span);
        y = (int16_t)(s_fake_y0 + (s_fake_y1 - s_fake_y0) * done / span);
    }
    const int64_t t1 = esp_timer_get_time();
    if (last_us != 0) {
        const uint32_t gap = (uint32_t)((t0 - last_us) / 1000);
        if (gap > s_ts_gap_max_ms) s_ts_gap_max_ms = gap;
        if (gap >= 50) s_ts_gaps_50ms++;
    }
    last_us = t0;
    s_ts_reads++;
    if ((uint32_t)(t1 - t0) > s_ts_read_max_us) s_ts_read_max_us = (uint32_t)(t1 - t0);
    if (pressed) {
        s_ts_pressed_reads++;
        if (!was_pressed) { s_ts_presses++; press_start_us = t0; }
    } else if (was_pressed) {
        const uint32_t d = (uint32_t)((t0 - press_start_us) / 1000);
        if (d < s_ts_press_min_ms) s_ts_press_min_ms = d;
    }
    was_pressed = pressed;

    // Screen asleep: a touch wakes it up without acting on the UI (otherwise a button would be pressed blindly)
    if (pressed && s_screen_asleep) {
        LcdDriver_screen_sleep(false);
        s_wake_touch = true;
    }
    if (s_wake_touch) {
        if (!pressed) s_wake_touch = false;
        input->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    if (pressed) {
        input->point.x = x;
        input->point.y = y;
        input->state = LV_INDEV_STATE_PRESSED;
    } else {
        input->state = LV_INDEV_STATE_RELEASED;
    }
}

// Waits for a touch, averages the raw points while the finger stays, then waits for the release
static void touch_calibrate_corner(int32_t *raw_x, int32_t *raw_y)
{
    int32_t sum_x = 0, sum_y = 0, count = 0, released = 0;

    // End of the touch after 3 consecutive reads without a finger (150 ms), to ignore one missed read
    while (count == 0 || released < 3) {
        int16_t x = 0, y = 0;
        if (cst3240_read_raw(&x, &y)) {
            sum_x += x;
            sum_y += y;
            count++;
            released = 0;
        } else if (count > 0) {
            released++;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    *raw_x = sum_x / count;
    *raw_y = sum_y / count;
}

void LcdDriver_touch_calibrate(void)
{
    if (s_touch_device == nullptr) return;

    // LVGL timers suspended: otherwise LVGL's touch read consumes the CST3240 points
    lv_timer_enable(false);

    int32_t x_sample[2] = {0};
    int32_t y_sample[2] = {0};

    ESP_LOGI(TAG, "=== DÉBUT DE LA CALIBRATION TACTILE ===");

    // Step 1: top-left corner (theoretical 0,0)
    printf("\n👉 ÉTAPE 1: Appuyez et maintenez le COIN SUPÉRIEUR GAUCHE...\n");
    touch_calibrate_corner(&x_sample[0], &y_sample[0]);
    printf("✅ OK! Données mémorisées pour le coin 1 (brut x=%ld y=%ld).\n", (long)x_sample[0], (long)y_sample[0]);

    vTaskDelay(pdMS_TO_TICKS(1000));

    // Step 2: bottom-right corner (theoretical SCREEN_WIDTH, SCREEN_HEIGHT)
    printf("\n👉 ÉTAPE 2: Appuyez et maintenez le COIN INFÉRIEUR DROIT...\n");
    touch_calibrate_corner(&x_sample[1], &y_sample[1]);
    printf("✅ OK! Données mémorisées pour le coin 2 (brut x=%ld y=%ld).\n", (long)x_sample[1], (long)y_sample[1]);

    // Results
    printf("\n==================================================\n");
    printf("   RÉSULTATS DE LA CALIBRATION POUR LE CODE       \n");
    printf("==================================================\n");
    printf("Remplacez les constantes dans LcdDriverS31.cpp :\n\n");
    printf("static constexpr int32_t RAW_TL_X = %ld;\n", (long)x_sample[0]);
    printf("static constexpr int32_t RAW_TL_Y = %ld;\n", (long)y_sample[0]);
    printf("static constexpr int32_t RAW_BR_X = %ld;\n", (long)x_sample[1]);
    printf("static constexpr int32_t RAW_BR_Y = %ld;\n", (long)y_sample[1]);
    printf("==================================================\n\n");

    // Normal display refresh again
    lv_timer_enable(true);
}

void LcdDriver_touch_test_10s(void)
{
    const int64_t end_time = esp_timer_get_time() + 10LL * 1000 * 1000;
    while (esp_timer_get_time() < end_time) {
        int16_t raw_x = 0;
        int16_t raw_y = 0;
        if (cst3240_read_raw(&raw_x, &raw_y)) {
            int16_t x = -1;
            int16_t y = -1;
            cst3240_raw_to_ui(raw_x, raw_y, &x, &y);
            printf("Touch: brut x=%d y=%d -> UI x=%d y=%d\r\n", raw_x, raw_y, x, y);
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
