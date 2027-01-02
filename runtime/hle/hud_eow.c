// Echoes of Wisdom's HUD at the window's edges (General > HUD = At edges, as runtime/hle/hud_corners.c does LA's): the
// hearts, the energy gauge and the D-pad icons go to the screen's left edge, the map and the item buttons to its
// right. Phones and tablets (At edges is their default): the mini map from the lower right to the upper right, and the
// HUD's Y / X item buttons to the left of the map, in a row with it; the map and the buttons only while the on-screen
// controls are up (a controller in use: where the game puts them). With "Hide X / Y on the HUD" (touch_hide_xy_hud)
// they're put out of sight while the on-screen controls (which show the same icons) are up: moved off the screen, not
// hidden, so the HUD still draws the slots' icons and the touch Y / X (and A in Swordfighter Form) follow them
// (runtime/nvn/texpatch.c texpatch_eow_slot_icon).
//
// EoW's HUD is several layouts, each its own pane tree (1920 x 1080 units, y up, origin in the middle):
//   HeartGaugeList  N_Life_00 (under N_HUD_00)                          the hearts, (-903, 514)
//   MiniMap         N_InOut_00 (child P_MiniMapBase_00, 300 x 300)        the map, (786, -386)
//   SetSlotPasteActor N_Item_00 (child L_CopySetItem_00 at (724, 442))  Y: the echo
//   SetSlotUseItem  N_Item_00 (child L_SetItem_00 at (866, 458))        X: an item
//   SetSlotLink     N_InOut_00 (children L_SetItem_00..02)              Swordfighter Form's buttons
//   LinkGauge       N_InOut_00 (child N_LvUpInOut_00)                   the energy gauge, (-918, 422)
//   Operate         N_InOut_00 (child L_Operate_00)                     the D-pad's icons, (-853, 259)
// There is no hook in the HUD's code: the panes are found by their names in the game's memory (a scan on a thread of
// our own), each checked by its parent and children. The game thread (hud_eow_tick, at nvnWindowAcquireTexture, once a
// frame) moves them: the game's own position plus the move, every frame.
// Every load makes a new HUD: all but the map about 1.5 s before it fades in, the map as it fades in, and only where
// there is one (outdoors; most rooms have none). So the scans are close together after a load and at a fade-in, and
// every 2 seconds otherwise (#395). All the game's layouts are in a few MB (seen from the title on: their "RootPane"s), and those
// are what's scanned; often a new pane is where an old one was, which is looked at first, every frame.
// nn::ui2d::Pane as in LA (hud_corners.c): parent +0x18, children +0x20 (next +0x28), translate +0x30, flags +0x58
// (1: visible, 0x10: matrix dirty), alpha +0x5A, name +0xB0.
// The draws are widened into the screen's bars by hud_corners.c's render-thread part (hud_corners_set_other).
#include "../game_addresses.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../platform.h"
#include "../settings.h"
#include "hud_eow.h"

float widescreen_factor(void);
void hud_corners_set_other(bool active, float left, float right, float up);  // runtime/hle/hud_corners.c
extern int kernel_data_regions(uint64_t *a, uint64_t *s, int max);
extern uint64_t renderer_present_count(void);
#if PLAT_TOUCH
bool touch_visible(void);
void menu_safe_insets(float *l, float *r);
#endif

enum { HEARTS, MAP, SLOT_Y, SLOT_X, SLOT_LINK, GAUGE, OPERATE, NPANE };
static const struct { const char *name, *parent, *child; } kPane[NPANE] = {
    {"N_Life_00", "N_HUD_00", "A_alignment_00"},
    {"N_InOut_00", "RootPane", "P_MiniMapBase_00"},
    {"N_Item_00", "RootPane", "L_CopySetItem_00"},
    {"N_Item_00", "RootPane", "L_SetItem_00"},
    {"N_InOut_00", "RootPane", "L_SetItem_02"},
    {"N_InOut_00", "RootPane", "N_LvUpInOut_00"},  // (LinkGauge: the energy gauge, "Lv.", under the hearts)
    {"N_InOut_00", "RootPane", "L_Operate_00"},    // (Operate: the D-pad's icons, under the gauge)
};
static _Atomic uint64_t g_pane[NPANE];
// (the game's own translate, and the one written here: the game animates some of these panes - in / out, idle - so a
// value not ours is the game's new one, and ours is its value plus the move)
static float g_ax[NPANE], g_ay[NPANE], g_sx[NPANE], g_sy[NPANE];
static uint64_t g_was[NPANE];  // (the pane those are for)
static uint64_t g_since[NPANE];  // (the frame it was found at)
static bool g_up[NPANE];  // (it has an alpha)
static bool g_hidden[NPANE], g_ready[NPANE];  // (g_ready: what it says about the buttons counts, pane_ready)
static atomic_bool g_scanning, g_scan_stop;
static uint64_t g_found[NPANE];     // (the scan's: read once g_scanning is false again)
static bool g_want[NPANE];          // (what the scan is to look for)
static uint64_t g_scan_lo, g_scan_hi;  // (where)
enum { NSEEN = 8 };
static uint64_t g_seen[NPANE][NSEEN];  // where each pane has been, the last first
static uint64_t g_ui_lo, g_ui_hi;      // the game's layouts: the panes seen, before that the RootPanes (0: not known)
static uint64_t g_root_lo, g_root_hi;  // (the scan's RootPanes)
static pthread_t g_scan_thread;
static bool g_scan_started;  // (g_scan_thread is to be joined)
static volatile float g_slot_x[2], g_slot_y[2];  // (where the Y and X buttons' icons are drawn: layout units)
static volatile int g_slot_state[2];  // (HUD_SLOT_..: hud_eow_slot_at)
static volatile float g_link_xy[3][2];  // (Swordfighter Form's buttons shown: where their icons are drawn)
static volatile int g_link_n;
static uint64_t g_next_scan, g_next_full;
static uint64_t g_soon, g_now_until;  // (scans close together until these frames: after a load; at a fade-in)
static bool g_wide_done;  // (this HUD's one wide scan)
static bool g_panes_moved;  // (moved last frame: once more with no move, so the panes go back to the game's places)

typedef struct { uint64_t a[256], s[256]; int n; } Regions;
static Regions g_rg, g_scan_rg;  // the game thread's (this frame's), the scan's own
static bool mapped_in(const Regions *g, uint64_t p, uint64_t n) {
    for (int k = 0; k < g->n; k++)
        if (p >= g->a[k] && p + n > p && p + n <= g->a[k] + g->s[k]) return true;
    return false;
}
static bool mapped(uint64_t p, uint64_t n) { return mapped_in(&g_rg, p, n); }
static bool name_in(const Regions *g, uint64_t p, const char *n) {
    return mapped_in(g, p, 0xC8) && !strncmp((const char *)(uintptr_t)(p + 0xB0), n, 24);
}
static bool name_is(uint64_t p, const char *n) { return name_in(&g_rg, p, n); }
static uint64_t child_in(const Regions *g, uint64_t p, const char *n) {
    uint64_t root = p + 0x20, node = LD64(root + 8);
    for (int i = 0; i < 64 && node != root; i++, node = LD64(node + 8)) {
        if (!mapped_in(g, node, 16)) return 0;
        uint64_t k = node - 8;
        if (name_in(g, k, n)) return k;
    }
    return 0;
}
static uint64_t child(uint64_t p, const char *n) { return child_in(&g_rg, p, n); }
static bool is_pane(const Regions *g, uint64_t p, int i) {
    if (!p || !name_in(g, p, kPane[i].name)) return false;
    uint64_t up = LD64(p + 0x18);
    return mapped_in(g, up, 0xC8) && name_in(g, up, kPane[i].parent) && child_in(g, p, kPane[i].child);
}

// One pass over the game's data from g_scan_lo to g_scan_hi, a word at a time: a pane's name is 8-aligned (+0xB0 in an
// 8-aligned object), so each word is compared with the names' first 8 bytes.
static void *scan(void *arg) {
    (void)arg;
    const Regions *g = &g_scan_rg;
    uint64_t t0 = plat_now_ns(), lo = g_scan_lo, hi = g_scan_hi, key[NPANE], root;
    bool full = hi == ~0ull;
    for (int i = 0; i < NPANE; i++) memcpy(&key[i], kPane[i].name, 8);
    memcpy(&root, "RootPane", 8);
    int found = 0;
    for (int r = 0; r < g->n; r++) {
        uint64_t a = g->a[r] > lo ? g->a[r] : lo, e = g->a[r] + g->s[r] < hi ? g->a[r] + g->s[r] : hi;
        a = (a + 7) & ~7ull;
        for (uint64_t run; a < e && (a = plat_backed_run(a, e, &run)) < e; a = run)  // (backed runs only: #244)
        for (const uint64_t *w = (const uint64_t *)(uintptr_t)a, *end = (const uint64_t *)(uintptr_t)run; w < end; w++) {
            if (!((uintptr_t)w & 0xFFFF) && g_scan_stop) goto out;
            uint64_t v = *w;
            if (v != key[HEARTS] && v != key[MAP] && v != key[SLOT_Y] && v != root) continue;  // (the other names share these)
            uint64_t p = (uint64_t)(uintptr_t)w - 0xB0;
            if (p < g->a[r]) continue;
            if (v == root) {  // (a layout's: no parent, and children)
                if (!full || !name_in(g, p, "RootPane") || LD64(p + 0x18) || !mapped_in(g, LD64(p + 0x28), 16)) continue;
                if (!g_root_lo || p < g_root_lo) g_root_lo = p;
                if (p > g_root_hi) g_root_hi = p;
                continue;
            }
            for (int i = 0; i < NPANE; i++)
                if (g_want[i] && !g_found[i] && v == key[i] && is_pane(g, p, i)) g_found[i] = p, found++;
        }
    }
out:
    if (found || full) LOG("[hud] EoW: %d more panes found in %.0f ms%s\n", found, (plat_now_ns() - t0) / 1e6, full ? " (everywhere)" : "");
    g_scanning = false;
    return NULL;
}

// The last scan ended: its panes (looked at again: it's been a moment), and where the game's layouts are
static void take_found(void) {
    pthread_join(g_scan_thread, NULL);
    g_scan_started = false;
    for (int i = 0; i < NPANE; i++) {
        uint64_t p = g_found[i];
        if (!p || g_pane[i] || !is_pane(&g_rg, p, i)) continue;
        g_pane[i] = p;
        int k = 0;
        while (k < NSEEN - 1 && g_seen[i][k] && g_seen[i][k] != p) k++;
        for (; k > 0; k--) g_seen[i][k] = g_seen[i][k - 1];
        g_seen[i][0] = p;
    }
    uint64_t lo = 0, hi = 0;
    for (int i = 0; i < NPANE; i++)
        for (int k = 0; k < NSEEN && g_seen[i][k]; k++) {
            if (!lo || g_seen[i][k] < lo) lo = g_seen[i][k];
            if (g_seen[i][k] > hi) hi = g_seen[i][k];
        }
    if (!lo) lo = g_root_lo, hi = g_root_hi;
    if (lo && hi - lo < 64ull << 20) g_ui_lo = lo, g_ui_hi = hi;
    else g_ui_lo = g_ui_hi = 0;  // (not one place: everywhere, as before anything is known)
}

// A reboot, once the game's threads have stopped and before the renderer lets the guest heap go (runtime/main.c teardown):
// with the heap placed as GPU memory (VK_EXT_map_memory_placed) it's unmapped there, and a scan takes long enough to
// still be reading it. Found panes are dropped too: the next boot's are elsewhere.
void hud_eow_stop(void) {
    g_scan_stop = true;
    if (g_scan_started) pthread_join(g_scan_thread, NULL);
    g_scan_started = false;
    g_scan_stop = false;
    for (int i = 0; i < NPANE; i++) g_pane[i] = 0, g_was[i] = 0, g_since[i] = 0, g_up[i] = g_hidden[i] = g_ready[i] = false;
    memset(g_seen, 0, sizeof g_seen);
    g_ui_lo = g_ui_hi = g_root_lo = g_root_hi = 0;
    g_next_scan = g_next_full = g_soon = g_now_until = 0;  // (ahead: the next boot's HUD would stay unmoved that long)
    g_wide_done = false;
    g_slot_state[0] = g_slot_state[1] = HUD_SLOT_UNKNOWN, g_link_n = 0;
    g_panes_moved = false;
    hud_corners_set_other(false, 0, 0, 0);
}

static void set_xy(int i, uint64_t p, float x, float y) {
    float *t = (float *)(uintptr_t)(p + 0x30);
    g_sx[i] = x, g_sy[i] = y;
    if (t[0] == x && t[1] == y) return;
    t[0] = x, t[1] = y;
    *(uint8_t *)(uintptr_t)(p + 0x58) |= 0x10;
}

// The HUD's Y (slot 0) or X (1) button now, and where its icon is drawn (layout units). Its pane fades out (alpha 0) in
// menus, cutscenes and Swordfighter Form; the button in it (L_CopySetItem_00 / L_SetItem_00) is made invisible only
// while nothing is on the slot (Zelda at the start of the game, Link before her: #367).
int hud_eow_slot_at(int slot, float *x, float *y) {
    if (slot < 0 || slot > 1 || !g_pane[slot ? SLOT_X : SLOT_Y]) return HUD_SLOT_UNKNOWN;
    *x = g_slot_x[slot], *y = g_slot_y[slot];
    return g_slot_state[slot];
}

// Swordfighter Form's buttons on the HUD now (SetSlotLink): where each one shown draws its icon (layout units), and
// how many there are; 0 out of the form. The game lays them out by what Link has (its L_SetItem_00..02 parts moved and
// shown or hidden: the sword alone goes where the authored layout has the third), so they're read as the game left
// them; which button each is, is the letter drawn on it (runtime/nvn/texpatch.c texpatch_eow_slot_icon).
int hud_eow_link_parts(float xy[3][2]) {
    int n = g_pane[SLOT_LINK] ? g_link_n : 0;
    for (int k = 0; k < n; k++) xy[k][0] = g_link_xy[k][0], xy[k][1] = g_link_xy[k][1];
    return n;
}

// A new pane is found on its first frames, when the game hasn't set it up yet: every part shown, Swordfighter Form's too.
// Moving it is right at once, but what's on the buttons is only read once it has faded in, or after a second.
static void pane_ready(int i, uint64_t now) {
    if (!g_pane[i]) { g_since[i] = 0, g_up[i] = g_hidden[i] = g_ready[i] = false; return; }
    if (!g_since[i]) g_since[i] = now ? now : 1;
    int a = LD8(g_pane[i] + 0x5A);
    if (!a) g_hidden[i] = true;
    if ((a && g_hidden[i]) || now - g_since[i] >= 60) g_ready[i] = true;
}

void hud_eow_tick(void) {
    // General > HUD = At edges (the default on phones and tablets), Aspect ratio = Unlocked and a window not 16:9: the
    // HUD goes to the window's edges, as LA's (hud_corners.c). Phones and tablets: the on-screen controls' layout (the
    // map and the buttons moved clear of them) applies with either setting.
    float f = widescreen_factor();
    bool edges = g_settings.aspect == ASPECT_UNLOCKED && (f > 1.01f || f < 0.99f) && !ENV("LARECOMP_NO_HUD_CORNERS") &&
                 (g_settings.hud_pos == HUD_EDGES || ENV("LARECOMP_HUD_EDGES"));
    bool touch = false, hide = false;
#if PLAT_TOUCH
    touch = touch_visible();
    hide = g_settings.touch_hide_xy_hud && touch;
#endif
    if (ENV("LARECOMP_TOUCH_HUD")) touch = true;  // (test: the touch layout on a computer)
    if (ENV("LARECOMP_HIDE_XY_HUD")) hide = atoi(ENV("LARECOMP_HIDE_XY_HUD")) != 0;  // (test: 1 hidden, 0 shown)
    bool on = edges || touch;
    if (!on && !g_panes_moved) {
        hud_corners_set_other(false, 0, 0, 0);
        return;
    }
    g_rg.n = kernel_data_regions(g_rg.a, g_rg.s, 256);
    if (g_scan_started && !g_scanning) take_found();
    uint64_t now = renderer_present_count();
    bool missing = false, fades_in = false;
    for (int i = 0; i < NPANE; i++) {
        if (g_pane[i] && !is_pane(&g_rg, g_pane[i], i))  // (gone: a load; the slow scan of everything only if it's not back soon)
            g_pane[i] = 0, g_soon = now + 1800, g_next_scan = now, g_next_full = now + 600, g_wide_done = false, pane_ready(i, now);
        for (int k = 0; k < NSEEN && !g_pane[i] && g_seen[i][k]; k++)
            if (is_pane(&g_rg, g_seen[i][k], i)) g_pane[i] = g_seen[i][k];
        pane_ready(i, now);
        missing |= !g_pane[i];
        bool up = g_pane[i] && LD8(g_pane[i] + 0x5A);
        fades_in |= up && !g_up[i] && i != MAP;  // (each for itself: in a save that has no gauge yet, its pane has an alpha all along)
        g_up[i] = up;
    }
    if (fades_in) g_now_until = now + 60, g_next_scan = now;  // (the HUD fades in: the map is made now)
    // How often: with no HUD 4 times a second after a load (once a second after 30 seconds of it, as on the title); with
    // one, what's still missing at each fade-in, then every 2 seconds (the map, X and the form's buttons may not be there)
    bool hud = g_pane[HEARTS] && g_pane[SLOT_Y];
    if (on && missing && !g_scan_started && now >= g_next_scan) {
        bool full = !g_ui_lo || (!hud && now >= g_next_full);
        if (full) g_next_full = now + (g_ui_lo ? 600 : 120);
        g_next_scan = now + (now < g_now_until ? 3 : hud || !g_ui_lo ? 120 : now < g_soon ? 15 : 60);
        // (once for each HUD, a second after it faded in: far around, should what's still missing be away from the rest)
        bool wide = !full && hud && g_up[HEARTS] && now >= g_now_until && !g_wide_done;
        if (wide) g_wide_done = true;
        uint64_t around = (wide ? 256ull : 8ull) << 20;
        g_scan_lo = full ? 0 : g_ui_lo > around ? g_ui_lo - around : 0;
        g_scan_hi = full ? ~0ull : g_ui_hi + around;
        for (int i = 0; i < NPANE; i++) g_want[i] = !g_pane[i], g_found[i] = 0;
        g_scan_rg = g_rg;
        g_scanning = true;
        g_scan_started = pthread_create(&g_scan_thread, NULL, scan, NULL) == 0;
        if (!g_scan_started) g_scanning = false;
    }
    // where things go, in layout units: the screen's spare height above the 16:9 band (a tablet, a tall window), its
    // spare width each side of it (a phone or a wide window; less the camera cutout)
    float up = 0, l = 0, r = 0;
    if (edges && f < 1) up = 540 * (1 / f - 1);
    else if (edges) {
        float il = 0, ir = 0;
#if PLAT_TOUCH
        menu_safe_insets(&il, &ir);
#endif
        float span = 1920 * f;
        l = 960 * (f - 1) - il * span, r = 960 * (f - 1) - ir * span;
        if (l < 0) l = 0;
        if (r < 0) r = 0;
    }
    // the map and the buttons go up / left only while the on-screen controls are up (they'd sit under them): with a
    // controller in use they're where the game puts them, at the right edge with At edges
    // the map: from the lower right to the upper right, its middle level with the buttons' (Y 442, X 458); the buttons
    // stay at the game's height and move left past the map's left edge (the X button's right edge, 866 + 88, to
    // 786 - 150 - 20). Only the left column (hearts, gauge, D-pad icons) goes up into a tablet's spare height: the Y
    // button's icon lifted there showed above its disc on the iPad (not on a Mac, at the same window shape; the icon's
    // draw had the disc's position).
    const float map_dy = 450 + 386, slot_dx = (786 - 150 - 20) - (866 + 88);
    for (int i = 0; i < NPANE; i++) {
        uint64_t p = g_pane[i];
        if (!p) continue;
        float cx = *(const float *)(uintptr_t)(p + 0x30), cy = *(const float *)(uintptr_t)(p + 0x34);
        if (g_was[i] != p) g_was[i] = p, g_ax[i] = cx, g_ay[i] = cy;
        else {
            if (cx != g_sx[i]) g_ax[i] = cx;
            if (cy != g_sy[i]) g_ay[i] = cy;
        }
        bool left = i == HEARTS || i == GAUGE || i == OPERATE;  // (the left column: goes with the hearts, as in LA)
        float x = g_ax[i], y = g_ay[i] + (left ? up : 0);
        if (left) x -= l;
        else if (!touch) x += r;  // (the game's own place; At edges: at the right edge)
        else if (i == MAP) x += r, y += map_dy;
        else x += r + slot_dx + (hide ? 4000 : 0);  // (hidden: drawn far off the screen, so its icon still shows on Y)
        set_xy(i, p, x, y);
        if (i == SLOT_Y || i == SLOT_X) {  // (their buttons: the pane's offset from authored plus the part's place)
            int s = i == SLOT_X;
            g_slot_x[s] = (s ? 866 : 724) + x - g_ax[i], g_slot_y[s] = (s ? 458 : 442) + y - g_ay[i];
            uint64_t part = child(p, kPane[i].child);
            g_slot_state[s] = !part || !g_ready[i] ? HUD_SLOT_UNKNOWN : !(LD8(part + 0x58) & 1) ? HUD_SLOT_EMPTY : LD8(p + 0x5A) ? HUD_SLOT_SHOWN : HUD_SLOT_HIDDEN;
        }
        if (i == SLOT_LINK) {  // (its parts: shown ones have an alpha; out of the form all three are 0)
            int n = 0;
            uint64_t root = p + 0x20, node = LD64(root + 8);
            for (int k = 0; k < 8 && node != root && mapped(node, 16); k++, node = LD64(node + 8)) {
                uint64_t c = node - 8;
                if (!name_is(c, "L_SetItem_00") && !name_is(c, "L_SetItem_01") && !name_is(c, "L_SetItem_02")) continue;
                if (n < 3 && g_ready[i] && LD8(c + 0x5A))
                    g_link_xy[n][0] = x + *(const float *)(uintptr_t)(c + 0x30), g_link_xy[n][1] = y + *(const float *)(uintptr_t)(c + 0x34), n++;
            }
            g_link_n = n;
        }
    }
    g_panes_moved = on;
    hud_corners_set_other(up > 0 || l > 0 || r > 0, l, r, up);
}
