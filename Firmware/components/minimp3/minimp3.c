// minimp3 (https://github.com/lieff/minimp3, CC0, header copied on 2026-12-13): MP3 decoder for the web radio.
// esp_audio_codec's MP3 decoder, built in C for the S31 (its assembly needs the PIE, core 1 only), took about 160 %
// of real time on core 0 (2026-12-13). minimp3 decodes in float, which the S31 FPU runs natively.
#define MINIMP3_IMPLEMENTATION
#include "mezz_minimp3.h"   // Renamed symbols: see that header
