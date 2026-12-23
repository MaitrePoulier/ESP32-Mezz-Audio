// Web radio over WiFi, and the choice of the audio source (Bluetooth, radio or µSD player, exclusive: see WebRadio.h).
//
// Tasks:
// - radio_mgr (core 1, internal stack: BtAudio_init may write the PHY calibration to flash): mode changes, requests
//   from the screens and the console, last station in NVS, volume saved (AudioOut_saveVolume). The WiFi driver is started from here, so that its
//   interrupt stays on core 1 with the display; BtAudio_init / _deinit run in a short task on core 0.
// - radio_net (core 0, stack in PSRAM): HTTP(S) stream -> ICY metadata removed -> framing (ADTS for AAC, Ogg pages
//   for FLAC, MP3 frames) -> decoder -> 32-bit stereo PCM (bit-exact) -> AudioOut. It waits for room in the AudioOut
//   buffer instead of dropping PCM: TCP then slows the server down. Decoders: esp_audio_codec's AAC and FLAC frame
//   decoders called directly, our minimp3 for MP3, esp_audio_simple_dec for Ogg Vorbis / Opus and native FLAC.
//
// Ogg FLAC (Radio Paradise, https://xiph.org/flac/ogg_mapping.html): the first packet carries 0x7F "FLAC", version,
// header count, "fLaC" and STREAMINFO, then one metadata block per packet, then one FLAC frame per packet. The demux
// below gives the FLAC frame decoder "fLaC" + STREAMINFO (marked last), then each frame. Each song of Radio Paradise
// is a new chained Ogg stream: its Vorbis comments give the title; the decoder is reopened only when the format
// changes.

#include "WebRadio.h"
#include "AudioOut.h"
#include "BtAudio.h"
#include "MyWifi.h"
#include "SdPlayer.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <atomic>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

#include "esp_audio_dec.h"
#include "decoder/impl/esp_aac_dec.h"
#include "decoder/impl/esp_flac_dec.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_aac_dec.h"
#include "esp_mp3_dec.h"
#include "esp_flac_dec.h"
#include "esp_opus_dec.h"
#include "esp_vorbis_dec.h"
#include "mezz_minimp3.h"   // minimp3 (public domain, CC0, github.com/lieff/minimp3) under our own symbol names

static const char *TAG = "Radio";

// ============================================================================
// Stations (checked from the PC with ffprobe, 2026-12-13). Plain HTTP: public streams. HTTPS works (console URLs):
// with mbedTLS allocating in PSRAM (CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC) the 1.4 Mb/s FLAC stream costs radio_net 14 %
// of core 0 over HTTPS, 11.6 % over HTTP. With mbedTLS in internal SRAM it was 31 %: not the TLS itself (2-3 %) but
// the FLAC decoder, whose 16 KB buffer then fell into PSRAM (decoding 3 x slower).
// ============================================================================

static const WebRadio_station_t STATIONS[] = {
    {"Radio Paradise", "Éclectique, Californie", "FLAC", 900, "http://stream.radioparadise.com/flac"},
    {"Radio Paradise Mellow", "Calme, Californie", "FLAC", 900, "http://stream.radioparadise.com/mellow-flac"},
    {"Radio Paradise AAC", "Éclectique, Californie", "AAC 320", 320, "http://stream.radioparadise.com/aac-320"},
    {"FIP", "Éclectique, France", "AAC 192", 192, "http://icecast.radiofrance.fr/fip-hifi.aac"},
    {"FIP Jazz", "Jazz, France", "AAC 192", 192, "http://icecast.radiofrance.fr/fipjazz-hifi.aac"},
    {"FIP Groove", "Funk, soul, France", "AAC 192", 192, "http://icecast.radiofrance.fr/fipgroove-hifi.aac"},
    {"FIP Electro", "Électro, France", "AAC 192", 192, "http://icecast.radiofrance.fr/fipelectro-hifi.aac"},
    {"France Musique", "Classique, France", "AAC 192", 192, "http://icecast.radiofrance.fr/francemusique-hifi.aac"},
    {"KEXP", "Indé, Seattle", "AAC 160", 160, "http://kexp.streamguys1.com/kexp160.aac"},
    {"SomaFM Groove Salad", "Ambient, downtempo", "MP3 256", 256, "http://ice2.somafm.com/groovesalad-256-mp3"},
    {"SomaFM Drone Zone", "Ambient", "MP3 256", 256, "http://ice1.somafm.com/dronezone-256-mp3"},
    {"Radio Swiss Classic", "Classique, Suisse", "MP3 128", 128, "http://stream.srg-ssr.ch/m/rsc_de/mp3_128"},
    {"Radio Swiss Jazz", "Jazz, Suisse", "HE-AAC 96", 96, "http://stream.srg-ssr.ch/m/rsj/aacp_96"},
    // Added 2026-12-13 (user: metal, techno / trance, Quebec), found on radio-browser.info, headers checked with
    // curl from the PC; appended so that the station index saved in NVS keeps its meaning
    {"SomaFM Metal Detector", "Métal", "MP3 128", 128, "http://ice2.somafm.com/metal-128-mp3"},
    {"Radio Bob Metal", "Métal, Allemagne", "MP3 192", 192, "http://streams.radiobob.de/bob-metal/mp3-192/streams.radiobob.de/"},
    {"Radio Bob Power Metal", "Power metal, Allemagne", "MP3 192", 192, "http://streams.radiobob.de/powermetal/mp3-192/streams.radiobob.de/"},
    {"TranceBase.FM", "Trance, techno", "AAC 256", 256, "http://listen.trancebase.fm/tunein-aac-hd-pls"},
    {"1.FM Amsterdam Trance", "Trance", "MP3 256", 256, "http://strm112.1.fm/atr_mobile_mp3"},
    {"Sunshine Live Techno", "Techno, Allemagne", "MP3 192", 192, "http://stream.sunshine-live.de/techno/mp3-192/stream.sunshine-live.de/"},
    {"SomaFM The Trip", "Progressive, psytrance", "MP3 128", 128, "http://ice2.somafm.com/thetrip-128-mp3"},
    {"ICI Musique", "Musique, Montréal", "MP3 128", 128, "http://playerservices.streamtheworld.com/api/livestream-redirect/CBFXFM_SRC.mp3"},
    {"ICI Première 95,1", "Parlé, Montréal", "MP3 128", 128, "http://playerservices.streamtheworld.com/api/livestream-redirect/CBFFM_SRC.mp3"},
    {"CKOI 96,9", "Pop, Montréal", "MP3 96", 96, "http://playerservices.streamtheworld.com/api/livestream-redirect/CKOIFM.mp3"},
    // Chiptune (user, 2026-12-13: NES and C64), same checks
    {"SLAY Radio", "C64 remix", "MP3 128", 128, "http://relay3.slayradio.org:8000/"},
    {"The SID Station", "C64 SID", "MP3 256", 256, "http://c64radio.com/listen/the_sid_station/radio.mp3"},
    {"Kaaosradio Chiptune", "Chiptune, Finlande", "MP3 256", 256, "http://stream.kaaosradio.fi:8000/chip"},
    {"Rainwave Chiptunes", "Jeux NES, Game Boy...", "MP3 VBR", 100, "http://allrelays.rainwave.cc/chiptune.mp3"},
    {"Gamesboro", "Musique de jeux vidéo", "MP3 128", 128, "http://radio.gamesboro.org/listen/gamesboro_radio/radio.mp3"},
    // Deep minimal (user, 2026-12-23), found on radio-browser.info, format and titles checked with ffprobe and curl.
    // The first three only answer over HTTPS (redirect)
    {"ROminimal", "Deep minimal, microhouse", "AAC 320", 320, "https://r4.rominimal.club/listen/rominimal.club/radio2.m4a"},
    {"SHAMANU", "Rominimal, deep techno", "MP3 320", 320, "https://shamanu.live/stream"},
    {"The Void", "Rominimal, dub techno", "AAC 128", 128, "https://thevoidrad.io/stream320"},
    {"MixCult", "Deep house, minimal, dub", "MP3 320", 320, "http://radio.mixcult.net:8000/MixCult_256kbps"},
    {"Minimal Mix Radio", "Mix minimal, techno", "MP3 320", 320, "http://orion.shoutca.st:8750/"},
    {"Caprice Minimal Techno", "Minimal techno", "AAC 320", 320, "http://79.120.39.202:8000/mintechno"},
};
static constexpr int STATION_COUNT = sizeof(STATIONS) / sizeof(STATIONS[0]);

int WebRadio_stationCount(void) { return STATION_COUNT; }
const WebRadio_station_t *WebRadio_station(int index)
{
    return (index >= 0 && index < STATION_COUNT) ? &STATIONS[index] : nullptr;
}

// ============================================================================
// State
// ============================================================================

static constexpr size_t URL_MAX = 256;
static constexpr uint32_t PREBUFFER_MS = 3000;       // AudioOut radio profile (RADIO_PREBUFFER_MS)
static constexpr int NET_CHUNK = 8192;               // HTTP read size
static constexpr int64_t STALL_US = 15 * 1000000LL;  // No data for that long: reconnect
static uint64_t s_read_cpu_us = 0;                  // CPU time spent in esp_http_client_read since s_read_cpu_t0
static int64_t s_read_cpu_t0 = 0;
static constexpr uint32_t RETRY_MAX_S = 30;
static const char *NVS_NS = "radio";

enum ReqType : uint8_t { REQ_PLAY, REQ_PLAY_URL, REQ_STOP, REQ_STEP, REQ_TOGGLE, REQ_BLUETOOTH, REQ_SD };
struct Req {
    ReqType type;
    int arg;
    char url[URL_MAX];   // REQ_PLAY_URL
};

static QueueHandle_t s_req_q = nullptr;
static TaskHandle_t s_net_task = nullptr;
static SemaphoreHandle_t s_lock = nullptr;           // s_st and s_url
static WebRadio_status_t s_st = {};
static char s_url[URL_MAX] = "";                     // Stream wanted by radio_mgr
static std::atomic<uint32_t> s_gen{0};               // Changed at each new request: the stream in progress ends
static std::atomic<bool> s_want_play{false};
static std::atomic<bool> s_net_busy{false};          // radio_net is streaming (AudioOut fed)
static int s_last_station = 0;                       // NVS
static std::atomic<uint8_t> s_source{AUDIO_SOURCE_BLUETOOTH};
static SemaphoreHandle_t s_sd_ready = nullptr;       // Given when the µSD mode is entered (REQ_SD)
static int64_t s_play_start_us = 0;

#define LOCKED(code) do { xSemaphoreTake(s_lock, portMAX_DELAY); code; xSemaphoreGive(s_lock); } while (0)

static void set_state(WebRadio_state_t state) { LOCKED(s_st.state = state); }
static void set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_error(const char *fmt, ...)
{
    char text[sizeof(s_st.error)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    ESP_LOGW(TAG, "%s", text);
    LOCKED(strlcpy(s_st.error, text, sizeof(s_st.error)));
}

static bool cancelled(uint32_t gen) { return gen != s_gen.load() || !s_want_play.load(); }

// Text from the stream -> UTF-8. ICY titles are often Latin-1 (Shoutcast), sometimes UTF-8: valid UTF-8 is kept,
// anything else is read as Latin-1.
static bool utf8_valid(const char *s)
{
    const uint8_t *p = reinterpret_cast<const uint8_t *>(s);
    while (*p) {
        int n = *p < 0x80 ? 0 : (*p & 0xE0) == 0xC0 ? 1 : (*p & 0xF0) == 0xE0 ? 2 : (*p & 0xF8) == 0xF0 ? 3 : -1;
        if (n < 0) return false;
        p++;
        for (; n > 0; n--, p++) {
            if ((*p & 0xC0) != 0x80) return false;
        }
    }
    return true;
}

static void to_utf8(char *dst, size_t size, const char *src, size_t len)
{
    char tmp[256];
    if (len >= sizeof(tmp)) len = sizeof(tmp) - 1;
    memcpy(tmp, src, len);
    tmp[len] = 0;
    if (utf8_valid(tmp)) {
        strlcpy(dst, tmp, size);
        return;
    }
    size_t o = 0;
    for (size_t i = 0; i < len && o + 3 < size; i++) {
        const uint8_t c = (uint8_t)tmp[i];
        if (c < 0x80) {
            dst[o++] = (char)c;
        } else {
            dst[o++] = (char)(0xC0 | (c >> 6));
            dst[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    dst[o] = 0;
}

// Rating on the BtAudio scale. FLAC is lossless; the others from their bit rate (nominal if the server gives it).
static uint8_t rate_quality(const char *codec, uint32_t kbps)
{
    if (strcmp(codec, "FLAC") == 0) return BT_QUALITY_VERY_HIGH;
    if (kbps == 0) return BT_QUALITY_UNKNOWN;
    if (strcmp(codec, "HE-AAC") == 0) return kbps >= 96 ? BT_QUALITY_MEDIUM : BT_QUALITY_LOW;
    if (strcmp(codec, "Opus") == 0) {
        return kbps >= 160 ? BT_QUALITY_VERY_HIGH : kbps >= 128 ? BT_QUALITY_HIGH
             : kbps >= 64 ? BT_QUALITY_MEDIUM : BT_QUALITY_LOW;
    }
    if (strcmp(codec, "MP3") == 0) {
        return kbps >= 320 ? BT_QUALITY_VERY_HIGH : kbps >= 192 ? BT_QUALITY_HIGH
             : kbps >= 128 ? BT_QUALITY_MEDIUM : BT_QUALITY_LOW;
    }
    // AAC LC, Vorbis
    return kbps >= 256 ? BT_QUALITY_VERY_HIGH : kbps >= 192 ? BT_QUALITY_HIGH
         : kbps >= 128 ? BT_QUALITY_MEDIUM : BT_QUALITY_LOW;
}

// MP3: our own minimp3 rather than esp_audio_codec's decoder (itself a modified minimp3, its state and scratch in one
// 22 KB block, likely in PSRAM): it needed about 160 % of real time on core 0 at 256 kb/s; ours, with the 16 KB
// scratch on the radio_net stack and the state in internal SRAM, about 4 % (2026-12-13). Frames are found in a small
// input buffer of our own.
struct Mp3 {
    mp3dec_t dec;
    uint8_t *in;             // Encoded bytes waiting (PSRAM)
    size_t fill;
    float *pcm;              // One frame (PSRAM), converted to 32 bits in place
};
static constexpr size_t MP3_IN = 16384;

// AAC (ADTS) and FLAC (Ogg packets) go to esp_audio_codec's frame decoders directly, framed here: its "simple
// decoder" parsers doubled the cost (AAC 192 kb/s: 20 % of core 0 through the parser; the same AAC decoder takes about
// 8 % on the Bluetooth path, which gives it whole frames). Same decoders, so the same output, bit for bit.
struct Adts {
    uint8_t *in;             // Encoded bytes waiting (PSRAM)
    size_t fill;
};
static constexpr size_t ADTS_IN = 16384;

// ============================================================================
// Decoder -> AudioOut
// ============================================================================

struct Stream {
    uint32_t gen;
    esp_audio_simple_dec_handle_t dec;      // Vorbis / Opus in Ogg, native FLAC
    esp_audio_simple_dec_type_t dec_type;
    void *fdec;                             // Frame decoder: AAC (ADTS frames), FLAC (Ogg packets)
    esp_audio_dec_ops_t fops;               // Its functions, called directly (the common layer wants the info first)
    esp_audio_dec_info_t finfo;             // Format when the decoder does not give it (FLAC: from STREAMINFO)
    uint8_t *out;            // Decoder output (PSRAM, grows on demand)
    uint32_t out_size;
    int32_t *pcm;            // 32-bit stereo for AudioOut (PSRAM)
    uint32_t pcm_size;       // Bytes
    uint32_t rate;           // Rate set on AudioOut (0: none yet)
    bool started;            // Prebuffer reached once (this connection)
    bool resume;             // Reconnection while AudioOut still plays: no prebuffer wait
    // Measures over ~2 s of decoded audio
    uint64_t enc_bytes;
    uint64_t dec_samples;    // Per channel
    int64_t dec_us;
    uint32_t errors_in_row;
};

static bool grow(uint8_t **buf, uint32_t *size, uint32_t need)
{
    if (need <= *size) return true;
    need = (need + 4095) & ~4095u;
    uint8_t *p = (uint8_t *)heap_caps_realloc(*buf, need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr) return false;
    *buf = p;
    *size = need;
    return true;
}

static void dec_close(Stream &s)
{
    if (s.dec != nullptr) esp_audio_simple_dec_close(s.dec);
    s.dec = nullptr;
    if (s.fdec != nullptr) s.fops.close(s.fdec);
    s.fdec = nullptr;
}

static bool fdec_open(Stream &s, esp_audio_type_t type, const char *codec, bool aac_plus = false)
{
    dec_close(s);
    esp_aac_dec_cfg_t aac = ESP_AAC_DEC_CONFIG_DEFAULT();
    aac.aac_plus_enable = aac_plus;
    esp_audio_err_t err;
    if (type == ESP_AUDIO_TYPE_AAC) {
        s.fops = ESP_AAC_DEC_DEFAULT_OPS();
        err = s.fops.open(&aac, sizeof(aac), &s.fdec);
    } else {
        s.fops = ESP_FLAC_DEC_DEFAULT_OPS();
        err = s.fops.open(nullptr, 0, &s.fdec);
    }
    if (err != ESP_AUDIO_ERR_OK) {
        set_error("Décodeur %s : erreur %d", codec, (int)err);
        s.fdec = nullptr;
        return false;
    }
    LOCKED(strlcpy(s_st.codec, codec, sizeof(s_st.codec)));
    return true;
}

static bool dec_open(Stream &s, esp_audio_simple_dec_type_t type, const char *codec)
{
    dec_close(s);
    esp_aac_dec_cfg_t aac = ESP_AAC_DEC_CONFIG_DEFAULT();
    aac.aac_plus_enable = true;   // HE-AAC (SBR, PS) when the stream has it; plain AAC LC is decoded as before
    esp_audio_simple_dec_cfg_t cfg = {};
    cfg.dec_type = type;
    if (type == ESP_AUDIO_SIMPLE_DEC_TYPE_AAC) {
        cfg.dec_cfg = &aac;
        cfg.cfg_size = sizeof(aac);
    }
    const esp_audio_err_t err = esp_audio_simple_dec_open(&cfg, &s.dec);
    if (err != ESP_AUDIO_ERR_OK) {
        set_error("Décodeur %s : erreur %d", codec, (int)err);
        s.dec = nullptr;
        return false;
    }
    s.dec_type = type;
    LOCKED(strlcpy(s_st.codec, codec, sizeof(s_st.codec)));
    return true;
}

// Waits for room in AudioOut, then writes (32-bit stereo frames). false: cancelled.
static bool pcm_write(Stream &s, const int32_t *pcm, size_t frames)
{
    while (frames > 0) {
        if (cancelled(s.gen)) return false;
        const size_t room = AudioOut_freeFrames();
        if (room < 512 && room < frames) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        const size_t n = AudioOut_write32(pcm, frames < room ? frames : room);
        pcm += n * 2;
        frames -= n;
        if (n == 0) vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

// Decoded PCM (any of 16 / 24 / 32 bits, mono or stereo) -> 32-bit stereo, left-justified (bit-exact) -> AudioOut
static bool pcm_out(Stream &s, const uint8_t *data, uint32_t bytes, const esp_audio_simple_dec_info_t &info)
{
    if (info.sample_rate == 0) return true;
    const uint32_t ch = info.channel ? info.channel : 1;
    const uint32_t bps = info.bits_per_sample ? info.bits_per_sample : 16;
    const uint32_t frame_bytes = ch * (bps / 8);
    const uint32_t frames = bytes / frame_bytes;
    if (frames == 0) return true;

    if (info.sample_rate != s.rate) {
        // MP3 has no bit depth of its own: shown as the usual 16 bits (sent in 32, float decoder output)
        const uint8_t bits = strcmp(s_st.codec, "MP3") == 0 ? 16 : info.bits_per_sample;
        ESP_LOGI(TAG, "Flux : %s %" PRIu32 " Hz, %u bits, %u canal(aux)", s_st.codec, info.sample_rate, bits,
                 info.channel);
        s.rate = info.sample_rate;
        AudioOut_setSampleRate(s.rate);   // Also flushes: the prebuffer starts again
        LOCKED(s_st.rate_hz = info.sample_rate; s_st.bits = bits; s_st.channels = info.channel);
    }

    uint8_t *pcm_bytes = reinterpret_cast<uint8_t *>(s.pcm);
    if (!grow(&pcm_bytes, &s.pcm_size, frames * 8)) return false;
    s.pcm = reinterpret_cast<int32_t *>(pcm_bytes);
    int32_t *o = s.pcm;
    for (uint32_t f = 0; f < frames; f++) {
        for (uint32_t c = 0; c < 2; c++) {
            const uint8_t *in = data + f * frame_bytes + (c < ch ? c : 0) * (bps / 8);
            *o++ = bps == 16 ? (int32_t)((uint32_t)in[0] << 16 | (uint32_t)in[1] << 24)
                 : bps == 24 ? (int32_t)((uint32_t)in[0] << 8 | (uint32_t)in[1] << 16 | (uint32_t)in[2] << 24)
                             : (int32_t)((uint32_t)in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 |
                                         (uint32_t)in[3] << 24);
        }
    }
    s.dec_samples += frames;
    return pcm_write(s, s.pcm, frames);
}

static void measure(Stream &s, size_t encoded)
{
    s.enc_bytes += encoded;
    if (s.rate == 0 || s.dec_samples < 2ull * s.rate) return;
    const uint32_t kbps = (uint32_t)(s.enc_bytes * 8 * s.rate / s.dec_samples / 1000);
    const int64_t audio_us = (int64_t)(s.dec_samples * 1000000ull / s.rate);
    const uint8_t load = (uint8_t)(audio_us > 0 ? s.dec_us * 100 / audio_us : 0);
    LOCKED(s_st.kbps = kbps; s_st.dec_load_pct = load;
           s_st.quality = rate_quality(s_st.codec, s_st.icy_kbps ? s_st.icy_kbps : kbps));
    s.enc_bytes = 0;
    s.dec_samples = 0;
    s.dec_us = 0;
}

// Encoded bytes (any size) to the decoder. eos: flush what the parser holds. false: cancelled or fatal error.
static bool dec_feed(Stream &s, const uint8_t *data, size_t len, bool eos)
{
    if (s.dec == nullptr) return true;
    esp_audio_simple_dec_raw_t raw = {};
    raw.buffer = const_cast<uint8_t *>(data);
    raw.len = len;
    raw.eos = eos;
    do {
        esp_audio_simple_dec_out_t frame = {};
        frame.buffer = s.out;
        frame.len = s.out_size;
        const int64_t t0 = esp_timer_get_time();
        esp_audio_err_t err = esp_audio_simple_dec_process(s.dec, &raw, &frame);
        s.dec_us += esp_timer_get_time() - t0;
        if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            if (!grow(&s.out, &s.out_size, frame.needed_size)) {
                set_error("Décodeur : mémoire insuffisante (%" PRIu32 " octets)", frame.needed_size);
                return false;
            }
            continue;
        }
        if (err != ESP_AUDIO_ERR_OK) {
            LOCKED(s_st.dec_errors++);
            if (++s.errors_in_row > 50) {
                set_error("Décodage impossible (erreur %d)", (int)err);
                return false;
            }
            return true;   // This chunk is dropped; the parser finds the next frame in the following data
        }
        s.errors_in_row = 0;
        if (frame.decoded_size > 0) {
            esp_audio_simple_dec_info_t info = {};
            esp_audio_simple_dec_get_info(s.dec, &info);
            if (!pcm_out(s, s.out, frame.decoded_size, info)) return false;
        }
        raw.buffer += raw.consumed;
        raw.len -= raw.consumed;
        if (raw.consumed == 0 && frame.decoded_size == 0) break;
    } while (raw.len > 0 || (eos && raw.consumed > 0));

    if (!s.started && (s.resume || AudioOut_bufferedMs() + 100 >= PREBUFFER_MS)) {
        s.started = true;
        set_state(RADIO_PLAYING);
    }
    return true;
}

static void check_started(Stream &s)
{
    if (!s.started && (s.resume || AudioOut_bufferedMs() + 100 >= PREBUFFER_MS)) {
        s.started = true;
        set_state(RADIO_PLAYING);
    }
}

// One whole encoded frame to the frame decoder. false: cancelled or fatal error.
static bool fdec_frame(Stream &s, const uint8_t *data, size_t len)
{
    if (s.fdec == nullptr) return true;
    esp_audio_dec_in_raw_t raw = {};
    raw.buffer = const_cast<uint8_t *>(data);
    raw.len = len;
    while (raw.len > 0) {
        esp_audio_dec_out_frame_t frame = {};
        frame.buffer = s.out;
        frame.len = s.out_size;
        const int64_t t0 = esp_timer_get_time();
        esp_audio_dec_info_t di = {};
        const esp_audio_err_t err = s.fops.decode(s.fdec, &raw, &frame, &di);
        s.dec_us += esp_timer_get_time() - t0;
        if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            if (!grow(&s.out, &s.out_size, frame.needed_size)) {
                set_error("Décodeur : mémoire insuffisante (%" PRIu32 " octets)", frame.needed_size);
                return false;
            }
            continue;
        }
        if (err != ESP_AUDIO_ERR_OK) {
            LOCKED(s_st.dec_errors++);
            if (++s.errors_in_row > 50) {
                set_error("Décodage impossible (erreur %d)", (int)err);
                return false;
            }
            return true;   // Frame dropped
        }
        s.errors_in_row = 0;
        if (frame.decoded_size > 0) {
            if (di.sample_rate == 0) di = s.finfo;   // The FLAC decoder decodes Ogg packets but leaves the info empty
            esp_audio_simple_dec_info_t info = {};
            info.sample_rate = di.sample_rate;
            info.channel = di.channel;
            info.bits_per_sample = di.bits_per_sample;
            if (!pcm_out(s, s.out, frame.decoded_size, info)) return false;
        }
        if (raw.consumed == 0) break;
        raw.buffer += raw.consumed;
        raw.len -= raw.consumed;
    }
    check_started(s);
    return true;
}

// ADTS stream -> whole frames (a frame is taken when the next one starts right after it, or the buffer holds no more)
static bool aac_feed(Stream &s, Adts &a, const uint8_t *data, size_t len)
{
    while (len > 0) {
        const size_t n = len < ADTS_IN - a.fill ? len : ADTS_IN - a.fill;
        memcpy(a.in + a.fill, data, n);
        a.fill += n;
        data += n;
        len -= n;
        size_t pos = 0;
        while (a.fill - pos >= 7) {
            const uint8_t *h = a.in + pos;
            if (h[0] != 0xFF || (h[1] & 0xF6) != 0xF0) {   // Sync word, layer 0
                pos++;
                continue;
            }
            const size_t flen = (size_t)(h[3] & 3) << 11 | (size_t)h[4] << 3 | h[5] >> 5;
            if (flen < 7) {
                pos++;
                continue;
            }
            if (pos + flen + 2 > a.fill) break;   // Wait for the whole frame and the next sync word
            const uint8_t *next = h + flen;
            if (next[0] != 0xFF || (next[1] & 0xF6) != 0xF0) {   // False sync inside the data
                pos++;
                continue;
            }
            if (s.fdec == nullptr) {
                // HE-AAC signals SBR implicitly: its ADTS header gives the core rate, half the output rate, so 24 kHz
                // or below. SBR support is enabled only then: on a 48 kHz AAC LC stream it cost the decoder time
                // for nothing (FIP 192 kb/s: 22 % of core 0 with it)
                const bool he = ((h[2] >> 2) & 0xF) >= 6;
                if (!fdec_open(s, ESP_AUDIO_TYPE_AAC, he ? "HE-AAC" : "AAC", he)) return false;
            }
            if (!fdec_frame(s, h, flen)) return false;
            pos += flen;
        }
        if (pos > 0) {
            memmove(a.in, a.in + pos, a.fill - pos);
            a.fill -= pos;
        } else if (a.fill == ADTS_IN) {
            a.fill = 0;   // No frame in a full buffer: not ADTS
        }
    }
    return true;
}

static bool mp3_feed(Stream &s, Mp3 &m, const uint8_t *data, size_t len)
{
    while (len > 0) {
        const size_t n = len < MP3_IN - m.fill ? len : MP3_IN - m.fill;
        memcpy(m.in + m.fill, data, n);
        m.fill += n;
        data += n;
        len -= n;
        size_t pos = 0;
        while (m.fill - pos >= 2048) {   // At least one whole frame (1441 bytes at most: 320 kb/s, 32 kHz)
            mp3dec_frame_info_t fi = {};
            const int64_t t0 = esp_timer_get_time();
            const int samples = mp3dec_decode_frame(&m.dec, m.in + pos, (int)(m.fill - pos), m.pcm, &fi);
            s.dec_us += esp_timer_get_time() - t0;
            if (fi.frame_bytes == 0) {   // No frame in what is there: keep the last bytes, wait for more
                if (m.fill - pos >= MP3_IN / 2) pos = m.fill - 1024;
                break;
            }
            pos += fi.frame_bytes;
            if (samples == 0) {          // Skipped data (ID3, garbage) or a frame without output yet
                continue;
            }
            esp_audio_simple_dec_info_t info = {};
            info.sample_rate = (uint32_t)fi.hz;
            info.channel = (uint8_t)fi.channels;
            info.bits_per_sample = 32;
            int32_t *s32 = reinterpret_cast<int32_t *>(m.pcm);
            mezz_mp3_to_s32(m.pcm, s32, samples * fi.channels);
            if (!pcm_out(s, reinterpret_cast<const uint8_t *>(s32), (uint32_t)(samples * fi.channels * 4), info)) {
                return false;
            }
            check_started(s);
        }
        if (pos > 0) {
            memmove(m.in, m.in + pos, m.fill - pos);
            m.fill -= pos;
        }
    }
    return true;
}

// ============================================================================
// Ogg FLAC demux
// ============================================================================

struct OggFlac {
    uint8_t *page;           // Bytes waiting for a whole page (PSRAM, 64 KB + 1 chunk)
    size_t fill;
    uint8_t *pkt;            // Packet being assembled (PSRAM, 64 KB)
    size_t pkt_len;
    bool pkt_overflow;
    uint32_t rate;           // Format of the decoder in use (from STREAMINFO)
    uint8_t channels, bits;
    bool vorbis_audio;       // Not FLAC: Vorbis / Opus, given whole to esp_audio_codec's Ogg decoder
};
static constexpr size_t OGG_PAGE_BUF = 65536 + NET_CHUNK;
static constexpr size_t OGG_PKT_BUF = 65536;

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

// Vorbis comment block (FLAC metadata type 4): TITLE, ARTIST, ALBUM
static void vorbis_comments(const uint8_t *p, size_t len)
{
    if (len < 8) return;
    size_t pos = 4 + le32(p);
    if (pos + 4 > len) return;
    uint32_t count = le32(p + pos);
    pos += 4;
    char title[sizeof(s_st.title)] = "", artist[sizeof(s_st.artist)] = "", album[sizeof(s_st.album)] = "";
    for (; count > 0 && pos + 4 <= len; count--) {
        const uint32_t n = le32(p + pos);
        pos += 4;
        if (pos + n > len) break;
        const char *c = reinterpret_cast<const char *>(p + pos);
        if (n > 6 && strncasecmp(c, "TITLE=", 6) == 0) to_utf8(title, sizeof(title), c + 6, n - 6);
        else if (n > 7 && strncasecmp(c, "ARTIST=", 7) == 0) to_utf8(artist, sizeof(artist), c + 7, n - 7);
        else if (n > 6 && strncasecmp(c, "ALBUM=", 6) == 0) to_utf8(album, sizeof(album), c + 6, n - 6);
        pos += n;
    }
    if (title[0] == 0 && artist[0] == 0) return;
    ESP_LOGI(TAG, "Titre : %s - %s (%s)", artist, title, album);
    LOCKED(strlcpy(s_st.title, title, sizeof(s_st.title)); strlcpy(s_st.artist, artist, sizeof(s_st.artist));
           strlcpy(s_st.album, album, sizeof(s_st.album)));
}

static bool ogg_packet(Stream &s, OggFlac &o, const uint8_t *p, size_t len)
{
    if (len >= 51 && p[0] == 0x7F && memcmp(p + 1, "FLAC", 4) == 0 && memcmp(p + 9, "fLaC", 4) == 0) {
        // First packet of a (chained) stream: STREAMINFO at 17 (after its 4-byte block header at 13)
        const uint8_t *si = p + 17;
        const uint32_t rate = (uint32_t)si[10] << 12 | si[11] << 4 | si[12] >> 4;
        const uint8_t channels = ((si[12] >> 1) & 7) + 1;
        const uint8_t bits = (((si[12] & 1) << 4) | (si[13] >> 4)) + 1;
        if (s.fdec != nullptr && rate == o.rate && channels == o.channels && bits == o.bits) return true;
        ESP_LOGI(TAG, "Ogg FLAC : %" PRIu32 " Hz, %u canaux, %u bits", rate, channels, bits);
        if (!fdec_open(s, ESP_AUDIO_TYPE_FLAC, "FLAC")) return false;
        // The decoder outputs the stream's own sample size (16 bits checked: 4096 samples -> 16384 bytes); 24-bit
        // Ogg FLAC is not checked (no such station in the list)
        s.finfo = {};
        s.finfo.sample_rate = rate;
        s.finfo.channel = channels;
        s.finfo.bits_per_sample = bits;
        o.rate = rate;
        o.channels = channels;
        o.bits = bits;
        uint8_t head[4 + 4 + 34];
        memcpy(head, "fLaC", 4);
        memcpy(head + 4, p + 13, 4 + 34);
        head[4] |= 0x80;   // Last metadata block: the frames follow
        return fdec_frame(s, head, sizeof(head));   // The decoder reads STREAMINFO from it
    }
    if (len >= 2 && p[0] == 0xFF && (p[1] & 0xFE) == 0xF8) {   // FLAC frame sync: one frame per Ogg packet
        measure(s, len);
        return fdec_frame(s, p, len);
    }
    if (len >= 4 && (p[0] & 0x7F) == 4) vorbis_comments(p + 4, len - 4);   // Other metadata blocks: skipped
    return true;
}

// Bytes of an Ogg stream: whole pages -> packets
static bool ogg_feed(Stream &s, OggFlac &o, const uint8_t *data, size_t len)
{
    while (len > 0) {
        const size_t n = len < OGG_PAGE_BUF - o.fill ? len : OGG_PAGE_BUF - o.fill;
        memcpy(o.page + o.fill, data, n);
        o.fill += n;
        data += n;
        len -= n;

        size_t pos = 0;
        while (true) {
            // Capture pattern (resync after a damaged page)
            while (pos + 4 <= o.fill && memcmp(o.page + pos, "OggS", 4) != 0) pos++;
            if (pos + 27 > o.fill) break;
            const uint8_t *h = o.page + pos;
            const uint8_t nseg = h[26];
            if (pos + 27 + nseg > o.fill) break;
            size_t body = 0;
            for (int i = 0; i < nseg; i++) body += h[27 + i];
            if (pos + 27 + nseg + body > o.fill) break;
            if (h[5] & 0x02) o.pkt_len = 0;   // Beginning of a stream
            const uint8_t *b = h + 27 + nseg;
            for (int i = 0; i < nseg; i++) {
                const uint8_t lace = h[27 + i];
                if (o.pkt_len + lace <= OGG_PKT_BUF) memcpy(o.pkt + o.pkt_len, b, lace);
                else o.pkt_overflow = true;
                o.pkt_len += lace;
                b += lace;
                if (lace < 255) {   // Packet complete
                    if (!o.pkt_overflow && !ogg_packet(s, o, o.pkt, o.pkt_len)) return false;
                    o.pkt_len = 0;
                    o.pkt_overflow = false;
                }
            }
            pos += 27 + nseg + body;
        }
        if (pos >= o.fill) {
            o.fill = 0;
        } else if (pos > 0) {
            memmove(o.page, o.page + pos, o.fill - pos);
            o.fill -= pos;
        } else if (o.fill == OGG_PAGE_BUF) {
            o.fill = 0;   // No page in a full buffer: not Ogg
        }
    }
    return true;
}

// ============================================================================
// HTTP stream
// ============================================================================

struct Http {
    int metaint;
    char content_type[32];
    char icy_name[64];
    uint32_t icy_br;
};

static esp_err_t http_event(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_HEADER) return ESP_OK;
    Http *h = static_cast<Http *>(evt->user_data);
    const char *k = evt->header_key, *v = evt->header_value;
    if (strcasecmp(k, "icy-metaint") == 0) h->metaint = atoi(v);
    else if (strcasecmp(k, "content-type") == 0) strlcpy(h->content_type, v, sizeof(h->content_type));
    else if (strcasecmp(k, "icy-name") == 0) to_utf8(h->icy_name, sizeof(h->icy_name), v, strlen(v));
    else if (strcasecmp(k, "icy-br") == 0) h->icy_br = (uint32_t)atoi(v);
    return ESP_OK;
}

// "StreamTitle='Artist - Title';"
static void icy_metadata(const char *m, size_t len)
{
    const char *start = strstr(m, "StreamTitle='");
    if (start == nullptr) return;
    start += 13;
    const char *end = strstr(start, "';");
    if (end == nullptr) end = m + strnlen(m, len);
    char text[256];
    to_utf8(text, sizeof(text), start, (size_t)(end - start));
    if (text[0] == 0) return;   // Empty (Radio Paradise FLAC): keeps the title of the Vorbis comments
    char artist[sizeof(s_st.artist)] = "", title[sizeof(s_st.title)];
    const char *dash = strstr(text, " - ");
    if (dash != nullptr) {
        const size_t n = (size_t)(dash - text) < sizeof(artist) - 1 ? (size_t)(dash - text) : sizeof(artist) - 1;
        memcpy(artist, text, n);
        artist[n] = 0;
        strlcpy(title, dash + 3, sizeof(title));
    } else {
        strlcpy(title, text, sizeof(title));
    }
    ESP_LOGI(TAG, "Titre : %s", text);
    LOCKED(strlcpy(s_st.title, title, sizeof(s_st.title)); strlcpy(s_st.artist, artist, sizeof(s_st.artist));
           s_st.album[0] = 0);
}

enum Format { FMT_UNKNOWN, FMT_MP3, FMT_AAC, FMT_FLAC, FMT_OGG };

// What the first bytes say, helped by the content type
static Format sniff(const uint8_t *p, size_t n, const char *ctype)
{
    if (n >= 4 && memcmp(p, "OggS", 4) == 0) return FMT_OGG;
    if (n >= 4 && memcmp(p, "fLaC", 4) == 0) return FMT_FLAC;
    if (n >= 3 && memcmp(p, "ID3", 3) == 0) return FMT_MP3;
    if (strcasestr(ctype, "mpeg") != nullptr) return FMT_MP3;
    if (strcasestr(ctype, "aac") != nullptr) return FMT_AAC;
    if (strcasestr(ctype, "ogg") != nullptr) return FMT_OGG;
    if (strcasestr(ctype, "flac") != nullptr) return FMT_FLAC;
    if (n >= 2 && p[0] == 0xFF && (p[1] & 0xF6) == 0xF0) return FMT_AAC;   // ADTS
    if (n >= 2 && p[0] == 0xFF && (p[1] & 0xE0) == 0xE0) return FMT_MP3;
    return FMT_UNKNOWN;
}

// One connection, until it fails or is cancelled. Returns after cleaning up.
static void stream_once(Stream &s, const char *url)
{
    // WiFi (it may be reconnecting)
    for (int i = 0; i < 150 && !MyWifiStreamConnected(); i++) {
        if (cancelled(s.gen)) return;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!MyWifiStreamConnected()) {
        set_error("WiFi non connecté");
        return;
    }

    set_state(RADIO_CONNECTING);
    Http h = {};
    esp_http_client_config_t cfg = {};
    cfg.url = url;
    cfg.timeout_ms = 10000;   // StreamTheWorld's _SRC streams send their first byte after about 5.3 s
    cfg.buffer_size = 4096;
    cfg.buffer_size_tx = 1024;
    cfg.disable_auto_redirect = true;   // Redirects followed below: our header capture sees the final response
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.event_handler = http_event;
    cfg.user_data = &h;
    cfg.user_agent = "Mezz-Audio/1.0";
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == nullptr) {
        set_error("HTTP : mémoire insuffisante");
        return;
    }
    esp_http_client_set_header(c, "Icy-MetaData", "1");
    esp_http_client_set_header(c, "Accept", "*/*");

    int status = 0;
    bool ok = false;
    for (int redirect = 0; redirect < 5 && !cancelled(s.gen); redirect++) {
        h = {};
        esp_err_t err = esp_http_client_open(c, 0);
        if (err != ESP_OK) {
            set_error("Connexion impossible (%s)", esp_err_to_name(err));
            break;
        }
        esp_http_client_fetch_headers(c);
        status = esp_http_client_get_status_code(c);
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            esp_http_client_set_redirection(c);
            esp_http_client_close(c);
            continue;
        }
        if (status != 200) {
            set_error("Serveur : HTTP %d", status);
            break;
        }
        ok = true;
        break;
    }

    OggFlac ogg = {};
    Adts adts = {};
    static Mp3 mp3;   // mp3dec_t is about 6.7 KB: not on the stack
    heap_caps_free(mp3.in);
    heap_caps_free(mp3.pcm);
    mp3 = {};
    uint8_t *net = nullptr, *meta = nullptr;
    if (ok) {
        net = (uint8_t *)heap_caps_malloc(NET_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        meta = (uint8_t *)heap_caps_malloc(16 * 255 + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (net == nullptr || meta == nullptr) {
            set_error("Radio : mémoire insuffisante");
            ok = false;
        }
    }
    if (ok) {
        ESP_LOGI(TAG, "Flux ouvert : %s, icy-metaint %d, icy-br %" PRIu32 ", « %s »", h.content_type, h.metaint,
                 h.icy_br, h.icy_name);
        LOCKED(strlcpy(s_st.content_type, h.content_type, sizeof(s_st.content_type));
               strlcpy(s_st.icy_name, h.icy_name, sizeof(s_st.icy_name)); s_st.icy_kbps = h.icy_br;
               s_st.error[0] = 0);
        set_state(RADIO_BUFFERING);
    }

    // Stream: [audio x metaint][length byte][metadata x 16 x length]...
    Format fmt = FMT_UNKNOWN;
    int to_meta = h.metaint;         // Audio bytes before the next metadata (0: no ICY metadata)
    int meta_len = -1, meta_got = 0; // -1: length byte expected
    int64_t last_data = esp_timer_get_time();
    s.started = false;
    while (ok && !cancelled(s.gen)) {
        // CPU time of this task inside the HTTP(S) read (TLS decryption included), for 'radio status'
        TaskStatus_t ts;
        vTaskGetInfo(NULL, &ts, pdFALSE, eRunning);
        const configRUN_TIME_COUNTER_TYPE cpu0 = ts.ulRunTimeCounter;
        const int n = esp_http_client_read(c, (char *)net, NET_CHUNK);
        vTaskGetInfo(NULL, &ts, pdFALSE, eRunning);
        s_read_cpu_us += (uint64_t)(ts.ulRunTimeCounter - cpu0);
        const int64_t now = esp_timer_get_time();
        if (now - s_read_cpu_t0 >= 5000000) {
            const uint32_t pct10 = (uint32_t)(s_read_cpu_us * 1000 / (uint64_t)(now - s_read_cpu_t0));
            LOCKED(s_st.read_cpu_pct10 = pct10);
            s_read_cpu_us = 0;
            s_read_cpu_t0 = now;
        }
        if (n < 0 && n != -ESP_ERR_HTTP_EAGAIN) {
            set_error("Flux interrompu (%d)", n);
            break;
        }
        if (n <= 0) {
            if (now - last_data > STALL_US) {
                set_error("Plus de données du serveur");
                break;
            }
            if (n == 0 && esp_http_client_is_complete_data_received(c)) {
                set_error("Fin du flux");
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        last_data = now;
        int pos = 0;
        while (pos < n && ok) {
            // ICY metadata
            if (h.metaint > 0 && to_meta == 0) {
                if (meta_len < 0) {
                    meta_len = net[pos++] * 16;
                    meta_got = 0;
                } else {
                    const int take = (n - pos) < (meta_len - meta_got) ? (n - pos) : (meta_len - meta_got);
                    memcpy(meta + meta_got, net + pos, take);
                    meta_got += take;
                    pos += take;
                }
                if (meta_len >= 0 && meta_got == meta_len) {
                    if (meta_len > 0) {
                        meta[meta_len] = 0;
                        icy_metadata((const char *)meta, meta_len);
                    }
                    meta_len = -1;
                    to_meta = h.metaint;
                }
                continue;
            }
            int take = n - pos;
            if (h.metaint > 0 && take > to_meta) take = to_meta;
            const uint8_t *audio = net + pos;
            pos += take;
            if (h.metaint > 0) to_meta -= take;

            if (fmt == FMT_UNKNOWN) {
                fmt = sniff(audio, take, h.content_type);
                const char *codec = nullptr;
                esp_audio_simple_dec_type_t type = ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
                switch (fmt) {
                    case FMT_MP3:
                        mp3.in = (uint8_t *)heap_caps_malloc(MP3_IN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                        mp3.pcm = (float *)heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(float),
                                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                        if (mp3.in == nullptr || mp3.pcm == nullptr) {
                            set_error("Radio : mémoire insuffisante");
                            ok = false;
                        }
                        mp3dec_init(&mp3.dec);
                        LOCKED(strlcpy(s_st.codec, "MP3", sizeof(s_st.codec)));
                        break;
                    case FMT_AAC:
                        adts.in = (uint8_t *)heap_caps_malloc(ADTS_IN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                        if (adts.in == nullptr) {
                            set_error("Radio : mémoire insuffisante");
                            ok = false;
                        }   // Decoder opened on the first ADTS header (aac_feed)
                        break;
                    case FMT_FLAC: type = ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC; codec = "FLAC"; break;
                    case FMT_OGG: {
                        // FLAC in Ogg: our demux. Vorbis / Opus: esp_audio_codec's Ogg decoder
                        // First packet of the first page, after its segment table
                        const int off = take > 27 ? 27 + audio[26] : take;
                        const bool flac = take >= off + 5 && memcmp(audio + off, "\x7F" "FLAC", 5) == 0;
                        if (flac) {
                            ogg.page = (uint8_t *)heap_caps_malloc(OGG_PAGE_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                            ogg.pkt = (uint8_t *)heap_caps_malloc(OGG_PKT_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                            if (ogg.page == nullptr || ogg.pkt == nullptr) {
                                set_error("Radio : mémoire insuffisante");
                                ok = false;
                            }
                            LOCKED(strlcpy(s_st.codec, "FLAC", sizeof(s_st.codec)));
                        } else {
                            type = ESP_AUDIO_SIMPLE_DEC_TYPE_OGG;
                            codec = take >= off + 8 && memcmp(audio + off, "OpusHead", 8) == 0 ? "Opus" : "Vorbis";
                            ogg.vorbis_audio = true;
                        }
                        break;
                    }
                    default:
                        set_error("Format inconnu (%s)", h.content_type);
                        ok = false;
                        break;
                }
                if (type != ESP_AUDIO_SIMPLE_DEC_TYPE_NONE && !dec_open(s, type, codec)) ok = false;
                if (!ok) break;
            }
            if (fmt == FMT_MP3) {
                measure(s, take);
                ok = mp3_feed(s, mp3, audio, take);
            } else if (fmt == FMT_AAC) {
                measure(s, take);
                ok = aac_feed(s, adts, audio, take);
            } else if (fmt == FMT_OGG && !ogg.vorbis_audio) {
                ok = ogg_feed(s, ogg, audio, take);
            } else {
                measure(s, take);
                ok = dec_feed(s, audio, take, false);
            }
        }
        if (s.started) LOCKED(s_st.buffer_ms = AudioOut_bufferedMs());
    }

    dec_close(s);
    heap_caps_free(adts.in);
    heap_caps_free(mp3.in);
    heap_caps_free(mp3.pcm);
    mp3.in = nullptr;
    mp3.pcm = nullptr;
    heap_caps_free(ogg.page);
    heap_caps_free(ogg.pkt);
    heap_caps_free(net);
    heap_caps_free(meta);
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
}

static void net_task(void *)
{
    Stream s = {};
    // Decoder output: the FLAC decoder refuses an empty buffer (invalid parameter) instead of asking for its size.
    // 64 KB holds a FLAC frame of 4096 samples x 2 channels x 32 bits with room; it grows on demand.
    grow(&s.out, &s.out_size, 65536);
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        if (!s_want_play.load()) continue;
        char url[URL_MAX];
        uint32_t gen = s_gen.load();
        LOCKED(strlcpy(url, s_url, sizeof(url)));
        s_net_busy = true;
        uint32_t backoff = 1;
        // New station. A reconnection of the same one keeps the rate (no AudioOut flush): what is buffered (up to
        // 12 s) plays on while the stream comes back
        s.rate = 0;
        s_play_start_us = esp_timer_get_time();
        while (!cancelled(gen)) {
            s.gen = gen;
            s.enc_bytes = s.dec_samples = 0;
            s.dec_us = 0;
            s.errors_in_row = 0;
            s.resume = s.rate != 0 && AudioOut_bufferedMs() > 0;
            const int64_t conn_start = esp_timer_get_time();
            ESP_LOGI(TAG, "Connexion : %s", url);
            stream_once(s, url);
            if (cancelled(gen)) break;
            // Error: new attempt; quick again after a stream that played a while
            if (esp_timer_get_time() - conn_start > 60 * 1000000LL) backoff = 1;
            set_state(RADIO_RETRY);
            LOCKED(s_st.reconnects++);
            ESP_LOGW(TAG, "Nouvel essai dans %" PRIu32 " s", backoff);
            for (uint32_t i = 0; i < backoff * 10 && !cancelled(gen); i++) vTaskDelay(pdMS_TO_TICKS(100));
            backoff = backoff * 2 > RETRY_MAX_S ? RETRY_MAX_S : backoff * 2;
        }
        AudioOut_flush();   // Stop: silence now, not when the buffer runs dry
        s_net_busy = false;
        if (!s_want_play.load()) set_state(RADIO_IDLE);
    }
}

// ============================================================================
// Mode manager
// ============================================================================

static esp_err_t run_on_core0(esp_err_t (*fn)(void))
{
    struct Ctx {
        esp_err_t (*fn)(void);
        TaskHandle_t caller;
        esp_err_t result;
    } ctx = {fn, xTaskGetCurrentTaskHandle(), ESP_FAIL};
    if (xTaskCreatePinnedToCore([](void *arg) {
            Ctx *c = static_cast<Ctx *>(arg);
            c->result = c->fn();
            xTaskNotifyGive(c->caller);
            vTaskDelete(NULL);
        }, "radio_bt", 4096, &ctx, 5, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return ctx.result;
}

static void stop_stream(void)
{
    s_want_play = false;
    s_gen++;
    xTaskNotifyGive(s_net_task);
    for (int i = 0; i < 100 && s_net_busy.load(); i++) vTaskDelay(pdMS_TO_TICKS(50));
}

// Bluetooth off, WiFi on. false: no WiFi (radio mode kept: the user may go back to Bluetooth or try again)
static bool enter_radio(void)
{
    if (s_st.radio_mode && MyWifiStreamConnected()) return true;
    if (!s_st.radio_mode) {
        const uint8_t from = s_source.load();
        LOCKED(s_st.radio_mode = true; s_st.state = RADIO_SWITCHING; s_st.error[0] = 0);
        if (from == AUDIO_SOURCE_SD) {
            ESP_LOGI(TAG, "Mode radio : arrêt du lecteur µSD");
            SdPlayer_halt();
        } else {
            ESP_LOGI(TAG, "Mode radio : arrêt du Bluetooth");
            run_on_core0(BtAudio_deinit);
        }
        s_source = AUDIO_SOURCE_RADIO;
        AudioOut_flush();
        AudioOut_setProfile(AUDIO_PROFILE_RADIO);
    }
    set_state(RADIO_SWITCHING);
    if (!MyWifiIsEnabled()) {
        // Choosing a station is asking for the WiFi (user, 2026-12-13): switched on, saved like the Wi-Fi screen does
        ESP_LOGI(TAG, "WiFi activé par la radio");
        MyWifiSetEnabled(true);
    }
    WifiConnectInfo info;
    const esp_err_t err = MyWifiStreamStart(&info);
    if (err != ESP_OK) {
        set_error(err == ESP_ERR_NOT_FOUND ? "Aucun réseau WiFi connu à portée" : "WiFi : %s", esp_err_to_name(err));
        set_state(RADIO_NO_WIFI);
        return false;
    }
    ESP_LOGI(TAG, "WiFi « %s », %d dBm, IP %s", info.ssid, info.rssi, info.ip);
    set_state(RADIO_IDLE);
    return true;
}

static void enter_bluetooth(void)
{
    const uint8_t from = s_source.load();
    if (from == AUDIO_SOURCE_BLUETOOTH) return;
    if (from == AUDIO_SOURCE_SD) {
        ESP_LOGI(TAG, "Mode Bluetooth : arrêt du lecteur µSD");
        SdPlayer_halt();
    } else {
        stop_stream();
        set_state(RADIO_SWITCHING);
        ESP_LOGI(TAG, "Mode Bluetooth : arrêt du WiFi");
        MyWifiStreamStop();
    }
    s_source = AUDIO_SOURCE_BLUETOOTH;
    AudioOut_flush();
    AudioOut_setProfile(AUDIO_PROFILE_BLUETOOTH);
    run_on_core0(BtAudio_init);
    LOCKED(s_st.radio_mode = false; s_st.state = RADIO_OFF; s_st.title[0] = 0; s_st.artist[0] = 0;
           s_st.album[0] = 0; s_st.error[0] = 0);
}

// µSD player: Bluetooth or radio (and WiFi) off; the player itself is driven by SdPlayer
static void enter_sd(void)
{
    const uint8_t from = s_source.load();
    if (from == AUDIO_SOURCE_SD) return;
    if (from == AUDIO_SOURCE_RADIO) {
        ESP_LOGI(TAG, "Mode µSD : arrêt de la radio et du WiFi");
        stop_stream();
        MyWifiStreamStop();
    } else {
        ESP_LOGI(TAG, "Mode µSD : arrêt du Bluetooth");
        run_on_core0(BtAudio_deinit);
    }
    s_source = AUDIO_SOURCE_SD;
    LOCKED(s_st.radio_mode = false; s_st.state = RADIO_OFF; s_st.title[0] = 0; s_st.artist[0] = 0;
           s_st.album[0] = 0; s_st.error[0] = 0);
    AudioOut_flush();
    AudioOut_setProfile(AUDIO_PROFILE_FILE);
}

static void save_station(int index)
{
    if (index == s_last_station) return;
    s_last_station = index;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_i32(nvs, "station", index);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static void start_stream(int index, const char *url)
{
    stop_stream();
    if (!enter_radio()) return;
    const WebRadio_station_t *st = WebRadio_station(index);
    LOCKED(strlcpy(s_url, st ? st->url : url, sizeof(s_url)); s_st.station = st ? index : -1;
           strlcpy(s_st.station_name, st ? st->name : url, sizeof(s_st.station_name)); s_st.title[0] = 0;
           s_st.artist[0] = 0; s_st.album[0] = 0; s_st.codec[0] = 0; s_st.content_type[0] = 0; s_st.icy_name[0] = 0;
           s_st.kbps = 0; s_st.icy_kbps = 0; s_st.quality = 0; s_st.rate_hz = 0; s_st.bits = 0;
           s_st.reconnects = 0; s_st.dec_errors = 0; s_st.error[0] = 0; s_st.state = RADIO_CONNECTING);
    if (st != nullptr) save_station(index);
    s_want_play = true;
    s_gen++;
    xTaskNotifyGive(s_net_task);
}

static void mgr_task(void *)
{
    Req r;
    while (true) {
        if (xQueueReceive(s_req_q, &r, pdMS_TO_TICKS(1000)) != pdTRUE) {
            AudioOut_saveVolume();   // Here: internal stack, away from the audio path
            continue;
        }
        switch (r.type) {
            case REQ_PLAY: start_stream(r.arg, nullptr); break;
            case REQ_PLAY_URL: start_stream(-1, r.url); break;
            case REQ_STOP:
                stop_stream();
                if (s_st.radio_mode) set_state(MyWifiStreamConnected() ? RADIO_IDLE : RADIO_NO_WIFI);
                break;
            case REQ_STEP: {
                int i = (s_st.station >= 0 ? s_st.station : s_last_station) + r.arg;
                i = (i % STATION_COUNT + STATION_COUNT) % STATION_COUNT;
                start_stream(i, nullptr);
                break;
            }
            case REQ_TOGGLE:
                if (s_want_play.load()) {
                    stop_stream();
                    set_state(RADIO_IDLE);
                } else {
                    start_stream(s_st.station >= 0 ? s_st.station : s_last_station, nullptr);
                }
                break;
            case REQ_BLUETOOTH: enter_bluetooth(); break;
            case REQ_SD:
                enter_sd();
                xSemaphoreGive(s_sd_ready);
                break;
        }
    }
}

static void post(ReqType type, int arg, const char *url = nullptr)
{
    if (s_req_q == nullptr) return;
    Req r = {};
    r.type = type;
    r.arg = arg;
    if (url != nullptr) strlcpy(r.url, url, sizeof(r.url));
    if (xQueueSend(s_req_q, &r, 0) != pdTRUE) ESP_LOGW(TAG, "Demande ignorée : file pleine");
}

void WebRadio_play(int index) { post(REQ_PLAY, index); }
void WebRadio_playUrl(const char *url) { post(REQ_PLAY_URL, 0, url); }
void WebRadio_stop(void) { post(REQ_STOP, 0); }
void WebRadio_step(int dir) { post(REQ_STEP, dir); }
void WebRadio_toggle(void) { post(REQ_TOGGLE, 0); }
void WebRadio_toBluetooth(void) { post(REQ_BLUETOOTH, 0); }

bool WebRadio_enterSd(void)
{
    if (s_source.load() == AUDIO_SOURCE_SD) return true;
    if (s_req_q == nullptr) return false;
    xSemaphoreTake(s_sd_ready, 0);
    post(REQ_SD, 0);
    return xSemaphoreTake(s_sd_ready, pdMS_TO_TICKS(15000)) == pdTRUE && s_source.load() == AUDIO_SOURCE_SD;
}

uint8_t WebRadio_source(void) { return s_source.load(); }

void WebRadio_init(void)
{
    if (s_req_q != nullptr) return;
    s_lock = xSemaphoreCreateMutex();
    s_sd_ready = xSemaphoreCreateBinary();
    s_st.station = -1;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        int32_t v = 0;
        if (nvs_get_i32(nvs, "station", &v) == ESP_OK && v >= 0 && v < STATION_COUNT) s_last_station = v;
        nvs_close(nvs);
    }
    s_st.station = s_last_station;
    strlcpy(s_st.station_name, STATIONS[s_last_station].name, sizeof(s_st.station_name));

    // Decoders used by the streams (AAC is also registered by BtAudio: a second registration is harmless)
    esp_mp3_dec_register();
    esp_aac_dec_register();
    esp_flac_dec_register();
    esp_opus_dec_register();
    esp_vorbis_dec_register();
    esp_ogg_dec_register();

    s_req_q = xQueueCreateWithCaps(4, sizeof(Req), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    xTaskCreatePinnedToCore(mgr_task, "radio_mgr", 6144, NULL, 4, NULL, 1);
    xTaskCreatePinnedToCoreWithCaps(net_task, "radio_net", 40960, NULL, 10, &s_net_task, 0,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

// ============================================================================
// Status
// ============================================================================

void WebRadio_getStatus(WebRadio_status_t *status)
{
    if (s_lock == nullptr) {
        memset(status, 0, sizeof(*status));
        status->station = -1;
        return;
    }
    LOCKED(*status = s_st);
    status->buffer_ms = AudioOut_bufferedMs();
    status->play_s = (status->state == RADIO_PLAYING) ? (uint32_t)((esp_timer_get_time() - s_play_start_us) / 1000000)
                                                      : 0;
    status->wifi = MyWifiStreamInfo(status->wifi_ssid, sizeof(status->wifi_ssid), &status->wifi_rssi);
}

bool WebRadio_isRadioMode(void) { return s_st.radio_mode; }

const char *WebRadio_stateName(uint8_t state)
{
    switch (state) {
        case RADIO_OFF: return "BLUETOOTH";
        case RADIO_SWITCHING: return "BASCULE";
        case RADIO_IDLE: return "ARRÊT";
        case RADIO_CONNECTING: return "CONNEXION";
        case RADIO_BUFFERING: return "TAMPON";
        case RADIO_PLAYING: return "LECTURE";
        case RADIO_RETRY: return "NOUVEL ESSAI";
        case RADIO_NO_WIFI: return "PAS DE WIFI";
        default: return "?";
    }
}

void WebRadio_printList(void)
{
    for (int i = 0; i < STATION_COUNT; i++) {
        printf("%s%2d  %-22s %-10s %s\n", i == s_last_station ? "*" : " ", i, STATIONS[i].name, STATIONS[i].format,
               STATIONS[i].info);
    }
}

void WebRadio_printStatus(void)
{
    WebRadio_status_t st;
    WebRadio_getStatus(&st);
    printf("Mode       : %s\n", st.radio_mode ? "radio" : "Bluetooth");
    printf("État       : %s\n", WebRadio_stateName(st.state));
    printf("Poste      : %s (%d)%s%s\n", st.station_name, st.station, st.icy_name[0] ? ", serveur : " : "",
           st.icy_name);
    if (st.title[0] || st.artist[0]) printf("Titre      : %s - %s%s%s\n", st.artist, st.title,
                                            st.album[0] ? " / " : "", st.album);
    printf("Flux       : %s (%s), %" PRIu32 " Hz, %u bits, %u canal(aux)\n", st.codec[0] ? st.codec : "-",
           st.content_type, st.rate_hz, st.bits, st.channels);
    printf("Débit      : %" PRIu32 " kb/s mesuré, %" PRIu32 " annoncé, qualité %s\n", st.kbps, st.icy_kbps,
           BtAudio_qualityName(st.quality));
    printf("Décodage   : charge %u %%, %" PRIu32 " erreur(s)\n", st.dec_load_pct, st.dec_errors);
    printf("Lecture    : %" PRIu32 ",%" PRIu32 " %% d'un cœur dans la lecture HTTP(S) (TLS compris)\n", st.read_cpu_pct10 / 10,
           st.read_cpu_pct10 % 10);
    printf("Tampon     : %" PRIu32 " ms, %" PRIu32 " reconnexion(s), lecture depuis %" PRIu32 " s\n", st.buffer_ms,
           st.reconnects, st.play_s);
    if (st.wifi) printf("WiFi       : « %s », %d dBm\n", st.wifi_ssid, st.wifi_rssi);
    else printf("WiFi       : non connecté\n");
    if (st.error[0]) printf("Erreur     : %s\n", st.error);
}
