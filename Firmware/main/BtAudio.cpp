// Bluetooth Classic A2DP sink -> AudioOut, with AVRCP (absolute volume, track metadata) and the link RSSI.
//
// Taken from the A2DP sink of the first prototype (ESP-IDF 6.1 example a2dp_sink_stream on a classic ESP32) and the
// IDF AVRCP helpers (examples/bluetooth/bluedroid/classic_bt/common/avrcp_utils), without the helper components.
// The AAC decoding follows the IDF example a2dp_sink_stream_aac and the cover art the example avrcp_ct_cover_art.
// The ESP-IDF examples are in the public domain (SPDX "Unlicense OR CC0-1.0", Espressif Systems).
// - The Bluedroid callbacks run in the BTC task: they only store state and post requests. Commands to the stack
//   (AVRCP requests, RSSI reads) are sent by the bt_app task, never from the BTC task itself (each command is a
//   message to the BTC task: posting to its own full queue would block it).
// - AVRCP target (TG): the phone sets the absolute volume, applied in 32 bits by AudioOut (the phone then sends
//   full-scale audio instead of scaling it down before the SBC encoder). AVRCP controller (CT): title, artist,
//   album on track change, play status (length, position) every second while playing.
// - Signal: RSSI in dBm of the received packets, taken from the controller's receive path (undocumented
//   internals, see "Received signal in dBm"), averaged every RSSI_PERIOD_MS. Also the standard HCI Read RSSI,
//   which on BR/EDR is only the gap to the controller's golden range (-56..-30 dBm on the S31: 0 most of the
//   time). The vendor command for the RSSI in dBm (esp_bt_gap_read_acl_real_rssi, 0xFD91) is refused by the S31
//   controller ("Illegal Command", 2026-12-11).
// - TX power: default ACL range for new connections, adjustable from the console (BT_CTRL_BR_EDR_DYNAMIC_TX_PWR_EN).
// - Controller and Bluedroid are pinned to core 0 (sdkconfig.s31), away from the LVGL render task on core 1;
//   Bluedroid allocates in PSRAM first (CONFIG_BT_ALLOCATION_FROM_SPIRAM_FIRST) to spare the internal SRAM.
//
// - Codecs: AAC (MPEG-2/4 AAC LC) and SBC through the Bluedroid external codec path: the stack gives the encoded
//   frames (LATM already removed for AAC), the bt_dec task decodes them and writes the PCM to AudioOut: AAC with
//   espressif/esp_audio_codec (the IDF example a2dp_sink_stream_aac), SBC with Bluedroid's own OI decoder built
//   outside the stack (components/oi_sbc: the S31 C build of esp_audio_codec's SBC decoder takes ~70 % of core 0). The frames also give the real bit rate and, for
//   SBC, the bitpool the source really uses (the negotiated one is only a maximum).
//
// - Cover art (AVRCP 1.6, BIP over OBEX): when the phone's target offers it, the bt_app task opens the cover art
//   connection; the metadata request then also asks for the image handle, and a new handle fetches the linked
//   thumbnail (JPEG, 200 x 200 in the BIP spec), decoded by CoverArt (hardware JPEG engine) for the player screen.
//
// Security: while no source is connected, anybody in range can pair ("Just Works", no PIN) and stream audio.

#include "BtAudio.h"
#include "AudioOut.h"
#include "CoverArt.h"
#include "Console.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"   // xTaskCreatePinnedToCoreWithCaps: stacks in PSRAM

#include <atomic>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_timer.h"
#include "esp_audio_dec.h"
#include "esp_aac_dec.h"
#include "oi_codec_sbc.h"

#if !CONFIG_BT_A2DP_USE_EXTERNAL_CODEC || !CONFIG_BT_A2DP_CODEC_AAC_ENABLED
#error "BtAudio needs CONFIG_BT_A2DP_USE_EXTERNAL_CODEC and CONFIG_BT_A2DP_CODEC_AAC_ENABLED (sdkconfig.s31)"
#endif

static const char *TAG = "BtAudio";

static constexpr uint32_t RSSI_PERIOD_MS = 200;         // 5 reads a second (screen refresh)
static constexpr uint32_t PLAY_STATUS_PERIOD_MS = 1000; // Track position while playing
static constexpr uint32_t UNKNOWN = 0xFFFFFFFF;

static bool s_ready = false;
static std::atomic<int> s_conn_state{ESP_A2D_CONNECTION_STATE_DISCONNECTED};
static std::atomic<int> s_audio_state{ESP_A2D_AUDIO_STATE_SUSPEND};
static std::atomic<bool> s_a2d_deinit_done{false};   // A2DP sink deinit confirmed (BtAudio_deinit)
static std::atomic<uint32_t> s_rate{0};
static esp_bd_addr_t s_peer = {0};
static std::atomic<esp_a2d_conn_hdl_t> s_a2d_hdl{0};   // A2DP connection of the source (BtAudio_deinit)

static std::atomic<bool> s_rssi_valid{false};
static std::atomic<int> s_rssi{0};
static std::atomic<bool> s_rssi_failed_logged{false};
static std::atomic<uint32_t> s_rssi_ok{0}, s_rssi_failed{0};

static std::atomic<bool> s_avrc_ct{false};
static std::atomic<bool> s_abs_volume{false};
static esp_avrc_conn_hdl_t s_ct_hdl = ESP_AVRC_INVALID_CONN_HDL;   // BTC task -> bt_app task (posted with it)
static esp_avrc_conn_hdl_t s_tg_hdl = ESP_AVRC_INVALID_CONN_HDL;
static esp_avrc_rn_evt_cap_mask_t s_peer_rn_cap = {};
static std::atomic<uint32_t> s_track_length{UNKNOWN};
static std::atomic<uint32_t> s_track_pos{UNKNOWN};
static std::atomic<TickType_t> s_track_pos_tick{0};   // When the position was received
static std::atomic<bool> s_player_playing{false};      // Play status of the phone's player
static std::atomic<bool> s_vol_ntf_registered{false};  // The phone waits for our volume changes (AVRCP notification)

// Cover art (state of the bt_app task, except the two flags)
static std::atomic<bool> s_ca_supported{false};        // The phone's AVRCP target offers cover art
static std::atomic<bool> s_ca_connected{false};        // Cover art (OBEX) connection open
static uint32_t s_ca_last = 0;                         // Image handle shown or being fetched (0: none)
static uint32_t s_ca_pending = 0;                      // Handle received while another image was being fetched
static bool s_ca_getting = false;
static TickType_t s_ca_get_tick = 0;
static bool s_ca_waiting = false;                      // Metadata asked: a handle should come, else no cover
static TickType_t s_ca_wait_tick = 0;
static constexpr uint32_t CA_HANDLE_WAIT_MS = 2000;
static constexpr uint32_t CA_GET_TIMEOUT_MS = 10000;

// Texts written by the BTC task, read by the UI and the console
static portMUX_TYPE s_text_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_peer_name[64] = "";
static char s_codec[96] = "";
static char s_codec_short[32] = "";
static std::atomic<uint8_t> s_codec_type{BT_CODEC_NONE};
static std::atomic<uint32_t> s_codec_max_kbps{0};   // Negotiated maximum (SBC: at the max bitpool)
static std::atomic<uint32_t> s_stream_kbps{0};      // Measured on the received frames (bt_dec task)
static std::atomic<uint32_t> s_stream_peak_kbps{0}; // Highest 1 s window since the stream started (VBR rating)
static std::atomic<bool> s_aac_vbr{false};
static std::atomic<uint8_t> s_sbc_bitpool{0};       // Bitpool of the last SBC frame received
static std::atomic<uint8_t> s_sbc_max_bitpool{0};
static std::atomic<uint32_t> s_dec_frames{0}, s_dec_errors{0}, s_dec_drops{0};
static std::atomic<uint8_t> s_dec_load{0};
static char s_title[96] = "";
static char s_artist[64] = "";
static char s_album[64] = "";

// Requests from the callbacks to the bt_app task
typedef enum {
    REQ_CT_CONNECTED,       // Ask the phone which notifications it supports
    REQ_CT_REGISTER,        // param: event id
    REQ_CT_METADATA,        // Title, artist, album
    REQ_CT_PLAY_STATUS,     // Length, position
    REQ_TG_VOLUME_INTERIM,  // Answer the phone's registration for volume changes
    REQ_REGISTER_SEPS,      // A2DP sink ready: register our AAC and SBC stream endpoints
    REQ_CT_PASSTHROUGH,     // param: AVRCP key (play, pause, next, previous), sent pressed then released
    REQ_TG_VOLUME_CHANGED,  // Volume changed on the board: tell the phone (if it registered for it)
    REQ_SET_DELAY,          // param: sample rate; A2DP delay report = AudioOut_latencyMs (the source delays its video)
    REQ_CA_CONNECT,         // The phone offers cover art: open the cover art connection
    REQ_CA_HANDLE,          // param: image handle of the track (7 decimal digits as a number), 0: no cover
    REQ_CA_DECODE,          // The whole JPEG was received
    REQ_CA_FAILED,          // The image transfer failed
    REQ_CA_RESET,           // Cover art connection closed: no cover
} req_type_t;
typedef struct {
    req_type_t type;
    uint32_t param;
} req_t;
static QueueHandle_t s_req_queue = nullptr;

static void post(req_type_t type, uint32_t param = 0)
{
    const req_t r = {type, param};
    if (s_req_queue != nullptr) xQueueSend(s_req_queue, &r, 0);   // Never blocks the BTC task
}

static void set_text(char *dst, size_t size, const char *src)
{
    taskENTER_CRITICAL(&s_text_lock);
    strlcpy(dst, src, size);
    taskEXIT_CRITICAL(&s_text_lock);
}

static void clear_track(void)
{
    set_text(s_title, sizeof(s_title), "");
    set_text(s_artist, sizeof(s_artist), "");
    set_text(s_album, sizeof(s_album), "");
    s_track_length = UNKNOWN;
    s_track_pos = UNKNOWN;
}

// Negotiated SBC parameters (one bit set in each field of the configuration)
static void sbc_describe(const esp_a2d_mcc_t *mcc, char *out, size_t size)
{
    const esp_a2d_cie_sbc_t &c = mcc->cie.sbc_info;
    const char *mode = (c.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO) ? "joint stéréo"
                       : (c.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_STEREO)     ? "stéréo"
                       : (c.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL) ? "double canal"
                                                                          : "mono";
    const int blocks = (c.block_len & ESP_A2D_SBC_CIE_BLOCK_LEN_16) ? 16
                       : (c.block_len & ESP_A2D_SBC_CIE_BLOCK_LEN_12) ? 12
                       : (c.block_len & ESP_A2D_SBC_CIE_BLOCK_LEN_8)  ? 8
                                                                      : 4;
    const int subbands = (c.num_subbands & ESP_A2D_SBC_CIE_NUM_SUBBANDS_8) ? 8 : 4;
    // The max bitpool is the quality marker (53 = "high quality" of the A2DP spec at 44.1 kHz joint stereo)
    snprintf(out, size, "SBC %s, bitpool max %u, %d blocs, %d sous-bandes%s", mode, c.max_bitpool, blocks, subbands,
             (c.alloc_mthd & ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS) ? "" : ", SNR");

    // Bit rate at the max bitpool (A2DP spec, SBC frame length): header 4 bytes + scale factors + audio bits.
    // The source may use a lower bitpool: the bt_dec task reads the real one in each frame header.
    const uint32_t rate = (c.samp_freq & ESP_A2D_SBC_CIE_SF_48K)   ? 48000
                          : (c.samp_freq & ESP_A2D_SBC_CIE_SF_44K) ? 44100
                          : (c.samp_freq & ESP_A2D_SBC_CIE_SF_32K) ? 32000
                                                                   : 16000;
    const bool mono = (c.ch_mode & (ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO | ESP_A2D_SBC_CIE_CH_MODE_STEREO |
                                    ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL)) == 0;
    const int channels = mono ? 1 : 2;
    int audio_bits;
    if (c.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO) audio_bits = subbands + blocks * c.max_bitpool;
    else if (c.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_STEREO) audio_bits = blocks * c.max_bitpool;
    else audio_bits = blocks * channels * c.max_bitpool;   // Mono, dual channel
    const uint32_t frame_bytes = 4 + (4 * subbands * channels) / 8 + (audio_bits + 7) / 8;
    const uint32_t kbps = (8 * frame_bytes * rate / (subbands * blocks) + 500) / 1000;
    s_codec_max_kbps = kbps;
    s_sbc_max_bitpool = c.max_bitpool;
}

// Negotiated AAC parameters. The bit rate field is the source's maximum (0 or all ones: not given).
static uint32_t m24_rate(const esp_a2d_cie_m24_t &c)
{
    if (c.samp_freq2 & ESP_A2D_M24_CIE_SF2_96K) return 96000;
    if (c.samp_freq2 & ESP_A2D_M24_CIE_SF2_88K) return 88200;
    if (c.samp_freq2 & ESP_A2D_M24_CIE_SF2_64K) return 64000;
    if (c.samp_freq2 & ESP_A2D_M24_CIE_SF2_48K) return 48000;
    if (c.samp_freq1 & ESP_A2D_M24_CIE_SF1_44K) return 44100;
    if (c.samp_freq1 & ESP_A2D_M24_CIE_SF1_32K) return 32000;
    if (c.samp_freq1 & ESP_A2D_M24_CIE_SF1_24K) return 24000;
    if (c.samp_freq1 & ESP_A2D_M24_CIE_SF1_22K) return 22050;
    if (c.samp_freq1 & ESP_A2D_M24_CIE_SF1_16K) return 16000;
    return 0;
}

static void aac_describe(const esp_a2d_mcc_t *mcc, char *out, size_t size)
{
    const esp_a2d_cie_m24_t &c = mcc->cie.m24_info;
    const char *type = (c.obj_type & ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC)   ? "LC (MPEG-2)"
                       : (c.obj_type & ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC) ? "LC (MPEG-4)"
                       : (c.obj_type & ESP_A2D_M24_CIE_OBJ_TYPE_4_HE_AAC) ? "HE"
                                                                          : "?";
    const uint32_t br = ((uint32_t)c.br1 << 16) | ((uint32_t)c.br2 << 8) | c.br3;
    const uint32_t kbps = (br == 0 || br == 0x7FFFFF) ? 0 : (br + 500) / 1000;
    char max[24] = "";
    if (kbps != 0) snprintf(max, sizeof(max), ", max %" PRIu32 " kb/s", kbps);
    snprintf(out, size, "AAC %s, %s%s%s", type, (c.ch & ESP_A2D_M24_CIE_CH_1) ? "mono" : "stéréo",
             c.vbr ? ", VBR" : ", CBR", max);
    s_codec_max_kbps = kbps;
    s_sbc_max_bitpool = 0;
}

// Rating from the bit rate, per codec. SBC: 328 kb/s = bitpool 53 at 44.1 kHz joint stereo, the "high quality"
// setting of the A2DP spec; 237 kb/s = bitpool 35, its "middle quality"; 450 kb/s and more: SBC XQ class (dual
// channel, high bitpool). AAC: 256 kb/s and more is what Apple and Android send at best (transparent for most
// listeners); 128 kb/s and less is audibly degraded.
static uint8_t quality_of(uint8_t codec, uint32_t kbps, bool vbr)
{
    if (kbps == 0) return BT_QUALITY_UNKNOWN;
    if (codec == BT_CODEC_SBC) {
        return kbps >= 450 ? BT_QUALITY_VERY_HIGH : kbps >= 320 ? BT_QUALITY_HIGH
             : kbps >= 230 ? BT_QUALITY_MEDIUM : BT_QUALITY_LOW;
    }
    if (codec == BT_CODEC_AAC && vbr) {
        // VBR, rated on the peak 1 s window: fdk-aac's top VBR mode (5, PipeWire's and Android's encoder: 96..112
        // kb/s per channel nominal) peaked at 185..230 kb/s in the tests; mode 4 is about 2/3 of that (estimate)
        return kbps >= 180 ? BT_QUALITY_VERY_HIGH : kbps >= 150 ? BT_QUALITY_HIGH
             : kbps >= 110 ? BT_QUALITY_MEDIUM : BT_QUALITY_LOW;
    }
    if (codec == BT_CODEC_AAC) {
        return kbps >= 256 ? BT_QUALITY_VERY_HIGH : kbps >= 192 ? BT_QUALITY_HIGH
             : kbps >= 128 ? BT_QUALITY_MEDIUM : BT_QUALITY_LOW;
    }
    return BT_QUALITY_UNKNOWN;
}

const char *BtAudio_qualityName(uint8_t quality)
{
    switch (quality) {
        case BT_QUALITY_LOW: return "basse";
        case BT_QUALITY_MEDIUM: return "moyenne";
        case BT_QUALITY_HIGH: return "haute";
        case BT_QUALITY_VERY_HIGH: return "très haute";
        default: return "?";
    }
}

static const char *conn_state_str(int state)
{
    switch (state) {
        case ESP_A2D_CONNECTION_STATE_DISCONNECTED: return "déconnecté";
        case ESP_A2D_CONNECTION_STATE_CONNECTING: return "connexion...";
        case ESP_A2D_CONNECTION_STATE_CONNECTED: return "connecté";
        case ESP_A2D_CONNECTION_STATE_DISCONNECTING: return "déconnexion...";
        default: return "?";
    }
}

static uint32_t sbc_rate(const esp_a2d_mcc_t *mcc)
{
    const uint8_t sf = mcc->cie.sbc_info.samp_freq;
    if (sf & ESP_A2D_SBC_CIE_SF_48K) return 48000;
    if (sf & ESP_A2D_SBC_CIE_SF_44K) return 44100;
    if (sf & ESP_A2D_SBC_CIE_SF_32K) return 32000;
    if (sf & ESP_A2D_SBC_CIE_SF_16K) return 16000;
    return 0;
}

// ============================================================================
// Decoder: encoded A2DP frames -> PCM -> AudioOut (bt_dec task, core 0)
// ============================================================================
// The stream configuration, flushes and data go through one queue, so a codec change or a pause is applied
// exactly between the packets it separates. The decoder handle and its buffers belong to the bt_dec task.

typedef enum : uint8_t {
    DEC_DATA,       // buf: encoded frames (freed by the task)
    DEC_CONFIG,     // mcc: new stream configuration (open the decoder, set the output rate)
    DEC_FLUSH,      // Stream suspended: drop the buffered PCM, restart the decoder clean
    DEC_CLOSE,      // Source gone: same, and close the decoder
} dec_msg_type_t;
typedef struct {
    dec_msg_type_t type;
    esp_a2d_audio_buff_t *buf;
    esp_a2d_mcc_t mcc;
} dec_msg_t;

static constexpr int DEC_QUEUE_LEN = 32;          // Packets: about 0.7 s of AAC, 1 s of SBC
static constexpr uint32_t DEC_STACK = 8192;
static constexpr UBaseType_t DEC_PRIORITY = 12;   // Below audio_out (15) and the Bluetooth tasks
static QueueHandle_t s_dec_queue = nullptr;

static esp_audio_dec_handle_t s_dec = nullptr;   // AAC (esp_audio_codec)
static OI_CODEC_SBC_DECODER_CONTEXT s_sbc_ctx;     // SBC (Bluedroid's OI decoder, components/oi_sbc)
static OI_UINT32 s_sbc_data[CODEC_DATA_WORDS(2, SBC_CODEC_FAST_FILTER_BUFFERS)];
static bool s_sbc_open = false;
static int s_sbc_channels = 2;
static esp_a2d_mcc_t s_dec_mcc = {};
static bool s_dec_mcc_valid = false;
static int16_t *s_pcm = nullptr;                  // Decoded PCM, PSRAM, grown on demand
static uint32_t s_pcm_bytes = 0;

// Measurement window (bt_dec task)
static uint64_t s_win_bytes = 0, s_win_samples = 0;
static int64_t s_win_busy_us = 0;

static void dec_post(dec_msg_type_t type, const esp_a2d_mcc_t *mcc = nullptr)
{
    dec_msg_t m = {};
    m.type = type;
    if (mcc != nullptr) m.mcc = *mcc;
    // Control messages wait a little for room: the queue is only full of data for a few ms
    if (s_dec_queue == nullptr || xQueueSend(s_dec_queue, &m, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "Décodeur : message %d perdu (file pleine)", type);
    }
}

// Encoded frames from the stack (A2DP sink data thread). Never blocks.
static void a2d_audio_cb(esp_a2d_conn_hdl_t, esp_a2d_audio_buff_t *buf)
{
    if (buf == nullptr) return;
    if (buf->data == nullptr || buf->data_len == 0 || s_dec_queue == nullptr) {
        esp_a2d_audio_buff_free(buf);
        return;
    }
    dec_msg_t m = {};
    m.type = DEC_DATA;
    m.buf = buf;
    if (xQueueSend(s_dec_queue, &m, 0) != pdTRUE) {
        s_dec_drops = s_dec_drops + 1;
        esp_a2d_audio_buff_free(buf);
    }
}

static uint32_t mcc_rate(const esp_a2d_mcc_t &mcc)
{
    if (mcc.type == ESP_A2D_MCT_SBC) return sbc_rate(&mcc);
    if (mcc.type == ESP_A2D_MCT_M24) return m24_rate(mcc.cie.m24_info);
    return 0;
}

static void dec_close(void)
{
    if (s_dec != nullptr) esp_audio_dec_close(s_dec);
    s_dec = nullptr;
    s_sbc_open = false;
}

static bool dec_open(const esp_a2d_mcc_t &mcc)
{
    dec_close();
    if (mcc.type == ESP_A2D_MCT_SBC) {
        // Bluedroid's OI decoder (components/oi_sbc), as the stack does on its internal codec path
        s_sbc_channels = (mcc.cie.sbc_info.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) ? 1 : 2;
        const OI_STATUS st = OI_CODEC_SBC_DecoderReset(&s_sbc_ctx, s_sbc_data, sizeof(s_sbc_data), s_sbc_channels,
                                                       s_sbc_channels, FALSE, FALSE);
        if (!OI_SUCCESS(st)) {
            ESP_LOGE(TAG, "Ouverture du décodeur SBC : %d", st);
            return false;
        }
        s_sbc_open = true;
        return true;
    }
    if (mcc.type != ESP_A2D_MCT_M24) return false;
    const esp_a2d_cie_m24_t &c = mcc.cie.m24_info;
    esp_aac_dec_cfg_t cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
    cfg.sample_rate = (int32_t)m24_rate(c);
    cfg.channel = (c.ch & ESP_A2D_M24_CIE_CH_1) ? 1 : 2;
    cfg.bits_per_sample = ESP_AUDIO_BIT16;
    cfg.no_adts_header = true;   // A2DP: raw AAC blocks (the stack removed the LATM header)
    cfg.aac_plus_enable = false; // LC only: our endpoint does not offer HE-AAC
    esp_audio_dec_cfg_t dec_cfg = {ESP_AUDIO_TYPE_AAC, &cfg, sizeof(cfg)};
    esp_aac_dec_register();
    const esp_audio_err_t err = esp_audio_dec_open(&dec_cfg, &s_dec);
    if (err != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Ouverture du décodeur AAC : %d", err);
        s_dec = nullptr;
        return false;
    }
    return true;
}

static bool pcm_reserve(uint32_t bytes)
{
    if (bytes <= s_pcm_bytes) return true;
    void *p = heap_caps_realloc(s_pcm, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr) return false;
    s_pcm = (int16_t *)p;
    s_pcm_bytes = bytes;
    return true;
}

static void dec_window_reset(void)
{
    s_win_bytes = 0;
    s_win_samples = 0;
    s_win_busy_us = 0;
    s_stream_kbps = 0;
    s_stream_peak_kbps = 0;
    s_sbc_bitpool = 0;
    s_dec_load = 0;
}

static void dec_error(int code, uint32_t len)
{
    s_dec_errors = s_dec_errors + 1;
    if (s_dec_errors.load() <= 5) ESP_LOGW(TAG, "Décodage : erreur %d (paquet de %" PRIu32 " octets)", code, len);
}

// PCM decoded at the start of s_pcm -> stereo -> AudioOut. Returns the stereo frames written.
static uint32_t pcm_out(uint32_t bytes, int channels)
{
    if (bytes == 0) return 0;
    if (channels == 1) {
        // Mono: duplicate each sample on both channels, from the end (in place; s_pcm has room for twice the bytes)
        for (uint32_t i = bytes / 2; i-- > 0;) {
            s_pcm[2 * i] = s_pcm[i];
            s_pcm[2 * i + 1] = s_pcm[i];
        }
        bytes *= 2;
    }
    AudioOut_write(s_pcm, bytes);
    return bytes / 4;
}

// SBC: the frames of one media packet (buf->number_frame, from the media payload header)
static uint32_t dec_sbc(const esp_a2d_audio_buff_t *buf)
{
    // SBC frame header: sync 0x9C, then sampling / blocks / mode / allocation / subbands, then the bitpool
    if (buf->data_len >= 3 && buf->data[0] == 0x9C) s_sbc_bitpool = buf->data[2];
    const OI_BYTE *p = buf->data;
    OI_UINT32 left = buf->data_len;
    const uint32_t room = s_pcm_bytes / 2;   // Half: room to expand mono to stereo in place
    uint32_t used = 0;
    const int64_t t0 = esp_timer_get_time();
    for (int n = 0; n < buf->number_frame && left != 0; n++) {
        OI_UINT32 bytes = room - used;
        const OI_STATUS st = OI_CODEC_SBC_DecodeFrame(&s_sbc_ctx, &p, &left, s_pcm + used / 2, &bytes);
        if (!OI_SUCCESS(st)) {
            dec_error(st, buf->data_len);
            break;
        }
        used += bytes;
    }
    s_win_busy_us += esp_timer_get_time() - t0;   // Decoder only (wall time: includes preemption)
    return pcm_out(used, s_sbc_channels);
}

// AAC: one raw AAC block per packet (the stack removed the LATM header)
static uint32_t dec_aac(const esp_a2d_audio_buff_t *buf)
{
    esp_audio_dec_in_raw_t in = {};
    in.buffer = buf->data;
    in.len = buf->data_len;
    uint32_t frames = 0;
    while (in.len > 0) {
        esp_audio_dec_out_frame_t out = {};
        out.buffer = (uint8_t *)s_pcm;
        out.len = s_pcm_bytes / 2;   // Half: room to expand mono to stereo in place
        const int64_t t0 = esp_timer_get_time();
        const esp_audio_err_t err = esp_audio_dec_process(s_dec, &in, &out);
        s_win_busy_us += esp_timer_get_time() - t0;
        if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            if (out.needed_size == 0 || !pcm_reserve(out.needed_size * 2)) break;
            continue;
        }
        if (err != ESP_AUDIO_ERR_OK) {
            dec_error(err, buf->data_len);
            break;
        }
        if (out.decoded_size != 0) {
            esp_audio_dec_info_t info = {};
            esp_audio_dec_get_info(s_dec, &info);
            frames += pcm_out(out.decoded_size, info.channel);
        }
        if (in.consumed == 0) break;
        in.buffer += in.consumed;
        in.len -= in.consumed;
    }
    return frames;
}

static void dec_data(const esp_a2d_audio_buff_t *buf)
{
    uint32_t frames_out;   // Stereo sample frames written
    if (s_sbc_open) frames_out = dec_sbc(buf);
    else if (s_dec != nullptr) frames_out = dec_aac(buf);
    else return;
    s_dec_frames = s_dec_frames + 1;

    // Bit rate on the encoded payload against the audio it carries (independent of the arrival jitter), and the
    // decoding load, over about one second of audio
    const uint32_t rate = s_rate.load();
    s_win_bytes += buf->data_len;
    s_win_samples += frames_out;
    if (rate != 0 && s_win_samples >= rate) {
        const uint32_t kbps = (uint32_t)((s_win_bytes * 8 * rate / s_win_samples + 500) / 1000);
        s_stream_kbps = kbps;
        if (kbps > s_stream_peak_kbps.load()) s_stream_peak_kbps = kbps;
        const int64_t audio_us = (int64_t)(s_win_samples * 1000000 / rate);
        s_dec_load = (uint8_t)(s_win_busy_us * 100 / audio_us);
        s_win_bytes = 0;
        s_win_samples = 0;
        s_win_busy_us = 0;
    }
}

static void bt_dec_task(void *)
{
    pcm_reserve(16384);   // One AAC frame (1024 x 2 x 2 bytes) or a packet of SBC frames, x 2 for mono expansion
    for (;;) {
        dec_msg_t m;
        xQueueReceive(s_dec_queue, &m, portMAX_DELAY);
        switch (m.type) {
            case DEC_DATA:
                dec_data(m.buf);
                esp_a2d_audio_buff_free(m.buf);
                break;
            case DEC_CONFIG: {
                s_dec_mcc = m.mcc;
                s_dec_mcc_valid = dec_open(m.mcc);
                s_dec_frames = 0;
                s_dec_errors = 0;
                dec_window_reset();
                const uint32_t rate = mcc_rate(m.mcc);
                if (rate != 0) AudioOut_setSampleRate(rate);
                ESP_LOGI(TAG, "Décodeur %s prêt, %" PRIu32 " Hz (SRAM interne libre : %u Ko)",
                         m.mcc.type == ESP_A2D_MCT_SBC ? "SBC" : "AAC", rate,
                         (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
                break;
            }
            case DEC_FLUSH:
                AudioOut_flush();
                if (s_dec_mcc_valid) dec_open(s_dec_mcc);   // No decoder history across the pause
                dec_window_reset();
                break;
            case DEC_CLOSE:
                AudioOut_flush();
                dec_close();
                s_dec_mcc_valid = false;
                dec_window_reset();
                break;
        }
    }
}

// Our stream endpoints, registered when the A2DP sink is ready (bt_app task). The lower SEID is preferred when
// we start the stream configuration; a phone that starts it picks its own codec among ours (Android, iOS: AAC
// first). AAC: LC only (MPEG-2 and MPEG-4): HE-AAC trades quality for bit rate. Rates up to 48 kHz (the rates
// AudioOut and A2DP sources use). SBC: everything the A2DP spec allows, bitpool up to 250 (SBC XQ sources).
static void register_seps(void)
{
    esp_a2d_mcc_t aac = {};
    aac.type = ESP_A2D_MCT_M24;
    aac.cie.m24_info.drc = ESP_A2D_M24_CIE_DRC_NS;
    aac.cie.m24_info.obj_type = ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC | ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC;
    aac.cie.m24_info.samp_freq1 = ESP_A2D_M24_CIE_SF1_32K | ESP_A2D_M24_CIE_SF1_44K;
    aac.cie.m24_info.samp_freq2 = ESP_A2D_M24_CIE_SF2_48K;
    aac.cie.m24_info.ch = ESP_A2D_M24_CIE_CH_1 | ESP_A2D_M24_CIE_CH_2;
    aac.cie.m24_info.vbr = ESP_A2D_M24_CIE_VBR_SUPPORT;
    aac.cie.m24_info.br1 = ESP_A2D_M24_CIE_BR1_MSK;   // Maximum bit rate: not limited
    aac.cie.m24_info.br2 = ESP_A2D_M24_CIE_BR2_MSK;
    aac.cie.m24_info.br3 = ESP_A2D_M24_CIE_BR3_MSK;
    esp_err_t err = esp_a2d_sink_register_stream_endpoint(0, &aac);
    if (err != ESP_OK) ESP_LOGE(TAG, "Point de terminaison AAC : %s", esp_err_to_name(err));

    esp_a2d_mcc_t sbc = {};
    sbc.type = ESP_A2D_MCT_SBC;
    sbc.cie.sbc_info.samp_freq = ESP_A2D_SBC_CIE_SF_16K | ESP_A2D_SBC_CIE_SF_32K | ESP_A2D_SBC_CIE_SF_44K |
                                 ESP_A2D_SBC_CIE_SF_48K;
    sbc.cie.sbc_info.ch_mode = ESP_A2D_SBC_CIE_CH_MODE_MONO | ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL |
                               ESP_A2D_SBC_CIE_CH_MODE_STEREO | ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO;
    sbc.cie.sbc_info.block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_4 | ESP_A2D_SBC_CIE_BLOCK_LEN_8 |
                                 ESP_A2D_SBC_CIE_BLOCK_LEN_12 | ESP_A2D_SBC_CIE_BLOCK_LEN_16;
    sbc.cie.sbc_info.num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_4 | ESP_A2D_SBC_CIE_NUM_SUBBANDS_8;
    sbc.cie.sbc_info.alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR | ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS;
    sbc.cie.sbc_info.min_bitpool = 2;
    sbc.cie.sbc_info.max_bitpool = 250;
    err = esp_a2d_sink_register_stream_endpoint(1, &sbc);
    if (err != ESP_OK) ESP_LOGE(TAG, "Point de terminaison SBC : %s", esp_err_to_name(err));
}

// ============================================================================
// Bluedroid callbacks (BTC task)
// ============================================================================

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
        case ESP_BT_GAP_AUTH_CMPL_EVT:
            if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
                ESP_LOGI(TAG, "Appairé avec \"%s\"", (const char *)param->auth_cmpl.device_name);
            } else {
                ESP_LOGW(TAG, "Échec de l'appairage : %d", param->auth_cmpl.stat);
            }
            break;
        case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
            if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
                set_text(s_peer_name, sizeof(s_peer_name), (const char *)param->read_rmt_name.rmt_name);
                ESP_LOGI(TAG, "Source : \"%s\"", s_peer_name);
            }
            break;
        case ESP_BT_GAP_READ_RSSI_DELTA_EVT:
            if (param->read_rssi_delta.stat == ESP_BT_STATUS_SUCCESS) {
                s_rssi = param->read_rssi_delta.rssi_delta;
                s_rssi_valid = true;
                s_rssi_ok++;
            } else {
                s_rssi_valid = false;
                s_rssi_failed++;
                if (!s_rssi_failed_logged.exchange(true)) {
                    ESP_LOGW(TAG, "Lecture du RSSI refusée : %d", param->read_rssi_delta.stat);
                }
            }
            break;
        case ESP_BT_GAP_CFM_REQ_EVT:   // Not expected with IO capability "none"; accepted like Just Works
            esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
            break;
        default:
            break;
    }
}

static void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    switch (event) {
        case ESP_A2D_CONNECTION_STATE_EVT: {
            const int state = param->conn_stat.state;
            const uint8_t *bda = param->conn_stat.remote_bda;
            s_conn_state = state;
            ESP_LOGI(TAG, "A2DP %s [%02x:%02x:%02x:%02x:%02x:%02x]", conn_state_str(state), bda[0], bda[1], bda[2],
                     bda[3], bda[4], bda[5]);
            if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
                memcpy(s_peer, bda, sizeof(s_peer));
                s_a2d_hdl = param->conn_stat.conn_hdl;
                set_text(s_peer_name, sizeof(s_peer_name), "");
                esp_bt_gap_read_remote_name(s_peer);   // Answer: ESP_BT_GAP_READ_REMOTE_NAME_EVT
                // One source at a time: hidden while it is connected
                esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            } else if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
                s_audio_state = ESP_A2D_AUDIO_STATE_SUSPEND;
                s_rate = 0;
                s_rssi_valid = false;
                set_text(s_codec, sizeof(s_codec), "");
                set_text(s_codec_short, sizeof(s_codec_short), "");
                s_codec_type = BT_CODEC_NONE;
                s_codec_max_kbps = 0;
                s_sbc_max_bitpool = 0;
                clear_track();
                dec_post(DEC_CLOSE);
                esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
            }
            break;
        }
        case ESP_A2D_AUDIO_STATE_EVT:
            s_audio_state = param->audio_stat.state;
            if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
                ESP_LOGI(TAG, "Lecture démarrée");
                post(REQ_CT_PLAY_STATUS);
            } else {
                ESP_LOGI(TAG, "Lecture suspendue");
                dec_post(DEC_FLUSH);
            }
            break;
        case ESP_A2D_AUDIO_CFG_EVT: {
            const esp_a2d_mcc_t *mcc = &param->audio_cfg.mcc;
            char codec[96];
            if (mcc->type == ESP_A2D_MCT_SBC) {
                sbc_describe(mcc, codec, sizeof(codec));
                s_codec_type = BT_CODEC_SBC;
            } else if (mcc->type == ESP_A2D_MCT_M24) {
                aac_describe(mcc, codec, sizeof(codec));
                s_codec_type = BT_CODEC_AAC;
                s_aac_vbr = mcc->cie.m24_info.vbr != 0;
                set_text(s_codec_short, sizeof(s_codec_short),
                         mcc->cie.m24_info.vbr ? "AAC LC VBR" : "AAC LC");
            } else {
                ESP_LOGW(TAG, "Codec A2DP %d non géré", mcc->type);
                set_text(s_codec, sizeof(s_codec), "codec non géré");
                s_codec_type = BT_CODEC_NONE;
                s_codec_max_kbps = 0;
                break;
            }
            set_text(s_codec, sizeof(s_codec), codec);
            const uint32_t rate = mcc_rate(*mcc);
            ESP_LOGI(TAG, "Flux %s, %" PRIu32 " Hz", codec, rate);
            s_rate = rate;
            dec_post(DEC_CONFIG, mcc);   // The decoder task sets the output rate, in order with the data
            post(REQ_SET_DELAY, rate);
            break;
        }
        case ESP_A2D_PROF_STATE_EVT:
            ESP_LOGI(TAG, "Profil A2DP %s",
                     param->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS ? "prêt" : "arrêté");
            if (param->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS) {
                post(REQ_REGISTER_SEPS);
                post(REQ_SET_DELAY, 44100);
            } else {
                s_a2d_deinit_done = true;
            }
            break;
        case ESP_A2D_SNK_SET_DELAY_VALUE_EVT:
            ESP_LOGI(TAG, "Retard annoncé à la source : %u ms%s", param->a2d_set_delay_value_stat.delay_value / 10,
                     param->a2d_set_delay_value_stat.set_state == ESP_A2D_SET_SUCCESS ? "" : " (refusé)");
            break;
        case ESP_A2D_SNK_PSC_CFG_EVT:
            ESP_LOGI(TAG, "Annonce du retard %s par la source",
                     (param->a2d_psc_cfg_stat.psc_mask & ESP_A2D_PSC_DELAY_RPT) ? "acceptée" : "non prise en charge");
            break;
        case ESP_A2D_SEP_REG_STATE_EVT:
            if (param->a2d_sep_reg_stat.reg_state == ESP_A2D_SEP_REG_SUCCESS) {
                ESP_LOGI(TAG, "Point de terminaison %u enregistré", param->a2d_sep_reg_stat.seid);
            } else {
                ESP_LOGE(TAG, "Point de terminaison %u refusé : %d", param->a2d_sep_reg_stat.seid,
                         param->a2d_sep_reg_stat.reg_state);
            }
            break;
        default:
            break;
    }
}

// AVRCP controller: metadata and play status of the phone's player
static void avrc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    switch (event) {
        case ESP_AVRC_CT_CONNECTION_STATE_EVT:
            s_avrc_ct = param->conn_stat.connected;
            if (param->conn_stat.connected) {
                s_ct_hdl = param->conn_stat.conn_hdl;
                post(REQ_CT_CONNECTED);
            } else {
                s_ct_hdl = ESP_AVRC_INVALID_CONN_HDL;
                s_peer_rn_cap.bits = 0;
                clear_track();
                s_ca_supported = false;
                s_ca_connected = false;
                post(REQ_CA_RESET);
            }
            ESP_LOGI(TAG, "AVRCP contrôleur %s", param->conn_stat.connected ? "connecté" : "déconnecté");
            break;
        case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT:
            s_peer_rn_cap = param->get_rn_caps_rsp.evt_set;
            post(REQ_CT_REGISTER, ESP_AVRC_RN_TRACK_CHANGE);
            post(REQ_CT_REGISTER, ESP_AVRC_RN_PLAY_STATUS_CHANGE);
            post(REQ_CT_METADATA);
            post(REQ_CT_PLAY_STATUS);
            break;
        case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
            // A notification is one-shot: register again for the next change
            switch (param->change_ntf.event_id) {
                case ESP_AVRC_RN_TRACK_CHANGE:
                    post(REQ_CT_REGISTER, ESP_AVRC_RN_TRACK_CHANGE);
                    post(REQ_CT_METADATA);
                    post(REQ_CT_PLAY_STATUS);
                    break;
                case ESP_AVRC_RN_PLAY_STATUS_CHANGE:
                    post(REQ_CT_REGISTER, ESP_AVRC_RN_PLAY_STATUS_CHANGE);
                    post(REQ_CT_PLAY_STATUS);
                    break;
                default:
                    break;
            }
            break;
        case ESP_AVRC_CT_METADATA_RSP_EVT: {
            // attr_text is not terminated and only valid during the callback
            char text[96];
            const int n = param->meta_rsp.attr_length < (int)sizeof(text) - 1 ? param->meta_rsp.attr_length
                                                                               : (int)sizeof(text) - 1;
            if (param->meta_rsp.attr_text == nullptr || n < 0) break;
            memcpy(text, param->meta_rsp.attr_text, n);
            text[n] = 0;
            switch (param->meta_rsp.attr_id) {
                case ESP_AVRC_MD_ATTR_TITLE: set_text(s_title, sizeof(s_title), text); break;
                case ESP_AVRC_MD_ATTR_ARTIST: set_text(s_artist, sizeof(s_artist), text); break;
                case ESP_AVRC_MD_ATTR_ALBUM: set_text(s_album, sizeof(s_album), text); break;
                case ESP_AVRC_MD_ATTR_COVER_ART: {
                    // Image handle: 7 decimal digits (BIP); empty: the track has no cover
                    uint32_t h = 0;
                    bool digits = n == 7;
                    for (int i = 0; i < n && digits; i++) {
                        digits = text[i] >= '0' && text[i] <= '9';
                        h = h * 10 + (uint32_t)(text[i] - '0');
                    }
                    if (n == 0) post(REQ_CA_HANDLE, 0);
                    else if (digits) post(REQ_CA_HANDLE, h + 1);   // + 1: handle "0000000" is valid, 0 means none
                    else ESP_LOGW(TAG, "Pochette : identifiant d'image \"%s\" non géré", text);
                    break;
                }
                default: break;
            }
            break;
        }
        case ESP_AVRC_CT_REMOTE_FEATURES_EVT:
            ESP_LOGI(TAG, "AVRCP de la source : fonctions 0x%" PRIx32 ", cible 0x%x%s", param->rmt_feats.feat_mask,
                     param->rmt_feats.tg_feat_flag,
                     (param->rmt_feats.tg_feat_flag & ESP_AVRC_FEAT_FLAG_TG_COVER_ART) ? ", pochettes" : "");
            s_ca_supported = (param->rmt_feats.tg_feat_flag & ESP_AVRC_FEAT_FLAG_TG_COVER_ART) != 0;
            if (s_ca_supported.load() && !s_ca_connected.load()) post(REQ_CA_CONNECT);
            break;
        case ESP_AVRC_CT_COVER_ART_STATE_EVT:
            if (param->cover_art_state.state == ESP_AVRC_COVER_ART_CONNECTED) {
                ESP_LOGI(TAG, "Pochettes : connexion ouverte");
                s_ca_connected = true;
                post(REQ_CT_METADATA);   // Again, with the image handle this time
            } else {
                ESP_LOGI(TAG, "Pochettes : connexion fermée (%d)", param->cover_art_state.reason);
                s_ca_connected = false;
                post(REQ_CA_RESET);
            }
            break;
        case ESP_AVRC_CT_COVER_ART_DATA_EVT:
            // The data is only valid during the callback: copied here (BTC task), decoded by the bt_app task
            if (param->cover_art_data.status != ESP_BT_STATUS_SUCCESS) {
                post(REQ_CA_FAILED);
                break;
            }
            CoverArt_append(param->cover_art_data.p_data, param->cover_art_data.data_len);
            if (param->cover_art_data.final) post(REQ_CA_DECODE);
            break;
        case ESP_AVRC_CT_PLAY_STATUS_RSP_EVT:
            s_track_length = param->play_status_rsp.song_length;
            s_track_pos_tick = xTaskGetTickCount();
            s_track_pos = param->play_status_rsp.song_position;
            s_player_playing = param->play_status_rsp.play_status == ESP_AVRC_PLAYBACK_PLAYING;
            break;
        default:
            break;
    }
}

// AVRCP target: the phone sets our volume (absolute volume)
static void avrc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    switch (event) {
        case ESP_AVRC_TG_CONNECTION_STATE_EVT:
            if (param->conn_stat.connected) {
                s_tg_hdl = param->conn_stat.conn_hdl;
            } else {
                s_tg_hdl = ESP_AVRC_INVALID_CONN_HDL;
                s_abs_volume = false;
                s_vol_ntf_registered = false;
            }
            break;
        case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT:
            s_abs_volume = true;
            AudioOut_setVolume(param->set_abs_vol.volume);
            ESP_LOGI(TAG, "Volume : %u / 127", param->set_abs_vol.volume);
            break;
        case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
            if (param->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
                s_abs_volume = true;
                s_vol_ntf_registered = true;
                post(REQ_TG_VOLUME_INTERIM);
            }
            break;
        default:
            break;
    }
}

// ============================================================================
// Received signal in dBm, read inside the controller (undocumented internals)
// ============================================================================
// The standard HCI Read RSSI of BR/EDR only gives the gap to the controller's golden receive range, which on the
// S31 is -56..-30 dBm (wide: 0 most of the time, the phone's power control keeps it there), and the dBm vendor
// command is refused. The S31 BR/EDR controller is closed source; read from its disassembly (libbredr_app.a,
// IDF c5e7775671, 2026-12-11):
// - r_olc_acl_rx_listener_register(node) adds a listener {next, callback(link_id, rx descriptor)} to the ACL
//   receive path; the controller's own power control is one of them (r_olc_acl_pwr_ctrl_listener).
// - In the rx descriptor, byte 6 bit 0 and byte 10 != 0 mark a packet with a valid RSSI, byte 7 is that RSSI in
//   dBm (int8). Measured: -42..-51 dBm with the phone about 1 m away, about 65 packets a second while playing.
// - g_olc_acl_env (pointer): environment of ACL link n at offset 52 + 4 n; at offset 16 of it the power-control
//   block {int16 rssi_sum, uint8 flags (bit 0: enabled), uint8 count, int8 gap}; r_olc_pwr_ctrl_cfg_get():
//   {golden min dBm, golden max dBm, ?, packets averaged - 1}; olc_acl_tx_power_read(link, 0 / 1 / 2): our
//   current / min / max TX power in dBm.
// Valid for this controller build only: re-check the disassembly after an IDF update (see CLAUDE.md).
extern "C" {
struct ctrl_listener_t {
    ctrl_listener_t *next;
    void (*cb)(uint8_t link_id, const uint8_t *desc);
};
int r_olc_acl_rx_listener_register(ctrl_listener_t *node);
extern void *g_olc_acl_env;
const int8_t *r_olc_pwr_ctrl_cfg_get(void);
int8_t olc_acl_tx_power_read(uint8_t link_id, uint8_t type);
}

// Running totals written by the controller's receive path; read as differences by the bt_app task
static volatile uint32_t s_probe_n = 0;
static volatile uint32_t s_probe_sum = 0;   // Sum of (RSSI + 128), always positive; wraps, read as differences
static bool s_probe_on = false;
static std::atomic<int> s_rssi_dbm{0};
static std::atomic<bool> s_rssi_dbm_valid{false};
static std::atomic<uint32_t> s_rssi_pkts{0};   // Packets with an RSSI in the last window

static void IRAM_ATTR rx_probe(uint8_t link_id, const uint8_t *d)
{
    if ((d[6] & 1) == 0 || d[10] == 0) return;
    s_probe_sum = s_probe_sum + (uint32_t)((int)(int8_t)d[7] + 128);
    s_probe_n = s_probe_n + 1;
}
static ctrl_listener_t s_probe_node = {nullptr, rx_probe};

static void probe_install(void)
{
    s_probe_on = r_olc_acl_rx_listener_register(&s_probe_node) != 0;
    if (!s_probe_on) ESP_LOGW(TAG, "Sonde RSSI refusée par le contrôleur : signal en dBm indisponible");
}

// Every RSSI_PERIOD_MS (bt_app task): mean RSSI of the packets received since the last call
static void probe_window(bool connected)
{
    static uint32_t last_n = 0, last_sum = 0, empty = 0;
    const uint32_t n = s_probe_n, sum = s_probe_sum;
    const uint32_t dn = n - last_n, dsum = sum - last_sum;
    last_n = n;
    last_sum = sum;
    s_rssi_pkts = dn;
    if (!connected) {
        s_rssi_dbm_valid = false;
        return;
    }
    if (dn == 0) {
        // No packet with an RSSI (link idle): keep the last value for 1 s
        if (++empty >= 1000 / RSSI_PERIOD_MS) s_rssi_dbm_valid = false;
        return;
    }
    empty = 0;
    s_rssi_dbm = (int)((dsum + dn / 2) / dn) - 128;
    s_rssi_dbm_valid = true;
}

static uint8_t *ctrl_link_env(uint8_t link_id)
{
    if (g_olc_acl_env == nullptr || link_id > 6) return nullptr;
    return *(uint8_t **)((uint8_t *)g_olc_acl_env + 52 + 4 * link_id);
}

void BtAudio_ctrlDiag(void)
{
    if (!s_ready) {
        printf("Bluetooth non démarré\n");
        return;
    }
    const int8_t *cfg = r_olc_pwr_ctrl_cfg_get();
    if (cfg != nullptr) {
        console_row("Plage idéale", "%d à %d dBm (contrôleur, moyenne sur %u paquets)", cfg[0], cfg[1],
                    (unsigned)(uint8_t)cfg[3] + 1);
    }
    console_row("Sonde RSSI", "%s", s_probe_on ? "installée" : "refusée");
    if (s_rssi_dbm_valid.load()) {
        console_row("RSSI", "%d dBm (%" PRIu32 " paquets / %" PRIu32 " ms)", s_rssi_dbm.load(), s_rssi_pkts.load(),
                    RSSI_PERIOD_MS);
    }
    if (s_conn_state.load() != ESP_A2D_CONNECTION_STATE_CONNECTED) return;
    // Link 0: the only ACL link while one source is connected (the controller allocates from 0)
    uint8_t *link = ctrl_link_env(0);
    if (link == nullptr) return;
    const uint8_t *pc = *(uint8_t **)(link + 16);
    if (pc != nullptr) {
        console_row("Contrôle puissance", "%s, écart %+d dB", (pc[2] & 1) ? "actif" : "inactif", (int8_t)pc[4]);
    }
    console_row("Émission actuelle", "%d dBm (plage %d à %d)", olc_acl_tx_power_read(0, 0),
                olc_acl_tx_power_read(0, 1), olc_acl_tx_power_read(0, 2));
}

// ============================================================================
// bt_app task: commands to the stack, RSSI and play-status polling
// ============================================================================

static uint8_t next_tl(void)
{
    static uint8_t tl = 0;
    tl = (tl + 1) % (ESP_USER_AVRC_TRANS_LABEL_MAX + 1);
    return tl;
}

// Cover art: fetch the linked thumbnail of an image handle (bt_app task). The data comes in the BTC task.
static void ca_get(uint32_t handle_plus_1)
{
    char h[12];
    snprintf(h, sizeof(h), "%07" PRIu32, (handle_plus_1 - 1) % 10000000);
    s_ca_last = handle_plus_1;
    CoverArt_begin();
    const esp_err_t err = esp_avrc_ct_cover_art_get_linked_thumbnail((uint8_t *)h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Pochette %s : demande refusée (%s)", h, esp_err_to_name(err));
        CoverArt_clear();
        return;
    }
    s_ca_getting = true;
    s_ca_get_tick = xTaskGetTickCount();
}

// Transfer over (decoded, failed or timed out): the handle that came meanwhile, if any
static void ca_next(void)
{
    s_ca_getting = false;
    const uint32_t next = s_ca_pending;
    s_ca_pending = 0;
    if (next != 0 && next != s_ca_last) ca_get(next);
}

static void handle(const req_t &r)
{
    const esp_avrc_conn_hdl_t ct = s_ct_hdl;
    switch (r.type) {
        case REQ_CT_CONNECTED:
            if (ct != ESP_AVRC_INVALID_CONN_HDL) esp_avrc_ct_send_get_rn_capabilities_cmd_by_handle(ct, next_tl());
            break;
        case REQ_CT_REGISTER:
            if (ct != ESP_AVRC_INVALID_CONN_HDL &&
                esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_TEST, &s_peer_rn_cap, (esp_avrc_rn_event_ids_t)r.param)) {
                esp_avrc_ct_send_register_notification_cmd_by_handle(ct, next_tl(), (uint8_t)r.param, 0);
            }
            break;
        case REQ_CT_METADATA:
            if (ct != ESP_AVRC_INVALID_CONN_HDL) {
                uint8_t attrs = ESP_AVRC_MD_ATTR_TITLE | ESP_AVRC_MD_ATTR_ARTIST | ESP_AVRC_MD_ATTR_ALBUM;
                if (s_ca_connected.load()) {
                    attrs |= ESP_AVRC_MD_ATTR_COVER_ART;
                    s_ca_waiting = true;   // No handle within CA_HANDLE_WAIT_MS: this track has no cover
                    s_ca_wait_tick = xTaskGetTickCount();
                }
                esp_avrc_ct_send_metadata_cmd_by_handle(ct, next_tl(), attrs);
            }
            break;
        case REQ_CT_PLAY_STATUS:
            if (ct != ESP_AVRC_INVALID_CONN_HDL) esp_avrc_ct_send_get_play_status_cmd_by_handle(ct, next_tl());
            break;
        case REQ_TG_VOLUME_INTERIM: {
            esp_avrc_rn_param_t rn = {};
            rn.volume = AudioOut_getVolume();
            if (s_tg_hdl != ESP_AVRC_INVALID_CONN_HDL) {
                esp_avrc_tg_send_rn_rsp_by_handle(s_tg_hdl, ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM, &rn);
            }
            break;
        }
        case REQ_REGISTER_SEPS:
            register_seps();
            break;
        case REQ_SET_DELAY:
            esp_a2d_sink_set_delay_value((uint16_t)(AudioOut_latencyMs(r.param) * 10));
            break;
        case REQ_CT_PASSTHROUGH:
            if (ct != ESP_AVRC_INVALID_CONN_HDL) {
                esp_avrc_ct_send_passthrough_cmd_by_handle(ct, next_tl(), (uint8_t)r.param, ESP_AVRC_PT_CMD_STATE_PRESSED);
                esp_avrc_ct_send_passthrough_cmd_by_handle(ct, next_tl(), (uint8_t)r.param, ESP_AVRC_PT_CMD_STATE_RELEASED);
            }
            break;
        case REQ_CA_CONNECT:
            if (!s_ca_connected.load()) {
                const esp_err_t err = esp_avrc_ct_cover_art_connect(ESP_AVRC_CA_MTU_MAX);
                if (err != ESP_OK) ESP_LOGW(TAG, "Pochettes : connexion refusée (%s)", esp_err_to_name(err));
            }
            break;
        case REQ_CA_HANDLE:
            s_ca_waiting = false;
            if (r.param == 0) {
                s_ca_last = 0;
                if (!s_ca_getting) CoverArt_clear();
            } else if (s_ca_getting) {
                if (r.param != s_ca_last) s_ca_pending = r.param;
            } else if (r.param != s_ca_last) {
                ca_get(r.param);
            }
            break;
        case REQ_CA_DECODE:
            if (s_ca_getting) {
                CoverArt_decode();
                if (s_ca_last == 0) CoverArt_clear();   // "No cover" came during the transfer
                ca_next();
            }
            break;
        case REQ_CA_FAILED:
            if (s_ca_getting) {
                ESP_LOGW(TAG, "Pochette : transfert échoué");
                CoverArt_clear();
                ca_next();
            }
            break;
        case REQ_CA_RESET:
            s_ca_getting = false;
            s_ca_waiting = false;
            s_ca_last = 0;
            s_ca_pending = 0;
            CoverArt_clear();
            break;
        case REQ_TG_VOLUME_CHANGED:
            // A notification is one-shot: the phone registers again after our CHANGED answer
            if (s_tg_hdl != ESP_AVRC_INVALID_CONN_HDL && s_vol_ntf_registered.exchange(false)) {
                esp_avrc_rn_param_t rn = {};
                rn.volume = AudioOut_getVolume();
                esp_avrc_tg_send_rn_rsp_by_handle(s_tg_hdl, ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_CHANGED, &rn);
            }
            break;
    }
}

static void bt_app_task(void *)
{
    TickType_t last_status = xTaskGetTickCount();
    for (;;) {
        req_t r;
        if (xQueueReceive(s_req_queue, &r, pdMS_TO_TICKS(RSSI_PERIOD_MS)) == pdTRUE) {
            handle(r);
            continue;
        }
        // Every RSSI_PERIOD_MS without a request
        const TickType_t now = xTaskGetTickCount();
        if (s_ca_waiting && now - s_ca_wait_tick >= pdMS_TO_TICKS(CA_HANDLE_WAIT_MS)) {
            s_ca_waiting = false;   // The phone gave no image handle: no cover for this track
            s_ca_last = 0;
            if (!s_ca_getting) CoverArt_clear();
        }
        if (s_ca_getting && now - s_ca_get_tick >= pdMS_TO_TICKS(CA_GET_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "Pochette : pas de réponse");
            CoverArt_clear();
            ca_next();
        }
        const bool connected = s_conn_state.load() == ESP_A2D_CONNECTION_STATE_CONNECTED;
        probe_window(connected);
        if (!connected || !s_ready) continue;
        esp_bt_gap_read_rssi_delta(s_peer);   // Answer: ESP_BT_GAP_READ_RSSI_DELTA_EVT
        if (s_audio_state.load() == ESP_A2D_AUDIO_STATE_STARTED &&
            xTaskGetTickCount() - last_status >= pdMS_TO_TICKS(PLAY_STATUS_PERIOD_MS)) {
            last_status = xTaskGetTickCount();
            handle({REQ_CT_PLAY_STATUS, 0});
        }
    }
}

// ============================================================================
// API
// ============================================================================

static void log_sram(const char *when)
{
    ESP_LOGI(TAG, "SRAM interne %s Bluetooth : %u Ko libres (DMA %u Ko, plus grand bloc %u Ko)", when,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) / 1024));
}

// bt_dec and bt_app stacks in PSRAM (12 KB of internal SRAM spared). Allowed because neither task writes to the
// flash: a flash write from a task whose stack is in PSRAM asserts (esp_cache_utils.c). Bluedroid stores the pairing
// keys from its own BTC task. audio_out keeps an internal stack (it feeds the I2S).
static constexpr UBaseType_t TASK_STACK_CAPS = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;

esp_err_t BtAudio_init(void)
{
    if (s_ready) return ESP_OK;
    log_sram("avant");

    // Classic only: give the BLE controller memory back to the heap (once: it cannot be taken back)
    static bool ble_released = false;
    esp_err_t err = ESP_OK;
    if (!ble_released) {
        ble_released = true;
        err = esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
        if (err != ESP_OK) ESP_LOGW(TAG, "Libération de la mémoire BLE : %s", esp_err_to_name(err));
    }

    // The S31 default controller configuration leaves the LE / BR/EDR members it does not set to zero, which is
    // fine in C but a -Wmissing-field-initializers error in C++
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    esp_bt_controller_config_t ctrl_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
#pragma GCC diagnostic pop
    if ((err = esp_bt_controller_init(&ctrl_cfg)) != ESP_OK) goto fail;
    if ((err = esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT)) != ESP_OK) goto fail;

    {
        esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
        if ((err = esp_bluedroid_init_with_cfg(&bd_cfg)) != ESP_OK) goto fail;
    }
    if ((err = esp_bluedroid_enable()) != ESP_OK) goto fail;

    {
        // Secure Simple Pairing without display nor keyboard: "Just Works"
        esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
        esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap));
        // Legacy pairing (old sources without SSP): no fixed PIN, the source asks the user for one
        esp_bt_pin_code_t pin = {0};
        esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_VARIABLE, 0, pin);
    }

    esp_bt_gap_set_device_name(CONFIG_AUDIO_BT_DEVICE_NAME);
    {
        // Class of Device: Audio/Video, HiFi audio device, services Rendering + Audio: a speaker for the phone
        esp_bt_cod_t cod = {};
        cod.major = ESP_BT_COD_MAJOR_DEV_AV;
        cod.minor = 0x0A;   // Audio/Video minor class "HiFi Audio Device" (Bluetooth Assigned Numbers)
        cod.service = ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO;
        const esp_err_t cod_err = esp_bt_gap_set_cod(cod, ESP_BT_INIT_COD);
        if (cod_err != ESP_OK) ESP_LOGW(TAG, "Classe d'appareil : %s", esp_err_to_name(cod_err));
    }
    esp_bt_gap_register_callback(gap_cb);

    // The controller allocates its listener list again at each init (g_olc_acl_env) and refuses a node twice
    s_probe_node.next = nullptr;
    probe_install();
    // Tasks and queues: created at the first init, kept across BtAudio_deinit (idle meanwhile)
    if (s_dec_queue == nullptr) {
        s_dec_queue = xQueueCreate(DEC_QUEUE_LEN, sizeof(dec_msg_t));
        if (s_dec_queue == nullptr ||
            xTaskCreatePinnedToCoreWithCaps(bt_dec_task, "bt_dec", DEC_STACK, nullptr, DEC_PRIORITY, nullptr, 0,
                                            TASK_STACK_CAPS) != pdPASS) {
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
    }
    if (s_req_queue == nullptr) {
        s_req_queue = xQueueCreate(16, sizeof(req_t));
        if (s_req_queue == nullptr ||
            xTaskCreatePinnedToCoreWithCaps(bt_app_task, "bt_app", 4096, nullptr, 6, nullptr, 0, TASK_STACK_CAPS) !=
                pdPASS) {
            err = ESP_ERR_NO_MEM;
            goto fail;
        }
    }

    // AVRCP before A2DP: otherwise the stack enables A2DP without AVRCP and rejects the phone's AVCTP channel
    esp_avrc_ct_register_callback(avrc_ct_cb);
    if ((err = esp_avrc_ct_init()) != ESP_OK) goto fail;
    esp_avrc_tg_register_callback(avrc_tg_cb);
    if ((err = esp_avrc_tg_init()) != ESP_OK) goto fail;
    {
        esp_avrc_rn_evt_cap_mask_t evt_set = {};
        esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &evt_set, ESP_AVRC_RN_VOLUME_CHANGE);
        if ((err = esp_avrc_tg_set_rn_evt_cap(&evt_set)) != ESP_OK) goto fail;
    }

    esp_a2d_register_callback(a2d_cb);
    if ((err = esp_a2d_sink_init()) != ESP_OK) goto fail;
    esp_a2d_sink_register_audio_data_callback(a2d_audio_cb);   // Encoded frames: decoded by bt_dec
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);

    s_ready = true;
    log_sram("après");
    {
        const uint8_t *a = esp_bt_dev_get_address();
        ESP_LOGI(TAG, "Bluetooth A2DP + AVRCP prêt : \"%s\" [%02x:%02x:%02x:%02x:%02x:%02x]",
                 CONFIG_AUDIO_BT_DEVICE_NAME, a[0], a[1], a[2], a[3], a[4], a[5]);
    }
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "Init Bluetooth : %s", esp_err_to_name(err));
    return err;
}

// Bluetooth fully stopped (web radio): the source is disconnected, profiles, Bluedroid and the controller are
// released, which gives their internal SRAM back. BtAudio_init starts it again. Call from a task on core 0.

esp_err_t BtAudio_deinit(void)
{
    if (!s_ready) return ESP_OK;
    ESP_LOGI(TAG, "Arrêt du Bluetooth");
    s_ready = false;   // Requests and polling of bt_app stop here
    esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
    if (s_conn_state.load() == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        esp_a2d_sink_disconnect_by_handle(s_a2d_hdl.load());
        for (int i = 0; i < 40 && s_conn_state.load() != ESP_A2D_CONNECTION_STATE_DISCONNECTED; i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    // AVRCP before A2DP (the BTC task warns otherwise); both are posted to the BTC task
    esp_avrc_ct_deinit();
    esp_avrc_tg_deinit();
    vTaskDelay(pdMS_TO_TICKS(100));
    s_a2d_deinit_done = false;
    esp_a2d_sink_deinit();
    for (int i = 0; i < 40 && !s_a2d_deinit_done.load(); i++) vTaskDelay(pdMS_TO_TICKS(25));
    esp_err_t err = esp_bluedroid_disable();
    if (err == ESP_OK) err = esp_bluedroid_deinit();
    if (err == ESP_OK) err = esp_bt_controller_disable();
    if (err == ESP_OK) err = esp_bt_controller_deinit();
    s_probe_on = false;
    s_conn_state = ESP_A2D_CONNECTION_STATE_DISCONNECTED;
    s_audio_state = ESP_A2D_AUDIO_STATE_SUSPEND;
    s_rate = 0;
    s_avrc_ct = false;
    s_ct_hdl = ESP_AVRC_INVALID_CONN_HDL;
    s_tg_hdl = ESP_AVRC_INVALID_CONN_HDL;
    s_abs_volume = false;
    s_vol_ntf_registered = false;
    s_ca_supported = false;
    s_ca_connected = false;
    s_rssi_valid = false;
    s_rssi_dbm_valid = false;
    s_codec_type = BT_CODEC_NONE;
    set_text(s_codec, sizeof(s_codec), "");
    set_text(s_codec_short, sizeof(s_codec_short), "");
    set_text(s_peer_name, sizeof(s_peer_name), "");
    clear_track();
    post(REQ_CA_RESET);
    dec_post(DEC_CLOSE);
    log_sram("après l'arrêt du");
    if (err != ESP_OK) ESP_LOGE(TAG, "Arrêt du Bluetooth : %s", esp_err_to_name(err));
    return err;
}

bool BtAudio_isRunning(void) { return s_ready; }

static void ms_text(uint32_t ms, char *out, size_t size)
{
    if (ms == UNKNOWN || ms == 0) {
        strlcpy(out, "?", size);
        return;
    }
    snprintf(out, size, "%" PRIu32 ":%02" PRIu32, ms / 60000, (ms / 1000) % 60);
}

void BtAudio_printStatus(void)
{
    console_section("Bluetooth A2DP");
    if (!s_ready) {
        console_row("État", "non démarré");
        return;
    }
    const uint8_t *a = esp_bt_dev_get_address();
    console_row("Nom", "%s", CONFIG_AUDIO_BT_DEVICE_NAME);
    console_row("Adresse", "%02x:%02x:%02x:%02x:%02x:%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
    const int conn = s_conn_state.load();
    console_row("Connexion", "%s", conn_state_str(conn));
    if (conn != ESP_A2D_CONNECTION_STATE_CONNECTED) return;

    BtAudio_status_t st;
    BtAudio_getStatus(&st);
    char safe[96];
    console_row("Source", "%02x:%02x:%02x:%02x:%02x:%02x", s_peer[0], s_peer[1], s_peer[2], s_peer[3], s_peer[4],
                s_peer[5]);
    if (st.peer_name[0] != 0) console_row("Nom de la source", "%s", console_safe_text(safe, 64, st.peer_name));
    if (st.rssi_dbm_valid) console_row("Signal", "%d dBm ('bt signal' pour le détail)", st.rssi_dbm);
    if (st.rssi_valid) console_row("Écart HCI", "%+d dB / plage idéale du contrôleur", st.rssi_db);
    console_row("Lecture", "%s", st.playing ? "en cours" : "suspendue");
    if (st.rate_hz != 0) {
        console_row("Flux", "%s, %" PRIu32 " Hz", st.codec, st.rate_hz);
        char peak[64] = "";
        if (st.codec_vbr && st.codec_peak_kbps != 0) {
            snprintf(peak, sizeof(peak), " (pointe %" PRIu32 " kb/s, base de la note)", st.codec_peak_kbps);
        }
        console_row("Qualité de la source", "%s : %s, %" PRIu32 " kb/s %s%s, 16 bits",
                    BtAudio_qualityName(st.codec_quality), st.codec_short, st.codec_kbps,
                    st.codec_kbps_measured ? "mesurés" : "(maximum négocié)", peak);
        console_row("Décodeur", "%" PRIu32 " paquets, %" PRIu32 " erreurs, %" PRIu32 " perdus (file pleine), "
                    "charge %u %%", st.dec_frames, st.dec_errors, st.dec_queue_drops, st.dec_load_pct);
    }
    console_row("AVRCP", "%s, volume %s", st.avrcp ? "connecté" : "non", st.abs_volume ? "piloté par la source" : "fixe");
    console_row("Pochettes", "%s", s_ca_connected.load() ? "connexion ouverte"
                                   : s_ca_supported.load() ? "proposées, connexion fermée" : "non proposées par la source");
    if (st.title[0] != 0) console_row("Titre", "%s", console_safe_text(safe, sizeof(safe), st.title));
    if (st.artist[0] != 0) console_row("Artiste", "%s", console_safe_text(safe, sizeof(safe), st.artist));
    if (st.album[0] != 0) console_row("Album", "%s", console_safe_text(safe, sizeof(safe), st.album));
    if (st.track_pos_ms != UNKNOWN) {
        char pos[16], len[16];
        ms_text(st.track_pos_ms, pos, sizeof(pos));
        ms_text(st.track_length_ms, len, sizeof(len));
        console_row("Position", "%s / %s", pos, len);
    }
}

void BtAudio_getStatus(BtAudio_status_t *st)
{
    *st = {};
    st->ready = s_ready;
    st->connected = s_conn_state.load() == ESP_A2D_CONNECTION_STATE_CONNECTED;
    st->playing = st->connected && s_audio_state.load() == ESP_A2D_AUDIO_STATE_STARTED;
    strlcpy(st->name, CONFIG_AUDIO_BT_DEVICE_NAME, sizeof(st->name));
    st->rate_hz = s_rate.load();
    st->rssi_valid = st->connected && s_rssi_valid.load();
    st->rssi_db = (int8_t)s_rssi.load();
    st->rssi_dbm_valid = st->connected && s_rssi_dbm_valid.load();
    st->rssi_dbm = (int8_t)s_rssi_dbm.load();
    st->rssi_reads_ok = s_rssi_ok.load();
    st->rssi_reads_failed = s_rssi_failed.load();
    st->avrcp = s_avrc_ct.load();
    st->abs_volume = s_abs_volume.load();
    st->player_playing = st->avrcp && s_player_playing.load();
    st->track_length_ms = s_track_length.load();
    // Position interpolated between two play-status answers (one a second) so that the screen moves smoothly
    uint32_t pos = s_track_pos.load();
    if (pos != UNKNOWN && st->playing && s_player_playing.load()) {
        pos += pdTICKS_TO_MS(xTaskGetTickCount() - s_track_pos_tick.load());
        const uint32_t len = st->track_length_ms;
        if (len != UNKNOWN && len != 0 && pos > len) pos = len;
    }
    st->track_pos_ms = pos;
    st->codec_type = s_codec_type.load();
    const uint32_t measured = st->playing ? s_stream_kbps.load() : 0;
    st->codec_kbps_measured = measured != 0;
    st->codec_kbps = measured != 0 ? measured : s_codec_max_kbps.load();
    st->codec_peak_kbps = st->playing ? s_stream_peak_kbps.load() : 0;
    st->codec_vbr = st->codec_type == BT_CODEC_AAC && s_aac_vbr.load();
    // VBR: the rate follows the music (a quiet passage needs fewer bits at the same encoder quality); the highest
    // 1 s window since the stream started shows what the encoder spends on demanding passages
    const bool by_peak = st->codec_vbr && st->codec_peak_kbps != 0;
    st->codec_quality = quality_of(st->codec_type, by_peak ? st->codec_peak_kbps : st->codec_kbps, by_peak);
    st->sbc_bitpool = st->playing ? s_sbc_bitpool.load() : 0;
    st->sbc_max_bitpool = s_sbc_max_bitpool.load();
    st->dec_frames = s_dec_frames.load();
    st->dec_errors = s_dec_errors.load();
    st->dec_queue_drops = s_dec_drops.load();
    st->dec_load_pct = s_dec_load.load();
    taskENTER_CRITICAL(&s_text_lock);
    strlcpy(st->peer_name, s_peer_name, sizeof(st->peer_name));
    strlcpy(st->codec, s_codec, sizeof(st->codec));
    strlcpy(st->codec_short, s_codec_short, sizeof(st->codec_short));
    strlcpy(st->title, s_title, sizeof(st->title));
    strlcpy(st->artist, s_artist, sizeof(st->artist));
    strlcpy(st->album, s_album, sizeof(st->album));
    taskEXIT_CRITICAL(&s_text_lock);
    if (st->codec_type == BT_CODEC_SBC) {
        // Bitpool really used / negotiated maximum
        if (st->sbc_bitpool != 0) {
            snprintf(st->codec_short, sizeof(st->codec_short), "SBC bitpool %u/%u", st->sbc_bitpool,
                     st->sbc_max_bitpool);
        } else {
            snprintf(st->codec_short, sizeof(st->codec_short), "SBC bitpool max %u", st->sbc_max_bitpool);
        }
    }
}

esp_err_t BtAudio_getTxPower(BtAudio_tx_power_t *p)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    esp_err_t err = esp_bredr_tx_power_range_get(&p->chip_min_dbm, &p->chip_max_dbm);
    if (err == ESP_OK) err = esp_bredr_acl_dft_tx_power_range_get(&p->acl_min_dbm, &p->acl_max_dbm);
    return err;
}

esp_err_t BtAudio_setTxPower(int8_t min_dbm, int8_t max_dbm)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    const esp_err_t err = esp_bredr_acl_dft_tx_power_range_set(min_dbm, max_dbm);
    if (err == ESP_OK) ESP_LOGI(TAG, "Puissance d'émission ACL : %d à %d dBm (nouvelles connexions)", min_dbm, max_dbm);
    return err;
}

// ============================================================================
// Player commands (screen): AVRCP passthrough keys and volume, sent by the bt_app task
// ============================================================================

void BtAudio_command(BtAudio_cmd_t cmd)
{
    uint8_t key;
    switch (cmd) {
        case BT_CMD_PLAY_PAUSE: {
            // The phone's play status when it gives it, else the A2DP stream state
            const bool playing = s_avrc_ct.load() ? s_player_playing.load()
                                                  : s_audio_state.load() == ESP_A2D_AUDIO_STATE_STARTED;
            key = playing ? ESP_AVRC_PT_CMD_PAUSE : ESP_AVRC_PT_CMD_PLAY;
            break;
        }
        case BT_CMD_NEXT: key = ESP_AVRC_PT_CMD_FORWARD; break;
        case BT_CMD_PREVIOUS: key = ESP_AVRC_PT_CMD_BACKWARD; break;
        default: return;
    }
    post(REQ_CT_PASSTHROUGH, key);
}

void BtAudio_setVolume(uint8_t avrcp_volume)
{
    AudioOut_setVolume(avrcp_volume);
    post(REQ_TG_VOLUME_CHANGED);
}
