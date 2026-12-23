# Target: ESP32-S31 only (ESP32-S31-WROOM-3-N16R16V base board)
if(CONFIG_AUDIO_MEZZ_PCM1794A)
    message(FATAL_ERROR "Mezzanine PCM1794A : pilote pas encore écrit (menuconfig > Mezz Audio)")
endif()
idf_component_register(
    SRCS
        "main.cpp"
        "Console.cpp"
        "MyWifi.cpp"
        "ESP32.cpp"
        "GuiEngine.cpp"
        "LcdDriverS31.cpp"
        "CoverArt.cpp"
        "FuelGauge.cpp"     # MAX17055 on the touch I2C bus of the base board
        "SdCard.cpp"        # µSD on SDMMC slot 0 (J4)
        "WifiScreen.cpp"    # Event functions of the SquareLine Wifi screen
        "AudioOut.cpp"      # I2S output to the DAC of the mezzanine
        "BtAudio.cpp"       # Bluetooth A2DP sink
        "AudioScreen.cpp"   # Bluetooth screen: the audio feed in detail
        "WebRadio.cpp"      # Web radio over WiFi; Bluetooth / radio mode switching
        "RadioScreen.cpp"   # Radio screen: station list and what plays
        "SdPlayer.cpp"      # µSD player: FLAC files (dr_flac), playlist = folder
        "MusicScreen.cpp"   # Music screen: card folders and what plays
        "VideoPlayer.cpp"   # Video demos from the µSD card (Bad Apple)
        "PlayerScreen.cpp"  # Home screen: player, volume, spectrum
        "UiWidgets.cpp"     # Pieces shared by the audio screens
        "DacPcm5122.cpp"    # DAC driver of the Adafruit PCM5122 board (CONFIG_AUDIO_MEZZ_PCM5122)
        # SquareLine-generated UI sources (lib/UI/CMakeLists.txt is not used: list a new export here)
        "../lib/UI/screens/ui_Setting.c"
        "../lib/UI/screens/ui_Wifi.c"
        "../lib/UI/components/ui_comp_hook.c"
        "../lib/UI/ui.c"
        "../lib/UI/ui_helpers.c"
        "../lib/UI/images/ui_img_backnewtonteamsmall_png.c"
        "../lib/UI/fonts/ui_font_Big.c"
        "../lib/UI/fonts/ui_font_Huge.c"
        "../lib/UI/fonts/ui_font_Medium.c"
        "../lib/UI/fonts/ui_font_Number.c"
        "../lib/UI/fonts/ui_font_Small.c"

    INCLUDE_DIRS
        "."
        "../lib/Config"
        "../lib/General"
        "../lib/UI"
    REQUIRES
        driver
        esp_app_format
        esp_driver_gpio
        esp_driver_ledc     # Backlight PWM (LcdDriverS31.cpp)
        esp_driver_jpeg     # Cover art, hardware JPEG decoder (CoverArt.cpp)
        esp_driver_i2s
        esp_hal_clock       # APLL sigma-delta fraction for the drift correction (AudioOut.cpp)
        bt
        esp_audio_codec     # AAC decoder (BtAudio.cpp), MP3 / AAC / FLAC / Ogg decoders (WebRadio.cpp)
        minimp3             # MP3 decoder of the web radio (components/minimp3)
        dr_flac             # FLAC decoder of the µSD player (components/dr_flac)
        stb_image           # Software JPEG fallback of the cover art (components/stb_image)
        esp_http_client     # Web radio streams
        mbedtls             # HTTPS: certificate bundle (esp_crt_bundle.h)
        oi_sbc              # SBC decoder of Bluedroid, built outside the stack (components/oi_sbc)
        esp_driver_i2c
        esp_driver_tsens
        esp_lcd
        esp_lcd_panel_io_additions
        esp_lcd_st7701
        esp_driver_ppa      # Rotation of the LVGL buffers into the frame buffer (LcdDriverS31.cpp)
        esp_mm
        esp_driver_sdmmc    # µSD card (SdCard.cpp)
        sdmmc
        fatfs
        esp_timer
        esp_wifi
        esp_event
        esp_netif
        nvs_flash
        console
        esp_stdio
        vfs
        esp_driver_spi  # Needed by LVGL's SPI files
        lvgl
    EMBED_FILES
        "cover_test.jpg"    # Four-colour 200 x 200 JPEG for the console test "cover test" (CoverArt.cpp)
)

if(CONFIG_LV_USE_PPA)
    idf_component_get_property(LVGL_COMPONENT_LIB lvgl__lvgl COMPONENT_LIB)
    target_link_libraries(${LVGL_COMPONENT_LIB} PRIVATE idf::esp_driver_ppa idf::esp_mm)
    # LVGL's PPA backend assumes the P4 L2 cache symbol; S31 uses 64-byte L1 D-cache lines.
    target_compile_definitions(${LVGL_COMPONENT_LIB} PRIVATE CONFIG_CACHE_L2_CACHE_LINE_SIZE=64)
endif()

# Aggregated LVGL profiler for the command "ui benchmark" (lib/LvProfiler), only if CONFIG_LV_USE_PROFILER=y
# (with CONFIG_LV_USE_PROFILER_BUILTIN disabled and CONFIG_LV_PROFILER_INCLUDE="lv_prof_agg.h").
# Compiled into LVGL, which calls it; --wrap=lv_obj_clean splits the measurements per scene.
if(CONFIG_LV_USE_PROFILER)
    idf_component_get_property(LVGL_PROF_LIB lvgl__lvgl COMPONENT_LIB)
    target_include_directories(${LVGL_PROF_LIB} PUBLIC "${CMAKE_CURRENT_LIST_DIR}/../lib/LvProfiler")
    target_sources(${LVGL_PROF_LIB} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../lib/LvProfiler/LvProfiler.c")
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=lv_obj_clean")
endif()
