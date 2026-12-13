// Audio feed screen: details of the current source (Bluetooth, web radio over WiFi or µSD), its title names it.
//
// Built in code (not SquareLine) and kept for the whole run. Second of the screens changed by a horizontal swipe
// (GuiEngine: Player - Source - Radio - Music - Game of Life - System).
// Refresh: VU meters every 50 ms, texts (and the Bluetooth signal) every 200 ms and only when they change (lv_label_set_text redraws even with
// the same text), and only while the screen is displayed: the UI stays light for the audio path.
// Fonts: ui_font_Big / Medium / Small hold Latin-1 (accents); ui_font_Huge and ui_font_Number are ASCII only.
// Texts from the phone (device name, title, artist, album) are UTF-8: ui_latin1_only() maps them to what the fonts hold.

#include "AudioScreen.h"
#include "AudioOut.h"
#include "BtAudio.h"
#include "Dac.h"
#include "SdPlayer.h"
#include "WebRadio.h"
#include "ui.h"
#include "UiWidgets.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static constexpr uint32_t VU_PERIOD_MS = 50;
static constexpr uint32_t TEXT_EVERY = 4;          // Texts: every 4 VU periods (200 ms, RSSI read rate)
static constexpr int32_t VU_MIN_DB = -60;
static constexpr int32_t VU_H = 18;              // Bar height
static constexpr float VU_FALL_DB = 1.5f;          // Fall per period (30 dB/s)
static constexpr float VU_HOT_DB = -6.0f;          // Bar in red (COLOR_WARN) above this level
static constexpr uint32_t PEAK_HOLD_TICKS = 30;    // 1.5 s

static constexpr uint32_t COLOR_BG = 0x000000;
static constexpr uint32_t COLOR_CARD = 0x14181E;
static constexpr uint32_t COLOR_TEXT = 0xE6E9ED;
static constexpr uint32_t COLOR_DIM = 0x8A919B;
static constexpr uint32_t COLOR_ACCENT = 0x4FC3F7;
static constexpr uint32_t COLOR_PLAY = 0x66BB6A;
static constexpr uint32_t COLOR_PAUSE = 0xFFB74D;
static constexpr uint32_t COLOR_WARN = 0xEF5350;

typedef struct {
    lv_obj_t *bar;
    lv_obj_t *peak;      // Peak-hold marker
    lv_obj_t *value;     // dBFS text
    float level_db;
    float hold_db;
    uint32_t hold_ticks;
    bool hot;            // Indicator drawn in COLOR_WARN (level above VU_HOT_DB)
} vu_t;

static lv_obj_t *s_scr = NULL;
static lv_obj_t *s_time, *s_source, *s_state, *s_peer;
static lv_obj_t *s_signal, *s_signal_bars[4];
static lv_obj_t *s_title, *s_artist, *s_volume, *s_track_bar, *s_track_time;
static lv_obj_t *s_val_codec, *s_val_out, *s_val_clock, *s_val_buffer, *s_val_loss;
static lv_obj_t *s_buffer_bar;
static lv_obj_t *s_quality;   // Rating of the source, drawn (UiWidgets)
static vu_t s_vu[2];
static lv_timer_t *s_timer = NULL;
static uint32_t s_tick = 0;

static void set_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}

static void set_color(lv_obj_t *obj, uint32_t color)
{
    const lv_color_t c = lv_color_hex(color);
    if (!lv_color_eq(lv_obj_get_style_text_color(obj, LV_PART_MAIN), c)) {
        lv_obj_set_style_text_color(obj, c, LV_PART_MAIN);
    }
}

static void ms_text(uint32_t ms, char *out, size_t size)
{
    snprintf(out, size, "%" PRIu32 ":%02" PRIu32, ms / 60000, (ms / 1000) % 60);
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(l, lv_color_hex(color), LV_PART_MAIN);
    lv_label_set_text(l, text);
    return l;
}

static lv_obj_t *bar(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h, int32_t max, uint32_t color)
{
    lv_obj_t *b = lv_bar_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_bar_set_range(b, 0, max);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x262C34), LV_PART_MAIN);
    lv_obj_set_style_bg_color(b, lv_color_hex(color), LV_PART_INDICATOR);
    lv_obj_set_clickable(b, false);
    return b;
}

static lv_obj_t *card(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_pad_all(c, 12, LV_PART_MAIN);
    lv_obj_set_style_bg_color(c, lv_color_hex(COLOR_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(c, 10, LV_PART_MAIN);
    lv_obj_set_scrollable(c, false);
    lv_obj_set_clickable(c, false);   // Presses go to the screen
    return c;
}

// One "name / value" row of the info card
static lv_obj_t *row(lv_obj_t *parent, int32_t y, const char *name)
{
    lv_obj_t *n = label(parent, &ui_font_Medium, COLOR_DIM, name);
    lv_obj_set_pos(n, 0, y + 3);
    lv_obj_t *v = label(parent, &ui_font_Big, COLOR_TEXT, "-");
    lv_obj_set_pos(v, 140, y);
    // Fixed size: one line, "..." if too long (DOTS only works with a fixed height)
    lv_obj_set_size(v, 600, lv_font_get_line_height(&ui_font_Big));
    lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_DOTS);
    return v;
}

static void vu_create(vu_t *vu, lv_obj_t *parent, int32_t y, const char *name)
{
    lv_obj_t *n = label(parent, &ui_font_Big, COLOR_DIM, name);
    lv_obj_set_pos(n, 0, y - 2);
    vu->bar = lv_bar_create(parent);
    lv_obj_set_pos(vu->bar, 28, y);
    lv_obj_set_size(vu->bar, 590, VU_H);
    lv_bar_set_range(vu->bar, VU_MIN_DB, 0);
    lv_bar_set_value(vu->bar, VU_MIN_DB, LV_ANIM_OFF);
    lv_obj_set_style_radius(vu->bar, 4, LV_PART_MAIN);
    lv_obj_set_style_radius(vu->bar, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(vu->bar, lv_color_hex(0x262C34), LV_PART_MAIN);
    lv_obj_set_style_bg_color(vu->bar, lv_color_hex(COLOR_PLAY), LV_PART_INDICATOR);
    // Solid colour, red near full scale (vu_update). No gradient: a horizontal gradient on these two bars took
    // about 75 ms per frame of LVGL rendering (8 FPS, core 1 at 99 %; 2026-12-11), against about 1 ms solid.
    lv_obj_set_clickable(vu->bar, false);

    vu->peak = lv_obj_create(parent);
    lv_obj_remove_style_all(vu->peak);
    lv_obj_set_size(vu->peak, 3, VU_H);
    lv_obj_set_style_bg_color(vu->peak, lv_color_hex(COLOR_TEXT), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(vu->peak, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_pos(vu->peak, 28, y);
    lv_obj_set_hidden(vu->peak, true);
    lv_obj_set_clickable(vu->peak, false);

    vu->value = label(parent, &ui_font_Big, COLOR_TEXT, "");
    lv_obj_set_pos(vu->value, 630, y - 2);
    lv_obj_set_width(vu->value, 110);
    lv_obj_set_style_text_align(vu->value, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    vu->level_db = VU_MIN_DB;
    vu->hold_db = VU_MIN_DB;
}

static void vu_update(vu_t *vu, float peak_db)
{
    // Instant attack, linear fall; peak hold 1.5 s
    vu->level_db = (peak_db > vu->level_db) ? peak_db : fmaxf(peak_db, vu->level_db - VU_FALL_DB);
    if (vu->level_db < VU_MIN_DB) vu->level_db = VU_MIN_DB;
    if (peak_db >= vu->hold_db) {
        vu->hold_db = peak_db;
        vu->hold_ticks = PEAK_HOLD_TICKS;
    } else if (vu->hold_ticks > 0) {
        vu->hold_ticks--;
    } else {
        vu->hold_db = fmaxf(vu->hold_db - VU_FALL_DB, (float)VU_MIN_DB);
    }

    const int32_t v = (int32_t)lroundf(vu->level_db);
    if (lv_bar_get_value(vu->bar) != v) lv_bar_set_value(vu->bar, v, LV_ANIM_OFF);
    const bool hot = vu->level_db > VU_HOT_DB;
    if (hot != vu->hot) {
        vu->hot = hot;
        lv_obj_set_style_bg_color(vu->bar, lv_color_hex(hot ? COLOR_WARN : COLOR_PLAY), LV_PART_INDICATOR);
    }

    const bool show = vu->hold_db > VU_MIN_DB;
    if (show) {
        const int32_t w = lv_obj_get_width(vu->bar);
        const int32_t x = lv_obj_get_x(vu->bar) + (int32_t)((vu->hold_db - VU_MIN_DB) * (w - 3) / -VU_MIN_DB);
        if (lv_obj_get_x(vu->peak) != x) lv_obj_set_x(vu->peak, x);
    }
    if (lv_obj_is_hidden(vu->peak) == show) lv_obj_set_hidden(vu->peak, !show);

    char text[16];
    if (vu->hold_db <= VU_MIN_DB) {
        strcpy(text, "-inf dB");
    } else {
        snprintf(text, sizeof(text), "%.1f dB", (double)vu->hold_db);
    }
    set_text(vu->value, text);
}

// What the screen shows of the current source (Bluetooth, web radio or µSD), filled from that source's status
typedef struct {
    const char *source;     // Header, ui_font_Huge (ASCII only)
    char state[24];
    uint32_t state_color;
    char peer[120];         // Latin-1 (fonts)
    bool signal_show;       // Bars shown (Bluetooth connected, WiFi up)
    bool signal_dbm_valid;
    int signal_dbm;
    int signal_level;       // 0..4
    bool has_title;
    char title[128];        // UTF-8
    char artist[96];
    char album[96];
    const char *no_title;   // Shown dim when there is no title
    const char *hint;       // Second line when there is no title
    uint32_t pos_ms;        // 0xFFFFFFFF: unknown
    uint32_t len_ms;        // 0 or 0xFFFFFFFF: unknown
    char codec[120];
    uint8_t quality;        // BtAudio_quality_t
    bool fixed_volume;      // Bluetooth source without absolute volume
} feed_t;

static void khz_text(uint32_t rate_hz, char *out, size_t size)
{
    // French decimal comma: 44,1 kHz, 48 kHz
    if (rate_hz % 1000 == 0) snprintf(out, size, "%" PRIu32, rate_hz / 1000);
    else snprintf(out, size, "%" PRIu32 ",%" PRIu32, rate_hz / 1000, (rate_hz % 1000) / 100);
}

static void feed_bluetooth(feed_t *f, const BtAudio_status_t &bt)
{
    f->source = "BLUETOOTH";
    if (!bt.ready) {
        strcpy(f->state, "ARRET");
        f->state_color = COLOR_WARN;
        strcpy(f->peer, "Bluetooth non démarré");
    } else if (!bt.connected) {
        strcpy(f->state, "ATTENTE");
        f->state_color = COLOR_DIM;
        snprintf(f->peer, sizeof(f->peer), "Visible sous le nom « %s »", bt.name);
    } else {
        strcpy(f->state, bt.playing ? "LECTURE" : "PAUSE");
        f->state_color = bt.playing ? COLOR_PLAY : COLOR_PAUSE;
        char name[64];
        ui_latin1_only(name, sizeof(name), bt.peer_name);
        snprintf(f->peer, sizeof(f->peer), "Connecté à %s", name[0] ? name : "...");
    }
    // RSSI in dBm of the received packets. Bars: >= -60, -70, -80, else 1 (indicative steps; the chip's
    // sensitivity is about -90 dBm)
    f->signal_show = bt.connected;
    f->signal_dbm_valid = bt.connected && bt.rssi_dbm_valid;
    f->signal_dbm = bt.rssi_dbm;
    f->signal_level = !f->signal_dbm_valid ? 0 : bt.rssi_dbm >= -60 ? 4 : bt.rssi_dbm >= -70 ? 3
                                              : bt.rssi_dbm >= -80 ? 2 : 1;
    f->has_title = bt.connected && bt.title[0] != 0;
    strlcpy(f->title, bt.title, sizeof(f->title));
    strlcpy(f->artist, bt.artist, sizeof(f->artist));
    strlcpy(f->album, bt.album, sizeof(f->album));
    f->no_title = bt.connected ? "Piste inconnue" : "Aucune source";
    f->hint = bt.connected && !bt.avrcp ? "La source ne donne pas les informations (AVRCP)" : "";
    f->pos_ms = bt.connected ? bt.track_pos_ms : 0xFFFFFFFF;
    f->len_ms = bt.track_length_ms;
    // Quality of the source: codec, bit rate (measured while playing, else the negotiated max), resolution
    if (bt.codec_kbps != 0) {
        char khz[16];
        khz_text(bt.rate_hz, khz, sizeof(khz));
        // AAC VBR: the rating comes from the peak, shown next to the current rate
        char peak[24] = "";
        if (bt.codec_vbr && bt.codec_peak_kbps != 0) {
            snprintf(peak, sizeof(peak), " (pointe %" PRIu32 ")", bt.codec_peak_kbps);
        }
        snprintf(f->codec, sizeof(f->codec), "%s, %s%" PRIu32 " kb/s%s, 16 bits %s kHz", bt.codec_short,
                 bt.codec_kbps_measured ? "" : "max ", bt.codec_kbps, peak, khz);
    } else {
        strlcpy(f->codec, bt.codec[0] ? bt.codec : "-", sizeof(f->codec));
    }
    f->quality = bt.codec_quality;
    f->fixed_volume = !bt.abs_volume;
}

static void feed_radio(feed_t *f)
{
    WebRadio_status_t st;
    WebRadio_getStatus(&st);
    f->source = "WIFI";
    const bool playing = st.state == RADIO_PLAYING;
    const bool active = st.state == RADIO_CONNECTING || st.state == RADIO_BUFFERING || playing;
    strlcpy(f->state, WebRadio_stateName(st.state), sizeof(f->state));
    f->state_color = playing ? COLOR_PLAY : (st.state == RADIO_RETRY || st.state == RADIO_NO_WIFI) ? COLOR_WARN
                                            : active ? COLOR_PAUSE : COLOR_DIM;
    char name[64], ssid[40];
    ui_latin1_only(name, sizeof(name), st.station_name[0] ? st.station_name : "-");
    ui_latin1_only(ssid, sizeof(ssid), st.wifi_ssid);
    if (st.wifi) snprintf(f->peer, sizeof(f->peer), "Radio : %s  (%s)", name, ssid);
    else snprintf(f->peer, sizeof(f->peer), "Radio : %s  (WiFi non connecté)", name);
    // WiFi RSSI. Bars as on the player screen: >= -55, -65, -75, else 1
    f->signal_show = st.wifi;
    f->signal_dbm_valid = st.wifi;
    f->signal_dbm = st.wifi_rssi;
    f->signal_level = !st.wifi ? 0 : st.wifi_rssi >= -55 ? 4 : st.wifi_rssi >= -65 ? 3 : st.wifi_rssi >= -75 ? 2 : 1;
    f->has_title = st.title[0] != 0;
    strlcpy(f->title, st.title, sizeof(f->title));
    strlcpy(f->artist, st.artist, sizeof(f->artist));
    strlcpy(f->album, st.album, sizeof(f->album));
    f->no_title = st.state == RADIO_IDLE ? "Aucun poste" : "Titre inconnu";
    f->hint = st.error[0] && !playing ? st.error : st.state == RADIO_IDLE ? "Choisissez un poste sur l'écran Radio" : "";
    // A radio has no track length: time since the stream started
    f->pos_ms = playing ? st.play_s * 1000 : 0xFFFFFFFF;
    f->len_ms = 0;
    if (st.rate_hz != 0) {
        char khz[16];
        khz_text(st.rate_hz, khz, sizeof(khz));
        const uint32_t kbps = st.kbps ? st.kbps : st.icy_kbps;
        snprintf(f->codec, sizeof(f->codec), "%s, %" PRIu32 " kb/s, %u bits %s kHz%s", st.codec, kbps, st.bits, khz,
                 st.channels == 1 ? ", mono" : "");
    } else {
        strlcpy(f->codec, st.codec[0] ? st.codec : "-", sizeof(f->codec));
    }
    f->quality = st.quality;
    f->fixed_volume = false;
}

static void feed_sd(feed_t *f)
{
    SdPlayer_status_t st;
    SdPlayer_getStatus(&st);
    f->source = "uSD";   // ui_font_Huge has no µ
    const bool playing = st.state == SD_PLAYING;
    const bool track = playing || st.state == SD_PAUSED;
    strlcpy(f->state, SdPlayer_stateName(st.state), sizeof(f->state));
    f->state_color = playing ? COLOR_PLAY : st.state == SD_PAUSED ? COLOR_PAUSE : st.state == SD_ERROR ? COLOR_WARN
                                                                                                     : COLOR_DIM;
    if (track) {
        const char *folder = strrchr(st.dir, '/');
        folder = folder ? folder + 1 : st.dir;
        char name[64];
        ui_latin1_only(name, sizeof(name), folder[0] ? folder : "Carte");
        snprintf(f->peer, sizeof(f->peer), "Carte µSD : %s, piste %d / %d", name, st.index + 1, st.count);
    } else {
        strcpy(f->peer, "Carte µSD");
    }
    f->signal_show = false;
    f->signal_dbm_valid = false;
    f->signal_level = 0;
    f->has_title = track && st.title[0] != 0;
    strlcpy(f->title, st.title, sizeof(f->title));
    strlcpy(f->artist, st.artist, sizeof(f->artist));
    strlcpy(f->album, st.album, sizeof(f->album));
    f->no_title = st.state == SD_SWITCHING ? "..." : "Lecteur µSD";
    f->hint = st.state == SD_ERROR ? st.error : st.state == SD_SWITCHING ? "" : "Choisissez un fichier sur l'écran Musique";
    f->pos_ms = track ? st.pos_ms : 0xFFFFFFFF;
    f->len_ms = st.dur_ms;
    const bool mp3 = strcmp(st.codec, "MP3") == 0;
    if (track && st.rate_hz != 0) {
        char khz[16];
        khz_text(st.rate_hz, khz, sizeof(khz));
        // MP3: decoded in float, sent in 32 bits; its "bits" are those of a 16-bit source
        snprintf(f->codec, sizeof(f->codec), "%s, %" PRIu32 " kb/s, %u bits %s kHz%s", st.codec, st.kbps, st.bits,
                 khz, st.channels == 1 ? ", mono" : "");
        f->quality = !mp3 ? BT_QUALITY_VERY_HIGH : st.kbps >= 320 ? BT_QUALITY_VERY_HIGH
                     : st.kbps >= 192 ? BT_QUALITY_HIGH : st.kbps >= 128 ? BT_QUALITY_MEDIUM : BT_QUALITY_LOW;
    } else {
        strcpy(f->codec, "-");
        f->quality = BT_QUALITY_UNKNOWN;
    }
    f->fixed_volume = false;
}

static void update_signal(const feed_t &f)
{
    char text[24];
    if (f.signal_dbm_valid) snprintf(text, sizeof(text), "%d dBm", f.signal_dbm);
    else text[0] = 0;
    set_text(s_signal, text);
    const int level = f.signal_level;
    set_color(s_signal, level <= 1 ? COLOR_PAUSE : COLOR_DIM);
    for (int i = 0; i < 4; i++) {
        const lv_color_t c = lv_color_hex(i < level ? (level <= 1 ? COLOR_PAUSE : COLOR_PLAY) : 0x262C34);
        if (!lv_color_eq(lv_obj_get_style_bg_color(s_signal_bars[i], LV_PART_MAIN), c)) {
            lv_obj_set_style_bg_color(s_signal_bars[i], c, LV_PART_MAIN);
        }
        if (lv_obj_is_hidden(s_signal_bars[i]) == f.signal_show) lv_obj_set_hidden(s_signal_bars[i], !f.signal_show);
    }
}

static void update_track(const feed_t &f, const AudioOut_stats_t &out)
{
    char text[200];
    char a[96], b[96];
    if (out.tone) {
        set_text(s_title, "Sinus de test");
        set_color(s_title, COLOR_TEXT);
        set_text(s_artist, "Console : audio stop pour revenir à la source");
    } else if (f.has_title) {
        ui_latin1_only(text, sizeof(text), f.title);
        set_text(s_title, text);
        set_color(s_title, COLOR_TEXT);
        ui_latin1_only(a, sizeof(a), f.artist);
        ui_latin1_only(b, sizeof(b), f.album);
        snprintf(text, sizeof(text), "%s%s%s", a, (a[0] && b[0]) ? "  \xC2\xB7  " : "", b);
        set_text(s_artist, text);
    } else {
        set_text(s_title, f.no_title);
        set_color(s_title, COLOR_DIM);
        ui_latin1_only(text, sizeof(text), f.hint);
        set_text(s_artist, text);
    }

    // Position
    const uint32_t len = f.len_ms, pos = f.pos_ms;
    const bool known = !out.tone && pos != 0xFFFFFFFF;
    const bool has_len = known && len != 0 && len != 0xFFFFFFFF;
    if (known) {
        char p[16], l[16];
        ms_text(pos, p, sizeof(p));
        if (has_len) {
            ms_text(len, l, sizeof(l));
            snprintf(text, sizeof(text), "%s / %s", p, l);
        } else {
            strlcpy(text, p, sizeof(text));
        }
    } else {
        text[0] = 0;
    }
    set_text(s_track_time, text);
    const int32_t permille = has_len ? (int32_t)((uint64_t)(pos < len ? pos : len) * 1000 / len) : 0;
    if (lv_bar_get_value(s_track_bar) != permille) lv_bar_set_value(s_track_bar, permille, LV_ANIM_OFF);
    if (lv_obj_is_hidden(s_track_bar) == has_len) lv_obj_set_hidden(s_track_bar, !has_len);

    // Volume: applied in 32 bits by AudioOut (127 = unity, bit-exact)
    if (out.tone) {
        strcpy(text, "-12 dBFS");
    } else if (out.volume >= 127) {
        snprintf(text, sizeof(text), "Vol. 100 %%  \xC2\xB7  0 dB%s", f.fixed_volume ? " (fixe)" : "");
    } else if (out.volume == 0) {
        strcpy(text, "Vol. 0 %  \xC2\xB7  muet");
    } else {
        snprintf(text, sizeof(text), "Vol. %d %%  \xC2\xB7  %.1f dB", (out.volume * 100 + 63) / 127,
                 (double)out.volume_db);
    }
    set_text(s_volume, text);
}

static void update_texts(void)
{
    char text[160];
    AudioOut_stats_t out;
    AudioOut_getStats(&out);
    static feed_t f;   // About 700 bytes: not on the LVGL task's stack
    memset(&f, 0, sizeof(f));
    const uint8_t source = WebRadio_source();
    if (source == AUDIO_SOURCE_RADIO) {
        feed_radio(&f);
    } else if (source == AUDIO_SOURCE_SD) {
        feed_sd(&f);
    } else {
        BtAudio_status_t bt;
        BtAudio_getStatus(&bt);
        feed_bluetooth(&f, bt);
    }

    const time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    strftime(text, sizeof(text), "%H:%M:%S", &local);
    set_text(s_time, text);

    // Source and state
    if (out.tone) {
        set_text(s_source, "SON TEST");
        set_text(s_state, "LECTURE");
        set_color(s_state, COLOR_PLAY);
        set_text(s_peer, "Console : audio tone");
    } else {
        set_text(s_source, f.source);
        set_text(s_state, f.state);
        set_color(s_state, f.state_color);
        set_text(s_peer, f.peer);
    }
    update_signal(f);
    update_track(f, out);

    // Codec
    if (out.tone) {
        set_text(s_val_codec, "Sinus à -12 dBFS");
        set_color(s_val_codec, COLOR_TEXT);
        ui_quality_set(s_quality, BT_QUALITY_UNKNOWN);
    } else {
        set_text(s_val_codec, f.codec);
        // Rating: the text in its colour and the dots (basse 1 .. très haute 4)
        set_color(s_val_codec, f.quality != BT_QUALITY_UNKNOWN ? ui_quality_color(f.quality) : COLOR_TEXT);
        ui_quality_set(s_quality, f.quality);
    }

    // Output and clock
    if (out.running) {
        snprintf(text, sizeof(text), "%" PRIu32 " Hz, %s, I2S 32 bits", out.rate_hz, Dac_shortName());
        set_text(s_val_out, text);
        set_color(s_val_out, COLOR_TEXT);
        // MCLK and the correction that makes it follow the source clock (drift correction)
        snprintf(text, sizeof(text), "APLL, MCLK %.4f MHz (%" PRIu32 " fs), suivi %s %+.1f ppm", out.mclk_hz / 1e6,
                 out.rate_hz ? (out.mclk_hz + out.rate_hz / 2) / out.rate_hz : 0, out.drift_auto ? "auto" : "fixe",
                 (double)out.drift_ppm);
        set_text(s_val_clock, text);
    } else {
        set_text(s_val_out, "Sortie audio arrêtée (broches I2S ?)");
        set_color(s_val_out, COLOR_WARN);
        set_text(s_val_clock, "-");
    }

    // Buffer and losses
    snprintf(text, sizeof(text), "%" PRIu32 " ms", out.buffer_ms);
    set_text(s_val_buffer, text);
    const int32_t pct = out.buffer_max_ms ? (int32_t)(out.buffer_ms * 100 / out.buffer_max_ms) : 0;
    if (lv_bar_get_value(s_buffer_bar) != pct) lv_bar_set_value(s_buffer_bar, pct, LV_ANIM_OFF);
    snprintf(text, sizeof(text), "%" PRIu32 " décrochage%s, %" PRIu64 " octets perdus", out.underruns,
             out.underruns > 1 ? "s" : "", out.dropped_bytes);
    set_text(s_val_loss, text);
    set_color(s_val_loss, (out.underruns || out.dropped_bytes || out.write_errors) ? COLOR_PAUSE : COLOR_TEXT);
}

static void timer_cb(lv_timer_t *)
{
    if (lv_screen_active() != s_scr) return;   // Nothing to do while another screen is shown
    float l, r;
    AudioOut_takePeaks(&l, &r);
    vu_update(&s_vu[0], l);
    vu_update(&s_vu[1], r);
    if (s_tick++ % TEXT_EVERY == 0) update_texts();
}

static void create(void)
{
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(s_scr, false);
    const int32_t big_h = lv_font_get_line_height(&ui_font_Big);
    const int32_t medium_h = lv_font_get_line_height(&ui_font_Medium);

    // Header
    lv_obj_t *title = label(s_scr, &ui_font_Big, COLOR_ACCENT, "MEZZ-AUDIO");
    lv_obj_set_pos(title, 24, 12);
    s_time = label(s_scr, &ui_font_Big, COLOR_DIM, "");
    lv_obj_align(s_time, LV_ALIGN_TOP_RIGHT, -24, 12);

    // Source, state, connected device and its signal
    s_source = label(s_scr, &ui_font_Huge, COLOR_TEXT, "BLUETOOTH");
    lv_obj_set_pos(s_source, 24, 38);
    s_state = label(s_scr, &ui_font_Number, COLOR_DIM, "");
    lv_obj_align(s_state, LV_ALIGN_TOP_RIGHT, -24, 52);
    s_peer = label(s_scr, &ui_font_Big, COLOR_DIM, "");
    lv_obj_set_pos(s_peer, 24, 88);
    lv_obj_set_size(s_peer, 580, big_h);
    lv_label_set_long_mode(s_peer, LV_LABEL_LONG_MODE_DOTS);
    s_signal = label(s_scr, &ui_font_Big, COLOR_DIM, "");
    lv_obj_set_pos(s_signal, 610, 88);
    lv_obj_set_width(s_signal, 120);
    lv_obj_set_style_text_align(s_signal, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    for (int i = 0; i < 4; i++) {
        lv_obj_t *b = lv_obj_create(s_scr);
        lv_obj_remove_style_all(b);
        const int32_t h = 5 + 4 * i;
        lv_obj_set_size(b, 6, h);
        lv_obj_set_pos(b, 742 + 9 * i, 88 + 18 - h);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(b, lv_color_hex(0x262C34), LV_PART_MAIN);
        lv_obj_set_style_radius(b, 1, LV_PART_MAIN);
        lv_obj_set_clickable(b, false);
        lv_obj_set_hidden(b, true);
        s_signal_bars[i] = b;
    }

    // Track (AVRCP): title, artist and album, position, volume
    lv_obj_t *track = card(s_scr, 16, 116, 768, 96);
    s_title = label(track, &ui_font_Big, COLOR_TEXT, "");
    lv_obj_set_pos(s_title, 0, 0);
    lv_obj_set_size(s_title, 744, big_h);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_MODE_DOTS);
    s_artist = label(track, &ui_font_Medium, COLOR_DIM, "");
    lv_obj_set_pos(s_artist, 0, 26);
    lv_obj_set_size(s_artist, 744, medium_h);
    lv_label_set_long_mode(s_artist, LV_LABEL_LONG_MODE_DOTS);
    s_track_bar = bar(track, 0, 56, 400, 8, 1000, COLOR_ACCENT);
    lv_obj_set_hidden(s_track_bar, true);
    s_track_time = label(track, &ui_font_Medium, COLOR_TEXT, "");
    lv_obj_set_pos(s_track_time, 412, 51);
    s_volume = label(track, &ui_font_Medium, COLOR_TEXT, "");
    lv_obj_set_width(s_volume, 250);
    lv_obj_set_pos(s_volume, 494, 51);
    lv_obj_set_style_text_align(s_volume, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    // Feed details
    static constexpr int32_t ROW = 25;
    lv_obj_t *info = card(s_scr, 16, 220, 768, 5 * ROW + 22);
    s_val_codec = row(info, 0 * ROW, "Codec");
    lv_obj_set_width(s_val_codec, 548);
    s_quality = ui_quality_create(info);
    lv_obj_set_pos(s_quality, 744 - UI_QUALITY_W, (big_h - UI_QUALITY_H) / 2);
    s_val_out = row(info, 1 * ROW, "Sortie");
    s_val_clock = row(info, 2 * ROW, "Horloge");
    s_val_buffer = row(info, 3 * ROW, "Tampon");
    lv_obj_set_width(s_val_buffer, 100);
    s_buffer_bar = bar(info, 250, 3 * ROW + 6, 460, 10, 100, COLOR_ACCENT);
    s_val_loss = row(info, 4 * ROW, "Pertes");

    // VU meters (peak, dBFS)
    lv_obj_t *vu = card(s_scr, 16, 375, 768, 2 * VU_H + 6 + 24);
    vu_create(&s_vu[0], vu, 0, "G");
    vu_create(&s_vu[1], vu, VU_H + 6, "D");

    lv_obj_t *hint = label(s_scr, &ui_font_Small, COLOR_DIM, "Glisser à gauche ou à droite : changer d'écran");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -6);

    s_timer = lv_timer_create(timer_cb, VU_PERIOD_MS, NULL);
    update_texts();
}

void AudioScreen_show(void)
{
    if (s_scr == NULL) create();
    if (lv_screen_active() != s_scr) lv_screen_load_anim(s_scr, LV_SCREEN_LOAD_ANIM_FADE_ON, 100, 0, false);
}

lv_obj_t *AudioScreen_get(void) { return s_scr; }
