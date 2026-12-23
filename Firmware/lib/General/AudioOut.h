#ifndef _AUDIO_OUT_H_
#define _AUDIO_OUT_H_

// Audio output: stereo PCM (left/right interleaved) to the DAC of the mezzanine over I2S (S31 master), 32-bit words.
// Sources (Bluetooth A2DP, web radio, µSD player) push 16-bit PCM with AudioOut_write or 32-bit left-justified PCM
// (24-bit FLAC: sample << 8) with AudioOut_write32; a writer task on core 0 sends it to the I2S. Sample-rate changes
// and flushes are applied by that task between two writes.

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t AudioOut_init(void);               // DAC + I2S + writer task. Call from a task on core 0 (I2S interrupt)
bool AudioOut_isRunning(void);

// Never block: what does not fit in the buffer is dropped (and counted). One producer at a time.
size_t AudioOut_write(const void *pcm16, size_t len);          // 16-bit stereo; returns the bytes accepted
size_t AudioOut_write32(const int32_t *pcm, size_t frames);    // 32-bit stereo; returns the frames accepted
// Room left in the buffer (frames), and what it holds. A source that must not lose data (web radio, µSD) waits for
// room.
size_t AudioOut_freeFrames(void);
uint32_t AudioOut_bufferedFrames(void);
uint32_t AudioOut_bufferedMs(void);
// Pause: the output fades out and plays silence, the buffer is kept; resume fades in (µSD player)
void AudioOut_setPaused(bool paused);
bool AudioOut_isPaused(void);
// The source has ended (end of a playlist, or before a rate change between two files): what is buffered is played
// even if shorter than the prebuffer, and running dry is not counted as an underrun
void AudioOut_endOfStream(void);
// Behaviour of the buffer for the current source. Bluetooth: prebuffer 200 ms, level held at 200 ms. Radio: prebuffer
// 3 s, then the level the stream settles at is held (the server sends in real time after its initial burst).
// µSD: prebuffer 300 ms, no drift correction (the source is our own clock).
typedef enum { AUDIO_PROFILE_BLUETOOTH = 0, AUDIO_PROFILE_RADIO = 1, AUDIO_PROFILE_FILE = 2 } AudioOut_profile_t;
void AudioOut_setProfile(AudioOut_profile_t profile);   // Also resets the drift correction (new source clock), unpauses
// Applied by the writer task, which also flushes the buffer; a change waits (up to 1 s) until it is applied, so that
// what the caller writes next is played at the new rate.
void AudioOut_setSampleRate(uint32_t rate_hz);
void AudioOut_flush(void);                       // Drops the buffered PCM (stream stopped or changed)
uint32_t AudioOut_sampleRate(void);
// Delay from AudioOut_write to the DAC at this rate, in ms: buffer level kept by the drift correction, DMA buffers
// and the chunk being written. Reported to the source (A2DP delay report) so that it keeps video in sync.
uint32_t AudioOut_dmaFrames(void);   // Frames taken from the buffer but not heard yet (I2S DMA, mean)
uint32_t AudioOut_latencyMs(uint32_t rate_hz);

// Volume of the stream (not of the test tone), AVRCP scale 0..127. 127 = unity gain, bit-exact; 0 = silence;
// in between, a log taper over VOLUME_RANGE_DB (AudioOut.cpp). Applied in 32 bits, ramped over each chunk.
void AudioOut_setVolume(uint8_t avrcp_volume);
uint8_t AudioOut_getVolume(void);
// Writes the volume to NVS if it changed and has been still for 3 s (restored by AudioOut_init). Call it every second
// or so from a task whose stack is in internal SRAM (flash write), not from the audio path: WebRadio's radio_mgr.
void AudioOut_saveVolume(void);

// Test tone, sent instead of the buffered PCM while it is on (-12 dBFS sine, both channels)
void AudioOut_toneStart(uint32_t freq_hz);
void AudioOut_toneStop(void);

void AudioOut_printStatus(void);                 // Console: DAC, pins, rate, buffer, counters

// Drift correction: automatic (follows the buffer level), or a fixed APLL offset in ppm (test, +-300)
void AudioOut_setDrift(bool automatic, float ppm);
void AudioOut_dmaCheck(uint32_t seconds);     // Console: I2S DMA underflows and late buffers over that time
// Restart of the I2S when its driver is out of step with the DMA: on by default, off for tests
void AudioOut_dmaResync(bool on);
void AudioOut_capture(uint32_t frames);       // Console: prints the next frames sent to the I2S (diagnostic)

typedef struct {
    bool running;
    bool tone;                  // Test tone playing
    uint32_t rate_hz;
    uint32_t mclk_hz;           // Real MCLK (driver value x drift correction)
    float drift_ppm;            // APLL correction applied to follow the source clock
    bool drift_auto;
    uint32_t buffer_ms;         // PCM waiting in the stream buffer
    uint32_t buffer_max_ms;
    uint32_t underruns;         // Stream ran dry while it was playing (not counted after a flush: pause, stop)
    uint64_t dropped_bytes;     // Buffer full
    uint32_t write_errors;
    uint8_t volume;             // AVRCP scale 0..127
    float volume_db;            // Gain applied (-120 for silence)
} AudioOut_stats_t;
void AudioOut_getStats(AudioOut_stats_t *stats);

// Peak level of each channel since the previous call, in dBFS (-120 for silence). Screen VU meters.
void AudioOut_takePeaks(float *left_dbfs, float *right_dbfs);

// Spectrum display: the last n (<= 4096) samples sent to the DAC, mono (L + R) / 2, full scale +-1. Returns the
// count of samples written since boot: unchanged between two calls = nothing sent (silence). Any task.
uint32_t AudioOut_visRead(float *dst, size_t n);

#ifdef __cplusplus
}
#endif

#endif
