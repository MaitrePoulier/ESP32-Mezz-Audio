// µSD player: FLAC and MP3 files from the card -> dr_flac / minimp3 -> 32-bit stereo -> AudioOut (see SdPlayer.h).
//
// Task sd_play (core 0, priority 10, stack in PSRAM): requests, decoding, playlist. Core 0 is free of the Bluetooth
// and the WiFi in this mode (WebRadio's mode manager stops them). The card is read through stdio with a 64 KB
// buffer; the SDMMC interrupt stays on core 1.
//
// Decoders: dr_flac (David Reid, github.com/mackron/dr_libs, public domain / MIT No Attribution, components/dr_flac),
// rather than esp_audio_codec's FLAC decoder: it reads the file itself (seeking included), parses the metadata
// (Vorbis comments, pictures) and gives 32-bit left-justified samples (24-bit files sent bit-exact). MP3: our minimp3
// (public domain, CC0) with float output, file handling below (ID3, Xing / LAME gapless information).
//
// Position: what is heard is what was written minus what AudioOut still holds. The track shown changes when its
// first frame reaches the output, not when its decoding starts (gapless: the next track is decoded about 3 s ahead).

#include "SdPlayer.h"
#include "AudioOut.h"
#include "BtAudio.h"
#include "Console.h"
#include "CoverArt.h"
#include "MyWifi.h"
#include "SdCard.h"
#include "WebRadio.h"

#include <dirent.h>
#include <stdarg.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <atomic>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "dr_flac.h"        // dr_flac (public domain / MIT-0, David Reid)
#include "mezz_minimp3.h"   // minimp3 (public domain, CC0, github.com/lieff/minimp3) under our own symbol names

static const char *TAG = "SdPlay";

static constexpr uint32_t CHUNK_FRAMES = 1024;          // One dr_flac read
static constexpr uint32_t PCM_FRAMES = 1152;            // s_pcm: one dr_flac read or one MP3 frame
static constexpr uint32_t MAX_CHANNELS = 8;
static constexpr uint32_t FILL_MS = 3000;               // Kept ahead in AudioOut (gapless: next track decoded early)
static constexpr size_t FILE_BUF = 64 * 1024;           // stdio buffer (PSRAM)
static constexpr uint32_t PREV_RESTART_MS = 3000;       // "Previous" after this: restart the track
static constexpr int MAX_FILES = 2000;                  // Entries of one folder

enum ReqType : uint8_t { REQ_PLAY, REQ_PLAY_PATH, REQ_TOGGLE, REQ_STEP, REQ_STOP, REQ_SEEK, REQ_HALT };
struct Req {
    ReqType type;
    int arg;
    char path[SD_PLAYER_PATH_MAX];
};

// Track information (shown, or decoded ahead)
struct Info {
    bool valid;
    int index;
    char file[128];
    char codec[8];             // "FLAC", "MP3"
    char title[128], artist[96], album[96], track[8];
    uint32_t rate;
    uint8_t bits, channels;
    uint32_t kbps;
    uint64_t frames;           // Length
    int64_t start;             // Value of s_written when its first frame was (would have been) written
    bool picture;              // Its JPEG is in CoverArt's input buffer
};

static QueueHandle_t s_q = nullptr;
static SemaphoreHandle_t s_lock = nullptr;   // s_st
static SemaphoreHandle_t s_halted = nullptr;
static SdPlayer_status_t s_st = {};
static std::atomic<bool> s_active{false};

#define LOCKED(code)                            \
    do {                                        \
        xSemaphoreTake(s_lock, portMAX_DELAY);  \
        code;                                   \
        xSemaphoreGive(s_lock);                 \
    } while (0)

// sd_play task only
static char s_dir[SD_PLAYER_PATH_MAX];
static SdPlayer_entry_t *s_files = nullptr;  // FLAC files of s_dir (no folders)
static int s_count = 0;
static char s_cover_file[128];               // cover.jpg / folder.jpg / front.jpg of s_dir ("" if none)
static char s_cover_key[SD_PLAYER_PATH_MAX]; // Folder whose cover file is shown ("" : embedded picture or none)
static FILE *s_f = nullptr;
static char *s_fbuf = nullptr;
static drflac *s_flac = nullptr;
static bool s_open = false;                  // A track is open for decoding (FLAC or MP3)
static bool s_is_mp3 = false;
static Info s_dec = {};                      // Track being decoded
static Info s_shown = {}, s_next = {};       // Heard; decoded ahead, not heard yet
static int64_t s_written = 0;                // Frames written to AudioOut since the last flush
static bool s_wait_rate = false;             // s_dec has another rate: waiting for the buffer to play out
static drflac_int32 *s_raw = nullptr;        // dr_flac output, CHUNK_FRAMES x MAX_CHANNELS (PSRAM)
static int32_t *s_pcm = nullptr;             // Stereo, PCM_FRAMES (PSRAM)
static uint8_t s_state = SD_OFF;
static int64_t s_dec_us = 0;
static portMUX_TYPE s_clk_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_clk_pos_us = 0, s_clk_at_us = 0;   // SdPlayer_clock, updated by update_position
static uint64_t s_dec_frames = 0;

static void set_state(uint8_t state)
{
    s_state = state;
    LOCKED(s_st.state = state);
}

static void set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_error(const char *fmt, ...)
{
    char msg[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    ESP_LOGW(TAG, "%s", msg);
    LOCKED(strlcpy(s_st.error, msg, sizeof(s_st.error)));
}

// ============================================================================
// Folders
// ============================================================================

// Natural order, case ignored: "2 x" before "10 x"
static int natural_cmp(const char *a, const char *b)
{
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            while (*a == '0') a++;
            while (*b == '0') b++;
            size_t na = 0, nb = 0;
            while (isdigit((unsigned char)a[na])) na++;
            while (isdigit((unsigned char)b[nb])) nb++;
            if (na != nb) return na < nb ? -1 : 1;
            const int c = strncmp(a, b, na);
            if (c != 0) return c;
            a += na;
            b += nb;
            continue;
        }
        const int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return ca < cb ? -1 : 1;
        a++;
        b++;
    }
    return *a ? 1 : *b ? -1 : 0;
}

static int entry_cmp(const void *pa, const void *pb)
{
    const SdPlayer_entry_t *a = static_cast<const SdPlayer_entry_t *>(pa);
    const SdPlayer_entry_t *b = static_cast<const SdPlayer_entry_t *>(pb);
    if (a->dir != b->dir) return a->dir ? -1 : 1;
    return natural_cmp(a->name, b->name);
}

static bool has_ext(const char *name, const char *ext)
{
    const size_t n = strlen(name), e = strlen(ext);
    return n > e && strcasecmp(name + n - e, ext) == 0;
}

// Folders and FLAC files of dir, sorted; cover (optional) receives the name of the folder's cover image
static int list_dir(const char *dir, SdPlayer_entry_t **out, char *cover, size_t cover_size)
{
    *out = nullptr;
    if (cover != nullptr) cover[0] = 0;
    DIR *d = opendir(dir);
    if (d == nullptr) return -1;
    int cap = 64, n = 0;
    SdPlayer_entry_t *list =
        (SdPlayer_entry_t *)heap_caps_malloc(cap * sizeof(SdPlayer_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int cover_rank = 99;
    struct dirent *e;
    while (list != nullptr && (e = readdir(d)) != nullptr) {
        const char *name = e->d_name;
        if (name[0] == '.' || strcasecmp(name, "System Volume Information") == 0) continue;
        const bool is_dir = e->d_type == DT_DIR;
        if (!is_dir && cover != nullptr && (has_ext(name, ".jpg") || has_ext(name, ".jpeg"))) {
            // Preferred names first
            static const char *const names[] = {"cover", "folder", "front", "album"};
            for (int i = 0; i < 4 && i < cover_rank; i++) {
                const size_t l = strlen(names[i]);
                if (strncasecmp(name, names[i], l) == 0 && name[l] == '.') {
                    cover_rank = i;
                    strlcpy(cover, name, cover_size);
                }
            }
            continue;
        }
        if (!is_dir && !has_ext(name, ".flac") && !has_ext(name, ".mp3")) continue;
        if (strlen(name) >= sizeof(list[0].name)) continue;   // Too long for the list (rare)
        if (n == cap) {
            if (cap >= MAX_FILES) break;
            cap *= 2;
            SdPlayer_entry_t *bigger = (SdPlayer_entry_t *)heap_caps_realloc(list, cap * sizeof(SdPlayer_entry_t),
                                                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (bigger == nullptr) break;
            list = bigger;
        }
        strlcpy(list[n].name, name, sizeof(list[n].name));
        list[n].dir = is_dir;
        n++;
    }
    closedir(d);
    if (list == nullptr) return -1;
    qsort(list, n, sizeof(SdPlayer_entry_t), entry_cmp);
    *out = list;
    return n;
}

int SdPlayer_list(const char *dir, SdPlayer_entry_t **entries)
{
    if (!SdCard_isMounted()) {
        *entries = nullptr;
        return -1;
    }
    return list_dir(dir, entries, nullptr, 0);
}

void SdPlayer_freeList(SdPlayer_entry_t *entries) { heap_caps_free(entries); }

// Playlist = FLAC files of dir (folders dropped)
static bool load_playlist(const char *dir)
{
    SdPlayer_entry_t *all = nullptr;
    char cover[128];
    const int n = list_dir(dir, &all, cover, sizeof(cover));
    if (n < 0) {
        set_error("Dossier illisible : %s", dir);
        return false;
    }
    int files = 0;
    for (int i = 0; i < n; i++) {
        if (!all[i].dir) all[files++] = all[i];
    }
    heap_caps_free(s_files);
    s_files = all;
    s_count = files;
    strlcpy(s_dir, dir, sizeof(s_dir));
    strlcpy(s_cover_file, cover, sizeof(s_cover_file));
    LOCKED(strlcpy(s_st.dir, dir, sizeof(s_st.dir)); s_st.count = files);
    if (files == 0) {
        set_error("Aucun fichier FLAC ou MP3 dans %s", dir);
        return false;
    }
    ESP_LOGI(TAG, "Dossier %s : %d fichier(s) FLAC / MP3%s%s", dir, files, cover[0] ? ", pochette " : "", cover);
    return true;
}

// ============================================================================
// Decoder
// ============================================================================

// dr_flac passes one user pointer to all its callbacks
struct Ctx {
    FILE *f;
    Info *info;
};
static Ctx s_ctx;

static size_t read_cb(void *user, void *buf, size_t n) { return fread(buf, 1, n, static_cast<Ctx *>(user)->f); }

static drflac_bool32 seek_cb(void *user, int offset, drflac_seek_origin origin)
{
    const int whence = origin == DRFLAC_SEEK_SET ? SEEK_SET : origin == DRFLAC_SEEK_CUR ? SEEK_CUR : SEEK_END;
    return fseek(static_cast<Ctx *>(user)->f, offset, whence) == 0;
}

static drflac_bool32 tell_cb(void *user, drflac_int64 *cursor)
{
    const long p = ftell(static_cast<Ctx *>(user)->f);
    if (p < 0) return DRFLAC_FALSE;
    *cursor = p;
    return DRFLAC_TRUE;
}

// "KEY=value" of a Vorbis comment into dst if the key matches (case ignored)
static void comment(const char *c, uint32_t len, const char *key, char *dst, size_t size)
{
    const size_t k = strlen(key);
    if (len <= k || strncasecmp(c, key, k) != 0 || c[k] != '=') return;
    size_t n = len - k - 1;
    if (n >= size) n = size - 1;
    memcpy(dst, c + k + 1, n);
    dst[n] = 0;
}

static void meta_cb(void *user, drflac_metadata *m)
{
    Info *info = static_cast<Ctx *>(user)->info;
    if (m->type == DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) {
        drflac_vorbis_comment_iterator it;
        drflac_init_vorbis_comment_iterator(&it, m->data.vorbis_comment.commentCount,
                                            m->data.vorbis_comment.pComments);
        drflac_uint32 len;
        const char *c;
        while ((c = drflac_next_vorbis_comment(&it, &len)) != nullptr) {
            comment(c, len, "TITLE", info->title, sizeof(info->title));
            comment(c, len, "ARTIST", info->artist, sizeof(info->artist));
            comment(c, len, "ALBUM", info->album, sizeof(info->album));
            comment(c, len, "TRACKNUMBER", info->track, sizeof(info->track));
            if (info->artist[0] == 0) comment(c, len, "ALBUMARTIST", info->artist, sizeof(info->artist));
        }
    } else if (m->type == DRFLAC_METADATA_BLOCK_TYPE_PICTURE && m->data.picture.pPictureData != nullptr) {
        // The front cover, else the first JPEG picture; the S31 engine decodes baseline JPEG only
        const bool jpeg = m->data.picture.mimeLength >= 9 &&
                          (strncasecmp(m->data.picture.mime, "image/jpeg", 10) == 0 ||
                           strncasecmp(m->data.picture.mime, "image/jpg", 9) == 0);
        if (!jpeg) return;
        if (info->picture && m->data.picture.type != DRFLAC_PICTURE_TYPE_COVER_FRONT) return;
        CoverArt_begin();
        CoverArt_append(m->data.picture.pPictureData, m->data.picture.pictureDataSize);
        info->picture = true;
    }
}

// ============================================================================
// MP3: our minimp3 (public domain, CC0, components/minimp3) on the file, with what minimp3_ex.h does for files
// written here: ID3v2 / ID3v1 tags, Xing / Info header (length, seek table), LAME encoder delay and padding removed
// (gapless albums stay gapless). Float decoder output, sent in 32 bits.
// ============================================================================

static constexpr size_t MP3_IN = 16384;                 // Input buffer: several frames (1441 bytes at most)
static constexpr size_t ID3_MAX = 2 * 1024 * 1024;      // Largest ID3v2 tag read (covers included)

struct Mp3 {
    mp3dec_t *dec;          // 6.7 KB, internal SRAM (speed), only while an MP3 is open
    uint8_t *in;            // PSRAM
    size_t fill, pos;
    float *pcm;             // One frame, MINIMP3_MAX_SAMPLES_PER_FRAME (PSRAM), converted to 32 bits in place
    long audio_start, audio_end;   // File offsets of the frames (after ID3v2, before ID3v1)
    long first_frame;       // First audio frame (after the Xing / Info frame)
    uint32_t frame_samples; // 1152 (MPEG-1 layer III) or 576
    uint8_t toc[100];
    bool has_toc, eof;
    uint64_t skip;          // Samples (per channel) still to drop: encoder delay + decoder delay
    uint64_t valid;         // Samples (per channel) of real audio in the file; 0: unknown, play everything
    uint64_t out;           // Samples (per channel) given since the start of the file
    uint32_t kbps;          // First frame (CBR) or mean
};
static Mp3 s_mp3 = {};

// Text of an ID3v2 frame (encoding byte first) -> UTF-8
static void id3_text(const uint8_t *p, size_t len, char *dst, size_t size)
{
    size_t o = 0;
    if (len == 0 || size == 0) return;
    const uint8_t enc = p[0];
    p++;
    len--;
    auto put = [&](uint32_t c) {
        if (c < 0x80) {
            if (o + 1 < size) dst[o++] = (char)c;
        } else if (c < 0x800) {
            if (o + 2 < size) { dst[o++] = (char)(0xC0 | (c >> 6)); dst[o++] = (char)(0x80 | (c & 0x3F)); }
        } else if (c < 0x10000) {
            if (o + 3 < size) {
                dst[o++] = (char)(0xE0 | (c >> 12));
                dst[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
                dst[o++] = (char)(0x80 | (c & 0x3F));
            }
        } else if (o + 4 < size) {
            dst[o++] = (char)(0xF0 | (c >> 18));
            dst[o++] = (char)(0x80 | ((c >> 12) & 0x3F));
            dst[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            dst[o++] = (char)(0x80 | (c & 0x3F));
        }
    };
    if (enc == 1 || enc == 2) {
        // UTF-16 with BOM (1) or big-endian (2)
        bool be = enc == 2;
        size_t i = 0;
        if (enc == 1 && len >= 2) {
            if (p[0] == 0xFE && p[1] == 0xFF) { be = true; i = 2; }
            else if (p[0] == 0xFF && p[1] == 0xFE) { be = false; i = 2; }
        }
        for (; i + 1 < len; i += 2) {
            uint32_t c = be ? (p[i] << 8 | p[i + 1]) : (p[i + 1] << 8 | p[i]);
            if (c == 0) break;
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < len) {
                const uint32_t lo = be ? (p[i + 2] << 8 | p[i + 3]) : (p[i + 3] << 8 | p[i + 2]);
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i += 2;
            }
            put(c);
        }
    } else {
        for (size_t i = 0; i < len && p[i] != 0; i++) {
            if (enc == 3) {   // UTF-8 as is
                if (o + 1 < size) dst[o++] = (char)p[i];
            } else {
                put(p[i]);    // ISO-8859-1
            }
        }
    }
    dst[o] = 0;
}

static uint32_t syncsafe(const uint8_t *p) { return (uint32_t)p[0] << 21 | p[1] << 14 | p[2] << 7 | p[3]; }

// APIC (v2.3 / 2.4) or PIC (v2.2): the front cover, else the first JPEG
static void id3_picture(const uint8_t *p, size_t len, bool v22, Info &info)
{
    if (len < 4) return;
    const uint8_t enc = p[0];
    size_t i = 1;
    bool jpeg;
    if (v22) {
        jpeg = strncasecmp((const char *)p + 1, "JPG", 3) == 0;
        i = 4;
    } else {
        const char *mime = (const char *)p + 1;
        while (i < len && p[i] != 0) i++;
        jpeg = strncasecmp(mime, "image/jp", 8) == 0;
        i++;
    }
    if (i >= len) return;
    const uint8_t type = p[i++];
    // Description, terminated by one zero (Latin-1, UTF-8) or two (UTF-16)
    if (enc == 1 || enc == 2) {
        while (i + 1 < len && (p[i] != 0 || p[i + 1] != 0)) i += 2;
        i += 2;
    } else {
        while (i < len && p[i] != 0) i++;
        i++;
    }
    if (i + 2 >= len) return;
    if (!jpeg && !(p[i] == 0xFF && p[i + 1] == 0xD8)) return;
    if (info.picture && type != 3) return;
    CoverArt_begin();
    CoverArt_append(p + i, len - i);
    info.picture = true;
}

// ID3v2 at the start of the file: titles and cover; returns the size of the tag (0: none)
static long id3v2_read(FILE *f, Info &info)
{
    uint8_t h[10];
    if (fread(h, 1, 10, f) != 10 || memcmp(h, "ID3", 3) != 0 || h[3] < 2 || h[3] > 4) return 0;
    const uint32_t size = syncsafe(h + 6);
    const long total = 10 + (long)size + ((h[5] & 0x10) ? 10 : 0);   // Footer
    const size_t n = size < ID3_MAX ? size : ID3_MAX;
    uint8_t *tag = (uint8_t *)heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (tag == nullptr || fread(tag, 1, n, f) != n) {
        heap_caps_free(tag);
        return total;
    }
    const uint8_t ver = h[3];
    size_t pos = 0;
    if (h[5] & 0x40) {   // Extended header
        const uint32_t ext = ver == 4 ? syncsafe(tag) : ((uint32_t)tag[0] << 24 | tag[1] << 16 | tag[2] << 8 | tag[3]) + 4;
        pos = ext;
    }
    const size_t hdr = ver == 2 ? 6 : 10;
    while (pos + hdr <= n && tag[pos] != 0) {
        const uint8_t *fh = tag + pos;
        uint32_t len;
        if (ver == 2) len = (uint32_t)fh[3] << 16 | fh[4] << 8 | fh[5];
        else if (ver == 4) len = syncsafe(fh + 4);
        else len = (uint32_t)fh[4] << 24 | fh[5] << 16 | fh[6] << 8 | fh[7];
        if (len == 0 || pos + hdr + len > n) break;
        const uint8_t *d = fh + hdr;
        size_t dl = len;
        bool skip = false;
        if (ver == 3) skip = (fh[9] & 0xC0) != 0;               // Compressed or encrypted
        if (ver == 4) {
            skip = (fh[9] & 0x0E) != 0;                         // Compressed, encrypted or unsynchronised
            if ((fh[9] & 0x01) && dl >= 4) { d += 4; dl -= 4; } // Data length indicator
        }
        if (!skip) {
            const char *id = (const char *)fh;
            if (ver == 2) {
                if (!memcmp(id, "TT2", 3)) id3_text(d, dl, info.title, sizeof(info.title));
                else if (!memcmp(id, "TP1", 3)) id3_text(d, dl, info.artist, sizeof(info.artist));
                else if (!memcmp(id, "TAL", 3)) id3_text(d, dl, info.album, sizeof(info.album));
                else if (!memcmp(id, "TRK", 3)) id3_text(d, dl, info.track, sizeof(info.track));
                else if (!memcmp(id, "PIC", 3)) id3_picture(d, dl, true, info);
            } else {
                if (!memcmp(id, "TIT2", 4)) id3_text(d, dl, info.title, sizeof(info.title));
                else if (!memcmp(id, "TPE1", 4)) id3_text(d, dl, info.artist, sizeof(info.artist));
                else if (!memcmp(id, "TPE2", 4) && info.artist[0] == 0) id3_text(d, dl, info.artist, sizeof(info.artist));
                else if (!memcmp(id, "TALB", 4)) id3_text(d, dl, info.album, sizeof(info.album));
                else if (!memcmp(id, "TRCK", 4)) id3_text(d, dl, info.track, sizeof(info.track));
                else if (!memcmp(id, "APIC", 4)) id3_picture(d, dl, false, info);
            }
        }
        pos += hdr + len;
    }
    heap_caps_free(tag);
    return total;
}

// ID3v1 (last 128 bytes): titles if ID3v2 gave none; returns true if present
static bool id3v1_read(FILE *f, long size, Info &info)
{
    if (size < 128) return false;
    uint8_t t[128];
    if (fseek(f, size - 128, SEEK_SET) != 0 || fread(t, 1, 128, f) != 128 || memcmp(t, "TAG", 3) != 0) return false;
    auto field = [](const uint8_t *src, char *dst, size_t size) {
        uint8_t tmp[32];
        tmp[0] = 0;   // Latin-1
        memcpy(tmp + 1, src, 30);
        size_t n = 30;
        while (n > 0 && (src[n - 1] == ' ' || src[n - 1] == 0)) n--;
        if (n > 0) id3_text(tmp, n + 1, dst, size);
    };
    if (info.title[0] == 0) field(t + 3, info.title, sizeof(info.title));
    if (info.artist[0] == 0) field(t + 33, info.artist, sizeof(info.artist));
    if (info.album[0] == 0) field(t + 63, info.album, sizeof(info.album));
    return true;
}

static void mp3_close(void)
{
    heap_caps_free(s_mp3.dec);
    heap_caps_free(s_mp3.in);
    heap_caps_free(s_mp3.pcm);
    s_mp3 = {};
}

// Refills the input buffer from the file
static void mp3_fill(void)
{
    if (s_mp3.pos > 0) {
        memmove(s_mp3.in, s_mp3.in + s_mp3.pos, s_mp3.fill - s_mp3.pos);
        s_mp3.fill -= s_mp3.pos;
        s_mp3.pos = 0;
    }
    if (s_mp3.eof) return;
    const size_t room = MP3_IN - s_mp3.fill;
    if (room == 0) return;
    const long at = ftell(s_f);
    const long left = at >= 0 && at < s_mp3.audio_end ? s_mp3.audio_end - at : 0;
    const size_t want = (long)room < left ? room : (size_t)left;
    const size_t got = want ? fread(s_mp3.in + s_mp3.fill, 1, want, s_f) : 0;
    s_mp3.fill += got;
    if (got < want || (long)got >= left) s_mp3.eof = true;   // End of the frames (or read error)
}

static void mp3_seek_bytes(long offset)
{
    fseek(s_f, offset, SEEK_SET);
    s_mp3.fill = s_mp3.pos = 0;
    s_mp3.eof = false;
    mp3dec_init(s_mp3.dec);
}

// Opens the MP3 in s_f (size bytes); fills s_dec. start_frame: seek (approximate: Xing table or constant bit rate)
static bool mp3_open(long size, uint64_t &start_frame)
{
    s_mp3 = {};
    s_mp3.dec = (mp3dec_t *)heap_caps_malloc(sizeof(mp3dec_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_mp3.in = (uint8_t *)heap_caps_malloc(MP3_IN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_mp3.pcm = (float *)heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(float), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_mp3.dec == nullptr || s_mp3.in == nullptr || s_mp3.pcm == nullptr) {
        mp3_close();
        return false;
    }
    mp3dec_init(s_mp3.dec);
    s_mp3.audio_start = id3v2_read(s_f, s_dec);
    s_mp3.audio_end = id3v1_read(s_f, size, s_dec) ? size - 128 : size;
    if (s_mp3.audio_start >= s_mp3.audio_end) {
        mp3_close();
        return false;
    }
    mp3_seek_bytes(s_mp3.audio_start);
    mp3_fill();
    // First frame: format, and the Xing / Info header if there is one
    mp3dec_frame_info_t fi = {};
    const int samples = mp3dec_decode_frame(s_mp3.dec, s_mp3.in, (int)s_mp3.fill, nullptr, &fi);
    if (samples == 0 || fi.frame_bytes == 0 || fi.hz == 0) {
        mp3_close();
        return false;
    }
    const uint8_t *fr = s_mp3.in + fi.frame_offset;
    const size_t flen = (size_t)(fi.frame_bytes - fi.frame_offset);
    s_mp3.frame_samples = (uint32_t)samples;
    s_mp3.kbps = (uint32_t)fi.bitrate_kbps;
    s_mp3.first_frame = s_mp3.audio_start + fi.frame_offset;
    uint32_t frames = 0;
    int delay = 0, padding = 0;
    {
        // Side information size after the 4-byte header (+2 with CRC): MPEG-1 32 / 17 bytes, MPEG-2 / 2.5 17 / 9
        const bool mpeg1 = (fr[1] & 0x08) != 0, mono = (fr[3] & 0xC0) == 0xC0;
        const size_t side = mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17);
        const size_t at = 4 + ((fr[1] & 1) ? 0 : 2) + side;
        if (at + 120 < flen && (!memcmp(fr + at, "Xing", 4) || !memcmp(fr + at, "Info", 4))) {
            const uint8_t *t = fr + at;
            const uint32_t flags = (uint32_t)t[4] << 24 | t[5] << 16 | t[6] << 8 | t[7];
            t += 8;
            if (flags & 1) { frames = (uint32_t)t[0] << 24 | t[1] << 16 | t[2] << 8 | t[3]; t += 4; }
            if (flags & 2) t += 4;
            if (flags & 4) { memcpy(s_mp3.toc, t, 100); s_mp3.has_toc = true; t += 100; }
            if (flags & 8) t += 4;
            // LAME / Lavc extension: encoder delay and padding (12 bits each, 21 bytes in); the decoder adds 529
            if (*t != 0 && (size_t)(t - fr) + 24 < flen) {
                delay = ((t[21] << 4) | (t[22] >> 4)) + 529;
                padding = (((t[22] & 0x0F) << 8) | t[23]) - 529;
            }
            s_mp3.first_frame = s_mp3.audio_start + fi.frame_bytes;   // The Xing frame carries no audio
        }
    }
    s_dec.rate = (uint32_t)fi.hz;
    s_dec.bits = 16;   // Lossy: no bit depth of its own (shown as 16; decoded in float, sent in 32 bits)
    s_dec.channels = (uint8_t)fi.channels;
    const long bytes = s_mp3.audio_end - s_mp3.first_frame;
    if (frames != 0) {
        uint64_t total = (uint64_t)frames * s_mp3.frame_samples;
        s_mp3.skip = delay > 0 ? (uint64_t)delay : 0;
        total = total > s_mp3.skip ? total - s_mp3.skip : 0;
        if (padding > 0 && (uint64_t)padding < total) total -= padding;
        s_mp3.valid = total;
        s_dec.frames = total;
        if (total) s_mp3.kbps = (uint32_t)((uint64_t)bytes * 8 * fi.hz / total / 1000);
    } else if (s_mp3.kbps != 0) {
        s_dec.frames = (uint64_t)bytes * 8 * fi.hz / (s_mp3.kbps * 1000ull);   // Constant bit rate
    }
    s_dec.kbps = s_mp3.kbps;
    strlcpy(s_dec.codec, "MP3", sizeof(s_dec.codec));
    // Start: the first audio frame, or the seek point
    long at = s_mp3.first_frame;
    if (start_frame > 0 && s_dec.frames > start_frame) {
        const double f = (double)start_frame / (double)s_dec.frames;
        if (s_mp3.has_toc) {
            const double p = f * 100.0;
            const int i = p >= 99 ? 99 : (int)p;
            const double a = s_mp3.toc[i], b = i < 99 ? s_mp3.toc[i + 1] : 256.0;
            at = s_mp3.audio_start + (long)((a + (b - a) * (p - i)) / 256.0 * (double)(s_mp3.audio_end - s_mp3.audio_start));
        } else {
            at = s_mp3.first_frame + (long)(f * (double)bytes);
        }
        if (at < s_mp3.first_frame) at = s_mp3.first_frame;
        s_mp3.skip = 0;
        s_mp3.out = start_frame;
    } else {
        start_frame = 0;
    }
    mp3_seek_bytes(at);
    return true;
}

// Decodes the next frame into s_pcm (stereo, 32 bits). Returns the frames written; *end at the end of the file.
static uint32_t mp3_read(bool *end)
{
    *end = false;
    for (;;) {
        if (s_mp3.fill - s_mp3.pos < 2048 && !s_mp3.eof) mp3_fill();
        if (s_mp3.fill == s_mp3.pos) {
            *end = true;
            return 0;
        }
        mp3dec_frame_info_t fi = {};
        const int samples = mp3dec_decode_frame(s_mp3.dec, s_mp3.in + s_mp3.pos, (int)(s_mp3.fill - s_mp3.pos),
                                                s_mp3.pcm, &fi);
        if (fi.frame_bytes == 0) {
            if (s_mp3.eof) {
                *end = true;
                return 0;
            }
            // No frame in what is there (damaged data): drop it and read on
            s_mp3.pos = s_mp3.fill > 1024 ? s_mp3.fill - 1024 : s_mp3.pos;
            mp3_fill();
            continue;
        }
        s_mp3.pos += fi.frame_bytes;
        if (samples == 0) continue;   // Skipped data or the decoder's first frame after a seek
        uint32_t n = (uint32_t)samples, first = 0;
        if (s_mp3.skip > 0) {         // Encoder + decoder delay at the start
            const uint32_t k = s_mp3.skip >= n ? n : (uint32_t)s_mp3.skip;
            s_mp3.skip -= k;
            first = k;
            n -= k;
        }
        if (s_mp3.valid != 0) {       // Encoder padding at the end
            if (s_mp3.out >= s_mp3.valid) {
                *end = true;
                return 0;
            }
            if (s_mp3.out + n > s_mp3.valid) n = (uint32_t)(s_mp3.valid - s_mp3.out);
        }
        if (n == 0) continue;
        s_mp3.out += n;
        const int ch = fi.channels;
        int32_t *s32 = reinterpret_cast<int32_t *>(s_mp3.pcm);
        mezz_mp3_to_s32(s_mp3.pcm, s32, samples * ch);
        for (uint32_t i = 0; i < n; i++) {
            const int32_t *in = s32 + (first + i) * ch;
            s_pcm[2 * i] = in[0];
            s_pcm[2 * i + 1] = ch >= 2 ? in[1] : in[0];
        }
        return n;
    }
}

static void close_track(void)
{
    if (s_flac != nullptr) drflac_close(s_flac);
    s_flac = nullptr;
    if (s_is_mp3) mp3_close();
    s_is_mp3 = false;
    s_open = false;
    if (s_f != nullptr) fclose(s_f);
    s_f = nullptr;
    s_wait_rate = false;
}

static void publish_shown(void)
{
    const Info &i = s_shown;
    LOCKED(strlcpy(s_st.file, i.file, sizeof(s_st.file)); strlcpy(s_st.title, i.title, sizeof(s_st.title));
           strlcpy(s_st.artist, i.artist, sizeof(s_st.artist)); strlcpy(s_st.album, i.album, sizeof(s_st.album));
           strlcpy(s_st.track, i.track, sizeof(s_st.track)); s_st.index = i.index; s_st.rate_hz = i.rate;
           s_st.bits = i.bits; s_st.channels = i.channels; s_st.kbps = i.kbps;
           strlcpy(s_st.codec, i.codec, sizeof(s_st.codec));
           s_st.dur_ms = i.rate ? (uint32_t)(i.frames * 1000 / i.rate) : 0);
}

// Cover of the track now heard: its embedded picture, else the folder's image (decoded once per folder)
static void show_cover(void)
{
    if (s_shown.picture) {
        CoverArt_decode();
        s_cover_key[0] = 0;
        return;
    }
    if (s_cover_file[0] == 0) {
        CoverArt_clear();
        s_cover_key[0] = 0;
        return;
    }
    if (strcmp(s_cover_key, s_dir) == 0) return;   // Already shown
    char path[SD_PLAYER_PATH_MAX + 130];
    snprintf(path, sizeof(path), "%s/%s", s_dir, s_cover_file);
    FILE *f = fopen(path, "rb");
    if (f == nullptr) {
        CoverArt_clear();
        return;
    }
    CoverArt_begin();
    uint8_t *buf = (uint8_t *)heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t n;
    while (buf != nullptr && (n = fread(buf, 1, 16384, f)) > 0) CoverArt_append(buf, n);
    heap_caps_free(buf);
    fclose(f);
    CoverArt_decode();
    strlcpy(s_cover_key, s_dir, sizeof(s_cover_key));
}

// Empties AudioOut now (stop, skip, seek): the frames written count restarts
static void flush_output(void)
{
    AudioOut_flush();
    for (int i = 0; i < 40 && AudioOut_bufferedFrames() > 0; i++) vTaskDelay(pdMS_TO_TICKS(5));
    s_written = 0;
    s_next.valid = false;
}

// Opens the track index of the playlist. ahead: gapless, the previous track is still in AudioOut; otherwise the
// output was flushed and this track is heard at once (from start_frame). Unreadable files are skipped.
static bool open_track(int index, bool ahead, uint64_t start_frame)
{
    close_track();
    for (; index < s_count; index++, start_frame = 0) {
        char path[SD_PLAYER_PATH_MAX + 130];
        snprintf(path, sizeof(path), "%s/%s", s_dir, s_files[index].name);
        s_f = fopen(path, "rb");
        if (s_f == nullptr) {
            set_error("Impossible d'ouvrir %s", s_files[index].name);
            continue;
        }
        setvbuf(s_f, s_fbuf, _IOFBF, FILE_BUF);
        fseek(s_f, 0, SEEK_END);
        const long size = ftell(s_f);
        fseek(s_f, 0, SEEK_SET);
        s_dec = {};
        s_dec.index = index;
        strlcpy(s_dec.file, s_files[index].name, sizeof(s_dec.file));
        if (has_ext(s_dec.file, ".mp3")) {
            if (!mp3_open(size, start_frame)) {
                set_error("MP3 illisible : %s", s_files[index].name);
                fclose(s_f);
                s_f = nullptr;
                continue;
            }
            s_is_mp3 = true;
        } else {
            s_ctx = {s_f, &s_dec};
            s_flac = drflac_open_with_metadata(read_cb, seek_cb, tell_cb, meta_cb, &s_ctx, nullptr);
            if (s_flac == nullptr) {
                set_error("FLAC illisible : %s", s_files[index].name);
                fclose(s_f);
                s_f = nullptr;
                continue;
            }
            strlcpy(s_dec.codec, "FLAC", sizeof(s_dec.codec));
            s_dec.rate = s_flac->sampleRate;
            s_dec.bits = s_flac->bitsPerSample;
            s_dec.channels = s_flac->channels;
            s_dec.frames = s_flac->totalPCMFrameCount;
            if (s_dec.frames != 0 && s_dec.rate != 0) {
                s_dec.kbps = (uint32_t)((uint64_t)size * 8 * s_dec.rate / s_dec.frames / 1000);
            }
            if (start_frame > 0 && start_frame < s_dec.frames) drflac_seek_to_pcm_frame(s_flac, start_frame);
            else start_frame = 0;
        }
        s_open = true;
        s_dec.valid = true;
        if (s_dec.title[0] == 0) {
            strlcpy(s_dec.title, s_dec.file, sizeof(s_dec.title));
            char *dot = strrchr(s_dec.title, '.');
            if (dot != nullptr) *dot = 0;
        }
        ESP_LOGI(TAG, "%d/%d %s : %s %" PRIu32 " Hz, %u bits, %u canal(aux), %" PRIu32 " s, %" PRIu32 " kb/s%s",
                 index + 1, s_count, s_dec.file, s_dec.codec, s_dec.rate, s_dec.bits, s_dec.channels,
                 s_dec.rate ? (uint32_t)(s_dec.frames / s_dec.rate) : 0, s_dec.kbps,
                 s_dec.picture ? ", pochette intégrée" : "");
        s_dec.start = s_written - (int64_t)start_frame;
        if (ahead) {
            // Gapless if the format is the same; otherwise the buffer plays out first (s_wait_rate)
            if (s_dec.rate != AudioOut_sampleRate()) {
                AudioOut_endOfStream();
                s_wait_rate = true;
            }
            s_next = s_dec;
        } else {
            AudioOut_setSampleRate(s_dec.rate);   // Waits until applied (flushes: the output is empty anyway)
            s_shown = s_dec;
            s_next.valid = false;
            publish_shown();
            show_cover();
        }
        LOCKED(s_st.error[0] = 0);
        return true;
    }
    return false;
}

// Starts the playlist at index (output flushed)
static void play_index(int index, uint64_t start_frame)
{
    flush_output();
    AudioOut_setPaused(false);
    if (index < 0) index = 0;
    if (!open_track(index, false, start_frame)) {
        set_state(SD_ERROR);
        return;
    }
    set_state(SD_PLAYING);
}

static void stop_playing(uint8_t state)
{
    close_track();
    flush_output();
    AudioOut_setPaused(false);
    s_dec.valid = false;
    set_state(state);
}

// ============================================================================
// Task
// ============================================================================

static bool enter_mode(void)
{
    if (s_state != SD_OFF) return true;
    set_state(SD_SWITCHING);
    s_active = true;
    if (!WebRadio_enterSd()) {
        set_error("Changement de source impossible");
        s_active = WebRadio_source() == AUDIO_SOURCE_SD;
        set_state(s_active ? SD_ERROR : SD_OFF);
        return false;
    }
    set_state(SD_IDLE);
    return true;
}

static bool card_ready(void)
{
    if (SdCard_isMounted()) return true;
    if (SdCard_mount() == ESP_OK) return true;
    set_error("Pas de carte µSD lisible");
    return false;
}

static void handle(const Req &r)
{
    switch (r.type) {
        case REQ_PLAY:
        case REQ_PLAY_PATH: {
            if (!enter_mode()) return;
            if (!card_ready()) {
                stop_playing(SD_ERROR);
                return;
            }
            char dir[SD_PLAYER_PATH_MAX];
            strlcpy(dir, r.path, sizeof(dir));
            int index = r.arg;
            if (r.type == REQ_PLAY_PATH && has_ext(dir, ".flac")) {
                // A file: its folder is the playlist, starting from it
                char *slash = strrchr(dir, '/');
                char name[128];
                strlcpy(name, slash != nullptr ? slash + 1 : dir, sizeof(name));
                if (slash != nullptr) *slash = 0;
                if (!load_playlist(dir)) {
                    stop_playing(SD_ERROR);
                    return;
                }
                index = 0;
                for (int i = 0; i < s_count; i++) {
                    if (strcmp(s_files[i].name, name) == 0) index = i;
                }
            } else if (!load_playlist(dir)) {
                stop_playing(SD_ERROR);
                return;
            }
            close_track();
            play_index(index < s_count ? index : 0, 0);
            break;
        }
        case REQ_TOGGLE:
            if (s_state == SD_PLAYING) {
                AudioOut_setPaused(true);
                set_state(SD_PAUSED);
            } else if (s_state == SD_PAUSED) {
                AudioOut_setPaused(false);
                set_state(SD_PLAYING);
            } else if ((s_state == SD_IDLE || s_state == SD_ERROR) && s_count > 0) {
                play_index(s_shown.valid ? s_shown.index : 0, 0);
            } else if (s_state == SD_OFF && s_dir[0] != 0 && s_count > 0) {
                if (enter_mode()) play_index(s_shown.valid ? s_shown.index : 0, 0);
            }
            break;
        case REQ_STEP: {
            if (s_state != SD_PLAYING && s_state != SD_PAUSED && s_state != SD_IDLE) return;
            if (s_count == 0) return;
            int i = s_shown.valid ? s_shown.index : 0;
            if (r.arg < 0) {
                uint32_t pos = 0;
                LOCKED(pos = s_st.pos_ms);
                if (pos < PREV_RESTART_MS) i--;
            } else {
                i++;
            }
            if (i < 0) i = 0;
            if (i >= s_count) return;   // Last track: "next" does nothing
            const bool paused = s_state == SD_PAUSED;
            close_track();
            play_index(i, 0);
            if (paused && s_state == SD_PLAYING) {
                AudioOut_setPaused(true);
                set_state(SD_PAUSED);
            }
            break;
        }
        case REQ_STOP:
            if (s_state != SD_OFF) stop_playing(SD_IDLE);
            break;
        case REQ_SEEK:
            if ((s_state == SD_PLAYING || s_state == SD_PAUSED) && s_shown.valid && s_shown.rate != 0) {
                const bool paused = s_state == SD_PAUSED;
                close_track();
                play_index(s_shown.index, (uint64_t)(uint32_t)r.arg * s_shown.rate / 1000);
                if (paused && s_state == SD_PLAYING) {
                    AudioOut_setPaused(true);
                    set_state(SD_PAUSED);
                }
            }
            break;
        case REQ_HALT:
            stop_playing(SD_OFF);
            CoverArt_clear();
            s_cover_key[0] = 0;
            s_active = false;
            xSemaphoreGive(s_halted);
            break;
    }
}

// Position of what is heard; switch to the next track when it reaches the output
static void update_position(void)
{
    if (s_state != SD_PLAYING && s_state != SD_PAUSED) return;
    const uint32_t buffered = AudioOut_bufferedFrames();
    const int64_t played = s_written - buffered, now = esp_timer_get_time();
    if (s_next.valid && played >= s_next.start) {
        s_shown = s_next;
        s_next.valid = false;
        publish_shown();
        show_cover();
    }
    const uint32_t rate = s_shown.rate ? s_shown.rate : 1;
    int64_t pos = played - s_shown.start;
    if (pos < 0) pos = 0;
    LOCKED(s_st.pos_ms = (uint32_t)(pos * 1000 / rate); s_st.buffer_ms = AudioOut_bufferedMs());
    // At the DAC: what the I2S DMA still holds is not heard yet
    const int64_t heard = played - s_shown.start - AudioOut_dmaFrames();
    taskENTER_CRITICAL(&s_clk_lock);
    s_clk_pos_us = heard > 0 ? heard * 1000000 / rate : 0;
    s_clk_at_us = now;
    taskEXIT_CRITICAL(&s_clk_lock);
    // End of the playlist: everything was heard
    if (!s_open && !s_next.valid && buffered == 0 && s_state == SD_PLAYING) {
        ESP_LOGI(TAG, "Fin du dossier");
        set_state(SD_IDLE);
    }
}

// Decodes one chunk into AudioOut; at the end of the track opens the next one (gapless)
static void decode_chunk(void)
{
    const int64_t t0 = esp_timer_get_time();
    uint64_t n;
    bool end;
    if (s_is_mp3) {
        n = mp3_read(&end);
    } else {
        n = drflac_read_pcm_frames_s32(s_flac, CHUNK_FRAMES, s_raw);
        end = n < CHUNK_FRAMES;
        const uint32_t ch = s_dec.channels;
        for (uint32_t i = 0; i < n; i++) {
            const drflac_int32 *in = s_raw + i * ch;
            s_pcm[2 * i] = in[0];
            s_pcm[2 * i + 1] = ch >= 2 ? in[1] : in[0];   // Mono: both sides; more than 2: front left / right
        }
    }
    s_dec_us += esp_timer_get_time() - t0;
    s_dec_frames += n;
    if (n > 0) {
        uint32_t done = 0;
        while (done < n) {
            const size_t w = AudioOut_write32(s_pcm + 2 * done, n - done);
            done += w;
            if (w == 0) vTaskDelay(pdMS_TO_TICKS(5));
        }
        s_written += (int64_t)n;
    }
    // Load: decoding time / audio time over ~2 s
    if (s_dec.rate != 0 && s_dec_frames >= 2ull * s_dec.rate) {
        const uint32_t pct = (uint32_t)(s_dec_us * s_dec.rate / 10000 / (int64_t)s_dec_frames);
        LOCKED(s_st.dec_load_pct = (uint8_t)(pct > 255 ? 255 : pct));
        s_dec_us = 0;
        s_dec_frames = 0;
    }
    if (end) {
        if (!s_is_mp3 && s_flac->currentPCMFrame < s_dec.frames) {
            LOCKED(s_st.dec_errors++);
            ESP_LOGW(TAG, "%s : fin de lecture à %" PRIu64 " / %" PRIu64 " (fichier abîmé ?)", s_dec.file,
                     (uint64_t)s_flac->currentPCMFrame, s_dec.frames);
        }
        const int next = s_dec.index + 1;
        close_track();
        if (next >= s_count || !open_track(next, true, 0)) {
            AudioOut_endOfStream();   // The last frames are played out, no underrun counted
            s_dec.valid = false;
        }
    }
}

static void task(void *)
{
    Req r;
    for (;;) {
        const bool decoding = s_open && !s_wait_rate &&
                              (s_state == SD_PLAYING || s_state == SD_PAUSED);
        if (xQueueReceive(s_q, &r, decoding ? 0 : pdMS_TO_TICKS(50)) == pdTRUE) {
            handle(r);
            continue;
        }
        update_position();
        if (!s_open || (s_state != SD_PLAYING && s_state != SD_PAUSED)) continue;
        if (s_wait_rate) {
            // Format change between two tracks: once the previous one is played out, the DAC clock changes
            if (AudioOut_bufferedFrames() == 0) {
                if (s_state == SD_PAUSED) continue;
                vTaskDelay(pdMS_TO_TICKS(30));   // DMA buffers (46 ms at 44.1 kHz) mostly played
                AudioOut_setSampleRate(s_dec.rate);
                // Frames count from 0 again (empty output); the new track may already be the one shown
                s_written = 0;
                s_dec.start = 0;
                s_next.start = 0;
                if (s_shown.index == s_dec.index) s_shown.start = 0;
                s_wait_rate = false;
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            continue;
        }
        if (AudioOut_bufferedMs() >= FILL_MS || AudioOut_freeFrames() < PCM_FRAMES) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        decode_chunk();
    }
}

// ============================================================================
// API
// ============================================================================

static void post(ReqType type, int arg, const char *path = nullptr, bool front = false)
{
    if (s_q == nullptr) return;
    Req *r = (Req *)heap_caps_calloc(1, sizeof(Req), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == nullptr) return;
    r->type = type;
    r->arg = arg;
    if (path != nullptr) strlcpy(r->path, path, sizeof(r->path));
    const BaseType_t ok = front ? xQueueSendToFront(s_q, r, pdMS_TO_TICKS(100)) : xQueueSend(s_q, r, 0);
    if (ok != pdTRUE) ESP_LOGW(TAG, "Demande ignorée : file pleine");
    heap_caps_free(r);
}

void SdPlayer_play(const char *dir, int index) { post(REQ_PLAY, index, dir); }
void SdPlayer_playPath(const char *path) { post(REQ_PLAY_PATH, 0, path); }
void SdPlayer_toggle(void) { post(REQ_TOGGLE, 0); }
void SdPlayer_step(int dir) { post(REQ_STEP, dir); }
void SdPlayer_stop(void) { post(REQ_STOP, 0); }
void SdPlayer_seek(uint32_t ms) { post(REQ_SEEK, (int)ms); }

void SdPlayer_halt(void)
{
    if (s_q == nullptr || !s_active.load()) return;
    xSemaphoreTake(s_halted, 0);
    post(REQ_HALT, 0, nullptr, true);
    if (xSemaphoreTake(s_halted, pdMS_TO_TICKS(5000)) != pdTRUE) ESP_LOGE(TAG, "Arrêt du lecteur : pas de réponse");
}

void SdPlayer_init(void)
{
    if (s_q != nullptr) return;
    s_lock = xSemaphoreCreateMutex();
    s_halted = xSemaphoreCreateBinary();
    s_fbuf = (char *)heap_caps_malloc(FILE_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_raw = (drflac_int32 *)heap_caps_malloc(CHUNK_FRAMES * MAX_CHANNELS * sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_pcm = (int32_t *)heap_caps_malloc(PCM_FRAMES * 2 * sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    strlcpy(s_dir, SD_PLAYER_ROOT, sizeof(s_dir));
    s_q = xQueueCreateWithCaps(4, sizeof(Req), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    // 32 KB: minimp3 keeps its 16 KB scratch on the stack
    xTaskCreatePinnedToCoreWithCaps(task, "sd_play", 32768, NULL, 10, NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

// ============================================================================
// Status
// ============================================================================

void SdPlayer_getStatus(SdPlayer_status_t *status)
{
    if (s_lock == nullptr) {
        *status = {};
        return;
    }
    LOCKED(*status = s_st);
}

bool SdPlayer_clock(int64_t *pos_us, int64_t *at_us)
{
    taskENTER_CRITICAL(&s_clk_lock);
    *pos_us = s_clk_pos_us;
    *at_us = s_clk_at_us;
    taskEXIT_CRITICAL(&s_clk_lock);
    return s_state == SD_PLAYING;
}

bool SdPlayer_isActive(void) { return s_active.load(); }

const char *SdPlayer_stateName(uint8_t state)
{
    switch (state) {
        case SD_OFF: return "ARRÊTÉ";
        case SD_SWITCHING: return "BASCULE";
        case SD_IDLE: return "ATTENTE";
        case SD_PLAYING: return "LECTURE";
        case SD_PAUSED: return "PAUSE";
        case SD_ERROR: return "ERREUR";
        default: return "?";
    }
}

void SdPlayer_printStatus(void)
{
    SdPlayer_status_t st;
    SdPlayer_getStatus(&st);
    console_section("Lecteur µSD");
    console_row("État", "%s", SdPlayer_stateName(st.state));
    console_row("Dossier", "%s (%d fichier(s) FLAC / MP3)", st.dir[0] ? st.dir : "-", st.count);
    if (st.file[0]) {
        console_row("Piste", "%d/%d %s", st.index + 1, st.count, st.file);
        console_row("Titre", "%s", st.title);
        console_row("Artiste / album", "%s / %s", st.artist, st.album);
        console_row("Format", "%s %" PRIu32 " Hz, %u bits, %u canal(aux), %" PRIu32 " kb/s", st.codec, st.rate_hz,
                    st.bits, st.channels, st.kbps);
        console_row("Position", "%" PRIu32 ":%02" PRIu32 " / %" PRIu32 ":%02" PRIu32, st.pos_ms / 60000,
                    st.pos_ms / 1000 % 60, st.dur_ms / 60000, st.dur_ms / 1000 % 60);
        console_row("Décodage", "charge %u %%, %" PRIu32 " fin(s) anticipée(s)", st.dec_load_pct, st.dec_errors);
        console_row("Tampon", "%" PRIu32 " ms", st.buffer_ms);
    }
    if (st.error[0]) console_row("Dernière erreur", "%s", st.error);
}

// ============================================================================
// Download (console, tests)
// ============================================================================

struct Download {
    const char *url;
    const char *dest;
    TaskHandle_t caller;
    bool ok;
};

static void download_task(void *arg)
{
    Download *d = static_cast<Download *>(arg);
    d->ok = false;
    esp_http_client_config_t cfg = {};
    cfg.url = d->url;
    cfg.timeout_ms = 10000;
    cfg.buffer_size = 4096;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    FILE *f = nullptr;
    char *buf = (char *)heap_caps_malloc(32768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (c != nullptr && buf != nullptr && esp_http_client_open(c, 0) == ESP_OK) {
        const int64_t len = esp_http_client_fetch_headers(c);
        const int code = esp_http_client_get_status_code(c);
        if (code != 200) {
            printf("HTTP %d\n", code);
        } else if ((f = fopen(d->dest, "wb")) == nullptr) {
            printf("Impossible de créer %s\n", d->dest);
        } else {
            const int64_t t0 = esp_timer_get_time();
            int64_t total = 0, next_print = 1 << 20;
            int n;
            while ((n = esp_http_client_read(c, buf, 32768)) > 0) {
                if (fwrite(buf, 1, n, f) != (size_t)n) {
                    printf("Erreur d'écriture (carte pleine ?)\n");
                    total = -1;
                    break;
                }
                total += n;
                if (total >= next_print) {
                    printf("  %" PRId64 " Ko\n", total / 1024);
                    next_print += 1 << 20;
                }
            }
            fclose(f);
            const double s = (esp_timer_get_time() - t0) / 1e6;
            d->ok = total > 0 && (len <= 0 || total == len);
            printf("%s : %" PRId64 " octets en %.1f s (%.0f Ko/s)%s\n", d->dest, total, s, total / 1024.0 / s,
                   d->ok ? "" : " INCOMPLET");
        }
    } else {
        printf("Connexion impossible : %s\n", d->url);
    }
    heap_caps_free(buf);
    if (c != nullptr) esp_http_client_cleanup(c);
    xTaskNotifyGive(d->caller);
    vTaskDelete(NULL);
}

bool SdPlayer_download(const char *url, const char *dest_path)
{
    if (!MyWifiStreamConnected()) {
        printf("WiFi non connecté : passez d'abord en mode radio (radio play n, puis radio stop)\n");
        return false;
    }
    if (!card_ready()) return false;
    Download d = {url, dest_path, xTaskGetCurrentTaskHandle(), false};
    if (xTaskCreatePinnedToCoreWithCaps(download_task, "sd_get", 8192, &d, 5, NULL, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        return false;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return d.ok;
}
