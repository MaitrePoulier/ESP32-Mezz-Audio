// Video demos: MJPEG .avi from the µSD card -> hardware JPEG decoder -> frame buffer of the panel, in time with the
// FLAC played by SdPlayer.
//
// - The pictures are stored rotated, 480 pixels wide like the panel's frame buffer: the JPEG engine writes its RGB565
//   output straight into a free frame buffer (LcdDriver_video_*). No LVGL rendering, no PPA rotation, no copy.
// - vid_read (core 1) reads the file by 64 KB blocks and puts the JPEGs in SLOTS buffers ahead (PSRAM), so that a slow
//   card access is not seen. video (core 1) decodes the next picture, waits for its time and shows it.
// - Clock: SdPlayer_clock (what is heard), smoothed, turned into picture time by the track's sync.txt (offset, speed:
//   a remix with another tempo moves the pictures faster or slower). A picture more than one period late is dropped
//   undecoded.
// - LVGL only runs the touch and the timer below meanwhile: phases go from the video task to the timer (atomics).

#include "VideoPlayer.h"
#include "AudioOut.h"
#include "Console.h"
#include "LcdDriver.h"
#include "SdCard.h"
#include "SdPlayer.h"
#include "UiWidgets.h"
#include "WebRadio.h"
#include "ui.h"

#include <atomic>
#include <dirent.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "driver/jpeg_decode.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "Video";

static constexpr int SLOTS = 24;                    // Pictures read ahead (1 s at 24 images/s)
static constexpr size_t SLOT_BYTES = 96 * 1024;     // Largest JPEG (Bad Apple 640 x 480: under 60 KB)
static constexpr size_t READ_BYTES = 64 * 1024;     // Whole sectors into an aligned buffer: direct DMA to PSRAM

enum Phase : uint8_t {
    PH_IDLE,        // No demo
    PH_MENU,        // Choice of the sound track
    PH_PREPARE,     // Source change, first pictures
    PH_READY,       // The video task waits for the frame buffers (LVGL timer)
    PH_PLAY,
    PH_DONE,        // Finished: the timer leaves the screen
    PH_ERROR,       // s_error is shown; a touch leaves
};
static std::atomic<uint8_t> s_phase{PH_IDLE};
static std::atomic<bool> s_stop{false};
static char s_dir[SD_PLAYER_PATH_MAX];                      // Folder of the video
static char s_track_dir[SD_PLAYER_PATH_MAX];                // Sub-folder of the sound track
static double s_offset_s = 0, s_speed = 1;                  // Picture time = offset + sound time x speed
static char s_error[128];

struct Slot { uint8_t *data; uint32_t len; uint32_t n; };   // len 0: picture skipped (same as before, or too large)
static Slot s_slots[SLOTS];
static uint8_t *s_pool = nullptr;
static QueueHandle_t s_free = nullptr, s_full = nullptr;    // Slot indexes
static TaskHandle_t s_video_task = nullptr, s_read_task = nullptr;
static std::atomic<bool> s_read_stop{false}, s_reading{false};

// File being read: the header by the video task, then the pictures by vid_read
static int s_fd = -1;
static uint8_t *s_rbuf = nullptr;
static size_t s_rlen = 0, s_rpos = 0;
static uint32_t s_rate = 0, s_scale = 0;                    // Pictures per second = rate / scale
static uint32_t s_skip = 0;                                 // Pictures before the start of the sound: not kept
static uint32_t s_first_len = 0;                            // First picture: its header was read by the video task

// Figures (console)
struct Stats {
    uint32_t shown, dropped, skipped, errors, ahead_min;
    uint64_t dec_us;
    uint32_t dec_max_us;
    int64_t lag_sum_us;
    int32_t lag_min_us, lag_max_us;
    uint32_t w, h, bytes_max;
    int64_t start_us, end_us;
};
static Stats s_stats = {};

// ============================================================================
// AVI file (RIFF: chunks of 4-character name + 32-bit size, rounded up to 2 bytes)
// ============================================================================

static bool rd(void *dst, size_t n)   // dst nullptr: skipped
{
    uint8_t *d = static_cast<uint8_t *>(dst);
    while (n > 0) {
        if (s_rpos == s_rlen) {
            const int r = read(s_fd, s_rbuf, READ_BYTES);
            if (r <= 0) return false;
            s_rlen = r;
            s_rpos = 0;
        }
        const size_t k = n < s_rlen - s_rpos ? n : s_rlen - s_rpos;
        if (d != nullptr) {
            memcpy(d, s_rbuf + s_rpos, k);
            d += k;
        }
        s_rpos += k;
        n -= k;
    }
    return true;
}

// Moves to the next picture ("00dc"): its size, or -1 at the end. Lists are entered, so that the header and the parts
// of a large file ("AVIX") need nothing special.
static int64_t next_picture(void)
{
    struct { char id[4]; uint32_t size; } h;
    while (rd(&h, 8)) {
        if (memcmp(h.id, "RIFF", 4) == 0 || memcmp(h.id, "LIST", 4) == 0) {
            if (!rd(nullptr, 4)) return -1;
        } else if (memcmp(h.id, "00dc", 4) == 0) {
            return h.size;
        } else if (memcmp(h.id, "strh", 4) == 0 && h.size >= 28) {
            uint32_t w[7];   // type, handler, flags, priority, initial frames, scale, rate
            if (!rd(w, sizeof(w)) || !rd(nullptr, h.size - sizeof(w) + (h.size & 1))) return -1;
            if (memcmp(w, "vids", 4) == 0) {
                s_scale = w[5];
                s_rate = w[6];
            }
        } else if (!rd(nullptr, (size_t)h.size + (h.size & 1))) {
            return -1;
        }
    }
    return -1;
}

static void read_task(void *)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        int64_t len = s_first_len;
        for (uint32_t n = 0; len >= 0 && !s_read_stop; n++) {
            if (n < s_skip) {
                if (!rd(nullptr, (size_t)len + (len & 1))) break;
                len = next_picture();
                continue;
            }
            int i;
            while (xQueueReceive(s_free, &i, pdMS_TO_TICKS(50)) != pdTRUE) {
                if (s_read_stop) break;
            }
            if (s_read_stop) break;
            Slot &s = s_slots[i];
            const bool fits = len <= (int64_t)SLOT_BYTES;
            if (!rd(fits ? s.data : nullptr, (size_t)len) || (len & 1 && !rd(nullptr, 1))) break;
            s.len = fits ? (uint32_t)len : 0;
            s.n = n;
            if (len > s_stats.bytes_max) s_stats.bytes_max = (uint32_t)len;
            xQueueSend(s_full, &i, portMAX_DELAY);
            len = next_picture();
        }
        s_reading = false;
    }
}

// ============================================================================
// Playback
// ============================================================================

static bool fail(const char *text)
{
    strlcpy(s_error, text, sizeof(s_error));
    ESP_LOGW(TAG, "%s", text);
    return false;
}

static bool open_video(void)
{
    if (!SdCard_isMounted() && SdCard_mount() != ESP_OK) return fail("Pas de carte µSD lisible");
    char path[SD_PLAYER_PATH_MAX + 260] = "";
    DIR *d = opendir(s_dir);
    if (d != nullptr) {
        while (const dirent *e = readdir(d)) {
            const char *ext = strrchr(e->d_name, '.');
            if (e->d_name[0] != '.' && ext != nullptr && strcasecmp(ext, ".avi") == 0) {
                snprintf(path, sizeof(path), "%s/%s", s_dir, e->d_name);
                break;
            }
        }
        closedir(d);
    }
    if (path[0] == 0) return fail("Pas de vidéo .avi dans le dossier de la démo sur la carte µSD");
    s_fd = open(path, O_RDONLY);
    if (s_fd < 0) return fail("Impossible d'ouvrir la vidéo");
    s_rlen = s_rpos = 0;
    s_rate = s_scale = 0;
    const int64_t len = next_picture();
    if (len <= 0 || s_rate == 0 || s_scale == 0) return fail("Vidéo illisible (AVI MJPEG attendu)");
    s_first_len = (uint32_t)len;
    return true;
}

static bool alloc_buffers(void)
{
    if (s_free == nullptr) s_free = xQueueCreate(SLOTS, sizeof(int));
    if (s_full == nullptr) s_full = xQueueCreate(SLOTS, sizeof(int));
    s_pool = (uint8_t *)heap_caps_aligned_alloc(64, SLOTS * SLOT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_rbuf = (uint8_t *)heap_caps_aligned_alloc(64, READ_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_free == nullptr || s_full == nullptr || s_pool == nullptr || s_rbuf == nullptr) return fail("Mémoire insuffisante");
    xQueueReset(s_free);
    xQueueReset(s_full);
    for (int i = 0; i < SLOTS; i++) {
        s_slots[i] = {s_pool + i * SLOT_BYTES, 0, 0};
        xQueueSend(s_free, &i, 0);
    }
    return true;
}

// Waits while cond() is true. false: stop asked or timeout.
template <typename F> static bool wait_while(F cond, uint32_t timeout_ms)
{
    const int64_t end = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (cond()) {
        if (s_stop || esp_timer_get_time() > end) return false;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return true;
}

static uint8_t sd_state(void)
{
    static SdPlayer_status_t st;   // About 1 KB: not on the stack (video task only)
    SdPlayer_getStatus(&st);
    return st.state;
}
static bool sd_busy(void) { const uint8_t s = sd_state(); return s == SD_PLAYING || s == SD_PAUSED || s == SD_ERROR; }

// Picture time of what is heard, in us (negative: the video starts later than the sound). SdPlayer's samples move by whole I2S writes (about 11 ms), smoothed against esp_timer
static int64_t s_clk_offset = 0;
static bool s_clk_valid = false;
static int64_t clock_us(void)
{
    static int64_t last_at = 0;
    int64_t pos, at;
    if (SdPlayer_clock(&pos, &at) && at != last_at) {
        last_at = at;
        const int64_t offset = pos - at, d = offset - s_clk_offset;
        if (!s_clk_valid || d > 80000 || d < -80000) s_clk_offset = offset;   // Start, or the sound stopped
        else s_clk_offset += d / 32;
        s_clk_valid = true;
    }
    const int64_t heard = s_clk_valid ? esp_timer_get_time() + s_clk_offset : 0;
    return (int64_t)(s_offset_s * 1e6 + (double)heard * s_speed);
}

static void play(jpeg_decoder_handle_t dec)
{
    jpeg_decode_cfg_t cfg = {};
    cfg.output_format = JPEG_DECODE_OUT_FORMAT_RGB565;
    cfg.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;   // Little-endian RGB565, as in CoverArt.cpp
    cfg.conv_std = JPEG_YUV_RGB_CONV_STD_BT601;
    const int64_t period = 1000000LL * s_scale / s_rate;
    const size_t bytes = (size_t)s_stats.w * s_stats.h * 2;
    int64_t next_state_us = 0;
    while (!s_stop) {
        const int64_t now = esp_timer_get_time();
        if (now >= next_state_us) {
            if (sd_state() != SD_PLAYING) break;   // The sound is over (or failed)
            next_state_us = now + 100000;
        }
        int i;
        if (xQueueReceive(s_full, &i, pdMS_TO_TICKS(50)) != pdTRUE) {
            clock_us();
            continue;   // Slow card, or video shorter than the sound: the last picture stays
        }
        const uint32_t ahead = uxQueueMessagesWaiting(s_full);
        if (s_reading && ahead < s_stats.ahead_min) s_stats.ahead_min = ahead;
        const Slot s = s_slots[i];
        const int64_t pts = 1000000LL * s.n * s_scale / s_rate;
        if (s.len == 0) {
            s_stats.skipped++;
        } else if (clock_us() > pts + period && ahead > 0) {
            s_stats.dropped++;
        } else {
            uint8_t *out = LcdDriver_video_buffer(s_stats.h);
            const int64_t t0 = esp_timer_get_time();
            const esp_err_t err = jpeg_decoder_process(dec, &cfg, s.data, s.len, out, bytes, nullptr);
            const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
            if (err != ESP_OK) {
                s_stats.errors++;
            } else {
                s_stats.dec_us += us;
                if (us > s_stats.dec_max_us) s_stats.dec_max_us = us;
                int64_t wait;
                while (!s_stop && (wait = pts - clock_us()) > 500) {
                    vTaskDelay(pdMS_TO_TICKS(wait > 15000 ? 10 : wait / 1200 + 1));
                }
                LcdDriver_video_show();
                const int32_t lag = (int32_t)(clock_us() - pts);
                if (s_stats.shown == 0 || lag < s_stats.lag_min_us) s_stats.lag_min_us = lag;
                if (s_stats.shown == 0 || lag > s_stats.lag_max_us) s_stats.lag_max_us = lag;
                s_stats.lag_sum_us += lag;
                s_stats.shown++;
            }
        }
        xQueueSend(s_free, &i, 0);
    }
}

// Everything between the button and the end. false: s_error says why.
static bool run(void)
{
    if (!alloc_buffers() || !open_video()) return false;
    s_skip = s_offset_s > 0 ? (uint32_t)(s_offset_s * s_rate / s_scale) : 0;
    s_read_stop = false;
    s_reading = true;
    xTaskNotifyGive(s_read_task);
    if (!wait_while([] { return s_reading && uxQueueMessagesWaiting(s_full) < SLOTS / 2; }, 20000)) {
        return s_stop || fail("Lecture de la carte µSD trop lente");
    }
    int first;
    jpeg_decode_picture_info_t info = {};
    if (xQueuePeek(s_full, &first, 0) != pdTRUE ||
        jpeg_decoder_get_info(s_slots[first].data, s_slots[first].len, &info) != ESP_OK ||
        info.width != LCD_VIDEO_W || info.height == 0 || info.height > LCD_VIDEO_H_MAX || info.height % 16 != 0) {
        return fail("Format de la vidéo non prévu : la refaire avec Tools/make_demo.sh");
    }
    s_stats.w = info.width;
    s_stats.h = info.height;

    // Sound: stops the Bluetooth or the radio first (a few seconds)
    SdPlayer_stop();
    if (!wait_while(sd_busy, 3000)) return s_stop || fail("Le lecteur µSD ne répond pas");
    s_clk_valid = false;
    SdPlayer_play(s_track_dir, 0);
    if (!wait_while([] { return !sd_busy(); }, 25000)) return s_stop || fail("Le son ne démarre pas");
    if (sd_state() != SD_PLAYING) return fail("Son illisible (fichier .flac attendu dans le dossier de la version)");

    jpeg_decoder_handle_t dec = nullptr;
    jpeg_decode_engine_cfg_t eng = {};
    eng.timeout_ms = 200;
    if (jpeg_new_decoder_engine(&eng, &dec) != ESP_OK) return fail("Décodeur JPEG indisponible");
    s_phase = PH_READY;
    if (wait_while([] { return s_phase == PH_READY; }, 2000)) {
        s_stats.start_us = esp_timer_get_time();
        play(dec);
        s_stats.end_us = esp_timer_get_time();
    }
    jpeg_del_decoder_engine(dec);
    ESP_LOGI(TAG, "Fin : %" PRIu32 " images affichées, %" PRIu32 " sautées, %" PRIu32 " erreurs", s_stats.shown,
             s_stats.dropped, s_stats.errors);
    return true;
}

static void video_task(void *)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        s_stats = {};
        s_stats.ahead_min = SLOTS;
        // Source to bring back afterwards
        static WebRadio_status_t radio;
        const uint8_t source = WebRadio_source();
        WebRadio_getStatus(&radio);
        const bool radio_played = radio.state == RADIO_PLAYING || radio.state == RADIO_BUFFERING ||
                                  radio.state == RADIO_CONNECTING || radio.state == RADIO_RETRY;

        const bool ok = run();

        s_read_stop = true;
        while (s_reading) vTaskDelay(pdMS_TO_TICKS(5));
        if (s_fd >= 0) close(s_fd);
        s_fd = -1;
        heap_caps_free(s_pool);
        heap_caps_free(s_rbuf);
        s_pool = s_rbuf = nullptr;
        if (SdPlayer_isActive()) {
            SdPlayer_stop();
            if (source == AUDIO_SOURCE_BLUETOOTH) {
                WebRadio_toBluetooth();
            } else if (source == AUDIO_SOURCE_RADIO) {
                WebRadio_play(radio.station);
                if (!radio_played) WebRadio_stop();
            }
        }
        s_phase = ok ? PH_DONE : PH_ERROR;
    }
}

// ============================================================================
// Screen (LVGL task)
// ============================================================================

static lv_obj_t *s_scr = nullptr, *s_label = nullptr;
static void show_menu(void);
static lv_timer_t *s_timer = nullptr;
static bool s_lcd_taken = false;

static void leave(void)
{
    lv_timer_delete(s_timer);
    s_timer = nullptr;
    s_scr = s_label = nullptr;
    show_menu();   // Demo screen deleted
}

static void timer_cb(lv_timer_t *)
{
    const uint8_t phase = s_phase;
    if (phase == PH_READY) {
        lv_obj_set_hidden(s_label, true);
        lv_refr_now(lv_display_get_default());   // Nothing left to draw before LVGL loses the frame buffers
        LcdDriver_video_begin();
        s_lcd_taken = true;
        uint8_t expected = PH_READY;
        s_phase.compare_exchange_strong(expected, PH_PLAY);
        return;
    }
    if (phase != PH_DONE && phase != PH_ERROR) return;
    if (s_lcd_taken) {
        LcdDriver_video_end();
        s_lcd_taken = false;
    }
    if (phase == PH_DONE || s_stop) {
        leave();
    } else if (lv_obj_is_hidden(s_label) || strcmp(lv_label_get_text(s_label), s_error) != 0) {
        lv_label_set_text(s_label, s_error);
        lv_obj_set_hidden(s_label, false);
    }
}

static void start(void)
{
    if (s_video_task == nullptr) {
        // Kept for the whole run. Stacks in PSRAM: no flash write from these tasks.
        const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        if (s_read_task == nullptr) {
            xTaskCreatePinnedToCoreWithCaps(read_task, "vid_read", 6144, NULL, 4, &s_read_task, 1, caps);
        }
        if (s_read_task != nullptr) {
            xTaskCreatePinnedToCoreWithCaps(video_task, "video", 8192, NULL, 6, &s_video_task, 1, caps);
        }
        if (s_video_task == nullptr) {
            ESP_LOGE(TAG, "Pas de mémoire pour les tâches");
            return;
        }
    }
    s_stop = false;
    s_error[0] = 0;
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(s_scr, false);
    lv_obj_add_event_cb(s_scr, [](lv_event_t *) { s_stop = true; }, LV_EVENT_CLICKED, NULL);
    s_label = lv_label_create(s_scr);
    lv_obj_set_style_text_font(s_label, &ui_font_Medium, 0);
    lv_obj_set_style_text_color(s_label, lv_color_hex(0x94AEB4), 0);
    lv_label_set_text(s_label, "Préparation...");
    lv_obj_center(s_label);
    lv_screen_load_anim(s_scr, LV_SCREEN_LOAD_ANIM_NONE, 0, 0, true);   // Menu deleted
    s_phase = PH_PREPARE;
    s_timer = lv_timer_create(timer_cb, 20, NULL);
    xTaskNotifyGive(s_video_task);
}

// Menu: the sub-folders holding the sound tracks, 2 columns scrolled with the finger (ui_list, as the stations)
struct Track { char name[128]; char title[96]; char info[96]; double offset, speed; };
static constexpr int MAX_TRACKS = 60;
static Track *s_tracks = nullptr;   // PSRAM, allocated once
static int s_track_count = 0;

static void read_sync(Track &t)
{
    t.offset = 0;
    t.speed = 1;
    strlcpy(t.title, t.name, sizeof(t.title));
    strlcpy(t.info, "sans fichier de synchro", sizeof(t.info));
    char path[SD_PLAYER_PATH_MAX + 140], line[128];
    snprintf(path, sizeof(path), "%s/%s/sync.txt", s_dir, t.name);
    FILE *f = fopen(path, "r");
    if (f == nullptr) return;
    t.info[0] = 0;
    double o, v;
    if (fgets(line, sizeof(line), f) && sscanf(line, "%lf %lf", &o, &v) == 2 && v > 0.5 && v < 2.0) {
        t.offset = o;
        t.speed = v;
    }
    if (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0]) ui_latin1_only(t.title, sizeof(t.title), line);
    }
    if (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        ui_latin1_only(t.info, sizeof(t.info), line);
    }
    fclose(f);
}

static void load_tracks(void)
{
    s_track_count = 0;
    if (s_tracks == nullptr) {
        s_tracks = (Track *)heap_caps_calloc(MAX_TRACKS, sizeof(Track), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_tracks == nullptr) return;
    }
    if (!SdCard_isMounted()) SdCard_mount();
    SdPlayer_entry_t *e = nullptr;
    const int n = SdPlayer_list(s_dir, &e);
    for (int i = 0; i < n && s_track_count < MAX_TRACKS; i++) {
        if (!e[i].dir) continue;
        Track &t = s_tracks[s_track_count++];
        strlcpy(t.name, e[i].name, sizeof(t.name));
        read_sync(t);
    }
    SdPlayer_freeList(e);
}

static void track_cb(lv_event_t *e)
{
    const Track &t = s_tracks[(int)(intptr_t)lv_event_get_user_data(e)];
    if ((size_t)snprintf(s_track_dir, sizeof(s_track_dir), "%s/%s", s_dir, t.name) >= sizeof(s_track_dir)) return;
    s_offset_s = t.offset;
    s_speed = t.speed;
    ESP_LOGI(TAG, "Version : %s, image = %.3f s + son x %.5f", t.name, t.offset, t.speed);
    start();
}

static void menu_back_cb(lv_event_t *)
{
    s_phase = PH_IDLE;
    lv_screen_load_anim(ui_Setting, LV_SCREEN_LOAD_ANIM_NONE, 0, 0, true);
}

// A sideways swipe does nothing here (Retour leaves the menu), but must not start the version under the finger
static void menu_gesture_cb(lv_event_t *) { lv_indev_wait_release(lv_indev_active()); }

static void show_menu(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr, lv_color_hex(UI_COLOR_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(scr, false);
    lv_obj_add_event_cb(scr, menu_gesture_cb, LV_EVENT_GESTURE, NULL);
    ui_line(scr, &ui_font_Big, UI_COLOR_TEXT, 16, 16, 460);
    lv_label_set_text(lv_obj_get_child(scr, 0), "Bad Apple : quelle version ?");
    lv_obj_t *b = ui_button(scr, 664, 10, 120, 48, 10);
    lv_obj_center(ui_label(b, &ui_font_Medium, UI_COLOR_TEXT, "Retour"));
    lv_obj_add_event_cb(b, menu_back_cb, LV_EVENT_CLICKED, NULL);
    static constexpr int32_t TOP = 74, W = (UI_LIST_W - 8) / 2, H = 62, PITCH = H + 6;
    const int32_t big_h = lv_font_get_line_height(&ui_font_Big);
    lv_obj_t *list = ui_list(scr, 16, TOP, 480 - TOP);
    int last = -1;   // Version played last: outlined and in view when the demo comes back here
    for (int i = 0; i < s_track_count; i++) {
        b = ui_button(list, (i % 2) * (W + 8), i / 2 * PITCH, W, H, 8);
        lv_obj_set_style_pad_all(b, 0, LV_PART_MAIN);
        lv_label_set_text(ui_line(b, &ui_font_Big, UI_COLOR_TEXT, 12, 8, W - 24), s_tracks[i].title);
        lv_label_set_text(ui_line(b, &ui_font_Medium, UI_COLOR_DIM, 12, 8 + big_h + 2, W - 24), s_tracks[i].info);
        lv_obj_add_event_cb(b, track_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        const char *slash = strrchr(s_track_dir, '/');
        if (slash != nullptr && strcmp(slash + 1, s_tracks[i].name) == 0) last = i;
        ui_list_mark(b, last == i);
    }
    if (last >= 0) ui_list_show(list, last / 2 * PITCH, H);
    if (s_track_count == 0) {
        lv_obj_center(ui_label(scr, &ui_font_Medium, UI_COLOR_WARN,
                               SdCard_isMounted() ? "Aucune version dans le dossier de la démo" : "Pas de carte µSD lisible"));
    }
    s_phase = PH_MENU;
    // The System screen is kept; the previous menu or demo screen is deleted
    lv_screen_load_anim(scr, LV_SCREEN_LOAD_ANIM_NONE, 0, 0, lv_screen_active() != ui_Setting);
}

void VideoPlayer_menu(const char *dir)
{
    if (s_phase != PH_IDLE) return;
    strlcpy(s_dir, dir, sizeof(s_dir));
    load_tracks();
    show_menu();
}

void VideoPlayer_stop(void) { s_stop = true; }
bool VideoPlayer_inMenu(void) { return s_phase == PH_MENU; }
bool VideoPlayer_isActive(void) { return s_phase != PH_IDLE && s_phase != PH_MENU; }

void VideoPlayer_printStatus(void)
{
    static const char *const names[] = {"arrêtée", "menu", "préparation", "prête", "lecture", "fin", "erreur"};
    const Stats s = s_stats;
    console_section("Démo vidéo");
    console_row("État", "%s%s%s", names[s_phase], s_error[0] ? ", dernière erreur : " : "", s_error);
    if (s.w == 0 || s_rate == 0) return;
    const int64_t end = s.end_us != 0 ? s.end_us : esp_timer_get_time();
    const double sec = s.start_us != 0 ? (end - s.start_us) / 1e6 : 0;
    const uint32_t n = s.shown ? s.shown : 1;
    console_row("Vidéo", "%" PRIu32 " x %" PRIu32 " (tournée), %.2f images/s, image max %" PRIu32 " octets", s.w, s.h,
                (double)s_rate / s_scale, s.bytes_max);
    console_row("Affichées", "%" PRIu32 " en %.1f s = %.2f images/s", s.shown, sec, sec > 0 ? s.shown / sec : 0.0);
    console_row("Sautées", "%" PRIu32 " en retard, %" PRIu32 " vides, %" PRIu32 " erreurs", s.dropped, s.skipped, s.errors);
    console_row("Décodage", "%.1f ms en moyenne, %.1f ms max", s.dec_us / 1000.0 / n, s.dec_max_us / 1000.0);
    console_row("Retard image/son", "%.1f ms en moyenne (%.1f à %.1f)", s.lag_sum_us / 1000.0 / n, s.lag_min_us / 1000.0,
                s.lag_max_us / 1000.0);
    console_row("Avance min", "%" PRIu32 " images sur %d", s.ahead_min, SLOTS);
}
