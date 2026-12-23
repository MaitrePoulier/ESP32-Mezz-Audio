// Small pieces shared by the screens built in code (audio screens, demo menu)

#include "UiWidgets.h"

#include <string.h>

lv_obj_t *ui_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
    lv_obj_set_style_text_color(l, lv_color_hex(color), LV_PART_MAIN);
    lv_label_set_text(l, text);
    return l;
}

lv_obj_t *ui_line(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int32_t x, int32_t y, int32_t w)
{
    lv_obj_t *l = ui_label(parent, font, color, "");
    lv_obj_set_pos(l, x, y);
    lv_obj_set_size(l, w, lv_font_get_line_height(font));   // LV_LABEL_LONG_MODE_DOTS needs a fixed height
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    return l;
}

lv_obj_t *ui_card(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_pad_all(c, 12, LV_PART_MAIN);
    lv_obj_set_style_bg_color(c, lv_color_hex(UI_COLOR_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(c, 10, LV_PART_MAIN);
    lv_obj_set_scrollable(c, false);
    lv_obj_set_clickable(c, false);
    return c;
}

// A finger that slid up or down off the button is not a press (LVGL would still click it on release): needed where a
// list is too short to scroll. Sideways, the press goes on: it may become a swipe to another screen.
static void slide_off_cb(lv_event_t *e)
{
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL || lv_indev_get_scroll_obj(indev) != NULL) return;
    lv_point_t p;
    lv_area_t a;
    lv_indev_get_point(indev, &p);
    lv_obj_get_coords((lv_obj_t *)lv_event_get_target(e), &a);
    if (p.y < a.y1 - 20 || p.y > a.y2 + 20) lv_indev_wait_release(indev);
}

lv_obj_t *ui_button(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h, int32_t radius)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, radius, LV_PART_MAIN);
    lv_obj_set_style_bg_color(b, lv_color_hex(UI_COLOR_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(b, lv_color_hex(0x3A434E), (lv_style_selector_t)LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(b, 0, LV_PART_MAIN);
    lv_obj_set_gesture_bubble(b, true);   // A swipe started on a button still changes the screen
    lv_obj_add_event_cb(b, slide_off_cb, LV_EVENT_PRESSING, NULL);
    return b;
}

lv_obj_t *ui_list(lv_obj_t *parent, int32_t x, int32_t y, int32_t h)
{
    lv_obj_t *l = lv_obj_create(parent);
    lv_obj_remove_style_all(l);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_size(l, UI_LIST_W + 14, h);
    lv_obj_set_scroll_dir(l, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(l, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_pad_bottom(l, 8, LV_PART_MAIN);
    lv_obj_set_style_width(l, 6, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(l, 3, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(l, lv_color_hex(UI_COLOR_DIM), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_gesture_bubble(l, true);
    return l;
}

void ui_list_mark(lv_obj_t *item, bool playing)
{
    const int32_t w = playing ? 2 : 0;
    if (lv_obj_get_style_border_width(item, LV_PART_MAIN) == w) return;
    lv_obj_set_style_border_color(item, lv_color_hex(UI_COLOR_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_border_width(item, w, LV_PART_MAIN);
}

void ui_list_show(lv_obj_t *list, int32_t y, int32_t h)
{
    if (lv_obj_is_scrolling(list)) return;
    lv_obj_update_layout(list);
    const int32_t top = lv_obj_get_scroll_y(list), view = lv_obj_get_height(list);
    if (y >= top && y + h <= top + view) return;
    int32_t to = y - (view - h) / 2;   // In the middle, within the ends of the list
    const int32_t max = top + lv_obj_get_scroll_bottom(list);
    if (to > max) to = max;
    if (to < 0) to = 0;
    lv_obj_scroll_to_y(list, to, LV_ANIM_OFF);
}

void ui_set_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text) != 0) lv_label_set_text(label, text);
}

void ui_set_color(lv_obj_t *obj, uint32_t color)
{
    const lv_color_t c = lv_color_hex(color);
    if (!lv_color_eq(lv_obj_get_style_text_color(obj, LV_PART_MAIN), c)) lv_obj_set_style_text_color(obj, c, LV_PART_MAIN);
}

void ui_latin1_only(char *dst, size_t size, const char *src)
{
    size_t o = 0;
    const uint8_t *p = (const uint8_t *)src;
    while (*p != 0 && o + 4 < size) {
        uint32_t cp;
        int n;
        if (*p < 0x80) { cp = *p; n = 1; }
        else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; n = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; n = 3; }
        else if ((*p & 0xF8) == 0xF0) { cp = *p & 0x07; n = 4; }
        else { p++; continue; }   // Stray continuation byte
        int i = 1;
        for (; i < n && (p[i] & 0xC0) == 0x80; i++) cp = (cp << 6) | (p[i] & 0x3F);
        p += i;
        if (i < n) cp = '?';      // Truncated sequence
        const char *map = NULL;
        switch (cp) {
            case 0x2018: case 0x2019: case 0x201A: case 0x2032: map = "'"; break;
            case 0x201C: case 0x201D: case 0x201E: case 0x2033: map = "\""; break;
            case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: map = "-"; break;
            case 0x2026: map = "..."; break;
            case 0x2022: case 0x2027: map = "\xC2\xB7"; break;   // Middle dot
            case 0x00A0: case 0x2002: case 0x2003: case 0x2009: case 0x202F: map = " "; break;
            case 0xFE0F: case 0x200B: case 0x200D: case 0xFEFF: map = ""; break;   // Invisible
            default: break;
        }
        if (map != NULL) {
            for (; *map != 0 && o + 1 < size; map++) dst[o++] = *map;
        } else if (cp < 0x20) {
            dst[o++] = ' ';
        } else if (cp < 0x80) {
            dst[o++] = (char)cp;
        } else if (cp <= 0xFF) {
            dst[o++] = (char)(0xC0 | (cp >> 6));
            dst[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            dst[o++] = '?';
        }
    }
    dst[o] = 0;
}

uint32_t ui_quality_color(uint8_t quality)
{
    static const uint32_t colors[] = {UI_COLOR_DIM, UI_COLOR_WARN, UI_COLOR_PAUSE, UI_COLOR_PLAY, UI_COLOR_ACCENT};
    return colors[quality <= 4 ? quality : 0];
}

lv_obj_t *ui_quality_create(lv_obj_t *parent)
{
    lv_obj_t *g = lv_obj_create(parent);
    lv_obj_remove_style_all(g);
    lv_obj_set_size(g, UI_QUALITY_W, UI_QUALITY_H);
    lv_obj_set_clickable(g, false);
    for (int i = 0; i < 4; i++) {
        lv_obj_t *d = lv_obj_create(g);
        lv_obj_remove_style_all(d);
        lv_obj_set_size(d, UI_QUALITY_H, UI_QUALITY_H);
        lv_obj_set_pos(d, i * (UI_QUALITY_H + 1), 0);
        lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(d, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(d, lv_color_hex(UI_COLOR_TRACK), LV_PART_MAIN);
        lv_obj_set_clickable(d, false);
    }
    lv_obj_set_hidden(g, true);
    return g;
}

void ui_quality_set(lv_obj_t *gauge, uint8_t quality)
{
    const bool show = quality >= 1 && quality <= 4;
    if (lv_obj_is_hidden(gauge) == show) lv_obj_set_hidden(gauge, !show);
    if (!show) return;
    const uint32_t on = ui_quality_color(quality);
    for (uint32_t i = 0; i < 4; i++) {
        lv_obj_t *d = lv_obj_get_child(gauge, (int32_t)i);
        const lv_color_t c = lv_color_hex(i < quality ? on : UI_COLOR_TRACK);
        if (!lv_color_eq(lv_obj_get_style_bg_color(d, LV_PART_MAIN), c)) lv_obj_set_style_bg_color(d, c, LV_PART_MAIN);
    }
}
