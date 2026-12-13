// Radio screen (800 x 480): third of the screens changed by a horizontal swipe (GuiEngine:
// Player - Source - Radio - Music - Game of Life - System).
// - Header: state, WiFi network, WiFi signal, Bluetooth button (back to the Bluetooth), time.
// - Card: station, title, artist, stream (codec, rate, bits, bit rate) with its rating as dots, buffer, play / stop.
// - Stations: a list scrolled vertically, 2 columns (name; format and genre; the current one outlined).
// Touching a tile plays that station: the Bluetooth is stopped and the WiFi connected (WebRadio, a few seconds).
// Texts every 200 ms, only while the screen is shown and only when they change.

#include "RadioScreen.h"
#include "AudioOut.h"
#include "BtAudio.h"
#include "UiWidgets.h"
#include "WebRadio.h"
#include "ui.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static constexpr int COLS = 2;
static constexpr int MAX_TILES = 48;
static constexpr int32_t LIST_X = 16, LIST_Y = 204, LIST_W = 768, LIST_H = 480 - 204;
static constexpr int32_t GAP_X = 8, GAP_Y = 6, TILE_W = (LIST_W - GAP_X) / 2, TILE_H = 62;

static lv_obj_t *s_scr = nullptr;
static lv_obj_t *s_state, *s_station_hdr, *s_wifi_bars[4], *s_btn_bt, *s_time;
static lv_obj_t *s_station, *s_title, *s_artist, *s_stream, *s_quality, *s_buffer, *s_btn_play, *s_play_icon;
static lv_obj_t *s_list;
static lv_obj_t *s_tiles[MAX_TILES];
static int s_tile_count = 0;
static int s_outlined = -2;

static void tile_cb(lv_event_t *e)
{
    // A click ending a scroll of the list is not a choice (LVGL already drops it once the scroll started)
    WebRadio_play((int)(intptr_t)lv_event_get_user_data(e));
}

static void bt_cb(lv_event_t *) { WebRadio_toBluetooth(); }

static void play_cb(lv_event_t *)
{
    WebRadio_toggle();
}

static void outline(int station)
{
    if (station == s_outlined) return;
    for (int i = 0; i < s_tile_count; i++) {
        lv_obj_set_style_border_width(s_tiles[i], i == station ? 2 : 0, LV_PART_MAIN);
    }
    // Bring the station that plays into view (also after a choice from the console or the player screen)
    if (station >= 0 && station < s_tile_count) lv_obj_scroll_to_view(s_tiles[station], LV_ANIM_OFF);
    s_outlined = station;
}

static void update(const WebRadio_status_t &st)
{
    char text[200];
    const time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    strftime(text, sizeof(text), "%H:%M", &local);
    ui_set_text(s_time, text);

    const bool playing = st.state == RADIO_PLAYING;
    const bool active = st.state == RADIO_CONNECTING || st.state == RADIO_BUFFERING || playing ||
                        st.state == RADIO_RETRY;
    const uint8_t source = WebRadio_source();
    ui_set_text(s_state, st.radio_mode ? WebRadio_stateName(st.state)
                         : source == AUDIO_SOURCE_SD ? "µSD" : "BLUETOOTH");
    ui_set_color(s_state, playing ? UI_COLOR_PLAY : (st.state == RADIO_RETRY || st.state == RADIO_NO_WIFI)
                                                        ? UI_COLOR_WARN
                                                        : active ? UI_COLOR_PAUSE : UI_COLOR_DIM);
    if (st.wifi) {
        ui_latin1_only(text, sizeof(text), st.wifi_ssid);
        char line[240];
        snprintf(line, sizeof(line), "WiFi « %s »", text);
        ui_set_text(s_station_hdr, line);
    } else {
        ui_set_text(s_station_hdr, st.radio_mode ? "WiFi non connecté"
                                   : source == AUDIO_SOURCE_SD ? "Touchez un poste : le lecteur µSD s'arrête"
                                                               : "Touchez un poste : le Bluetooth s'arrête");
    }
    int level = 0;
    if (st.wifi) level = st.wifi_rssi >= -55 ? 4 : st.wifi_rssi >= -65 ? 3 : st.wifi_rssi >= -75 ? 2 : 1;
    for (int i = 0; i < 4; i++) {
        const lv_color_t c = lv_color_hex(i < level ? (level <= 1 ? UI_COLOR_PAUSE : UI_COLOR_PLAY) : UI_COLOR_TRACK);
        if (!lv_color_eq(lv_obj_get_style_bg_color(s_wifi_bars[i], LV_PART_MAIN), c)) {
            lv_obj_set_style_bg_color(s_wifi_bars[i], c, LV_PART_MAIN);
        }
        if (lv_obj_is_hidden(s_wifi_bars[i]) == st.wifi) lv_obj_set_hidden(s_wifi_bars[i], !st.wifi);
    }

    // Card
    ui_latin1_only(text, sizeof(text), st.station_name);
    ui_set_text(s_station, text);
    if (!st.radio_mode) {
        ui_set_text(s_title, "Radio arrêtée");
        ui_set_color(s_title, UI_COLOR_DIM);
        ui_set_text(s_artist, "");
    } else if (st.error[0] && !playing) {
        ui_latin1_only(text, sizeof(text), st.error);
        ui_set_text(s_title, text);
        ui_set_color(s_title, UI_COLOR_WARN);
        ui_set_text(s_artist, "");
    } else if (st.title[0] || st.artist[0]) {
        ui_latin1_only(text, sizeof(text), st.title);
        ui_set_text(s_title, text);
        ui_set_color(s_title, UI_COLOR_TEXT);
        char a[216];
        if (st.album[0]) {
            char artist[100], album[100];
            ui_latin1_only(artist, sizeof(artist), st.artist);
            ui_latin1_only(album, sizeof(album), st.album);
            snprintf(a, sizeof(a), "%s  -  %s", artist, album);
        } else {
            ui_latin1_only(a, sizeof(a), st.artist);
        }
        ui_set_text(s_artist, a);
    } else {
        ui_set_text(s_title, active ? "..." : "");
        ui_set_color(s_title, UI_COLOR_DIM);
        ui_latin1_only(text, sizeof(text), st.icy_name);
        ui_set_text(s_artist, text);
    }

    if (st.radio_mode && st.codec[0] && st.rate_hz) {
        char khz[16];
        if (st.rate_hz % 1000 == 0) snprintf(khz, sizeof(khz), "%" PRIu32, st.rate_hz / 1000);
        else snprintf(khz, sizeof(khz), "%" PRIu32 ",%" PRIu32, st.rate_hz / 1000, (st.rate_hz % 1000) / 100);
        if (st.kbps) {
            snprintf(text, sizeof(text), "%s  %s kHz  %u bits  %" PRIu32 " kb/s", st.codec, khz, st.bits, st.kbps);
        } else {
            snprintf(text, sizeof(text), "%s  %s kHz  %u bits", st.codec, khz, st.bits);
        }
        ui_set_text(s_stream, text);
        ui_quality_set(s_quality, st.quality);
    } else {
        ui_set_text(s_stream, st.radio_mode && st.codec[0] ? st.codec : "");
        ui_quality_set(s_quality, BT_QUALITY_UNKNOWN);
    }
    if (st.radio_mode && active) {
        snprintf(text, sizeof(text), "Tampon %" PRIu32 ",%" PRIu32 " s", st.buffer_ms / 1000, (st.buffer_ms % 1000) / 100);
        ui_set_text(s_buffer, text);
    } else {
        ui_set_text(s_buffer, "");
    }
    const bool wants = st.radio_mode && active;
    ui_set_text(s_play_icon, wants ? LV_SYMBOL_STOP : LV_SYMBOL_PLAY);

    outline(st.radio_mode ? st.station : -1);
    // The Bluetooth button only means something in radio or µSD mode
    const bool bt_on = source == AUDIO_SOURCE_BLUETOOTH;
    if (lv_obj_has_state(s_btn_bt, LV_STATE_DISABLED) != bt_on) {
        if (bt_on) lv_obj_add_state(s_btn_bt, LV_STATE_DISABLED);
        else lv_obj_remove_state(s_btn_bt, LV_STATE_DISABLED);
    }
}

static void timer_cb(lv_timer_t *)
{
    if (lv_screen_active() != s_scr) return;
    WebRadio_status_t st;
    WebRadio_getStatus(&st);
    update(st);
}

void RadioScreen_create(void)
{
    if (s_scr != nullptr) return;
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(UI_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(s_scr, false);
    const int32_t big_h = lv_font_get_line_height(&ui_font_Big);
    const int32_t medium_h = lv_font_get_line_height(&ui_font_Medium);

    // Header
    s_state = ui_label(s_scr, &ui_font_Big, UI_COLOR_DIM, "");
    lv_obj_set_pos(s_state, 24, 14);
    s_station_hdr = ui_line(s_scr, &ui_font_Big, UI_COLOR_DIM, 190, 14, 340);
    for (int i = 0; i < 4; i++) {
        lv_obj_t *b = lv_obj_create(s_scr);
        lv_obj_remove_style_all(b);
        const int32_t h = 5 + 4 * i;
        lv_obj_set_size(b, 6, h);
        lv_obj_set_pos(b, 548 + 9 * i, 14 + 19 - h);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(b, lv_color_hex(UI_COLOR_TRACK), LV_PART_MAIN);
        lv_obj_set_style_radius(b, 1, LV_PART_MAIN);
        lv_obj_set_clickable(b, false);
        lv_obj_set_hidden(b, true);
        s_wifi_bars[i] = b;
    }
    s_btn_bt = ui_button(s_scr, 628, 8, 72, 34, 8);
    lv_obj_t *bt_icon = ui_label(s_btn_bt, &lv_font_montserrat_20, UI_COLOR_ACCENT, LV_SYMBOL_BLUETOOTH);
    lv_obj_center(bt_icon);
    lv_obj_set_style_bg_opa(s_btn_bt, LV_OPA_40, (lv_style_selector_t)LV_STATE_DISABLED);
    lv_obj_add_event_cb(s_btn_bt, bt_cb, LV_EVENT_CLICKED, NULL);
    s_time = ui_label(s_scr, &ui_font_Big, UI_COLOR_DIM, "");
    lv_obj_align(s_time, LV_ALIGN_TOP_RIGHT, -24, 14);

    // Now playing
    lv_obj_t *card = ui_card(s_scr, 16, 50, 768, 144);
    static constexpr int32_t CW = 744 - 110;   // Texts; play button on the right
    s_station = ui_line(card, &ui_font_Big, UI_COLOR_ACCENT, 0, 0, CW);
    s_title = ui_line(card, &ui_font_Big, UI_COLOR_TEXT, 0, big_h + 6, CW);
    s_artist = ui_line(card, &ui_font_Big, UI_COLOR_DIM, 0, 2 * big_h + 12, CW);
    const int32_t y3 = 120 - medium_h;
    s_stream = ui_line(card, &ui_font_Medium, UI_COLOR_TEXT, 0, y3, 380);
    s_quality = ui_quality_create(card);
    lv_obj_set_pos(s_quality, 392, y3 + (medium_h - UI_QUALITY_H) / 2);
    s_buffer = ui_line(card, &ui_font_Medium, UI_COLOR_DIM, 470, y3, 160);
    s_btn_play = ui_button(card, 744 - 88, (120 - 88) / 2, 88, 88, LV_RADIUS_CIRCLE);
    lv_obj_set_style_bg_color(s_btn_play, lv_color_hex(0x0277BD), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_btn_play, lv_color_hex(0x0288D1), (lv_style_selector_t)LV_STATE_PRESSED);
    s_play_icon = ui_label(s_btn_play, &lv_font_montserrat_36, UI_COLOR_TEXT, LV_SYMBOL_PLAY);
    lv_obj_center(s_play_icon);
    lv_obj_add_event_cb(s_btn_play, play_cb, LV_EVENT_CLICKED, NULL);

    // Station list: scrolled vertically only (a horizontal swipe still changes the screen), no scrollbar fade
    s_list = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_pos(s_list, LIST_X, LIST_Y);
    lv_obj_set_size(s_list, LIST_W, LIST_H);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_pad_bottom(s_list, 8, LV_PART_MAIN);
    lv_obj_set_gesture_bubble(s_list, true);
    s_tile_count = WebRadio_stationCount() < MAX_TILES ? WebRadio_stationCount() : MAX_TILES;
    for (int i = 0; i < s_tile_count; i++) {
        const WebRadio_station_t *st = WebRadio_station(i);
        const int32_t x = (i % COLS) * (TILE_W + GAP_X), y = (i / COLS) * (TILE_H + GAP_Y);
        lv_obj_t *t = ui_button(s_list, x, y, TILE_W, TILE_H, 8);
        lv_obj_set_style_border_color(t, lv_color_hex(UI_COLOR_ACCENT), LV_PART_MAIN);
        lv_obj_set_style_border_width(t, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_all(t, 0, LV_PART_MAIN);
        lv_obj_add_event_cb(t, tile_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *name = ui_line(t, &ui_font_Big, UI_COLOR_TEXT, 12, 8, TILE_W - 24);
        lv_label_set_text(name, st->name);
        lv_obj_t *fmt = ui_line(t, &ui_font_Medium, UI_COLOR_DIM, 12, 8 + big_h + 2, 110);
        lv_label_set_text(fmt, st->format);
        const uint8_t q = strncmp(st->format, "FLAC", 4) == 0 ? BT_QUALITY_VERY_HIGH
                        : strncmp(st->format, "HE-AAC", 6) == 0 ? BT_QUALITY_MEDIUM
                        : st->kbps >= 256 ? BT_QUALITY_VERY_HIGH : st->kbps >= 192 ? BT_QUALITY_HIGH
                        : st->kbps >= 128 ? BT_QUALITY_MEDIUM : BT_QUALITY_LOW;
        lv_obj_set_style_text_color(fmt, lv_color_hex(ui_quality_color(q)), LV_PART_MAIN);
        lv_obj_t *info = ui_line(t, &ui_font_Medium, UI_COLOR_DIM, 12 + 116, 8 + big_h + 2, TILE_W - 24 - 116);
        lv_label_set_text(info, st->info);
        s_tiles[i] = t;
    }

    lv_timer_create(timer_cb, 200, NULL);
}

lv_obj_t *RadioScreen_get(void) { return s_scr; }
