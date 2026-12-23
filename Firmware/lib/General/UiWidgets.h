#ifndef _UI_WIDGETS_H_
#define _UI_WIDGETS_H_

// Small pieces shared by the screens built in code (audio screens, demo menu). LVGL task only.

#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"

// Colours of the audio screens
#define UI_COLOR_BG     0x000000
#define UI_COLOR_CARD   0x14181E
#define UI_COLOR_TRACK  0x262C34   // Empty part of bars and gauges
#define UI_COLOR_TEXT   0xE6E9ED
#define UI_COLOR_DIM    0x8A919B
#define UI_COLOR_ACCENT 0x4FC3F7
#define UI_COLOR_PLAY   0x66BB6A
#define UI_COLOR_PAUSE  0xFFB74D
#define UI_COLOR_WARN   0xEF5350

// UTF-8 from the phone -> what the Latin-1 fonts can draw (typographic signs to ASCII, other scripts to '?')
void ui_latin1_only(char *dst, size_t size, const char *src);

// Builders and setters (setters change the object only if the value differs: lv_label_set_text always redraws)
lv_obj_t *ui_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text);
lv_obj_t *ui_line(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int32_t x, int32_t y, int32_t w); // 1 line, "..."
lv_obj_t *ui_card(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h);   // Not clickable: swipes pass
lv_obj_t *ui_button(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h, int32_t radius); // Gestures bubble

// List scrolled with the finger, the same on every screen that has one (stations, files, demo versions; user,
// 2026-12-23): vertical only, so that a horizontal swipe still changes the screen; content UI_LIST_W wide, scrollbar
// in the margin on its right, shown when there is more than what is in view. Items: ui_button.
#define UI_LIST_W 768
lv_obj_t *ui_list(lv_obj_t *parent, int32_t x, int32_t y, int32_t h);
void ui_list_mark(lv_obj_t *item, bool playing);               // Outline of the item playing
void ui_list_show(lv_obj_t *list, int32_t y, int32_t h);       // Brings y..y+h into view (not under a moving finger)

void ui_set_text(lv_obj_t *label, const char *text);
void ui_set_color(lv_obj_t *obj, uint32_t color);

// Quality of the source drawn as 4 dots (BtAudio_quality_t: 1 basse .. 4 très haute), coloured by level:
// red, orange, green, blue. Hidden while the quality is unknown.
#define UI_QUALITY_W 52
#define UI_QUALITY_H 12
lv_obj_t *ui_quality_create(lv_obj_t *parent);
void ui_quality_set(lv_obj_t *gauge, uint8_t quality);
uint32_t ui_quality_color(uint8_t quality);

#endif
