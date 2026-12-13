#ifndef _COVER_ART_H_
#define _COVER_ART_H_

// Cover art of the playing track: JPEG received over AVRCP (BIP, linked thumbnail, usually 200 x 200), decoded by the
// S31 hardware JPEG decoder, cropped to a square and scaled to COVER_ART_PX x COVER_ART_PX in RGB565 for LVGL.
// Two output images in PSRAM: the decoder writes the one not shown, the screen takes the new one when it is ready.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define COVER_ART_PX 126   // Side of the image on the player screen (inner height of the track card)

// Reception (BTC task): one JPEG at a time
void CoverArt_begin(void);                              // A new image is coming: drop what was received
void CoverArt_append(const uint8_t *data, size_t len);  // Next part of the JPEG
size_t CoverArt_received(void);                         // Bytes received so far

// Decoding (bt_app task, or the console for the built-in test image). Publishes the new image on success.
bool CoverArt_decode(void);                             // The JPEG received
bool CoverArt_decodeTest(bool software);                // Built-in test JPEG (four colours); software: stb_image
void CoverArt_clear(void);                              // No cover (any task)

// Screen (LVGL task): true when the published image changed since *gen (updated); *pixels: RGB565 image of
// COVER_ART_PX x COVER_ART_PX (stride COVER_ART_PX), nullptr for no cover. Valid until the next call that returns true.
bool CoverArt_take(uint32_t *gen, const uint16_t **pixels);

// Console
void CoverArt_printStatus(void);
bool CoverArt_pixel(int x, int y, uint8_t *r, uint8_t *g, uint8_t *b);   // Of the image shown (test)

#ifdef __cplusplus
}
#endif

#endif
