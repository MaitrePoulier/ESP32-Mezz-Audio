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
void BtAudio_printStatus(void); // Console

// Quality of the source stream, from the bit rate of the negotiated codec
typedef enum {
    BT_QUALITY_UNKNOWN = 0,
    BT_QUALITY_LOW,             // < 230 kb/s
    BT_QUALITY_MEDIUM,          // 230..319 kb/s (A2DP "middle quality": SBC bitpool 35, 237 kb/s)
    BT_QUALITY_HIGH,            // 320..449 kb/s (A2DP "high quality": SBC bitpool 53, 328 kb/s)
    BT_QUALITY_VERY_HIGH,       // >= 450 kb/s (SBC XQ class)
} BtAudio_quality_t;
const char *BtAudio_qualityName(uint8_t quality);   // French, lower case

typedef struct {
    bool ready;                 // Stack started
    bool connected;
    bool playing;               // A2DP stream started (not suspended)
    char name[32];              // Our Bluetooth name
    char peer_name[64];         // Connected source (UTF-8 as sent by the phone; empty until read)
    char codec[96];             // Negotiated codec, e.g. "SBC joint stéréo, 16 blocs, 8 sous-bandes, bitpool 53"
    uint32_t rate_hz;           // Negotiated sample rate (0: none yet)
    uint32_t codec_kbps;        // Bit rate at the negotiated max bitpool (0: unknown)
    uint8_t codec_quality;      // BtAudio_quality_t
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
    char title[96];             // UTF-8 as sent by the phone; empty if unknown
    char artist[64];
    char album[64];
    uint32_t track_length_ms;   // 0 or 0xFFFFFFFF: unknown
    uint32_t track_pos_ms;      // 0xFFFFFFFF: unknown
} BtAudio_status_t;
void BtAudio_getStatus(BtAudio_status_t *status);   // Any task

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
