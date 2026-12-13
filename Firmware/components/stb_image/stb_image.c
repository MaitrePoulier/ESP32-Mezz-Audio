// stb_image (Sean Barrett, https://github.com/nothings/stb, v2.34, commit 1da9ade1e66195252114f5da497f244704a6c58d
// of 2026-11-19), public domain or MIT (see LICENSE), header unmodified.
// Used only as the software fallback of the cover art decoder (CoverArt.cpp): progressive JPEG and chroma samplings
// the S31 JPEG engine refuses (4:4:0, 4:1:1...). JPEG only, from memory; its buffers go to PSRAM.

#include "esp_heap_caps.h"

#define STBI_MALLOC(sz) heap_caps_malloc((sz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define STBI_REALLOC(p, newsz) heap_caps_realloc((p), (newsz), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define STBI_FREE(p) heap_caps_free(p)
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_FAILURE_STRINGS
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
