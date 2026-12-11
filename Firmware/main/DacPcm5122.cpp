// Adafruit PCM5122 I2S DAC (product 6421) plugged into J5 of the base board.
//
// Hardware mode (MOD1 and MOD2 open, no I2C): the PCM5122 needs no configuration. Facts from the datasheet
// (TI SLAS763C):
// - SCK (MCK) present: the internal PLL is disabled and the DAC runs from SCK (8.3.6.3), which keeps the PLL jitter
//   out of the DAC (8.3.6.1, "highest audio performance"). The S31 sends 512 fs (table 32: 22.5792 / 24.576 MHz).
// - The sample rate and the word length are detected from SCK, BCK and LRCK; 32-bit words at 64 fs are used.
// - XSMT low: soft mute, -1 dB per sample over 104 samples, then analog mute; high: same ramp up (8.3.3).
//   Edges must be faster than 20 ns: a GPIO is fine.
// - Zero data on both channels for 1024 LRCK (21 ms at 48 kHz): analog mute (hardware mode default, table 5/6).
// - Board pins left at their defaults: FLT low (normal-latency filter, flattest response), DEMP off, AGNS 0 dB.
// Line output only (2.1 Vrms ground-centred, load of 1 kOhm or more), no headphone amplifier.

#include "Dac.h"
#include "Config.h"

#if CONFIG_AUDIO_MEZZ_PCM5122

#include "driver/gpio.h"

const char *Dac_name(void) { return "PCM5122 (Adafruit 6421, mode matériel, SCK externe)"; }

const char *Dac_shortName(void) { return "PCM5122 mode matériel, SCK externe"; }

esp_err_t Dac_init(void)
{
    // Lout reaches IO48 through J5: pad fully disconnected (no input buffer, no output, no pull)
    gpio_config_t lout = {};
    lout.pin_bit_mask = 1ULL << DAC_LOUT_PIN;
    lout.mode = GPIO_MODE_DISABLE;
    lout.pull_up_en = GPIO_PULLUP_DISABLE;
    lout.pull_down_en = GPIO_PULLDOWN_DISABLE;
    lout.intr_type = GPIO_INTR_DISABLE;
    esp_err_t err = gpio_config(&lout);
    if (err != ESP_OK) return err;

    // XSMT: muted until the I2S runs
    gpio_config_t mute = {};
    mute.pin_bit_mask = 1ULL << DAC_MUTE;
    mute.mode = GPIO_MODE_OUTPUT;
    mute.pull_up_en = GPIO_PULLUP_DISABLE;
    mute.pull_down_en = GPIO_PULLDOWN_DISABLE;
    mute.intr_type = GPIO_INTR_DISABLE;
    gpio_set_level((gpio_num_t)DAC_MUTE, 0);
    return gpio_config(&mute);
}

esp_err_t Dac_setSampleRate(uint32_t rate_hz)
{
    (void)rate_hz;   // Detected by the PCM5122 from SCK / LRCK
    return ESP_OK;
}

void Dac_mute(bool mute) { gpio_set_level((gpio_num_t)DAC_MUTE, mute ? 0 : 1); }

#endif
