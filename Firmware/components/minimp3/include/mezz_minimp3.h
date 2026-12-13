// minimp3 by lieff (https://github.com/lieff/minimp3), public domain (CC0 1.0, see LICENSE), unmodified copy of
// minimp3.h taken on 2026-12-13. Used under names of our own: esp_audio_codec's MP3 decoder is a modified minimp3 that exports mp3dec_init and
// mp3dec_decode_frame with a larger mp3dec_t (22904 bytes: its scratch is inside). With the original names the linker
// took its functions for our 6668-byte state, and each frame wrote 16 KB past it (crashes, 2026-12-13).
#pragma once
// Float output (+-1.0): the decoder works in float; its 16-bit output rounded that away. Converted to 32 bits by
// mezz_mp3_to_s32 (about 24 significant bits, float mantissa) for AudioOut, which sends 32-bit words to the DAC.
#define MINIMP3_FLOAT_OUTPUT
#define mp3dec_init mezz_mp3dec_init
#define mp3dec_decode_frame mezz_mp3dec_decode_frame
#define mp3dec_f32_to_s16 mezz_mp3dec_f32_to_s16
#include "minimp3.h"

#include <math.h>
#include <stdint.h>

// minimp3 float samples (full scale +-1.0) -> 32-bit, saturated. In place allowed (in == out).
static inline void mezz_mp3_to_s32(const float *in, int32_t *out, int n)
{
    for (int i = 0; i < n; i++) {
        const float v = in[i] * 2147483648.0f;
        out[i] = v >= 2147483520.0f ? INT32_MAX : v <= -2147483648.0f ? INT32_MIN : (int32_t)lrintf(v);
    }
}
