// Resolutions that don't fit in memory (issue #368: a phone with 1 GB free closed the moment 3x was chosen, with no
// error: Android ends an app that takes too much). The same can happen on any machine, so one guard for all:
//  1. a question before a large size applies, when its estimate comes close to what is free (res_guard_ask; the menus)
//  2. when the size changes, a trial allocation of the estimate: refused, the size before it stays (res_guard_tick)
//  3. a file in the data folder while a size close to the limit is new (GUARD_S seconds in play). Still there at the
//     next start: the game closed on it, and the last size that worked is set again (res_guard_start). Quitting,
//     going to the background and the start screen remove it; so does getting through those seconds. A size that had
//     worked before is kept the first time (any crash or force quit looks the same) and set back the second.
// Tests: LARECOMP_SIM_FREE_MB=<n> free memory, LARECOMP_SIM_REFUSE_MB=<n> the driver refuses more than that.
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvn.h"
#include "output_scale.h"
#include "res_guard.h"
#include "../game_addresses.h"
#include "../paths.h"
#include "../platform.h"
#include "../settings.h"

#define GUARD_S 20
#define TIGHT 0.8   // of the free memory: asked about
#define CLOSE 0.5   // of it: tried first and watched (below it nothing here does anything)
#define MB (1024.0 * 1024.0)

// Bytes the render targets take per 1920x1080 of allocation scale (output_scale.h ax * ay == 1), measured in play
// (Metal, 1x to 3x; EoW's 1x is an area of 1.86: its 3D is 792 lines), and
// what the game loads besides them when it isn't running yet (the start screen). SMAA adds its three RGBA8 images.
#define TARGETS_EOW (71 * MB)
#define TARGETS_LA (203 * MB)
#define GAME_BASE (600 * MB)
// Vulkan takes more than its images add up to: they come in large blocks, and the sizes before a change are still there
// for a moment (Adreno 740, EoW: 1.8 GB more in use at 3x than at 1080p, the images alone 1.0 GB)
#ifdef __APPLE__
#define DRIVER 1.0
#else
#define DRIVER 1.5
#endif
#define SMAA_BYTES (3 * 4 * 1920.0 * 1080.0)

static double need_bytes(double area) {
    double b = game_other() ? TARGETS_EOW : TARGETS_LA;
    if (g_settings.antialias == AA_SMAA) b += SMAA_BYTES / (game_other() ? 1.86 : 1);
    return b * DRIVER * area;
}

static bool free_bytes(double *f) {
    const char *e = getenv("LARECOMP_SIM_FREE_MB");
    if (e) { *f = atof(e) * MB; return true; }
    uint64_t v;
    if (!renderer_memory_free(&v)) return false;
    *f = (double)v;
    return true;
}

static bool probe(double need) {
    const char *e = getenv("LARECOMP_SIM_REFUSE_MB");
    if (e && need > atof(e) * MB) return false;
    return renderer_memory_probe((uint64_t)need);
}

static _Atomic bool in_play;       // a frame was presented since the start / the last reboot
static _Atomic double accepted;    // the largest area the player said yes to in this run
static double cur_area;            // the size in use (0: none yet)
static double checked;             // the last one held against the free memory (a window dragged larger grows from it)
static int cur_mode;
static bool cur_dyn;

static double area_of(int mode, bool dyn, double dw, double dh, bool reshape) {
    return output_scale_area(dyn ? RES_DYNAMIC : mode, dw, dh, reshape);
}

bool res_guard_ask(int mode, bool dyn, double dw, double dh, bool reshape) {
    if (!(dw > 0) || !(dh > 0)) return false;
    double area = area_of(mode, dyn, dw, dh, reshape);
    double now = area_of(g_settings.res_mode, g_settings.dyn_res, dw, dh, reshape);
    if (area <= now * 1.001 || area <= atomic_load(&accepted) * 1.001) return false;  // (smaller, or answered already)
    double f, need = need_bytes(area) + (atomic_load(&in_play) ? 0 : GAME_BASE);
    if (!free_bytes(&f)) return false;
    bool tight = need > f * TIGHT;
    if (tight) LOG("[res] %s%d needs about %.0f MB, %.0f MB free: asking first\n", dyn ? "dynamic, " : "", mode, need / MB, f / MB);
    return tight;
}

void res_guard_accept(int mode, bool dyn, double dw, double dh, bool reshape) {
    double a = area_of(mode, dyn, dw, dh, reshape);
    if (a > atomic_load(&accepted)) atomic_store(&accepted, a);
}

// ---- the file: "<mode> <dynamic> <mode to go back to>"
static _Atomic bool armed;

static const char *guard_path(void) {
    static char p[1100];
    snprintf(p, sizeof p, "%s/resolution_check", rt_data_root());
    return p;
}

static void arm(int mode, bool dyn, int back) {
    FILE *f = fopen(guard_path(), "w");
    if (!f) return;
    fprintf(f, "%d %d %d\n", mode, dyn, back);
    fclose(f);
    atomic_store(&armed, true);
}

void res_guard_clean(const char *why) {
    if (atomic_exchange(&armed, false) && !remove(guard_path())) LOG("[res] resolution check done: %s\n", why);
}

static _Atomic int notice;
static int notice_from, notice_to;
int res_guard_notice(int *from, int *to, bool peek) {
    int n = peek ? atomic_load(&notice) : atomic_exchange(&notice, RES_NOTICE_NONE);
    *from = notice_from, *to = notice_to;
    return n;
}
static void notify(int kind, int from, int to) {
    notice_from = from, notice_to = to;
    atomic_store(&notice, kind);
}

static bool mode_ok(int m) { return m == RES_MATCH || (m >= 1 && m <= 4) || m == RES_Q75 || m == RES_Q50 || m == RES_Q25; }

void res_guard_start(void) {
    FILE *f = fopen(guard_path(), "r");
    if (!f) return;
    int mode, dyn, back;
    bool ok = fscanf(f, "%d %d %d", &mode, &dyn, &back) == 3 && mode_ok(mode) && mode_ok(back);
    fclose(f);
    remove(guard_path());
    if (!ok) return;
    if (!dyn && g_settings.res_worked == mode + 1) {
        LOG("[res] the last start closed within %d s, resolution %d had worked before: kept this time\n", GUARD_S, mode);
        g_settings.res_worked = 0;
        settings_save();
        return;
    }
    LOG("[res] the last start closed within %d s of resolution %d%s: back to %d\n", GUARD_S, mode, dyn ? " (dynamic)" : "", back);
    g_settings.res_mode = back, g_settings.res_auto = false, g_settings.dyn_res = false;
    settings_save();
    notify(RES_NOTICE_RECOVERED, dyn ? RES_DYNAMIC : mode, back);
}

// The size to go back to from `area`. Refused by the driver (must_fit): the one in use before, else the last that
// worked. After a crash the other way round (the one before may only have been stepped through). Else the next one down
static int step_back(double area, double dw, double dh, bool reshape, bool must_fit) {
    int c[7], n = 0;
    bool cur = cur_area > 0 && !cur_dyn;
    if (cur && must_fit) c[n++] = cur_mode;
    if (g_settings.res_worked) c[n++] = g_settings.res_worked - 1;
    if (cur && !must_fit) c[n++] = cur_mode;
    static const int down[] = {RES_MATCH, 1, RES_Q75, RES_Q50, RES_Q25};
    for (int i = 0; i < 5; i++) c[n++] = down[i];
    for (int i = 0; i < n; i++) {
        double a = area_of(c[i], false, dw, dh, reshape);
        if (a < area * 0.999 && (!must_fit || (cur && c[i] == cur_mode) || probe(need_bytes(a)))) return c[i];
    }
    return -1;
}

void res_guard_tick(double dw, double dh, bool reshape) {
    if (!(dw > 0) || !(dh > 0)) return;
    atomic_store(&in_play, true);
    int mode = g_settings.res_mode;
    bool dyn = g_settings.dyn_res;
    double area = area_of(mode, dyn, dw, dh, reshape);
    if (area == cur_area && mode == cur_mode && dyn == cur_dyn) {
        static uint64_t since;
        static double since_area;
        uint64_t now = plat_now_ns();
        if (since_area != area) since_area = area, since = now;
        if (now - since < (uint64_t)GUARD_S * 1000000000ull) return;
        if (atomic_load(&armed)) res_guard_clean("the game got through its first seconds at it");
        if (!dyn && g_settings.res_worked != mode + 1) g_settings.res_worked = mode + 1, settings_save();
        return;
    }
    // (a window being dragged larger: again only once it has grown by a tenth)
    if (area > checked * 1.1) {
        checked = area;
        double f, need = need_bytes(area);
        if (free_bytes(&f) && need > f * CLOSE) {
            LOG("[res] resolution %d%s: about %.0f MB of targets, %.0f MB free\n", mode, dyn ? " (dynamic)" : "", need / MB, f / MB);
            // (the file first: on a phone the trial itself can be what gets the app closed)
            int back = step_back(area, dw, dh, reshape, false);
            if (back >= 0) arm(mode, dyn, back);
            // The trial: not for a size that worked before. Without Vulkan's extra for one the player said yes to, and at
            // the start, with no older size still there: only what the images surely need may overrule those
            bool grown = cur_area > 0 && mode == cur_mode && !cur_dyn;  // (Match display in a larger window)
            bool worked = !dyn && g_settings.res_worked == mode + 1 && !grown;
            bool least = cur_area == 0 || area <= atomic_load(&accepted) * 1.001;
#ifdef __ANDROID__
            least = true;  // (Android closes apps to make room: a trial larger than the images got the game itself closed)
#endif
            uint64_t t0 = plat_now_ns();
            bool fits = worked || probe(least ? need / DRIVER : need);
            if (!worked) LOG("[res] trial allocation: %.1f ms\n", (double)(plat_now_ns() - t0) / 1e6);
            if (!fits && (back = step_back(area, dw, dh, reshape, true)) >= 0) {
                res_guard_clean("refused");
                LOG("[res] the driver refused %.0f MB: back to %d\n", need / MB, back);
                g_settings.res_mode = back, g_settings.res_auto = false, g_settings.dyn_res = false;
                settings_save();
                notify(RES_NOTICE_REFUSED, dyn ? RES_DYNAMIC : mode, back);
                mode = back, dyn = false;
                area = area_of(mode, dyn, dw, dh, reshape);
                checked = area;
            }
        }
    } else if (area < cur_area) {
        checked = area;
        res_guard_clean("a smaller size");
    } else if (atomic_load(&armed) && (mode != cur_mode || dyn != cur_dyn)) {
        res_guard_clean("another setting");
    }
    cur_area = area, cur_mode = mode, cur_dyn = dyn;
}

void res_guard_reset(void) {
    res_guard_clean("the game was reset");
    atomic_store(&in_play, false);
    cur_area = checked = 0;
}
