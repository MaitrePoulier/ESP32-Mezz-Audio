#ifndef _VIDEO_PLAYER_H_
#define _VIDEO_PLAYER_H_

// Full-screen video demos from the µSD card (Bad Apple): one folder holding an MJPEG .avi, already rotated for the
// panel (Tools/make_demo.sh), and one sub-folder per sound track (original, remixes):
//   <track>/<any>.flac    the sound, untouched
//   <track>/sync.txt      line 1: "<offset s> <speed>", picture time = offset + sound time x speed
//                         line 2: title for the menu; line 3: small text under it (both optional, UTF-8)
// The menu asks for the track. The sound is played by SdPlayer and is the clock: the picture follows it, late pictures
// are dropped, the sound is never touched. A touch or the end goes back to the menu, and the previous source
// (Bluetooth or radio) comes back.

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VIDEO_DEMO_BAD_APPLE "/sdcard/Demos/Bad Apple"

void VideoPlayer_menu(const char *dir);    // LVGL task only: asks for the sound track, then plays
void VideoPlayer_stop(void);               // Any task: asks for the end
bool VideoPlayer_isActive(void);           // A video plays or is being prepared (not the menu)
bool VideoPlayer_inMenu(void);
void VideoPlayer_printStatus(void);        // Console: figures of the current or last run

#ifdef __cplusplus
}
#endif

#endif
