#pragma once
// Resolutions that need more memory than the machine has free (runtime/nvn/res_guard.c): a warning before one applies,
// a step back when the driver refuses the memory, and the last one that worked after a start that closed on it.
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// The menus, before `mode` (RES_*; dyn: Dynamic resolution on) applies in a dw x dh window: true when it may not fit in
// the memory free now and the player hasn't said yes to one as large in this run.
bool res_guard_ask(int mode, bool dyn, double dw, double dh, bool reshape);
void res_guard_accept(int mode, bool dyn, double dw, double dh, bool reshape);  // the player said yes

// The presenting thread, before output_scale: steps back (g_settings) when the driver refuses the memory of a larger size
void res_guard_tick(double dw, double dh, bool reshape);

void res_guard_start(void);            // once the settings are loaded: did the last start close right after a change?
void res_guard_clean(const char *why); // a normal end (quit, the background, back to the start screen): nothing to recover
void res_guard_reset(void);            // in-place reboot: every target is gone

// Something to tell the player, once (the menus: res_guard_ui.mm)
enum { RES_NOTICE_NONE, RES_NOTICE_REFUSED, RES_NOTICE_RECOVERED };
int res_guard_notice(int *from, int *to, bool peek);  // from / to: RES_* (from RES_DYNAMIC: Dynamic resolution)

// The backends (vulkan/device.c, metal.m)
bool renderer_memory_free(uint64_t *bytes);   // what this process can still allocate for the GPU (false: not reported)
bool renderer_memory_probe(uint64_t bytes);   // whether the driver hands out that much now (given back at once)
#ifdef __cplusplus
}
#endif
