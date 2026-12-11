// Aggregated LVGL profiler running on the board (LvProfiler.c).
// Used as LV_PROFILER_INCLUDE when CONFIG_LV_USE_PROFILER=y (with CONFIG_LV_USE_PROFILER_BUILTIN disabled): LVGL's
// LV_PROFILER_*_BEGIN/END call lvprof_begin/lvprof_end, which add up the times instead of sending each event as text
// on the console (too slow, it would distort the measurements).
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void lvprof_begin(const char *tag);
void lvprof_end(const char *tag);

// LVGL context only
void lvprof_start(bool scene_now);                        // Reset, calibration, start of measurement. scene_now:
                                                          // 1st scene at once (otherwise at the 1st lv_obj_clean of the screen)
void lvprof_stop(void);                                   // End of measurement
void lvprof_print(const char *const *scene_names, int n); // Report per scene + total

#ifdef __cplusplus
}
#endif

#define LV_PROFILER_BUILTIN_BEGIN_TAG(tag) lvprof_begin(tag)
#define LV_PROFILER_BUILTIN_END_TAG(tag)   lvprof_end(tag)
#define LV_PROFILER_BUILTIN_BEGIN          lvprof_begin(__func__)
#define LV_PROFILER_BUILTIN_END            lvprof_end(__func__)
