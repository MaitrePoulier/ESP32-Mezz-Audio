#ifndef _AUDIO_OUT_H_
#define _AUDIO_OUT_H_

// Audio output: 16-bit stereo PCM (left/right interleaved) to the DAC of the mezzanine over I2S (S31 master).
// Sources (Bluetooth A2DP today, MP3 / web radio / demos later) push PCM with AudioOut_write; a writer task on
// core 0 sends it to the I2S. Sample-rate changes and flushes are applied by that task between two writes.

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t AudioOut_init(void);               // DAC + I2S + writer task. Call from a task on core 0 (I2S interrupt)
bool AudioOut_isRunning(void);

// Never blocks: what does not fit in the buffer is dropped (and counted). Returns the bytes accepted.
size_t AudioOut_write(const void *pcm, size_t len);
void AudioOut_setSampleRate(uint32_t rate_hz);   // Applied by the writer task; also flushes the buffer
void AudioOut_flush(void);                       // Drops the buffered PCM (stream stopped or changed)
uint32_t AudioOut_sampleRate(void);
// Delay from AudioOut_write to the DAC at this rate, in ms: buffer level kept by the drift correction, DMA buffers
// and the chunk being written. Reported to the source (A2DP delay report) so that it keeps video in sync.
uint32_t AudioOut_latencyMs(uint32_t rate_hz);

// Volume of the stream (not of the test tone), AVRCP scale 0..127. 127 = unity gain, bit-exact; 0 = silence;
// in between, a log taper over VOLUME_RANGE_DB (AudioOut.cpp). Applied in 32 bits, ramped over each chunk.
void AudioOut_setVolume(uint8_t avrcp_volume);
uint8_t AudioOut_getVolume(void);

// Test tone, sent instead of the buffered PCM while it is on (-12 dBFS sine, both channels)
void AudioOut_toneStart(uint32_t freq_hz);
void AudioOut_toneStop(void);

void AudioOut_printStatus(void);                 // Console: DAC, pins, rate, buffer, counters

// Drift correction: automatic (follows the buffer level), or a fixed APLL offset in ppm (test, +-300)
void AudioOut_setDrift(bool automatic, float ppm);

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
