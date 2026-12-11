#ifndef _GENERAL_H_
#define _GENERAL_H_
    #include "sdkconfig.h"
    #include "esp_random.h"

    // Time of day: SNTP server (over WiFi) and POSIX time zone (here: Montreal / Eastern time, with daylight saving)
    #define SNTP_SERVER  "pool.ntp.org"
    #define TIMEZONE     "EST5EDT,M3.2.0,M11.1.0"

    // ESP32-S31-WROOM-3-N16R16V
    // ER-TFT043A1-1 including: ST7701S + CST3240
    #define SCREEN_WIDTH   800
    #define SCREEN_HEIGHT  480

    #define TOUCH_SDA 0
    #define TOUCH_SCL 1
    #define TOUCH_RST 2
    #define TOUCH_INT 3

    #define LCD_SPI_CS  50
    #define LCD_SPI_SCL 52
    #define LCD_SPI_SDA 51
    #define LCD_RST 49
    #define LCD_BACKLIGHT_EN 60

    #define RGB_HSYNC 40
    #define RGB_VSYNC 39
    #define RGB_DE 38
    #define RGB_PCLK 42
    #define RGB_DATA0 4
    #define RGB_DATA1 5
    #define RGB_DATA2 6
    #define RGB_DATA3 7
    #define RGB_DATA4 8
    #define RGB_DATA5 9
    #define RGB_DATA6 10
    #define RGB_DATA7 11
    #define RGB_DATA8 12
    #define RGB_DATA9 13
    #define RGB_DATA10 14
    #define RGB_DATA11 15
    #define RGB_DATA12 16
    #define RGB_DATA13 17
    #define RGB_DATA14 18
    #define RGB_DATA15 19

    // Audio mezzanine, chosen at build time (menuconfig > Mezz Audio)
    #if CONFIG_AUDIO_MEZZ_PCM5122
        // Adafruit PCM5122 I2S DAC (product 6421) plugged straight into J5, hardware mode (no I2C), DAC secondary:
        // the S31 generates MCK (SCK), BCK and LRCK. With SCK present the PCM5122 PLL is off and the DAC runs from
        // SCK (datasheet SLAS763C, 8.3.6.1 and 8.3.6.3): best jitter.
        #define I2S_BCK   45
        #define I2S_LRCK  43    // WSEL
        #define I2S_DOUT  44    // DIN
        #define I2S_MCLK  46    // MCK -> SCK
        #define DAC_MUTE  47    // XSMT: low = soft mute (104-sample ramp), high = play
        // Lout of the board lands on IO48 through J5. Never drive it: the output is 2.1 Vrms ground-centred
        // (about -3 V peaks). The firmware keeps the pad disconnected (no input, no output, no pull).
        #define DAC_LOUT_PIN 48
    #elif CONFIG_AUDIO_MEZZ_PCM1794A
        // ESP32-Mezz-Audio (KiCad): PCM1794A, 22.5792 / 24.576 MHz oscillators selected by the S31,
        // OPA1612 / OPA1622. Driver not written yet.
        #define I2S_BCK   -1
        #define I2S_LRCK  -1
        #define I2S_DOUT  -1
        #define I2S_MCLK  -1    // REFCLK
        #define DAC_MUTE  -1
    #endif


    // Random number source
    inline int32_t console_random(void){return esp_random();}

#endif
