#ifndef SD_CARD_H
    #define SD_CARD_H

    #include <stdbool.h>
    #include <stddef.h>
    #include <stdio.h>
    #include <time.h>
    #include "esp_err.h"

    // µSD card (J4 of the ESP32-BaseBoard): SDMMC host slot 0, 4-bit bus, FAT32
    // (read and written by Windows 10/11 and Debian; exFAT does not exist in ESP-IDF's FatFs)
    #define SD_MOUNT_POINT "/sdcard"

    #ifdef __cplusplus
        extern "C" {
    #endif

    // Mounts the card on SD_MOUNT_POINT (POSIX/stdio functions afterwards). Never formats.
    // Mount and format run on core 1 (SDMMC interrupt kept off core 0).
    esp_err_t SdCard_mount(void);
    esp_err_t SdCard_unmount(void);
    bool      SdCard_isMounted(void);

    // ERASES THE WHOLE CARD: one MBR partition, FAT32, 32 KB clusters. Mounts the card if needed, including a new
    // or unreadable card (exFAT, NTFS...). The card stays mounted afterwards.
    esp_err_t SdCard_format(void);

    // Creates a file named after name ("blTest.csv") followed by the creation date and time:
    // "/sdcard/blTest_YYYY-MM-DD_HHhMMmSS.csv" (suffix -2, -3... if that name already exists).
    // mode: as fopen ("w", "wb"...). path (optional) receives the full path. NULL on failure.
    FILE *SdCard_createFile(const char *name, const char *mode, char *path, size_t path_size);

    // Same with an imposed date (when) and a part number (part > 0: "_01", "_02"... after the time), for the
    // successive files of one recording: "Log_YYYY-MM-DD_HHhMMmSS_01.csv"
    FILE *SdCard_createFileAt(const char *name, time_t when, int part, const char *mode, char *path, size_t path_size);

    // Console "sd info": card state (name, type, speed, bus, size, free space)
    void SdCard_printInfo(void);

    #ifdef __cplusplus
        }
    #endif

#endif // SD_CARD_H
