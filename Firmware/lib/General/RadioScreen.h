#ifndef _RADIO_SCREEN_H_
#define _RADIO_SCREEN_H_

// Radio screen: what plays (station, title, stream, buffer, WiFi), play / stop, the station tiles and the way back
// to the Bluetooth. Touching a station switches to the radio mode (Bluetooth off). Built once, kept for the whole
// run; screen changes (swipes) are handled by GuiEngine. LVGL task only.

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void RadioScreen_create(void);
lv_obj_t *RadioScreen_get(void);   // NULL before RadioScreen_create

#ifdef __cplusplus
}
#endif

#endif
