// µSD card: ESP-IDF SDMMC + FATFS driver (esp_vfs_fat_sdmmc_mount / esp_vfs_fat_sdcard_format_cfg), like
// examples/storage/sd_card/sdmmc
#include "SdCard.h"
#include "Console.h"   // sd info display
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "sd_protocol_defs.h"   // SD_OCR_SDHC_CAP (sd info)
#include "driver/sdmmc_host.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "SdCard";

// --- Hardware (ESP32-BaseBoard, PCB esp32-V2) ---
// J4 (MSD-4-A): CLK GPIO24, CMD GPIO25, D0..D3 GPIO20..23 = IOMUX pins of slot 0 of the S31 SDMMC host
// (SDMMC_SLOT_CONFIG_DEFAULT). Card powered from +3.3 V, 3.3 V signals (no internal LDO, like Espressif's ESP32-S31
// KORVO test board). Card detect (DET) not wired. No external pull-up on CMD/D0..D3: the internal pull-ups are
// enabled, and the ESP-IDF docs say external ones are not required on the S31 (internal SD IO power domain).

// Cluster size used for formatting (FAT32): 32 KB, Windows' value for 32 to 64 GB cards; larger clusters speed up
// writing large measurement files.
static constexpr size_t ALLOCATION_UNIT = 32 * 1024;

static sdmmc_card_t *s_card = nullptr;

// Runs fn on core 1 and waits for its result: esp_vfs_fat_sdmmc_mount installs the SDMMC interrupt on the calling
// core, and the caller (console or another task) may run on core 0, kept for the time-critical tasks.
static esp_err_t run_on_core1(esp_err_t (*fn)(void))
{
    if (xPortGetCoreID() == 1) return fn();

    struct Job { esp_err_t (*fn)(void); esp_err_t result; TaskHandle_t caller; };
    Job job = {fn, ESP_FAIL, xTaskGetCurrentTaskHandle()};
    if (xTaskCreatePinnedToCore([](void *arg) {
            Job *j = static_cast<Job *>(arg);
            j->result = j->fn();
            xTaskNotifyGive(j->caller);
            vTaskDelete(NULL);
        }, "sd_core1", 8192, &job, 5, NULL, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return job.result;
}

static esp_err_t mount_card(bool format_if_unreadable)
{
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();           // Slot 0 on S31, 20 MHz (SDMMC_FREQ_DEFAULT)
    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 4;
    slot_config.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {};
    mount_config.format_if_mount_failed = format_if_unreadable;
    mount_config.max_files = 5;
    mount_config.allocation_unit_size = ALLOCATION_UNIT;

    const esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot_config, &mount_config, &s_card);
    if (err != ESP_OK) s_card = nullptr;
    return err;
}

static esp_err_t mount_core1(void)
{
    if (s_card != nullptr) return ESP_OK;
    const esp_err_t err = mount_card(false);   // Never erases data on its own
    if (err == ESP_FAIL) {
        ESP_LOGW(TAG, "Carte détectée mais pas de FAT lisible (neuve, exFAT ou NTFS ?) : 'sd format' pour la formater");
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "Pas de carte µSD utilisable : %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "Carte µSD montée sur %s (%s, %lu Mo)", SD_MOUNT_POINT, s_card->cid.name,
                 (unsigned long)((uint64_t)s_card->csd.capacity * s_card->csd.sector_size / (1024 * 1024)));
    }
    return err;
}

static esp_err_t format_core1(void)
{
    if (s_card == nullptr) {
        esp_err_t err = mount_card(false);
        if (err == ESP_FAIL) {
            // Card present but unreadable file system: ESP-IDF partitions it (MBR) and formats it
            ESP_LOGI(TAG, "Formatage de la carte (illisible)...");
            err = mount_card(true);
            if (err == ESP_OK) ESP_LOGI(TAG, "Carte formatée en FAT32 et montée");
            return err;
        }
        if (err != ESP_OK) return err;   // No card
    }
    // Readable card: the existing partition is formatted
    ESP_LOGI(TAG, "Formatage de la carte...");
    esp_vfs_fat_mount_config_t cfg = {};
    cfg.max_files = 5;
    cfg.allocation_unit_size = ALLOCATION_UNIT;
    const esp_err_t err = esp_vfs_fat_sdcard_format_cfg(SD_MOUNT_POINT, s_card, &cfg);
    if (err == ESP_OK) ESP_LOGI(TAG, "Carte formatée en FAT32 et montée");
    return err;
}

esp_err_t SdCard_mount(void)
{
    return run_on_core1(mount_core1);
}

esp_err_t SdCard_format(void)
{
    return run_on_core1(format_core1);
}

static esp_err_t unmount_core1(void)
{
    if (s_card == nullptr) return ESP_OK;
    const esp_err_t err = esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_card);
    if (err == ESP_OK) s_card = nullptr;
    return err;
}

esp_err_t SdCard_unmount(void)
{
    return run_on_core1(unmount_core1);   // Frees the SDMMC interrupt on the core that installed it
}

bool SdCard_isMounted(void)
{
    return s_card != nullptr;
}

FILE *SdCard_createFileAt(const char *name, time_t when, int part, const char *mode, char *path, size_t path_size)
{
    if (s_card == nullptr || name == nullptr) return nullptr;

    // "<base>_YYYY-MM-DD_HHhMMmSS[_NN].<ext>": readable, no ':' (forbidden in FAT and on Windows), no space, and
    // sorted chronologically. Local time (SNTP at boot; without a sync, the clock starts at 1970-01-01).
    struct tm local;
    localtime_r(&when, &local);
    char stamp[24];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d_%Hh%Mm%S", &local);
    char part_text[16] = "";
    if (part > 0) snprintf(part_text, sizeof(part_text), "_%02d", part);

    const char *dot = strrchr(name, '.');
    const int base_len = (dot != nullptr) ? (int)(dot - name) : (int)strlen(name);
    const char *ext = (dot != nullptr) ? dot : "";

    char full[128];
    snprintf(full, sizeof(full), "%s/%.*s_%s%s%s", SD_MOUNT_POINT, base_len, name, stamp, part_text, ext);
    struct stat st;
    for (int n = 2; stat(full, &st) == 0 && n < 100; n++) {   // Same name (same second): suffix -2, -3...
        snprintf(full, sizeof(full), "%s/%.*s_%s%s-%d%s", SD_MOUNT_POINT, base_len, name, stamp, part_text, n, ext);
    }

    FILE *f = fopen(full, mode);
    if (f == nullptr) {
        ESP_LOGW(TAG, "Impossible de créer %s", full);
        return nullptr;
    }
    if (path != nullptr && path_size > 0) strlcpy(path, full, path_size);
    return f;
}

FILE *SdCard_createFile(const char *name, const char *mode, char *path, size_t path_size)
{
    return SdCard_createFileAt(name, time(NULL), 0, mode, path, path_size);
}

void SdCard_printInfo(void)
{
    console_section("Carte µSD");
    if (s_card == nullptr) {
        console_row("État", "non montée ('sd mount' pour réessayer, 'sd format OUI' pour une carte neuve)");
        printf("\n");
        return;
    }
    const sdmmc_card_t *c = s_card;
    console_row("Nom", "%s", c->cid.name);
    console_row("Type", "%s", c->is_mmc ? "MMC" : (c->ocr & SD_OCR_SDHC_CAP) ? "SDHC/SDXC" : "SDSC");
    console_row("Vitesse", "%.1f MHz (bus %d bits)", c->real_freq_khz / 1000.0, 1 << c->log_bus_width);
    console_row("Capacité", "%llu Mo", (unsigned long long)c->csd.capacity * c->csd.sector_size / (1024 * 1024));
    uint64_t total = 0, free_bytes = 0;
    if (esp_vfs_fat_info(SD_MOUNT_POINT, &total, &free_bytes) == ESP_OK) {
        console_row("FAT32", "%llu Mo au total, %llu Mo libres", total / (1024 * 1024), free_bytes / (1024 * 1024));
    }
    console_row("Montée sur", "%s", SD_MOUNT_POINT);
    printf("\n");
}
