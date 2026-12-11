// Wi-Fi screen (SquareLine screen "Wifi", lib/UI/screens/ui_Wifi.c): networks in range, choice of a network,
// password, connection, Wi-Fi switch. The SquareLine event functions (ui_events.h, "Dont_export_function") are
// written here.
//
// LVGL is not thread-safe, and a scan (a few seconds) or a connection (connection + time sync: up to about a minute)
// would block the display: they run in the wifi_ui task, pinned to core 1 (ESP-IDF attaches the WiFi interrupts to
// the core that starts the driver). The task hands its result back through s_result; an LVGL timer (100 ms) applies it
// to the screen. One operation at a time: the buttons are disabled while one runs.
//
// The WiFi is never left connected: the driver only exists for the duration of each operation (MyWifi.cpp, internal
// SRAM kept for LVGL). The status shows the result of the last attempt.
#include <atomic>
#include <cstdio>
#include <cstring>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "MyWifi.h"
#include "WifiScreen.h"

extern "C" {
    #include "ui.h"
}

static const char *TAG = "WifiScreen";

static constexpr int MAX_NETS = 20;   // Rows of the list (networks in range, strongest first)

// Colours of the list rows (INSTRUCTIONS_CLAUDE_CODE_V01.md)
static constexpr uint32_t COLOR_ROW_BG = 0x1C1F23;
static constexpr uint32_t COLOR_ROW_BG_PRESSED = 0x262A2F;
static constexpr uint32_t COLOR_ROW_BORDER = 0x302E3C;
static constexpr uint32_t COLOR_SEL_BG = 0x1C2A1E;
static constexpr uint32_t COLOR_SEL_BORDER = 0x3DBE31;
static constexpr uint32_t COLOR_SECONDARY = 0x9AA0A6;
static constexpr uint32_t COLOR_OK = 0x3DBE31;
// Disabled buttons and password field (INSTRUCTIONS_CLAUDE_CODE_V04.md)
static constexpr uint32_t COLOR_DISABLED_BG = 0x16191C;
static constexpr uint32_t COLOR_DISABLED_BORDER = 0x262430;
static constexpr uint32_t COLOR_DISABLED_TEXT = 0x5F656B;

// Requests to the wifi_ui task
enum class Cmd : uint8_t { Scan, Connect };
struct Request {
    Cmd cmd;
    char ssid[33];
    char password[65];
};
static QueueHandle_t s_queue = nullptr;

// Results of the wifi_ui task. Written by the task, then s_result is set (release); read by the LVGL timer after
// s_result (acquire). The task only writes them again for a new request, which the screen only sends once the
// previous result has been read (s_busy).
enum : int { RESULT_NONE, RESULT_SCAN, RESULT_CONNECT };
static std::atomic<int> s_result{RESULT_NONE};
static WifiScanResult s_scan[MAX_NETS];
static int s_scan_count = 0;
static WifiConnectInfo s_conn_info;
static esp_err_t s_conn_err = ESP_OK;

// State of the screen (LVGL task only)
static bool s_busy = false;                  // Request sent, result not received yet
static bool s_list_valid = false;            // s_rows comes from a scan (false: empty list)
static WifiScanResult s_rows[MAX_NETS];      // Networks shown (copy of s_scan, the task may overwrite it)
static int s_row_count = 0;
static char s_selected[33] = "";             // SSID chosen ("" = none)
static lv_obj_t *s_selected_row = nullptr;
static lv_color_t s_state_color;             // lblWifiState colour from SquareLine (restored after a success)
static lv_style_t s_style_row, s_style_row_pressed, s_style_row_sel;


// =========================================================================
// wifi_ui task (core 1)
// =========================================================================

static void wifi_ui_task(void *)
{
    Request req;
    for (;;) {
        if (xQueueReceive(s_queue, &req, portMAX_DELAY) != pdTRUE) continue;
        if (req.cmd == Cmd::Scan) {
            s_scan_count = MyWifiScanNetworks(s_scan, MAX_NETS);
            s_result.store(RESULT_SCAN, std::memory_order_release);
        } else {
            s_conn_err = MyWifiConnect(req.ssid, req.password, &s_conn_info);
            s_result.store(RESULT_CONNECT, std::memory_order_release);
        }
        memset(&req, 0, sizeof(req));   // Password not left on the stack
    }
}


// =========================================================================
// Screen (LVGL task)
// =========================================================================

static void label_set_if_changed(lv_obj_t *label, const char *text)
{
    if (label != NULL && strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}

// Status card: "Statut \n IP \n Signal" values; green only for a successful attempt
static void state_show(const char *text, bool ok = false)
{
    label_set_if_changed(ui_lblWifiState, text);
    lv_obj_set_style_text_color(ui_lblWifiState, ok ? lv_color_hex(COLOR_OK) : s_state_color, LV_PART_MAIN);
}

static void keyboard_hide(void)
{
    if (ui_KbdWifi != NULL) lv_obj_set_hidden(ui_KbdWifi, true);
    if (ui_TaWifiPwd != NULL) lv_obj_remove_state(ui_TaWifiPwd, LV_STATE_FOCUSED);
}

// Disabled look of our own (INSTRUCTIONS_CLAUDE_CODE_V04.md): the dark default theme puts a 50 % grey recolor on any
// disabled widget (styles.disabled), which washed out the dark buttons. label (may be NULL) is disabled with obj.
static void disabled_style_init(lv_obj_t *obj, lv_obj_t *label, bool button)
{
    const lv_style_selector_t disabled = (lv_style_selector_t)LV_PART_MAIN | LV_STATE_DISABLED;
    lv_obj_set_style_recolor_opa(obj, LV_OPA_TRANSP, disabled);
    if (button) {
        lv_obj_set_style_bg_color(obj, lv_color_hex(COLOR_DISABLED_BG), disabled);
        lv_obj_set_style_border_color(obj, lv_color_hex(COLOR_DISABLED_BORDER), disabled);
    }
    lv_obj_set_style_text_color(label != NULL ? label : obj, lv_color_hex(COLOR_DISABLED_TEXT), disabled);
}

static void set_disabled(lv_obj_t *obj, lv_obj_t *label, bool disabled)
{
    lv_obj_set_state(obj, LV_STATE_DISABLED, disabled);
    if (label != NULL) lv_obj_set_state(label, LV_STATE_DISABLED, disabled);
}

// Switch, buttons and their labels from the current state
static void controls_update(void)
{
    const bool enabled = MyWifiIsEnabled();
    lv_obj_set_state(ui_SwWifi, LV_STATE_CHECKED, enabled);   // No VALUE_CHANGED event: WifiOn/Off not called
    set_disabled(ui_BtnWifiScan, ui_LblBtnWifiScan, !enabled || s_busy);
    set_disabled(ui_BtnWifiConnect, ui_LblBtnWifiConnect, !enabled || s_busy || s_selected[0] == '\0');
    set_disabled(ui_TaWifiPwd, NULL, !enabled);
    label_set_if_changed(ui_lblWifiSsid, s_selected[0] ? s_selected : "-");
}

static void row_clicked_cb(lv_event_t *e)
{
    lv_obj_t *row = lv_event_get_current_target_obj(e);
    const int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_row_count) return;
    if (s_selected_row != NULL) lv_obj_remove_style(s_selected_row, &s_style_row_sel, LV_PART_MAIN);
    lv_obj_add_style(row, &s_style_row_sel, LV_PART_MAIN);
    s_selected_row = row;
    strlcpy(s_selected, s_rows[i].ssid, sizeof(s_selected));
    controls_update();
}

// One clickable row: SSID (Medium), security (Small, grey), RSSI on the right
static void row_create(int i)
{
    const WifiScanResult &net = s_rows[i];
    lv_obj_t *row = lv_obj_create(ui_WifiList);
    lv_obj_remove_style_all(row);
    lv_obj_add_style(row, &s_style_row, LV_PART_MAIN);
    lv_obj_add_style(row, &s_style_row_pressed, (lv_style_selector_t)LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_size(row, 356, 56);
    lv_obj_set_scrollable(row, false);
    lv_obj_set_clickable(row, true);
    lv_obj_add_event_cb(row, row_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

    lv_obj_t *ssid = lv_label_create(row);
    lv_obj_set_style_text_font(ssid, &ui_font_Medium, LV_PART_MAIN);
    lv_label_set_long_mode(ssid, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(ssid, 250);
    lv_obj_set_pos(ssid, 12, 9);
    lv_label_set_text(ssid, net.ssid);

    lv_obj_t *security = lv_label_create(row);
    lv_obj_set_style_text_font(security, &ui_font_Small, LV_PART_MAIN);
    lv_obj_set_style_text_color(security, lv_color_hex(COLOR_SECONDARY), LV_PART_MAIN);
    lv_obj_set_pos(security, 12, 32);
    lv_label_set_text_fmt(security, "%s%s", net.secured ? "Sécurisé" : "Ouvert", net.saved ? " · enregistré" : "");

    lv_obj_t *rssi = lv_label_create(row);
    lv_obj_set_style_text_font(rssi, &ui_font_Medium, LV_PART_MAIN);
    lv_obj_align(rssi, LV_ALIGN_RIGHT_MID, -12, 0);
    lv_label_set_text_fmt(rssi, "%d dBm", net.rssi);

    if (strcmp(net.ssid, s_selected) == 0) {
        lv_obj_add_style(row, &s_style_row_sel, LV_PART_MAIN);
        s_selected_row = row;
    }
}

// Rebuilds the list from s_rows (message instead of the rows if the scan failed or found nothing)
static void list_fill(const char *message)
{
    lv_obj_clean(ui_WifiList);
    s_selected_row = nullptr;
    // Objects of the list in PSRAM, like the screens (ui_init_psram): internal SRAM is kept for the WiFi and LVGL
    // rendering. Short window: only the LVGL task allocates in it.
    heap_caps_malloc_extmem_enable(0);
    if (message != nullptr) {
        lv_obj_t *label = lv_label_create(ui_WifiList);
        lv_obj_set_style_text_color(label, lv_color_hex(COLOR_SECONDARY), LV_PART_MAIN);
        lv_label_set_text(label, message);
    } else {
        for (int i = 0; i < s_row_count; i++) row_create(i);
    }
    heap_caps_malloc_extmem_enable(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
}

static void list_clear(void)
{
    s_list_valid = false;
    s_row_count = 0;
    lv_obj_clean(ui_WifiList);
    s_selected_row = nullptr;
}

// Result of the wifi_ui task, applied in the LVGL task
static void result_check_cb(lv_timer_t *timer)
{
    const int result = s_result.exchange(RESULT_NONE, std::memory_order_acquire);
    if (result == RESULT_NONE) return;
    s_busy = false;

    if (result == RESULT_SCAN) {
        lv_label_set_text(ui_LblBtnWifiScan, "Rechercher");
        if (!MyWifiIsEnabled()) {
            list_clear();
        } else if (s_scan_count < 0) {
            s_row_count = 0;
            s_list_valid = false;
            list_fill("Recherche impossible");
        } else {
            s_row_count = s_scan_count;
            memcpy(s_rows, s_scan, sizeof(WifiScanResult) * s_row_count);
            s_list_valid = true;
            list_fill(s_row_count == 0 ? "Aucun réseau trouvé" : nullptr);
        }
    } else {
        char text[64];
        if (!MyWifiIsEnabled()) {
            state_show("Désactivé\n-\n-");
        } else if (s_conn_err == ESP_OK) {
            snprintf(text, sizeof(text), "Connecté, heure à jour\n%s\n%d dBm", s_conn_info.ip, s_conn_info.rssi);
            state_show(text, true);
        } else if (s_conn_info.got_ip) {
            snprintf(text, sizeof(text), "Connecté, heure non à jour\n%s\n%d dBm", s_conn_info.ip, s_conn_info.rssi);
            state_show(text);
        } else {
            state_show("Échec\n-\n-");
        }
        ESP_LOGI(TAG, "Connexion à \"%s\" : %s", s_selected, esp_err_to_name(s_conn_err));
        // The network is saved now (even after a failure): its row shows it
        for (int i = 0; i < s_row_count; i++) {
            if (strcmp(s_rows[i].ssid, s_selected) == 0) s_rows[i].saved = true;
        }
        if (s_list_valid && MyWifiIsEnabled()) list_fill(nullptr);
    }
    controls_update();
}

// Screen shown: switch and buttons from the WiFi state (MyWifiInit reads it from NVS after the screens are created)
static void screen_load_cb(lv_event_t *e)
{
    if (!s_busy && !MyWifiIsEnabled()) {
        list_clear();
        state_show("Désactivé\n-\n-");
    } else if (!s_busy && strncmp(lv_label_get_text(ui_lblWifiState), "Désactivé", 10) == 0) {
        state_show("Non connecté\n-\n-");
    }
    controls_update();
}

static void screen_unload_cb(lv_event_t *e)
{
    keyboard_hide();
}

// Keyboard: ✓ (READY) or ✕ (CANCEL) closes it
static void keyboard_cb(lv_event_t *e)
{
    keyboard_hide();
}


// =========================================================================
// SquareLine events (ui_events.h)
// =========================================================================

extern "C" void WifiScan(lv_event_t *e)
{
    if (s_busy || !MyWifiIsEnabled()) return;
    Request req = {};
    req.cmd = Cmd::Scan;
    if (xQueueSend(s_queue, &req, 0) != pdTRUE) return;
    s_busy = true;
    lv_label_set_text(ui_LblBtnWifiScan, "Recherche...");
    controls_update();
}

extern "C" void WifiConnect(lv_event_t *e)
{
    if (s_busy || !MyWifiIsEnabled() || s_selected[0] == '\0') return;
    const char *password = lv_textarea_get_text(ui_TaWifiPwd);

    // A secured network that is not saved yet needs a password
    for (int i = 0; i < s_row_count; i++) {
        if (strcmp(s_rows[i].ssid, s_selected) == 0 && s_rows[i].secured && !s_rows[i].saved && password[0] == '\0') {
            state_show("Mot de passe requis\n-\n-");
            return;
        }
    }

    Request req = {};
    req.cmd = Cmd::Connect;
    strlcpy(req.ssid, s_selected, sizeof(req.ssid));
    strlcpy(req.password, password, sizeof(req.password));
    const bool sent = (xQueueSend(s_queue, &req, 0) == pdTRUE);
    memset(&req, 0, sizeof(req));
    if (!sent) return;

    // Password field emptied at once: the task has its copy
    lv_textarea_set_text(ui_TaWifiPwd, "");
    keyboard_hide();
    s_busy = true;
    state_show("Connexion...\n-\n-");
    controls_update();
}

extern "C" void WifiOn(lv_event_t *e)
{
    MyWifiSetEnabled(true);
    if (!s_busy) state_show("Non connecté\n-\n-");
    controls_update();
}

extern "C" void WifiOff(lv_event_t *e)
{
    // An operation in progress ends normally; its result is not shown
    MyWifiSetEnabled(false);
    keyboard_hide();
    lv_textarea_set_text(ui_TaWifiPwd, "");
    list_clear();
    state_show("Désactivé\n-\n-");
    controls_update();
}

extern "C" void WifiPwdEdit(lv_event_t *e)
{
    if (!MyWifiIsEnabled()) return;
    lv_obj_set_hidden(ui_KbdWifi, false);
}


// =========================================================================
// Initialisation
// =========================================================================

lv_timer_t *WifiScreen_init(void)
{
    if (ui_Wifi == NULL) return NULL;

    s_queue = xQueueCreate(2, sizeof(Request));
    if (s_queue == nullptr ||
        xTaskCreatePinnedToCore(wifi_ui_task, "wifi_ui", 4096, NULL, 4, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "Tâche wifi_ui impossible : écran Wi-Fi inactif");
        lv_obj_set_state(ui_BtnWifiScan, LV_STATE_DISABLED, true);
        lv_obj_set_state(ui_BtnWifiConnect, LV_STATE_DISABLED, true);
        return NULL;
    }

    lv_style_init(&s_style_row);
    lv_style_set_radius(&s_style_row, 8);
    lv_style_set_bg_color(&s_style_row, lv_color_hex(COLOR_ROW_BG));
    lv_style_set_bg_opa(&s_style_row, LV_OPA_COVER);
    lv_style_set_border_color(&s_style_row, lv_color_hex(COLOR_ROW_BORDER));
    lv_style_set_border_width(&s_style_row, 1);
    lv_style_init(&s_style_row_pressed);
    lv_style_set_bg_color(&s_style_row_pressed, lv_color_hex(COLOR_ROW_BG_PRESSED));
    lv_style_init(&s_style_row_sel);
    lv_style_set_bg_color(&s_style_row_sel, lv_color_hex(COLOR_SEL_BG));
    lv_style_set_border_color(&s_style_row_sel, lv_color_hex(COLOR_SEL_BORDER));

    // List: one row per network, 8 px apart, scrolls vertically
    lv_obj_set_flex_flow(ui_WifiList, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(ui_WifiList, 8, LV_PART_MAIN);
    lv_obj_set_scrollable(ui_WifiList, true);
    lv_obj_set_scroll_dir(ui_WifiList, LV_DIR_VER);

    // The fonts only hold Latin-1: "-" instead of the "—" of the SquareLine default texts
    s_state_color = lv_obj_get_style_text_color(ui_lblWifiState, LV_PART_MAIN);
    state_show("Non connecté\n-\n-");

    disabled_style_init(ui_BtnWifiScan, ui_LblBtnWifiScan, true);
    disabled_style_init(ui_BtnWifiConnect, ui_LblBtnWifiConnect, true);
    disabled_style_init(ui_TaWifiPwd, NULL, false);

    // Password shown in clear while typed (user's choice, 2026-12-10): SquareLine exports it with Password_mode
    lv_textarea_set_password_mode(ui_TaWifiPwd, false);

    // Bigger key labels (INSTRUCTIONS_CLAUDE_CODE_V03.md): Montserrat holds the LV_SYMBOL_* of the special keys,
    // JetBrains Mono does not
    lv_obj_set_style_text_font(ui_KbdWifi, &lv_font_montserrat_24, LV_PART_ITEMS);

    lv_obj_set_hidden(ui_KbdWifi, true);
    lv_obj_add_event_cb(ui_KbdWifi, keyboard_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(ui_KbdWifi, keyboard_cb, LV_EVENT_CANCEL, NULL);
    lv_obj_add_event_cb(ui_Wifi, screen_load_cb, LV_EVENT_SCREEN_LOAD_START, NULL);
    lv_obj_add_event_cb(ui_Wifi, screen_unload_cb, LV_EVENT_SCREEN_UNLOAD_START, NULL);
    controls_update();

    return lv_timer_create(result_check_cb, 100, NULL);
}
