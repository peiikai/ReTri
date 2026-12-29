#include "res_guard_ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../nvn/res_guard.h"
#include "../settings.h"
#include "i18n.h"
#include "menu.h"
#include "plastic.h"

extern int g_win_px_w, g_win_px_h;  // (menu.mm)
extern "C" bool widescreen_allowed(void);

static bool g_asking;
static int g_mode;
static bool g_dyn;
static int g_kind, g_from, g_to;  // (a message shown: RES_NOTICE_*)

static const char *mode_name(int m) {
    switch (m) {
    case RES_DYNAMIC: return L("Dynamic resolution");
    case RES_Q75: return "75%";
    case RES_Q50: return "50%";
    case RES_Q25: return "25%";
    case 1: return "1x";
    case 2: return "2x";
    case 3: return "3x";
    case 4: return "4x";
    default: return L("Match display");
    }
}

void res_guard_ui_ask(int mode, bool dyn) { g_asking = true, g_mode = mode, g_dyn = dyn; }

bool res_guard_ui_up(void) {
    int a, b;
    return g_asking || g_kind || res_guard_notice(&a, &b, true) != RES_NOTICE_NONE;
}

bool res_guard_ui_popup(float scale, ImFont *font, ImFont *font_big) {
    if (!g_asking && !g_kind) g_kind = res_guard_notice(&g_from, &g_to, false);
    if (!g_asking && !g_kind) return false;
    if (!ImGui::IsPopupOpen("##resguard")) ImGui::OpenPopup("##resguard");
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("##resguard", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar |
                                                        ImGuiWindowFlags_NoMove))
        return false;
    if (ImGui::IsWindowAppearing()) ImGui::SetNavCursorVisible(true);  // (the button it starts on is lit: menu.mm ask_popup)
    bool ask = g_asking, done = false;
    char t[768];
    if (ask)
        snprintf(t, sizeof t, L("%s may need more memory than this device has free, and the game could close. Use it anyway?"),
                 mode_name(g_dyn ? RES_DYNAMIC : g_mode));
    else {
        char from[128];
        snprintf(from, sizeof from, "%s", mode_name(g_from));
        snprintf(t, sizeof t, g_kind == RES_NOTICE_REFUSED
                     ? L("%s needs more memory than this device can give. The resolution is back at %s.")
                     : L("The game closed soon after the resolution changed to %s. It is back at %s."), from, mode_name(g_to));
    }
    ImGui::PushFont(font_big);
    ImGui::TextColored(plastic_col(plastic_theme().title), "%s", L("Resolution"));
    ImGui::PopFont();
    ImGui::PushFont(font);
    ImGui::Spacing();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + fminf(820 * scale, ds.x * 0.8f));
    ImGui::TextUnformatted(t);
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    ImGui::Spacing();
    ImVec2 bs(260 * scale, 0);
    for (const char *s : {L("Cancel"), L("Use it anyway")})
        bs.x = fmaxf(bs.x, ImGui::CalcTextSize(s).x + 2 * ImGui::GetStyle().FramePadding.x + 16 * scale);
    // LARECOMP_RES_ASK=yes / cancel (test): presses that button half a second after the question opens
    static const char *test = getenv("LARECOMP_RES_ASK");
    static int frames;
    bool pressed = test && ++frames == 30;
    if (ImGui::Button(ask ? L("Cancel") : L("OK"), bs) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (pressed && (!ask || !strcmp(test, "cancel"))))
        done = true;
    ImGui::SetItemDefaultFocus();
    if (ask) {
        ImGui::SameLine();
        if (ImGui::Button(L("Use it anyway"), bs) || (pressed && !strcmp(test, "yes"))) {
            res_guard_accept(g_mode, g_dyn, g_win_px_w, g_win_px_h, widescreen_allowed());
            if (g_dyn) g_settings.dyn_res = true;
            else g_settings.res_mode = g_mode, g_settings.res_auto = false;
            done = true;
        }
    }
    ImGui::PopFont();
    if (done) g_asking = false, g_kind = 0, frames = 0, ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    return done;
}
