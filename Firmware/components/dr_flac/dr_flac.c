// dr_flac (David Reid, github.com/mackron/dr_libs, public domain / MIT No Attribution: see LICENSE), built here.
// Options: no stdio (the µSD player gives its own read / seek callbacks), Ogg FLAC kept, CRC checks kept (a damaged
// frame is detected), allocations in PSRAM unless small (decoder state and block buffers).

#include "esp_heap_caps.h"

static void *drflac_mezz_malloc(size_t size)
{
    void *p = NULL;
    if (size <= 16384) p = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (p == NULL) p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p;
}

static void *drflac_mezz_realloc(void *p, size_t size)
{
    return heap_caps_realloc(p, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

#define DRFLAC_MALLOC(sz) drflac_mezz_malloc(sz)
#define DRFLAC_REALLOC(p, sz) drflac_mezz_realloc((p), (sz))
#define DRFLAC_FREE(p) heap_caps_free(p)
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_WCHAR
#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"
