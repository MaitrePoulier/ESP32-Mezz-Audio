#pragma GCC diagnostic ignored "-Wdeprecated-enum-enum-conversion"
#pragma GCC diagnostic ignored "-Wenum-conversion"

#include "Console.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include "esp_rom_crc.h"
#include <fcntl.h>
#include <stdlib.h>
#include <stdarg.h>
#include <math.h>
#include <string>
#include "Config.h"

#include "esp_console.h"
#include "linenoise/linenoise.h"
#include "esp_chip_info.h"
#include "esp_mac.h"
#include "esp_app_desc.h"
#include "esp_idf_version.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "ESP32.h"
#include "MyWifi.h"
#include "lvgl.h"
#include "LcdDriver.h"
#include "GuiEngine.h"
#include "FuelGauge.h"
#include "SdCard.h"
#include "AudioOut.h"
#include "BtAudio.h"
#include "WebRadio.h"
#include "SdPlayer.h"
#include "VideoPlayer.h"
#include "CoverArt.h"
#include "MusicScreen.h"
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "nvs.h"
#include "psa/crypto.h"

// ============================================================================
// COMMON DISPLAY: banner, sections and aligned "label  value" rows
// ============================================================================

// Coloured stars of the banner
static void print_colored_stars(int count) {
    for (int i = 0; i < count; i++) {
        int color_index = (abs(console_random()) % 216) + 16;
        printf("\033[38;5;%dm*", color_index);
    }
    printf(AINSIrst);
}

// Shown at the end of the initialisation (console_start). The terminal is not cleared, so that the boot messages
// stay visible (µSD card missing, WiFi, time...).
void console_displayIntro(void) {
    print_colored_stars(57); printf("\n");
    printf("   Use Tera Term in ANSI mode to support up/down arrows \n");
    printf("           Look nice with Consolas Font in 14           \n");
    printf("               ESP32-S31-WROOM-3-N16R16V                \n");
    print_colored_stars(57); printf("\n");
}

static constexpr int SECTION_WIDTH = 56;   // Section title underlined up to this column
static constexpr int LABEL_WIDTH = 21;     // Column of the values

// Number of characters shown for a UTF-8 text (continuation bytes 10xxxxxx do not count)
static int utf8_columns(const char *s) {
    int n = 0;
    for (; *s; s++) n += ((*s & 0xC0) != 0x80);
    return n;
}

void console_section(const char *title) {
    printf("\n" BCYN "── %s ", title);
    for (int i = utf8_columns(title) + 4; i < SECTION_WIDTH; i++) printf("─");
    printf(AINSIrst "\n");
}

void console_row(const char *label, const char *format, ...) {
    printf("  %s", label);
    for (int i = utf8_columns(label); i < LABEL_WIDTH; i++) putchar(' ');
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
}

char *console_safe_text(char *dst, size_t size, const char *src) {
    if (size == 0) return dst;
    size_t i = 0;
    for (; src[i] != '\0' && i + 1 < size; i++) {
        const unsigned char c = (unsigned char)src[i];
        dst[i] = (c < 0x20 || c == 0x7F) ? '?' : (char)c;
    }
    dst[i] = '\0';
    return dst;
}

// ============================================================================
// COMMANDS AND SUB-COMMANDS: one table per command. The help ('help'), the hint, the usage and the argument-count
// check all come from these tables (dispatch, register_command).
// Rules: without an argument, the default sub-command (a status, never a long or destructive action) or the usage
// if the command has none; unknown sub-command or wrong arguments: usage and error code.
// ============================================================================

static constexpr int USAGE_ERROR = -1;                 // Returned by a sub-command: invalid arguments

struct subcmd_t {
    const char *name;
    const char *args;                  // Notation: [optional] <value> a|b ("": no argument)
    uint8_t min_args, max_args;        // Number of arguments after the sub-command name
    int (*func)(int argc, char **argv);   // argv[0] = sub-command name
    const char *help;                  // One sentence, in English
};

struct command_t {
    const char *name;
    const char *summary;               // One sentence, in English
    const subcmd_t *subs;              // nullptr: command without argument (func)
    uint8_t count;
    int8_t default_sub;                // Index run without an argument; -1: sub-command required
    int (*func)(int argc, char **argv);
};

// "[a|b|c]" (optional sub-command) or "<a|b|c>" (required)
static void build_hint(const command_t *c, char *buf, size_t size) {
    size_t len = snprintf(buf, size, "%c", c->default_sub >= 0 ? '[' : '<');
    for (int i = 0; i < c->count && len < size; i++) {
        len += snprintf(buf + len, size - len, "%s%s", i ? "|" : "", c->subs[i].name);
    }
    if (len < size) snprintf(buf + len, size - len, "%c", c->default_sub >= 0 ? ']' : '>');
}

static void print_usage(const command_t *c, const subcmd_t *s) {
    if (s != nullptr) {
        printf("Usage: %s %s%s%s\n", c->name, s->name, s->args[0] ? " " : "", s->args);
    } else if (c->subs != nullptr) {
        char hint[96];
        build_hint(c, hint, sizeof(hint));
        printf("Usage: %s %s\n", c->name, hint);
    } else {
        printf("Usage: %s   (no argument)\n", c->name);
    }
    printf("       'help %s' for details\n", c->name);
}

static int dispatch(void *context, int argc, char **argv) {
    const command_t *c = (const command_t *)context;
    if (c->subs == nullptr) {
        if (argc > 1) { print_usage(c, nullptr); return 1; }
        return c->func(argc, argv);
    }
    const subcmd_t *s = nullptr;
    if (argc < 2) {
        if (c->default_sub < 0) { print_usage(c, nullptr); return 1; }
        s = &c->subs[c->default_sub];
    } else {
        for (int i = 0; i < c->count && s == nullptr; i++) {
            if (strcasecmp(argv[1], c->subs[i].name) == 0) s = &c->subs[i];
        }
        if (s == nullptr) {
            printf("Unknown subcommand '%s'\n", argv[1]);
            print_usage(c, nullptr);
            return 1;
        }
    }
    const int nargs = (argc >= 2) ? argc - 2 : 0;
    if (nargs < s->min_args || nargs > s->max_args) { print_usage(c, s); return 1; }

    char *default_argv[] = {(char *)s->name, nullptr};
    const int ret = (argc >= 2) ? s->func(argc - 1, argv + 1) : s->func(1, default_argv);
    if (ret == USAGE_ERROR) { print_usage(c, s); return 1; }
    return ret;
}

// Help text wrapped here into lines of at most HELP_LINE bytes. 'help' passes it to arg_print_formatted (argtable3),
// which wraps again at 77 bytes: when its break falls on a '\n', it prints a blank line. With short lines that all
// start with a non-blank character followed by a space ("- " or no-break space + spaces), the break always falls
// after the '\n'.
static constexpr size_t HELP_LINE = 72;
static constexpr const char *HELP_ITEM = "- ";                  // Start of a sub-command line
static constexpr const char *HELP_NEXT = "\xC2\xA0   ";          // Continuation: no-break space (U+00A0) + 3 spaces

static void help_append(std::string &out, const char *prefix, const std::string &text) {
    std::string line = prefix;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find(' ', pos);
        if (end == std::string::npos) end = text.size();
        const std::string word = text.substr(pos, end - pos);
        if (line.size() > strlen(prefix) && line.size() + 1 + word.size() > HELP_LINE) {
            out += line + "\n";
            line = HELP_NEXT;
        } else if (line.size() > strlen(prefix)) {
            line += ' ';
        }
        line += word;
        pos = end + 1;
    }
    out += line;
}

// Registers a command: help = summary + one line per sub-command (kept forever by esp_console, in PSRAM if possible:
// internal SRAM is needed by the WiFi), hint copied by esp_console
static void register_command(const command_t *c) {
    std::string text;
    help_append(text, "", c->summary);
    for (int i = 0; i < c->count; i++) {
        const subcmd_t &s = c->subs[i];
        text += "\n";
        help_append(text, HELP_ITEM, std::string(s.name) + (s.args[0] ? " " : "") + s.args +
                                     (i == c->default_sub ? " (default)" : "") + ": " + s.help);
    }
    char *help = (char *)heap_caps_malloc_prefer(text.size() + 1, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    assert(help != nullptr);
    memcpy(help, text.c_str(), text.size() + 1);
    char hint[96];
    if (c->subs != nullptr) build_hint(c, hint, sizeof(hint));
    const esp_console_cmd_t cmd = {
        .command = c->name, .help = help, .hint = c->subs != nullptr ? hint : nullptr, .func = nullptr,
        .argtable = nullptr, .func_w_context = &dispatch, .context = (void *)c
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

#define COUNT_OF(a) ((uint8_t)(sizeof(a) / sizeof((a)[0])))

// ============================================================================
// restart, detail
// ============================================================================

static int cmd_restart(int argc, char **argv) {
    esp_restart();
    return 0;
}

// Whole system status (former commands detail, crash, batt and temp)
static int cmd_detail(int argc, char **argv) {
    // Measurements first: the first ESP32_ReadTemp installs the sensor and logs a line, which must not cut the table
    const float esp_temp = ESP32_ReadTemp();

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    const uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000);

    console_section(ESP32_model_str());
    console_row("Rév. uCtrl", "v%d.%d, %d MHz", chip.revision / 100, chip.revision % 100, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    console_row("MAC WiFi", "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    console_row("Dernier reset", "%s", ESP32_reset_reason_str());
    console_row("En marche depuis", "%lu:%02lu:%02lu", (unsigned long)(up / 3600), (unsigned long)(up / 60 % 60),
                (unsigned long)(up % 60));

    console_section("Mémoire");
    console_row("SRAM interne", "%.1f Ko libres, plus grand bloc %.1f Ko",
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024.0,
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024.0);
    console_row("PSRAM", "%.1f Mo libres, plus grand bloc %.1f Mo",
                heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1048576.0,
                heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1048576.0);

    console_section("Logiciel");
    char elf_sha[9];
    esp_app_get_elf_sha256(elf_sha, sizeof(elf_sha));
    console_row("Firmware", "%s (ELF %s)", esp_app_get_description()->version, elf_sha);
    console_row("ESP-IDF", "v%d.%d.%d (%s)", ESP_IDF_VERSION_MAJOR, ESP_IDF_VERSION_MINOR, ESP_IDF_VERSION_PATCH,
                esp_get_idf_version());
    console_row("LVGL", "%d.%d.%d", lv_version_major(), lv_version_minor(), lv_version_patch());

    int ret = 0;
    console_section("Batterie (MAX17055)");
    FuelGauge_t battery;
    const esp_err_t err = FuelGauge_read(&battery);
    if (err != ESP_OK) {
        console_row("Erreur", "%s", esp_err_to_name(err));
        ret = 1;
    } else {
        console_row("Charge", "%.1f %% (%s)", battery.soc_percent,
                    FuelGauge_stateStr(FuelGauge_state(&battery)));   // State as on the screen and in the CSV
        console_row("Capacité restante", "%.0f mAh", battery.rep_cap_mAh);
        console_row("Tension", "%.3f V", battery.voltage_V);
        console_row("Courant", "%+.1f mA (négatif = décharge)", battery.current_mA);
        if (battery.tte_s >= 0) console_row("Autonomie (TTE)", "%.2f h", battery.tte_s / 3600.0f);
        else                    console_row("Autonomie (TTE)", "-- (pas en décharge)");
        // Wear: the two cells in parallel are seen as one; Age and RCell are learned over full cycles
        FuelGaugeHealth_t health;
        if (FuelGauge_readHealth(&health) == ESP_OK) {
            console_row("Santé (Age)", "%.0f %% de la capacité nominale (apprise sur des cycles complets)",
                        health.age_pct);
            console_row("Résistance interne", "%.0f mΩ (estimée)", health.rcell_mohm);
            console_row("Cycles", "%.2f", health.cycles);
            console_row("Tension min / max", "%.2f / %.2f V depuis la mise sous tension du MAX17055%s",
                        health.vmin_V, health.vmax_V,
                        health.vmin_V < 2.5f ? "  ! décharge profonde (< 2,5 V)" : "");
        }
    }

    console_section("Températures");
    if (isnan(esp_temp)) console_row(ESP32_model_str(), "erreur de lecture");
    else                 console_row(ESP32_model_str(), "%.1f °C", esp_temp);
    printf("\n");
    return ret;
}

static const command_t restart_cmd = {"restart", "Restart the ESP32-S31-WROOM-3-N16R16V.", nullptr, 0, -1, &cmd_restart};
static const command_t detail_cmd = {
    "detail", "System status: ESP32-S31 (revision, MAC, last reset, uptime), memory, software versions, battery "
              "(MAX17055), ESP32 temperature.",
    nullptr, 0, -1, &cmd_detail};

// ============================================================================
// wifi
// ============================================================================

static int wifi_list(int argc, char **argv) { MyWifiList(); return 0; }
static int wifi_scan(int argc, char **argv) { MyWifiScan(); return 0; }

static int wifi_connect(int argc, char **argv) {
    if (!MyWifiIsEnabled()) {
        printf("WiFi désactivé (écran Wi-Fi)\n");
        return 1;
    }
    const esp_err_t err = MyWifiConnect(argv[1], argc > 2 ? argv[2] : "", nullptr);
    printf("WiFi \"%s\" enregistré, synchro de l'heure : %s\n", argv[1], esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

static int wifi_forget(int argc, char **argv) {
    const esp_err_t err = MyWifiForget(argv[1]);
    printf("WiFi \"%s\" : %s\n", argv[1], err == ESP_OK ? "supprimé" : esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}

// Same as the switch of the Wi-Fi screen (saved in NVS)
static int wifi_on(int argc, char **argv) { MyWifiSetEnabled(true); return 0; }
static int wifi_off(int argc, char **argv) { MyWifiSetEnabled(false); return 0; }

static const subcmd_t wifi_subs[] = {
    {"list", "", 0, 0, &wifi_list, "Saved networks (max 10, passwords not shown)."},
    {"scan", "", 0, 0, &wifi_scan, "Networks in range with their signal strength."},
    {"connect", "<ssid> [password]", 1, 2, &wifi_connect,
     "Add or update a saved network, then connect and sync the time (quote an SSID with spaces). Without a "
     "password, a saved network keeps its password. Refused while the WiFi is off (Wi-Fi screen)."},
    {"forget", "<ssid|number>", 1, 1, &wifi_forget, "Delete a saved network (number shown by 'wifi list')."},
    {"on", "", 0, 0, &wifi_on, "Switch the WiFi on (as the Wi-Fi screen does, saved)."},
    {"off", "", 0, 0, &wifi_off, "Switch the WiFi off (saved): no time sync, no web radio."},
};
static const command_t wifi_cmd = {"wifi", "WiFi networks used for the time sync (SNTP) and the web radio.", wifi_subs,
                                   COUNT_OF(wifi_subs), 0, nullptr};

// ============================================================================
// ui
// ============================================================================

static int ui_perf(int argc, char **argv) {
    const bool off = (argc >= 2);
    if (off && strcasecmp(argv[1], "off") != 0) return USAGE_ERROR;
    GuiEngine_requestUiPerf(!off);
    printf(off ? "ui perf arrêté\n" : "ui perf : une ligne par seconde ('ui perf off' pour arrêter)\n");
    return 0;
}

static int ui_benchmark(int argc, char **argv) {
    printf("Arrêt du WiFi (attend la fin d'une synchro en cours, 30 s max)...\n");
    MyWifiStop();
    GuiEngine_requestBenchmark();
    printf("Benchmark demandé : résultats sur cette console à la fin ('restart' pour revenir à l'interface).\n");
    return 0;
}

static int ui_desync(int argc, char **argv) {
    LcdDriver_test_desync();
    printf("Horloge pixel changée à chaud : le détecteur doit voir la désynchronisation et l'écran se resynchroniser\n");
    return 0;
}

// One line for test scripts: uptime, display, audio, Bluetooth, memory
static int ui_stat(int argc, char **argv) {
    AudioOut_stats_t out;
    AudioOut_getStats(&out);
    BtAudio_status_t bt;
    BtAudio_getStatus(&bt);
    printf("STAT t=%lld ecran=%s desync=%" PRIu32 " resync=%" PRIu32 " bt=%d lecture=%d codec=%d rate=%" PRIu32
           " tampon=%" PRIu32 " decroch=%" PRIu32 " perdu=%" PRIu64 " sram=%u sram_min=%u sram_bloc=%u psram=%u\n",
           esp_timer_get_time() / 1000000, GuiEngine_screenName(), LcdDriver_desync_count(), LcdDriver_resync_count(),
           bt.connected, bt.playing, bt.codec_type, out.rate_hz, out.buffer_ms, out.underruns, out.dropped_bytes,
           heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

static const subcmd_t ui_subs[] = {
    {"stat", "", 0, 0, &ui_stat, "One status line for test scripts (display desyncs, audio, Bluetooth, memory)."},
    {"desync", "", 0, 0, &ui_desync,
     "Test: change the pixel clock while the display runs (desynchronises it); the recovery must fix it."},
    {"perf", "[off]", 0, 1, &ui_perf,
     "Print LVGL FPS / CPU / render / flush of the displayed screen every second; off stops it."},
    {"benchmark", "", 0, 0, &ui_benchmark,
     "Stop the WiFi, run the LVGL benchmark on the display and print it ('restart' to exit)."},
};
static const command_t ui_cmd = {"ui", "User interface tests over the serial port.", ui_subs, COUNT_OF(ui_subs), -1,
                                 nullptr};

// ============================================================================
// touch
// ============================================================================

static int touch_cal(int argc, char **argv) { LcdDriver_touch_calibrate(); return 0; }
static int touch_test(int argc, char **argv) { LcdDriver_touch_test_10s(); return 0; }
static int touch_stats(int argc, char **argv) { LcdDriver_touch_stats(); return 0; }
static int touch_swipe(int argc, char **argv) {
    const int ms = argc > 5 ? atoi(argv[5]) : 250;
    LcdDriver_touch_swipe((int16_t)atoi(argv[1]), (int16_t)atoi(argv[2]), (int16_t)atoi(argv[3]), (int16_t)atoi(argv[4]),
                          ms > 0 ? ms : 250);
    return 0;
}
static int touch_tap(int argc, char **argv) {
    const int ms = argc > 3 ? atoi(argv[3]) : 120;
    LcdDriver_touch_tap((int16_t)atoi(argv[1]), (int16_t)atoi(argv[2]), ms > 0 ? ms : 120);
    return 0;
}

static const subcmd_t touch_subs[] = {
    {"cal", "", 0, 0, &touch_cal, "Calibrate the touch screen (touch the 4 corners)."},
    {"test", "", 0, 0, &touch_test, "Print the touched points for 10 s to check the precision."},
    {"tap", "x y [ms]", 2, 3, &touch_tap, "Simulated press at x, y (UI pixels) for ms (default 120), to test the screens."},
    {"swipe", "x0 y0 x1 y1 [ms]", 4, 5, &touch_swipe, "Simulated swipe from (x0, y0) to (x1, y1) in ms (default 250)."},
    {"stats", "", 0, 0, &touch_stats, "Touch reads since the last call: gaps between reads, I2C errors, presses."},
};
static const command_t touch_cmd = {"touch", "Touch screen calibration and test.", touch_subs, COUNT_OF(touch_subs),
                                    -1, nullptr};

// ============================================================================
// sd
// ============================================================================

// "sd test": writes then reads back 4 MB in /sdcard/sdtest_<date>_<time>.bin (32 KB buffer in PSRAM), prints the
// speeds, then deletes the file
static int sd_test(int argc, char **argv) {
    if (!SdCard_isMounted()) { printf("Carte non montée\n"); return 1; }
    constexpr size_t BLOCK = 32 * 1024, TOTAL = 4 * 1024 * 1024;
    uint8_t *buf = (uint8_t *)heap_caps_malloc(BLOCK, MALLOC_CAP_SPIRAM);
    if (buf == nullptr) { printf("Pas de mémoire pour le test\n"); return 1; }
    for (size_t i = 0; i < BLOCK; i++) buf[i] = (uint8_t)i;

    int result = 1;
    char path[128];
    FILE *f = SdCard_createFile("sdtest.bin", "wb", path, sizeof(path));
    if (f == nullptr) { printf("Impossible de créer le fichier de test\n"); heap_caps_free(buf); return 1; }
    printf("Fichier de test : %s\n", path);
    int64_t t0 = esp_timer_get_time();
    size_t written = 0;
    while (written < TOTAL && fwrite(buf, 1, BLOCK, f) == BLOCK) written += BLOCK;
    fclose(f);
    const int64_t t_write = esp_timer_get_time() - t0;

    f = fopen(path, "rb");
    size_t read = 0;
    bool same = true;
    t0 = esp_timer_get_time();
    if (f != nullptr) {
        while (read < TOTAL && fread(buf, 1, BLOCK, f) == BLOCK) {
            for (size_t i = 0; i < BLOCK; i += 4096) same &= (buf[i] == (uint8_t)i);   // Partial check
            read += BLOCK;
        }
        fclose(f);
    }
    const int64_t t_read = esp_timer_get_time() - t0;
    remove(path);

    if (written == TOTAL && read == TOTAL && same) {
        printf("Écriture %u Ko : %.2f Mo/s, lecture : %.2f Mo/s, données OK\n", (unsigned)(TOTAL / 1024),
               TOTAL / (double)t_write, TOTAL / (double)t_read);
        result = 0;
    } else {
        printf("ÉCHEC : écrit %u, relu %u octets, données %s\n", (unsigned)written, (unsigned)read, same ? "OK" : "FAUSSES");
    }
    heap_caps_free(buf);
    return result;
}

static int sd_info(int argc, char **argv) {
    SdCard_printInfo();
    return 0;
}

static int sd_ls(int argc, char **argv) {
    DIR *dir = opendir(SD_MOUNT_POINT);
    if (dir == nullptr) { printf("Carte non montée\n"); return 1; }
    for (struct dirent *e; (e = readdir(dir)) != nullptr; ) {
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", SD_MOUNT_POINT, e->d_name);
        struct stat st;
        if (e->d_type == DT_REG && stat(path, &st) == 0) printf("%12ld  %s\n", (long)st.st_size, e->d_name);
        else                                             printf("%12s  %s\n", "<dir>", e->d_name);
    }
    closedir(dir);
    return 0;
}

static int sd_cat(int argc, char **argv) {
    // Optional number of lines (start of a long file)
    long max_lines = -1;
    if (argc >= 3) {
        char *end;
        max_lines = strtol(argv[2], &end, 10);
        if (*end != '\0' || max_lines < 0) return USAGE_ERROR;
    }
    char path[160];
    snprintf(path, sizeof(path), "%s/%s", SD_MOUNT_POINT, argv[1]);
    FILE *f = fopen(path, "r");
    if (f == nullptr) { printf("Impossible d'ouvrir %s\n", path); return 1; }
    char line[256];
    while (max_lines != 0 && fgets(line, sizeof(line), f) != nullptr) {
        // Control characters of the file replaced (line ending and tab kept): no terminal escape sequence
        for (char *c = line; *c != '\0'; c++) {
            const unsigned char u = (unsigned char)*c;
            if ((u < 0x20 && u != '\r' && u != '\n' && u != '\t') || u == 0x7F) *c = '?';
        }
        printf("%s", line);
        if (max_lines > 0) max_lines--;
    }
    fclose(f);
    return 0;
}

static int sd_mount(int argc, char **argv) {
    const esp_err_t err = SdCard_mount();
    printf("Montage : %s\n", esp_err_to_name(err));
    if (err == ESP_OK) SdCard_printInfo();
    return err == ESP_OK ? 0 : 1;
}

static int sd_unmount(int argc, char **argv) {
    const esp_err_t err = SdCard_unmount();
    printf("Démontage : %s%s\n", esp_err_to_name(err), err == ESP_OK ? " (la carte peut être retirée)" : "");
    return err == ESP_OK ? 0 : 1;
}

// Destructive command: confirmation required on the same line
static int sd_format(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "OUI") != 0) {
        printf("ATTENTION : efface TOUTE la carte µSD (FAT32, lisible par Windows 10/11 et Debian).\n"
               "Pour confirmer : sd format OUI\n");
        return 1;
    }
    const esp_err_t err = SdCard_format();
    printf("Formatage : %s\n", esp_err_to_name(err));
    if (err == ESP_OK) SdCard_printInfo();
    return err == ESP_OK ? 0 : 1;
}

static void music_path(char *dst, size_t size, const char *arg);

// CRC-32 (zlib) of each MB of a file or of the files of a folder, to compare the card with the originals. Read only.
static bool sum_file(const char *path, const char *name, uint8_t *buf, size_t size) {
    const int fd = open(path, O_RDONLY);
    if (fd < 0) { printf("SUM %s : ouverture impossible\n", name); return false; }
    printf("SUM %s", name);
    uint32_t crc = 0;
    uint64_t total = 0;
    int n;
    while ((n = read(fd, buf, size)) > 0) {
        crc = esp_rom_crc32_le(crc, buf, n);
        total += n;
        if (total % (1024 * 1024) == 0) { printf(" %08" PRIx32, crc); crc = 0; }
    }
    if (total % (1024 * 1024) != 0) printf(" %08" PRIx32, crc);
    printf(" = %" PRIu64 "%s\n", total, n < 0 ? " ERREUR DE LECTURE" : "");
    close(fd);
    return n == 0;
}

static int sd_sum(int argc, char **argv) {
    static constexpr size_t SIZE = 64 * 1024;   // Divides 1 MB
    char path[SD_PLAYER_PATH_MAX];
    music_path(path, sizeof(path), argv[1]);
    uint8_t *buf = (uint8_t *)heap_caps_aligned_alloc(64, SIZE, MALLOC_CAP_SPIRAM);
    if (buf == nullptr) return 1;
    bool ok = true;
    DIR *d = opendir(path);
    if (d == nullptr) {
        ok = sum_file(path, path, buf, SIZE);
    } else {
        char *file = (char *)malloc(SD_PLAYER_PATH_MAX + 260);
        while (const dirent *e = file ? readdir(d) : nullptr) {
            if (e->d_type == DT_DIR) continue;
            snprintf(file, SD_PLAYER_PATH_MAX + 260, "%s/%s", path, e->d_name);
            ok = sum_file(file, e->d_name, buf, SIZE) && ok;
        }
        free(file);
        closedir(d);
    }
    heap_caps_free(buf);
    printf("FIN SUM\n");
    return ok ? 0 : 1;
}

// CRC-32 of the first 4 KB of each MB of every file under a folder ("0" when they are all zeros: data never written).
// Read only, about 1000 times less to read than 'sum': finds the damaged files of a whole card.
static void sample_dir(const char *dir, uint8_t *buf, size_t size) {
    DIR *d = opendir(dir);
    char *path = (char *)malloc(SD_PLAYER_PATH_MAX + 260);
    while (const dirent *e = d && path ? readdir(d) : nullptr) {
        snprintf(path, SD_PLAYER_PATH_MAX + 260, "%s/%s", dir, e->d_name);
        if (e->d_type == DT_DIR) {
            sample_dir(path, buf, size);
            continue;
        }
        const int fd = open(path, O_RDONLY);
        if (fd < 0) { printf("SMP %s | ouverture impossible\n", path); continue; }
        printf("SMP %s |", path);
        const off_t len = lseek(fd, 0, SEEK_END);
        for (off_t o = 0; o < len; o += 1024 * 1024) {
            lseek(fd, o, SEEK_SET);
            const int n = read(fd, buf, size);
            bool zero = true;
            for (int i = 0; i < n && zero; i++) zero = buf[i] == 0;
            if (n <= 0) printf(" E");
            else if (zero) printf(" 0");
            else printf(" %08" PRIx32, esp_rom_crc32_le(0, buf, n));
        }
        printf(" = %ld\n", (long)len);
        close(fd);
    }
    free(path);
    if (d) closedir(d);
}

static int sd_sample(int argc, char **argv) {
    char path[SD_PLAYER_PATH_MAX];
    music_path(path, sizeof(path), argc > 1 ? argv[1] : "");
    uint8_t *buf = (uint8_t *)heap_caps_aligned_alloc(64, 4096, MALLOC_CAP_SPIRAM);
    if (buf == nullptr) return 1;
    sample_dir(path, buf, 4096);
    heap_caps_free(buf);
    printf("FIN SONDAGE\n");
    return 0;
}

static int sd_dump(int argc, char **argv) {
    char path[SD_PLAYER_PATH_MAX];
    music_path(path, sizeof(path), argv[1]);
    FILE *f = fopen(path, "rb");
    if (f == nullptr) { printf("Impossible d'ouvrir %s\n", path); return 1; }
    fseek(f, strtol(argv[2], nullptr, 0), SEEK_SET);
    uint8_t b[32];
    size_t n;
    for (int i = 0; i < 16 && (n = fread(b, 1, sizeof(b), f)) > 0; i++) {
        for (size_t k = 0; k < n; k++) printf("%02x", b[k]);
        printf("\n");
    }
    fclose(f);
    return 0;
}

static const subcmd_t sd_subs[] = {
    {"info", "", 0, 0, &sd_info, "Card and FAT details."},
    {"ls", "", 0, 0, &sd_ls, "Files with their size."},
    {"cat", "<file> [lines]", 1, 2, &sd_cat, "Print a file, or only its first lines."},
    {"sum", "<file|folder>", 1, 1, &sd_sum, "CRC-32 of each MB, to compare with the originals."},
    {"sample", "[folder]", 0, 1, &sd_sample, "CRC-32 of 4 KB in each MB, with the sub-folders (0: only zeros)."},
    {"dump", "<file> <offset>", 2, 2, &sd_dump, "512 bytes of a file in hexadecimal."},
    {"mount", "", 0, 0, &sd_mount, "Mount the card."},
    {"unmount", "", 0, 0, &sd_unmount, "Unmount the card so that it can be removed."},
    {"test", "", 0, 0, &sd_test, "Write then read 4 MB and print the speeds."},
    {"format", "OUI", 0, 1, &sd_format,
     "ERASE the whole card (MBR + FAT32 for Windows 10/11 and Debian); OUI confirms."},
};
static const command_t sd_cmd = {"sd", "µSD card.", sd_subs, COUNT_OF(sd_subs), 0, nullptr};

// ============================================================================
// bl: backlight, and battery-current measurement (former blTest)
// ============================================================================

// "bl on|off": backlight only (GPIO60 = EN of the MT3608), to test its effect on the rest of the board
static int bl_on_off(int argc, char **argv) {
    const bool on = (strcasecmp(argv[0], "on") == 0);
    GuiEngine_holdBacklight(!on);   // Off: no automatic sleep that would change the state during the test
    LcdDriver_set_backlight(on);
    printf("Rétroéclairage %s\n", on ? "allumé" : "éteint");
    return 0;
}

// "bl pwm [permille [Hz]]": backlight duty cycle and PWM frequency (test of the dimming through the MT3608 EN pin)
static int bl_pwm(int argc, char **argv) {
    uint32_t permille, freq;
    LcdDriver_get_backlight_pwm(&permille, &freq);
    if (argc >= 2) {
        const long p = strtol(argv[1], nullptr, 10);
        const long f = argc >= 3 ? strtol(argv[2], nullptr, 10) : 0;
        if (p < 0 || p > 1000 || f < 0 || f > 1000000) {
            return USAGE_ERROR;
        }
        LcdDriver_set_backlight_pwm((uint32_t)p, (uint32_t)f);
        LcdDriver_get_backlight_pwm(&permille, &freq);
    }
    printf("Rétroéclairage : rapport cyclique %" PRIu32 " ‰, %" PRIu32 " Hz\n", permille, freq);
    return 0;
}

// "bl test": battery current with the backlight on then off (MAX17055).
// On USB, the system is powered by USB and the battery only sees its charge: USB must be unplugged, which restarts
// the board. So "bl test" only arms the test (NVS); it runs at the next boot on battery (console_blTestAtBoot),
// writes /sdcard/blTest_<date>_<time>.csv and keeps the result in NVS for "bl test last".
// 4 phases of 3 min: active, backlight off, sleep, active.
static constexpr const char *BLTEST_NVS = "bltest";

static float battery_average_mA(int seconds) {
    float sum = 0;
    int n = 0;
    for (int i = 0; i < seconds * 5; i++) {
        FuelGauge_t b;
        if (FuelGauge_read(&b) == ESP_OK) { sum += b.current_mA; n++; }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return n ? sum / n : 0;
}

static int bl_test(int argc, char **argv) {
    const char *option = (argc >= 2) ? argv[1] : "";
    nvs_handle_t nvs;
    if (strcasecmp(option, "last") == 0) {
        char result[600] = "Aucune mesure ('bl test' pour armer le test)";
        size_t size = sizeof(result);
        if (nvs_open(BLTEST_NVS, NVS_READONLY, &nvs) == ESP_OK) {
            nvs_get_str(nvs, "result", result, &size);
            nvs_close(nvs);
        }
        console_section("Courant de la batterie : dernière mesure");
        printf("%s\n\n", result);
        return 0;
    }
    if (option[0] != '\0') return USAGE_ERROR;
    if (nvs_open(BLTEST_NVS, NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "armed", 1);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    printf("Test armé. Débranche l'USB : la carte redémarre sur batterie et mesure ~1 min après le démarrage\n"
           "(attends 13 min). Rebranche ensuite et tape 'bl test last' (résultat aussi sur la µSD).\n");
    return 0;
}

// End of the initialisation (init_end task, core 1): runs the test armed by "bl test" if the board is on battery
extern "C" void console_blTestAtBoot(void) {
    nvs_handle_t nvs;
    uint8_t armed = 0;
    if (nvs_open(BLTEST_NVS, NVS_READWRITE, &nvs) != ESP_OK) return;
    nvs_get_u8(nvs, "armed", &armed);
    if (!armed) { nvs_close(nvs); return; }

    if (battery_average_mA(3) > -5.0f) {   // No discharge: USB plugged in, test kept for the next boot
        printf("bl test : USB branché, test reporté (débranche l'USB)\n");
        nvs_close(nvs);
        return;
    }

    // Average current of each phase = charge counted by the MAX17055 coulomb counter (QH, continuous integration) /
    // duration. The instantaneous Current readings were too scattered (20 to 770 mA) for an average.
    // 3 min per phase: ~20 mAh at 400 mA, 0.5 mAh resolution at both ends -> about ±2.5 %.
    // Detail (1 row/s: t_ms, phase, instantaneous mA, QH) in /sdcard/blTest_<date>_<time>.csv.
    enum screen_t { ACTIF, BL_OFF, VEILLE };
    struct phase_t { const char *name; screen_t screen; int seconds; };
    static const phase_t phases[] = {
        {"actif", ACTIF, 180}, {"bl_off", BL_OFF, 180}, {"veille", VEILLE, 180}, {"actif_fin", ACTIF, 180},
    };
    constexpr int NB_PHASES = (int)(sizeof(phases) / sizeof(phases[0]));
    constexpr int SETTLE_S = 5;
    float mA[NB_PHASES] = {};
    int total_s = 0;
    for (const phase_t &ph : phases) total_s += ph.seconds + SETTLE_S;
    printf("bl test : mesure en cours (%d min)...\n", (total_s + 59) / 60);

    char csv_path[96] = "";
    FILE *csv = SdCard_isMounted() ? SdCard_createFile("blTest.csv", "w", csv_path, sizeof(csv_path)) : nullptr;
    if (csv != nullptr) fprintf(csv, "t_ms,phase,mA,QH\n");

    GuiEngine_holdBacklight(true);                 // No automatic sleep during the measurement
    const int64_t t0 = esp_timer_get_time();
    for (int phase = 0; phase < NB_PHASES; phase++) {
        const phase_t &ph = phases[phase];
        if (ph.screen == VEILLE) {
            GuiEngine_requestScreenSleep(true);        // Rendering, backlight, ST7701, pixel clock
        } else {
            GuiEngine_requestScreenSleep(false);       // Wake-up (backlight on again) if needed
            vTaskDelay(pdMS_TO_TICKS(500));            // Lets the LVGL task handle the request
            LcdDriver_set_backlight(ph.screen != BL_OFF);
        }
        vTaskDelay(pdMS_TO_TICKS(SETTLE_S * 1000));

        uint16_t qh_start = 0, qh_end = 0;
        FuelGauge_readQH(&qh_start);
        const int64_t t_start = esp_timer_get_time();
        for (int s = 0; s < ph.seconds; s++) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            FuelGauge_t b;
            uint16_t qh = 0;
            if (csv != nullptr && FuelGauge_read(&b) == ESP_OK && FuelGauge_readQH(&qh) == ESP_OK) {
                fprintf(csv, "%lld,%s,%.1f,%u\n", (esp_timer_get_time() - t0) / 1000, ph.name, -b.current_mA,
                        (unsigned)qh);
                if (s % 10 == 9) fflush(csv);
            }
        }
        FuelGauge_readQH(&qh_end);
        const float hours = (esp_timer_get_time() - t_start) / 3.6e9f;
        mA[phase] = -FuelGauge_qhDelta_mAh(qh_start, qh_end) / hours;   // Discharge: QH decreases
        printf("bl test : %s = %.0f mA\n", ph.name, mA[phase]);
    }
    GuiEngine_requestScreenSleep(false);           // Wake-up: backlight on again
    vTaskDelay(pdMS_TO_TICKS(500));
    GuiEngine_holdBacklight(false);
    const char *csv_name = "";   // File name, without "/sdcard/" (argument of "sd cat")
    if (csv != nullptr) {
        fclose(csv);
        const char *slash = strrchr(csv_path, '/');
        csv_name = (slash != nullptr) ? slash + 1 : csv_path;
    }

    char result[600];
    const int len = snprintf(result, sizeof(result),
                             "Batterie (compteur de coulombs, 3 min/phase, +-2.5 %%) : actif %.0f mA, rétroéclairage "
                             "éteint %.0f mA, veille %.0f mA, actif (fin) %.0f mA\nÉconomie : rétroéclairage %.0f mA, "
                             "veille complète %.0f mA",
                             mA[0], mA[1], mA[2], mA[3], mA[0] - mA[1], mA[0] - mA[2]);
    if (len > 0 && len < (int)sizeof(result) && csv_name[0]) {
        snprintf(result + len, sizeof(result) - len, "\nDétail : sd cat %s", csv_name);
    }
    nvs_set_str(nvs, "result", result);
    nvs_set_u8(nvs, "armed", 0);
    nvs_commit(nvs);
    nvs_close(nvs);
    printf("%s\n", result);
}

// Screen sleep cycles (RGB pixel clock 26 MHz <-> 1 MHz): test of the display desync at wake-up
static int bl_cycle(int argc, char **argv) {
    const long n = (argc > 1) ? strtol(argv[1], nullptr, 10) : 1;
    if (n < 1 || n > 50) return USAGE_ERROR;
    for (long i = 0; i < n; i++) {
        GuiEngine_requestScreenSleep(true);
        vTaskDelay(pdMS_TO_TICKS(1500));
        GuiEngine_requestScreenSleep(false);
        vTaskDelay(pdMS_TO_TICKS(2500));
    }
    printf("%ld cycles veille / réveil\n", n);
    return 0;
}

static const subcmd_t bl_subs[] = {
    {"cycle", "[n]", 0, 1, &bl_cycle, "Screen sleep / wake-up n times (1..50): display desync test."},
    {"on", "", 0, 0, &bl_on_off, "Backlight on."},
    {"pwm", "[permille [Hz]]", 0, 2, &bl_pwm, "Backlight PWM duty cycle (0..1000) and frequency; no argument: show them."},
    {"off", "", 0, 0, &bl_on_off, "Backlight off (GPIO60, EN of the MT3608 LED boost), no automatic sleep meanwhile."},
    {"test", "[last]", 0, 1, &bl_test,
     "Arm the battery-current test for the next boot on battery (unplug USB): backlight on/off/sleep; "
     "last: show the latest result."},
};
static const command_t bl_cmd = {"bl", "Backlight and battery-current test.", bl_subs, COUNT_OF(bl_subs), -1, nullptr};

// ============================================================================
// cover: cover art of the playing track
// ============================================================================

static int cover_status(int, char **) {
    CoverArt_printStatus();
    return 0;
}

// Built-in four-colour JPEG (red, green / blue, white): decoded by the hardware engine and shown on the player
// screen; prints the centre of each quadrant to check the colour order without looking at the screen
static int cover_test(int argc, char **argv) {
    const bool sw = argc > 1 && strcmp(argv[1], "sw") == 0;
    if (!CoverArt_decodeTest(sw)) {
        printf("Décodage de l'image de test impossible\n");
        return 1;
    }
    static const struct { int x, y; const char *expected; } q[] = {
        {COVER_ART_PX / 4, COVER_ART_PX / 4, "rouge"}, {3 * COVER_ART_PX / 4, COVER_ART_PX / 4, "vert"},
        {COVER_ART_PX / 4, 3 * COVER_ART_PX / 4, "bleu"}, {3 * COVER_ART_PX / 4, 3 * COVER_ART_PX / 4, "blanc"}};
    for (const auto &p : q) {
        uint8_t r, g, b;
        if (CoverArt_pixel(p.x, p.y, &r, &g, &b)) printf("(%3d,%3d) attendu %-6s : R %3u G %3u B %3u\n", p.x, p.y,
                                                         p.expected, r, g, b);
    }
    CoverArt_printStatus();
    return 0;
}

static const subcmd_t cover_subs[] = {
    {"status", "", 0, 0, &cover_status, "Cover art decoded so far, last image."},
    {"test", "[sw]", 0, 1, &cover_test, "Decode the built-in four-colour JPEG (sw: with the software decoder) and show it."},
};
static const command_t cover_cmd = {"cover", "Cover art of the playing track.", cover_subs, COUNT_OF(cover_subs), 0,
                                    nullptr};

// ============================================================================
// tls: cost of the record decryption of HTTPS (AES-GCM through PSA, as mbedTLS's TLS 1.2 uses it)
// ============================================================================

// Decrypts `len` bytes `n` times in place at `buf` (ciphertext + 16-byte tag), prints wall time and the CPU time of
// this task (FreeRTOS run-time counter: the AES DMA wait blocks on an interrupt and is not CPU time)
// The output goes to the same kind of memory as the input: internal DMA-capable SRAM or PSRAM. A plain internal
// malloc may land in the LP RAM (0x2E000000, added to the heap), which the AES DMA cannot reach: the IDF port then
// falls back to block-by-block AES + software GHASH, 2.8 Mo/s (what the first version of this bench measured above
// 13.6 KB). mbedTLS's TLS records are decrypted in place in its input buffer (PSRAM: CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC).
static void tls_bench_one(const char *what, psa_key_id_t key, uint8_t *buf, size_t len, int n) {
    static const uint8_t nonce[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    static const uint8_t aad[13] = {0};
    const uint32_t caps = esp_ptr_external_ram(buf) ? MALLOC_CAP_SPIRAM : (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    uint8_t *plain = (uint8_t *)heap_caps_aligned_alloc(64, len, caps);
    if (plain == nullptr) { printf("%s : mémoire insuffisante\n", what); return; }
    memset(plain, 0x5A, len);
    size_t olen = 0;
    if (psa_aead_encrypt(key, PSA_ALG_GCM, nonce, sizeof(nonce), aad, sizeof(aad), plain, len, buf, len + 16, &olen)
        != PSA_SUCCESS) {
        printf("%s : chiffrement refusé\n", what);
        heap_caps_free(plain);
        return;
    }
    TaskStatus_t ts;
    vTaskGetInfo(NULL, &ts, pdFALSE, eRunning);
    const configRUN_TIME_COUNTER_TYPE cpu0 = ts.ulRunTimeCounter;
    const int64_t t0 = esp_timer_get_time();
    int bad = 0;
    for (int i = 0; i < n; i++) {
        // Decrypt into `plain` (TLS decrypts in place; the output side is checked the same way by the port)
        if (psa_aead_decrypt(key, PSA_ALG_GCM, nonce, sizeof(nonce), aad, sizeof(aad), buf, len + 16, plain, len,
                             &olen) != PSA_SUCCESS) bad++;
    }
    const int64_t wall = esp_timer_get_time() - t0;
    vTaskGetInfo(NULL, &ts, pdFALSE, eRunning);
    const uint64_t cpu = (uint64_t)(ts.ulRunTimeCounter - cpu0);   // Microseconds (esp_timer based)
    const double mb = (double)len * n / 1e6;
    printf("%-30s %6u o : %7.1f µs/enreg., %6.2f Mo/s, CPU %5.1f %% du temps%s\n", what, (unsigned)len,
           (double)wall / n, mb / (wall / 1e6), wall ? 100.0 * (double)cpu / (double)wall : 0.0,
           bad ? " (ERREURS)" : "");
    heap_caps_free(plain);
}

static int tls_bench(int argc, char **argv) {
    // Sizes from the command line (bytes), else a default sweep
    size_t sizes[12] = {1024, 2048, 4096, 8192, 16368};
    int nsizes = 5;
    if (argc > 1) {
        nsizes = 0;
        for (int i = 1; i < argc && nsizes < 12; i++) {
            const long v = strtol(argv[i], nullptr, 10);
            if (v >= 16 && v <= 16368) sizes[nsizes++] = (size_t)v;
        }
    }
    if (psa_crypto_init() != PSA_SUCCESS) { printf("psa_crypto_init a échoué\n"); return 1; }
    for (const int bits : {128}) {
        psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
        psa_set_key_bits(&attr, bits);
        psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
        psa_set_key_algorithm(&attr, PSA_ALG_GCM);
        uint8_t raw[32];
        for (int i = 0; i < 32; i++) raw[i] = (uint8_t)(i * 7 + 1);
        psa_key_id_t key = 0;
        if (psa_import_key(&attr, raw, bits / 8, &key) != PSA_SUCCESS) { printf("Clé refusée\n"); return 1; }
        printf("── AES-%d-GCM ─────────────────────────────\n", bits);
        const size_t size = 16384 + 64;
        uint8_t *in = (uint8_t *)heap_caps_aligned_alloc(64, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        uint8_t *ext = (uint8_t *)heap_caps_aligned_alloc(64, size, MALLOC_CAP_SPIRAM);
        for (int k = 0; k < nsizes; k++) {
            const size_t len = sizes[k];
            const int n = len > 4096 ? 40 : 200;
            if (in) tls_bench_one("interne, aligné", key, in, len, n);
            if (in) tls_bench_one("interne, décalé de 5 (TLS)", key, in + 5, len, n);
            if (ext) tls_bench_one("PSRAM, aligné", key, ext, len, n);
        }
        free(in);
        free(ext);
        psa_destroy_key(key);
    }
    return 0;
}

static const subcmd_t tls_subs[] = {
    {"bench", "[bytes...]", 0, 11, &tls_bench, "Time AES-GCM record decryption (internal / PSRAM, aligned / not)."},
};
static const command_t tls_cmd = {"tls", "HTTPS cost measurements.", tls_subs, COUNT_OF(tls_subs), 0, nullptr};

// ============================================================================
// audio
// ============================================================================

static int audio_status(int argc, char **argv) {
    AudioOut_printStatus();
    BtAudio_printStatus();
    return 0;
}

static int audio_capture(int argc, char **argv) {
    const long n = argc > 1 ? strtol(argv[1], nullptr, 10) : 9600;
    if (n < 1 || n > 65536) return USAGE_ERROR;
    AudioOut_capture((uint32_t)n);
    return 0;
}

static int audio_tone(int argc, char **argv) {
    if (!AudioOut_isRunning()) {
        printf("Sortie audio arrêtée ('audio' pour voir pourquoi)\n");
        return 1;
    }
    const long hz = (argc > 1) ? strtol(argv[1], nullptr, 10) : 1000;
    if (hz < 20 || hz > 20000) return USAGE_ERROR;
    AudioOut_toneStart((uint32_t)hz);
    printf("Son test %ld Hz à -12 dBFS ('audio stop' pour arrêter)\n", hz);
    return 0;
}

static int audio_stop(int argc, char **argv) {
    AudioOut_toneStop();
    printf("Son test arrêté\n");
    return 0;
}

static int audio_drift(int argc, char **argv) {
    if (argc == 1 || strcmp(argv[1], "auto") == 0) {
        AudioOut_setDrift(true, 0);
        printf("Suivi de la source : automatique\n");
        return 0;
    }
    char *end = nullptr;
    const float ppm = strtof(argv[1], &end);
    if (end == argv[1] || *end != 0 || ppm < -300 || ppm > 300) return USAGE_ERROR;
    AudioOut_setDrift(false, ppm);
    printf("APLL fixée à %+.1f ppm ('audio drift auto' pour revenir au suivi)\n", ppm);
    return 0;
}

// Volume in percent (AVRCP scale behind it): applied by AudioOut, and told to the phone in Bluetooth mode
static int audio_volume(int argc, char **argv) {
    if (argc == 2) {
        const long pct = strtol(argv[1], nullptr, 10);
        if (pct < 0 || pct > 100) return USAGE_ERROR;
        const uint8_t v = (uint8_t)((pct * 127 + 50) / 100);
        if (WebRadio_isRadioMode()) AudioOut_setVolume(v);
        else BtAudio_setVolume(v);
    }
    const uint8_t v = AudioOut_getVolume();
    printf("Volume : %d %% (%u/127)\n", (v * 100 + 63) / 127, v);
    return 0;
}

static int audio_dma(int argc, char **argv) {
    const int s = argc > 1 ? atoi(argv[1]) : 5;
    AudioOut_dmaCheck(s < 1 ? 1 : s > 60 ? 60 : (uint32_t)s);
    return 0;
}

static int audio_resync(int argc, char **argv) {
    const bool on = strcmp(argv[1], "on") == 0;
    if (!on && strcmp(argv[1], "off") != 0) return USAGE_ERROR;
    AudioOut_dmaResync(on);
    printf("Resynchronisation I2S : %s\n", on ? "automatique" : "coupée (test)");
    return 0;
}

static const subcmd_t audio_subs[] = {
    {"resync", "on|off", 1, 1, &audio_resync, "Restart of the I2S when its driver loses the DMA (off: tests only)."},
    {"dma", "[s]", 0, 1, &audio_dma, "I2S DMA underflows, late buffers and interrupt gaps over that time (default 5 s)."},
    {"status", "", 0, 0, &audio_status, "Audio output (DAC, I2S pins, rate, buffer, counters) and Bluetooth A2DP."},
    {"tone", "[Hz]", 0, 1, &audio_tone,
     "Play a sine on both channels at -12 dBFS instead of the stream (20 to 20000 Hz, default 1000)."},
    {"stop", "", 0, 0, &audio_stop, "Stop the test tone."},
    {"capture", "[frames]", 0, 1, &audio_capture,
     "Print the next frames sent to the I2S, exact 32-bit values in hex (diagnostic, default 9600, at most 65536)."},
    {"volume", "[%]", 0, 1, &audio_volume, "Show or set the volume, 0 to 100 %."},
    {"drift", "[auto|ppm]", 0, 1, &audio_drift,
     "Drift correction (APLL follows the source clock): auto (default), or a fixed offset in ppm (-300 to 300) "
     "to test it; 'audio status' shows the output rate measured on the crystal."},
};
static const command_t audio_cmd = {"audio", "Audio output and Bluetooth A2DP sink.", audio_subs,
                                    COUNT_OF(audio_subs), 0, nullptr};

// ============================================================================
// bt
// ============================================================================

static void bt_print_tx_power(void) {
    BtAudio_tx_power_t p;
    const esp_err_t err = BtAudio_getTxPower(&p);
    if (err != ESP_OK) {
        printf("Puissance d'émission : %s\n", esp_err_to_name(err));
        return;
    }
    console_row("Émission (puce)", "%d à %d dBm", p.chip_min_dbm, p.chip_max_dbm);
    console_row("Émission (ACL)", "%d à %d dBm (nouvelles connexions)", p.acl_min_dbm, p.acl_max_dbm);
}

static int bt_status(int argc, char **argv) {
    BtAudio_printStatus();
    bt_print_tx_power();
    return 0;
}

// Samples the signal read by BtAudio (every 200 ms) for some seconds, then min / mean / max
static int bt_signal(int argc, char **argv) {
    const long seconds = (argc > 1) ? strtol(argv[1], nullptr, 10) : 5;
    if (seconds < 1 || seconds > 60) return USAGE_ERROR;
    BtAudio_status_t st;
    BtAudio_getStatus(&st);
    if (!st.connected) {
        printf("Aucune source connectée\n");
        return 1;
    }
    printf("RSSI en dBm des paquets reçus de la source, moyenne sur 200 ms (sensibilité de la puce : environ "
           "-90 dBm)\n");
    int n = 0, sum = 0, lo = 127, hi = -128, gap_lo = 127;
    const int samples = (int)seconds * 5;
    for (int i = 0; i < samples; i++) {
        vTaskDelay(pdMS_TO_TICKS(200));
        BtAudio_getStatus(&st);
        if (!st.connected) {
            printf("\nSource déconnectée\n");
            break;
        }
        if (!st.rssi_dbm_valid) {
            printf("   ?");
        } else {
            printf(" %3d", st.rssi_dbm);
            n++;
            sum += st.rssi_dbm;
            if (st.rssi_dbm < lo) lo = st.rssi_dbm;
            if (st.rssi_dbm > hi) hi = st.rssi_dbm;
        }
        if (st.rssi_valid && st.rssi_db < gap_lo) gap_lo = st.rssi_db;
        if (i % 20 == 19) printf("\n");
        fflush(stdout);
    }
    printf("\n");
    if (n > 0) console_row("RSSI", "min %d, moyenne %.1f, max %d dBm", lo, (double)sum / n, hi);
    if (gap_lo != 127) console_row("Écart HCI (pire)", "%+d dB / plage idéale du contrôleur", gap_lo);
    BtAudio_ctrlDiag();
    return 0;
}

static int bt_tx(int argc, char **argv) {
    if (argc == 3) {
        const long lo = strtol(argv[1], nullptr, 10), hi = strtol(argv[2], nullptr, 10);
        if (lo < -70 || hi > 20 || lo > hi) return USAGE_ERROR;
        const esp_err_t err = BtAudio_setTxPower((int8_t)lo, (int8_t)hi);
        if (err != ESP_OK) {
            printf("Refusé : %s (plage de la puce : 'bt tx')\n", esp_err_to_name(err));
            return 1;
        }
        printf("Appliqué aux nouvelles connexions : déconnecte et reconnecte le téléphone. Non sauvegardé.\n");
    } else if (argc != 1) {
        return USAGE_ERROR;
    }
    bt_print_tx_power();
    return 0;
}

static int bt_diag(int argc, char **argv) {
    BtAudio_ctrlDiag();
    return 0;
}

static const subcmd_t bt_subs[] = {
    {"status", "", 0, 0, &bt_status, "Bluetooth A2DP / AVRCP state, signal and TX power."},
    {"signal", "[s]", 0, 1, &bt_signal,
     "Sample the signal of the connected source every 200 ms for s seconds (1 to 60, default 5): RSSI in dBm, "
     "min / mean / max."},
    {"tx", "[min max]", 0, 2, &bt_tx,
     "Show the TX power ranges, or set the default ACL range in dBm for new connections (not saved)."},
    {"diag", "", 0, 0, &bt_diag,
     "Signal and power control read inside the controller (undocumented internals): golden range, RSSI, power "
     "control, our current TX power."},
};
static const command_t bt_cmd = {"bt", "Bluetooth: state, signal strength, TX power.", bt_subs, COUNT_OF(bt_subs),
                                 0, nullptr};

// ============================================================================
// radio
// ============================================================================

static int radio_status(int argc, char **argv) { WebRadio_printStatus(); return 0; }
static int radio_list(int argc, char **argv) { WebRadio_printList(); return 0; }

static int radio_play(int argc, char **argv) {
    const long n = argc > 1 ? strtol(argv[1], nullptr, 10) : -1;
    if (argc > 1 && WebRadio_station((int)n) == nullptr) return USAGE_ERROR;
    if (argc > 1) WebRadio_play((int)n);
    else WebRadio_toggle();
    printf("Demandé (Bluetooth arrêté si besoin) : 'radio status' pour suivre\n");
    return 0;
}

static int radio_url(int argc, char **argv) {
    if (strncmp(argv[1], "http://", 7) != 0 && strncmp(argv[1], "https://", 8) != 0) return USAGE_ERROR;
    WebRadio_playUrl(argv[1]);
    printf("Demandé : 'radio status' pour suivre\n");
    return 0;
}

static int radio_stop(int argc, char **argv) { WebRadio_stop(); return 0; }
static int radio_next(int argc, char **argv) { WebRadio_step(1); return 0; }
static int radio_prev(int argc, char **argv) { WebRadio_step(-1); return 0; }
static int radio_bt(int argc, char **argv) {
    WebRadio_toBluetooth();
    printf("Retour au Bluetooth demandé (WiFi arrêté)\n");
    return 0;
}

static const subcmd_t radio_subs[] = {
    {"status", "", 0, 0, &radio_status, "Mode, station, stream (codec, rate, bit rate), buffer, WiFi."},
    {"list", "", 0, 0, &radio_list, "Stations (* = last one played)."},
    {"play", "[n]", 0, 1, &radio_play,
     "Play station n (or the current one): stops the Bluetooth and connects the WiFi if needed."},
    {"url", "<url>", 1, 1, &radio_url, "Play any http(s) stream (MP3, AAC, FLAC, Ogg)."},
    {"stop", "", 0, 0, &radio_stop, "Stop the stream (radio mode kept)."},
    {"next", "", 0, 0, &radio_next, "Next station."},
    {"prev", "", 0, 0, &radio_prev, "Previous station."},
    {"bt", "", 0, 0, &radio_bt, "Back to Bluetooth: radio and WiFi off, Bluetooth on."},
};
static const command_t radio_cmd = {"radio", "Web radio over WiFi (exclusive with the Bluetooth).", radio_subs,
                                    COUNT_OF(radio_subs), 0, nullptr};

// ============================================================================
// music (µSD player)
// ============================================================================

// Path on the card: "Albums/X" -> "/sdcard/Albums/X" ("" or "/" -> the root)
static void music_path(char *dst, size_t size, const char *arg) {
    while (*arg == '/') arg++;
    if (strncmp(arg, "sdcard", 6) == 0 && (arg[6] == '/' || arg[6] == 0)) arg += arg[6] ? 7 : 6;
    if (*arg == 0) snprintf(dst, size, "%s", SD_PLAYER_ROOT);
    else snprintf(dst, size, "%s/%s", SD_PLAYER_ROOT, arg);
    const size_t n = strlen(dst);
    if (n > 1 && dst[n - 1] == '/') dst[n - 1] = 0;
}

static int music_status(int argc, char **argv) { SdPlayer_printStatus(); MusicScreen_printStatus(); return 0; }

static int music_ls(int argc, char **argv) {
    char dir[SD_PLAYER_PATH_MAX];
    music_path(dir, sizeof(dir), argc > 1 ? argv[1] : "");
    SdPlayer_entry_t *e = nullptr;
    const int n = SdPlayer_list(dir, &e);
    if (n < 0) { printf("Dossier illisible : %s\n", dir); return 1; }
    int files = 0;
    for (int i = 0; i < n; i++) {
        if (e[i].dir) printf("  [%s]\n", e[i].name);
        else printf("  %3d  %s\n", files++, e[i].name);
    }
    printf("%s : %d élément(s), %d fichier(s) FLAC / MP3\n", dir, n, files);
    SdPlayer_freeList(e);
    return 0;
}

static int music_play(int argc, char **argv) {
    char path[SD_PLAYER_PATH_MAX];
    music_path(path, sizeof(path), argv[1]);
    if (argc > 2) SdPlayer_play(path, (int)strtol(argv[2], nullptr, 10));
    else SdPlayer_playPath(path);
    printf("Demandé (Bluetooth ou radio arrêtés si besoin) : 'music status' pour suivre\n");
    return 0;
}

static int music_toggle(int argc, char **argv) { SdPlayer_toggle(); return 0; }
static int music_next(int argc, char **argv) { SdPlayer_step(1); return 0; }
static int music_prev(int argc, char **argv) { SdPlayer_step(-1); return 0; }
static int music_stop(int argc, char **argv) { SdPlayer_stop(); return 0; }
static int music_seek(int argc, char **argv) {
    SdPlayer_seek((uint32_t)(strtod(argv[1], nullptr) * 1000.0));
    return 0;
}

// Creates the folders of path (not its last element)
static void make_parents(const char *path) {
    char p[SD_PLAYER_PATH_MAX];
    strlcpy(p, path, sizeof(p));
    for (char *c = p + strlen(SD_PLAYER_ROOT) + 1; *c; c++) {
        if (*c != '/') continue;
        *c = 0;
        mkdir(p, 0775);
        *c = '/';
    }
}

static int music_get(int argc, char **argv) {
    char dest[SD_PLAYER_PATH_MAX];
    music_path(dest, sizeof(dest), argv[2]);
    make_parents(dest);
    return SdPlayer_download(argv[1], dest) ? 0 : 1;
}

static int music_rm(int argc, char **argv) {
    char path[SD_PLAYER_PATH_MAX];
    music_path(path, sizeof(path), argv[1]);
    if (unlink(path) == 0) { printf("Effacé : %s\n", path); return 0; }
    if (rmdir(path) == 0) { printf("Dossier effacé : %s\n", path); return 0; }
    printf("Impossible d'effacer %s\n", path);
    return 1;
}

static const subcmd_t music_subs[] = {
    {"status", "", 0, 0, &music_status, "State, folder, track, format, position, decoder load."},
    {"ls", "[folder]", 0, 1, &music_ls, "Folders and FLAC files (numbers: index for 'play')."},
    {"play", "<folder|file> [n]", 1, 2, &music_play,
     "Play a folder (from file n) or a file: stops the Bluetooth or the radio first."},
    {"toggle", "", 0, 0, &music_toggle, "Pause / resume (stopped: plays the track again)."},
    {"next", "", 0, 0, &music_next, "Next track."},
    {"prev", "", 0, 0, &music_prev, "Previous track (after 3 s: start of the track)."},
    {"stop", "", 0, 0, &music_stop, "Stop (µSD mode kept)."},
    {"seek", "<s>", 1, 1, &music_seek, "Go to that second of the track."},
    {"get", "<url> <file>", 2, 2, &music_get,
     "Copy a file from an HTTP server to the card (WiFi connected: radio mode)."},
    {"rm", "<file|folder>", 1, 1, &music_rm, "Delete a file or an empty folder."},
};
static int demo_status(int argc, char **argv) { VideoPlayer_printStatus(); return 0; }
static int demo_stop(int argc, char **argv) { VideoPlayer_stop(); return 0; }
static const subcmd_t demo_subs[] = {
    {"status", "", 0, 0, &demo_status, "Pictures shown / dropped, decoding time, delay from the sound."},
    {"stop", "", 0, 0, &demo_stop, "Stop the demo (like a touch)."},
};
static const command_t demo_cmd = {"demo", "Video demo (Bad Apple button of the System screen).", demo_subs,
                                   COUNT_OF(demo_subs), 0, nullptr};

static const command_t music_cmd = {"music", "µSD player: FLAC files (exclusive with the Bluetooth and the radio).",
                                    music_subs, COUNT_OF(music_subs), 0, nullptr};

// ============================================================================
// cpu
// ============================================================================

// CPU time per task over a window (FreeRTOS run-time stats, esp_timer clock in us). The load of a core is 100 % minus
// its idle task. Unpinned tasks are listed with core "-".
static int cmd_cpu(int argc, char **argv) {
    int seconds = 5;
    if (argc >= 2) {
        seconds = atoi(argv[1]);
        if (seconds < 1 || seconds > 60) return USAGE_ERROR;
    }
    const UBaseType_t max = uxTaskGetNumberOfTasks() + 8;
    TaskStatus_t *a = (TaskStatus_t *)heap_caps_malloc_prefer(2 * max * sizeof(TaskStatus_t), 2, MALLOC_CAP_SPIRAM,
                                                              MALLOC_CAP_DEFAULT);
    if (a == nullptr) return 1;
    TaskStatus_t *b = a + max;
    configRUN_TIME_COUNTER_TYPE t0 = 0, t1 = 0;
    const UBaseType_t na = uxTaskGetSystemState(a, max, &t0);
    printf("Mesure sur %d s...\n", seconds);
    vTaskDelay(pdMS_TO_TICKS(seconds * 1000));
    const UBaseType_t nb = uxTaskGetSystemState(b, max, &t1);
    const double elapsed = (double)(configRUN_TIME_COUNTER_TYPE)(t1 - t0);   // us, one core

    console_section("Charge CPU par tâche (% d'un cœur)");
    double idle[2] = {0, 0};
    for (UBaseType_t i = 0; i < nb; i++) {
        configRUN_TIME_COUNTER_TYPE before = 0;
        bool found = false;
        for (UBaseType_t j = 0; j < na && !found; j++) {
            if (a[j].xHandle == b[i].xHandle) {
                before = a[j].ulRunTimeCounter;
                found = true;
            }
        }
        if (!found) continue;   // Created during the window
        const double pct = 100.0 * (double)(configRUN_TIME_COUNTER_TYPE)(b[i].ulRunTimeCounter - before) / elapsed;
        const BaseType_t core = xTaskGetCoreID(b[i].xHandle);
        if (strncmp(b[i].pcTaskName, "IDLE", 4) == 0 && (core == 0 || core == 1)) {
            idle[core] = pct;
            continue;
        }
        if (pct < 0.05) continue;
        char where[8];
        if (core == 0 || core == 1) snprintf(where, sizeof(where), "%d", (int)core);
        else strlcpy(where, "-", sizeof(where));
        console_row(b[i].pcTaskName, "%5.1f %%  cœur %s, priorité %u", pct, where, (unsigned)b[i].uxCurrentPriority);
    }
    console_section("Charge des cœurs");
    console_row("Cœur 0", "%5.1f %%", 100.0 - idle[0]);
    console_row("Cœur 1", "%5.1f %%", 100.0 - idle[1]);
    printf("\n");
    free(a);
    return 0;
}

static const subcmd_t cpu_subs[] = {
    {"load", "[s]", 0, 1, &cmd_cpu,
     "CPU time of each task and load of each core over s seconds (1 to 60, default 5)."},
};
static const command_t cpu_cmd = {"cpu", "CPU load per task and per core (FreeRTOS run-time stats).", cpu_subs,
                                  COUNT_OF(cpu_subs), 0, nullptr};

// ============================================================================
// COMMAND REGISTRATION AND INTERACTIVE CONSOLE (REPL)
// ============================================================================

void register_custom_commands(void) {
    register_command(&detail_cmd);
    register_command(&restart_cmd);
    register_command(&wifi_cmd);
    register_command(&ui_cmd);
    register_command(&touch_cmd);
    register_command(&sd_cmd);
    register_command(&bl_cmd);
    register_command(&cover_cmd);
    register_command(&audio_cmd);
    register_command(&bt_cmd);
    register_command(&radio_cmd);
    register_command(&music_cmd);
    register_command(&demo_cmd);
    register_command(&cpu_cmd);
    register_command(&tls_cmd);
}

static esp_console_repl_t *s_repl = NULL;

// Prepares the console (commands registered) without opening it: see console_start
extern "C" void console_init(void) {
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();

    repl_config.prompt = BGRN CONFIG_IDF_TARGET ">" AINSIrst;
    repl_config.max_cmdline_length = CONFIG_CONSOLE_MAX_COMMAND_LINE_LENGTH;
    repl_config.task_core_id = 1;   // Core 1, with LVGL: core 0 kept for the time-critical tasks

    esp_console_register_help_command();
    register_custom_commands();

    ESP_ERROR_CHECK(esp_console_new_repl_stdio(&repl_config, &s_repl));
    // esp_console_new_repl_stdio probes the terminal (escape sequence) and, without an answer, switches linenoise to
    // "dumb mode" for the whole session: no history (up/down arrows) and no line editing. At boot the terminal is
    // often not open yet (board on battery, reset by a flash): the normal mode is kept, the console is used with an
    // ANSI terminal (Tera Term, see the banner).
    linenoiseSetDumbMode(0);
}

// End of the initialisation (µSD mounted, WiFi stopped after the time sync): banner, then prompt
extern "C" void console_start(void) {
    if (s_repl == NULL) return;
    printf("\n");
    console_displayIntro();
    ESP_ERROR_CHECK(esp_console_start_repl(s_repl));
}
