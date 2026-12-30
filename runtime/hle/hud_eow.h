// Echoes of Wisdom's HUD buttons, as runtime/hle/hud_eow.c finds them, for the on-screen controls' icons
// (runtime/nvn/texpatch.c texpatch_eow_slot_icon).
#pragma once

enum {
    HUD_SLOT_UNKNOWN,  // (its pane isn't found yet)
    HUD_SLOT_EMPTY,    // nothing on it
    HUD_SLOT_HIDDEN,   // something on it, not drawn now: a menu, a cutscene, Swordfighter Form
    HUD_SLOT_SHOWN,
};
int hud_eow_slot_at(int slot, float *x, float *y);  // (0 Y, 1 X)
int hud_eow_link_parts(float xy[3][2]);
