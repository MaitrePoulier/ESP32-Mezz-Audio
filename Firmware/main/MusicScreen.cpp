// µSD music screen (800 x 480): fourth of the screens changed by a horizontal swipe (GuiEngine:
// Player - Source - Radio - Music - Game of Life - System).
// - Header: state, folder, Bluetooth button (back to the Bluetooth when the µSD or the radio plays), time.
// - Card: folder, title, artist / album, format (FLAC, bits, rate, bit rate) with its rating as dots, position,
//   play / pause.
// - The folder's content, 6 rows a page (pages rather than scrolling: LVGL redraws are slow on this board):
//   parent folder, sub-folders, FLAC files. Touching a file plays the folder from that file (SdPlayer: the Bluetooth
//   or the radio is stopped first, a few seconds).
// Texts every 200 ms, only while the screen is shown and only when they change. The folder is read when the screen
// is first shown and when it changes (LVGL task: a few ms to tens of ms of card access).

#include "MusicScreen.h"
#include "AudioOut.h"
#include "BtAudio.h"
#include "SdPlayer.h"
#include "UiWidgets.h"
#include "WebRadio.h"
#include "ui.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

static constexpr int ROWS = 6;
static constexpr int32_t LIST_X = 16, LIST_Y = 204, ROW_W = 680, ROW_H = 40, ROW_GAP = 4;
static constexpr int32_t SIDE_X = LIST_X + ROW_W + 8, SIDE_W = 784 - SIDE_X;

static lv_obj_t *s_scr = nullptr;
static lv_obj_t *s_state, *s_folder_hdr, *s_btn_bt, *s_time;
static lv_obj_t *s_folder, *s_title, *s_artist, *s_format, *s_quality, *s_position, *s_btn_play, *s_play_icon;
static lv_obj_t *s_rows[ROWS], *s_row_icon[ROWS], *s_row_name[ROWS];
static lv_obj_t *s_btn_up, *s_btn_down, *s_page_label;

static char s_cwd[SD_PLAYER_PATH_MAX] = SD_PLAYER_ROOT;
static SdPlayer_entry_t *s_entries = nullptr;
static int s_count = -1;          // -1: not read yet or unreadable
static int s_dirs = 0;            // Folders come first in s_entries
static int s_page = 0;
static bool s_loaded = false;
static char s_hl_dir[SD_PLAYER_PATH_MAX], s_hl_file[128];   // Highlighted row (file playing)

static bool at_root(void) { return strcmp(s_cwd, SD_PLAYER_ROOT) == 0; }
static int item_count(void) { return (s_count > 0 ? s_count : 0) + (at_root() ? 0 : 1); }
static int page_count(void) { const int n = item_count(); return n == 0 ? 1 : (n + ROWS - 1) / ROWS; }

// Item i of the virtual list: -1 = parent folder, else index in s_entries
static int item_entry(int i) { return at_root() ? i : i - 1; }

static void show_page(void)
{
    char text[200];
    const int n = item_count();
    for (int r = 0; r < ROWS; r++) {
        const int i = s_page * ROWS + r;
        if (i >= n) {
            // Empty folder or no card: one message row
            if (r == 0 && n == 0) {
                lv_obj_set_hidden(s_rows[r], false);
                ui_set_text(s_row_icon[r], "");
                ui_set_text(s_row_name[r], s_count < 0 ? "Pas de carte µSD lisible" : "Ni dossier ni fichier FLAC / MP3");
                ui_set_color(s_row_name[r], UI_COLOR_DIM);
                continue;
            }
            lv_obj_set_hidden(s_rows[r], true);
            continue;
        }
        lv_obj_set_hidden(s_rows[r], false);
        const int e = item_entry(i);
        if (e < 0) {
            ui_set_text(s_row_icon[r], LV_SYMBOL_UP);
            ui_set_text(s_row_name[r], "Dossier parent");
            ui_set_color(s_row_name[r], UI_COLOR_DIM);
            continue;
        }
        ui_set_text(s_row_icon[r], s_entries[e].dir ? LV_SYMBOL_DIRECTORY : LV_SYMBOL_AUDIO);
        ui_latin1_only(text, sizeof(text), s_entries[e].name);
        if (!s_entries[e].dir) {
            char *dot = strrchr(text, '.');
            if (dot != nullptr && (strcasecmp(dot, ".flac") == 0 || strcasecmp(dot, ".mp3") == 0)) *dot = 0;
        }
        ui_set_text(s_row_name[r], text);
        const bool playing = !s_entries[e].dir && strcmp(s_hl_dir, s_cwd) == 0 && strcmp(s_hl_file, s_entries[e].name) == 0;
        ui_set_color(s_row_name[r], playing ? UI_COLOR_ACCENT : s_entries[e].dir ? UI_COLOR_TEXT : UI_COLOR_TEXT);
        ui_set_color(s_row_icon[r], playing ? UI_COLOR_ACCENT : s_entries[e].dir ? UI_COLOR_PAUSE : UI_COLOR_DIM);
    }
    snprintf(text, sizeof(text), "%d/%d", s_page + 1, page_count());
    ui_set_text(s_page_label, text);
    const bool up = s_page > 0, down = s_page + 1 < page_count();
    if (lv_obj_has_state(s_btn_up, LV_STATE_DISABLED) == up) {
        if (up) lv_obj_remove_state(s_btn_up, LV_STATE_DISABLED);
        else lv_obj_add_state(s_btn_up, LV_STATE_DISABLED);
    }
    if (lv_obj_has_state(s_btn_down, LV_STATE_DISABLED) == down) {
        if (down) lv_obj_remove_state(s_btn_down, LV_STATE_DISABLED);
        else lv_obj_add_state(s_btn_down, LV_STATE_DISABLED);
    }
}

static void load(const char *dir)
{
    if (s_entries != nullptr) SdPlayer_freeList(s_entries);
    s_entries = nullptr;
    strlcpy(s_cwd, dir, sizeof(s_cwd));
    s_count = SdPlayer_list(s_cwd, &s_entries);
    if (s_count < 0 && !at_root()) {
        // Folder gone (card changed): back to the root
        strlcpy(s_cwd, SD_PLAYER_ROOT, sizeof(s_cwd));
        s_count = SdPlayer_list(s_cwd, &s_entries);
    }
    s_dirs = 0;
    for (int i = 0; i < s_count; i++) {
        if (s_entries[i].dir) s_dirs++;
    }
    s_page = 0;
    s_loaded = true;
    // Folder of the track playing: open on its page
    if (strcmp(s_hl_dir, s_cwd) == 0) {
        for (int i = 0; i < s_count; i++) {
            if (!s_entries[i].dir && strcmp(s_entries[i].name, s_hl_file) == 0) s_page = (i + (at_root() ? 0 : 1)) / ROWS;
        }
    }
    show_page();
}

static void row_cb(lv_event_t *e)
{
    const int r = (int)(intptr_t)lv_event_get_user_data(e);
    const int i = s_page * ROWS + r;
    if (i >= item_count()) return;
    const int en = item_entry(i);
    if (en < 0) {
        char parent[SD_PLAYER_PATH_MAX];
        strlcpy(parent, s_cwd, sizeof(parent));
        char *slash = strrchr(parent, '/');
        if (slash != nullptr && slash != parent) *slash = 0;
        load(parent);
        return;
    }
    if (s_entries[en].dir) {
        char sub[SD_PLAYER_PATH_MAX];
        if ((size_t)snprintf(sub, sizeof(sub), "%s/%s", s_cwd, s_entries[en].name) >= sizeof(sub)) return;
        load(sub);
        return;
    }
    SdPlayer_play(s_cwd, en - s_dirs);
}

static void page_cb(lv_event_t *e)
{
    const int dir = (int)(intptr_t)lv_event_get_user_data(e);
    const int p = s_page + dir;
    if (p < 0 || p >= page_count()) return;
    s_page = p;
    show_page();
}

static void play_cb(lv_event_t *)
{
    SdPlayer_status_t st;
    SdPlayer_getStatus(&st);
    if (st.state == SD_PLAYING || st.state == SD_PAUSED || (st.count > 0 && st.dir[0])) {
        SdPlayer_toggle();
    } else if (s_count > s_dirs) {
        SdPlayer_play(s_cwd, 0);   // Nothing played yet: this folder from its first file
    }
}

static void bt_cb(lv_event_t *) { WebRadio_toBluetooth(); }

static void fmt_time(char *dst, size_t size, uint32_t ms)
{
    snprintf(dst, size, "%" PRIu32 ":%02" PRIu32, ms / 60000, ms / 1000 % 60);
}

static void update(void)
{
    char text[240];
    const time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    strftime(text, sizeof(text), "%H:%M", &local);
    ui_set_text(s_time, text);

    SdPlayer_status_t st;
    SdPlayer_getStatus(&st);
    const uint8_t source = WebRadio_source();
    const bool sd = source == AUDIO_SOURCE_SD || st.state == SD_SWITCHING;
    const bool playing = st.state == SD_PLAYING;
    ui_set_text(s_state, sd ? SdPlayer_stateName(st.state) : source == AUDIO_SOURCE_RADIO ? "RADIO" : "BLUETOOTH");
    ui_set_color(s_state, playing ? UI_COLOR_PLAY : st.state == SD_ERROR ? UI_COLOR_WARN
                          : st.state == SD_PAUSED || st.state == SD_SWITCHING ? UI_COLOR_PAUSE : UI_COLOR_DIM);
    ui_latin1_only(text, sizeof(text), strlen(s_cwd) > strlen(SD_PLAYER_ROOT) ? s_cwd + strlen(SD_PLAYER_ROOT) + 1
                                                                               : "Carte µSD");
    ui_set_text(s_folder_hdr, text);
    const bool bt_off = source != AUDIO_SOURCE_BLUETOOTH;
    if (lv_obj_has_state(s_btn_bt, LV_STATE_DISABLED) == bt_off) {
        if (bt_off) lv_obj_remove_state(s_btn_bt, LV_STATE_DISABLED);
        else lv_obj_add_state(s_btn_bt, LV_STATE_DISABLED);
    }

    // Card
    const bool track = sd && st.file[0] && st.state != SD_IDLE && st.state != SD_ERROR;
    if (sd && st.dir[0]) {
        ui_latin1_only(text, sizeof(text), strlen(st.dir) > strlen(SD_PLAYER_ROOT) ? st.dir + strlen(SD_PLAYER_ROOT) + 1
                                                                                     : "Racine de la carte");
    } else {
        strlcpy(text, "Lecteur µSD", sizeof(text));
    }
    ui_set_text(s_folder, text);
    if (!sd) {
        ui_set_text(s_title, "Arrêté");
        ui_set_color(s_title, UI_COLOR_DIM);
        ui_set_text(s_artist, source == AUDIO_SOURCE_RADIO ? "Touchez un fichier : la radio s'arrête"
                                                            : "Touchez un fichier : le Bluetooth s'arrête");
    } else if (st.state == SD_ERROR || (st.error[0] && !track)) {
        ui_latin1_only(text, sizeof(text), st.error);
        ui_set_text(s_title, text);
        ui_set_color(s_title, UI_COLOR_WARN);
        ui_set_text(s_artist, "");
    } else if (track) {
        ui_latin1_only(text, sizeof(text), st.title);
        ui_set_text(s_title, text);
        ui_set_color(s_title, UI_COLOR_TEXT);
        char artist[100], album[100], line[216];
        ui_latin1_only(artist, sizeof(artist), st.artist);
        ui_latin1_only(album, sizeof(album), st.album);
        if (artist[0] && album[0]) snprintf(line, sizeof(line), "%s  -  %s", artist, album);
        else snprintf(line, sizeof(line), "%s%s", artist, album);
        ui_set_text(s_artist, line);
    } else {
        ui_set_text(s_title, st.state == SD_SWITCHING ? "..." : "Choisissez un fichier");
        ui_set_color(s_title, UI_COLOR_DIM);
        ui_set_text(s_artist, "");
    }
    if (track && st.rate_hz) {
        char khz[16];
        if (st.rate_hz % 1000 == 0) snprintf(khz, sizeof(khz), "%" PRIu32, st.rate_hz / 1000);
        else snprintf(khz, sizeof(khz), "%" PRIu32 ",%" PRIu32, st.rate_hz / 1000, (st.rate_hz % 1000) / 100);
        const bool mp3 = strcmp(st.codec, "MP3") == 0;
        if (mp3) snprintf(text, sizeof(text), "MP3  %s kHz  %" PRIu32 " kb/s", khz, st.kbps);
        else snprintf(text, sizeof(text), "%s  %u bits  %s kHz  %" PRIu32 " kb/s", st.codec, st.bits, khz, st.kbps);
        ui_set_text(s_format, text);
        // FLAC: lossless; MP3: by bit rate (as the radio)
        ui_quality_set(s_quality, !mp3 ? BT_QUALITY_VERY_HIGH : st.kbps >= 320 ? BT_QUALITY_VERY_HIGH
                                  : st.kbps >= 192 ? BT_QUALITY_HIGH : st.kbps >= 128 ? BT_QUALITY_MEDIUM
                                                                      : BT_QUALITY_LOW);
        char pos[16], dur[16];
        fmt_time(pos, sizeof(pos), st.pos_ms);
        fmt_time(dur, sizeof(dur), st.dur_ms);
        snprintf(text, sizeof(text), "%s / %s", pos, dur);
        ui_set_text(s_position, text);
    } else {
        ui_set_text(s_format, "");
        ui_quality_set(s_quality, BT_QUALITY_UNKNOWN);
        ui_set_text(s_position, "");
    }
    ui_set_text(s_play_icon, playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);

    // Row of the file playing
    const char *hl_dir = track ? st.dir : "";
    const char *hl_file = track ? st.file : "";
    if (strcmp(hl_dir, s_hl_dir) != 0 || strcmp(hl_file, s_hl_file) != 0) {
        strlcpy(s_hl_dir, hl_dir, sizeof(s_hl_dir));
        strlcpy(s_hl_file, hl_file, sizeof(s_hl_file));
        if (s_loaded) show_page();
    }
}

static void timer_cb(lv_timer_t *)
{
    if (lv_screen_active() != s_scr) return;
    if (!s_loaded || s_count < 0) {
        static uint32_t tries = 0;
        if (!s_loaded || tries++ % 25 == 0) load(s_cwd);   // No card: try again every 5 s
    }
    update();
}

void MusicScreen_create(void)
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
    s_folder_hdr = ui_line(s_scr, &ui_font_Big, UI_COLOR_DIM, 190, 14, 420);
    s_btn_bt = ui_button(s_scr, 628, 8, 72, 34, 8);
    lv_obj_t *bt_icon = ui_label(s_btn_bt, &lv_font_montserrat_20, UI_COLOR_ACCENT, LV_SYMBOL_BLUETOOTH);
    lv_obj_center(bt_icon);
    lv_obj_set_style_bg_opa(s_btn_bt, LV_OPA_40, (lv_style_selector_t)LV_STATE_DISABLED);
    lv_obj_add_event_cb(s_btn_bt, bt_cb, LV_EVENT_CLICKED, NULL);
    s_time = ui_label(s_scr, &ui_font_Big, UI_COLOR_DIM, "");
    lv_obj_align(s_time, LV_ALIGN_TOP_RIGHT, -24, 14);

    // Now playing
    lv_obj_t *card = ui_card(s_scr, 16, 50, 768, 144);
    static constexpr int32_t CW = 744 - 110;
    s_folder = ui_line(card, &ui_font_Big, UI_COLOR_ACCENT, 0, 0, CW);
    s_title = ui_line(card, &ui_font_Big, UI_COLOR_TEXT, 0, big_h + 6, CW);
    s_artist = ui_line(card, &ui_font_Big, UI_COLOR_DIM, 0, 2 * big_h + 12, CW);
    const int32_t y3 = 120 - medium_h;
    s_format = ui_line(card, &ui_font_Medium, UI_COLOR_TEXT, 0, y3, 380);
    s_quality = ui_quality_create(card);
    lv_obj_set_pos(s_quality, 392, y3 + (medium_h - UI_QUALITY_H) / 2);
    s_position = ui_line(card, &ui_font_Medium, UI_COLOR_DIM, 470, y3, 160);
    s_btn_play = ui_button(card, 744 - 88, (120 - 88) / 2, 88, 88, LV_RADIUS_CIRCLE);
    lv_obj_set_style_bg_color(s_btn_play, lv_color_hex(0x0277BD), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_btn_play, lv_color_hex(0x0288D1), (lv_style_selector_t)LV_STATE_PRESSED);
    s_play_icon = ui_label(s_btn_play, &lv_font_montserrat_36, UI_COLOR_TEXT, LV_SYMBOL_PLAY);
    lv_obj_center(s_play_icon);
    lv_obj_add_event_cb(s_btn_play, play_cb, LV_EVENT_CLICKED, NULL);

    // Folder content
    for (int r = 0; r < ROWS; r++) {
        lv_obj_t *b = ui_button(s_scr, LIST_X, LIST_Y + r * (ROW_H + ROW_GAP), ROW_W, ROW_H, 6);
        lv_obj_set_style_bg_color(b, lv_color_hex(UI_COLOR_CARD), LV_PART_MAIN);
        lv_obj_set_style_pad_all(b, 0, LV_PART_MAIN);
        lv_obj_add_event_cb(b, row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)r);
        s_row_icon[r] = ui_label(b, &lv_font_montserrat_20, UI_COLOR_DIM, "");
        lv_obj_set_pos(s_row_icon[r], 12, (ROW_H - lv_font_get_line_height(&lv_font_montserrat_20)) / 2);
        s_row_name[r] = ui_line(b, &ui_font_Big, UI_COLOR_TEXT, 48, (ROW_H - big_h) / 2, ROW_W - 60);
        lv_obj_set_hidden(b, true);
        s_rows[r] = b;
    }
    const int32_t list_h = ROWS * (ROW_H + ROW_GAP) - ROW_GAP;
    s_btn_up = ui_button(s_scr, SIDE_X, LIST_Y, SIDE_W, 96, 8);
    lv_obj_t *up = ui_label(s_btn_up, &lv_font_montserrat_36, UI_COLOR_TEXT, LV_SYMBOL_UP);
    lv_obj_center(up);
    lv_obj_add_event_cb(s_btn_up, page_cb, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    s_btn_down = ui_button(s_scr, SIDE_X, LIST_Y + list_h - 96, SIDE_W, 96, 8);
    lv_obj_t *down = ui_label(s_btn_down, &lv_font_montserrat_36, UI_COLOR_TEXT, LV_SYMBOL_DOWN);
    lv_obj_center(down);
    lv_obj_add_event_cb(s_btn_down, page_cb, LV_EVENT_CLICKED, (void *)(intptr_t)1);
    lv_obj_t *const pages[] = {s_btn_up, s_btn_down};
    for (lv_obj_t *b : pages) {
        lv_obj_set_style_bg_opa(b, LV_OPA_30, (lv_style_selector_t)LV_STATE_DISABLED);
    }
    s_page_label = ui_label(s_scr, &ui_font_Medium, UI_COLOR_DIM, "");
    lv_obj_set_width(s_page_label, SIDE_W);
    lv_obj_set_style_text_align(s_page_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_pos(s_page_label, SIDE_X, LIST_Y + list_h / 2 - medium_h / 2);

    lv_timer_create(timer_cb, 200, NULL);
}

lv_obj_t *MusicScreen_get(void) { return s_scr; }
