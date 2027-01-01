// Host-only. The call stand-in records font requests and emits unit-width synthetic glyphs.
#include <cassert>
#include <cstring>
#include <thread>
#include <vector>
#include "../runtime/arabic.cpp"

static OtherAddrs sites;
const OtherAddrs *g_other_ga = &sites;
static std::vector<u32> requests;
static u32 new_glyph;  // the one the font cache doesn't have yet
static int passes;
static int16_t italic;

// PrintImpl's and CalcRect's readers and the end of the text in their stack frames.
enum { PRINT_READER = 0x90, PRINT_END = 0xb8, RECT_READER = 0xd0, RECT_END = 0xf8 };

static u32 read(Cpu *c, const u16 *p, uintptr_t reader = PRINT_READER) {
    reader += c->sp;
    c->x[0] = reader;
    c->x[8] = *p;
    c->x[9] = (uintptr_t)(p + 1);
    assert(rt_arabic(c, OTHER(ARABIC_READ_SITE)) == 0);
    assert(c->x[9] == (uintptr_t)(p + 1) && c->x[0] == reader);
    return c->x[8];
}

// How many characters the game's tag processor takes after a control code
static int tag_payload(const u16 *p) {
    switch (*p) {
    case 1: case 2: return 1;  // colour, font: a number
    case 3: return 3;          // size: digits
    case 4: return 2 + p[2];   // ruby: two lengths, the ruby
    case 15: return 4;         // space: digits
    }
    return 0;
}

extern "C" void guest_call(Cpu *c, uint64_t target) {
    if (target == OTHER(ARABIC_REGISTER_CHAR) || target == OTHER(ARABIC_REGISTER_BULK)) {
        assert(c->x[2] == 42 && c->x[5] == 15);
        requests.push_back(c->x[1]);
        c->x[0] = c->x[1] == new_glyph;
        c->x[2] = 0;
        return;
    }
    Writer *w = (Writer *)c->x[0];
    if (target == OTHER(ARABIC_CHAR_PRINT)) {
        CharAttr &a = w->buf->attrs[w->buf->count++];
        a.x = w->cursor_x++;
        a.y = w->cursor_y;
        a.w = a.h = 1;
        a.u0 = 0;
        a.u1 = 1;
        a.italic = italic;
        return;
    }
    assert(target == OTHER(ARABIC_PRINT_IMPL));
    ++passes;
    const u16 *text = (const u16 *)c->x[1];
    assert(w->cursor_x == 0 && w->buf->count == 0);
    ST64(c->sp + PRINT_END, text + c->x[2]);
    for (int i = 0; i < (int)c->x[2]; ++i) {
        u32 code = read(c, text + i);
        if (int skip = tag_payload(text + i)) {
            assert(code == text[i]);
            i += skip;
            continue;
        }
        if (code == '\n') {
            w->cursor_x = 0;
            w->cursor_y += 2;
            continue;
        }
        c->x[0] = (uintptr_t)w;
        ST64(c->sp + PRINT_READER, text + i + 1);
        assert(rt_arabic(c, OTHER(ARABIC_GLYPH_SITE)) == 1);
    }
    c->x[1] = 0;
    c->v[0] = passes;
}

// A zero result leaves the original instruction in charge. Check its inputs and the existing layout
// byte for byte, including a button icon in its own font, a space, a word stored shaped and
// reversed and an Arabic character in a player name.
static void check_passthrough() {
    assert(!g_rtl_layout);
    const u16 original[] = {0xfe96, 0xfef4, 0xfe91, 'P', 'l', 'a', 'y', ' ', 2, 3, 0xe001, 2, 1, 15, '0', '0', '4', '0',
                            0x00e9, 0x65e5, 0x672c, '1', '2', 0x628, 0};
    u16 text[sizeof original / sizeof *original];
    memcpy(text, original, sizeof text);
    CharAttr glyphs[32] = {};
    glyphs[0].x = 12;
    glyphs[0].color0 = 0xff00ff00;
    DispBuf buf = {};
    buf.attrs = glyphs;
    buf.count = 1;
    Writer writer = {};
    writer.buf = &buf;
    writer.cursor_x = 23;
    TextBox box = {};
    box.text = text;
    box.disp = &buf;
    box.text_len = sizeof text / sizeof *text - 1;
    box.flags2 = 1;
    strcpy(box.name, "T_Message_USEU_00");
    unsigned char layout[sizeof glyphs];
    memcpy(layout, glyphs, sizeof glyphs);
    Cpu c = {};
    c.x[0] = (uintptr_t)&writer;
    c.x[1] = (uintptr_t)text;
    c.x[2] = box.text_len;
    c.x[19] = (uintptr_t)&box;
    auto untouched = [&](uint64_t site) {
        Cpu before;
        memcpy(&before, &c, sizeof c);
        assert(rt_arabic(&c, site) == 0);
        assert(!memcmp(&c, &before, sizeof c));
    };
    for (auto site : {OTHER(ARABIC_BEGIN_SITE), OTHER(ARABIC_PRINT_SITE), OTHER(ARABIC_PRINT_LINES_SITE),
                      OTHER(ARABIC_END_SITE)})
        untouched(site);
    for (unsigned i = 0; i < box.text_len; ++i) {
        c.x[1] = c.x[8] = text[i];
        c.x[9] = (uintptr_t)(text + i + 1);
        for (auto site : {OTHER(ARABIC_READ_SITE), OTHER(ARABIC_GLYPH_SITE), OTHER(ARABIC_REGISTER_SITE),
                          OTHER(ARABIC_REGISTER_UTF8_SITE), OTHER(ARABIC_BULK_SITE)})
            untouched(site);
    }
    assert(!memcmp(text, original, sizeof text) && !memcmp(glyphs, layout, sizeof glyphs));
    assert(buf.count == 1 && writer.cursor_x == 23 && !passes && requests.empty());
}

// The text ends where the game says, whatever lies there or a tag claims. Each text has its own allocation, without a
// terminator, for the address sanitizer.
static void check_text_end(Cpu *c) {
    for (auto frame : {std::pair{PRINT_READER, PRINT_END}, std::pair{RECT_READER, RECT_END}}) {
        auto first = [&](const std::vector<u16> &text, size_t len) {
            std::vector<u16> heap(text);
            heap.shrink_to_fit();
            ST64(c->sp + frame.second, heap.data() + len);
            u32 shape = read(c, heap.data(), frame.first);
            for (size_t i = 1; i < heap.size(); i++) read(c, heap.data() + i, frame.first);
            return shape;
        };
        assert(first({0x628, 0x628}, 2) == 0xfe91);
        assert(first({0x628, 0x628}, 1) == 0xfe8f);
        assert(first({0x628}, 1) == 0xfe8f);
        assert(first({0x628}, 0) == 0xfe8f);
        assert(first({0x644}, 1) == 0xfedd);
        assert(first({0x628, 0x64e}, 2) == 0xfe8f);
        // Control codes cut off at every length, with a letter where a number should be, and a length past the end
        for (std::vector<u16> tag : {std::vector<u16>{1, 0x628}, {2, 0x628}, {3, '1', '0', 0x628},
                                     {4, 1, 2, 0x628, 0x628}, {4, 1, 0}, {15, '0', '0', '5', 0x628}}) {
            tag.insert(tag.begin(), 0x628);
            for (size_t n = 2; n <= tag.size(); n++) assert(first({tag.begin(), tag.begin() + n}, n) == 0xfe8f);
            tag.push_back(0x628);
            assert(first(tag, tag.size()) == 0xfe91);
            assert(first(tag, tag.size() - 1) == 0xfe8f);
        }
        assert(first({0x628, 4, 1, 0xffff, 0x628}, 5) == 0xfe8f);
        assert(first({0x628, 14, 0x628}, 3) == 0xfe8f);  // (the game's writer has no such code)
    }
    const u16 pair[] = {0x628, 0x628};
    assert(read(c, pair, 16) == 0xfe8f);  // a reader without a known end: nothing after the letter counts
}

int main() {
    int id = 0;
#define OTHER_ADDR(name, value) sites.name = ++id;
#include "../runtime/game_addresses/eow_v1_0_2.h"
#undef OTHER_ADDR
    check_passthrough();
    g_rtl_layout = true;  // (the flag alone turns the hooks on: this test has no language pack)
    alignas(8) u8 stack[512] = {};
    Cpu c = {};
    c.sp = (uintptr_t)stack;
    check_text_end(&c);
    // Letters join across every control code
    for (std::vector<u16> tag : {std::vector<u16>{1, 10}, {2, 0x628}, {3, '1', '5', '0'}, {4, 1, 1, 0x628},
                                 {15, '-', '0', '4', '0'}, {1, 3, 2, 5, 3, '0', '9', '0'}}) {
        std::vector<u16> text = {0x628};
        text.insert(text.end(), tag.begin(), tag.end());
        size_t at = text.size();
        text.insert(text.end(), {0x644, 0x64e, 0x627, 0});
        ST64(c.sp + PRINT_END, text.data() + at + 3);
        ST64(c.sp + RECT_END, text.data() + at + 3);
        for (auto reader : {PRINT_READER, RECT_READER}) {
            assert(read(&c, text.data(), reader) == 0xfe91);
            for (size_t i = 1; i < at; i += 1 + tag_payload(&text[i])) assert(read(&c, &text[i], reader) == text[i]);
            assert(read(&c, &text[at], reader) == 0xfefc);
            assert(read(&c, &text[at + 1], reader) == 0x200b);
            assert(read(&c, &text[at + 2], reader) == 0x200b);
            assert(read(&c, &text[at + 3], reader) == 0);
        }
        assert(read(&c, &text[at + 2], RECT_READER) == 0xfe8d);
    }

    for (auto site : {OTHER(ARABIC_REGISTER_SITE), OTHER(ARABIC_REGISTER_UTF8_SITE), OTHER(ARABIC_BULK_SITE)}) {
        // The result says "new" for the letter or any of its forms (first, middle and last request here)
        for (u32 fresh : {0, 0x644, 0xfee0, 0xfefc}) {
            new_glyph = fresh;
            requests.clear();
            c.x[1] = 0x644;
            c.x[2] = 42;
            c.x[5] = 15;
            assert(rt_arabic(&c, site) == 1);
            assert(c.x[0] == (fresh != 0) && c.x[2] == 0);
            assert(requests.size() == 13 && requests[4] == 0xfee0 && requests.back() == 0xfefc);
        }
        requests.clear();
        for (u32 other : {(u32)'a', 0x64eu}) {  // (a vowel mark is read as U+200B, which needs no glyph)
            c.x[1] = other;
            assert(rt_arabic(&c, site) == 0 && c.x[1] == other && requests.empty());
        }
    }

    CharAttr attrs[64] = {};
    DispBuf buf = {};
    buf.attrs = attrs;
    TextBox box = {};
    box.disp = &buf;
    box.width = 5;
    box.height = 4;
    box.flags2 = 1;
    auto draw = [&](const u16 *text, int n, float limit) {
        Writer writer = {};
        writer.buf = &buf;
        writer.width_limit = limit;
        passes = 0;
        box.text = text;
        box.text_len = n;
        c.x[0] = (uintptr_t)&writer;
        c.x[1] = (uintptr_t)text;
        c.x[2] = n;
        c.x[19] = (uintptr_t)&box;
        assert(!rt_arabic(&c, OTHER(ARABIC_BEGIN_SITE)));
        buf.count = 0;  // (the call at this site)
        assert(rt_arabic(&c, OTHER(ARABIC_PRINT_SITE)) == 1);
        assert(c.v[0] == (unsigned)passes);
        c.x[0] = (uintptr_t)&writer;
        assert(!rt_arabic(&c, OTHER(ARABIC_END_SITE)));
    };
    const u16 mixed[] = {0x628, ' ', '1', '2', '\n', 'L', '+', 'R', 0};
    draw(mixed, 8, kNoLimit);
    assert(passes == 1 && buf.count == 7);
    assert(attrs[0].x > attrs[2].x && attrs[2].x < attrs[3].x);
    assert(attrs[4].x < attrs[5].x && attrs[5].x < attrs[6].x);
    const u16 wrap[] = {0x628, 0x628, ' ', 0x628, 0x628, '!', 0};
    draw(wrap, 6, 5);
    assert(passes == 2 && buf.count == 5);
    assert(attrs[0].x == 4 && attrs[1].x == 3 && attrs[2].y > attrs[1].y);
    assert(wrap[2] == ' ');
    // What belongs to a control code is neither a break nor a place for one, and doesn't count as text
    const u16 tags[] = {0x628, 0x628, ' ', 1, 10, 0x628, 1, ' ', 0x628, 15, '0', ' ', '.', '0', 0x628, 0};
    draw(tags, 15, 5);
    assert(passes == 2 && buf.count == 5);
    assert(attrs[1].y == attrs[0].y && attrs[2].y > attrs[1].y && attrs[3].y == attrs[2].y && attrs[4].y == attrs[2].y);
    assert(!looks_like_prose(tags, 15));
    const u16 words[] = {0x628, ' ', 1, 2, 0x628, ' ', 1, 1, 0x628, ' ', 2, 2, 0x628, ' ', 0x628, 0};
    assert(looks_like_prose(words, 15) && !looks_like_prose(words, 14));
    const u16 plain[] = {'a','b','c',0};
    draw(plain, 3, kNoLimit);
    assert(passes == 1 && attrs[0].x == 0 && attrs[2].x == 2);

    // An icon at the start leaves the line right to left: "A+B" at its right end, then the letters
    const u16 icons[] = {2, 5, 0xe0e0, '+', 0xe0e1, 2, 1, 0x628, 0x628, 0};
    draw(icons, 9, kNoLimit);
    assert(buf.count == 5 && attrs[0].x == 2 && attrs[1].x == 3 && attrs[2].x == 4);
    assert(attrs[3].x == 1 && attrs[4].x == 0);

    // A short line after prose stays at the right edge of its box, but not in a new box at the same address
    const u16 name[] = {0x628, 0x628, 0};
    draw(name, 2, kNoLimit);
    assert(attrs[0].x == 4 && attrs[1].x == 3);
    buf.count = 0;
    draw(name, 2, kNoLimit);
    assert(attrs[0].x == 1 && attrs[1].x == 0);
    draw(name, 2, kNoLimit);
    assert(attrs[0].x == 1 && attrs[1].x == 0);
    draw(wrap, 6, 5);
    draw(name, 2, kNoLimit);
    assert(attrs[0].x == 4 && attrs[1].x == 3);

    // Whichever thread prints it
    std::thread([&] { draw(name, 2, kNoLimit); }).join();
    assert(attrs[0].x == 4 && attrs[1].x == 3);
    std::thread([&] { buf.count = 0; draw(name, 2, kNoLimit); }).join();
    draw(name, 2, kNoLimit);
    assert(attrs[0].x == 1 && attrs[1].x == 0);
    draw(wrap, 6, 5);

    // The first line in a new dialogue box starts at the right, whatever it ends with. Labels, text the game centres and
    // left-to-right text stay.
    auto first = [&](const char *pane, std::vector<u16> text) {
        strcpy(box.name, pane);
        buf.count = 0;
        draw(text.data(), text.size(), kNoLimit);
        return attrs[0].x;
    };
    box.width = 10;
    for (std::vector<u16> end : {std::vector<u16>{'.', '.', '.'}, {0x2026}, {'.', '.', '.', 0xbb}, {'.', '.', '.', '"'},
                                 {'.', '.', '.', ')'}, {0x266a}, {0x60c}, {'-'}, {0x628}}) {
        std::vector<u16> line = {0x628, 0x628};
        line.insert(line.end(), end.begin(), end.end());
        float left = line.size() - 1;
        assert(first("T_Message_USEU_00", line) == 9 && attrs[1].x == 8);
        assert(first("T_Save_00", line) == left);
        box.flags2 = 0;
        assert(first("T_Message_00", line) == left);
        box.flags2 = 1;
    }
    assert(first("T_Message_USEU_00", {'.', '.', '.'}) == 9 && attrs[2].x == 7);  // silence has no direction of its own
    assert(first("T_Message_USEU_00", {'.', '.', '!'}) == 9 && attrs[2].x == 7);
    assert(first("T_Save_00", {'.', '.', '.'}) == 0);
    // Nor have digits: "1، 2, 12:30!" is read from the right, each number and time as it is
    std::vector<u16> count = {'1', 0x60c, ' ', '2', ',', ' ', '1', '2', ':', '3', '0', '!'};
    assert(first("T_Message_USEU_00", count) == 9 && attrs[1].x == 8 && attrs[3].x == 6 && attrs[4].x == 5);
    assert(attrs[6].x == -1 && attrs[7].x == 0 && attrs[8].x == 1 && attrs[10].x == 3 && attrs[11].x == -2);
    assert(first("T_Save_00", count) == 0 && attrs[11].x == 11);
    // Icons move, but keep their order
    assert(first("T_Message_USEU_00", {0xe0e0, 0xe0e1, '.'}) == 7 && attrs[1].x == 8 && attrs[2].x == 9);
    // A drawing of digits and icons that the game centres stays
    box.flags2 = 0;
    assert(first("T_Message_00", {'3', 0xe0e0, ' ', '4', 0xe0e1, '\n', '2', 0xe0e2}) == 0 && attrs[4].x == 4 && attrs[6].x == 1);
    box.flags2 = 1;
    for (std::vector<u16> line : {std::vector<u16>{'a', 'b', '.', '.', '.'}, {'.', '.', 'a'}, {'1', '2', ' ', 'a'}, {0xe0e0, 'a'}})
        assert(first("T_Message_USEU_00", line) == 0 && attrs[line.size() - 1].x == line.size() - 1);
    // The game renames the box when it replaces the Japanese one
    assert(first("T_Message_00", {0x628, 0x628, '.', '.', '.'}) == 9);
    // and a line that is too long is wrapped there, as later ones are
    box.width = 4;
    first("T_Save_00", {0x628, 0x628, ' ', 0x628, '.', '.', '.'});
    assert(passes == 1);
    assert(first("T_Message_USEU_00", {0x628, 0x628, ' ', 0x628, '.', '.', '.'}) == 3 && passes == 2);

    // The entries of a list start at the same side as each other, whatever they say: "No" and "No way!"
    struct Tree {
        TextBox pane[8] = {};
        int n = 0;
        TextBox* add(const TextBox* parent, const char* name, float x = 0) {
            TextBox* p = &pane[n++];
            strcpy(p->name, name);
            p->x = x;
            p->kids = {&p->kids, &p->kids};
            if (parent) put(p, parent);
            return p;
        }
        static void put(TextBox* p, const TextBox* parent) {
            ListNode* root = const_cast<ListNode*>(&parent->kids);
            p->parent = parent;
            p->link = {root->prev, root};
            root->prev->next = &p->link;
            root->prev = &p->link;
        }
    };
    std::vector<u16> no = {0x628, 0x628}, no_way = {0x628, 0x628, '!'}, trails_off = {0x628, 0x628, '.', '.', '.'}, silent = {'.', '.', '.'}, latin = {'a', 'b', '!'};
    // The text's right edge: each glyph is 1 wide
    auto right = [&](const char* pane, const std::vector<u16>& text) {
        float r = first(pane, text);
        for (size_t i = 1; i < text.size(); i++) if (attrs[i].x > r) r = attrs[i].x;
        return r + 1;
    };
    for (const char* pane : {"T_TextLeft_00", "T_TextCenter_00"}) {
        // An answer: as far from the right edge of its button as it was from the left. The first button's pane is in its
        // middle, the second reaches past it (Lueberry's is stretched)
        for (int stretched : {0, 1}) {
            Tree t;
            auto *top = t.add(nullptr, "N_InOut_00"), *error = t.add(top, "N_Error_00"), *button = t.add(error, "W_Base_Inactive_00"), *group = t.add(error, "N_Disable_00");
            t.add(group, "L_Icon_00");
            Tree::put(&box, group);
            box.origin = 1;
            box.width = 10;
            box.x = stretched ? -4 : -5;
            float edge = stretched ? 8 : 10;
            for (auto& text : {no, no_way, trails_off, silent}) assert(right(pane, text) == edge);
            assert(first(pane, latin) == 0 && attrs[2].x == 2);
            button->x = 1;
            assert(right(pane, no) == edge + 2);
            button->x = 0;
            box.origin = 0, box.x += 5;  // the same place, given by the pane's middle or right edge
            assert(right(pane, no) == edge);
            box.origin = 2, box.x += 5;
            assert(right(pane, no) == edge);
            box.origin = 1, box.x -= 10;
            // It ends at the middle of an icon in the button's corner
            auto* icon = t.add(top, "L_ButtonInst_00", 3);
            for (auto& text : {no, no_way, trails_off, silent}) assert(right(pane, text) == 3 - box.x);
            icon->x = 9;
            assert(right(pane, no) == edge);
            // One as long as the button stays, and so does one the game centres
            std::vector<u16> full(11, 0x628);
            full.back() = '!';
            assert(right(pane, full) == 11);
            box.flags2 = 0;
            assert(right(pane, no) == 2);
            box.flags2 = 1;
            // The price is at the right of an upgrade's button
            t.add(group, "L_Cost_00", 5);
            for (auto& text : {no, no_way, trails_off, silent}) assert(right(pane, text) == text.size());
        }
    }
    // Quests and battle challenges start at the right of their pane. Other lists have the same pane, and labels in it
    // stay.
    for (const char* mark : {"N_Select_00", "P_Base_Inactive_00", "N_Check_00"}) {
        Tree t;
        auto *error = t.add(nullptr, "N_Error_00"), *frame = t.add(error, "N_Frame_00"), *group = t.add(frame, "N_Disable_01");
        t.add(error, "W_Base_Inactive_00");
        t.add(error, mark);
        Tree::put(&box, group);
        bool list = strcmp(mark, "N_Check_00");
        box.width = 10;
        assert(right("T_TextLeft_00", no) == (list ? 10 : 2));
        assert(right("T_TextLeft_00", no_way) == 10);
        assert(right("T_TextLeft_00", latin) == 3);
        assert(right("T_Num_00", no) == 2);
    }
    {
        // A food effect stays beside its icon, before its time. A description by the same name goes by its words.
        Tree t;
        auto *row = t.add(nullptr, "A_Description_00"), *text = t.add(nullptr, "N_Text_00");
        Tree::put(&box, row);
        for (auto& effect : {no, no_way}) assert(right("T_Description_00", effect) == effect.size());
        for (auto& effect : {no, no_way}) assert(right("T_ItemFlavor_00", effect) == effect.size());
        Tree::put(&box, text);
        assert(right("T_Description_00", no) == 2 && right("T_Description_00", no_way) == 10);
        // The description of a smoothie, as short as "New recipe". Its name stays.
        assert(right("T_FlavorText_00", no) == 10 && right("T_ItemName_00", no) == 2);
    }
    box.parent = nullptr;
    box.width = 5;
    strcpy(box.name, "T_Save_00");

    // A pane with an effect cuts off what lies outside. Slanted glyphs, whose tops lean out by 1 and bottoms by 0.5
    // here, stay inside; the line breaks and any other pane are as before.
    italic = 1;
    buf.line_height = 2;
    for (int effect : {0, 2}) {
        box.pane_flags = effect;
        float edge = effect ? 4 : 5;
        draw(wrap, 6, 5);
        assert(passes == 2 && buf.count == 5 && attrs[2].y > attrs[1].y);
        assert(attrs[0].x == edge - 1 && attrs[1].x == edge - 2);
        assert(attrs[2].x == edge - 1 && attrs[3].x == edge - 2 && attrs[4].x == edge - 3);
        box.flags2 = 0;  // centred, with room at both ends (the pen of these glyphs ends at the centre)
        draw(wrap, 6, 5);
        assert(attrs[0].x == -1 && attrs[1].x == -2 && attrs[4].x == -3);
        box.flags2 = 1;
    }
    draw(plain, 3, kNoLimit);
    assert(attrs[0].x == 0 && attrs[2].x == 2);
    // A label in a new box stays where the game puts it, unless its ink is outside
    for (float width : {4.0f, 2.5f}) {
        buf.count = 0;
        box.width = width;
        draw(name, 2, kNoLimit);
        assert(attrs[0].x == (width == 4 ? 1 : 0.5) && attrs[1].x == attrs[0].x - 1);
    }
    box.width = 5;
    draw(wrap, 6, 5);
    // No further than the left edge
    box.width = 2;
    draw(name, 2, kNoLimit);
    assert(attrs[0].x == 0.5 && attrs[1].x == -0.5);
    box.width = 1;
    draw(name, 2, kNoLimit);
    assert(attrs[0].x == 0 && attrs[1].x == -1);
}
