#ifndef _DAC_H_
#define _DAC_H_

// DAC of the audio mezzanine. One implementation is built, chosen in menuconfig (Mezz Audio > Audio mezzanine):
// DacPcm5122.cpp today, a PCM1794A one later. AudioOut calls it; nothing else should.

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

const char *Dac_name(void);                   // For the logs and the console
const char *Dac_shortName(void);              // For the screen (one line)
esp_err_t Dac_init(void);                     // Control pins / bus of the DAC, before the I2S starts
esp_err_t Dac_setSampleRate(uint32_t rate_hz); // Called with the I2S stopped, before it restarts at this rate
void Dac_mute(bool mute);                     // No effect if the mezzanine has no mute control

#ifdef __cplusplus
}
#endif

#endif
