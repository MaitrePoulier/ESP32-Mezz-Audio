#ifndef _PLAYER_SCREEN_H_
#define _PLAYER_SCREEN_H_

// Player screen (home screen): track, play / pause, previous / next, volume and the equaliser.
// Built on the first call, kept for the whole run. LVGL task only.
// Screen changes (swipes) are handled by GuiEngine.

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void PlayerScreen_show(void);
lv_obj_t *PlayerScreen_get(void);   // NULL before the first show

#ifdef __cplusplus
}
#endif

#endif
