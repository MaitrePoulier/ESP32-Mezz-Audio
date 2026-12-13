#ifndef _WEB_RADIO_H_
#define _WEB_RADIO_H_

// Web radio over WiFi, and the choice of the audio source (Bluetooth, radio, µSD player).
//
// The board has one 2.4 GHz radio, shared by the WiFi and the Bluetooth, and little internal SRAM: the two sources
// are exclusive. Radio mode: the Bluetooth is stopped and released (BtAudio_deinit), the WiFi is kept connected
// (MyWifiStreamStart). Bluetooth mode (boot): the WiFi is released, the Bluetooth started again (BtAudio_init).
//
// Streams: HTTP or HTTPS (Icecast / Shoutcast, ICY metadata for the titles), MP3, AAC (LC and HE-AAC) and FLAC in Ogg
// (lossless, Radio Paradise). Decoded on core 0 (esp_audio_codec, minimp3), 32 bits to AudioOut (radio profile: 3 s
// of prebuffer, the level the stream settles at is held by the drift correction, bit-exact).
//
// The calls below never block: they post a request to the radio_mgr task (mode changes take a few seconds).

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name;       // Shown in the list
    const char *info;       // Genre / country
    const char *format;     // Short: "FLAC", "AAC 320", "MP3 256"
    uint16_t kbps;          // Nominal bit rate (FLAC: about 900)
    const char *url;
} WebRadio_station_t;

int WebRadio_stationCount(void);
const WebRadio_station_t *WebRadio_station(int index);   // NULL out of range

void WebRadio_init(void);           // Manager task and last station (NVS). Once, after BtAudio_init

// Requests (any task). Play switches to the radio mode if needed.
void WebRadio_play(int index);
void WebRadio_playUrl(const char *url);      // Console: any stream (not saved)
void WebRadio_stop(void);                    // Radio mode kept, nothing plays
void WebRadio_step(int dir);                 // Next (+1) / previous (-1) station
void WebRadio_toggle(void);                  // Stop if it plays, else play the current station
void WebRadio_toBluetooth(void);             // Radio and WiFi off, Bluetooth on

// Audio source: one at a time (one 2.4 GHz radio, internal SRAM, core 0). The µSD player (SdPlayer) is the third.
typedef enum { AUDIO_SOURCE_BLUETOOTH = 0, AUDIO_SOURCE_RADIO, AUDIO_SOURCE_SD } AudioSource_t;
uint8_t WebRadio_source(void);               // AudioSource_t
// SdPlayer's task: Bluetooth or radio and WiFi off, AudioOut in its µSD profile. Blocks until done (a few s).
bool WebRadio_enterSd(void);

typedef enum {
    RADIO_OFF = 0,          // Bluetooth mode
    RADIO_SWITCHING,        // Changing mode (Bluetooth off / on, WiFi connection)
    RADIO_IDLE,             // Radio mode, nothing plays
    RADIO_CONNECTING,       // HTTP request
    RADIO_BUFFERING,        // Prebuffer (3 s)
    RADIO_PLAYING,
    RADIO_RETRY,            // Error, new attempt soon (error[] says why)
    RADIO_NO_WIFI,          // No saved network in range
} WebRadio_state_t;

typedef struct {
    uint8_t state;          // WebRadio_state_t
    bool radio_mode;        // Radio mode (or switching to it)
    int station;            // Index, -1: URL from the console
    char station_name[64];  // UTF-8
    char icy_name[64];      // Name sent by the server (icy-name)
    char title[128];        // UTF-8 (ICY StreamTitle "Artist - Title" split, or FLAC Vorbis comments)
    char artist[96];
    char album[96];
    char codec[16];         // "FLAC", "AAC", "HE-AAC", "MP3", "Opus", "Vorbis"
    char content_type[32];
    uint32_t rate_hz;
    uint8_t bits;           // Of the stream (decoder output)
    uint8_t channels;
    uint32_t kbps;          // Measured: encoded bytes / decoded duration, last ~2 s (0: unknown)
    uint32_t icy_kbps;      // Announced by the server (icy-br)
    uint8_t quality;        // BtAudio_quality_t scale (1 basse .. 4 très haute)
    uint32_t buffer_ms;     // AudioOut buffer
    uint32_t reconnects;    // Stream restarted after an error since the station was chosen
    uint32_t dec_errors;
    uint8_t dec_load_pct;   // Decoding time / audio time, last ~2 s
    uint32_t read_cpu_pct10; // CPU of radio_net inside the HTTP(S) read (TLS included), per mille of a core, 5 s
    char error[64];         // Last error (French)
    bool wifi;              // WiFi connected
    char wifi_ssid[33];
    int8_t wifi_rssi;
    uint32_t play_s;        // Seconds since the stream started
} WebRadio_status_t;
void WebRadio_getStatus(WebRadio_status_t *status);   // Any task
bool WebRadio_isRadioMode(void);
const char *WebRadio_stateName(uint8_t state);        // French, upper case: "LECTURE"...
void WebRadio_printStatus(void);                      // Console
void WebRadio_printList(void);

#ifdef __cplusplus
}
#endif

#endif
