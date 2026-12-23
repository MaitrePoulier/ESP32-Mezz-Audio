#ifndef _MUSIC_SCREEN_H_
#define _MUSIC_SCREEN_H_

// µSD music screen: what plays (folder, title, format, position), play / pause, and the folders and FLAC files of the
// card, a page at a time. Touching a file plays its folder from it (SdPlayer: Bluetooth or radio stopped first).
// Built once, kept for the whole run; screen changes (swipes) are handled by GuiEngine. LVGL task only.

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void MusicScreen_create(void);
lv_obj_t *MusicScreen_get(void);
void MusicScreen_printStatus(void);   // Console: folder shown and rows in view (read without the LVGL lock: approximate)   // NULL before MusicScreen_create

#ifdef __cplusplus
}
#endif

#endif
