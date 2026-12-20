/*
 * QEMU Dear ImGui display: fonts and the ImGui style
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "theme.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace ml {

/* UTF-8 std::string <-> std::filesystem::path (C++20 made u8string char8_t) */
static inline std::filesystem::path u8p(const std::string &s)
{
    return std::filesystem::path(reinterpret_cast<const char8_t *>(s.c_str()));
}

static inline std::string u8s(const std::filesystem::path &p)
{
    std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

/*
 * The palette.  Constant-initialised (so every file sees the modemlab
 * values from the start); set_ricky_mode() rewrites them in place.
 */
ImU32 pink        = ML_RGB(0xff, 0xed, 0xfe);
ImU32 lav         = ML_RGB(0xed, 0xdc, 0xff);
ImU32 aqua        = ML_RGB(0xe2, 0xfb, 0xf9);
ImU32 grey        = ML_RGB(0x7a, 0x7a, 0x7a);
ImU32 chr         = ML_RGB(0x33, 0x33, 0x33);
ImU32 ink         = ML_RGB(0x33, 0x33, 0x33);
ImU32 tip_bg      = ML_RGB(0xff, 0xf6, 0xc6);
ImU32 tip_edge    = ML_RGB(0xd8, 0xc3, 0x74);
ImU32 ink_soft    = ML_RGB(0x59, 0x59, 0x59);
ImU32 lav_ink     = ML_RGB(0x5b, 0x3f, 0x8f);
ImU32 aqua_ink    = ML_RGB(0x1d, 0x6f, 0x68);
ImU32 pink_ink    = ML_RGB(0x8f, 0x2a, 0x73);
ImU32 lav_deep    = ML_RGB(0xc7, 0xae, 0xf0);
ImU32 aqua_deep   = ML_RGB(0x9f, 0xe3, 0xdc);
ImU32 pink_deep   = ML_RGB(0xf6, 0xbf, 0xf0);
ImU32 bezel       = ML_RGB(0x33, 0x33, 0x33);
ImU32 bezel_hi    = ML_RGB(0x47, 0x47, 0x47);
ImU32 led_off     = ML_RGB(0x5a, 0x46, 0x56);
ImU32 led_on      = ML_RGB(0xff, 0x5c, 0xc8);
ImU32 led_on_core = ML_RGB(0xff, 0xd6, 0xf4);
ImU32 led_aqua    = ML_RGB(0x6f, 0xf5, 0xe6);
ImU32 error_bg    = ML_RGB(0xff, 0xd3, 0xec);
ImU32 error_ink   = ML_RGB(0x8a, 0x1f, 0x5c);
ImU32 ok_ink      = ML_RGB(0x1d, 0x6f, 0x68);
ImU32 term_warn   = ML_RGB(0xff, 0xe0, 0x8a);
ImU32 term_debug  = ML_RGB(0xb9, 0xb9, 0xb9);
ImU32 link        = ML_RGB(88, 88, 220);
ImU32 link_active = ML_RGB(188, 48, 48);
ImU32 grid_line   = ML_RGB(0xe3, 0xcf, 0xf9);
ImU32 data_pink   = ML_RGB(0xd4, 0x36, 0x9f);
ImU32 data_teal   = ML_RGB(0x16, 0x89, 0x7f);
ImU32 edge        = ML_RGB(0x33, 0x33, 0x33);

static ImU32 *const palette[] = { &pink, &lav, &aqua, &grey, &chr, &ink, &tip_bg, &tip_edge, &ink_soft, &lav_ink, &aqua_ink, &pink_ink, &lav_deep, &aqua_deep, &pink_deep, &bezel, &bezel_hi, &led_off, &led_on, &led_on_core, &led_aqua, &error_bg, &error_ink, &ok_ink, &term_warn, &term_debug, &link, &link_active, &grid_line, &data_pink, &data_teal, &edge };
static const ImU32 palette_ml[] = {
    ML_RGB(0xff, 0xed, 0xfe),  /* pink */
    ML_RGB(0xed, 0xdc, 0xff),  /* lav */
    ML_RGB(0xe2, 0xfb, 0xf9),  /* aqua */
    ML_RGB(0x7a, 0x7a, 0x7a),  /* grey */
    ML_RGB(0x33, 0x33, 0x33),  /* chr */
    ML_RGB(0x33, 0x33, 0x33),  /* ink */
    ML_RGB(0xff, 0xf6, 0xc6),  /* tip_bg */
    ML_RGB(0xd8, 0xc3, 0x74),  /* tip_edge */
    ML_RGB(0x59, 0x59, 0x59),  /* ink_soft */
    ML_RGB(0x5b, 0x3f, 0x8f),  /* lav_ink */
    ML_RGB(0x1d, 0x6f, 0x68),  /* aqua_ink */
    ML_RGB(0x8f, 0x2a, 0x73),  /* pink_ink */
    ML_RGB(0xc7, 0xae, 0xf0),  /* lav_deep */
    ML_RGB(0x9f, 0xe3, 0xdc),  /* aqua_deep */
    ML_RGB(0xf6, 0xbf, 0xf0),  /* pink_deep */
    ML_RGB(0x33, 0x33, 0x33),  /* bezel */
    ML_RGB(0x47, 0x47, 0x47),  /* bezel_hi */
    ML_RGB(0x5a, 0x46, 0x56),  /* led_off */
    ML_RGB(0xff, 0x5c, 0xc8),  /* led_on */
    ML_RGB(0xff, 0xd6, 0xf4),  /* led_on_core */
    ML_RGB(0x6f, 0xf5, 0xe6),  /* led_aqua */
    ML_RGB(0xff, 0xd3, 0xec),  /* error_bg */
    ML_RGB(0x8a, 0x1f, 0x5c),  /* error_ink */
    ML_RGB(0x1d, 0x6f, 0x68),  /* ok_ink */
    ML_RGB(0xff, 0xe0, 0x8a),  /* term_warn */
    ML_RGB(0xb9, 0xb9, 0xb9),  /* term_debug */
    ML_RGB(88, 88, 220),  /* link */
    ML_RGB(188, 48, 48),  /* link_active */
    ML_RGB(0xe3, 0xcf, 0xf9),  /* grid_line */
    ML_RGB(0xd4, 0x36, 0x9f),  /* data_pink */
    ML_RGB(0x16, 0x89, 0x7f),  /* data_teal */
    ML_RGB(0x33, 0x33, 0x33),  /* edge */
};
/* Ricky mode: neutral greys, a blue accent, amber and green lamps */
static const ImU32 palette_ricky[] = {
    ML_RGB(0xf3, 0xf3, 0xf3),  /* pink */
    ML_RGB(0xe5, 0xe5, 0xe5),  /* lav */
    ML_RGB(0xfb, 0xfb, 0xfb),  /* aqua */
    ML_RGB(0x8a, 0x8a, 0x8a),  /* grey */
    ML_RGB(0x2b, 0x2b, 0x2b),  /* chr */
    ML_RGB(0x1f, 0x1f, 0x1f),  /* ink */
    ML_RGB(0xff, 0xff, 0xe1),  /* tip_bg */
    ML_RGB(0x76, 0x76, 0x76),  /* tip_edge */
    ML_RGB(0x5e, 0x5e, 0x5e),  /* ink_soft */
    ML_RGB(0x00, 0x5a, 0x9e),  /* lav_ink */
    ML_RGB(0x10, 0x7c, 0x10),  /* aqua_ink */
    ML_RGB(0x00, 0x67, 0xc0),  /* pink_ink */
    ML_RGB(0xc8, 0xc8, 0xc8),  /* lav_deep */
    ML_RGB(0xbc, 0xd7, 0xf0),  /* aqua_deep */
    ML_RGB(0xd6, 0xe8, 0xf9),  /* pink_deep */
    ML_RGB(0x2b, 0x2b, 0x2b),  /* bezel */
    ML_RGB(0x44, 0x44, 0x44),  /* bezel_hi */
    ML_RGB(0x3c, 0x3c, 0x3c),  /* led_off */
    ML_RGB(0xff, 0xb0, 0x00),  /* led_on */
    ML_RGB(0xff, 0xe7, 0xa6),  /* led_on_core */
    ML_RGB(0x3b, 0xd1, 0x6f),  /* led_aqua */
    ML_RGB(0xfd, 0xe7, 0xe9),  /* error_bg */
    ML_RGB(0xa4, 0x26, 0x2c),  /* error_ink */
    ML_RGB(0x10, 0x7c, 0x10),  /* ok_ink */
    ML_RGB(0xff, 0xd8, 0x66),  /* term_warn */
    ML_RGB(0xb9, 0xb9, 0xb9),  /* term_debug */
    ML_RGB(0x00, 0x67, 0xc0),  /* link */
    ML_RGB(0xa4, 0x26, 0x2c),  /* link_active */
    ML_RGB(0xe5, 0xe5, 0xe5),  /* grid_line */
    ML_RGB(0x00, 0x67, 0xc0),  /* data_pink */
    ML_RGB(0x10, 0x7c, 0x10),  /* data_teal */
    ML_RGB(0xa0, 0xa0, 0xa0),  /* edge */
};
static bool g_ricky;

bool ricky_mode()
{
    return g_ricky;
}

void set_ricky_mode(bool on)
{
    const ImU32 *src = on ? palette_ricky : palette_ml;

    static_assert(sizeof(palette) / sizeof(palette[0]) ==
                  sizeof(palette_ricky) / sizeof(palette_ricky[0]),
                  "one Ricky colour a token");
    g_ricky = on;
    for (size_t i = 0; i < sizeof(palette) / sizeof(palette[0]); i++) {
        *palette[i] = src[i];
    }
}

static ImFont *faces[NFACES];
static bool found[NFACES];
static float g_scale = 1.0f;

/*
 * Each face lists its own font files first (the names the fonts are
 * installed under, then the names modemlab's converted copies use),
 * then the fallbacks the design system's CSS stacks name.  The user's
 * own Windows fonts folder is searched, so fonts installed "for this
 * user only" are found without a font-dir.
 */
struct FaceSpec {
    std::vector<const char *> files;
    std::vector<const char *> fallbacks;
};

static const FaceSpec specs[NFACES] = {
    /* SANS */      { { "NanumGothic.ttf", "NanumGothic.otf",
                        "NanumGothicOTF.otf", "nanumgothic-r.otf",
                        "nanumgothic-r.ttf" },
                      { "segoeui.ttf", "DejaVuSans.ttf", "arial.ttf" } },
    /* SANS_BOLD */ { { "NanumGothicBold.ttf", "NanumGothicBold.otf",
                        "NanumGothicOTFBold.otf", "nanumgothic-b.otf",
                        "nanumgothic-b.ttf" },
                      { "segoeuib.ttf", "DejaVuSans-Bold.ttf", "arialbd.ttf" } },
    /* SERIF */     { { "A-OTF Kumoya Std R.otf", "A-OTF-KumoyaStd-Regular.otf",
                        "kumoya-std-r.otf" },
                      { "georgia.ttf", "DejaVuSerif.ttf", "times.ttf" } },
    /* CURSIVE */   { { "laCartoonerie Regular.ttf", "laCartoonerie.ttf",
                        "lacartoonerie.ttf" },
                      { "comic.ttf", "ComicNeue-Regular.ttf" } },
    /* BRAND */     { { "Blackout 2AM.ttf", "blackout-2am.ttf",
                        "Blackout2AM.ttf" },
                      { "impact.ttf", "ariblk.ttf", "DejaVuSans-Bold.ttf" } },
    /* MONO */      { { "mikachanALL.ttc", "mikachan.ttf", "mikachan.otf",
                        "mikachan_o.ttf" },
                      { "consola.ttf", "DejaVuSansMono.ttf", "cour.ttf" } },
    /* TERM */      { { "Mx437_IBM_VGA_8x16.ttf", "mx437-ibm-vga-8x16.ttf",
                        "Mx437 IBM VGA 8x16.ttf" },
                      { "lucon.ttf", "consola.ttf", "DejaVuSansMono.ttf" } },
};

static const char *face_names[NFACES] = {
    "sans", "sans bold", "serif", "cursive", "brand", "mono", "term",
};

static std::vector<std::string> search_dirs(const char *font_dir,
                                            const char *exe_dir)
{
    std::vector<std::string> d;
    const char *env;

    if (font_dir && *font_dir) {
        d.push_back(font_dir);
    }
    env = getenv("QEMU_IMGUI_FONTS");
    if (env && *env) {
        d.push_back(env);
    }
#ifdef _WIN32
    env = getenv("LOCALAPPDATA");
    if (env) {
        d.push_back(std::string(env) + "\\Microsoft\\Windows\\Fonts");
    }
    env = getenv("WINDIR");
    d.push_back(std::string(env ? env : "C:\\Windows") + "\\Fonts");
#elif defined(__APPLE__)
    /* where Font Book installs: per user, then for everyone */
    env = getenv("HOME");
    if (env) {
        d.push_back(std::string(env) + "/Library/Fonts");
    }
    d.push_back("/Library/Fonts");
#endif
    if (exe_dir && *exe_dir) {
        d.push_back(std::string(exe_dir) + "/imgui-fonts");
        d.push_back(std::string(exe_dir) + "/../share/qemu/imgui-fonts");
    }
#ifndef _WIN32
    env = getenv("HOME");
    if (env) {
        d.push_back(std::string(env) + "/.local/share/fonts");
        d.push_back(std::string(env) + "/.fonts");
    }
    for (const char *p : { "/usr/local/share/fonts", "/usr/share/fonts/TTF",
                           "/usr/share/fonts/OTF",
                           "/usr/share/fonts/truetype/dejavu",
                           "/usr/share/fonts/dejavu",
                           "/usr/share/fonts/truetype/nanum" }) {
        d.push_back(p);
    }
#endif
    return d;
}

static std::string find_file(const std::vector<std::string> &dirs,
                             const std::vector<const char *> &names)
{
    std::error_code ec;

    for (const char *n : names) {
        for (const std::string &dir : dirs) {
            fs::path p = u8p(dir) / u8p(n);
            if (fs::is_regular_file(p, ec)) {
                return u8s(p);
            }
        }
    }
    return std::string();
}

#if !defined(_WIN32) && !defined(__APPLE__)
/* fontconfig's own answer for a pattern ("sans-serif", "monospace") */
static std::string fc_match(const char *pattern)
{
    std::string cmd = std::string("fc-match -f '%{file}' '") + pattern + "' 2>/dev/null";
    std::string out;
    char buf[512];
    FILE *p = popen(cmd.c_str(), "r");

    if (!p) {
        return out;
    }
    while (fgets(buf, sizeof buf, p)) {
        out += buf;
    }
    pclose(p);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return out;
}
#endif

/*
 * Ricky mode: the faces the platform's own UI uses.  "path#n" picks face n
 * of a collection.  Every role but the monospace ones takes the UI face
 * (bold where the role is bold), so there are no display faces at all.
 */
static std::vector<std::string> system_faces(int f)
{
    std::vector<std::string> v;
    bool mono = f == MONO || f == TERM;
    bool bold = f == SANS_BOLD || f == BRAND;
#ifdef _WIN32
    const char *w = getenv("WINDIR");
    std::string fd = std::string(w ? w : "C:\\Windows") + "\\Fonts\\";

    if (mono) {
        v = { fd + "CascadiaMono.ttf", fd + "consola.ttf", fd + "cour.ttf" };
    } else if (bold) {
        v = { fd + "seguisb.ttf", fd + "segoeuib.ttf", fd + "arialbd.ttf" };
    } else {
        v = { fd + "segoeui.ttf", fd + "arial.ttf" };
    }
#elif defined(__APPLE__)
    if (mono) {
        v = { "/System/Library/Fonts/SFNSMono.ttf",
              "/System/Library/Fonts/Menlo.ttc#0" };
    } else if (bold) {
        v = { "/System/Library/Fonts/HelveticaNeue.ttc#1",
              "/System/Library/Fonts/Helvetica.ttc#1",
              "/System/Library/Fonts/SFNS.ttf" };
    } else {
        v = { "/System/Library/Fonts/SFNS.ttf",
              "/System/Library/Fonts/HelveticaNeue.ttc#0",
              "/System/Library/Fonts/Helvetica.ttc#0" };
    }
#else
    std::string m = fc_match(mono ? "monospace" : bold ? "sans-serif:bold"
                                                       : "sans-serif");
    if (!m.empty()) {
        v.push_back(m);
    }
    if (mono) {
        v.push_back("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf");
        v.push_back("/usr/share/fonts/dejavu/DejaVuSansMono.ttf");
    } else if (bold) {
        v.push_back("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf");
        v.push_back("/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf");
    } else {
        v.push_back("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf");
        v.push_back("/usr/share/fonts/dejavu/DejaVuSans.ttf");
    }
#endif
    return v;
}

static std::string first_existing(const std::vector<std::string> &v)
{
    std::error_code ec;

    for (const std::string &c : v) {
        std::string p = c.substr(0, c.rfind('#') == std::string::npos ? c.size()
                                                                      : c.rfind('#'));
        if (fs::is_regular_file(u8p(p), ec)) {
            return c;
        }
    }
    return std::string();
}

std::string load_fonts(const char *font_dir, const char *exe_dir)
{
    return load_fonts(font_dir, exe_dir, false);
}

std::string load_fonts(const char *font_dir, const char *exe_dir,
                       bool system_ui)
{
    ImGuiIO &io = ImGui::GetIO();
    std::vector<std::string> dirs = search_dirs(font_dir, exe_dir);
    std::string paths[NFACES];
    int index[NFACES] = { 0 };
    std::string report;

    io.Fonts->Clear();
    for (int f = 0; f < NFACES; f++) {
        if (system_ui) {
            paths[f] = first_existing(system_faces(f));
            found[f] = !paths[f].empty();
            size_t h = paths[f].rfind('#');
            if (h != std::string::npos) {
                index[f] = atoi(paths[f].c_str() + h + 1);
                paths[f].resize(h);
            }
            continue;
        }
        paths[f] = find_file(dirs, specs[f].files);
        found[f] = !paths[f].empty();
        if (!found[f]) {
            paths[f] = find_file(dirs, specs[f].fallbacks);
        }
    }

    for (int f = 0; f < NFACES; f++) {
        ImFontConfig cfg;

        faces[f] = nullptr;
        if (paths[f].empty()) {
            report += std::string(face_names[f]) + ": none, using ImGui's own\n";
            continue;
        }
        if (f == TERM && !system_ui) {
            /* a pixel font: no oversampling, whole-pixel advances */
            cfg.OversampleH = cfg.OversampleV = 1;
            cfg.PixelSnapH = true;
        }
        if (paths[f].size() > 4 &&
            paths[f].compare(paths[f].size() - 4, 4, ".ttc") == 0) {
            cfg.FontNo = index[f];
        }
        faces[f] = io.Fonts->AddFontFromFileTTF(paths[f].c_str(), px::body,
                                                &cfg);
        if (!faces[f]) {
            report += std::string(face_names[f]) + ": " + paths[f] +
                      " would not load\n";
            continue;
        }
        /* the sans face fills in glyphs the display faces lack */
        if (f != SANS && f != TERM && !paths[SANS].empty()) {
            ImFontConfig merge;
            merge.MergeMode = true;
            io.Fonts->AddFontFromFileTTF(paths[SANS].c_str(), px::body,
                                         &merge);
        }
        report += std::string(face_names[f]) + ": " + paths[f] +
                  (found[f] ? "\n" : " (fallback)\n");
    }

    if (!faces[SANS]) {
        faces[SANS] = io.Fonts->AddFontDefault();
    }
    for (int f = 0; f < NFACES; f++) {
        if (!faces[f]) {
            faces[f] = faces[SANS];
        }
    }
    io.FontDefault = faces[SANS];
    return report;
}

ImFont *font(Face f)
{
    return faces[f] ? faces[f] : ImGui::GetIO().FontDefault;
}

bool face_found(Face f)
{
    return found[f];
}

float scale()
{
    return g_scale;
}

float term_px()
{
    float m = std::floor(g_scale + 0.25f);
    return px::term * (m < 1.0f ? 1.0f : m);
}

static ImVec4 c4(ImU32 c, float alpha = 1.0f)
{
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    v.w *= alpha;
    return v;
}

void apply_style(float s)
{
    ImGuiStyle &st = ImGui::GetStyle();
    ImVec4 *c;

    g_scale = s;
    st = ImGuiStyle();
    c = st.Colors;

    c[ImGuiCol_Text]                  = c4(ink);
    c[ImGuiCol_TextDisabled]          = c4(ink_soft);
    c[ImGuiCol_WindowBg]              = c4(aqua);
    c[ImGuiCol_ChildBg]               = c4(pink, 0.0f);
    c[ImGuiCol_PopupBg]               = c4(lav);
    c[ImGuiCol_Border]                = c4(chr);
    c[ImGuiCol_BorderShadow]          = c4(chr, 0.0f);
    c[ImGuiCol_FrameBg]               = c4(pink);
    c[ImGuiCol_FrameBgHovered]        = c4(lav);
    c[ImGuiCol_FrameBgActive]         = c4(lav_deep);
    c[ImGuiCol_TitleBg]               = c4(chr);
    c[ImGuiCol_TitleBgActive]         = c4(chr);
    c[ImGuiCol_TitleBgCollapsed]      = c4(chr);
    c[ImGuiCol_MenuBarBg]             = c4(chr);
    c[ImGuiCol_ScrollbarBg]           = c4(pink, 0.0f);
    c[ImGuiCol_ScrollbarGrab]         = c4(lav_deep);
    c[ImGuiCol_ScrollbarGrabHovered]  = c4(pink_deep);
    c[ImGuiCol_ScrollbarGrabActive]   = c4(led_on);
    c[ImGuiCol_CheckMark]             = c4(pink_ink);
    c[ImGuiCol_SliderGrab]            = c4(pink_ink);
    c[ImGuiCol_SliderGrabActive]      = c4(led_on);
    c[ImGuiCol_Button]                = c4(lav);
    c[ImGuiCol_ButtonHovered]         = c4(pink_deep);
    c[ImGuiCol_ButtonActive]          = c4(aqua_deep);
    c[ImGuiCol_Header]                = c4(lav);
    c[ImGuiCol_HeaderHovered]         = c4(pink_deep);
    c[ImGuiCol_HeaderActive]          = c4(aqua_deep);
    c[ImGuiCol_Separator]             = c4(lav_deep);
    c[ImGuiCol_SeparatorHovered]      = c4(pink_deep);
    c[ImGuiCol_SeparatorActive]       = c4(led_on);
    c[ImGuiCol_ResizeGrip]            = c4(lav_deep, 0.6f);
    c[ImGuiCol_ResizeGripHovered]     = c4(pink_deep);
    c[ImGuiCol_ResizeGripActive]      = c4(led_on);
    c[ImGuiCol_TableHeaderBg]         = c4(lav, 0.0f);
    c[ImGuiCol_TableBorderStrong]     = c4(chr);
    c[ImGuiCol_TableBorderLight]      = c4(lav_deep);
    c[ImGuiCol_TableRowBg]            = c4(pink, 0.0f);
    c[ImGuiCol_TableRowBgAlt]         = c4(pink, 0.55f);
    c[ImGuiCol_TextSelectedBg]        = c4(pink_deep);
    c[ImGuiCol_DragDropTarget]        = c4(led_on);
    c[ImGuiCol_NavCursor]             = c4(led_on);
    c[ImGuiCol_ModalWindowDimBg]      = c4(chr, 0.35f);
    c[ImGuiCol_PlotLines]             = c4(data_pink);
    c[ImGuiCol_PlotHistogram]         = c4(data_teal);

    st.WindowPadding     = ImVec2(16, 14);
    st.FramePadding      = ImVec2(12, 5);
    st.ItemSpacing       = ImVec2(10, 8);
    st.ItemInnerSpacing  = ImVec2(6, 6);
    st.CellPadding       = ImVec2(8, 4);
    st.IndentSpacing     = 18;
    st.WindowRounding    = 12;   /* radius        */
    st.ChildRounding     = 10;   /* radius-chart  */
    st.FrameRounding     = 8;    /* radius-input  */
    st.PopupRounding     = 12;
    st.ScrollbarRounding = 999;
    st.GrabRounding      = 999;
    st.WindowBorderSize  = 0;    /* panels draw their own */
    st.ChildBorderSize   = 2;
    st.PopupBorderSize   = 2;
    st.FrameBorderSize   = 2;
    if (g_ricky) {
        /* plain controls: small corners, hairline borders */
        st.WindowRounding = st.PopupRounding = 6;
        st.ChildRounding = 4;
        st.FrameRounding = 3;
        st.ScrollbarRounding = st.GrabRounding = 3;
        st.ChildBorderSize = st.PopupBorderSize = st.FrameBorderSize = 1;
        c[ImGuiCol_Border] = c4(edge);
        c[ImGuiCol_PopupBg] = c4(aqua);
        c[ImGuiCol_ScrollbarGrabActive] = c4(pink_ink);
        c[ImGuiCol_SliderGrabActive] = c4(lav_ink);
        c[ImGuiCol_SeparatorActive] = c4(pink_ink);
        c[ImGuiCol_ResizeGripActive] = c4(pink_ink);
        c[ImGuiCol_DragDropTarget] = c4(pink_ink);
        c[ImGuiCol_NavCursor] = c4(pink_ink);
    }
    st.ScrollbarSize     = 12;
    st.GrabMinSize       = 12;
    st.WindowMinSize     = ImVec2(120, 60);
    st.SeparatorTextBorderSize = 2;
    st.ScaleAllSizes(s);

    st.FontSizeBase = px::body;
    st.FontScaleDpi = s;
}

} /* namespace ml */
