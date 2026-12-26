// Language mods (mods.h): whether one can be used, and the one used at boot. Its text and font are checked as
// runtime/arabic_text.h says, the same checks 7akeem0's language packs ran (#313, LAS Recomp #1024): right-to-left text
// needs every letter form it's drawn with in the font, or the game would show boxes. (Ported from LAS Recomp #1138.)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "arabic_text.h"
#include "game_addresses.h"
#include "mods.h"
#include "paths.h"
#include "rt.h"
#include "rtl_layout.h"
#include "settings.h"

namespace {

// a message file's bytes: a plain file of at most 16 MB (the game's biggest is well under 1 MB), "" otherwise
std::string slurp(const std::string &p) {
    char *buf = NULL;
    size_t len = 0;
    if (!mods_read_small_file(p.c_str(), 16u << 20, &buf, &len)) return std::string();
    std::string out(buf, len);
    free(buf);
    return out;
}

// A message file's strings (MsgStdBn, its TXT2 section) as the checks read them: UTF-8 with the control tags
// (0x0E group type size payload, 0x0F group type) in single bytes. The game's own files are UTF-8; a UTF-16 one is
// turned into that. Little-endian only, as the game's are. false: not a message file.
bool msbt_strings(const std::string &d, std::vector<std::string> &out) {
    auto u16 = [&](size_t o) -> uint32_t { return o + 2 <= d.size() ? (uint8_t)d[o] | (uint8_t)d[o + 1] << 8 : 0; };
    auto u32 = [&](size_t o) -> uint32_t { return o + 4 <= d.size() ? u16(o) | u16(o + 2) << 16 : 0; };
    if (d.size() < 0x20 || d.compare(0, 8, "MsgStdBn") || (uint8_t)d[8] != 0xFF || (uint8_t)d[9] != 0xFE) return false;
    unsigned enc = (uint8_t)d[0xC], nsec = u16(0xE);
    if (enc > 1) return false;
    size_t off = 0x20, txt = 0, txt_size = 0;
    for (unsigned i = 0; i < nsec && off + 0x10 <= d.size(); i++) {
        size_t size = u32(off + 4);
        if (size > d.size() - off - 0x10) return false;
        if (!d.compare(off, 4, "TXT2")) txt = off + 0x10, txt_size = size;
        off = (off + 0x10 + size + 15) & ~(size_t)15;
    }
    if (!txt || txt_size < 4) return false;
    uint32_t cnt = u32(txt);
    if (cnt > (txt_size - 4) / 4) return false;
    for (uint32_t i = 0; i < cnt; i++) {
        size_t a = u32(txt + 4 + 4 * i), b = i + 1 < cnt ? u32(txt + 8 + 4 * i) : txt_size;
        if (a > b || b > txt_size) return false;
        std::string raw = d.substr(txt + a, b - a);
        if (enc == 0) { out.push_back(std::move(raw)); continue; }
        std::string s;  // (UTF-16: the same text in UTF-8, tags as single bytes)
        auto w = [&](size_t k) -> uint32_t {
            return k + 2 <= raw.size() ? (uint8_t)raw[k] | (uint8_t)raw[k + 1] << 8 : 0;
        };
        auto put = [&](uint32_t c) {
            if (c < 0x80) s += (char)c;
            else if (c < 0x800) s += (char)(0xC0 | c >> 6), s += (char)(0x80 | (c & 0x3F));
            else if (c < 0x10000)
                s += (char)(0xE0 | c >> 12), s += (char)(0x80 | (c >> 6 & 0x3F)), s += (char)(0x80 | (c & 0x3F));
            else
                s += (char)(0xF0 | c >> 18), s += (char)(0x80 | (c >> 12 & 0x3F)), s += (char)(0x80 | (c >> 6 & 0x3F)),
                    s += (char)(0x80 | (c & 0x3F));
        };
        for (size_t k = 0; k + 2 <= raw.size();) {
            uint32_t c = w(k);
            if (c == 0x0E) {  // group, type, payload size (bytes), payload
                uint32_t n = w(k + 6);
                if (k + 8 + n > raw.size()) break;
                s += (char)0x0E, s.append(raw, k + 2, 6), s.append(raw, k + 8, n);
                k += 8 + n;
            } else if (c == 0x0F) {
                if (k + 6 > raw.size()) break;
                s += (char)0x0F, s.append(raw, k + 2, 4);
                k += 6;
            } else if (c >= 0xD800 && c < 0xDC00 && w(k + 2) >= 0xDC00 && w(k + 2) < 0xE000) {
                put(0x10000 + ((c - 0xD800) << 10) + (w(k + 2) - 0xDC00));
                k += 4;
            } else {
                put(c);
                k += 2;
            }
        }
        out.push_back(std::move(s));
    }
    return true;
}

// its message files' strings, in its language folder and the folders under it (message/ui, message/scenario...: most of
// this game's text) (UTF-8, control tags included). The files through mods.c's walk:
// mingw's readdir ends the process on a long UTF-8 name.
std::vector<std::string> messages(const Mod *m) {
    struct Ctx { std::string prefix; std::vector<std::string> names; } ctx{std::string(m->lang_dir) + "/message/", {}};
    mods_each_file(m, [](const char *rel, void *p) {
        Ctx *c = (Ctx *)p;
        size_t n = strlen(rel);
        if (!strncmp(rel, c->prefix.c_str(), c->prefix.size()) && n > 5 && !strcmp(rel + n - 5, ".msbt"))
            c->names.push_back(rel);
    }, &ctx);
    std::vector<std::string> out;
    for (const std::string &n : ctx.names) {
        std::vector<std::string> strs;  // (a damaged file gives none, not some)
        if (msbt_strings(slurp(std::string(m->romfs) + "/" + n), strs))
            for (std::string &s : strs) out.push_back(std::move(s));
        else
            LOG("[mods] %s: %s isn't a message file the game reads, passed over\n", m->name, n.c_str());
    }
    return out;
}

// Its text's characters as the game reads them (UTF-8), the control tags' payloads left out - their bytes aren't text
// (the game's own French text read as Arabic and Hebrew through them: Fable check of #1138). A byte that doesn't
// start a well-formed sequence is passed over.
template <class F> void each_char(const std::string &s, F fn) {
    auto at = [&](size_t i) -> unsigned { return i < s.size() ? (unsigned char)s[i] : 0; };
    for (size_t i = 0; i < s.size();) {
        unsigned b = at(i);
        if (b == 0x0E) { i += 7 + (at(i + 5) | at(i + 6) << 8); continue; }  // (a tag: group, type, size, payload)
        if (b == 0x0F) { i += 5; continue; }                                    // (a tag's end)
        int n = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 0;
        bool ok = n > 0 && i + n <= s.size();
        for (int k = 1; ok && k < n; k++) ok = (at(i + k) & 0xC0) == 0x80;
        if (!ok) { i++; continue; }
        unsigned c = n == 1 ? b : b & (0x7F >> n);
        for (int k = 1; k < n; k++) c = c << 6 | (at(i + k) & 0x3F);
        fn(c);
        i += n;
    }
}
// Arabic letters (base forms or the joined ones console packs hold), Hebrew letters: right-to-left
bool has_script(const std::vector<std::string> &msgs, unsigned lo, unsigned hi, unsigned lo2 = 1, unsigned hi2 = 0) {
    bool found = false;
    for (const std::string &s : msgs) {
        each_char(s, [&](unsigned c) { found |= (c >= lo && c <= hi) || (c >= lo2 && c <= hi2); });
        if (found) return true;
    }
    return false;
}

// A font file for the game's text: read safely (a regular file, not a link, FIFO or device, at most 32 MB - the
// game's font memory is far smaller), and one its font engine can draw: TrueType outlines ('glyf'), not CFF ('OTTO',
// most .otf files: the engine crashes on them). A collection (.ttc) is judged by its first face, the one the game gets.
// "" when it can be used; else why not (English).
std::string font_problem(const std::string &path, std::string *data) {
    char *buf = NULL;
    size_t len = 0;
    if (!mods_read_small_file(path.c_str(), 32u << 20, &buf, &len)) return len ? "isn't a plain file under 32 MB" : "can't be read";
    data->assign(buf, len);
    free(buf);
    auto be32 = [&](size_t o) -> uint32_t {
        return o + 4 <= data->size() ? (uint32_t)(uint8_t)(*data)[o] << 24 | (uint32_t)(uint8_t)(*data)[o + 1] << 16 |
                                           (uint32_t)(uint8_t)(*data)[o + 2] << 8 | (uint8_t)(*data)[o + 3]
                                     : 0;
    };
    size_t face = 0;
    if (be32(0) == 0x74746366) face = be32(12);  // 'ttcf': the first face's offset
    uint32_t tag = be32(face);
    if (tag == 0x4F54544F) return "has CFF outlines (most .otf fonts), which the game can't draw";
    if (tag != 0x00010000 && tag != 0x74727565) return "isn't a TrueType font";
    uint32_t n = be32(face + 4) >> 16;
    for (uint32_t k = 0; k < n && face + 12 + 16 * (uint64_t)(k + 1) <= data->size(); k++)
        if (be32(face + 12 + 16 * k) == 0x676C7966) return "";  // 'glyf'
    return "has no TrueType outlines (glyf), which the game needs";
}

// the fonts tried for right-to-left text the mod brings no font for, in order: Arial (macOS, Windows: it has the
// presentation forms), then the bundled DejaVu Sans (every system)
std::vector<std::string> fallback_fonts() {
    std::vector<std::string> out = {"/System/Library/Fonts/Supplemental/Arial.ttf", "C:/Windows/Fonts/arial.ttf"};
    char p[1100];
    if (rt_resource("DejaVuSans.ttf", "third_party/fonts/DejaVu/DejaVuSans.ttf", p, sizeof p)) out.push_back(p);
    return out;
}

bool check(const Mod *m, ModsLangCheck *c) {
    memset(c, 0, sizeof *c);
    std::vector<std::string> msgs = messages(m);
    if (msgs.empty()) {
        snprintf(c->why, sizeof c->why, "its message files couldn't be read");
        return false;
    }
    if (has_script(msgs, 0x0590, 0x05FF, 0xFB1D, 0xFB4F)) {
        snprintf(c->why, sizeof c->why, "right-to-left text other than Arabic isn't supported yet");
        return false;
    }
    c->rtl = has_script(msgs, 0x0600, 0x06FF, 0xFB50, 0xFEFC);
    if (c->rtl) {
        rtl::WordOrder order = rtl::word_order(msgs);
        // (Arabic letters but no Arabic word - a stray sign in a Latin translation: left to right, the game's fonts)
        if (!order.reading && !order.reversed) {
            LOG("[mods] %s: a few Arabic characters but no Arabic words: left to right\n", m->name);
            c->rtl = false;
            if (!m->font[0]) return true;
        }
        c->as_stored = order.as_stored();
        if (c->rtl)
            LOG("[mods] %s: right-to-left, %d words in reading order, %d stored reversed: %s\n", m->name, order.reading,
                order.reversed, c->as_stored ? "drawn as stored" : "laid out right to left");
    }
    // its own font (left to right too: every font the game gets needs a space and U+25A1 - issue #45 - and TrueType
    // outlines), or for right-to-left text without one the fallbacks; left-to-right text without one keeps the game's
    std::vector<std::string> fonts;
    if (m->font[0]) fonts.push_back(m->font);  // (its own font, or nothing: it's the one the author checked)
    else if (c->rtl) fonts = fallback_fonts();
    else return true;
    size_t fewest = (size_t)-1;
    for (const std::string &f : fonts) {
        std::string data;
        std::string bad = font_problem(f, &data);
        if (!bad.empty()) {
            if (data.empty() && !m->font[0]) continue;  // (a fallback this system doesn't have)
            LOG("[mods] %s: the font %s %s\n", m->name, f.c_str(), bad.c_str());
            if (!c->why[0]) snprintf(c->why, sizeof c->why, "its font can't be used: it %s", bad.c_str());
            continue;
        }
        std::vector<uint32_t> miss = rtl::missing_characters(msgs, c->as_stored, data);
        if (miss.empty()) {
            snprintf(c->font, sizeof c->font, "%s", f.c_str());
            c->why[0] = 0;
            return true;
        }
        if (miss.size() < fewest) {
            fewest = miss.size();
            std::string list;
            for (size_t k = 0; k < miss.size() && k < 12; k++) {
                char u[12];
                snprintf(u, sizeof u, "%sU+%04X", k ? " " : "", miss[k]);
                list += u;
            }
            LOG("[mods] %s: %s lacks %zu characters the text needs: %s%s\n", m->name, f.c_str(), miss.size(),
                list.c_str(), miss.size() > 12 ? " ..." : "");
            snprintf(c->why, sizeof c->why, "its font lacks %zu characters the text needs", miss.size());
        }
    }
    if (!c->why[0]) snprintf(c->why, sizeof c->why, "no font for its text");
    return false;
}

}  // namespace

extern "C" void mods_language_init(void) { mods_language_checker = check; }

extern "C" void mods_language_boot(const char *exefs) {
    mods_language_init();
    g_game_language[0] = g_game_font[0] = 0;
    g_rtl_layout = false;
    if (getenv("LARECOMP_NO_MODS") && *getenv("LARECOMP_NO_MODS")) return;
    char label[32];
    mods_set_game(exefs ? game_release_label(exefs, label, sizeof label) : NULL);
    mods_scan();
    for (int i = 0; i < mods_count(); i++) {
        const Mod *m = mods_at(i);
        if (!m->on || !m->lang[0] || !mods_usable(m)) continue;  // (a mod.json that couldn't be read: never mounted)
        if (m->lang_why[0]) continue;  // (mods_mount logs it, once)
        ModsLangCheck c;
        if (!mods_language_result(m, &c)) continue;  // (the scan's check, not run again; failed ones are logged above)
        snprintf(g_game_language, sizeof g_game_language, "%s", m->lang);
        snprintf(g_game_font, sizeof g_game_font, "%s", c.font);
        g_rtl_layout = c.rtl && !c.as_stored;
        LOG("[mods] language: %s (%s's text, %s)%s%s%s\n", m->name, m->lang, m->lang_dir,
            c.rtl ? (c.as_stored ? ", right-to-left as stored" : ", right-to-left") : "", c.font[0] ? ", font " : "",
            c.font);
        return;
    }
}
