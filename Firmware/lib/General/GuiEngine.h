#ifndef _GUI_ENGINE_H_
    #define _GUI_ENGINE_H_

    #include <stdbool.h>

    #ifdef __cplusplus
        extern "C" {
    #endif

    // Initialises LVGL, allocates the internal DMA buffers, configures the watchdog and starts the render task on
    // core 1
    void GuiEngine_init(void);

    // Asks the LVGL task (core 1) to run lv_demo_benchmark() on the real display (same buffers, PPA flush and bounce
    // buffers as the UI). Results are printed on the console. Callable from any task.
    void GuiEngine_requestBenchmark(void);

    // Starts (true) or stops printing, every second, the LVGL measurements of the displayed screen (FPS, CPU,
    // render, flush, free internal SRAM). Callable from any task.
    void GuiEngine_requestUiPerf(bool on);

    // Suspends (true) or resumes (false) the automatic screen sleep after SCREEN_TIMEOUT_MS without a touch.
    // Callable from any task (console "bl test").
    void GuiEngine_holdBacklight(bool hold);

    // Puts the screen to sleep (true) or wakes it up (false), done in the LVGL task (console "bl test")
    void GuiEngine_requestScreenSleep(bool sleep);
    const char *GuiEngine_screenName(void);   // Screen shown (approximate outside the LVGL task): console "ui stat"

    #ifdef __cplusplus
    }
    #endif

#endif // _GUI_ENGINE_H_
