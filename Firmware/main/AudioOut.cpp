// Audio output to the DAC of the mezzanine: stream buffer (PSRAM) -> writer task (core 0) -> I2S (S31 master).
//
// Quality choices:
// - Clock: APLL, MCLK = 512 fs sent to the DAC up to 96 kHz (22.5792 MHz at 44.1 kHz, 24.576 MHz at 48 kHz,
//   49.152 MHz at 96 kHz), 256 fs at 176.4 / 192 kHz and 128 fs above (the PCM5122 takes at most 50 MHz on SCK),
//   BCK = 64 fs, all integer divisions of the APLL. The default S31 source (40 MHz XTAL) needs a fractional divider, which adds
//   periodic jitter.
// - Drift correction: the source (phone, PC) and the S31 never run at exactly the same rate, so the buffer would
//   slowly run dry or overflow (a gap in the sound). A PI controller follows the mean buffer level and moves the
//   APLL by its sigma-delta fraction (sdm, steps of about 1.5 ppm) while the I2S runs: the output follows the
//   source clock, bit-exact, no resampling. i2s_channel_tune_rate is not used: it needs the channel disabled.
// - Words: 32-bit slots, and the stream buffer holds 32-bit stereo frames (left-justified): 16-bit sources
//   (AudioOut_write) are stored as sample << 16, 24-bit ones (FLAC from the µSD, AudioOut_write32) as sample << 8,
//   all sent bit-exact at full volume.
// - Volume (AVRCP absolute volume from the phone, or the screen): gain applied in 32 bits, so the phone sends
//   full-resolution audio. No dither: the requantisation error at 32 bits (about -186 dBFS) is far below the
//   PCM5122 noise floor (112 dB dynamic range), so dither would change nothing audible.
// - The DAC is soft-muted (XSMT) around every clock change.
// - Sample-rate changes and flushes are done by the writer task between two writes (never during an
//   i2s_channel_write); AudioOut_write keeps whole frames, so a full buffer never swaps left and right.
//
// Taken from the A2DP sink of the first prototype (old ESP32 base board, PCM5122, ESP-IDF 6.1).

#include "AudioOut.h"
#include "Dac.h"
#include "Config.h"
#include "Console.h"

#include <atomic>
#include <math.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "driver/i2s_std.h"
#include "esp_timer.h"
#include "hal/clk_tree_ll.h"
#include "hal/gdma_ll.h"
#include "hal/ahb_dma_ll.h"
#include "hal/gdma_channel.h"
#include "nvs.h"

static const char *TAG = "AudioOut";

static constexpr uint32_t DEFAULT_RATE = 44100;
static constexpr size_t IN_FRAME_BYTES = 8;                    // Stream buffer: 32-bit stereo
// One buffer for every source, in PSRAM. Bluetooth keeps about 200 ms in it; the web radio keeps several seconds
// (network jitter, reconnections) and waits for room before writing; the µSD player keeps about 2 s.
static constexpr size_t STREAM_SIZE = 4 * 1024 * 1024;         // 11.9 s at 44.1 kHz, 10.9 s at 48 kHz, 2.7 s at 192
static constexpr size_t STREAM_TRIGGER = 1024;
static constexpr size_t CHUNK_FRAMES = 512;                    // One I2S write
static constexpr uint32_t DMA_DESC_NUM = 8;
// 240, not 256 (2026-12-15): with 256 frames an SBC packet from the PC (6 frames = 768 samples, every 16 ms) lasted
// exactly 3 DMA buffers, and about one stream start in six locked into a phase where each packet made a click in
// the analog output (16 ms period, proportional to the signal, so silent in silence) although the samples sent to
// the I2S were exact (checked with "audio capture"); it lasted until the next stream start. Measured with a 1 kHz
// sine from the PC and the webcam mic: 8 bad stream starts in 50 with 256, 0 in 24 with 240. Mechanism not fully
// understood (packet processing against the DMA descriptor switch is the likely one).
static constexpr uint32_t DMA_FRAME_NUM = 240;
static constexpr UBaseType_t TASK_PRIORITY = 15;               // Above LVGL and WiFi: audio must not starve
static constexpr uint32_t TASK_STACK = 4096;
static constexpr float TONE_AMPLITUDE = 0.25f;                 // -12 dBFS
static constexpr uint32_t MUTE_RAMP_MS = 5;                    // XSMT ramp: 104 samples = 3.25 ms at 32 kHz
static constexpr uint32_t TONE_RAMP_MS = 20;                   // Test tone fade in / out
static constexpr uint32_t FADE_OUT_MS = 5;                     // Last sample -> 0 when the stream stops (de-click)
static constexpr uint32_t FADE_IN_MS = 2;                      // Start of the stream after a silence
static constexpr uint32_t PREBUFFER_MS = 200;                  // Bluetooth: buffered before (re)starting after a silence
static constexpr uint32_t FILE_PREBUFFER_MS = 300;             // µSD: the reader fills the buffer far faster than real time
static constexpr float DRIFT_TARGET_MS = 200.0f;               // Bluetooth: buffer level kept by the drift correction
// Web radio: the server sends at its own clock rate after an initial burst, so no fixed level can be reached; the
// drift correction keeps the level the stream settled at (mean measured after RADIO_SETTLE_S of playing).
// The stream comes in bursts: Radio Paradise FLAC moved the level between 1 and 3 s within 15 s (2026-12-13). So the
// mean is taken over a minute and the loop is 10 times slower than for the Bluetooth: it only has to follow the
// server's clock (50 ppm = 3 ms a minute), the 12 s buffer absorbs the rest.
static constexpr uint32_t RADIO_PREBUFFER_MS = 3000;
static constexpr float RADIO_SETTLE_S = 90.0f;
static constexpr float RADIO_MIN_TARGET_MS = 1500.0f;
static constexpr float RADIO_TAU_S = 60.0f;
static constexpr float RADIO_GAIN = 0.1f;                      // Times DRIFT_KP and DRIFT_KI
static constexpr float DRIFT_MAX_PPM = 300.0f;                 // Correction range (crystals: tens of ppm)
// Slow loop on purpose: the level moves mostly with the source's bursts and the gaps between tracks (tens of ms),
// while a real clock error of 50 ppm only moves it by 3 ms a minute. Measured on 2026-12-11 with KP = 10: the
// correction swung between -300 and +90 ppm chasing those bursts.
static constexpr float DRIFT_KP = 0.5f;                        // ppm per ms of level error (loop: ~30 min)
static constexpr float DRIFT_KI = 0.001f;                      // ppm per ms.s (integral time ~8 min)
static constexpr float DRIFT_TAU_S = 10.0f;                    // Mean buffer level
static constexpr uint32_t DRIFT_PERIOD_MS = 500;
static constexpr float DRIFT_SLEW_PPM = 1.0f;                  // Max change per period (2 ppm/s)
static constexpr float VOLUME_RANGE_DB = 40.0f;                // AVRCP 1 -> -40 dB, 127 -> 0 dB (log taper; 50 dB until 2026-12-11: too much of the slider on very low levels)

static i2s_chan_handle_t s_tx = nullptr;
static StreamBufferHandle_t s_stream = nullptr;
static bool s_running = false;

static uint32_t s_rate = DEFAULT_RATE;                          // Writer task only
static std::atomic<uint32_t> s_requested_rate{DEFAULT_RATE};
static std::atomic<bool> s_flush_requested{false};
static std::atomic<uint32_t> s_applied_rate{DEFAULT_RATE};      // Rate in use, after the flush that follows a change
static std::atomic<bool> s_paused{false};                       // Output stopped, buffer kept (µSD player pause)
static std::atomic<bool> s_eos{false};                          // The source ended: running dry is not an underrun
static TaskHandle_t s_writer = nullptr;
static std::atomic<uint32_t> s_tone_hz{0};                      // 0: tone off
static std::atomic<uint32_t> s_mclk_hz{0};                      // Real MCLK, read back from the driver

static std::atomic<uint64_t> s_bytes_in{0};
static std::atomic<uint64_t> s_bytes_dropped{0};
static std::atomic<uint64_t> s_frames_out{0};
static std::atomic<uint32_t> s_write_errors{0};
static std::atomic<uint32_t> s_underruns{0};
static std::atomic<uint32_t> s_peak_l{0}, s_peak_r{0};          // |sample| max since the last AudioOut_takePeaks
static std::atomic<uint8_t> s_volume{127};                      // AVRCP scale
static std::atomic<int64_t> s_volume_changed_us{0};
static uint8_t s_volume_saved = 127;                            // Value in NVS (task calling AudioOut_saveVolume)
static constexpr const char *VOLUME_NVS = "audio";
static constexpr int64_t VOLUME_SAVE_DELAY_US = 3000000;
static int64_t s_gain_q31 = (int64_t)1 << 31;                  // Gain at the end of the last chunk, Q31 (writer)

// Drift correction (writer task, except the atomics)
static uint32_t s_apll_odiv = 0, s_apll_base = 0, s_apll_set = 0;   // sdm numerator incl. the "4" (x65536)
static uint32_t s_mclk_base = 0;                                    // MCLK at s_apll_base
static float s_drift_ppm = 0, s_drift_i = 0, s_fill_avg = -1;
static int64_t s_drift_last_us = 0, s_fill_last_us = 0;
static std::atomic<int32_t> s_drift_mppm{0};                        // Applied correction, 1/1000 ppm
static std::atomic<int32_t> s_fill_avg_ms10{0};                     // Mean level, 1/10 ms
static std::atomic<bool> s_drift_auto{true};
static std::atomic<bool> s_drift_reset{false};                      // New source: correction back to 0 (writer)
static std::atomic<int32_t> s_drift_manual_mppm{0};
static std::atomic<uint32_t> s_rate_meas_mhz{0};                    // Output rate measured on the XTAL, mHz
static std::atomic<uint8_t> s_profile{AUDIO_PROFILE_BLUETOOTH};
static float s_drift_target = DRIFT_TARGET_MS;                      // Writer task
static float s_play_s = 0;                                          // Writer task: time the stream has flowed
static std::atomic<int32_t> s_target_ms10{(int32_t)(DRIFT_TARGET_MS * 10)};

// Arrival of the PCM (AudioOut_write): longest gap since the last status, gaps over 100 ms (starvation from the
// source or the radio link, not from the output)
static int64_t s_last_write_us = 0;
static std::atomic<uint32_t> s_gap_max_ms{0};
static std::atomic<uint32_t> s_gaps_100ms{0};

// Spectrum display: mono copy of what is sent to the I2S, read by the UI (core 1). Ring in PSRAM.
static constexpr size_t VIS_SIZE = 4096;                        // Power of 2
static int16_t *s_vis = nullptr;
static std::atomic<uint32_t> s_vis_w{0};                        // Samples written since boot

static int32_t s_in[CHUNK_FRAMES * 2];
static int32_t s_out[CHUNK_FRAMES * 2];

// Diagnostic capture (console "audio capture"): the next frames sent to the I2S, both channels, exact 32-bit values
static int32_t *s_cap = nullptr;

// I2S DMA health (console "audio dma"): buffers sent, buffers sent without new data (the writer was late), time
// between two buffer interrupts
static volatile uint32_t s_dma_sent = 0, s_dma_dry = 0, s_dma_gap_min = UINT32_MAX, s_dma_gap_max = 0;
// The IDF I2S driver (c5e7775671) does not ask the DMA which buffer it has just sent: it counts the interrupts
// (dma.link_index). Interrupts merged while they are blocked for longer than a buffer (5.4 ms; flash writes) leave
// its count behind for good: it then clears and hands out the wrong buffer, in the end the one being played, although
// the samples written and the DMA itself are right. Lag = buffers between the DMA (descriptor of its last EOF) and the
// driver's count, 0 when right. The writer task restarts the channel when it is not (dma_resync).
static int s_dma_ch = -1;                                       // AHB DMA channel of the I2S
static std::atomic<uint32_t> s_dma_lag{0}, s_dma_lag_events{0}, s_dma_resyncs{0};
static std::atomic<bool> s_dma_resync_on{true};
static std::atomic<uint32_t> s_dma_lag_gap{0};                    // Time since the previous interrupt when it appeared
static IRAM_ATTR void dma_lag_update(const void *claimed, uint32_t gap)
{
    if (s_dma_ch < 0) return;
    // Hardware descriptor: control word, buffer, next
    const uint32_t *d = (const uint32_t *)AHB_DMA.channel[s_dma_ch].out.out_eof_des_addr.val;
    uint32_t n = 0;
    while (n < DMA_DESC_NUM && d != nullptr && (const void *)d[1] != claimed) {
        d = (const uint32_t *)d[2];
        n++;
    }
    if (d == nullptr || n >= DMA_DESC_NUM) return;   // Not our list
    const uint32_t lag = (DMA_DESC_NUM - n) % DMA_DESC_NUM;
    if (lag != s_dma_lag.load(std::memory_order_relaxed)) {
        s_dma_lag.store(lag, std::memory_order_relaxed);
        s_dma_lag_gap.store(gap, std::memory_order_relaxed);
        if (lag != 0) s_dma_lag_events.fetch_add(1, std::memory_order_relaxed);
    }
}
static IRAM_ATTR bool dma_sent_cb(i2s_chan_handle_t, i2s_event_data_t *ev, void *)
{

    static int64_t last = 0;
    const int64_t now = esp_timer_get_time();
    const uint32_t gap = (uint32_t)(now - last);
    last = now;
    dma_lag_update(ev->dma_buf, gap);
    if (gap < s_dma_gap_min) s_dma_gap_min = gap;
    if (gap > s_dma_gap_max) s_dma_gap_max = gap;
    s_dma_sent = s_dma_sent + 1;
    return false;
}
static IRAM_ATTR bool dma_dry_cb(i2s_chan_handle_t, i2s_event_data_t *, void *)
{
    s_dma_dry = s_dma_dry + 1;
    return false;
}
static std::atomic<uint32_t> s_cap_want{0}, s_cap_have{0};
static int32_t s_conv[256 * 2];                                 // AudioOut_write: 16 -> 32 bits (one producer at a time)

// MCLK sent to the DAC: as high a multiple as the PCM5122 takes (SCK <= 50 MHz): 512 fs up to 96 kHz
static uint32_t mclk_multiple(uint32_t rate)
{
    return rate <= 96000 ? 512 : rate <= 192000 ? 256 : 128;
}

static i2s_std_clk_config_t clock_config(uint32_t rate)
{
    i2s_std_clk_config_t clk = I2S_STD_CLK_DEFAULT_CONFIG(rate);
    clk.clk_src = I2S_CLK_SRC_APLL;
    clk.mclk_multiple = (i2s_mclk_multiple_t)mclk_multiple(rate);
    return clk;
}

static void read_mclk(void)
{
    i2s_tuning_info_t info = {};
    if (i2s_channel_tune_rate(s_tx, nullptr, &info) == ESP_OK) s_mclk_hz = (uint32_t)info.curr_mclk_hz;
}

// ============================================================================
// Drift correction
// ============================================================================

// After each clock (re)configuration by the driver: the APLL setting becomes the reference
static void apll_capture(void)
{
    uint32_t o_div, sdm0, sdm1, sdm2;
    clk_ll_apll_get_config(&o_div, &sdm0, &sdm1, &sdm2);
    s_apll_odiv = o_div;
    s_apll_base = ((4 + sdm2) << 16) + (sdm1 << 8) + sdm0;
    s_apll_set = s_apll_base;
    s_mclk_base = s_mclk_hz.load();
}

// APLL at base x (1 + ppm): only the sigma-delta fraction moves, the I2S keeps running (fractional-N PLL, no
// recalibration for a change of a few hundred ppm)
static void apll_apply(float ppm)
{
    if (s_apll_base == 0) return;
    const uint32_t t = (uint32_t)llround((double)s_apll_base * (1.0 + (double)ppm * 1e-6));
    if (t == s_apll_set) return;
    const uint32_t sdm = t - (4 << 16);
    if ((sdm >> 16) > 63) return;
    clk_ll_apll_set_config(s_apll_odiv, sdm & 0xFF, (sdm >> 8) & 0xFF, sdm >> 16);
    s_apll_set = t;
    s_mclk_hz = (uint32_t)llround((double)s_mclk_base * (double)t / (double)s_apll_base);
    s_drift_mppm = (int32_t)llround(((double)t / (double)s_apll_base - 1.0) * 1e9);
}

// Output rate measured against the XTAL (esp_timer) over 60 s windows: checks what really reaches the DAC
static void measure_rate(void)
{
    static int64_t t0 = 0;
    static uint64_t f0 = 0;
    const int64_t now = esp_timer_get_time();
    const uint64_t f = s_frames_out.load();
    if (t0 == 0 || now - t0 > 120000000) {  // Start, or a long stall
        t0 = now;
        f0 = f;
        return;
    }
    // 60 s: frames are counted by I2S writes (512 frames), +-1 write is +-180 ppm over 60 s (+-1000 over 10 s)
    if (now - t0 < 60000000) return;
    s_rate_meas_mhz = (uint32_t)llround((double)(f - f0) * 1e9 / (double)(now - t0));
    t0 = now;
    f0 = f;
}

// Called by the writer task at each loop; playing: the stream flows (not a pause, not the tone)
static void drift_update(bool playing)
{
    const int64_t now = esp_timer_get_time();
    if (s_drift_reset.exchange(false)) {
        s_drift_ppm = 0;
        s_drift_i = 0;
        s_fill_avg = -1;
        s_play_s = 0;
        s_drift_target = DRIFT_TARGET_MS;
        apll_apply(0);
    }
    if (!s_drift_auto.load()) {
        const float ppm = s_drift_manual_mppm.load() / 1000.0f;
        if (ppm != s_drift_ppm) {
            s_drift_ppm = ppm;
            apll_apply(ppm);
        }
        s_fill_avg = -1;
        return;
    }
    if (s_profile.load() == AUDIO_PROFILE_FILE) {
        // µSD: the source is our own clock; the reader keeps the buffer full, there is nothing to follow
        if (s_drift_ppm != 0) {
            s_drift_ppm = 0;
            s_drift_i = 0;
            apll_apply(0);
        }
        s_fill_avg = -1;
        return;
    }
    if (!playing) {
        s_fill_avg = -1;   // Hold the correction; the mean restarts with the stream
        s_play_s = 0;
        return;
    }
    const float fill_ms = (float)xStreamBufferBytesAvailable(s_stream) * 1000.0f / IN_FRAME_BYTES / s_rate;
    if (s_fill_avg < 0) {
        s_fill_avg = fill_ms;
        s_fill_last_us = now;
        s_drift_last_us = now;
        return;
    }
    const float dt = (float)(now - s_fill_last_us) * 1e-6f;
    s_fill_last_us = now;
    const bool radio = s_profile.load() == AUDIO_PROFILE_RADIO;
    s_fill_avg += (fill_ms - s_fill_avg) * fminf(1.0f, dt / (radio ? RADIO_TAU_S : DRIFT_TAU_S));
    s_fill_avg_ms10 = (int32_t)lroundf(s_fill_avg * 10.0f);
    if (radio) {
        // Radio: no correction until the level has settled, then keep that level
        const float before = s_play_s;
        s_play_s += dt;
        if (s_play_s < RADIO_SETTLE_S) {
            s_drift_last_us = now;
            return;
        }
        if (before < RADIO_SETTLE_S) {
            s_drift_target = fmaxf(RADIO_MIN_TARGET_MS, s_fill_avg);
            s_target_ms10 = (int32_t)lroundf(s_drift_target * 10.0f);
            s_drift_i = s_drift_ppm;   // Bumpless: the loop starts from the correction in place
            ESP_LOGI(TAG, "Radio : niveau du tampon tenu à %.0f ms", (double)s_drift_target);
        }
    } else {
        s_drift_target = DRIFT_TARGET_MS;
    }
    if (now - s_drift_last_us < (int64_t)DRIFT_PERIOD_MS * 1000) return;
    const float period = (float)(now - s_drift_last_us) * 1e-6f;
    s_drift_last_us = now;
    // Buffer filling up: the source runs faster than us, speed the APLL up
    const float err = s_fill_avg - s_drift_target;
    const float gain = radio ? RADIO_GAIN : 1.0f;
    s_drift_i = fmaxf(-DRIFT_MAX_PPM, fminf(DRIFT_MAX_PPM, s_drift_i + gain * DRIFT_KI * err * period));
    float cmd = fmaxf(-DRIFT_MAX_PPM, fminf(DRIFT_MAX_PPM, gain * DRIFT_KP * err + s_drift_i));
    cmd = fmaxf(s_drift_ppm - DRIFT_SLEW_PPM, fminf(s_drift_ppm + DRIFT_SLEW_PPM, cmd));
    s_drift_ppm = cmd;
    apll_apply(cmd);
}

// ============================================================================
// Writer task
// ============================================================================

static void apply_rate(uint32_t rate)
{
    Dac_mute(true);
    vTaskDelay(pdMS_TO_TICKS(MUTE_RAMP_MS));
    esp_err_t err = i2s_channel_disable(s_tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Impossible de désactiver l'I2S : %s", esp_err_to_name(err));
        Dac_mute(false);
        return;
    }
    Dac_setSampleRate(rate);
    const i2s_std_clk_config_t clk = clock_config(rate);
    err = i2s_channel_reconfig_std_clock(s_tx, &clk);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Impossible de passer l'I2S à %" PRIu32 " Hz : %s", rate, esp_err_to_name(err));
    } else {
        s_rate = rate;
    }
    err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) ESP_LOGE(TAG, "Impossible de réactiver l'I2S : %s", esp_err_to_name(err));
    read_mclk();
    apll_capture();
    apll_apply(s_drift_ppm);   // Same source: same clock error at the new rate
    ESP_LOGI(TAG, "I2S : %" PRIu32 " Hz, MCLK %" PRIu32 " Hz", s_rate, s_mclk_hz.load());
    Dac_mute(false);
}

// Test tone in 32 bits; the phase follows from one chunk to the next. The gain moves towards target (0 or 1) by
// linear steps over TONE_RAMP_MS: no click at start, stop or frequency change. Returns the gain at the end.
static double make_tone(uint32_t freq_hz, double target)
{
    static double phase = 0, gain = 0;
    const double step = 2.0 * M_PI * (double)freq_hz / (double)s_rate;
    const double gain_step = 1000.0 / ((double)TONE_RAMP_MS * s_rate);
    for (size_t i = 0; i < CHUNK_FRAMES; i++) {
        if (gain < target) gain = fmin(target, gain + gain_step);
        if (gain > target) gain = fmax(target, gain - gain_step);
        const int32_t v = (int32_t)(gain * TONE_AMPLITUDE * 2147483647.0 * sin(phase));
        s_out[2 * i] = v;
        s_out[2 * i + 1] = v;
        phase += step;
        if (phase >= 2.0 * M_PI) phase -= 2.0 * M_PI;
    }
    if (gain == 0) phase = 0;   // Next start from zero crossing
    return gain;
}

// Raised-cosine ramp from the last frame sent down to zero, written into s_out (de-click when the data stops
// abruptly: underrun, flush, tone stopped). Returns the frames written.
static size_t make_fade_out(const int32_t last[2])
{
    size_t frames = (size_t)s_rate * FADE_OUT_MS / 1000;
    if (frames > CHUNK_FRAMES) frames = CHUNK_FRAMES;
    for (size_t i = 0; i < frames; i++) {
        const double g = 0.5 * (1.0 + cos(M_PI * (double)(i + 1) / (double)frames));   // 1 -> 0
        s_out[2 * i] = (int32_t)(g * last[0]);
        s_out[2 * i + 1] = (int32_t)(g * last[1]);
    }
    return frames;
}

// Raised-cosine fade-in over the first frames of s_out
static void apply_fade_in(size_t frames)
{
    size_t n = (size_t)s_rate * FADE_IN_MS / 1000;
    if (n > frames) n = frames;
    for (size_t i = 0; i < n; i++) {
        const double g = 0.5 * (1.0 - cos(M_PI * (double)(i + 1) / (double)(n + 1)));   // 0 -> 1
        s_out[2 * i] = (int32_t)(g * s_out[2 * i]);
        s_out[2 * i + 1] = (int32_t)(g * s_out[2 * i + 1]);
    }
}

// Peaks of the chunk about to be sent (|INT32_MIN| clamped to INT32_MAX)
static void update_peaks(size_t frames)
{
    uint32_t l = 0, r = 0;
    for (size_t i = 0; i < frames; i++) {
        const int32_t a = s_out[2 * i], b = s_out[2 * i + 1];
        const uint32_t al = (a == INT32_MIN) ? INT32_MAX : (uint32_t)(a < 0 ? -a : a);
        const uint32_t ar = (b == INT32_MIN) ? INT32_MAX : (uint32_t)(b < 0 ? -b : b);
        if (al > l) l = al;
        if (ar > r) r = ar;
    }
    uint32_t cur = s_peak_l.load();
    while (l > cur && !s_peak_l.compare_exchange_weak(cur, l)) {}
    cur = s_peak_r.load();
    while (r > cur && !s_peak_r.compare_exchange_weak(cur, r)) {}
}

static double volume_gain(uint8_t v)
{
    if (v >= 127) return 1.0;
    if (v == 0) return 0.0;
    return pow(10.0, -VOLUME_RANGE_DB * (1.0 - v / 127.0) / 20.0);
}

// s_in -> s_out with the volume (both 32 bits). Unity gain: bit-exact copy. Otherwise the gain moves linearly
// from the previous value to the new one over the chunk (~12 ms): no zipper noise when the volume changes.
// Fixed point: gain in Q31, 32 x 31-bit products in 64 bits, rounded to 32 bits; light on core 0, which it shares
// with Bluedroid. For a 16-bit source (x << 16) the result is the same as the former 16 x 31-bit product >> 15.
// (A double version gave the same result in an A/B test: 0 A2DP packet lost in 4 x 2 min.)
static void apply_volume(size_t frames)
{
    const double target_d = volume_gain(s_volume.load());
    const int64_t target = (int64_t)llround(target_d * 2147483648.0);   // Q31, 1.0 = 2^31
    if (target_d == 1.0 && s_gain_q31 == ((int64_t)1 << 31)) {
        memcpy(s_out, s_in, frames * 2 * sizeof(int32_t));
        return;
    }
    const int64_t step = (target - s_gain_q31) / (int64_t)frames;
    int64_t g = s_gain_q31;
    for (size_t i = 0; i < frames; i++) {
        g += step;
        // x (32 bits) x g (Q31): >> 31 gives x times the gain, rounded (|g| <= 1: no overflow in 64 bits)
        const int64_t l = ((int64_t)s_in[2 * i] * g + (1 << 30)) >> 31;
        const int64_t r = ((int64_t)s_in[2 * i + 1] * g + (1 << 30)) >> 31;
        s_out[2 * i] = (int32_t)(l > INT32_MAX ? INT32_MAX : l < INT32_MIN ? INT32_MIN : l);
        s_out[2 * i + 1] = (int32_t)(r > INT32_MAX ? INT32_MAX : r < INT32_MIN ? INT32_MIN : r);
    }
    s_gain_q31 = target;
}

static void write_i2s(size_t frames)
{
    update_peaks(frames);
    if (s_vis != nullptr) {
        const uint32_t w = s_vis_w.load();
        for (size_t i = 0; i < frames; i++) {
            s_vis[(w + i) & (VIS_SIZE - 1)] = (int16_t)(((s_out[2 * i] >> 1) + (s_out[2 * i + 1] >> 1)) >> 16);
        }
        s_vis_w = w + (uint32_t)frames;
    }
    const uint32_t want = s_cap_want.load();
    uint32_t have = s_cap_have.load();
    if (have < want && s_cap != nullptr) {
        const uint32_t n = (want - have) < frames ? (want - have) : (uint32_t)frames;
        memcpy(s_cap + 2 * have, s_out, n * 2 * sizeof(int32_t));
        s_cap_have = have + n;
    }
    const size_t len = frames * 2 * sizeof(int32_t);
    size_t done = 0;
    while (done < len) {
        size_t written = 0;
        const esp_err_t err =
            i2s_channel_write(s_tx, (const uint8_t *)s_out + done, len - done, &written, pdMS_TO_TICKS(200));
        if (err != ESP_OK || written == 0) {
            s_write_errors++;
            break;
        }
        done += written;
    }
    s_frames_out += done / (2 * sizeof(int32_t));
}

// Driver out of step with the DMA (see dma_lag_update): the channel is stopped and started, its count restarts at 0
// with the DMA. Costs the 44 ms in the DMA buffers, DAC soft-muted.
static void dma_resync(void)
{
    static uint32_t logged = 0, seen = 0, seen_at = 0;
    const uint32_t lag = s_dma_lag.load(), sent = s_dma_sent;
    if (lag == 0) { logged = seen = 0; return; }
    if (lag != seen) { seen = lag; seen_at = sent; }
    if (sent - seen_at < 3) return;   // One late interrupt catches up by itself: only a lag that stays counts
    if (lag != logged) {
        logged = lag;
        ESP_LOGW(TAG, "Pilote I2S décalé de %" PRIu32 " tampon(s) sur le DMA (%" PRIu32 " us sans interruption)", lag,
                 s_dma_lag_gap.load());
    }
    if (!s_dma_resync_on) return;
    Dac_mute(true);
    vTaskDelay(pdMS_TO_TICKS(MUTE_RAMP_MS));
    if (i2s_channel_disable(s_tx) == ESP_OK) {
        s_dma_lag = 0;
        i2s_channel_enable(s_tx);
        s_dma_resyncs++;
    }
    vTaskDelay(pdMS_TO_TICKS(MUTE_RAMP_MS));
    Dac_mute(false);
}

// Empties the stream buffer by reading it. Not xStreamBufferReset: it fills the whole buffer with 0xA5 in a critical
// section (memset under configASSERT in stream_buffer.c), 47 ms for our 4 MB with the interrupts of core 0 blocked. 7
// I2S interrupts were lost at each flush (track change, stream start) and the driver's buffer count went wrong:
// loud crackling until the next flushes (found 2026-12-23, see dma_lag_update). Writer task only (the reader).
static void drain_stream(void)
{
    size_t left = xStreamBufferBytesAvailable(s_stream);   // What comes in meanwhile is kept
    while (left > 0) {
        const size_t n = xStreamBufferReceive(s_stream, s_in, left < sizeof(s_in) ? left : sizeof(s_in), 0);
        if (n == 0) break;
        left -= n;
    }
}

static void writer_task(void *)
{
    bool flowing = false;           // The stream is playing (prebuffered, not flushed, not run dry)
    int32_t last[2] = {0, 0};       // Last frame sent: start of the fade-out when the data stops
    uint32_t tone_hz = 0;           // Tone being played (kept during its fade-out)
    for (;;) {
        measure_rate();
        dma_resync();
        drift_update(flowing && s_tone_hz.load() == 0);
        const uint32_t rate = s_requested_rate.load();
        if (rate != s_rate) {
            apply_rate(rate);       // DAC soft-muted during the change
            s_flush_requested = true;   // PCM buffered at the old rate
            last[0] = last[1] = 0;
        }
        if (s_flush_requested.exchange(false)) {
            if (flowing && (last[0] != 0 || last[1] != 0)) write_i2s(make_fade_out(last));
            drain_stream();
            s_eos = false;
            last[0] = last[1] = 0;
            flowing = false;
        }
        s_applied_rate = s_rate;

        // Test tone: replaces the stream, with fade in / out
        const uint32_t tone_req = s_tone_hz.load();
        if (tone_req != 0) tone_hz = tone_req;
        if (tone_hz != 0) {
            if (flowing && (last[0] != 0 || last[1] != 0)) write_i2s(make_fade_out(last));   // Stream cut
            flowing = false;
            const double gain = make_tone(tone_hz, tone_req != 0 ? 1.0 : 0.0);
            write_i2s(CHUNK_FRAMES);
            last[0] = last[1] = 0;      // The tone ends at zero by itself
            if (tone_req == 0 && gain == 0) tone_hz = 0;
            drain_stream();
            continue;
        }

        // Pause (µSD player): fade out, then the DMA plays zeros; the buffer is kept for the resume
        if (s_paused.load()) {
            if (flowing && (last[0] != 0 || last[1] != 0)) write_i2s(make_fade_out(last));
            last[0] = last[1] = 0;
            flowing = false;
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        // Stream: after a silence, wait for PREBUFFER_MS of PCM before starting (BT packets arrive in bursts)
        if (!flowing) {
            const uint8_t profile = s_profile.load();
            const uint32_t pre_ms = profile == AUDIO_PROFILE_RADIO ? RADIO_PREBUFFER_MS
                                  : profile == AUDIO_PROFILE_FILE  ? FILE_PREBUFFER_MS
                                                                   : PREBUFFER_MS;
            const size_t prebuffer = (size_t)s_rate * pre_ms / 1000 * IN_FRAME_BYTES;
            if (xStreamBufferBytesAvailable(s_stream) < prebuffer && !s_eos.load()) {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
        }
        // Short timeout to see the requests; with nothing to send, the DMA plays zeros (auto clear) and the
        // PCM5122 goes to analog mute after 1024 zero samples
        const size_t len = xStreamBufferReceive(s_stream, s_in, sizeof(s_in), pdMS_TO_TICKS(20));
        const size_t frames = len / IN_FRAME_BYTES;   // Always whole frames (AudioOut_write)
        if (frames == 0) {
            // Ran dry while playing: underrun, smoothed to zero
            if (flowing && !s_flush_requested.load() && !s_eos.exchange(false)) s_underruns++;
            if (last[0] != 0 || last[1] != 0) write_i2s(make_fade_out(last));
            last[0] = last[1] = 0;
            flowing = false;
            continue;
        }
        apply_volume(frames);
        if (!flowing) apply_fade_in(frames);
        flowing = true;
        last[0] = s_out[2 * (frames - 1)];
        last[1] = s_out[2 * (frames - 1) + 1];
        write_i2s(frames);
    }
}

// ============================================================================
// API
// ============================================================================

static void volume_load(void);

esp_err_t AudioOut_init(void)
{
    if (s_running) return ESP_OK;
    if (I2S_BCK < 0 || I2S_LRCK < 0 || I2S_DOUT < 0) {
        ESP_LOGE(TAG, "Broches I2S de %s non définies (Config.h) : sortie audio non démarrée", Dac_name());
        return ESP_ERR_INVALID_STATE;
    }

    volume_load();
    esp_err_t err = Dac_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Init de %s : %s", Dac_name(), esp_err_to_name(err));
        return err;
    }

    s_vis = (int16_t *)heap_caps_calloc(VIS_SIZE, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s_stream = xStreamBufferCreateWithCaps(STREAM_SIZE, STREAM_TRIGGER, MALLOC_CAP_SPIRAM);
    if (s_stream == nullptr) return ESP_ERR_NO_MEM;

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = DMA_DESC_NUM;
    chan_cfg.dma_frame_num = DMA_FRAME_NUM;
    chan_cfg.auto_clear_after_cb = true;   // Zeros, not the last buffer looping, when the data runs out
    err = i2s_new_channel(&chan_cfg, &s_tx, nullptr);
    if (err != ESP_OK) goto fail;

    {
        i2s_std_config_t std_cfg = {
            .clk_cfg = clock_config(DEFAULT_RATE),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
                .mclk = (gpio_num_t)I2S_MCLK,
                .bclk = (gpio_num_t)I2S_BCK,
                .ws = (gpio_num_t)I2S_LRCK,
                .dout = (gpio_num_t)I2S_DOUT,
                .din = I2S_GPIO_UNUSED,
                .invert_flags = {},
            },
        };
        err = i2s_channel_init_std_mode(s_tx, &std_cfg);
        if (err != ESP_OK) goto fail;
    }
    {
        i2s_event_callbacks_t cbs = {};
        cbs.on_sent = dma_sent_cb;
        cbs.on_send_q_ovf = dma_dry_cb;
        i2s_channel_register_event_callback(s_tx, &cbs, nullptr);
    }
    Dac_setSampleRate(DEFAULT_RATE);
    err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) goto fail;
    read_mclk();
    apll_capture();
    for (int i = 0; i < GDMA_LL_AHB_PAIRS_PER_GROUP; i++) {
        const uint32_t p = AHB_DMA.channel[i].out.out_peri_sel.peri_out_sel_chn;
        if (p >= SOC_GDMA_TRIG_PERIPH_I2S0CH0 && p <= SOC_GDMA_TRIG_PERIPH_I2S0CH3) s_dma_ch = i;
    }

    if (xTaskCreatePinnedToCore(writer_task, "audio_out", TASK_STACK, nullptr, TASK_PRIORITY, &s_writer, 0) != pdPASS) {
        err = ESP_ERR_NO_MEM;
        goto fail;
    }
    s_running = true;
    vTaskDelay(pdMS_TO_TICKS(MUTE_RAMP_MS));   // Clocks settled before the un-mute
    Dac_mute(false);
    ESP_LOGI(TAG, "%s : BCK=%d LRCK=%d DOUT=%d MCLK=%d, %" PRIu32 " Hz, MCLK %" PRIu32 " Hz, mots 32 bits",
             Dac_name(), I2S_BCK, I2S_LRCK, I2S_DOUT, I2S_MCLK, s_rate, s_mclk_hz.load());
    return ESP_OK;

fail:
    ESP_LOGE(TAG, "Init I2S : %s", esp_err_to_name(err));
    if (s_tx != nullptr) {
        i2s_del_channel(s_tx);
        s_tx = nullptr;
    }
    if (s_stream != nullptr) {
        vStreamBufferDeleteWithCaps(s_stream);
        s_stream = nullptr;
    }
    return err;
}

bool AudioOut_isRunning(void) { return s_running; }

static void note_arrival(void)
{
    const int64_t now = esp_timer_get_time();
    if (s_last_write_us != 0) {
        const uint32_t gap = (uint32_t)((now - s_last_write_us) / 1000);
        if (gap < 5000) {   // Longer: a pause, not a gap
            if (gap > s_gap_max_ms.load()) s_gap_max_ms = gap;
            if (gap >= 100) s_gaps_100ms++;
        }
    }
    s_last_write_us = now;
}

// Whole frames only: a partial frame would swap left and right until the next flush. One producer at a time.
size_t AudioOut_write32(const int32_t *pcm, size_t frames)
{
    if (!s_running || pcm == nullptr) return 0;
    note_arrival();
    s_bytes_in += frames * IN_FRAME_BYTES;
    size_t n = xStreamBufferSpacesAvailable(s_stream) / IN_FRAME_BYTES;
    if (n > frames) n = frames;
    if (n > 0) n = xStreamBufferSend(s_stream, pcm, n * IN_FRAME_BYTES, 0) / IN_FRAME_BYTES;
    if (n < frames) s_bytes_dropped += (frames - n) * IN_FRAME_BYTES;
    return n;
}

size_t AudioOut_write(const void *pcm, size_t len)
{
    if (!s_running || pcm == nullptr) return 0;
    note_arrival();
    s_bytes_in += len;
    const int16_t *in = static_cast<const int16_t *>(pcm);
    const size_t frames = len / 4;
    size_t done = 0;
    while (done < frames) {
        size_t n = frames - done;
        if (n > 256) n = 256;
        if (xStreamBufferSpacesAvailable(s_stream) < n * IN_FRAME_BYTES) break;
        for (size_t i = 0; i < n * 2; i++) s_conv[i] = (int32_t)in[done * 2 + i] << 16;
        xStreamBufferSend(s_stream, s_conv, n * IN_FRAME_BYTES, 0);
        done += n;
    }
    if (done < frames) s_bytes_dropped += (frames - done) * IN_FRAME_BYTES;
    return done * 4;
}

size_t AudioOut_freeFrames(void)
{
    if (!s_running) return 0;
    return xStreamBufferSpacesAvailable(s_stream) / IN_FRAME_BYTES;
}

uint32_t AudioOut_bufferedFrames(void)
{
    if (!s_running) return 0;
    return (uint32_t)(xStreamBufferBytesAvailable(s_stream) / IN_FRAME_BYTES);
}

void AudioOut_setPaused(bool paused) { s_paused = paused; }

void AudioOut_endOfStream(void) { s_eos = true; }

bool AudioOut_isPaused(void) { return s_paused.load(); }

uint32_t AudioOut_bufferedMs(void)
{
    if (!s_running) return 0;
    return (uint32_t)((uint64_t)xStreamBufferBytesAvailable(s_stream) * 1000 / IN_FRAME_BYTES / s_rate);
}

void AudioOut_setProfile(AudioOut_profile_t profile)
{
    if (s_profile.exchange((uint8_t)profile) == (uint8_t)profile) return;
    // New source: its clock has nothing to do with the previous one
    AudioOut_setDrift(true, 0);
    s_drift_reset = true;
    s_paused = false;
    s_target_ms10 = (int32_t)lroundf(DRIFT_TARGET_MS * 10.0f);
}

void AudioOut_setSampleRate(uint32_t rate_hz)
{
    if (rate_hz == 0) return;
    s_requested_rate = rate_hz;
    // Wait for the writer task to apply it (DAC muted, I2S reconfigured, buffer flushed): PCM written afterwards is
    // at the new rate and is not flushed with the old one
    if (!s_running || xTaskGetCurrentTaskHandle() == s_writer) return;
    for (int i = 0; i < 200 && s_applied_rate.load() != rate_hz; i++) vTaskDelay(pdMS_TO_TICKS(5));
}

void AudioOut_flush(void) { s_flush_requested = true; }

uint32_t AudioOut_sampleRate(void) { return s_requested_rate.load(); }

// The DMA is kept full, and on average half of the chunk being written still waits for room
uint32_t AudioOut_dmaFrames(void) { return DMA_DESC_NUM * DMA_FRAME_NUM + CHUNK_FRAMES / 2; }

uint32_t AudioOut_latencyMs(uint32_t rate_hz)
{
    if (rate_hz == 0) rate_hz = DEFAULT_RATE;
    return (uint32_t)DRIFT_TARGET_MS + (DMA_DESC_NUM * DMA_FRAME_NUM + CHUNK_FRAMES) * 1000 / rate_hz;
}

void AudioOut_setVolume(uint8_t avrcp_volume)
{
    s_volume = avrcp_volume > 127 ? 127 : avrcp_volume;
    s_volume_changed_us = esp_timer_get_time();
}

// Volume kept in NVS (user, 2026-12-13: it came back at 100 % after each reset). Read at init; written by
// AudioOut_saveVolume once it has not moved for VOLUME_SAVE_DELAY_US, so that a slider dragged on the phone (AVRCP
// absolute volume, many steps) gives one flash write.
static void volume_load(void)
{
    nvs_handle_t nvs;
    if (nvs_open(VOLUME_NVS, NVS_READONLY, &nvs) != ESP_OK) return;
    uint8_t v = 127;
    if (nvs_get_u8(nvs, "volume", &v) == ESP_OK && v <= 127) {
        s_volume = v;
        s_volume_saved = v;
        ESP_LOGI(TAG, "Volume restauré : %u/127", v);
    }
    nvs_close(nvs);
}

void AudioOut_saveVolume(void)
{
    const uint8_t v = s_volume.load();
    if (v == s_volume_saved) return;
    if (esp_timer_get_time() - s_volume_changed_us.load() < VOLUME_SAVE_DELAY_US) return;
    nvs_handle_t nvs;
    if (nvs_open(VOLUME_NVS, NVS_READWRITE, &nvs) != ESP_OK) return;
    if (nvs_set_u8(nvs, "volume", v) == ESP_OK && nvs_commit(nvs) == ESP_OK) s_volume_saved = v;
    nvs_close(nvs);
}

uint8_t AudioOut_getVolume(void) { return s_volume.load(); }

void AudioOut_toneStart(uint32_t freq_hz) { s_tone_hz = freq_hz; }

void AudioOut_toneStop(void) { s_tone_hz = 0; }

void AudioOut_printStatus(void)
{
    console_section("Sortie audio");
    console_row("DAC", "%s", Dac_name());
    console_row("État", "%s", s_running ? "en marche" : "arrêtée");
    console_row("Broches I2S", "BCK %d, LRCK %d, DOUT %d, MCLK %d", I2S_BCK, I2S_LRCK, I2S_DOUT, I2S_MCLK);
    if (!s_running) return;
    const uint32_t mclk = s_mclk_hz.load();
    console_row("Fréquence", "%" PRIu32 " Hz, mots 32 bits", s_rate);
    const uint8_t vol = s_volume.load();
    const double g = volume_gain(vol);
    console_row("Volume", "%u / 127 (%.1f dB)", vol, g > 0 ? 20.0 * log10(g) : -120.0);
    console_row("MCLK (APLL)", "%" PRIu32 " Hz (%" PRIu32 " fs, écart %+.1f ppm)", mclk, (mclk + s_rate / 2) / s_rate,
                (double)mclk / ((double)mclk_multiple(s_rate) * s_rate) * 1e6 - 1e6);
    console_row("Suivi de la source", "%s, %+.1f ppm, tampon moyen %.1f ms (cible %.0f, %s)",
                s_drift_auto.load() ? "auto" : "manuel", s_drift_mppm.load() / 1000.0,
                s_fill_avg_ms10.load() / 10.0, s_target_ms10.load() / 10.0,
                s_profile.load() == AUDIO_PROFILE_RADIO ? "radio"
                : s_profile.load() == AUDIO_PROFILE_FILE ? "µSD" : "Bluetooth");
    if (s_paused.load()) console_row("Pause", "oui (tampon gardé)");
    const uint32_t meas = s_rate_meas_mhz.load();
    if (meas != 0) {
        console_row("Sortie mesurée", "%.3f Hz (%+.1f ppm / %" PRIu32 " Hz, sur le quartz, 60 s)", meas / 1000.0,
                    (meas / 1000.0 / s_rate - 1.0) * 1e6, s_rate);
    }
    const uint32_t tone = s_tone_hz.load();
    if (tone != 0) console_row("Son test", "%" PRIu32 " Hz", tone);
    const size_t used = xStreamBufferBytesAvailable(s_stream);
    console_row("Tampon", "%u / %u octets (%u ms)", (unsigned)used, (unsigned)STREAM_SIZE,
                (unsigned)(used * 1000 / IN_FRAME_BYTES / s_rate));
    console_row("Reçu", "%" PRIu64 " octets", s_bytes_in.load());
    console_row("Perdu (tampon plein)", "%" PRIu64 " octets", s_bytes_dropped.load());
    console_row("Envoyé à l'I2S", "%" PRIu64 " trames", s_frames_out.load());
    console_row("Décrochages", "%" PRIu32, s_underruns.load());
    console_row("Arrivées", "écart max %" PRIu32 " ms depuis le dernier état, %" PRIu32 " écarts >= 100 ms",
                s_gap_max_ms.exchange(0), s_gaps_100ms.load());
    console_row("Erreurs d'écriture", "%" PRIu32, s_write_errors.load());
}

void AudioOut_getStats(AudioOut_stats_t *st)
{
    *st = {};
    st->running = s_running;
    if (!s_running) return;
    st->tone = s_tone_hz.load() != 0;
    st->rate_hz = s_rate;
    st->mclk_hz = s_mclk_hz.load();
    st->drift_ppm = s_drift_mppm.load() / 1000.0f;
    st->drift_auto = s_drift_auto.load();
    st->buffer_ms = (uint32_t)(xStreamBufferBytesAvailable(s_stream) * 1000 / IN_FRAME_BYTES / s_rate);
    st->buffer_max_ms = (uint32_t)(STREAM_SIZE * 1000 / IN_FRAME_BYTES / s_rate);
    st->underruns = s_underruns.load();
    st->dropped_bytes = s_bytes_dropped.load();
    st->write_errors = s_write_errors.load();
    st->volume = s_volume.load();
    const double g = volume_gain(st->volume);
    st->volume_db = g > 0 ? (float)(20.0 * log10(g)) : -120.0f;
}

static float peak_dbfs(uint32_t peak)
{
    if (peak == 0) return -120.0f;
    const float db = 20.0f * log10f((float)peak / 2147483647.0f);
    return db < -120.0f ? -120.0f : db;
}

void AudioOut_takePeaks(float *left_dbfs, float *right_dbfs)
{
    *left_dbfs = peak_dbfs(s_peak_l.exchange(0));
    *right_dbfs = peak_dbfs(s_peak_r.exchange(0));
}

void AudioOut_setDrift(bool automatic, float ppm)
{
    if (!automatic) s_drift_manual_mppm = (int32_t)lroundf(fmaxf(-DRIFT_MAX_PPM, fminf(DRIFT_MAX_PPM, ppm)) * 1000.0f);
    s_drift_auto = automatic;
}

uint32_t AudioOut_visRead(float *dst, size_t n)
{
    const uint32_t w = s_vis_w.load();
    if (s_vis == nullptr || n > VIS_SIZE) return w;
    for (size_t i = 0; i < n; i++) dst[i] = s_vis[(w - n + i) & (VIS_SIZE - 1)] * (1.0f / 32768.0f);
    return w;
}

// Console "audio capture": records the next frames written to the I2S (after the volume) and prints them in hex,
// left then right, 8 hex digits per sample, 8 frames per line, between "CAPTURE <frames>" and "FIN CAPTURE"
void AudioOut_dmaResync(bool on) { s_dma_resync_on = on; }

void AudioOut_dmaCheck(uint32_t seconds)
{
    const int ch = s_dma_ch;
    if (ch < 0) { printf("Canal DMA de l'I2S introuvable\n"); return; }
    uint32_t udf = 0, ovf = 0, err = 0;
    const uint32_t mask = GDMA_LL_EVENT_TX_FIFO_UDF | GDMA_LL_EVENT_TX_FIFO_OVF | GDMA_LL_EVENT_TX_DESC_ERROR;
    ahb_dma_ll_tx_clear_interrupt_status(&AHB_DMA, ch, mask);   // Their interrupts are not enabled: only counted here
    s_dma_sent = 0;
    s_dma_dry = 0;
    s_dma_gap_max = 0;
    s_dma_gap_min = UINT32_MAX;
    const int64_t end = esp_timer_get_time() + (int64_t)seconds * 1000000;
    while (esp_timer_get_time() < end) {
        vTaskDelay(1);
        const uint32_t st = ahb_dma_ll_tx_get_interrupt_status(&AHB_DMA, ch, true) & mask;
        if (st == 0) continue;
        ahb_dma_ll_tx_clear_interrupt_status(&AHB_DMA, ch, st);
        udf += (st & GDMA_LL_EVENT_TX_FIFO_UDF) != 0;
        ovf += (st & GDMA_LL_EVENT_TX_FIFO_OVF) != 0;
        err += (st & GDMA_LL_EVENT_TX_DESC_ERROR) != 0;
    }
    printf("Décalage pilote / DMA : %" PRIu32 " tampon(s), %" PRIu32 " apparition(s), %" PRIu32 " resynchronisation(s)%s\n",
           s_dma_lag.load(), s_dma_lag_events.load(), s_dma_resyncs.load(), s_dma_resync_on ? "" : " (coupée)");
    printf("DMA I2S (canal %d, %" PRIu32 " s) : %" PRIu32 " tampons, %" PRIu32 " sans données, écart %" PRIu32 " à %" PRIu32
           " us, FIFO vide %" PRIu32 ", FIFO pleine %" PRIu32 ", erreurs %" PRIu32 "\n", ch, seconds, s_dma_sent, s_dma_dry,
           s_dma_gap_min, s_dma_gap_max, udf, ovf, err);
}

void AudioOut_capture(uint32_t frames)
{
    if (frames == 0 || frames > 65536) return;
    if (s_cap == nullptr) s_cap = (int32_t *)heap_caps_malloc(65536 * 2 * sizeof(int32_t), MALLOC_CAP_SPIRAM);
    if (s_cap == nullptr) { printf("Pas de mémoire\n"); return; }
    s_cap_have = 0;
    s_cap_want = frames;
    for (int i = 0; i < 400 && s_cap_have.load() < frames; i++) vTaskDelay(pdMS_TO_TICKS(10));
    const uint32_t n = s_cap_have.load();
    s_cap_want = 0;
    printf("CAPTURE %" PRIu32 " %" PRIu32 "\n", n, s_rate);
    for (uint32_t i = 0; i < n; i += 8) {
        for (uint32_t j = i; j < i + 8 && j < n; j++) printf("%08" PRIx32 "%08" PRIx32, (uint32_t)s_cap[2 * j], (uint32_t)s_cap[2 * j + 1]);
        printf("\n");
        if ((i / 8) % 16 == 15) { fflush(stdout); vTaskDelay(pdMS_TO_TICKS(10)); }   // USB console: no drops
    }
    printf("FIN CAPTURE\n");
}
