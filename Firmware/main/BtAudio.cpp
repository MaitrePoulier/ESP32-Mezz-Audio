// Bluetooth Classic A2DP sink -> AudioOut, with AVRCP (absolute volume, track metadata) and the link RSSI.
//
// Taken from the A2DP sink of the first prototype (ESP-IDF 6.1 example a2dp_sink_stream on a classic ESP32) and the
// IDF AVRCP helpers (examples/bluetooth/bluedroid/classic_bt/common/avrcp_utils), without the helper components.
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
// Security: while no source is connected, anybody in range can pair ("Just Works", no PIN) and stream audio.

#include "BtAudio.h"
#include "AudioOut.h"
#include "Console.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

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

static const char *TAG = "BtAudio";

static constexpr uint32_t RSSI_PERIOD_MS = 200;         // 5 reads a second (screen refresh)
static constexpr uint32_t PLAY_STATUS_PERIOD_MS = 1000; // Track position while playing
static constexpr uint32_t UNKNOWN = 0xFFFFFFFF;

static bool s_ready = false;
static std::atomic<int> s_conn_state{ESP_A2D_CONNECTION_STATE_DISCONNECTED};
static std::atomic<int> s_audio_state{ESP_A2D_AUDIO_STATE_SUSPEND};
static std::atomic<uint32_t> s_rate{0};
static esp_bd_addr_t s_peer = {0};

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

// Texts written by the BTC task, read by the UI and the console
static portMUX_TYPE s_text_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_peer_name[64] = "";
static char s_codec[96] = "";
static std::atomic<uint32_t> s_codec_kbps{0};      // Bit rate at the negotiated max bitpool
static std::atomic<uint8_t> s_codec_quality{0};    // BtAudio_quality_t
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
    snprintf(out, size, "SBC %s, bitpool %u, %d blocs, %d sous-bandes%s", mode, c.max_bitpool, blocks, subbands,
             (c.alloc_mthd & ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS) ? "" : ", SNR");

    // Bit rate at the max bitpool (A2DP spec, SBC frame length): header 4 bytes + scale factors + audio bits.
    // The source may use a lower bitpool; Bluedroid only gives the decoded PCM, not the frames.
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
    s_codec_kbps = kbps;
    // 328 kb/s = bitpool 53 at 44.1 kHz joint stereo, the "high quality" setting of the A2DP spec; 237 kb/s =
    // bitpool 35, its "middle quality"; 450 kb/s and more: SBC XQ class (dual channel, high bitpool)
    s_codec_quality = kbps >= 450 ? BT_QUALITY_VERY_HIGH
                      : kbps >= 320 ? BT_QUALITY_HIGH
                      : kbps >= 230 ? BT_QUALITY_MEDIUM
                                    : BT_QUALITY_LOW;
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
                set_text(s_peer_name, sizeof(s_peer_name), "");
                esp_bt_gap_read_remote_name(s_peer);   // Answer: ESP_BT_GAP_READ_REMOTE_NAME_EVT
                // One source at a time: hidden while it is connected
                esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            } else if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
                s_audio_state = ESP_A2D_AUDIO_STATE_SUSPEND;
                s_rate = 0;
                s_rssi_valid = false;
                set_text(s_codec, sizeof(s_codec), "");
                s_codec_kbps = 0;
                s_codec_quality = BT_QUALITY_UNKNOWN;
                clear_track();
                AudioOut_flush();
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
                AudioOut_flush();
            }
            break;
        case ESP_A2D_AUDIO_CFG_EVT: {
            const esp_a2d_mcc_t *mcc = &param->audio_cfg.mcc;
            if (mcc->type != ESP_A2D_MCT_SBC) {
                ESP_LOGW(TAG, "Codec A2DP %d non géré (SBC seulement)", mcc->type);
                set_text(s_codec, sizeof(s_codec), "codec non géré");
                s_codec_kbps = 0;
                s_codec_quality = BT_QUALITY_UNKNOWN;
                break;
            }
            const uint32_t rate = sbc_rate(mcc);
            if (mcc->cie.sbc_info.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) {
                ESP_LOGW(TAG, "Flux SBC mono : non géré (sortie stéréo seulement)");
            }
            char codec[96];
            sbc_describe(mcc, codec, sizeof(codec));
            set_text(s_codec, sizeof(s_codec), codec);
            ESP_LOGI(TAG, "Flux %s, %" PRIu32 " Hz", codec, rate);
            s_rate = rate;
            AudioOut_setSampleRate(rate);
            break;
        }
        case ESP_A2D_PROF_STATE_EVT:
            ESP_LOGI(TAG, "Profil A2DP %s",
                     param->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS ? "prêt" : "arrêté");
            break;
        default:
            break;
    }
}

// Decoded PCM: 16-bit stereo, left/right interleaved. No log here (called for every packet).
static void a2d_data_cb(const uint8_t *data, uint32_t len)
{
    AudioOut_write(data, len);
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
                default: break;
            }
            break;
        }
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
                esp_avrc_ct_send_metadata_cmd_by_handle(
                    ct, next_tl(), ESP_AVRC_MD_ATTR_TITLE | ESP_AVRC_MD_ATTR_ARTIST | ESP_AVRC_MD_ATTR_ALBUM);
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
        const bool connected = s_conn_state.load() == ESP_A2D_CONNECTION_STATE_CONNECTED;
        probe_window(connected);
        if (!connected) continue;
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

esp_err_t BtAudio_init(void)
{
    if (s_ready) return ESP_OK;
    log_sram("avant");

    // Classic only: give the BLE controller memory back to the heap
    esp_err_t err = esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
    if (err != ESP_OK) ESP_LOGW(TAG, "Libération de la mémoire BLE : %s", esp_err_to_name(err));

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

    probe_install();
    s_req_queue = xQueueCreate(16, sizeof(req_t));
    if (s_req_queue == nullptr ||
        xTaskCreatePinnedToCore(bt_app_task, "bt_app", 4096, nullptr, 6, nullptr, 0) != pdPASS) {
        err = ESP_ERR_NO_MEM;
        goto fail;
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
    esp_a2d_sink_register_data_callback(a2d_data_cb);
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
        console_row("Qualité de la source", "%s, %" PRIu32 " kb/s au bitpool max, 16 bits",
                    BtAudio_qualityName(st.codec_quality), st.codec_kbps);
    }
    console_row("AVRCP", "%s, volume %s", st.avrcp ? "connecté" : "non", st.abs_volume ? "piloté par la source" : "fixe");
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
    st->track_length_ms = s_track_length.load();
    // Position interpolated between two play-status answers (one a second) so that the screen moves smoothly
    uint32_t pos = s_track_pos.load();
    if (pos != UNKNOWN && st->playing && s_player_playing.load()) {
        pos += pdTICKS_TO_MS(xTaskGetTickCount() - s_track_pos_tick.load());
        const uint32_t len = st->track_length_ms;
        if (len != UNKNOWN && len != 0 && pos > len) pos = len;
    }
    st->track_pos_ms = pos;
    taskENTER_CRITICAL(&s_text_lock);
    strlcpy(st->peer_name, s_peer_name, sizeof(st->peer_name));
    strlcpy(st->codec, s_codec, sizeof(st->codec));
    st->codec_kbps = s_codec_kbps.load();
    st->codec_quality = s_codec_quality.load();
    strlcpy(st->title, s_title, sizeof(st->title));
    strlcpy(st->artist, s_artist, sizeof(st->artist));
    strlcpy(st->album, s_album, sizeof(st->album));
    taskEXIT_CRITICAL(&s_text_lock);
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
