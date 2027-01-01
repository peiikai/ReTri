// Arabic in the menus (runtime/ui/i18n_rtl.mm): joined letters, visual order, and lines that fit after the fonts were
// rebuilt with the letters in them. Run by tools/test_menu_rtl.py with a Latin font and one with the joined forms.
#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <vector>

#include "imgui.h"
#include "ui/i18n.h"

static int g_gen, g_bad;
int i18n_fonts_gen() { return g_gen; }  // (i18n.mm's: counts the rebuilds)

#define CHECK(c) ((c) ? (void)0 : (void)(g_bad++, fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c)))

static void fonts(const char *latin, const char *arabic) {
    ImFontAtlas *a = ImGui::GetIO().Fonts;
    a->Clear();
    static const ImWchar r[] = {0x0600, 0x06FF, 0xFB50, 0xFDFF, 0xFE70, 0xFEFC, 0};
    if (!a->AddFontFromFileTTF(latin, 52)) exit(2);
    if (arabic) {
        ImFontConfig c;
        c.MergeMode = true;
        if (!a->AddFontFromFileTTF(arabic, 43, &c, r)) exit(2);
    }
    unsigned char *p;
    int w, h;
    a->GetTexDataAsRGBA32(&p, &w, &h);
}

static std::vector<std::string> wrapped(const char *s, float size, float room, bool check) {
    ImGui::NewFrame();
    ImGui::Begin("test");
    std::vector<std::string> out;
    for (const VisualLine &l : i18n_visual_lines(s, size, room)) {
        out.push_back(l.text);
        if (check) CHECK(l.rtl), CHECK(ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0, l.text.c_str()).x <= room);
    }
    ImGui::End();
    ImGui::EndFrame();
    return out;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = NULL;
    ImGui::GetIO().DisplaySize = ImVec2(1280, 720);

    // text without Arabic comes back as it is
    CHECK(i18n_visual("Texture Pack (HD)") == "Texture Pack (HD)");
    CHECK(!i18n_has_rtl("Русский 日本語 한국어") && i18n_has_rtl("abc سلام"));
    CHECK(i18n_rtl_glyphs("abc").empty());
    CHECK(i18n_visual("") == "" && i18n_visual_lines("", 0, 0).empty());
    // seen, lam, alef, meem: joined, lam-alef one letter, last letter first
    CHECK(i18n_visual("سلام") == "\uFEE1\uFEFC\uFEB3");
    CHECK(i18n_rtl_glyphs("سلام") == "\uFEB3\uFEFC\uFEE1");
    // digits and Latin keep their order, brackets are mirrored, a left-to-right line stays one
    CHECK(i18n_visual("سلام 123") == "123 \uFEE1\uFEFC\uFEB3");
    CHECK(i18n_visual("(سلام)") == "(\uFEE1\uFEFC\uFEB3)");
    CHECK(i18n_visual("By: سلام") == "By: \uFEE1\uFEFC\uFEB3");
    const std::vector<VisualLine> two = i18n_visual_lines("سلام\nVersion: 1\n\n", 0, 0);
    CHECK(two.size() == 4 && two[0].rtl && !two[1].rtl && two[1].text == "Version: 1" && two[2].text.empty());

    // the first frame of a page is measured before the fonts have its letters; after the rebuild the lines have to be
    // broken again, or they run out of the pane
    const char *texts[] = {
        "ترجمة كاملة للعبة إلى اللغة العربية، الإصدار 2 مع خط جديد. Works with 1.0.0 and 1.0.1.",
        "تحسين شامل للرسومات والنصوص والأصوات مع إصلاحات كثيرة للشخصيات والقوائم والخرائط وشاشات التحميل",
        "سيصبح شكل الشخصيات أفضل بشكل صحيح ضمن قصص شيقة وشخصيات مشهورة تستحق المشاهدة"};
    int changed = 0;
    for (float room = 465; room <= 467; room++)
        for (const char *t : texts) {
            fonts(argv[1], NULL), g_gen++;
            std::vector<std::string> before = wrapped(t, 28, room, false);
            fonts(argv[1], argv[2]), g_gen++;
            changed += wrapped(t, 28, room, true) != before;
        }
    CHECK(changed > 0);  // (else the texts don't show the problem)
    // a room narrower than any letter still ends, with a letter on each line
    CHECK(wrapped("سلام", 28, 1, false).size() == 3);

    ImGui::DestroyContext();
    printf(g_bad ? "menu rtl: %d checks failed\n" : "menu rtl: OK\n", g_bad);
    return g_bad != 0;
}
