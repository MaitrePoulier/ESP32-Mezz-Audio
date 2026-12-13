// Cover art: JPEG from the phone (AVRCP cover art, BIP linked thumbnail) -> hardware JPEG decoder -> square RGB565
// image of COVER_ART_PX for the player screen.
// The cover art requests (BtAudio.cpp) follow the ESP-IDF example avrcp_ct_cover_art (public domain: Unlicense OR
// CC0-1.0); the decoding and scaling below are ours.
//
// - The JPEG arrives in parts in the BTC task (ESP_AVRC_CT_COVER_ART_DATA_EVT): copied into one input buffer
//   allocated once in PSRAM (aligned for the decoder's DMA). An image larger than that buffer is dropped.
// - Decoded by the S31 JPEG engine (esp_driver_jpeg) into a temporary RGB565 buffer whose width and height are rounded
//   up to the MCU (8 or 16 pixels), then the centred square is averaged down to COVER_ART_PX (box filter) into one of
//   two output images. Baseline JPEG only (the engine does not do progressive JPEG): the cover is then left out.
// - Hand-over to the screen without a lock held while drawing: the decoder always writes the image the screen does
//   not show (1 - s_shown); the screen takes the published one under a spinlock.

#include "CoverArt.h"
#include "Console.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "driver/jpeg_decode.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "CoverArt";

// Largest JPEG kept: AVRCP thumbnails are about 5..30 KB, covers embedded in FLAC files (µSD) often 100..500 KB
static constexpr size_t IN_MAX = 512 * 1024;
// Largest source side decoded: the temporary RGB565 image is allocated at the real size (1600 x 1600: 5 MB of PSRAM;
// if that fails, no cover)
static constexpr uint32_t SRC_MAX = 1600;
static constexpr int PX = COVER_ART_PX;

extern const uint8_t test_jpg_start[] asm("_binary_cover_test_jpg_start");
extern const uint8_t test_jpg_end[] asm("_binary_cover_test_jpg_end");

static uint8_t *s_in = nullptr;                   // JPEG received (PSRAM, DMA-aligned)
static size_t s_in_size = 0;
static size_t s_in_len = 0;
static bool s_in_overflow = false;

static jpeg_decoder_handle_t s_dec = nullptr;
static uint16_t *s_img[2] = {nullptr, nullptr};   // Output images (PSRAM)

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static int s_shown = 0;                           // Image the screen shows (or last took)
static int s_published = -1;                      // Image ready and not yet taken (-1: none)
static bool s_have = false;                       // Published state: an image (true) or no cover (false)
static uint32_t s_gen = 1;                        // Incremented at each publication

// Statistics (console)
static uint32_t s_decoded = 0, s_failed = 0, s_dropped = 0;
static uint32_t s_last_w = 0, s_last_h = 0, s_last_bytes = 0, s_last_us = 0;

static bool ensure_buffers(void)
{
    if (s_in == nullptr) {
        jpeg_decode_memory_alloc_cfg_t in_cfg = {};
        in_cfg.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER;
        s_in = (uint8_t *)jpeg_alloc_decoder_mem(IN_MAX, &in_cfg, &s_in_size);
        if (s_in == nullptr) return false;
    }
    for (auto &img : s_img) {
        if (img == nullptr) {
            // Aligned like an LVGL draw buffer (LV_DRAW_BUF_ALIGN = 64): shown by a canvas
            img = (uint16_t *)heap_caps_aligned_alloc(64, PX * PX * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (img == nullptr) return false;
        }
    }
    if (s_dec == nullptr) {
        jpeg_decode_engine_cfg_t eng = {};
        eng.timeout_ms = 200;
        if (jpeg_new_decoder_engine(&eng, &s_dec) != ESP_OK) {
            s_dec = nullptr;
            return false;
        }
    }
    return true;
}

void CoverArt_begin(void)
{
    s_in_len = 0;
    s_in_overflow = false;
}

void CoverArt_append(const uint8_t *data, size_t len)
{
    if (s_in == nullptr && !ensure_buffers()) {
        s_in_overflow = true;
        return;
    }
    if (s_in_overflow || len > s_in_size - s_in_len) {
        s_in_overflow = true;
        return;
    }
    memcpy(s_in + s_in_len, data, len);
    s_in_len += len;
}

size_t CoverArt_received(void)
{
    return s_in_len;
}

static void publish(int index, bool have)
{
    taskENTER_CRITICAL(&s_lock);
    s_published = index;
    s_have = have;
    s_gen++;
    taskEXIT_CRITICAL(&s_lock);
}

void CoverArt_clear(void)
{
    publish(-1, false);
}

// Image to write: the one the screen does not show. Nothing published meanwhile, so that the screen cannot take it
// while it is being written.
static int begin_write(void)
{
    taskENTER_CRITICAL(&s_lock);
    const int target = 1 - s_shown;
    if (s_published == target) s_published = -1;
    taskEXIT_CRITICAL(&s_lock);
    return target;
}

// Centred square of the decoded image (stride in pixels) averaged down to PX x PX
static void scale_square(const uint16_t *src, uint32_t stride, uint32_t w, uint32_t h, uint16_t *dst)
{
    const uint32_t side = w < h ? w : h;
    const uint32_t x0 = (w - side) / 2, y0 = (h - side) / 2;
    for (int dy = 0; dy < PX; dy++) {
        uint32_t sy0 = y0 + dy * side / PX, sy1 = y0 + (dy + 1) * side / PX;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int dx = 0; dx < PX; dx++) {
            uint32_t sx0 = x0 + dx * side / PX, sx1 = x0 + (dx + 1) * side / PX;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (uint32_t y = sy0; y < sy1; y++) {
                const uint16_t *p = src + y * stride + sx0;
                for (uint32_t x = sx0; x < sx1; x++, p++) {
                    r += *p >> 11;
                    g += (*p >> 5) & 0x3F;
                    b += *p & 0x1F;
                    n++;
                }
            }
            dst[dy * PX + dx] = (uint16_t)((((r + n / 2) / n) << 11) | (((g + n / 2) / n) << 5) | ((b + n / 2) / n));
        }
    }
}

static bool decode(const uint8_t *jpg, size_t len)
{
    if (!ensure_buffers()) {
        ESP_LOGE(TAG, "Mémoire ou décodeur JPEG indisponible");
        return false;
    }
    const int64_t t0 = esp_timer_get_time();
    jpeg_decode_picture_info_t info = {};
    if (jpeg_decoder_get_info(jpg, len, &info) != ESP_OK || info.width == 0 || info.height == 0 ||
        info.width > SRC_MAX || info.height > SRC_MAX) {
        ESP_LOGW(TAG, "Pochette illisible (%u octets, %" PRIu32 " x %" PRIu32 ")", (unsigned)len, info.width,
                 info.height);
        return false;
    }
    // The engine writes whole MCUs: 16 pixels wide for 4:2:0 and 4:2:2, 8 for 4:4:4 and grey (16 high for 4:2:0)
    const uint32_t mcux = (info.sample_method == JPEG_DOWN_SAMPLING_YUV420 ||
                           info.sample_method == JPEG_DOWN_SAMPLING_YUV422) ? 16 : 8;
    const uint32_t stride = (info.width + mcux - 1) / mcux * mcux;
    const uint32_t rows = (info.height + 15) / 16 * 16;
    jpeg_decode_memory_alloc_cfg_t out_cfg = {};
    out_cfg.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER;
    size_t out_size = 0;
    uint16_t *out = (uint16_t *)jpeg_alloc_decoder_mem(stride * rows * 2, &out_cfg, &out_size);
    if (out == nullptr) {
        ESP_LOGE(TAG, "Pas de mémoire pour décoder %" PRIu32 " x %" PRIu32, info.width, info.height);
        return false;
    }
    jpeg_decode_cfg_t cfg = {};
    cfg.output_format = JPEG_DECODE_OUT_FORMAT_RGB565;
    cfg.rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;   // Little-endian RGB565, as LVGL
    cfg.conv_std = JPEG_YUV_RGB_CONV_STD_BT601;       // JFIF
    uint32_t written = 0;
    const esp_err_t err = jpeg_decoder_process(s_dec, &cfg, jpg, len, (uint8_t *)out, out_size, &written);
    bool ok = err == ESP_OK;
    if (ok) {
        const int target = begin_write();
        scale_square(out, stride, info.width, info.height, s_img[target]);
        publish(target, true);
        s_last_w = info.width;
        s_last_h = info.height;
        s_last_bytes = len;
        s_last_us = (uint32_t)(esp_timer_get_time() - t0);
        ESP_LOGI(TAG, "Pochette %" PRIu32 " x %" PRIu32 " (%u octets) affichée en %" PRIu32 " x %" PRIu32 ", %" PRIu32
                 " ms", info.width, info.height, (unsigned)len, (uint32_t)PX, (uint32_t)PX, s_last_us / 1000);
    } else {
        ESP_LOGW(TAG, "Décodage de la pochette : %s (JPEG progressif ?)", esp_err_to_name(err));
    }
    heap_caps_free(out);
    return ok;
}

bool CoverArt_decode(void)
{
    bool ok = false;
    if (s_in_overflow) {
        s_dropped++;
        ESP_LOGW(TAG, "Pochette trop grande (> %u Ko) : ignorée", (unsigned)(IN_MAX / 1024));
    } else if (s_in_len != 0) {
        ok = decode(s_in, s_in_len);
    }
    if (ok) s_decoded++;
    else s_failed++;
    if (!ok) CoverArt_clear();
    return ok;
}

bool CoverArt_decodeTest(void)
{
    if (!ensure_buffers()) return false;
    // The engine reads its input by DMA: copied into the aligned input buffer (flash data may not be reachable)
    const size_t len = test_jpg_end - test_jpg_start;
    if (len > s_in_size) return false;
    memcpy(s_in, test_jpg_start, len);
    s_in_len = len;
    s_in_overflow = false;
    return CoverArt_decode();
}

bool CoverArt_take(uint32_t *gen, const uint16_t **pixels)
{
    bool changed = false;
    taskENTER_CRITICAL(&s_lock);
    if (*gen != s_gen) {
        *gen = s_gen;
        changed = true;
        if (s_have && s_published >= 0) {
            s_shown = s_published;
            s_published = -1;
            *pixels = s_img[s_shown];
        } else if (s_have) {
            *pixels = s_img[s_shown];   // Already taken (several publications in a row)
        } else {
            *pixels = nullptr;
        }
    }
    taskEXIT_CRITICAL(&s_lock);
    return changed;
}

bool CoverArt_pixel(int x, int y, uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (!s_have || x < 0 || y < 0 || x >= PX || y >= PX) return false;
    const int index = s_published >= 0 ? s_published : s_shown;
    const uint16_t p = s_img[index][y * PX + x];
    *r = (uint8_t)((p >> 11) * 255 / 31);
    *g = (uint8_t)(((p >> 5) & 0x3F) * 255 / 63);
    *b = (uint8_t)((p & 0x1F) * 255 / 31);
    return true;
}

void CoverArt_printStatus(void)
{
    console_section("Pochette");
    console_row("Affichée", "%s", s_have ? "oui" : "non");
    console_row("Décodées", "%" PRIu32 " (échecs %" PRIu32 ", trop grandes %" PRIu32 ")", s_decoded, s_failed,
                s_dropped);
    if (s_last_bytes != 0) {
        console_row("Dernière", "%" PRIu32 " x %" PRIu32 ", %" PRIu32 " octets, %" PRIu32 " us", s_last_w, s_last_h,
                    s_last_bytes, s_last_us);
    }
}
