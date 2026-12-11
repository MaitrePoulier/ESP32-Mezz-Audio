SET(SOURCES screens/ui_Setting.c
    screens/ui_Wifi.c
    ui.c
    components/ui_comp_hook.c
    ui_helpers.c
    images/ui_img_backnewtonteamsmall_png.c
    fonts/ui_font_Big.c
    fonts/ui_font_Huge.c
    fonts/ui_font_Medium.c
    fonts/ui_font_Number.c
    fonts/ui_font_Small.c)

add_library(ui ${SOURCES})
