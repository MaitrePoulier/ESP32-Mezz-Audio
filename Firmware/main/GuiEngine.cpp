#pragma GCC diagnostic ignored "-Wdeprecated-enum-enum-conversion"
#pragma GCC diagnostic ignored "-Wenum-conversion"

#include "GuiEngine.h"
#include "AudioScreen.h"
#include "PlayerScreen.h"
#include "RadioScreen.h"
#include "MusicScreen.h"
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include <math.h>
#include <string.h>
#include <time.h>
#include "esp_timer.h"
#include "esp_random.h"      // Game of Life: pattern drawn at random
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_mac.h"
#include "esp_app_desc.h"
#include "esp_idf_version.h"
#include "esp_task_wdt.h"
#include "esp_log.h"
#include "esp_sleep.h"       // Critical battery: deep sleep
#include "driver/gpio.h"     // Backlight held off during deep sleep

#include "Config.h"
#include "ESP32.h"
#include "LcdDriver.h"
#include "FuelGauge.h"
#include "WifiScreen.h"
#include "VideoPlayer.h"
#include "lvgl.h"
#include "demos/lv_demos.h"
#include "display/lv_display_private.h"            // disp->scr_to_load, inv_p (Game of Life), perf_sysmon_backend
#if LV_USE_PERF_MONITOR
#include "debugging/sysmon/lv_sysmon_private.h"   // lv_sysmon_perf_info_t
#endif

extern "C" {
    #include "ui.h"
}


static const char *TAG = "GuiEngine";

static lv_color_t *buf1 = nullptr;
static lv_color_t *buf2 = nullptr;
static esp_task_wdt_user_handle_t wdt_user_handle = NULL;

// System time for LVGL
static uint32_t my_tick(void) {
    return esp_timer_get_time() / 1000;
}

// Feeds the task watchdog
static void watchdog_feeder_timer_cb(TimerHandle_t xTimer) {
    if (wdt_user_handle != NULL) {
        esp_task_wdt_reset_user(wdt_user_handle);
    }
}

// lv_label_set_text invalidates (redraws) the label even with the same text: only when it changes
static void label_set_if_changed(lv_obj_t *label, const char *text)
{
    if (label != NULL && strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}

// LVGL timer (1 s): time of day on the Setting (Label12) and Wi-Fi (lblWifiTime) screens.
// No RTC: time obtained by SNTP at boot (MyWifiSyncTime); without a network, the clock starts at 00:00:00
static void update_clock(lv_timer_t * timer)
{
    const time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);

    char text[12];
    strftime(text, sizeof(text), "%H:%M:%S", &local);
    label_set_if_changed(ui_Label12, text);
    label_set_if_changed(ui_lblWifiTime, text);
}


// =========================================================================
// Base board battery (MAX17055, LiFePO4): read and firmware protection
// =========================================================================

// LVGL timer: MAX17055 battery gauge (same task as the touch read, on the same I2C bus)
static constexpr uint32_t BATTERY_PERIOD_MS = 200;    // 5 times per second; the MAX17055 updates Current every 175.8 ms

// Moving average of the current over TTE_AVERAGE_S, for the time left (Setting Label22 and low-battery warning).
// The MAX17055 TTE uses AvgCurrent (5.6 s time constant) and varied a lot from one second to the next; Maxim advises
// against changing FilterCfg (the algorithm uses it too), hence this average in the firmware.
static constexpr uint32_t TTE_AVERAGE_S = 10;
static constexpr uint32_t TTE_SAMPLES = TTE_AVERAGE_S * 1000 / BATTERY_PERIOD_MS;   // 50 samples
static constexpr uint32_t TTE_MIN_SAMPLES = 5 * 1000 / BATTERY_PERIOD_MS;           // 5 s before the first display
static float s_tte_current[TTE_SAMPLES];   // mA, circular buffer
static uint32_t s_tte_index = 0, s_tte_count = 0;
static float s_tte_sum = 0;
static float s_rep_cap_mAh = -1;           // Last remaining capacity read (-1: no gauge)
static float s_soc_pct = 0;                // Last charge read (%)

// Battery protection by the firmware. Nothing on the base board cuts the power below 2.5 V (unprotected LiFePO4 cells,
// TPS61022 running down to 0.5 V): the firmware can only reduce the consumption.
// On battery (not charging), for 1 s in a row:
// - charge <= 10 % or cell <= 2.70 V: a full-screen warning asks to switch the device off;
// - charge <= 5 % or cell <= 2.60 V: screen asleep and backlight off, then ESP32 deep sleep without a wake-up source
//   (RESET wakes it up).
// Charging current for 2 s after the 10 % warning: restart.
// Chosen thresholds (the user's 10 % and 5 %; 2.70 V / 2.60 V as a safety net, the LiFePO4 SOC estimate of the EZ model
// is approximate), not measured.
static constexpr float LOW_BATT_STOP_PCT = 10.0f;
static constexpr float LOW_BATT_STOP_V = 2.70f;
static constexpr float LOW_BATT_SLEEP_PCT = 5.0f;
static constexpr float LOW_BATT_SLEEP_V = 2.60f;
static constexpr uint32_t LOW_BATT_STOP_READS = 1000 / BATTERY_PERIOD_MS;
static constexpr uint32_t LOW_BATT_RESTART_READS = 2000 / BATTERY_PERIOD_MS;
static void battery_low_enter(const FuelGauge_t &battery);
static void battery_critical_sleep(const FuelGauge_t &battery);
static bool s_battery_low = false;      // 10 % warning shown
static lv_obj_t *s_low_detail = NULL;   // Charge and time before the deep sleep, on the red warning
static void battery_low_detail_update(const FuelGauge_t &battery);
static bool life_is_running(void);
static lv_obj_t *life_stop(void);

static void update_battery(lv_timer_t * timer)
{
    FuelGauge_t battery;
    const bool ok = (FuelGauge_read(&battery) == ESP_OK);
    if (ok) {
        // Moving average of the current (running sum: the oldest sample is removed)
        if (s_tte_count == TTE_SAMPLES) s_tte_sum -= s_tte_current[s_tte_index];
        else s_tte_count++;
        s_tte_current[s_tte_index] = battery.current_mA;
        s_tte_sum += battery.current_mA;
        s_tte_index = (s_tte_index + 1) % TTE_SAMPLES;
        s_rep_cap_mAh = battery.rep_cap_mAh;
        s_soc_pct = battery.soc_percent;
    }
    static uint32_t s_low_reads = 0, s_critical_reads = 0, s_charge_reads = 0;
    const bool discharging = ok && battery.current_mA <= 0;
    const bool battery_low = discharging &&
                             (battery.soc_percent <= LOW_BATT_STOP_PCT || battery.voltage_V <= LOW_BATT_STOP_V);
    const bool critical = discharging &&
                          (battery.soc_percent <= LOW_BATT_SLEEP_PCT || battery.voltage_V <= LOW_BATT_SLEEP_V);
    s_low_reads = battery_low ? s_low_reads + 1 : 0;
    s_critical_reads = critical ? s_critical_reads + 1 : 0;
    s_charge_reads = (s_battery_low && ok && battery.current_mA > 0) ? s_charge_reads + 1 : 0;
    if (!s_battery_low && s_low_reads >= LOW_BATT_STOP_READS) battery_low_enter(battery);
    if (s_battery_low && s_critical_reads >= LOW_BATT_STOP_READS) battery_critical_sleep(battery);   // No return
    static uint32_t s_detail_tick = 0;
    if (s_battery_low && ok && ++s_detail_tick % (1000 / BATTERY_PERIOD_MS) == 0) battery_low_detail_update(battery);
    if (s_charge_reads >= LOW_BATT_RESTART_READS) {
        ESP_LOGW(TAG, "Batterie en charge : redémarrage");
        esp_restart();
    }

    // Setting screen, BATTERIE card: percentage (lblBattPctSys), bar (BattFillSys, proportional width inside
    // BattTrackSys, 12 px minimum to keep the rounded shape; red below 20 %, otherwise green), state (lblChargeSys) and
    // current (Label20, number only: the unit is the separate label LblBattCurUnit).
    // Styles that do not change are only touched when the state changes (no redraw every 200 ms).
    const float pct = ok ? LV_CLAMP(0.0f, battery.soc_percent, 100.0f) : 0.0f;
    const int low = (pct < 20.0f) ? 1 : 0;
    const int state = ok ? (int)FuelGauge_state(&battery) : (int)BATTERY_ON_BATTERY;   // Full at 100 %, even plugged in
    static int s_low = -1, s_state = -1;
    const bool low_changed = (s_low != low), state_changed = (s_state != state);
    s_low = low;
    s_state = state;
    char text[16];
    if (ok) snprintf(text, sizeof(text), "%d", (int)lroundf(battery.soc_percent));
    else    strcpy(text, "--");
    label_set_if_changed(ui_lblBattPctSys, text);
    if (ui_BattFillSys != NULL && ui_BattTrackSys != NULL) {
        const int32_t full = lv_obj_get_style_width(ui_BattTrackSys, LV_PART_MAIN);   // 210 px, set in SquareLine
        const int32_t width = LV_MAX(12, (int32_t)lroundf(pct * full / 100.0f));
        if (lv_obj_get_style_width(ui_BattFillSys, LV_PART_MAIN) != width) lv_obj_set_width(ui_BattFillSys, width);
        if (low_changed) lv_obj_set_style_bg_color(ui_BattFillSys, lv_color_hex(low ? 0xD62424 : 0x3DBE31), LV_PART_MAIN);
    }
    // "Pleine" (green) at 100 %, "charge" (yellow) while charging, otherwise "batterie" (blue-grey)
    if (state_changed && ui_lblChargeSys != NULL) {
        lv_label_set_text(ui_lblChargeSys, (state == BATTERY_FULL) ? "Pleine" :
                                           (state == BATTERY_CHARGING) ? "charge" : "batterie");
        lv_obj_set_style_text_color(ui_lblChargeSys, lv_color_hex((state == BATTERY_FULL) ? 0x3DBE31 :
                                                                  (state == BATTERY_CHARGING) ? 0xE8C547 : 0x94AEB4),
                                    LV_PART_MAIN);
    }
    if (ok) snprintf(text, sizeof(text), "%d", (int)lroundf(battery.current_mA));
    else    strcpy(text, "--");
    label_set_if_changed(ui_Label20, text);
}

// Label22 (Setting) = time left before the 10 % warning (LOW_BATT_STOP_PCT), in SquareLine's H:MM:SS format: capacity
// between the charge and 10 % (RepCap x (SOC - 10) / SOC) / moving average of the current over TTE_AVERAGE_S.
// "--:--:--" when not discharging (charging, idle), before 5 s of measurements or without a gauge.
static void battery_tte_text(char *text, size_t size)
{
    const float avg_mA = (s_tte_count > 0) ? s_tte_sum / s_tte_count : 0;
    if (s_rep_cap_mAh >= 0 && s_soc_pct > LOW_BATT_STOP_PCT && s_tte_count >= TTE_MIN_SAMPLES && avg_mA < -1.0f) {
        const float mAh = s_rep_cap_mAh * (s_soc_pct - LOW_BATT_STOP_PCT) / s_soc_pct;
        const uint32_t s = (uint32_t)(mAh / -avg_mA * 3600.0f);
        snprintf(text, size, "%lu:%02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)(s / 60 % 60),
                 (unsigned long)(s % 60));
        return;
    }
    snprintf(text, size, "--:--:--");
}

// LVGL timer (1 s): time left (Label22) and battery wear (SANTÉ, RÉSISTANCE, CYCLES), the wear every 10 s while Setting
// is shown, at once when it loads
static void update_battery_tte(lv_timer_t * timer)
{
    char text[16];
    battery_tte_text(text, sizeof(text));
    label_set_if_changed(ui_Label22, text);

    static uint32_t s_health_tick = 0;
    if (lv_screen_active() != ui_Setting) {
        s_health_tick = 0;
        return;
    }
    if (s_health_tick++ % 10 != 0) return;
    FuelGaugeHealth_t health;
    const bool ok = (FuelGauge_readHealth(&health) == ESP_OK);
    if (ok) snprintf(text, sizeof(text), "%.0f", health.age_pct);
    else    strcpy(text, "--");
    label_set_if_changed(ui_lblBattHealth, text);
    if (ok) snprintf(text, sizeof(text), "%.0f", health.rcell_mohm);
    else    strcpy(text, "--");
    label_set_if_changed(ui_lblBattRCell, text);
    if (ok) snprintf(text, sizeof(text), "%.1f", health.cycles);
    else    strcpy(text, "--");
    label_set_if_changed(ui_lblBattCycles, text);
}

// Battery at 10 % (update_battery): full-screen warning on the top layer (above every screen, it also takes the
// touches)
static void battery_low_enter(const FuelGauge_t &battery)
{
    s_battery_low = true;
    ESP_LOGW(TAG, "Batterie presque vide (%.0f %%, %.2f V)", battery.soc_percent, battery.voltage_V);
    VideoPlayer_stop();              // Gives the screen back to LVGL, which then draws the warning
    if (life_is_running()) {         // Game of Life stopped (no CPU spent drawing under the warning)
        life_stop();
        lv_screen_load_anim(ui_Setting, LV_SCREEN_LOAD_ANIM_NONE, 0, 0, true);   // Game screen deleted
    }

    lv_obj_t *warning = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(warning);
    lv_obj_set_size(warning, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(warning, lv_color_hex(0x8B0000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(warning, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_clickable(warning, true);
    lv_obj_t *text = lv_label_create(warning);
    lv_obj_set_style_text_color(text, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_text_font(text, &lv_font_montserrat_26, LV_PART_MAIN);   // ASCII only: no accents
    lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_label_set_text(text, "BATTERIE VIDE\n\n"
                            "Eteindre l'appareil (interrupteur)\nou brancher l'USB.");
    lv_obj_align(text, LV_ALIGN_CENTER, 0, -40);

    // Charge left and time before the 5 % deep sleep, updated by update_battery (battery_low_detail_update)
    s_low_detail = lv_label_create(warning);
    lv_obj_set_style_text_color(s_low_detail, lv_color_hex(0xFFD54F), LV_PART_MAIN);
    lv_obj_set_style_text_font(s_low_detail, &lv_font_montserrat_26, LV_PART_MAIN);
    lv_obj_set_style_text_align(s_low_detail, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_label_set_text(s_low_detail, "");
    lv_obj_align(s_low_detail, LV_ALIGN_BOTTOM_MID, 0, -40);
    battery_low_detail_update(battery);
}

// Red warning: "Charge : 8 %" and the time left before the 5 % deep sleep = capacity between the charge and 5 %
// (RepCap x (SOC - 5) / SOC) / moving average of the current over TTE_AVERAGE_S
static void battery_low_detail_update(const FuelGauge_t &battery)
{
    if (s_low_detail == NULL) return;
    const float avg_mA = (s_tte_count > 0) ? -s_tte_sum / s_tte_count : 0;   // Discharge: positive
    char eta[48] = "Veille profonde a 5 % : --";
    if (battery.soc_percent > LOW_BATT_SLEEP_PCT && s_tte_count >= TTE_MIN_SAMPLES && avg_mA > 1.0f) {
        const float mAh = battery.rep_cap_mAh * (battery.soc_percent - LOW_BATT_SLEEP_PCT) / battery.soc_percent;
        const uint32_t min = (uint32_t)lroundf(mAh / avg_mA * 60.0f);
        snprintf(eta, sizeof(eta), "Veille profonde a 5 %% dans ~%lu min", (unsigned long)min);
    }
    char text[96];
    snprintf(text, sizeof(text), "Charge : %.0f %%\n%s", battery.soc_percent, eta);
    if (strcmp(lv_label_get_text(s_low_detail), text) != 0) lv_label_set_text(s_low_detail, text);
}

// Battery at 5 % (update_battery): lowest consumption the firmware can reach, then ESP32 deep sleep. The base board
// keeps drawing current (boost converter, screen asleep): switch the device off.
static void battery_critical_sleep(const FuelGauge_t &battery)
{
    ESP_LOGW(TAG, "Batterie critique (%.0f %%, %.2f V) : veille profonde. Brancher l'USB puis appuyer sur RESET.",
             battery.soc_percent, battery.voltage_V);
    LcdDriver_screen_sleep(true);                               // Backlight off, ST7701 DISPOFF + SLPIN
    LcdDriver_backlight_off_for_deep_sleep();                   // LEDC stopped, GPIO driven low
    gpio_hold_en(static_cast<gpio_num_t>(LCD_BACKLIGHT_EN));     // Backlight kept off during deep sleep (S31: the
                                                                // hold of a single GPIO also applies in deep sleep)
    vTaskDelay(pdMS_TO_TICKS(100));                             // Log and last µSD writes (fsync) can finish
    esp_deep_sleep_start();                                     // No wake-up source: RESET wakes it up
}


// =========================================================================
// Screen sleep
// =========================================================================

// LVGL timer (250 ms): screen put to sleep (LcdDriver_screen_sleep: rendering suspended, backlight off, ST7701 asleep,
// reduced pixel clock) after screen_timeout_ms() without a touch. Woken up by the next touch (LcdDriver_touch_read).
// Console "bl test": automatic sleep suspended, sleep/wake-up requested. No automatic sleep while the Game of Life (long
// press on the audio screen) is running, as in the Jauges project, nor while the red low-battery warning is shown.
// Timeout (user, 2026-12-20): none on USB, 15 min on battery above 50 %, 5 min at 50 % or below.
// The base board has no VBUS sense pin: USB = the 10 s average battery current (MAX17055) is not a discharge (charging,
// or about 0 once the battery is full). On battery the board draws far more than SCREEN_USB_MAX_DISCHARGE_MA.
static constexpr uint32_t SCREEN_TIMEOUT_HIGH_MS = 15 * 60 * 1000;   // On battery, charge > SCREEN_BATT_PCT
static constexpr uint32_t SCREEN_TIMEOUT_LOW_MS = 5 * 60 * 1000;     // On battery, charge <= SCREEN_BATT_PCT
static constexpr float SCREEN_BATT_PCT = 50.0f;
static constexpr float SCREEN_USB_MAX_DISCHARGE_MA = -5.0f;          // Same threshold as "bl test"

// 0: no automatic sleep (USB). Before 5 s of gauge readings, or without a gauge: 15 min.
static uint32_t screen_timeout_ms(void)
{
    if (s_rep_cap_mAh < 0 || s_tte_count < TTE_MIN_SAMPLES) return SCREEN_TIMEOUT_HIGH_MS;
    if (s_tte_sum / s_tte_count > SCREEN_USB_MAX_DISCHARGE_MA) return 0;
    return (s_soc_pct > SCREEN_BATT_PCT) ? SCREEN_TIMEOUT_HIGH_MS : SCREEN_TIMEOUT_LOW_MS;
}
static volatile int s_screen_hold = 0;      // 0: automatic, 1: suspended, 2: resume requested
static volatile int s_sleep_request = -1;   // -1: nothing, 0: wake up, 1: sleep (bl test)

void GuiEngine_holdBacklight(bool hold)
{
    s_screen_hold = hold ? 1 : 2;   // Handled by update_backlight (LVGL context)
}

void GuiEngine_requestScreenSleep(bool sleep)
{
    s_sleep_request = sleep ? 1 : 0;
}

static void update_backlight(lv_timer_t * timer)
{
    LcdDriver_resync_poll();   // RGB output desync seen: panel initialised again
    const int request = s_sleep_request;
    if (request >= 0) {
        s_sleep_request = -1;
        LcdDriver_screen_sleep(request == 1);
    }
    if (s_screen_hold == 2) {          // Resume: full timeout counted from now
        lv_display_trigger_activity(lv_display_get_default());
        s_screen_hold = 0;
    }
    // Game of Life, video demo or red low-battery warning: no automatic sleep (full timeout again once the game is left)
    if (life_is_running() || VideoPlayer_isActive() || s_battery_low) lv_display_trigger_activity(lv_display_get_default());
    const uint32_t timeout_ms = screen_timeout_ms();
    if (s_screen_hold == 0 && timeout_ms != 0 && !LcdDriver_screen_is_asleep() &&
        lv_display_get_inactive_time(lv_display_get_default()) > timeout_ms) {
        LcdDriver_screen_sleep(true);
    }
}



// =========================================================================
// Game of Life (second screen: swipe from the audio home screen)
// =========================================================================

// Shown between the audio screen and System (horizontal swipes, see "Screen navigation"); it was the home screen of
// the Chargeur base.
// Conway's Game of Life, taken from the Jauges project (an easter egg there).
// Open grid of LIFE_CELL_PX px cells (160 x 96 on 800x480;
// beyond the edges the cells are dead). Start (screen shown, automatic restart): one time in LIFE_CLOCK_ONE_IN,
// the date and time written as cells in the middle of the grid; otherwise one of the known patterns of life_patterns,
// drawn at random but never the same twice in a row (the first start after boot is always a pattern). The seed is shown
// frozen for LIFE_SEED_SHOW_MS. A banner at the bottom always shows the time, and the name of the pattern when the game
// started from one. No fixed period: a new generation is computed as soon as the previous one
// is shown (no invalidated area pending and no render in progress), so at the LVGL refresh rate (LV_DEF_REFR_PERIOD,
// 33 ms at best) or the render rate if slower. It restarts (new time) when the population dies, freezes or oscillates
// with period 1 or 2 for LIFE_STABLE_GENS generations, or after LIFE_MAX_GENS generations. The cells are drawn directly
// into the RGB565 buffer of a full-screen canvas in PSRAM (drawn by the CPU: LV_USE_PPA_IMG is disabled, no DMA to
// synchronise), and only the area of the changed cells is invalidated. Everything runs in the LVGL task (core 1); the
// other tasks are not affected.
static constexpr int32_t  LIFE_CELL_PX     = 5;      // Cell: (LIFE_CELL_PX - 1) px filled + 1 px gap
static constexpr uint32_t LIFE_SEED_SHOW_MS = 5000; // Date and time frozen before the first generation
static constexpr uint32_t LIFE_MAX_GENS    = 3000;
static constexpr uint32_t LIFE_STABLE_GENS = 50;
static constexpr uint32_t LIFE_COLOR_GENS  = 1000;   // Generations for a full turn of the rainbow

// Known patterns ('O' = live cell), checked on 2026-12-10 with a Python simulation (infinite grid): spaceships back in
// shape after 4 generations, moved by 2 cells; Gosper gun back in its box after 30 generations and Simkin gun after
// 120, each plus one glider; published values: R-pentomino 116 cells at generation 1103, acorn 633 at 5206, rabbits
// 1744 at 17331, diehard dead at 130, pi-heptomino stable at 173, B-heptomino 148, Herschel 128, thunderbird 243,
// century 103; switch engine, 5x5 and 39-cell line grow without end. Bunnies was left out: it is rabbits after one
// generation. On this open 160 x 96 grid, at the positions below, each game lasts about 130 (diehard) to 3000
// generations before the restart; the Simkin gun destroys itself when placed at the top (its gliders bounce back).
static const char *const LIFE_GOSPER[] = {
    "........................O...........",
    "......................O.O...........",
    "............OO......OO............OO",
    "...........O...O....OO............OO",
    "OO........O.....O...OO..............",
    "OO........O...O.OO....O.O...........",
    "..........O.....O.......O...........",
    "...........O...O....................",
    "............OO......................",
};
static const char *const LIFE_SIMKIN[] = {
    "OO.....OO........................",
    "OO.....OO........................",
    ".................................",
    "....OO...........................",
    "....OO...........................",
    ".................................",
    ".................................",
    ".................................",
    ".................................",
    "......................OO.OO......",
    ".....................O.....O.....",
    ".....................O......O..OO",
    ".....................OOO...O...OO",
    "..........................O......",
    ".................................",
    ".................................",
    ".................................",
    "....................OO...........",
    "....................O............",
    ".....................OOO.........",
    ".......................O.........",
};
static const char *const LIFE_RPENT[] = {".OO", "OO.", ".O."};
static const char *const LIFE_ACORN[] = {".O.....", "...O...", "OO..OOO"};
static const char *const LIFE_RABBITS[] = {"O...OOO", "OOO..O.", ".O....."};
static const char *const LIFE_SWITCH[] = {"......O.", "....O.OO", "....O.O.", "....O...", "..O.....", "O.O....."};
static const char *const LIFE_DIEHARD[] = {"......O.", "OO......", ".O...OOO"};
static const char *const LIFE_PI[] = {"OOO", "O.O", "O.O"};
static const char *const LIFE_BHEPTO[] = {"O.OO", "OOO.", ".O.."};
static const char *const LIFE_HERSCHEL[] = {"O..", "OOO", "O.O", "..O"};
static const char *const LIFE_THUNDERBIRD[] = {"OOO", "...", ".O.", ".O.", ".O."};
static const char *const LIFE_CENTURY[] = {"..OO", "OOO.", ".O.."};
static const char *const LIFE_GROW5[] = {"OOO.O", "O....", "...OO", ".OO.O", "O.O.O"};
static const char *const LIFE_LINE39[] = {"OOOOOOOO.OOOOO...OOO......OOOOOOO.OOOOO"};
static const char *const LIFE_GLIDER_SE[] = {".O.", "..O", "OOO"};                 // Moves down right
static const char *const LIFE_GLIDER_NE[] = {"OOO", "..O", ".O."};                 // Moves up right
static const char *const LIFE_LWSS[] = {".O..O", "O....", "O...O", "OOOO."};      // Moves left (c/2)
static const char *const LIFE_MWSS[] = {"...O..", ".O...O", "O.....", "O....O", "OOOOO."};
static const char *const LIFE_HWSS[] = {"...OO..", ".O....O", "O......", "O.....O", "OOOOOO."};

// One shape placed in the grid. anchor_x: 0 = left edge + dx, 1 = centred + dx, 2 = right edge - width + dx; same for
// y. flip mirrors it left-right (a spaceship or glider then moves the other way).
typedef struct {
    const char *const *rows;
    uint8_t nrows;
    uint8_t anchor_x, anchor_y;
    int16_t dx, dy;
    bool flip;
} life_piece_t;
#define LIFE_ROWS(r) r, (uint8_t)(sizeof(r) / sizeof(r[0]))
#define LIFE_CENTRED(r) {LIFE_ROWS(r), 1, 1, 0, 0, false}

typedef struct {
    const char *name;            // Shown in the banner: ASCII only (Montserrat holds no accents)
    life_piece_t pieces[4];
    uint8_t npieces;
    uint8_t soup_w, soup_h;      // Instead of pieces: random soup (each cell alive with 50 %) of this size, centred
} life_pattern_t;

static const life_pattern_t life_patterns[] = {
    {"Canon de Gosper", {{LIFE_ROWS(LIFE_GOSPER), 0, 0, 2, 2, false}}, 1, 0, 0},       // Fires to the bottom right
    {"R-pentomino", {LIFE_CENTRED(LIFE_RPENT)}, 1, 0, 0},
    {"Acorn", {LIFE_CENTRED(LIFE_ACORN)}, 1, 0, 0},
    {"Switch engine", {LIFE_CENTRED(LIFE_SWITCH)}, 1, 0, 0},
    {"Rabbits", {LIFE_CENTRED(LIFE_RABBITS)}, 1, 0, 0},
    {"Collision de vaisseaux", {{LIFE_ROWS(LIFE_LWSS), 0, 0, 2, 40, true},  {LIFE_ROWS(LIFE_HWSS), 2, 0, -2, 39, false},
                                {LIFE_ROWS(LIFE_MWSS), 0, 0, 2, 60, true},  {LIFE_ROWS(LIFE_LWSS), 2, 0, -2, 61, false}},
     4, 0, 0},
    {"Diehard", {LIFE_CENTRED(LIFE_DIEHARD)}, 1, 0, 0},
    {"Pi-heptomino", {LIFE_CENTRED(LIFE_PI)}, 1, 0, 0},
    {"B-heptomino", {LIFE_CENTRED(LIFE_BHEPTO)}, 1, 0, 0},
    {"Herschel", {LIFE_CENTRED(LIFE_HERSCHEL)}, 1, 0, 0},
    {"Thunderbird", {LIFE_CENTRED(LIFE_THUNDERBIRD)}, 1, 0, 0},
    {"Century", {LIFE_CENTRED(LIFE_CENTURY)}, 1, 0, 0},
    {"Canon de Simkin", {{LIFE_ROWS(LIFE_SIMKIN), 0, 2, 2, -2, false}}, 1, 0, 0},     // Bottom left
    {"Duel de canons", {{LIFE_ROWS(LIFE_GOSPER), 0, 0, 2, 2, false}, {LIFE_ROWS(LIFE_GOSPER), 2, 0, -2, 2, true}},
     2, 0, 0},
    {"Croissance 5x5", {LIFE_CENTRED(LIFE_GROW5)}, 1, 0, 0},
    {"Ligne infinie", {LIFE_CENTRED(LIFE_LINE39)}, 1, 0, 0},
    {"Gliders en collision", {{LIFE_ROWS(LIFE_GLIDER_SE), 1, 1, -28, -28, false},
                              {LIFE_ROWS(LIFE_GLIDER_SE), 1, 1, 29, -28, true},
                              {LIFE_ROWS(LIFE_GLIDER_NE), 1, 1, -28, 29, false},
                              {LIFE_ROWS(LIFE_GLIDER_NE), 1, 1, 28, 28, true}}, 4, 0, 0},
    {"Deux R-pentominos", {{LIFE_ROWS(LIFE_RPENT), 1, 1, -30, 0, false}, {LIFE_ROWS(LIFE_RPENT), 1, 1, 30, 0, true}},
     2, 0, 0},
    {"Petite soupe", {}, 0, 40, 30},
    {"Grande soupe", {}, 0, 80, 60},
};
static constexpr uint32_t LIFE_PATTERNS = sizeof(life_patterns) / sizeof(life_patterns[0]);
static constexpr uint32_t LIFE_CLOCK_ONE_IN = 7;   // Date and time: one start in 7 on average
static bool s_life_started = false;                // false until the first start after boot (always a pattern)
static int32_t s_life_last = -1;                   // Last pattern drawn (not drawn twice in a row)

typedef struct {
    lv_obj_t   *canvas;
    lv_timer_t *timer;
    uint16_t   *pixels;          // Canvas buffer (RGB565), in PSRAM
    uint32_t    stride_px;       // Pixels per buffer line
    size_t      pixels_bytes;    // Buffer size
    int32_t     gw, gh;          // Grid size in cells
    uint8_t    *cells, *next;    // 1 = alive; (gw + 2) x (gh + 2) with an always-dead border (open grid)
    uint32_t    generation, stable;
    uint32_t    hash[2];         // Hash of the two previous generations
    uint32_t    seed_tick;       // lv_tick_get() when the date and time were shown
    lv_obj_t   *seed_canvas;     // Hidden gw x gh px canvas where the text is drawn before being turned into cells
    uint16_t   *seed_pixels;     // Its RGB565 buffer, in PSRAM
    uint32_t    seed_stride_px;
    size_t      seed_bytes;
    const char *pattern_name;    // Pattern of the current game, NULL when it started from the date and time
    lv_obj_t   *banner;          // Bottom label: time (and pattern name)
    lv_timer_t *banner_timer;
} life_t;
static life_t *s_life = NULL;
static lv_obj_t *life_stop(void);

static bool life_is_running(void)
{
    return s_life != NULL;
}

// Colour of the cells born at generation gen: full rainbow over LIFE_COLOR_GENS generations, starting from blue (hue
// 240°) then violet, red, orange, yellow, green, cyan. Surviving cells keep the colour of their birth (only the changed
// cells are redrawn).
static uint16_t life_color(uint32_t gen)
{
    const uint16_t hue = (240 + (gen % LIFE_COLOR_GENS) * 360 / LIFE_COLOR_GENS) % 360;
    return lv_color_to_u16(lv_color_hsv_to_rgb(hue, 100, 100));
}

static void life_draw_cell(life_t *l, int32_t cx, int32_t cy, uint16_t color)   // RGB565 colour, 0 = dead (black)
{
    uint16_t *row = l->pixels + (size_t)cy * LIFE_CELL_PX * l->stride_px + (size_t)cx * LIFE_CELL_PX;
    for (int32_t y = 0; y < LIFE_CELL_PX - 1; y++, row += l->stride_px) {
        for (int32_t x = 0; x < LIFE_CELL_PX - 1; x++) row[x] = color;
    }
}

// Start from the date and time (two lines, "YYYY-MM-DD" and "HH:MM:SS") drawn by LVGL, 1 pixel per cell, into the
// hidden canvas, with the largest font that fits in the grid; each pixel brighter than half becomes a live cell.
static void life_seed_clock(life_t *l)
{
    const int32_t gw = l->gw, gh = l->gh, pw = gw + 2;
    char text[32];
    const time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    strftime(text, sizeof(text), "%Y-%m-%d\n%H:%M:%S", &local);

    static const lv_font_t *const fonts[] = {
#if LV_FONT_MONTSERRAT_26
        &lv_font_montserrat_26,
#endif
#if LV_FONT_MONTSERRAT_24
        &lv_font_montserrat_24,
#endif
#if LV_FONT_MONTSERRAT_20
        &lv_font_montserrat_20,
#endif
        LV_FONT_DEFAULT,
    };
    const lv_font_t *font = LV_FONT_DEFAULT;
    lv_point_t size = {0, 0};
    for (const lv_font_t *f : fonts) {
        lv_text_get_size(&size, text, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        font = f;
        if (size.x <= gw - 4 && size.y <= gh - 4) break;   // 2 cells of margin on each side
    }

    // White text on black; cleared by memset (CPU): no LVGL fill that could go through the PPA (DMA)
    memset(l->seed_pixels, 0, l->seed_bytes);
    lv_layer_t layer;
    lv_canvas_init_layer(l->seed_canvas, &layer);
    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.text = text;
    dsc.font = font;
    dsc.color = lv_color_white();
    dsc.align = LV_TEXT_ALIGN_CENTER;
    const int32_t y0 = (gh - size.y) / 2;
    const lv_area_t area = { 0, y0, gw - 1, y0 + size.y - 1 };
    lv_draw_label(&layer, &dsc, &area);
    lv_canvas_finish_layer(l->seed_canvas, &layer);   // Drawing finished on return

    // Size kept at allocation: on the first call, the canvas layout is not done yet (height 0)
    memset(l->pixels, 0, l->pixels_bytes);
    memset(l->cells, 0, (size_t)pw * (gh + 2));
    const uint16_t color = life_color(0);
    for (int32_t y = 0; y < gh; y++) {
        const uint16_t *src = l->seed_pixels + (size_t)y * l->seed_stride_px;
        for (int32_t x = 0; x < gw; x++) {
            const uint8_t alive = ((src[x] >> 5) & 0x3F) >= 32;   // RGB565 green (6 bits): brighter than half
            l->cells[(y + 1) * pw + x + 1] = alive;
            if (alive) life_draw_cell(l, x, y, color);
        }
    }
    l->pattern_name = NULL;
}

// New start from a known pattern (life_patterns[index])
static void life_seed_pattern(life_t *l, uint32_t index)
{
    const int32_t gw = l->gw, gh = l->gh, pw = gw + 2;
    const life_pattern_t &p = life_patterns[index];
    memset(l->pixels, 0, l->pixels_bytes);
    memset(l->cells, 0, (size_t)pw * (gh + 2));
    const uint16_t color = life_color(0);
    auto set_alive = [&](int32_t x, int32_t y) {
        if (x < 0 || x >= gw || y < 0 || y >= gh) return;   // Grid smaller than expected: clipped
        l->cells[(y + 1) * pw + x + 1] = 1;
        life_draw_cell(l, x, y, color);
    };
    for (uint8_t k = 0; k < p.npieces; k++) {
        const life_piece_t &piece = p.pieces[k];
        const int32_t w = (int32_t)strlen(piece.rows[0]), h = piece.nrows;   // All rows of a shape have the same width
        const int32_t x0 = (piece.anchor_x == 0 ? 0 : piece.anchor_x == 1 ? gw / 2 - w / 2 : gw - w) + piece.dx;
        const int32_t y0 = (piece.anchor_y == 0 ? 0 : piece.anchor_y == 1 ? gh / 2 - h / 2 : gh - h) + piece.dy;
        for (int32_t r = 0; r < h; r++) {
            for (int32_t c = 0; c < w; c++) {
                if (piece.rows[r][c] == 'O') set_alive(x0 + (piece.flip ? w - 1 - c : c), y0 + r);
            }
        }
    }
    for (int32_t y = 0; y < p.soup_h; y++) {
        for (int32_t x = 0; x < p.soup_w; x++) {
            if (esp_random() & 1) set_alive(gw / 2 - p.soup_w / 2 + x, gh / 2 - p.soup_h / 2 + y);
        }
    }
    l->pattern_name = p.name;
}

// Bottom banner: time, and the pattern name when the game started from one
static void life_banner_update(life_t *l)
{
    const time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    char text[64];
    const size_t n = strftime(text, sizeof(text), "%H:%M:%S", &local);
    if (l->pattern_name != NULL) snprintf(text + n, sizeof(text) - n, "  -  %s", l->pattern_name);
    label_set_if_changed(l->banner, text);
}

static void life_banner_cb(lv_timer_t *timer)
{
    if (s_life != NULL) life_banner_update(s_life);
}

// New start: the date and time one time in LIFE_CLOCK_ONE_IN (never the first start after boot), otherwise a pattern
// drawn at random, not the same as the previous one. The seed stays frozen LIFE_SEED_SHOW_MS before the first
// generation.
static void life_seed(life_t *l)
{
    const bool clock = s_life_started && esp_random() % LIFE_CLOCK_ONE_IN == 0;
    s_life_started = true;
    if (clock) {
        life_seed_clock(l);
    } else {
        uint32_t index;
        if (s_life_last < 0) {
            index = esp_random() % LIFE_PATTERNS;
        } else {
            index = esp_random() % (LIFE_PATTERNS - 1);   // Any pattern but the last one
            if (index >= (uint32_t)s_life_last) index++;
        }
        s_life_last = (int32_t)index;
        life_seed_pattern(l, index);
    }
    l->generation = 0;
    l->stable = 0;
    l->hash[0] = l->hash[1] = 0;
    l->seed_tick = lv_tick_get();
    lv_obj_invalidate(l->canvas);
    life_banner_update(l);
}

static void life_step_cb(lv_timer_t *timer)
{
    life_t *l = s_life;
    if (l == NULL) return;
    // Another screen was loaded without nav_go (console "ui benchmark"): stop and delete
    lv_obj_t *scr = lv_obj_get_screen(l->canvas);
    lv_display_t *disp = lv_display_get_default();
    if (lv_screen_active() != scr && disp->scr_to_load != scr) {
        lv_obj_delete_async(life_stop());
        return;
    }
    if (disp->inv_p != 0 || disp->rendering_in_progress) return;   // Previous generation not shown yet
    if (!lv_display_is_invalidation_enabled(disp)) return;         // Screen asleep: pause
    if (l->generation == 0 && lv_tick_elaps(l->seed_tick) < LIFE_SEED_SHOW_MS) return;   // Date and time shown
    const int32_t gw = l->gw, gh = l->gh, pw = gw + 2;
    const uint16_t born_color = life_color(l->generation + 1);
    int32_t x1 = gw, y1 = gh, x2 = -1, y2 = -1;   // Rectangle of the changed cells
    uint32_t hash = 2166136261u, population = 0;  // FNV-1a of the live cells
    for (int32_t y = 0; y < gh; y++) {
        // Rows y - 1, y and y + 1 of the grid, shifted by one column: mid[x] is the cell (x, y)
        const uint8_t *up = l->cells + y * pw + 1;
        const uint8_t *mid = up + pw;
        const uint8_t *down = mid + pw;
        uint8_t *out = l->next + (y + 1) * pw + 1;
        for (int32_t x = 0; x < gw; x++) {
            const int n = up[x - 1] + up[x] + up[x + 1] + mid[x - 1] + mid[x + 1] + down[x - 1] + down[x] + down[x + 1];
            const uint8_t alive = (n == 3) || (n == 2 && mid[x]);
            out[x] = alive;
            if (alive) {
                population++;
                hash = (hash ^ (uint32_t)(y * gw + x)) * 16777619u;
            }
            if (alive != mid[x]) {
                life_draw_cell(l, x, y, alive ? born_color : 0);
                if (x < x1) x1 = x;
                if (x > x2) x2 = x;
                if (y < y1) y1 = y;
                if (y > y2) y2 = y;
            }
        }
    }
    uint8_t *tmp = l->cells; l->cells = l->next; l->next = tmp;
    l->generation++;

    if (x2 >= 0) {
        const lv_area_t area = { x1 * LIFE_CELL_PX, y1 * LIFE_CELL_PX,
                                 (x2 + 1) * LIFE_CELL_PX - 1, (y2 + 1) * LIFE_CELL_PX - 1 };
        lv_obj_invalidate_area(l->canvas, &area);
    }

    // Frozen (period 1) or oscillating with period 2: same hash as 1 or 2 generations ago
    l->stable = (hash == l->hash[0] || hash == l->hash[1]) ? l->stable + 1 : 0;
    l->hash[1] = l->hash[0];
    l->hash[0] = hash;
    if (population == 0 || l->stable >= LIFE_STABLE_GENS || l->generation >= LIFE_MAX_GENS) life_seed(l);
}

// Freed after the screen is deleted (lv_async_call): the canvas no longer uses its buffer
static void life_free(void *p)
{
    life_t *l = (life_t *)p;
    heap_caps_free(l->pixels);
    heap_caps_free(l->cells);
    heap_caps_free(l->next);
    heap_caps_free(l->seed_pixels);
    heap_caps_free(l);
}

// Stops the game; the memory is freed when its screen is deleted. Returns the game screen.
static lv_obj_t *life_stop(void)
{
    life_t *l = s_life;
    s_life = NULL;
    lv_timer_delete(l->timer);
    lv_timer_delete(l->banner_timer);
    lv_obj_t *scr = lv_obj_get_screen(l->canvas);
    lv_obj_add_event_cb(scr, [](lv_event_t *ev) { lv_async_call(life_free, lv_event_get_user_data(ev)); },
                        LV_EVENT_DELETE, l);
    return scr;
}

static void nav_gesture_cb(lv_event_t *e);

static void life_show(void)
{
    if (s_life != NULL) return;
    const int32_t w = lv_display_get_horizontal_resolution(lv_display_get_default());
    const int32_t h = lv_display_get_vertical_resolution(lv_display_get_default());
    const uint32_t stride_bytes = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB565);
    life_t *l = (life_t *)heap_caps_calloc(1, sizeof(life_t), MALLOC_CAP_SPIRAM);
    if (l != NULL) {
        l->gw = w / LIFE_CELL_PX;
        l->gh = h / LIFE_CELL_PX;
        l->stride_px = stride_bytes / sizeof(uint16_t);
        l->pixels_bytes = (size_t)stride_bytes * h;
        l->pixels = (uint16_t *)heap_caps_aligned_alloc(64, l->pixels_bytes, MALLOC_CAP_SPIRAM);
        l->cells = (uint8_t *)heap_caps_calloc((l->gw + 2) * (l->gh + 2), 1, MALLOC_CAP_SPIRAM);   // Border at 0
        l->next = (uint8_t *)heap_caps_calloc((l->gw + 2) * (l->gh + 2), 1, MALLOC_CAP_SPIRAM);
        const uint32_t seed_stride = lv_draw_buf_width_to_stride(l->gw, LV_COLOR_FORMAT_RGB565);
        l->seed_stride_px = seed_stride / sizeof(uint16_t);
        l->seed_bytes = (size_t)seed_stride * l->gh;
        l->seed_pixels = (uint16_t *)heap_caps_aligned_alloc(64, l->seed_bytes, MALLOC_CAP_SPIRAM);
        if (l->pixels == NULL || l->cells == NULL || l->next == NULL || l->seed_pixels == NULL) {
            life_free(l);
            l = NULL;
        }
    }
    if (l == NULL) {
        ESP_LOGW(TAG, "Jeu de la vie : pas assez de PSRAM, écran Système affiché");
        if (lv_screen_active() != ui_Setting) lv_screen_load(ui_Setting);
        return;
    }

    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(scr, false);
    l->canvas = lv_canvas_create(scr);
    lv_canvas_set_buffer(l->canvas, l->pixels, w, h, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(l->canvas, 0, 0);
    l->seed_canvas = lv_canvas_create(scr);   // Never shown: used to draw the date and time
    lv_canvas_set_buffer(l->seed_canvas, l->seed_pixels, l->gw, l->gh, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_hidden(l->seed_canvas, true);
    lv_obj_add_event_cb(scr, nav_gesture_cb, LV_EVENT_GESTURE, NULL);

    // Bottom banner over the grid (hides its last rows, which are still computed)
    l->banner = lv_label_create(scr);
    lv_obj_set_style_text_font(l->banner, &lv_font_montserrat_20, LV_PART_MAIN);
    lv_obj_set_style_text_color(l->banner, lv_color_hex(0xC8CCD0), LV_PART_MAIN);
    lv_obj_set_style_bg_color(l->banner, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(l->banner, LV_OPA_60, LV_PART_MAIN);
    lv_obj_set_style_pad_hor(l->banner, 12, LV_PART_MAIN);
    lv_obj_set_style_pad_ver(l->banner, 2, LV_PART_MAIN);
    lv_obj_set_style_radius(l->banner, 6, LV_PART_MAIN);
    lv_obj_align(l->banner, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_label_set_text(l->banner, "");

    life_seed(l);
    l->timer = lv_timer_create(life_step_cb, 1, NULL);   // Checks at every pass; computes after each display
    l->banner_timer = lv_timer_create(life_banner_cb, 1000, NULL);
    s_life = l;
    lv_screen_load_anim(scr, LV_SCREEN_LOAD_ANIM_FADE_ON, 100, 0, false);
}

// =========================================================================
// Setting screen (Système): BATTERIE and SYSTÈME cards, time. No Back button (hidden): swipes change the screen
// =========================================================================

// SYSTÈME card, once at boot: 11 lines since 2026-12-10, which the SquareLine layout (84 px names column, 18 px line
// spacing, 350 px high) did not hold: names such as "Fréq. uCtrl" wrapped onto two lines (columns shifted) and the
// last line (MAC) was cut. Names column widened to 120 px without wrapping (Label18, right-aligned and 152 px wide
// from x 98, overlaps it but its values stay on the right), line spacing 10 px in both labels (11 x 27 px = 297 px).
static void system_card_init(void)
{
    if (ui_Label17 == NULL || ui_Label18 == NULL) return;
    lv_obj_set_width(ui_Label17, 120);
    lv_label_set_long_mode(ui_Label17, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_style_text_line_space(ui_Label17, 10, LV_PART_MAIN);
    lv_obj_set_style_text_line_space(ui_Label18, 10, LV_PART_MAIN);
}

// Setting screen loaded: fills Label17/18 with the information of the console command detail. Two aligned columns:
// Label17 gets the names and Label18, placed on its right in SquareLine, the values.
static void setting_screen_load_cb(lv_event_t * e)
{
    if (ui_Label17 == NULL) return;

    // System card: Label17 (names) and Label18 (values), monospaced font (see system_card_init). One entry = one line in
    // each label (short names and values), otherwise the columns shift. Full detail: console command "detail".
    static char names[160];
    static char values[224];
    size_t names_len = 0, values_len = 0;
    auto add = [&](const char *name, const char *format, auto... args) {
        names_len += snprintf(names + names_len, sizeof(names) - names_len, "%s%s", names_len ? "\n" : "", name);
        names_len = LV_MIN(names_len, sizeof(names) - 1);
        if (values_len) values_len += snprintf(values + values_len, sizeof(values) - values_len, "\n");
        values_len = LV_MIN(values_len, sizeof(values) - 1);
        values_len += snprintf(values + values_len, sizeof(values) - values_len, format, args...);
        values_len = LV_MIN(values_len, sizeof(values) - 1);
    };
    constexpr float MO = 1024.0f * 1024.0f;

    esp_chip_info_t chip_info;
    esp_chip_info(&chip_info);
    add("uCtrl", "%s", ESP32_model_str());
    add("Rév. uCtrl", "v%d.%d", chip_info.revision / 100, chip_info.revision % 100);   // Silicon revision (eFuse)
    add("Fréq. uCtrl", "%d MHz", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    // Main internal SRAM (INTERNAL | DMA, same measure as "ui perf" and the WiFi messages): it is the one the WiFi and
    // LVGL run short of. INTERNAL alone would also count the slow 32 KB region at 0x2e000000.
    // Grouped by subject: microcontroller, internal SRAM, PSRAM, software versions, then the MAC address.
    add("SRAM", "%u Ko", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024));      // Free
    add("Bloc int.", "%u Ko",
        (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024));               // Largest block
    add("PSRAM", "%.1f Mo", heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / MO);                                    // Free
    add("Fréq. PSRAM", "%d MHz", CONFIG_SPIRAM_SPEED);                                   // Configured (menuconfig)
    // ESP-IDF's "git describe" (e.g. v6.3-dev-655-gc5e77756710, v6.1.1) without the commit hash, to fit in the column
    // and still show a development version (MAJOR.MINOR.PATCH would print v6.3.0 for v6.3-dev)
    char idf[32];
    strlcpy(idf, esp_get_idf_version(), sizeof(idf));
    char *hash = strstr(idf, "-g");
    if (hash != NULL) *hash = '\0';
    add("ESP-IDF", "%s", idf);
    add("LVGL", "v%d.%d.%d", lv_version_major(), lv_version_minor(), lv_version_patch());
    // Build: ESP-IDF's "git describe" (e.g. d3406c7, v1.0, v1.0-3-g1a2b3c4), "-dirty" shortened to "*" to fit in the
    // column (full version in the console command "detail")
    char build[32];
    strlcpy(build, esp_app_get_description()->version, sizeof(build));
    char *dirty = strstr(build, "-dirty");
    if (dirty != NULL) strcpy(dirty, "*");
    add("Build", "%s", build);
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        add("MAC", "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        add("MAC", "--");
    }

    lv_label_set_text(ui_Label17, names);
    if (ui_Label18 != NULL) lv_label_set_text(ui_Label18, values);
}

// =========================================================================
// Screen navigation: a horizontal swipe moves along Player - Source (audio feed) - Radio - Music (µSD) - Game of Life - System (Setting), and
// wraps around in both directions. Finger towards the left: next screen; towards the right: previous one. The Wi-Fi screen is reached
// from System (its own button) and comes back there. The Game of Life only exists while shown (created by life_show,
// deleted when left).
// =========================================================================

enum { NAV_PLAYER = 0, NAV_AUDIO, NAV_RADIO, NAV_MUSIC, NAV_LIFE, NAV_SYSTEM, NAV_COUNT };

static int nav_current(void)
{
    lv_obj_t *scr = lv_screen_active();
    if (scr != NULL && scr == PlayerScreen_get()) return NAV_PLAYER;
    if (scr != NULL && scr == RadioScreen_get()) return NAV_RADIO;
    if (scr != NULL && scr == MusicScreen_get()) return NAV_MUSIC;
    if (scr != NULL && scr == AudioScreen_get()) return NAV_AUDIO;
    if (life_is_running() && scr == lv_obj_get_screen(s_life->canvas)) return NAV_LIFE;
    if (scr != NULL && scr == ui_Setting) return NAV_SYSTEM;
    return -1;
}

const char *GuiEngine_screenName(void)
{
    static const char *const names[NAV_COUNT] = {"lecteur", "source", "radio", "musique", "vie", "systeme"};
    if (LcdDriver_screen_is_asleep()) return "veille";
    if (VideoPlayer_isActive()) return "demo";
    if (VideoPlayer_inMenu()) return "menu-demo";
    const int n = nav_current();
    return n >= 0 ? names[n] : "autre";
}

static void nav_go(int to)
{
    const bool leaving_life = life_is_running();
    if (leaving_life) life_stop();   // Its screen is deleted at the end of the animation (auto_del below)
    switch (to) {
        case NAV_PLAYER:
            lv_screen_load_anim(PlayerScreen_get(), LV_SCREEN_LOAD_ANIM_FADE_ON, 100, 0, leaving_life);
            break;
        case NAV_RADIO:
            lv_screen_load_anim(RadioScreen_get(), LV_SCREEN_LOAD_ANIM_FADE_ON, 100, 0, leaving_life);
            break;
        case NAV_MUSIC:
            lv_screen_load_anim(MusicScreen_get(), LV_SCREEN_LOAD_ANIM_FADE_ON, 100, 0, leaving_life);
            break;
        case NAV_AUDIO:
            lv_screen_load_anim(AudioScreen_get(), LV_SCREEN_LOAD_ANIM_FADE_ON, 100, 0, leaving_life);
            break;
        case NAV_LIFE:
            life_show();
            break;
        case NAV_SYSTEM:
            if (ui_Setting != NULL) lv_screen_load_anim(ui_Setting, LV_SCREEN_LOAD_ANIM_FADE_ON, 100, 0, leaving_life);
            break;
    }
}

static void nav_gesture_cb(lv_event_t *e)
{
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) return;
    lv_display_t *disp = lv_display_get_default();
    if (disp->scr_to_load != NULL) return;   // Change already in progress
    const int cur = nav_current();
    if (cur < 0) return;
    const lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    int to;
    if (dir == LV_DIR_LEFT) to = (cur + 1) % NAV_COUNT;                      // After the last one: the first
    else if (dir == LV_DIR_RIGHT) to = (cur + NAV_COUNT - 1) % NAV_COUNT;    // Before the first one: the last
    else return;
    lv_indev_wait_release(indev);   // No click on the new screen at the end of the swipe
    nav_go(to);
}

// Back button text: arrow + "Retour". LV_SYMBOL_LEFT does not exist in JetBrains Mono: copy of the label font with
// Montserrat 14 as fallback (used only for the missing characters). font: static copy kept for the label's lifetime.
static void back_label_init(lv_obj_t *label, lv_font_t *font)
{
    if (label == NULL) return;
    *font = *lv_obj_get_style_text_font(label, LV_PART_MAIN);
    font->fallback = &lv_font_montserrat_14;
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    lv_label_set_text(label, LV_SYMBOL_LEFT " Retour");
}

static void back_labels_init(void)
{
    static lv_font_t s_font_back_wifi;
    back_label_init(ui_LblBtnWifiBack, &s_font_back_wifi);
}

// Bad Apple button of the Setting screen, on the right of Wi-Fi: SquareLine's former Back button (useless since the
// swipes), renamed here so that a new SquareLine export does not undo it.
static void bad_apple_clicked_cb(lv_event_t *e)
{
    VideoPlayer_menu(VIDEO_DEMO_BAD_APPLE);
}

static void bad_apple_button_init(void)
{
    if (ui_BTN_Settings3 == NULL || ui_LblBtnBackSys == NULL) return;
    lv_label_set_text(ui_LblBtnBackSys, "Bad Apple");
    lv_obj_add_event_cb(ui_BTN_Settings3, bad_apple_clicked_cb, LV_EVENT_CLICKED, NULL);
}

// Same as ui_init() (ui.c, generated by SquareLine), with the LVGL objects of the screens created in PSRAM (malloc in
// PSRAM first): internal SRAM is kept for the WiFi and LVGL rendering. Keep it identical to ui_init() if SquareLine
// adds a screen or changes the theme. The home screen (player) is loaded afterwards by PlayerScreen_show().
static void ui_init_psram(void)
{
    lv_display_t *dispp = lv_display_get_default();
    lv_theme_t *theme = lv_theme_default_init(dispp, lv_palette_main(LV_PALETTE_BLUE), lv_palette_main(LV_PALETTE_RED),
                                              true, LV_FONT_DEFAULT);
    lv_display_set_theme(dispp, theme);

    heap_caps_malloc_extmem_enable(0);
    ui_Setting_screen_init();
    ui_Wifi_screen_init();
    ui____initial_actions0 = lv_obj_create(NULL);
    heap_caps_malloc_extmem_enable(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
}

// =========================================================================
// LVGL benchmark (console "ui benchmark")
// Runs in the LVGL task, on the same display as the UI: any optimisation measured here applies to the UI too. Nothing
// benchmark-specific in the pipeline.
// =========================================================================
static volatile bool s_benchmark_requested = false;
static bool s_benchmark_running = false;
static lv_timer_t *s_ui_timers[4] = {};   // Battery, clock, time left, Wi-Fi screen: paused during the benchmark

void GuiEngine_requestBenchmark(void)
{
    s_benchmark_requested = true;   // Handled by benchmark_check_cb (LVGL context)
}

static void benchmark_end_cb(const lv_demo_benchmark_summary_t *summary)
{
#if LV_USE_PROFILER
    lvprof_stop();
#endif
    printf("\r\n===== Benchmark LVGL %d.%d.%d - %dx%d =====\r\n", LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH,
           SCREEN_WIDTH, SCREEN_HEIGHT);
    printf("%-34s %5s %5s %8s %8s\r\n", "Scene", "FPS", "CPU%", "Render", "Flush");
    for (const lv_demo_benchmark_scene_dsc_t *scene = summary->scenes; scene->create_cb != NULL; scene++) {
        if (scene->measurement_cnt == 0) {
            printf("%-34s %5s\r\n", scene->name, "N/A");
            continue;
        }
        printf("%-34s %5lu %5lu %6lums %6lums\r\n", scene->name,
               (unsigned long)(scene->fps_avg / scene->measurement_cnt),
               (unsigned long)(scene->cpu_avg_usage / scene->measurement_cnt),
               (unsigned long)(scene->render_avg_time / scene->measurement_cnt),
               (unsigned long)(scene->flush_avg_time / scene->measurement_cnt));
    }
    // The total_avg_* are sums of the per-scene averages: LVGL divides them by valid_scene_cnt
    const int32_t n = summary->valid_scene_cnt > 0 ? summary->valid_scene_cnt : 1;
    printf("%-34s %5ld %5ld %6ldms %6ldms   (%ld scènes)\r\n", "MOYENNE",
           (long)(summary->total_avg_fps / n), (long)(summary->total_avg_cpu / n),
           (long)(summary->total_avg_render_time / n), (long)(summary->total_avg_flush_time / n),
           (long)summary->valid_scene_cnt);
#if LV_USE_PROFILER
    // Profile per scene (lib/LvProfiler): only in a diagnostic build with CONFIG_LV_USE_PROFILER=y
    const char *names[32];
    int nb_scenes = 0;
    for (const lv_demo_benchmark_scene_dsc_t *scene = summary->scenes; scene->create_cb != NULL && nb_scenes < 32; scene++) {
        names[nb_scenes++] = scene->name;
    }
    lvprof_print(names, nb_scenes);
#endif
    printf("Benchmark terminé. Tapez 'restart' pour revenir à l'interface.\r\n");

    lv_demo_benchmark_summary_display(summary);   // Summary on the screen too
    s_benchmark_running = false;
}

// Console "ui perf": LVGL measurements (sysmon) of the displayed screen, one line per second
// =========================================================================
static volatile int s_uiperf_request = -1;   // -1: nothing to do, 0: off, 1: on (handled in the LVGL task)
#if LV_USE_PERF_MONITOR
static lv_observer_t *s_uiperf_observer = nullptr;
static uint32_t s_uiperf_inv_px = 0;   // Pixels invalidated since the last line (before LVGL merges the areas)

static uint32_t s_uiperf_frames = 0, s_uiperf_areas = 0, s_uiperf_full = 0;

static void uiperf_invalidate_cb(lv_event_t *e)
{
    const lv_area_t *area = static_cast<const lv_area_t *>(lv_event_get_param(e));
    if (area != NULL) s_uiperf_inv_px += lv_area_get_size(area);
}

// Start of each refresh: number of areas to redraw, and whole screen (overflow of the 32 areas)?
static void uiperf_refr_start_cb(lv_event_t *e)
{
    const lv_display_t *disp = static_cast<lv_display_t *>(lv_event_get_target(e));
    if (disp->inv_p == 0) return;
    s_uiperf_frames++;
    s_uiperf_areas += disp->inv_p;
    for (uint32_t i = 0; i < disp->inv_p; i++) {
        if (lv_area_get_width(&disp->inv_areas[i]) >= disp->hor_res &&
            lv_area_get_height(&disp->inv_areas[i]) >= disp->ver_res) {
            s_uiperf_full++;
            break;
        }
    }
}

static void uiperf_observer_cb(lv_observer_t *observer, lv_subject_t *subject)
{
    const lv_sysmon_perf_info_t *info = static_cast<const lv_sysmon_perf_info_t *>(lv_subject_get_pointer(subject));
    const lv_display_t *disp = lv_display_get_default();
    printf("ui perf : %2lu FPS, %3lu %% CPU, rendu %3lu ms, flush %2lu ms | SRAM principale libre %u o (bloc %u)"
           " | invalidé %lu kpx/s, écran préc. %s | %lu images, %lu zones/image, %lu plein écran\r\n",
           (unsigned long)info->calculated.fps, (unsigned long)info->calculated.cpu,
           (unsigned long)info->calculated.render_avg_time, (unsigned long)info->calculated.flush_avg_time,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
           (unsigned long)(s_uiperf_inv_px / 1000), disp->prev_scr != NULL ? "OUI" : "non",
           (unsigned long)s_uiperf_frames, (unsigned long)(s_uiperf_frames ? s_uiperf_areas / s_uiperf_frames : 0),
           (unsigned long)s_uiperf_full);
    uint32_t fb_frames, fb_dropped, fb_sync_kpx, fb_sync_ms, fb_full;
    LcdDriver_fb_stats(&fb_frames, &fb_dropped, &fb_sync_kpx, &fb_sync_ms, &fb_full);
    printf("          triple tampon : %lu images, %lu remplacées, copie %lu kpx en %lu ms, %lu copies complètes\r\n",
           (unsigned long)fb_frames, (unsigned long)fb_dropped, (unsigned long)fb_sync_kpx, (unsigned long)fb_sync_ms,
           (unsigned long)fb_full);
    s_uiperf_inv_px = 0;
    s_uiperf_frames = s_uiperf_areas = s_uiperf_full = 0;
}
#endif

void GuiEngine_requestUiPerf(bool on)
{
    s_uiperf_request = on ? 1 : 0;
}

// Console measurements ("ui perf", "ui benchmark"): screen woken up and kept awake, otherwise an asleep screen renders
// nothing and the figures are 0 ms. LVGL task only.
static void measure_keep_screen_awake(bool keep)
{
    if (keep) LcdDriver_screen_sleep(false);
    s_screen_hold = keep ? 1 : 2;
}

static void uiperf_check(void)
{
    const int request = s_uiperf_request;
    if (request < 0) return;
    s_uiperf_request = -1;
    measure_keep_screen_awake(request == 1);
#if LV_USE_PERF_MONITOR
    // LVGL 9.6: the subject is a pointer, created by lv_sysmon_show_performance() when the display is created
    lv_subject_t *perf_subject = lv_display_get_default()->perf_sysmon_backend.subject;
    if (request == 1 && s_uiperf_observer == nullptr && perf_subject == nullptr) {
        printf("ui perf indisponible : moniteur de performance LVGL absent\n");
    } else if (request == 1 && s_uiperf_observer == nullptr) {
        s_uiperf_observer = lv_subject_add_observer(perf_subject, uiperf_observer_cb, NULL);
        s_uiperf_inv_px = 0;
        lv_display_add_event_cb(lv_display_get_default(), uiperf_invalidate_cb, LV_EVENT_INVALIDATE_AREA, NULL);
        lv_display_add_event_cb(lv_display_get_default(), uiperf_refr_start_cb, LV_EVENT_REFR_START, NULL);
#if LV_USE_PROFILER
        lvprof_start(true);   // Diagnostic build: profile of the displayed screen until "ui perf off"
#endif
    } else if (request == 0 && s_uiperf_observer != nullptr) {
        lv_observer_remove(s_uiperf_observer);
        s_uiperf_observer = nullptr;
        lv_display_remove_event_cb_with_user_data(lv_display_get_default(), uiperf_invalidate_cb, NULL);
        lv_display_remove_event_cb_with_user_data(lv_display_get_default(), uiperf_refr_start_cb, NULL);
#if LV_USE_PROFILER
        lvprof_stop();
        static const char *const name[] = {"Interface (ui perf)"};
        lvprof_print(name, 1);
#endif
    }
#else
    printf("ui perf : CONFIG_LV_USE_PERF_MONITOR désactivé\r\n");
#endif
}

static void benchmark_check_cb(lv_timer_t *timer)
{
    uiperf_check();
    if (!s_benchmark_requested || s_benchmark_running) return;
    s_benchmark_requested = false;
    s_benchmark_running = true;
    measure_keep_screen_awake(true);   // Until "restart"

    for (lv_timer_t *t : s_ui_timers) {
        if (t != NULL) lv_timer_pause(t);
    }
    // The benchmark cleans the active screen (lv_obj_clean): it gets a new empty screen of its own, so the player and
    // audio screens, kept for the whole run, keep their objects (their timers updated deleted labels: crash,
    // 2026-12-12). The Game of Life is stopped and its screen deleted.
    lv_obj_t *game = life_is_running() ? life_stop() : NULL;
    lv_screen_load(lv_obj_create(NULL));
    if (game != NULL) lv_obj_delete_async(game);
    printf("Benchmark LVGL en cours (quelques minutes)...\r\n");
    lv_demo_benchmark_set_end_cb(benchmark_end_cb);
#if LV_USE_PROFILER
    lvprof_start(false);
#endif
    lv_demo_benchmark();
}


// =========================================================================
// Initialisation of the screen, the touch and LVGL.
// Called from the LVGL_Render task (core 1): ESP-IDF attaches each interrupt to the core that installs it, so the
// ISRs of the RGB panel (bounce buffers), the touch I2C and the PPA stay off core 0.
// =========================================================================
static void gui_hw_init(void)
{
    // Screen and touch hardware
    ESP_ERROR_CHECK(LcdDriver_init());

    // Render buffer (fast internal SRAM). my_flush_cb starts the PPA rotation without waiting for it; with
    // LV_BUF_COUNT = 2, LVGL renders the next strip in the other buffer meanwhile (mixed measured gain and WiFi
    // authentication failures with 2 x 48 lines: kept at 1 buffer of 72 lines, 2026-11-06).
    // Mezz-Audio, 2026-12-11: 32 lines (51 KB). With 72 lines (115 KB) the Bluetooth Classic controller could not get
    // its internal SRAM (52 KB) and the board rebooted in a loop. Audio comes first; check the UI stays fluid.
    // 2026-12-12: 48 lines (75 KB) = 1/10 of the screen, the size below which the LVGL benchmark warns. Possible since
    // the RGB panel reads the PSRAM frame buffers by DMA without its 77 KB of internal bounce buffers.
    // Size in lines x 2 bytes/pixel (RGB565): sizeof(lv_color_t) is 3 in LVGL 9 (RGB888).
    constexpr uint32_t LV_BUF_LINES = 48;
    constexpr uint32_t LV_BUF_COUNT = 1;
    uint32_t buf_byte_size = SCREEN_WIDTH * LV_BUF_LINES * 2;

    buf1 = (lv_color_t *)heap_caps_aligned_alloc(CONFIG_LV_DRAW_BUF_ALIGN, buf_byte_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (LV_BUF_COUNT > 1) {
        buf2 = (lv_color_t *)heap_caps_aligned_alloc(CONFIG_LV_DRAW_BUF_ALIGN, buf_byte_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    }

    if (buf1 == nullptr || (LV_BUF_COUNT > 1 && buf2 == nullptr)) {
        ESP_LOGE(TAG, "Erreur Critique : Allocation mémoire interne SRAM échouée !");
        while(1) { vTaskDelay(pdMS_TO_TICKS(1000)); }
    }

    // LVGL
    lv_init();
    lv_tick_set_cb(my_tick);

    // Display
    lv_display_t * disp = lv_display_create(SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(disp, (lv_display_flush_cb_t)my_flush_cb);
    lv_display_set_buffers(disp, buf1, buf2, buf_byte_size, LV_DISPLAY_RENDER_MODE_PARTIAL);
#if LV_USE_PERF_MONITOR
    // Performance monitor: the measurements continue (the benchmark uses them), but nothing is shown on the screen
    // or written on the console (LV_USE_PERF_MONITOR_LOG_MODE disabled)
    lv_sysmon_hide_performance(disp);
#endif

    // Touch input device
    lv_indev_t * indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, (lv_indev_read_cb_t)LcdDriver_touch_read);
}

// Main initialisation
void GuiEngine_init(void)
{
    ESP_LOGI(TAG, "Initialisation du moteur graphique...");

    // Task watchdog (ESP-IDF v6)
    esp_task_wdt_config_t wdt_config = {
        .timeout_ms = 30000,
        .idle_core_mask = (1 << 0), // Watches core 0
        .trigger_panic = true
    };
    esp_task_wdt_reconfigure(&wdt_config);
    esp_task_wdt_add_user("gui_wdt_user", &wdt_user_handle);

    // FreeRTOS software timer that feeds the WDT
    TimerHandle_t wdt_timer = xTimerCreate("wdt_feeder", pdMS_TO_TICKS(1000), pdTRUE, (void*)0, watchdog_feeder_timer_cb);
    if (wdt_timer != NULL) {
        xTimerStart(wdt_timer, 0);
    }

    // Display task (pinned to core 1): initialises the hardware, then renders
    xTaskCreatePinnedToCore(
        [](void* pvParameters) {
            gui_hw_init();

            // SquareLine screens (Setting, Wifi) in PSRAM, then the audio screen as home screen. GuiEngine_init is
            // only released afterwards, so that no other task allocates while malloc prefers PSRAM.
            ui_init_psram();
            back_labels_init();
            system_card_init();
            s_ui_timers[3] = WifiScreen_init();   // Wi-Fi screen: wifi_ui task (core 1) and its result timer
            bad_apple_button_init();
            if (ui_Setting != NULL) {
                lv_obj_add_event_cb(ui_Setting, setting_screen_load_cb, LV_EVENT_SCREEN_LOAD_START, NULL);
                lv_obj_add_event_cb(ui_Setting, nav_gesture_cb, LV_EVENT_GESTURE, NULL);
            }
            // Screens built in code: their LVGL objects in PSRAM too (malloc in PSRAM first, as ui_init_psram),
            // before the audio and the Bluetooth start (no other task allocates meanwhile). About 20 KB of internal
            // SRAM kept for the Bluetooth controller and the WiFi.
            heap_caps_malloc_extmem_enable(0);
            AudioScreen_show();    // Built (kept for the whole run), then the home screen on top
            lv_obj_add_event_cb(AudioScreen_get(), nav_gesture_cb, LV_EVENT_GESTURE, NULL);
            RadioScreen_create();
            lv_obj_add_event_cb(RadioScreen_get(), nav_gesture_cb, LV_EVENT_GESTURE, NULL);
            MusicScreen_create();
            lv_obj_add_event_cb(MusicScreen_get(), nav_gesture_cb, LV_EVENT_GESTURE, NULL);
            PlayerScreen_show();   // Home screen: the player
            lv_obj_add_event_cb(PlayerScreen_get(), nav_gesture_cb, LV_EVENT_GESTURE, NULL);
            heap_caps_malloc_extmem_enable(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);

            // Hardware and screens ready: GuiEngine_init released
            xTaskNotifyGive((TaskHandle_t)pvParameters);

            // Setting screen: time (Label12) every second
            update_clock(NULL);
            s_ui_timers[1] = lv_timer_create(update_clock, 1000, NULL);

            // Battery gauge (MAX17055): configuration at boot, then the firmware protection and the BATTERIE card every
            // 200 ms, the time left and the wear every second
            FuelGauge_init(LcdDriver_get_i2c_bus());
            update_battery(NULL);
            s_ui_timers[0] = lv_timer_create(update_battery, BATTERY_PERIOD_MS, NULL);
            update_battery_tte(NULL);
            s_ui_timers[2] = lv_timer_create(update_battery_tte, 1000, NULL);

            // Screen sleep after 5 min without a touch
            lv_timer_create(update_backlight, 250, NULL);

            // Console "ui benchmark" and "ui perf": checks the requests every 100 ms (LVGL is not thread-safe)
            lv_timer_create(benchmark_check_cb, 100, NULL);

            while (1) {
                // Sleeps until the next LVGL timer (at least 1 tick, at most 30 ms)
                uint32_t idle_ms = lv_timer_handler();
                if (idle_ms > 30) {
                    idle_ms = 30;
                }
                const TickType_t idle_ticks = pdMS_TO_TICKS(idle_ms);
                vTaskDelay(idle_ticks > 0 ? idle_ticks : 1);
            }
        },
        "LVGL_Render",
        8192, // 8 KB stack
        xTaskGetCurrentTaskHandle(),
        5,
        NULL,
        1
    );

    // Waits for the end of the display initialisation to keep a sequential boot
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    ESP_LOGI(TAG, "SRAM interne libre : %u octets", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    ESP_LOGI(TAG, "Moteur graphique LVGL démarré");
}
