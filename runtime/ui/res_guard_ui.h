// The resolution guard's question and messages (runtime/nvn/res_guard.h), over the in-game menu and the start screen.
#pragma once
#include "imgui.h"

// Asks before `mode` (RES_*; dyn: Dynamic resolution on) applies: Yes sets it, Cancel leaves the settings as they are
void res_guard_ui_ask(int mode, bool dyn);
// a question or a message is up, or waits for the menu (the page and the live preview take no input meanwhile)
bool res_guard_ui_up(void);
// Draws it, once a frame. True the frame it closed.
bool res_guard_ui_popup(float scale, ImFont *font, ImFont *font_big);
