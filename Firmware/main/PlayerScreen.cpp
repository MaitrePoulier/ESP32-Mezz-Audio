// Player screen (home screen): what plays and how to drive it, with fewer details than the Bluetooth screen.
//
// Built in code and kept for the whole run; first of the screens changed by a horizontal swipe (GuiEngine:
// Player - Source - Radio - Music - Game of Life - System).
// - Track: cover art (CoverArt, when the phone sends it; a note symbol otherwise), title, artist, album, position.
// - Buttons: previous, play / pause, next (AVRCP passthrough to the phone), volume - / + (applied here and notified
//   to the phone, whose slider follows).
// - Source in one line (codec, rate, bit rate) and its rating drawn as dots.
// - Spectrum: 24 bands (log, 20 Hz..20 kHz) of what is sent to the DAC, FFT of 4096 points
//   (Hann) computed here on core 1, 25 times a second while the screen is shown. The volume is compensated, so that
//   the bars show the music and not the volume setting. Solid bars only (gradients cost too much to render).
//   Touched: it takes the whole screen; touched again: back to its place (user, 2026-12-23).
// Texts every 200 ms and only when they change.

#include "PlayerScreen.h"
#include "AudioOut.h"
#include "BtAudio.h"
#include "CoverArt.h"
#include "UiWidgets.h"
#include "WebRadio.h"
#include "SdPlayer.h"
#include "ui.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"

static constexpr uint32_t SPECTRUM_MS = 40;            // 25 frames a second
static constexpr uint32_t TEXT_EVERY = 5;              // Texts every 5 spectrum frames (200 ms)
static constexpr int VOLUME_STEP = 6;                  // AVRCP steps per press (127 = 100 %): about 5 %

static constexpr int FFT_N = 4096;                     // 12 Hz bins at 48 kHz: one bin at least per low band
static constexpr int BANDS = 24;
static constexpr float F_LOW = 20.0f, F_HIGH = 20000.0f;
static constexpr float DB_MIN = -66.0f;                // Bottom of the bars
static constexpr float FALL_DB = 2.0f;                 // Per frame: 50 dB/s
static constexpr float PEAK_FALL_DB = 1.0f;
static constexpr uint32_t PEAK_HOLD = 15;              // Frames (0.6 s)

static lv_obj_t *s_scr = NULL;
static lv_obj_t *s_time, *s_state, *s_peer, *s_signal_bars[4];
static lv_obj_t *s_title, *s_artist, *s_album, *s_track_bar, *s_track_time;
static lv_obj_t *s_btn_prev, *s_btn_play, *s_btn_next, *s_play_icon;
static lv_obj_t *s_volume, *s_source, *s_source2, *s_quality;
static uint32_t s_tick = 0;

// Cover art: canvas on one of the two CoverArt images (one draw buffer descriptor each), symbol when there is none
static lv_obj_t *s_cover, *s_cover_none;
static lv_draw_buf_t s_cover_buf[2];
static const uint16_t *s_cover_pix[2] = {nullptr, nullptr};
static uint32_t s_cover_gen = 0;

// Spectrum
static float *s_re, *s_im, *s_win, *s_cos, *s_sin;     // PSRAM
static lv_obj_t *s_spec_card;
static lv_obj_t *s_spec;                               // Canvas showing s_pix
static bool s_spec_full = false;                       // Whole screen
static uint16_t *s_pix;                                // RGB565 image of the bars (PSRAM)
static int32_t s_pix_stride;                           // In pixels
static lv_draw_buf_t s_spec_buf;
static constexpr int32_t SPEC_W_MAX = 776, SPEC_H_MAX = 436;   // Whole screen (card padding 12, marks 20)
static int32_t s_spec_w = 744, s_spec_h = 112;         // Bar area
static constexpr int32_t BAR_GAP = 6;
static int32_t s_bar_h[BANDS], s_cap_h[BANDS];         // Heights drawn (cap: -1 hidden)
static int32_t s_bar_x0;
static float s_level[BANDS], s_peak[BANDS];
static uint32_t s_hold[BANDS];
static uint32_t s_vis_last = 0;
static int32_t s_bar_w;

// ============================================================================
// Events
// ============================================================================

static void transport_cb(lv_event_t *e)
{
    const BtAudio_cmd_t cmd = (BtAudio_cmd_t)(intptr_t)lv_event_get_user_data(e);
    if (WebRadio_source() == AUDIO_SOURCE_SD) {
        // µSD: previous / next track, play / pause
        if (cmd == BT_CMD_PREVIOUS) SdPlayer_step(-1);
        else if (cmd == BT_CMD_NEXT) SdPlayer_step(1);
        else SdPlayer_toggle();
        return;
    }
    if (!WebRadio_isRadioMode()) {
        BtAudio_command(cmd);
        return;
    }
    // Radio: previous / next station, play / stop
    if (cmd == BT_CMD_PREVIOUS) WebRadio_step(-1);
    else if (cmd == BT_CMD_NEXT) WebRadio_step(1);
    else WebRadio_toggle();
}

static void volume_cb(lv_event_t *e)
{
    const int dir = (int)(intptr_t)lv_event_get_user_data(e);
    int v = AudioOut_getVolume() + dir * VOLUME_STEP;
    v = v < 0 ? 0 : v > 127 ? 127 : v;
    if (WebRadio_source() != AUDIO_SOURCE_BLUETOOTH) AudioOut_setVolume((uint8_t)v);   // Bluetooth off: nobody to notify
    else BtAudio_setVolume((uint8_t)v);
}

// ============================================================================
// Spectrum
// ============================================================================

// Real FFT of FFT_N points through a complex FFT of HALF_N points (about half the time of the FFT_N-point complex
// FFT used before, 1.6 ms a frame, 2026-12-13). The even samples go to the real part, the odd ones to the imaginary
// part; the spectrum of the real signal is then rebuilt from Z[k] and Z[HALF_N - k]:
//   X[k] = (Z[k] + conj Z[M-k]) / 2 - j W^k (Z[k] - conj Z[M-k]) / 2,   W = exp(-2 pi j / FFT_N), M = HALF_N
static constexpr int HALF_N = FFT_N / 2;

// In-place radix-2 complex FFT (decimation in time), HALF_N points. Twiddles from the FFT_N tables (one in two).
static void fft_half(float *re, float *im)
{
    for (int i = 1, j = 0; i < HALF_N; i++) {
        int bit = HALF_N >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= HALF_N; len <<= 1) {
        const int half = len >> 1, step = FFT_N / len;   // exp(-2 pi j k / len) = table[k x FFT_N / len]
        for (int i = 0; i < HALF_N; i += len) {
            for (int k = 0; k < half; k++) {
                const float wr = s_cos[k * step], wi = -s_sin[k * step];
                float *ar = &re[i + k], *ai = &im[i + k], *br = &re[i + k + half], *bi = &im[i + k + half];
                const float xr = *br * wr - *bi * wi, xi = *br * wi + *bi * wr;
                *br = *ar - xr;
                *bi = *ai - xi;
                *ar += xr;
                *ai += xi;
            }
        }
    }
}

// x: FFT_N samples (windowed here). Out: power |X[k]|^2 of bins 0..HALF_N-1 in pw (may be x + HALF_N). im: HALF_N.
static void real_fft_power(float *x, float *im, float *pw)
{
    for (int n = 0; n < HALF_N; n++) {   // In place: x[n] is written after x[2n] and x[2n+1] were read
        const float even = x[2 * n] * s_win[2 * n];
        im[n] = x[2 * n + 1] * s_win[2 * n + 1];
        x[n] = even;
    }
    fft_half(x, im);
    // k = 0: DC (Z[0] real + imaginary parts)
    pw[0] = (x[0] + im[0]) * (x[0] + im[0]);
    // k and M - k together: both need Z[k] and Z[M-k]; k = M/2 pairs with itself
    for (int k = 1; k <= HALF_N / 2; k++) {
        const int m = HALF_N - k;
        const float zr = x[k], zi = im[k], cr = x[m], ci = im[m];
        // Even part E = (Z[k] + conj Z[m]) / 2, odd part O = (Z[k] - conj Z[m]) / (2 j)
        const float er = 0.5f * (zr + cr), ei = 0.5f * (zi - ci);
        const float or_ = 0.5f * (zi + ci), oi = -0.5f * (zr - cr);
        // X[k] = E + W^k O, X[m] = conj(E) - conj(W^k O) x ... written out with W^m = -conj(W^k)
        const float wr = s_cos[k], wi = -s_sin[k];
        const float tr = wr * or_ - wi * oi, ti = wr * oi + wi * or_;
        const float xr = er + tr, xi = ei + ti;      // X[k]
        const float yr = er - tr, yi = -ei + ti;     // X[m] = conj(E[k]) - conj(W^k O[k])
        pw[k] = xr * xr + xi * xi;
        pw[m] = yr * yr + yi * yi;
    }
}

static bool spectrum_init(void)
{
    s_re = (float *)heap_caps_malloc(FFT_N * sizeof(float), MALLOC_CAP_SPIRAM);
    s_im = (float *)heap_caps_malloc(HALF_N * sizeof(float), MALLOC_CAP_SPIRAM);
    s_win = (float *)heap_caps_malloc(FFT_N * sizeof(float), MALLOC_CAP_SPIRAM);
    s_cos = (float *)heap_caps_malloc(FFT_N / 2 * sizeof(float), MALLOC_CAP_SPIRAM);
    s_sin = (float *)heap_caps_malloc(FFT_N / 2 * sizeof(float), MALLOC_CAP_SPIRAM);
    if (!s_re || !s_im || !s_win || !s_cos || !s_sin) {
        s_re = NULL;   // Spectrum off
        return false;
    }
    for (int i = 0; i < FFT_N; i++) s_win[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / FFT_N);   // Hann
    for (int k = 0; k < FFT_N / 2; k++) {
        s_cos[k] = cosf(2.0f * (float)M_PI * k / FFT_N);
        s_sin[k] = sinf(2.0f * (float)M_PI * k / FFT_N);
    }
    for (int b = 0; b < BANDS; b++) s_level[b] = s_peak[b] = DB_MIN;
    return true;
}

// Level of each band in dB (full-scale sine = 0 dB): highest bin of the band, or the nearest bin when the band is
// narrower than one bin (low bands)
static void spectrum_compute(float db[BANDS], float offset_db)
{
    const uint32_t w = AudioOut_visRead(s_re, FFT_N);
    const bool fresh = w != s_vis_last;
    s_vis_last = w;
    if (!fresh) {   // Nothing sent since the last frame: silence
        for (int b = 0; b < BANDS; b++) db[b] = DB_MIN;
        return;
    }
    float *const pw = s_re + HALF_N;   // Power of bins 0..HALF_N-1, over the second half of the samples
    real_fft_power(s_re, s_im, pw);
    const float rate = (float)AudioOut_sampleRate();
    const float df = rate / FFT_N;
    const float f_high = fminf(F_HIGH, 0.48f * rate);
    const float scale_db = 20.0f * log10f(4.0f / FFT_N);   // 2 (one-sided) / (N x 0.5, Hann coherent gain)
    for (int b = 0; b < BANDS; b++) {
        const float f0 = F_LOW * powf(f_high / F_LOW, (float)b / BANDS);
        const float f1 = F_LOW * powf(f_high / F_LOW, (float)(b + 1) / BANDS);
        int k0 = (int)ceilf(f0 / df), k1 = (int)floorf(f1 / df);
        if (k1 < k0) k0 = k1 = (int)lroundf(sqrtf(f0 * f1) / df);
        if (k1 >= FFT_N / 2) k1 = FFT_N / 2 - 1;
        float p = 0;
        for (int k = k0; k <= k1; k++) p = fmaxf(p, pw[k]);
        db[b] = p > 0 ? 10.0f * log10f(p) + scale_db + offset_db : DB_MIN;
    }
}

static int32_t db_to_h(float db)
{
    if (db <= DB_MIN) return 0;
    if (db >= 0) return s_spec_h;
    return (int32_t)lroundf((db - DB_MIN) / -DB_MIN * s_spec_h);
}

// The 24 bars and their peak caps are painted into an RGB565 image of our own (PSRAM, only the bands that changed),
// shown by a canvas: LVGL then only copies one image. Two slower ways were measured (2026-12-11, AAC from the PC):
// one LVGL object per bar and cap (8 FPS, 90 ms a frame: one invalid area per moving bar), then the 48 rectangles
// drawn with lv_draw_rect in one object (12 FPS, 50..70 ms a frame, core 1 at 98 %; 4 ms without the rectangles):
// the touch was then read every 40..180 ms and short taps were lost.
static int32_t cap_top(int b)
{
    if (s_cap_h[b] < 0) return -100;   // Hidden
    const int32_t y = s_spec_h - s_cap_h[b] - 3;
    return y < 0 ? 0 : y;
}

// Rows y0..y1-1 of one band
static void spectrum_paint_band(int b, int32_t y0, int32_t y1)
{
    const uint16_t bg = lv_color_to_u16(lv_color_hex(UI_COLOR_CARD));
    const uint16_t bar = lv_color_to_u16(lv_color_hex(UI_COLOR_ACCENT));
    const uint16_t cap = lv_color_to_u16(lv_color_hex(UI_COLOR_TEXT));
    const int32_t bar_top = s_spec_h - s_bar_h[b], cap_y = cap_top(b);
    uint16_t *col = s_pix + y0 * s_pix_stride + s_bar_x0 + b * (s_bar_w + BAR_GAP);
    for (int32_t y = y0; y < y1; y++, col += s_pix_stride) {
        const uint16_t c = (y >= cap_y && y < cap_y + 3) ? cap : y >= bar_top ? bar : bg;
        for (int32_t x = 0; x < s_bar_w; x++) col[x] = c;
    }
}

static void spectrum_update(const AudioOut_stats_t &out)
{
    // Volume compensated (not the tone: it ignores the volume)
    const float offset = (!out.tone && out.volume > 0) ? -out.volume_db : 0.0f;
    float db[BANDS];
    spectrum_compute(db, offset);
    int32_t top = s_spec_h, bottom = 0;   // Rows that changed, all bands
    for (int b = 0; b < BANDS; b++) {
        s_level[b] = fmaxf(db[b], s_level[b] - FALL_DB);
        if (s_level[b] < DB_MIN) s_level[b] = DB_MIN;
        if (s_level[b] >= s_peak[b]) {
            s_peak[b] = s_level[b];
            s_hold[b] = PEAK_HOLD;
        } else if (s_hold[b] > 0) {
            s_hold[b]--;
        } else {
            s_peak[b] = fmaxf(s_peak[b] - PEAK_FALL_DB, DB_MIN);
        }
        const int32_t h = db_to_h(s_level[b]);
        const int32_t cap = s_peak[b] > DB_MIN ? db_to_h(s_peak[b]) : -1;
        if (h != s_bar_h[b] || cap != s_cap_h[b]) {
            // From the highest to the lowest edge that moved: the rest of the band keeps its colour
            int32_t y0 = s_spec_h, y1 = 0;
            const auto edges = [&]() {
                const int32_t bar_y = s_spec_h - s_bar_h[b], cap_y = cap_top(b);
                y0 = LV_MIN(y0, bar_y);
                y1 = LV_MAX(y1, bar_y);
                if (cap_y >= 0) {
                    y0 = LV_MIN(y0, cap_y);
                    y1 = LV_MAX(y1, cap_y + 3);
                }
            };
            edges();
            s_bar_h[b] = h;
            s_cap_h[b] = cap;
            edges();
            y1 = LV_MIN(y1, s_spec_h);
            spectrum_paint_band(b, y0, y1);
            top = LV_MIN(top, y0);
            bottom = LV_MAX(bottom, y1);
        }
    }
    if (top < bottom) {   // One area a frame, only the rows that changed
        lv_area_t a;
        lv_obj_get_coords(s_spec, &a);
        a.y2 = a.y1 + bottom - 1;
        a.y1 += top;
        lv_obj_invalidate_area(s_spec, &a);
    }
}

// Frequency marks under the bars (positions for 44.1 / 48 kHz)
static const struct {
    float f;
    const char *text;
} s_marks[] = {{20, "20"}, {50, "50"}, {100, "100"}, {200, "200"}, {500, "500"}, {1000, "1 k"},
               {2000, "2 k"}, {5000, "5 k"}, {20000, "20 k"}};
static constexpr int MARKS = sizeof(s_marks) / sizeof(s_marks[0]);
static lv_obj_t *s_mark_labels[MARKS];

// In its place under the buttons, or over the whole screen (the card is the last child: above everything else)
static void spectrum_layout(bool full)
{
    s_spec_full = full;
    s_spec_w = full ? SPEC_W_MAX : 744;
    s_spec_h = full ? SPEC_H_MAX : 112;
    lv_obj_set_pos(s_spec_card, full ? 0 : 16, full ? 0 : 312);
    lv_obj_set_size(s_spec_card, full ? 800 : 768, full ? 480 : 156);
    lv_obj_set_style_radius(s_spec_card, full ? 0 : 10, LV_PART_MAIN);
    s_bar_w = (s_spec_w - (BANDS - 1) * BAR_GAP) / BANDS;
    s_bar_x0 = (s_spec_w - (BANDS * s_bar_w + (BANDS - 1) * BAR_GAP)) / 2;
    if (s_spec != NULL) {
        const uint32_t stride = lv_draw_buf_width_to_stride(s_spec_w, LV_COLOR_FORMAT_RGB565);
        const uint32_t size = stride * s_spec_h;
        s_pix_stride = (int32_t)(stride / 2);
        const uint16_t bg = lv_color_to_u16(lv_color_hex(UI_COLOR_CARD));
        for (uint32_t i = 0; i < size / 2; i++) s_pix[i] = bg;
        for (int b = 0; b < BANDS; b++) {   // Same levels at the new height
            s_bar_h[b] = db_to_h(s_level[b]);
            s_cap_h[b] = s_peak[b] > DB_MIN ? db_to_h(s_peak[b]) : -1;
            spectrum_paint_band(b, 0, s_spec_h);
        }
        lv_draw_buf_init(&s_spec_buf, s_spec_w, s_spec_h, LV_COLOR_FORMAT_RGB565, stride, s_pix, size);
        lv_canvas_set_draw_buf(s_spec, &s_spec_buf);
        lv_obj_invalidate(s_spec);
    }
    for (int i = 0; i < MARKS; i++) {
        const float pos = logf(s_marks[i].f / F_LOW) / logf(F_HIGH / F_LOW);   // 0..1 along the bands
        const int32_t x = s_bar_x0 + (int32_t)(pos * BANDS * (s_bar_w + BAR_GAP)) - 30;
        lv_obj_set_pos(s_mark_labels[i], LV_CLAMP(0, x, s_spec_w - 60), s_spec_h + 2);
    }
    s_tick = 0;   // Texts, not updated under the full-screen spectrum: right away
}

static void spectrum_click_cb(lv_event_t *) { spectrum_layout(!s_spec_full); }

static void spectrum_create(lv_obj_t *parent)
{
    s_spec_card = ui_card(parent, 16, 312, 768, 156);
    lv_obj_set_clickable(s_spec_card, true);
    lv_obj_set_gesture_bubble(s_spec_card, true);   // A swipe on it still changes the screen
    lv_obj_add_event_cb(s_spec_card, spectrum_click_cb, LV_EVENT_CLICKED, NULL);
    // One image, large enough for the whole screen
    const uint32_t size = lv_draw_buf_width_to_stride(SPEC_W_MAX, LV_COLOR_FORMAT_RGB565) * SPEC_H_MAX;
    s_pix = (uint16_t *)heap_caps_aligned_alloc(LV_DRAW_BUF_ALIGN, size, MALLOC_CAP_SPIRAM);
    if (s_pix != NULL) {
        s_spec = lv_canvas_create(s_spec_card);
        lv_obj_set_pos(s_spec, 0, 0);
        lv_obj_set_clickable(s_spec, false);
    }
    for (int i = 0; i < MARKS; i++) {
        lv_obj_t *l = ui_label(s_spec_card, &ui_font_Small, UI_COLOR_DIM, s_marks[i].text);
        lv_obj_set_width(l, 60);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        s_mark_labels[i] = l;
    }
    spectrum_layout(false);
}

// ============================================================================
// Texts
// ============================================================================

static void update_header(const BtAudio_status_t &bt, const AudioOut_stats_t &out)
{
    char text[96];
    const time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    strftime(text, sizeof(text), "%H:%M", &local);
    ui_set_text(s_time, text);

    if (out.tone) {
        ui_set_text(s_state, "SON TEST");
        ui_set_color(s_state, UI_COLOR_PLAY);
        ui_set_text(s_peer, "Console : audio stop");
    } else if (!bt.connected) {
        ui_set_text(s_state, bt.ready ? "ATTENTE" : "ARRET");
        ui_set_color(s_state, bt.ready ? UI_COLOR_DIM : UI_COLOR_WARN);
        snprintf(text, sizeof(text), "Bluetooth : « %s »", bt.name);
        ui_set_text(s_peer, text);
    } else {
        ui_set_text(s_state, bt.playing ? "LECTURE" : "PAUSE");
        ui_set_color(s_state, bt.playing ? UI_COLOR_PLAY : UI_COLOR_PAUSE);
        char name[64];
        ui_latin1_only(name, sizeof(name), bt.peer_name);
        ui_set_text(s_peer, name[0] ? name : "...");
    }

    int level = 0;
    if (bt.connected && bt.rssi_dbm_valid) {
        level = bt.rssi_dbm >= -60 ? 4 : bt.rssi_dbm >= -70 ? 3 : bt.rssi_dbm >= -80 ? 2 : 1;
    }
    for (int i = 0; i < 4; i++) {
        const lv_color_t c = lv_color_hex(i < level ? (level <= 1 ? UI_COLOR_PAUSE : UI_COLOR_PLAY) : UI_COLOR_TRACK);
        if (!lv_color_eq(lv_obj_get_style_bg_color(s_signal_bars[i], LV_PART_MAIN), c)) {
            lv_obj_set_style_bg_color(s_signal_bars[i], c, LV_PART_MAIN);
        }
        if (lv_obj_is_hidden(s_signal_bars[i]) == bt.connected) lv_obj_set_hidden(s_signal_bars[i], !bt.connected);
    }
}

static void update_track(const BtAudio_status_t &bt, const AudioOut_stats_t &out)
{
    char text[200];
    if (out.tone) {
        ui_set_text(s_title, "Sinus de test");
        ui_set_color(s_title, UI_COLOR_TEXT);
        ui_set_text(s_artist, "");
        ui_set_text(s_album, "");
    } else if (bt.connected && bt.title[0] != 0) {
        ui_latin1_only(text, sizeof(text), bt.title);
        ui_set_text(s_title, text);
        ui_set_color(s_title, UI_COLOR_TEXT);
        ui_latin1_only(text, sizeof(text), bt.artist);
        ui_set_text(s_artist, text);
        ui_latin1_only(text, sizeof(text), bt.album);
        ui_set_text(s_album, text);
    } else {
        ui_set_text(s_title, bt.connected ? "Piste inconnue" : "Aucune source");
        ui_set_color(s_title, UI_COLOR_DIM);
        ui_set_text(s_artist, bt.connected ? "" : "Connecter un téléphone en Bluetooth");
        ui_set_text(s_album, "");
    }

    const uint32_t len = bt.track_length_ms, pos = bt.track_pos_ms;
    const bool known = !out.tone && bt.connected && pos != 0xFFFFFFFF;
    const bool has_len = known && len != 0 && len != 0xFFFFFFFF;
    text[0] = 0;
    if (known) {
        const uint32_t p = pos / 1000;
        if (has_len) {
            const uint32_t l = len / 1000;
            snprintf(text, sizeof(text), "%" PRIu32 ":%02" PRIu32 " / %" PRIu32 ":%02" PRIu32, p / 60, p % 60, l / 60,
                     l % 60);
        } else {
            snprintf(text, sizeof(text), "%" PRIu32 ":%02" PRIu32, p / 60, p % 60);
        }
    }
    ui_set_text(s_track_time, text);
    const int32_t permille = has_len ? (int32_t)((uint64_t)(pos < len ? pos : len) * 1000 / len) : 0;
    if (lv_bar_get_value(s_track_bar) != permille) lv_bar_set_value(s_track_bar, permille, LV_ANIM_OFF);

    // Buttons: usable with an AVRCP connection; play or pause following the phone's player
    const bool can = bt.connected && bt.avrcp;
    lv_obj_t *const btns[] = {s_btn_prev, s_btn_play, s_btn_next};
    for (lv_obj_t *b : btns) {
        if (lv_obj_has_state(b, LV_STATE_DISABLED) == can) {
            if (can) lv_obj_remove_state(b, LV_STATE_DISABLED);
            else lv_obj_add_state(b, LV_STATE_DISABLED);
        }
    }
    ui_set_text(s_play_icon, (bt.player_playing || bt.playing) ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
}

static void update_source(const BtAudio_status_t &bt, const AudioOut_stats_t &out)
{
    char text[96];
    if (out.volume >= 127) strcpy(text, "100 %");
    else snprintf(text, sizeof(text), "%d %%", (out.volume * 100 + 63) / 127);
    ui_set_text(s_volume, text);

    if (bt.connected && bt.codec_kbps != 0 && !out.tone) {
        // "AAC" / "SBC" only: the details are on the Bluetooth screen
        char khz[16];
        if (bt.rate_hz % 1000 == 0) snprintf(khz, sizeof(khz), "%" PRIu32, bt.rate_hz / 1000);
        else snprintf(khz, sizeof(khz), "%" PRIu32 ",%" PRIu32, bt.rate_hz / 1000, (bt.rate_hz % 1000) / 100);
        snprintf(text, sizeof(text), "%s  %s kHz", bt.codec_type == BT_CODEC_AAC ? "AAC" : "SBC", khz);
        ui_set_text(s_source, text);
        snprintf(text, sizeof(text), "%s%" PRIu32 " kb/s", bt.codec_kbps_measured ? "" : "max ", bt.codec_kbps);
        ui_set_text(s_source2, text);
        ui_quality_set(s_quality, bt.codec_quality);
    } else {
        ui_set_text(s_source, "");
        ui_set_text(s_source2, "");
        ui_quality_set(s_quality, BT_QUALITY_UNKNOWN);
    }
}


// Radio mode: same layout, filled from WebRadio
static void update_radio(const WebRadio_status_t &st, const AudioOut_stats_t &out)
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
    ui_set_text(s_state, WebRadio_stateName(st.state));
    ui_set_color(s_state, playing ? UI_COLOR_PLAY : (st.state == RADIO_RETRY || st.state == RADIO_NO_WIFI)
                                                        ? UI_COLOR_WARN
                                                        : active ? UI_COLOR_PAUSE : UI_COLOR_DIM);
    char name[64];
    ui_latin1_only(name, sizeof(name), st.station_name);
    snprintf(text, sizeof(text), "Radio : %s", name);
    ui_set_text(s_peer, text);
    int level = 0;
    if (st.wifi) level = st.wifi_rssi >= -55 ? 4 : st.wifi_rssi >= -65 ? 3 : st.wifi_rssi >= -75 ? 2 : 1;
    for (int i = 0; i < 4; i++) {
        const lv_color_t c = lv_color_hex(i < level ? (level <= 1 ? UI_COLOR_PAUSE : UI_COLOR_PLAY) : UI_COLOR_TRACK);
        if (!lv_color_eq(lv_obj_get_style_bg_color(s_signal_bars[i], LV_PART_MAIN), c)) {
            lv_obj_set_style_bg_color(s_signal_bars[i], c, LV_PART_MAIN);
        }
        if (lv_obj_is_hidden(s_signal_bars[i]) == st.wifi) lv_obj_set_hidden(s_signal_bars[i], !st.wifi);
    }

    // Track: ICY / Vorbis comment title; error while it does not play
    if (st.error[0] && !playing) {
        ui_latin1_only(text, sizeof(text), st.error);
        ui_set_text(s_title, text);
        ui_set_color(s_title, UI_COLOR_WARN);
        ui_set_text(s_artist, "");
        ui_set_text(s_album, "");
    } else if (st.title[0] || st.artist[0]) {
        ui_latin1_only(text, sizeof(text), st.title);
        ui_set_text(s_title, text);
        ui_set_color(s_title, UI_COLOR_TEXT);
        ui_latin1_only(text, sizeof(text), st.artist);
        ui_set_text(s_artist, text);
        ui_latin1_only(text, sizeof(text), st.album[0] ? st.album : st.station_name);
        ui_set_text(s_album, text);
    } else {
        ui_set_text(s_title, name);
        ui_set_color(s_title, active ? UI_COLOR_TEXT : UI_COLOR_DIM);
        ui_latin1_only(text, sizeof(text), st.icy_name);
        ui_set_text(s_artist, text);
        ui_set_text(s_album, active ? "" : "Arrêtée");
    }
    // Position: time since the stream started; the bar shows the buffer (12 s full)
    text[0] = 0;
    if (playing) snprintf(text, sizeof(text), "%" PRIu32 ":%02" PRIu32, st.play_s / 60, st.play_s % 60);
    ui_set_text(s_track_time, text);
    const int32_t permille = active ? (int32_t)(st.buffer_ms > 12000 ? 1000 : st.buffer_ms / 12) : 0;
    if (lv_bar_get_value(s_track_bar) != permille) lv_bar_set_value(s_track_bar, permille, LV_ANIM_OFF);

    lv_obj_t *const btns[] = {s_btn_prev, s_btn_play, s_btn_next};
    for (lv_obj_t *b : btns) {
        if (lv_obj_has_state(b, LV_STATE_DISABLED)) lv_obj_remove_state(b, LV_STATE_DISABLED);
    }
    ui_set_text(s_play_icon, active ? LV_SYMBOL_STOP : LV_SYMBOL_PLAY);

    if (out.volume >= 127) strcpy(text, "100 %");
    else snprintf(text, sizeof(text), "%d %%", (out.volume * 100 + 63) / 127);
    ui_set_text(s_volume, text);
    if (st.codec[0] && st.rate_hz) {
        char khz[16];
        if (st.rate_hz % 1000 == 0) snprintf(khz, sizeof(khz), "%" PRIu32, st.rate_hz / 1000);
        else snprintf(khz, sizeof(khz), "%" PRIu32 ",%" PRIu32, st.rate_hz / 1000, (st.rate_hz % 1000) / 100);
        snprintf(text, sizeof(text), "%s  %s kHz", st.codec, khz);
        ui_set_text(s_source, text);
        if (st.kbps) snprintf(text, sizeof(text), "%" PRIu32 " kb/s", st.kbps);
        else text[0] = 0;
        ui_set_text(s_source2, text);
        ui_quality_set(s_quality, st.quality);
    } else {
        ui_set_text(s_source, "");
        ui_set_text(s_source2, "");
        ui_quality_set(s_quality, BT_QUALITY_UNKNOWN);
    }
}

// µSD mode: same layout, filled from SdPlayer
static void update_sd(const SdPlayer_status_t &st, const AudioOut_stats_t &out)
{
    char text[240];
    const time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    strftime(text, sizeof(text), "%H:%M", &local);
    ui_set_text(s_time, text);

    const bool playing = st.state == SD_PLAYING;
    const bool track = st.file[0] && (playing || st.state == SD_PAUSED);
    ui_set_text(s_state, SdPlayer_stateName(st.state));
    ui_set_color(s_state, playing ? UI_COLOR_PLAY : st.state == SD_ERROR ? UI_COLOR_WARN
                          : st.state == SD_PAUSED || st.state == SD_SWITCHING ? UI_COLOR_PAUSE : UI_COLOR_DIM);
    char folder[160];
    const size_t root = strlen(SD_PLAYER_ROOT);
    ui_latin1_only(folder, sizeof(folder), strlen(st.dir) > root ? st.dir + root + 1 : "carte");
    snprintf(text, sizeof(text), "µSD : %s", folder);
    ui_set_text(s_peer, text);
    for (int i = 0; i < 4; i++) {
        if (!lv_obj_is_hidden(s_signal_bars[i])) lv_obj_set_hidden(s_signal_bars[i], true);
    }

    if (st.state == SD_ERROR || (st.error[0] && !track)) {
        ui_latin1_only(text, sizeof(text), st.error);
        ui_set_text(s_title, text);
        ui_set_color(s_title, UI_COLOR_WARN);
        ui_set_text(s_artist, "");
        ui_set_text(s_album, "");
    } else if (track) {
        ui_latin1_only(text, sizeof(text), st.title);
        ui_set_text(s_title, text);
        ui_set_color(s_title, UI_COLOR_TEXT);
        ui_latin1_only(text, sizeof(text), st.artist);
        ui_set_text(s_artist, text);
        ui_latin1_only(text, sizeof(text), st.album[0] ? st.album : folder);
        ui_set_text(s_album, text);
    } else {
        ui_set_text(s_title, st.state == SD_SWITCHING ? "..." : "Lecteur µSD");
        ui_set_color(s_title, UI_COLOR_DIM);
        ui_set_text(s_artist, st.state == SD_SWITCHING ? "" : "Choisissez un fichier sur l'écran Musique");
        ui_set_text(s_album, "");
    }
    text[0] = 0;
    if (track) {
        snprintf(text, sizeof(text), "%" PRIu32 ":%02" PRIu32 " / %" PRIu32 ":%02" PRIu32, st.pos_ms / 60000,
                 st.pos_ms / 1000 % 60, st.dur_ms / 60000, st.dur_ms / 1000 % 60);
    }
    ui_set_text(s_track_time, text);
    const int32_t permille = track && st.dur_ms ? (int32_t)((uint64_t)st.pos_ms * 1000 / st.dur_ms) : 0;
    if (lv_bar_get_value(s_track_bar) != permille) lv_bar_set_value(s_track_bar, permille, LV_ANIM_OFF);

    lv_obj_t *const btns[] = {s_btn_prev, s_btn_play, s_btn_next};
    for (lv_obj_t *b : btns) {
        if (lv_obj_has_state(b, LV_STATE_DISABLED)) lv_obj_remove_state(b, LV_STATE_DISABLED);
    }
    ui_set_text(s_play_icon, playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);

    if (out.volume >= 127) strcpy(text, "100 %");
    else snprintf(text, sizeof(text), "%d %%", (out.volume * 100 + 63) / 127);
    ui_set_text(s_volume, text);
    if (track && st.rate_hz) {
        char khz[16];
        if (st.rate_hz % 1000 == 0) snprintf(khz, sizeof(khz), "%" PRIu32, st.rate_hz / 1000);
        else snprintf(khz, sizeof(khz), "%" PRIu32 ",%" PRIu32, st.rate_hz / 1000, (st.rate_hz % 1000) / 100);
        const bool mp3 = strcmp(st.codec, "MP3") == 0;
        if (mp3) snprintf(text, sizeof(text), "MP3  %s kHz", khz);
        else snprintf(text, sizeof(text), "%s %u bits  %s kHz", st.codec, st.bits, khz);
        ui_set_text(s_source, text);
        snprintf(text, sizeof(text), "%" PRIu32 " kb/s", st.kbps);
        ui_set_text(s_source2, text);
        ui_quality_set(s_quality, !mp3 ? BT_QUALITY_VERY_HIGH : st.kbps >= 320 ? BT_QUALITY_VERY_HIGH
                                  : st.kbps >= 192 ? BT_QUALITY_HIGH : st.kbps >= 128 ? BT_QUALITY_MEDIUM
                                                                      : BT_QUALITY_LOW);
    } else {
        ui_set_text(s_source, "");
        ui_set_text(s_source2, "");
        ui_quality_set(s_quality, BT_QUALITY_UNKNOWN);
    }
}

// µSD: touching the position bar seeks there
static void track_bar_cb(lv_event_t *e)
{
    if (WebRadio_source() != AUDIO_SOURCE_SD) return;
    SdPlayer_status_t st;
    SdPlayer_getStatus(&st);
    if (st.dur_ms == 0 || (st.state != SD_PLAYING && st.state != SD_PAUSED)) return;
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t a;
    lv_obj_get_coords(static_cast<lv_obj_t *>(lv_event_get_target(e)), &a);
    const int32_t w = lv_area_get_width(&a);
    int32_t x = p.x - a.x1;
    x = x < 0 ? 0 : x > w ? w : x;
    SdPlayer_seek((uint32_t)((uint64_t)st.dur_ms * x / (w > 0 ? w : 1)));
}

static void update_cover(void)
{
    const uint16_t *pix = nullptr;
    if (!CoverArt_take(&s_cover_gen, &pix)) return;
    if (pix == nullptr) {
        lv_obj_set_hidden(s_cover, true);
        lv_obj_set_hidden(s_cover_none, false);
        return;
    }
    // One descriptor per CoverArt image: the one being replaced is never the one LVGL draws
    int i = pix == s_cover_pix[0] ? 0 : pix == s_cover_pix[1] ? 1 : s_cover_pix[0] == nullptr ? 0 : 1;
    if (s_cover_pix[i] != pix) {
        s_cover_pix[i] = pix;
        const uint32_t stride = COVER_ART_PX * 2;
        lv_draw_buf_init(&s_cover_buf[i], COVER_ART_PX, COVER_ART_PX, LV_COLOR_FORMAT_RGB565, stride, (void *)pix,
                         stride * COVER_ART_PX);
    }
    lv_canvas_set_draw_buf(s_cover, &s_cover_buf[i]);   // Drops the image cache: same address, new content
    lv_obj_invalidate(s_cover);
    lv_obj_set_hidden(s_cover, false);
    lv_obj_set_hidden(s_cover_none, true);
}

static void timer_cb(lv_timer_t *)
{
    if (lv_screen_active() != s_scr) return;
    AudioOut_stats_t out;
    AudioOut_getStats(&out);
    if (s_re != NULL && s_pix != NULL) spectrum_update(out);
    if (s_spec_full) return;   // The texts are hidden
    if (s_tick++ % TEXT_EVERY != 0) return;
    if (WebRadio_source() == AUDIO_SOURCE_SD || SdPlayer_isActive()) {
        // µSD: cover from the FLAC file or the folder (CoverArt)
        SdPlayer_status_t st;
        SdPlayer_getStatus(&st);
        update_cover();
        update_sd(st, out);
        return;
    }
    if (WebRadio_isRadioMode()) {
        // No cover art on the radio: the note symbol; the Bluetooth cover comes back with the next CoverArt change
        if (!lv_obj_is_hidden(s_cover)) lv_obj_set_hidden(s_cover, true);
        if (lv_obj_is_hidden(s_cover_none)) lv_obj_set_hidden(s_cover_none, false);
        s_cover_gen = UINT32_MAX;
        WebRadio_status_t st;
        WebRadio_getStatus(&st);
        update_radio(st, out);
        return;
    }
    BtAudio_status_t bt;
    BtAudio_getStatus(&bt);
    update_cover();
    update_header(bt, out);
    update_track(bt, out);
    update_source(bt, out);
}

// ============================================================================
// Layout (800 x 480)
// ============================================================================

// Round button with a Montserrat symbol
static lv_obj_t *round_button(lv_obj_t *parent, int32_t cx, int32_t cy, int32_t d, const char *symbol,
                              const lv_font_t *font, lv_event_cb_t cb, void *user)
{
    lv_obj_t *b = ui_button(parent, cx - d / 2, cy - d / 2, d, d, LV_RADIUS_CIRCLE);
    lv_obj_t *l = ui_label(b, font, UI_COLOR_TEXT, symbol);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user);
    return b;
}

static void create(void)
{
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(UI_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(s_scr, false);
    const int32_t big_h = lv_font_get_line_height(&ui_font_Big);
    const int32_t medium_h = lv_font_get_line_height(&ui_font_Medium);

    // Header: state, connected device, signal, time
    s_state = ui_label(s_scr, &ui_font_Big, UI_COLOR_DIM, "");
    lv_obj_set_pos(s_state, 24, 14);
    s_peer = ui_line(s_scr, &ui_font_Big, UI_COLOR_DIM, 160, 14, 440);
    for (int i = 0; i < 4; i++) {
        lv_obj_t *b = lv_obj_create(s_scr);
        lv_obj_remove_style_all(b);
        const int32_t h = 5 + 4 * i;
        lv_obj_set_size(b, 6, h);
        lv_obj_set_pos(b, 620 + 9 * i, 14 + 19 - h);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(b, lv_color_hex(UI_COLOR_TRACK), LV_PART_MAIN);
        lv_obj_set_style_radius(b, 1, LV_PART_MAIN);
        lv_obj_set_clickable(b, false);
        lv_obj_set_hidden(b, true);
        s_signal_bars[i] = b;
    }
    s_time = ui_label(s_scr, &ui_font_Big, UI_COLOR_DIM, "");
    lv_obj_align(s_time, LV_ALIGN_TOP_RIGHT, -24, 14);

    // Track
    // Track: cover on the left (COVER_ART_PX = inner height of the card), texts on the right
    lv_obj_t *track = ui_card(s_scr, 16, 50, 768, 150);
    static constexpr int32_t TX = COVER_ART_PX + 16, TW = 744 - TX;
    s_cover_none = lv_obj_create(track);
    lv_obj_remove_style_all(s_cover_none);
    lv_obj_set_pos(s_cover_none, 0, 0);
    lv_obj_set_size(s_cover_none, COVER_ART_PX, COVER_ART_PX);
    lv_obj_set_style_bg_opa(s_cover_none, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_cover_none, lv_color_hex(UI_COLOR_TRACK), LV_PART_MAIN);
    lv_obj_set_style_radius(s_cover_none, 6, LV_PART_MAIN);
    lv_obj_set_clickable(s_cover_none, false);
    lv_obj_t *note = ui_label(s_cover_none, &lv_font_montserrat_36, UI_COLOR_DIM, LV_SYMBOL_AUDIO);
    lv_obj_center(note);
    s_cover = lv_canvas_create(track);
    lv_obj_set_pos(s_cover, 0, 0);
    lv_obj_set_clickable(s_cover, false);
    lv_obj_set_hidden(s_cover, true);
    s_title = ui_line(track, &ui_font_Big, UI_COLOR_TEXT, TX, 2, TW);
    s_artist = ui_line(track, &ui_font_Big, UI_COLOR_DIM, TX, 2 + big_h + 6, TW);
    s_album = ui_line(track, &ui_font_Medium, UI_COLOR_DIM, TX, 2 + 2 * big_h + 12, TW);
    s_track_bar = lv_bar_create(track);
    lv_obj_set_pos(s_track_bar, TX, 112);
    lv_obj_set_size(s_track_bar, 590 - TX, 8);
    lv_bar_set_range(s_track_bar, 0, 1000);
    lv_obj_set_style_bg_color(s_track_bar, lv_color_hex(UI_COLOR_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_track_bar, lv_color_hex(UI_COLOR_ACCENT), LV_PART_INDICATOR);
    // Clickable for the µSD seek only (track_bar_cb ignores the other sources); larger touch area than the 8 px bar
    lv_obj_set_ext_click_area(s_track_bar, 18);
    lv_obj_set_gesture_bubble(s_track_bar, true);
    lv_obj_add_event_cb(s_track_bar, track_bar_cb, LV_EVENT_CLICKED, NULL);
    s_track_time = ui_label(track, &ui_font_Medium, UI_COLOR_TEXT, "");
    lv_obj_set_width(s_track_time, 140);
    lv_obj_set_pos(s_track_time, 604, 116 - medium_h / 2);
    lv_obj_set_style_text_align(s_track_time, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);

    // Controls: volume on the left, transport in the middle, source on the right
    static constexpr int32_t CY = 256;
    round_button(s_scr, 56, CY, 60, LV_SYMBOL_MINUS, &lv_font_montserrat_24, volume_cb, (void *)(intptr_t)-1);
    s_volume = ui_label(s_scr, &ui_font_Big, UI_COLOR_TEXT, "");
    lv_obj_set_width(s_volume, 90);
    lv_obj_set_pos(s_volume, 91, CY - big_h / 2);
    lv_obj_set_style_text_align(s_volume, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    round_button(s_scr, 216, CY, 60, LV_SYMBOL_PLUS, &lv_font_montserrat_24, volume_cb, (void *)(intptr_t)1);

    s_btn_prev = round_button(s_scr, 310, CY, 68, LV_SYMBOL_PREV, &lv_font_montserrat_26, transport_cb,
                              (void *)(intptr_t)BT_CMD_PREVIOUS);
    s_btn_play = round_button(s_scr, 400, CY, 88, LV_SYMBOL_PLAY, &lv_font_montserrat_36, transport_cb,
                              (void *)(intptr_t)BT_CMD_PLAY_PAUSE);
    lv_obj_set_style_bg_color(s_btn_play, lv_color_hex(0x0277BD), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_btn_play, lv_color_hex(0x0288D1), (lv_style_selector_t)LV_STATE_PRESSED);
    s_play_icon = lv_obj_get_child(s_btn_play, 0);
    s_btn_next = round_button(s_scr, 490, CY, 68, LV_SYMBOL_NEXT, &lv_font_montserrat_26, transport_cb,
                              (void *)(intptr_t)BT_CMD_NEXT);

    s_source = ui_line(s_scr, &ui_font_Big, UI_COLOR_TEXT, 572, CY - big_h - 2, 212);
    s_source2 = ui_line(s_scr, &ui_font_Medium, UI_COLOR_DIM, 572, CY + 4, 140);
    s_quality = ui_quality_create(s_scr);
    lv_obj_set_pos(s_quality, 784 - UI_QUALITY_W, CY + 4 + (medium_h - UI_QUALITY_H) / 2);

    spectrum_init();   // Levels first: spectrum_create paints them
    spectrum_create(s_scr);

    lv_timer_create(timer_cb, SPECTRUM_MS, NULL);
}

void PlayerScreen_show(void)
{
    if (s_scr == NULL) create();
    if (lv_screen_active() != s_scr) lv_screen_load_anim(s_scr, LV_SCREEN_LOAD_ANIM_FADE_ON, 100, 0, false);
}

lv_obj_t *PlayerScreen_get(void) { return s_scr; }
