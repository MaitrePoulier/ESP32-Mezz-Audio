#ifndef _BT_AUDIO_H_
#define _BT_AUDIO_H_

// Bluetooth Classic A2DP sink: a phone streams its audio (SBC, decoded by Bluedroid) to AudioOut.
// Discoverable and connectable while no source is connected; "Just Works" pairing (no PIN, no confirmation).
// AVRCP: target for the absolute volume (applied by AudioOut), controller for the track metadata and position.

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t BtAudio_init(void);   // Controller + Bluedroid + A2DP sink. Call from a task on core 0
esp_err_t BtAudio_deinit(void); // All stopped and released (web radio); BtAudio_init starts it again. Core 0 too
bool BtAudio_isRunning(void);
void BtAudio_printStatus(void); // Console

// Quality of the source stream, from its bit rate (measured on the received frames when known, otherwise the
// negotiated maximum; AAC VBR: the highest 1 s window of the stream). Thresholds per codec: SBC / AAC.
typedef enum {
    BT_QUALITY_UNKNOWN = 0,
    // AAC VBR (peak 1 s window): basse < 110, moyenne 110..149, haute 150..179, très haute >= 180
    BT_QUALITY_LOW,             // SBC < 230 kb/s;          AAC < 128 kb/s
    BT_QUALITY_MEDIUM,          // SBC 230..319 (bitpool 35, 237 kb/s, A2DP "middle quality"); AAC 128..191
    BT_QUALITY_HIGH,            // SBC 320..449 (bitpool 53, 328 kb/s, A2DP "high quality");   AAC 192..255
    BT_QUALITY_VERY_HIGH,       // SBC >= 450 (SBC XQ class);                                  AAC >= 256
} BtAudio_quality_t;
typedef enum {
    BT_CODEC_NONE = 0,
    BT_CODEC_SBC,
    BT_CODEC_AAC,
} BtAudio_codec_t;
const char *BtAudio_qualityName(uint8_t quality);   // French, lower case

typedef struct {
    bool ready;                 // Stack started
    bool connected;
    bool playing;               // A2DP stream started (not suspended)
    char name[32];              // Our Bluetooth name
    char peer_name[64];         // Connected source (UTF-8 as sent by the phone; empty until read)
    char codec[96];             // Negotiated codec, e.g. "SBC joint stéréo, 16 blocs, 8 sous-bandes, bitpool 53"
    uint32_t rate_hz;           // Negotiated sample rate (0: none yet)
    uint8_t codec_type;         // BtAudio_codec_t
    char codec_short[32];       // Short form for the screen: "SBC bitpool 53/58", "AAC LC VBR"
    uint32_t codec_kbps;        // Bit rate: measured on the received frames, else the negotiated max (0: unknown)
    bool codec_kbps_measured;   // codec_kbps measured on the stream (true) or negotiated maximum (false)
    uint32_t codec_peak_kbps;   // Highest 1 s window since the stream started (0: none yet)
    bool codec_vbr;             // AAC VBR: the rating uses codec_peak_kbps (the rate follows the music)
    uint8_t codec_quality;      // BtAudio_quality_t
    uint8_t sbc_bitpool;        // SBC: bitpool of the last frame received (0: unknown)
    uint8_t sbc_max_bitpool;    // SBC: negotiated maximum
    // Decoder (bt_dec task)
    uint32_t dec_frames;        // Encoded packets decoded since the stream started
    uint32_t dec_errors;
    uint32_t dec_queue_drops;   // Packets dropped: decoder queue full
    uint8_t dec_load_pct;       // Decoding time / audio time, last second
    // Signal (connected only), 5 times a second.
    // RSSI in dBm: mean of the packets received in the last 200 ms, read inside the controller (undocumented).
    bool rssi_dbm_valid;
    int8_t rssi_dbm;
    // Standard HCI Read RSSI: gap in dB to the controller's golden receive range (0 = inside, < 0 = weaker)
    bool rssi_valid;
    int8_t rssi_db;
    uint32_t rssi_reads_ok, rssi_reads_failed;
    // AVRCP (connected source that supports it)
    bool avrcp;                 // AVRCP controller connected
    bool abs_volume;            // The phone drives the volume (absolute volume)
    bool player_playing;        // Play status of the phone's player (AVRCP)
    char title[96];             // UTF-8 as sent by the phone; empty if unknown
    char artist[64];
    char album[64];
    uint32_t track_length_ms;   // 0 or 0xFFFFFFFF: unknown
    uint32_t track_pos_ms;      // 0xFFFFFFFF: unknown
} BtAudio_status_t;
void BtAudio_getStatus(BtAudio_status_t *status);   // Any task

// Player commands from the screen, sent to the phone over AVRCP (no effect without an AVRCP connection)
typedef enum {
    BT_CMD_PLAY_PAUSE,          // Pause if the phone plays, else play
    BT_CMD_NEXT,
    BT_CMD_PREVIOUS,
} BtAudio_cmd_t;
void BtAudio_command(BtAudio_cmd_t cmd);   // Any task, never blocks
// Volume set on the board (AVRCP scale 0..127): applied by AudioOut and notified to the phone, whose slider follows
void BtAudio_setVolume(uint8_t avrcp_volume);

// Bluetooth Classic TX power, dBm
typedef struct {
    int8_t chip_min_dbm, chip_max_dbm;   // Supported by the chip
    int8_t acl_min_dbm, acl_max_dbm;     // Default range of new ACL connections (power control moves inside it)
} BtAudio_tx_power_t;
esp_err_t BtAudio_getTxPower(BtAudio_tx_power_t *power);
esp_err_t BtAudio_setTxPower(int8_t min_dbm, int8_t max_dbm);   // New connections only: reconnect the phone

// Console: signal and power control read inside the closed controller (undocumented internals, this IDF build)
void BtAudio_ctrlDiag(void);

#ifdef __cplusplus
}
#endif

#endif
