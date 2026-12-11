// Home screen: the audio feed.
//
// Built in code (not SquareLine) and kept for the whole run: shown at boot. First of the screens changed by a
// horizontal swipe (GuiEngine: Bluetooth - Game of Life - System).
// Refresh: VU meters every 50 ms, texts (and the Bluetooth signal) every 200 ms and only when they change (lv_label_set_text redraws even with
// the same text), and only while the screen is displayed: the UI stays light for the audio path.
// Fonts: ui_font_Big / Medium / Small hold Latin-1 (accents); ui_font_Huge and ui_font_Number are ASCII only.
// Texts from the phone (device name, title, artist, album) are UTF-8: latin1_only() maps them to what the fonts hold.

#include "AudioScreen.h"
#include "AudioOut.h"
#include "BtAudio.h"
#include "Dac.h"
#include "ui.h"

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

// UTF-8 -> what the Latin-1 fonts can draw: U+0000..U+00FF kept, usual typographic signs mapped to ASCII,
// anything else (emoji, other scripts) shown as '?'. Output stays UTF-8 (LVGL decodes UTF-8).
static void latin1_only(char *dst, size_t size, const char *src)
{
    size_t o = 0;
    const uint8_t *p = (const uint8_t *)src;
    while (*p != 0 && o + 4 < size) {
        uint32_t cp;
        int n;
        if (*p < 0x80) { cp = *p; n = 1; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; n = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; n = 3; }
        else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; n = 4; }
        else { p++; continue; }   // Stray continuation byte
        int i = 1;
        for (; i < n && (p[i] & 0xC0) == 0x80; i++) cp = (cp << 6) | (p[i] & 0x3F);
        p += i;
        if (i < n) cp = '?';      // Truncated sequence
        const char *map = NULL;
        switch (cp) {
            case 0x2018: case 0x2019: case 0x201A: case 0x2032: map = "'"; break;
            case 0x201C: case 0x201D: case 0x201E: case 0x2033: map = "\""; break;
            case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: map = "-"; break;
            case 0x2026: map = "..."; break;
            case 0x2022: case 0x2027: map = "\xC2\xB7"; break;   // Middle dot
            case 0x00A0: case 0x2002: case 0x2003: case 0x2009: case 0x202F: map = " "; break;
            case 0xFE0F: case 0x200B: case 0x200D: case 0xFEFF: map = ""; break;   // Invisible
            default: break;
        }
        if (map != NULL) {
            for (; *map != 0 && o + 1 < size; map++) dst[o++] = *map;
        } else if (cp < 0x20) {
            dst[o++] = ' ';
        } else if (cp < 0x80) {
            dst[o++] = (char)cp;
        } else if (cp <= 0xFF) {
            dst[o++] = (char)(0xC0 | (cp >> 6));
            dst[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            dst[o++] = '?';
        }
    }
    dst[o] = 0;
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

static void update_signal(const BtAudio_status_t &bt)
{
    // RSSI in dBm of the received packets. Bars: >= -60, -70, -80, else 1 (indicative steps; the chip's
    // sensitivity is about -90 dBm)
    char text[24];
    int level = 0;
    if (bt.connected && bt.rssi_dbm_valid) {
        snprintf(text, sizeof(text), "%d dBm", bt.rssi_dbm);
        level = bt.rssi_dbm >= -60 ? 4 : bt.rssi_dbm >= -70 ? 3 : bt.rssi_dbm >= -80 ? 2 : 1;
    } else {
        text[0] = 0;
    }
    set_text(s_signal, text);
    set_color(s_signal, level <= 1 ? COLOR_PAUSE : COLOR_DIM);
    const bool show = bt.connected;
    for (int i = 0; i < 4; i++) {
        const lv_color_t c = lv_color_hex(i < level ? (level <= 1 ? COLOR_PAUSE : COLOR_PLAY) : 0x262C34);
        if (!lv_color_eq(lv_obj_get_style_bg_color(s_signal_bars[i], LV_PART_MAIN), c)) {
            lv_obj_set_style_bg_color(s_signal_bars[i], c, LV_PART_MAIN);
        }
        if (lv_obj_is_hidden(s_signal_bars[i]) == show) lv_obj_set_hidden(s_signal_bars[i], !show);
    }
}

static void update_track(const BtAudio_status_t &bt, const AudioOut_stats_t &out)
{
    char text[200];
    char a[96], b[96];
    if (out.tone) {
        set_text(s_title, "Sinus de test");
        set_color(s_title, COLOR_TEXT);
        set_text(s_artist, "Console : audio stop pour revenir au Bluetooth");
    } else if (bt.connected && bt.title[0] != 0) {
        latin1_only(text, sizeof(text), bt.title);
        set_text(s_title, text);
        set_color(s_title, COLOR_TEXT);
        latin1_only(a, sizeof(a), bt.artist);
        latin1_only(b, sizeof(b), bt.album);
        snprintf(text, sizeof(text), "%s%s%s", a, (a[0] && b[0]) ? "  \xC2\xB7  " : "", b);
        set_text(s_artist, text);
    } else {
        set_text(s_title, bt.connected ? "Piste inconnue" : "Aucune source");
        set_color(s_title, COLOR_DIM);
        set_text(s_artist, bt.connected && !bt.avrcp ? "La source ne donne pas les informations (AVRCP)" : "");
    }

    // Position
    const uint32_t len = bt.track_length_ms, pos = bt.track_pos_ms;
    const bool known = !out.tone && bt.connected && pos != 0xFFFFFFFF;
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
        snprintf(text, sizeof(text), "Vol. 100 %%  \xC2\xB7  0 dB%s", bt.abs_volume ? "" : " (fixe)");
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
    BtAudio_status_t bt;
    BtAudio_getStatus(&bt);
    AudioOut_stats_t out;
    AudioOut_getStats(&out);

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
        set_text(s_source, "BLUETOOTH");
        if (!bt.ready) {
            set_text(s_state, "ARRET");
            set_color(s_state, COLOR_WARN);
            set_text(s_peer, "Bluetooth non démarré");
        } else if (!bt.connected) {
            set_text(s_state, "ATTENTE");
            set_color(s_state, COLOR_DIM);
            snprintf(text, sizeof(text), "Visible sous le nom « %s »", bt.name);
            set_text(s_peer, text);
        } else {
            set_text(s_state, bt.playing ? "LECTURE" : "PAUSE");
            set_color(s_state, bt.playing ? COLOR_PLAY : COLOR_PAUSE);
            char name[64];
            latin1_only(name, sizeof(name), bt.peer_name);
            snprintf(text, sizeof(text), "Connecté à %s", name[0] ? name : "...");
            set_text(s_peer, text);
        }
    }
    update_signal(bt);
    update_track(bt, out);

    // Codec
    if (out.tone) {
        set_text(s_val_codec, "Sinus à -12 dBFS");
        set_color(s_val_codec, COLOR_TEXT);
    } else {
        // Quality of the source: codec, bit rate at the negotiated max, resolution, rating in colour
        if (bt.codec_kbps != 0) {
            // French decimal comma: 44,1 kHz, 48 kHz
            char khz[16];
            if (bt.rate_hz % 1000 == 0) {
                snprintf(khz, sizeof(khz), "%" PRIu32, bt.rate_hz / 1000);
            } else {
                snprintf(khz, sizeof(khz), "%" PRIu32 ",%" PRIu32, bt.rate_hz / 1000, (bt.rate_hz % 1000) / 100);
            }
            // Measured bit rate while playing, else the negotiated maximum ("max")
            // AAC VBR: the rating comes from the peak, shown next to the current rate
            char peak[24] = "";
            if (bt.codec_vbr && bt.codec_peak_kbps != 0) {
                snprintf(peak, sizeof(peak), " (pointe %" PRIu32 ")", bt.codec_peak_kbps);
            }
            snprintf(text, sizeof(text), "%s, %s%" PRIu32 " kb/s%s, 16 bits %s kHz : %s", bt.codec_short,
                     bt.codec_kbps_measured ? "" : "max ", bt.codec_kbps, peak, khz,
                     BtAudio_qualityName(bt.codec_quality));
            set_text(s_val_codec, text);
        } else {
            set_text(s_val_codec, bt.codec[0] ? bt.codec : "-");
        }
        static const uint32_t quality_color[] = {COLOR_TEXT, COLOR_WARN, COLOR_PAUSE, COLOR_PLAY, COLOR_ACCENT};
        set_color(s_val_codec, quality_color[bt.codec_quality <= BT_QUALITY_VERY_HIGH ? bt.codec_quality : 0]);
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
