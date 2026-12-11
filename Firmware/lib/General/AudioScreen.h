#ifndef _AUDIO_SCREEN_H_
#define _AUDIO_SCREEN_H_

// Home screen: the audio feed (source, codec, sample rate, DAC output and clock, buffer, VU meters).
// LVGL task only (GuiEngine).

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

// Creates the screen once (objects in PSRAM like the SquareLine screens) and loads it.
// on_long_press: called on a long press (GuiEngine starts the Game of Life), may be NULL.
void AudioScreen_show(void (*on_long_press)(void));
lv_obj_t *AudioScreen_get(void);   // NULL before the first AudioScreen_show

#ifdef __cplusplus
}
#endif

#endif
