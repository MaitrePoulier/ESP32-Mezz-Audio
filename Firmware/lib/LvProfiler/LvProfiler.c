// Aggregated LVGL profiler running on the board, used by the console command "ui benchmark".
// Compiled into LVGL (main/CMakeLists.txt) only if CONFIG_LV_USE_PROFILER=y.
//
// Each LVGL LV_PROFILER_BEGIN/END pair adds up, per function (tag):
//   - calls,
//   - self time: duration minus that of the profiled functions called inside,
//   - inclusive time: counted at the outermost level only (no double count in recursion).
// Times are in CPU cycles (cycle counter, interrupts included: the RGB panel ISRs running on core 1 are therefore
// included in the interrupted function).
// Benchmark split per scene: each lv_obj_clean(active screen) starts a new scene (lv_demo_benchmark calls
// lv_obj_clean when it loads each scene; --wrap=lv_obj_clean).
#include "lvgl.h"

#if LV_USE_PROFILER

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_cpu.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

#define PROF_SLOTS   512    // Power of 2
#define PROF_STACK   64
#define PROF_SCENES  24
#define PROF_TOP_SCENE 20
#define PROF_TOP_TOTAL 30

typedef struct {
    const char *tag;
    uint32_t count;
    int32_t depth;
    uint64_t self;
    uint64_t incl;
} prof_entry_t;

typedef struct {
    const char *tag;
    uint32_t start;
    uint32_t child;
} prof_frame_t;

typedef struct {
    prof_entry_t *tab;      // Copy in PSRAM
    int64_t wall_us;
    uint32_t events;
    uint32_t lost;
} prof_scene_t;

static prof_entry_t s_tab[PROF_SLOTS];      // Active table in internal SRAM
static prof_frame_t s_stack[PROF_STACK];
static int s_sp;
static uint32_t s_events, s_lost;
static volatile bool s_active;
static TaskHandle_t s_owner;
static int s_scene = -1;
static int64_t s_scene_start_us;
static prof_scene_t s_scenes[PROF_SCENES];
static uint32_t s_cycles_per_us = 1;
static uint32_t s_pair_cycles;

static inline prof_entry_t *lookup_in(prof_entry_t *tab, const char *tag)
{
    uint32_t h = ((uint32_t)(uintptr_t)tag * 2654435761u) >> (32 - __builtin_ctz(PROF_SLOTS));
    for (uint32_t i = 0; i < PROF_SLOTS; i++) {
        prof_entry_t *e = &tab[(h + i) & (PROF_SLOTS - 1)];
        if (e->tag == tag) return e;
        if (e->tag == NULL) {
            e->tag = tag;
            return e;
        }
    }
    return NULL;   // Table full
}

static inline bool in_scope(void)
{
    return s_active && !xPortInIsrContext() && xTaskGetCurrentTaskHandle() == s_owner;
}

void lvprof_begin(const char *tag)
{
    if (!in_scope()) return;
    if (s_sp >= PROF_STACK) {
        s_lost++;
        return;
    }
    prof_entry_t *e = lookup_in(s_tab, tag);
    if (e) e->depth++;
    else s_lost++;
    s_events++;
    prof_frame_t *f = &s_stack[s_sp++];
    f->tag = tag;
    f->child = 0;
    f->start = esp_cpu_get_cycle_count();
}

static void pop_frame(uint32_t now)
{
    prof_frame_t *f = &s_stack[--s_sp];
    uint32_t d = now - f->start;
    prof_entry_t *e = lookup_in(s_tab, f->tag);
    if (e) {
        e->count++;
        e->self += (d > f->child) ? d - f->child : 0;
        if (--e->depth <= 0) {
            e->incl += d;
            e->depth = 0;
        }
    }
    if (s_sp > 0) s_stack[s_sp - 1].child += d;
}

void lvprof_end(const char *tag)
{
    uint32_t now = esp_cpu_get_cycle_count();
    if (!in_scope()) return;
    int i = s_sp - 1;
    while (i >= 0 && s_stack[i].tag != tag) i--;
    if (i < 0) {   // Same text, other pointer?
        i = s_sp - 1;
        while (i >= 0 && strcmp(s_stack[i].tag, tag) != 0) i--;
    }
    if (i < 0) {
        s_lost++;
        return;
    }
    while (s_sp - 1 > i) {   // Missing ENDs above: closed now
        s_lost++;
        pop_frame(now);
    }
    pop_frame(now);
}

static void reset_table(void)
{
    memset(s_tab, 0, sizeof(s_tab));
    s_events = 0;
    s_lost = 0;
    // Functions still open only count in the new table from now on
    uint32_t now = esp_cpu_get_cycle_count();
    for (int i = 0; i < s_sp; i++) {
        prof_entry_t *e = lookup_in(s_tab, s_stack[i].tag);
        if (e) e->depth++;
        s_stack[i].start = now;
        s_stack[i].child = 0;
    }
}

static void snapshot_scene(void)
{
    if (s_scene < 0 || s_scene >= PROF_SCENES) return;
    prof_scene_t *sc = &s_scenes[s_scene];
    if (sc->tab == NULL) sc->tab = heap_caps_malloc(sizeof(s_tab), MALLOC_CAP_SPIRAM);
    if (sc->tab) memcpy(sc->tab, s_tab, sizeof(s_tab));
    sc->wall_us = esp_timer_get_time() - s_scene_start_us;
    sc->events = s_events;
    sc->lost = s_lost;
}

void __real_lv_obj_clean(lv_obj_t *obj);
void __wrap_lv_obj_clean(lv_obj_t *obj)
{
    if (in_scope() && obj == lv_screen_active()) {
        snapshot_scene();
        s_scene++;
        reset_table();
        s_scene_start_us = esp_timer_get_time();
    }
    __real_lv_obj_clean(obj);
}

void lvprof_start(bool scene_now)
{
    // Cycles per µs, measured (20 ms)
    uint32_t c0 = esp_cpu_get_cycle_count();
    int64_t t0 = esp_timer_get_time();
    while (esp_timer_get_time() - t0 < 20000) {
    }
    uint32_t c1 = esp_cpu_get_cycle_count();
    int64_t t1 = esp_timer_get_time();
    s_cycles_per_us = (uint32_t)((c1 - c0) / (uint32_t)(t1 - t0));
    if (s_cycles_per_us == 0) s_cycles_per_us = 1;

    for (int i = 0; i < PROF_SCENES; i++) {
        s_scenes[i].wall_us = 0;
        s_scenes[i].events = 0;
        s_scenes[i].lost = 0;
    }
    s_owner = xTaskGetCurrentTaskHandle();
    s_sp = 0;
    s_scene = -1;
    reset_table();
    s_active = true;

    // Cost of a BEGIN/END pair (warm cache: lower bound)
    static const char calib[] = "lvprof_calib";
    uint32_t a = esp_cpu_get_cycle_count();
    for (int i = 0; i < 1000; i++) {
        lvprof_begin(calib);
        lvprof_end(calib);
    }
    s_pair_cycles = (esp_cpu_get_cycle_count() - a) / 1000;
    reset_table();
    s_scene = scene_now ? 0 : -1;
    s_scene_start_us = esp_timer_get_time();
}

void lvprof_stop(void)
{
    if (!s_active) return;
    snapshot_scene();
    s_active = false;
}

static const prof_entry_t *s_sort_tab;
static int cmp_self_desc(const void *a, const void *b)
{
    uint64_t x = s_sort_tab[*(const uint16_t *)a].self;
    uint64_t y = s_sort_tab[*(const uint16_t *)b].self;
    return (x < y) - (x > y);
}

// Prints the most expensive rows (self time) of a table, in % of wall_cycles
static void print_table(const prof_entry_t *tab, uint64_t wall_cycles, int top)
{
    static uint16_t idx[PROF_SLOTS];
    int n = 0;
    uint64_t self_sum = 0;
    for (int i = 0; i < PROF_SLOTS; i++) {
        if (tab[i].tag != NULL && tab[i].count > 0) {
            idx[n++] = (uint16_t)i;
            self_sum += tab[i].self;
        }
    }
    s_sort_tab = tab;
    qsort(idx, n, sizeof(idx[0]), cmp_self_desc);
    if (wall_cycles == 0) wall_cycles = 1;
    printf("  %6s %9s %6s %10s  %s\r\n", "propre", "propre", "incl", "appels", "fonction");
    for (int k = 0; k < n && k < top; k++) {
        const prof_entry_t *e = &tab[idx[k]];
        uint32_t self_pm = (uint32_t)(1000 * e->self / wall_cycles);   // Per mille
        uint32_t incl_pm = (uint32_t)(1000 * e->incl / wall_cycles);
        printf("  %3lu.%lu%% %7llums %3lu.%lu%% %10lu  %s\r\n",
               (unsigned long)(self_pm / 10), (unsigned long)(self_pm % 10),
               (unsigned long long)(e->self / s_cycles_per_us / 1000),
               (unsigned long)(incl_pm / 10), (unsigned long)(incl_pm % 10), (unsigned long)e->count, e->tag);
    }
    uint32_t in_pm = (uint32_t)(1000 * self_sum / wall_cycles);
    uint32_t out_pm = in_pm < 1000 ? 1000 - in_pm : 0;
    printf("  %3lu.%lu%% hors fonctions profilées (attente, autres tâches, code LVGL non instrumenté au 1er niveau)\r\n",
           (unsigned long)(out_pm / 10), (unsigned long)(out_pm % 10));
}

void lvprof_print(const char *const *scene_names, int n)
{
    printf("\r\n===== Profil LVGL (temps propre = hors fonctions profilées appelées) =====\r\n");
    printf("CPU %lu cycles/us, paire BEGIN/END ~%lu cycles (surcoût inclus dans les temps)\r\n",
           (unsigned long)s_cycles_per_us, (unsigned long)s_pair_cycles);

    prof_entry_t *total = heap_caps_calloc(PROF_SLOTS, sizeof(prof_entry_t), MALLOC_CAP_SPIRAM);
    int64_t total_wall_us = 0;
    uint64_t total_events = 0;

    for (int s = 0; s < n && s < PROF_SCENES; s++) {
        const prof_scene_t *sc = &s_scenes[s];
        if (sc->tab == NULL || sc->wall_us <= 0) continue;
        uint64_t wall = (uint64_t)sc->wall_us * s_cycles_per_us;
        uint32_t overhead_pc = (uint32_t)(100ULL * sc->events * s_pair_cycles / (wall ? wall : 1));
        printf("\r\n--- %s : %lu ms, %lu appels profilés (surcoût ~%lu %%) ---\r\n", scene_names[s],
               (unsigned long)(sc->wall_us / 1000), (unsigned long)sc->events, (unsigned long)overhead_pc);
        if (sc->lost) printf("  (%lu BEGIN/END non appariés ou table pleine)\r\n", (unsigned long)sc->lost);
        print_table(sc->tab, wall, PROF_TOP_SCENE);

        total_wall_us += sc->wall_us;
        total_events += sc->events;
        if (total) {
            for (int i = 0; i < PROF_SLOTS; i++) {
                const prof_entry_t *e = &sc->tab[i];
                if (e->tag == NULL || e->count == 0) continue;
                prof_entry_t *t = lookup_in(total, e->tag);
                if (!t) continue;
                t->count += e->count;
                t->self += e->self;
                t->incl += e->incl;
            }
        }
    }

    if (total && total_wall_us > 0) {
        printf("\r\n--- TOTAL %d scènes : %lu ms, %llu appels profilés ---\r\n", n,
               (unsigned long)(total_wall_us / 1000), (unsigned long long)total_events);
        print_table(total, (uint64_t)total_wall_us * s_cycles_per_us, PROF_TOP_TOTAL);
    }
    free(total);
    printf("===== Fin du profil =====\r\n");
}

#endif // LV_USE_PROFILER
