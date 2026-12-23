#ifndef _SD_PLAYER_H_
#define _SD_PLAYER_H_

// µSD player: FLAC files (lossless, 16 or 24 bits, up to 192 kHz and more) and MP3 files from the card, decoded by
// dr_flac / minimp3 on core 0 and sent to AudioOut in 32 bits (FLAC bit-exact). Third audio source, exclusive like
// the other two: playing a file stops the Bluetooth or the radio and the WiFi (WebRadio's mode manager); choosing the Bluetooth or a station stops
// the player.
//
// A folder is a playlist: its FLAC and MP3 files in name order (natural order: "2" before "10"). Gapless from one track to
// the next when the format does not change; otherwise the buffer is played out, then the DAC clock changes.
// Titles from the Vorbis comments or ID3 tags, cover from the FLAC PICTURE block / ID3 APIC (front cover) or from
// cover.jpg / folder.jpg / front.jpg in the folder (baseline JPEG: S31 hardware decoder).
//
// The calls below never block (requests to the sd_play task), except SdPlayer_list and SdPlayer_halt.

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SD_PLAYER_ROOT "/sdcard"
#define SD_PLAYER_PATH_MAX 256

void SdPlayer_init(void);            // Task and state. Once, after WebRadio_init

// Folder listing for the screens and the console: folders first, then FLAC and MP3 files, natural order; hidden entries
// ("System Volume Information", names starting with '.') left out. Returns the count (-1: folder unreadable);
// *entries is allocated in PSRAM, freed with SdPlayer_freeList. Reads the card: a few ms to tens of ms.
typedef struct {
    char name[128];                  // UTF-8
    bool dir;
} SdPlayer_entry_t;
int SdPlayer_list(const char *dir, SdPlayer_entry_t **entries);
void SdPlayer_freeList(SdPlayer_entry_t *entries);

// Requests (any task)
void SdPlayer_play(const char *dir, int index);   // index among the FLAC files of dir (0: the first)
void SdPlayer_playPath(const char *path);         // A file (its folder becomes the playlist) or a folder
void SdPlayer_toggle(void);                       // Pause / resume; stopped: plays the current track again
void SdPlayer_step(int dir);                      // Next (+1) / previous (-1: restarts the track after 3 s)
void SdPlayer_stop(void);
void SdPlayer_seek(uint32_t ms);                  // In the current track

// Mode manager only (WebRadio): stops everything and waits (the player is left "off")
void SdPlayer_halt(void);

typedef enum {
    SD_OFF = 0,             // Another source (Bluetooth or radio)
    SD_SWITCHING,           // Bluetooth / WiFi being stopped
    SD_IDLE,                // µSD mode, nothing plays
    SD_PLAYING,
    SD_PAUSED,
    SD_ERROR,               // error[] says why (no card, unreadable file)
} SdPlayer_state_t;

typedef struct {
    uint8_t state;          // SdPlayer_state_t
    char dir[SD_PLAYER_PATH_MAX];      // Folder of the playlist
    char file[128];         // Track playing (file name)
    char codec[8];          // "FLAC", "MP3"
    int index;              // In the playlist
    int count;
    char title[128];        // UTF-8 (Vorbis comments / ID3; file name without its extension if none)
    char artist[96];
    char album[96];
    char track[8];          // TRACKNUMBER
    uint32_t rate_hz;
    uint8_t bits;
    uint8_t channels;
    uint32_t kbps;          // Mean bit rate of the file
    uint32_t pos_ms;        // Position of what is heard
    uint32_t dur_ms;
    uint32_t buffer_ms;
    uint8_t dec_load_pct;   // Decoding time / audio time, last ~2 s
    uint32_t dec_errors;    // Frames dr_flac could not decode (CRC)
    char error[96];         // Last error (French)
} SdPlayer_status_t;
void SdPlayer_getStatus(SdPlayer_status_t *status);   // Any task
// Clock for pictures in time with the sound: position heard at the DAC (us) at the esp_timer time *at_us. Any task.
// false: nothing plays.
bool SdPlayer_clock(int64_t *pos_us, int64_t *at_us);
bool SdPlayer_isActive(void);                         // µSD mode (or switching to it)
const char *SdPlayer_stateName(uint8_t state);        // French, upper case
void SdPlayer_printStatus(void);                      // Console

// Console (tests): copies a file from an HTTP server to the card (radio mode: the WiFi must be connected)
bool SdPlayer_download(const char *url, const char *dest_path);

#ifdef __cplusplus
}
#endif

#endif
