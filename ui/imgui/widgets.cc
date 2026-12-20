/*
 * QEMU Dear ImGui display: modemlab widgets drawn with ImGui
 *
 * Outlines, not hairlines: 2px charcoal on every card, button and pill,
 * with a hard offset shadow (no blur) under it.  A pressed button moves
 * down-right by its shadow and loses it, as if pushed into the paper.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "theme.h"

#include <cstdarg>
#include "imgui_internal.h"     /* FindWindowByName(), MovingWindow */

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

/* menubar.cc: while the menus are read for the macOS menu bar, a tooltip
 * goes on the item instead of up on the screen */
namespace qimgui {
bool mb_describing();
void mtip(const char *text);
}

namespace ml {

static constexpr float PI = 3.14159265358979f;

static inline ImVec2 add(ImVec2 a, ImVec2 b) { return ImVec2(a.x + b.x, a.y + b.y); }
static inline ImVec2 add(ImVec2 a, float d) { return ImVec2(a.x + d, a.y + d); }

static float outline()
{
    float t = std::round(S(ricky_mode() ? 1.0f : 2.0f));
    return t < 1.0f ? 1.0f : t;
}

/* Ricky mode: plain boxes, so small corners and no hard shadow */
static float plain_r(float r)
{
    return ricky_mode() ? std::min(r, std::round(S(4.0f))) : r;
}

/* the visible part of an ImGui label ("text##id") */
static std::string visible(const char *label)
{
    const char *end = strstr(label, "##");
    return end ? std::string(label, end - label) : std::string(label);
}

FontScope::FontScope(Face f, float size)
{
    ImGui::PushFont(font(f), size);
}

FontScope::~FontScope()
{
    ImGui::PopFont();
}

void graph_paper(ImDrawList *dl, ImVec2 a, ImVec2 b)
{
    float step = std::round(S(24.0f));

    dl->AddRectFilled(a, b, pink);
    if (step < 4.0f || ricky_mode()) {
        return;
    }
    for (float x = a.x + step; x < b.x; x += step) {
        float px = std::floor(x) + 0.5f;
        dl->AddLine(ImVec2(px, a.y), ImVec2(px, b.y), lav, 1.0f);
    }
    for (float y = a.y + step; y < b.y; y += step) {
        float py = std::floor(y) + 0.5f;
        dl->AddLine(ImVec2(a.x, py), ImVec2(b.x, py), lav, 1.0f);
    }
}

static void path_rrect(ImDrawList *dl, ImVec2 a, ImVec2 b, float rt, float rb)
{
    dl->PathClear();
    dl->PathArcToFast(ImVec2(a.x + rt, a.y + rt), rt, 6, 9);
    dl->PathArcToFast(ImVec2(b.x - rt, a.y + rt), rt, 9, 12);
    dl->PathArcToFast(ImVec2(b.x - rb, b.y - rb), rb, 0, 3);
    dl->PathArcToFast(ImVec2(a.x + rb, b.y - rb), rb, 3, 6);
}

void hard_box(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 fill, float rounding,
              float shadow, ImDrawFlags corners)
{
    float t = outline();
    float h = t * 0.5f;

    rounding = plain_r(rounding);
    if (shadow > 0 && !ricky_mode()) {
        dl->AddRectFilled(add(a, shadow), add(b, shadow), chr, rounding,
                          corners);
    }
    dl->AddRectFilled(a, b, fill, rounding, corners);
    dl->AddRect(add(a, h), add(b, -h), edge,
                rounding > h ? rounding - h : 0, t, corners);
}

void hard_box2(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 fill,
               float r_top, float r_bottom, float shadow)
{
    float t = outline();
    float h = t * 0.5f;

    r_top = plain_r(r_top);
    r_bottom = plain_r(r_bottom);
    if (shadow > 0 && !ricky_mode()) {
        path_rrect(dl, add(a, shadow), add(b, shadow), r_top, r_bottom);
        dl->PathFillConvex(chr);
    }
    path_rrect(dl, a, b, r_top, r_bottom);
    dl->PathFillConvex(fill);
    path_rrect(dl, add(a, h), add(b, -h), r_top - h, r_bottom - h);
    dl->PathStroke(edge, t, ImDrawFlags_Closed);
}

void text_at(ImDrawList *dl, Face f, float size, ImVec2 pos, ImU32 col,
             const char *text)
{
    dl->AddText(font(f), size, ImVec2(std::round(pos.x), std::round(pos.y)),
                col, text);
}

ImVec2 text_size(Face f, float size, const char *text)
{
    return font(f)->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
}

void wordmark(ImDrawList *dl, ImVec2 pos, float size, const char *text)
{
    float off = std::round(S(2.0f));

    if (!ricky_mode()) {
        text_at(dl, BRAND, size, add(pos, off), led_on, text);
    }
    text_at(dl, BRAND, size, pos, pink, text);
}

/* ------------------------------------------------------------------ */
/* Panels                                                             */

static bool close_button(const char *id, ImU32 on_fill)
{
    float d = std::round(S(20.0f));
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool pressed = ImGui::InvisibleButton(id, ImVec2(d, d));
    bool hov = ImGui::IsItemHovered();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 c(p.x + d * 0.5f, p.y + d * 0.5f);
    float r = d * 0.5f - outline() * 0.5f;
    float x = d * 0.2f;

    dl->AddCircleFilled(c, d * 0.5f, hov ? pink_deep : on_fill);
    dl->AddCircle(c, r, chr, 0, outline());
    dl->AddLine(ImVec2(c.x - x, c.y - x), ImVec2(c.x + x, c.y + x), chr,
                outline());
    dl->AddLine(ImVec2(c.x + x, c.y - x), ImVec2(c.x - x, c.y + x), chr,
                outline());
    if (hov) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    return pressed;
}

bool begin_panel(const char *title, bool *open, ImU32 fill,
                 ImGuiWindowFlags flags)
{
    ImGuiViewport *mv = ImGui::GetMainViewport();
    ImGuiWindowClass wc;
    bool shown;
    std::string t = visible(title);
    bool tool = strstr(title, "###tool-") != nullptr;

    /* the title row shows "monitor", the taskbar "monitor · my vm" */
    if (size_t dot = t.find(" \xC2\xB7 "); tool && dot != std::string::npos) {
        t.erase(dot);
    }
    /*
     * A panel is always an OS window of its own: borderless, with its own
     * frame and title row to drag it by, and nothing to minimise or
     * maximise.  Dialogs (about, settings) are owned by the main window
     * (frontend.cc): no task bar button, and always above it.  Tool windows
     * (###tool-: monitor, consoles) are not, so the main window can be
     * brought over them on a small screen; they have task bar buttons and
     * Alt+Tab entries to get them back, and hide with the main window.
     */
    wc.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoDecoration |
                                  ImGuiViewportFlags_NoAutoMerge |
                                  (tool ? 0 : ImGuiViewportFlags_NoTaskBarIcon);
    ImGui::SetNextWindowClass(&wc);

    shown = ImGui::Begin(title, open,
                         flags | ImGuiWindowFlags_NoTitleBar |
                         ImGuiWindowFlags_NoBackground |
                         ImGuiWindowFlags_NoCollapse);
    /* a panel whose title row would open off every screen (a monitor
     * unplugged, a position from an older layout) comes back to the
     * main window */
    if (ImGui::IsWindowAppearing()) {
        ImGuiPlatformIO &pio = ImGui::GetPlatformIO();
        ImVec2 p = ImGui::GetWindowPos();
        bool on_screen = pio.Monitors.Size == 0;
        for (const ImGuiPlatformMonitor &m : pio.Monitors) {
            if (p.x + S(60) > m.WorkPos.x && p.y >= m.WorkPos.y &&
                p.x < m.WorkPos.x + m.WorkSize.x - S(60) &&
                p.y < m.WorkPos.y + m.WorkSize.y - S(30)) {
                on_screen = true;
            }
        }
        if (!on_screen) {
            ImGui::SetWindowPos(ImVec2(mv->WorkPos.x + S(24), mv->WorkPos.y + S(24)));
        }
    }
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 p = ImGui::GetWindowPos();
        ImVec2 sz = ImGui::GetWindowSize();

        /* an OS window is square and has no room for a shadow */
        dl->PushClipRectFullScreen();
        hard_box(dl, p, add(p, sz), fill, 0.0f, 0.0f);
        dl->PopClipRect();
    }
    if (!shown) {
        return false;
    }

    {
        float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        ImU32 tc = fill == chr ? pink : ink;

        ImGui::PushStyleColor(ImGuiCol_Text, tc);
        {
            FontScope fs(SERIF, px::h3 + 1.5f);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(t.c_str());
        }
        ImGui::PopStyleColor();
        if (open) {
            float d = std::round(S(20.0f));
            ImGui::SameLine(right - d);
            if (close_button("##close", lav)) {
                *open = false;
            }
        }
    }
    return true;
}

void end_panel()
{
    ImGui::End();
}

/* ------------------------------------------------------------------ */
/* Controls                                                           */

bool button(const char *label, ButtonKind kind, bool enabled)
{
    std::string t = visible(label);
    FontScope fs(SANS_BOLD, px::body);
    ImVec2 ts = ImGui::CalcTextSize(t.c_str());
    ImVec2 pad(std::round(S(14.0f)), std::round(S(5.0f)));
    ImVec2 size(std::round(ts.x + pad.x * 2), std::round(ts.y + pad.y * 2));
    float sh = std::round(S(2.0f));
    ImVec2 pos = ImGui::GetCursorScreenPos();
    bool pressed = ImGui::InvisibleButton(label, ImVec2(size.x + sh, size.y + sh));
    bool hov = ImGui::IsItemHovered() && enabled;
    bool held = ImGui::IsItemActive() && enabled;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 fill;
    ImVec2 a;

    switch (kind) {
    case BTN_PRIMARY: fill = aqua_deep; break;
    case BTN_DANGER:  fill = pink_deep; break;
    case BTN_ARMED:   fill = led_on;    break;
    default:          fill = lav;       break;
    }
    if (hov && kind != BTN_ARMED) {
        fill = kind == BTN_DANGER ? led_on : pink_deep;
    }
    if (!enabled) {
        fill = pink;
    }

    a = held ? add(pos, sh) : pos;
    hard_box(dl, a, add(a, size), fill, size.y * 0.5f,
             (held || !enabled) ? 0.0f : sh);
    text_at(dl, SANS_BOLD, ImGui::GetFontSize(),
            ImVec2(a.x + (size.x - ts.x) * 0.5f, a.y + pad.y),
            enabled ? ink : ink_soft, t.c_str());
    if (hov) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    return pressed && enabled;
}

void pill(const char *text, ImU32 fill, ImU32 text_col)
{
    FontScope fs(SANS_BOLD, 12.0f);
    ImVec2 ts = ImGui::CalcTextSize(text);
    ImVec2 pad(std::round(S(9.0f)), std::round(S(2.0f)));
    ImVec2 size(std::round(ts.x + pad.x * 2), std::round(ts.y + pad.y * 2));
    float sh = fill == lav || fill == pink ? 0.0f : std::round(S(2.0f));
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();

    hard_box(dl, pos, add(pos, size), fill, size.y * 0.5f, sh);
    text_at(dl, SANS_BOLD, ImGui::GetFontSize(), add(pos, pad), text_col, text);
    ImGui::Dummy(ImVec2(size.x + sh, size.y + sh));
}

void tag(const char *text)
{
    FontScope fs(MONO, 13.5f);
    ImVec2 ts = ImGui::CalcTextSize(text);
    ImVec2 pad(std::round(S(6.0f)), std::round(S(1.0f)));
    ImVec2 size(std::round(ts.x + pad.x * 2), std::round(ts.y + pad.y * 2));
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float t = std::max(1.0f, std::round(S(1.5f)));

    dl->AddRectFilled(pos, add(pos, size), lav, S(6.0f));
    dl->AddRect(add(pos, t * 0.5f), add(add(pos, size), -t * 0.5f), lav_deep,
                S(6.0f), t);
    text_at(dl, MONO, ImGui::GetFontSize(), add(pos, pad), lav_ink, text);
    ImGui::Dummy(size);
}

void heading(const char *text, float size)
{
    FontScope fs(SERIF, size);
    ImGui::TextUnformatted(text);
}

bool tip_begin()
{
    ImGui::PushStyleColor(ImGuiCol_PopupBg, tip_bg);
    ImGui::PushStyleColor(ImGuiCol_Border, tip_edge);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(std::round(S(10)), std::round(S(7))));
    bool open = ImGui::BeginTooltip();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    if (!open) {
        return false;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ink);
    /* wrapped text in a tooltip wraps here, not at the width the tooltip
     * had on its first frame (next to nothing) */
    ImGui::PushTextWrapPos(std::round(S(520)));
    return true;
}

void tip_end()
{
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::EndTooltip();
}

void item_tip(const char *fmt, ...)
{
    char buf[512];
    va_list ap;

    if (qimgui::mb_describing()) {
        /* a menu being read for the macOS menu bar: the item's tooltip */
        va_start(ap, fmt);
        vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
        qimgui::mtip(buf);
        return;
    }
    if (!ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip) || !tip_begin()) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    {
        FontScope fs(SANS, px::small);
        ImGui::TextWrapped("%s", buf);
    }
    tip_end();
}

void cute(const char *text, ImU32 col, float size)
{
    FontScope fs(CURSIVE, size);
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

void num(const char *text, ImU32 col)
{
    FontScope fs(MONO, px::stat);
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
}

void label(const char *text)
{
    FontScope fs(SANS_BOLD, px::label);
    ImGui::TextUnformatted(text);
}

void kv(const char *key, const char *value)
{
    float x0 = ImGui::GetCursorPosX();
    FontScope fs(MONO, px::stat);

    ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
    ImGui::TextUnformatted(key);
    ImGui::PopStyleColor();
    ImGui::SameLine(x0 + std::round(S(118.0f)));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(value);
    ImGui::PopTextWrapPos();
}

void dashed_rule()
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x;
    float dash = std::round(S(5.0f)), gap = std::round(S(4.0f));
    float y = std::floor(p.y + S(4.0f)) + 0.5f;

    for (float x = p.x; x < p.x + w; x += dash + gap) {
        dl->AddLine(ImVec2(x, y), ImVec2(std::min(x + dash, p.x + w), y),
                    lav_deep, 1.0f);
    }
    ImGui::Dummy(ImVec2(w, std::round(S(9.0f))));
}

/* ------------------------------------------------------------------ */
/* Lamps, POST digits, icons                                          */

void lamp(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 on, bool lit)
{
    float r = std::max(1.0f, std::round(S(1.5f)));

    if (!lit) {
        dl->AddRectFilled(a, b, led_off, r);
        return;
    }
    static const float grow[] = { 5.0f, 3.0f, 1.5f };
    static const int alpha[] = { 30, 60, 120 };
    for (int i = 0; i < 3; i++) {
        float g = S(grow[i]);
        dl->AddRectFilled(ImVec2(a.x - g, a.y - g), ImVec2(b.x + g, b.y + g),
                          (on & 0x00ffffff) | ((ImU32)alpha[i] << 24), r + g);
    }
    dl->AddRectFilled(a, b, on, r);
    float ix = (b.x - a.x) * 0.3f, iy = (b.y - a.y) * 0.3f;
    dl->AddRectFilled(ImVec2(a.x + ix, a.y + iy), ImVec2(b.x - ix, b.y - iy),
                      IM_COL32(255, 255, 255, 140), r);
}

float seg7_width(float h)
{
    return std::round(h * 0.58f);
}

void seg7(ImDrawList *dl, ImVec2 o, float h, int digit, ImU32 on, ImU32 off)
{
    /* bit 0 = a (top), then b c d e f clockwise, g the middle */
    static const uint8_t masks[16] = {
        0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07,
        0x7f, 0x6f, 0x77, 0x7c, 0x39, 0x5e, 0x79, 0x71,
    };
    uint8_t m = digit < 0 ? 0x40 : masks[digit & 15];
    float w = seg7_width(h);
    float t = std::max(1.0f, std::round(h * 0.15f));
    float g = std::max(1.0f, std::round(t * 0.5f));
    float mid = std::round(h * 0.5f);
    struct { float x0, y0, x1, y1; } seg[7] = {
        { g, 0, w - g, t },                          /* a */
        { w - t, g, w, mid - g * 0.5f },             /* b */
        { w - t, mid + g * 0.5f, w, h - g },         /* c */
        { g, h - t, w - g, h },                      /* d */
        { 0, mid + g * 0.5f, t, h - g },             /* e */
        { 0, g, t, mid - g * 0.5f },                 /* f */
        { g, mid - t * 0.5f, w - g, mid + t * 0.5f },/* g */
    };
    for (int i = 0; i < 7; i++) {
        dl->AddRectFilled(ImVec2(o.x + seg[i].x0, o.y + seg[i].y0),
                          ImVec2(o.x + seg[i].x1, o.y + seg[i].y1),
                          (m & (1 << i)) ? on : off, t * 0.35f);
    }
}

void icon(ImDrawList *dl, Icon ic, ImVec2 c, float s, ImU32 col)
{
    float t = std::max(1.0f, std::round(s / 9.0f));
    float h = s * 0.5f;
    auto P = [&](float x, float y) { return ImVec2(c.x + x * h, c.y + y * h); };

    switch (ic) {
    case IC_POWER:
        dl->PathArcTo(c, h * 0.72f, -PI * 0.5f + 0.7f, PI * 1.5f - 0.7f, 20);
        dl->PathStroke(col, t);
        dl->AddLine(P(0, -0.95f), P(0, -0.15f), col, t);
        break;
    case IC_RESET: {
        dl->PathArcTo(c, h * 0.7f, -PI * 0.35f, PI * 1.3f, 20);
        dl->PathStroke(col, t);
        ImVec2 tip(c.x + std::cos(-PI * 0.35f) * h * 0.7f,
                   c.y + std::sin(-PI * 0.35f) * h * 0.7f);
        dl->AddTriangleFilled(ImVec2(tip.x + h * 0.38f, tip.y - h * 0.05f),
                              ImVec2(tip.x - h * 0.2f, tip.y - h * 0.35f),
                              ImVec2(tip.x - h * 0.05f, tip.y + h * 0.3f), col);
        break;
    }
    case IC_PAUSE:
        dl->AddRectFilled(P(-0.55f, -0.7f), P(-0.15f, 0.7f), col, t * 0.5f);
        dl->AddRectFilled(P(0.15f, -0.7f), P(0.55f, 0.7f), col, t * 0.5f);
        break;
    case IC_PLAY:
        dl->AddTriangleFilled(P(-0.45f, -0.75f), P(0.75f, 0), P(-0.45f, 0.75f), col);
        break;
    case IC_CAD:
        dl->AddRect(P(-0.9f, -0.55f), P(0.9f, 0.55f), col, t * 1.5f, t);
        dl->AddRectFilled(P(-0.6f, -0.15f), P(-0.3f, 0.15f), col);
        dl->AddRectFilled(P(-0.15f, -0.15f), P(0.15f, 0.15f), col);
        dl->AddRectFilled(P(0.3f, -0.15f), P(0.6f, 0.15f), col);
        break;
    case IC_FULLSCREEN: {
        float a = 0.8f, b = 0.35f;
        dl->AddLine(P(-a, -a), P(-b, -a), col, t); dl->AddLine(P(-a, -a), P(-a, -b), col, t);
        dl->AddLine(P(a, -a), P(b, -a), col, t);   dl->AddLine(P(a, -a), P(a, -b), col, t);
        dl->AddLine(P(-a, a), P(-b, a), col, t);   dl->AddLine(P(-a, a), P(-a, b), col, t);
        dl->AddLine(P(a, a), P(b, a), col, t);     dl->AddLine(P(a, a), P(a, b), col, t);
        break;
    }
    case IC_DETACH:
        dl->AddRect(P(-0.85f, -0.45f), P(0.45f, 0.85f), col, 0, t);
        dl->AddRectFilled(P(-0.2f, -0.9f), P(0.9f, 0.2f), col);
        break;
    case IC_MONITOR:
        dl->AddRect(P(-0.9f, -0.75f), P(0.9f, 0.75f), col, t, t);
        dl->AddLine(P(-0.55f, -0.35f), P(-0.2f, 0), col, t);
        dl->AddLine(P(-0.2f, 0), P(-0.55f, 0.35f), col, t);
        dl->AddLine(P(0.05f, 0.4f), P(0.55f, 0.4f), col, t);
        break;
    case IC_MEDIA:
    case IC_DISC:
        dl->AddCircle(c, h * 0.82f, col, 0, t);
        dl->AddCircleFilled(c, h * 0.22f, col);
        break;
    case IC_HDD:
        dl->AddRect(P(-0.9f, -0.55f), P(0.9f, 0.55f), col, t, t);
        dl->AddLine(P(-0.55f, 0.15f), P(0.2f, 0.15f), col, t);
        dl->AddCircleFilled(P(0.55f, 0.15f), t * 0.9f, col);
        break;
    case IC_FLOPPY:
        dl->PathClear();
        dl->PathLineTo(P(-0.8f, -0.8f));
        dl->PathLineTo(P(0.5f, -0.8f));
        dl->PathLineTo(P(0.8f, -0.5f));
        dl->PathLineTo(P(0.8f, 0.8f));
        dl->PathLineTo(P(-0.8f, 0.8f));
        dl->PathStroke(col, t, ImDrawFlags_Closed);
        dl->AddRectFilled(P(-0.4f, -0.8f), P(0.35f, -0.3f), col);
        dl->AddRect(P(-0.5f, 0.15f), P(0.5f, 0.8f), col, 0, t);
        break;
    case IC_CAMERA:
        dl->AddRect(P(-0.9f, -0.45f), P(0.9f, 0.75f), col, t, t);
        dl->AddRectFilled(P(-0.35f, -0.7f), P(0.35f, -0.45f), col);
        dl->AddCircle(P(0, 0.15f), h * 0.36f, col, 0, t);
        break;
    case IC_USB:                /* a stick, plug up */
        dl->AddRect(P(-0.42f, -0.2f), P(0.42f, 0.9f), col, t, t);
        dl->AddRect(P(-0.28f, -0.88f), P(0.28f, -0.2f), col, 0, t);
        dl->AddRectFilled(P(-0.17f, -0.68f), P(-0.04f, -0.5f), col);
        dl->AddRectFilled(P(0.04f, -0.68f), P(0.17f, -0.5f), col);
        break;
    case IC_SD:                 /* a card with its corner cut */
        dl->PathClear();
        dl->PathLineTo(P(-0.6f, -0.85f));
        dl->PathLineTo(P(0.3f, -0.85f));
        dl->PathLineTo(P(0.6f, -0.55f));
        dl->PathLineTo(P(0.6f, 0.85f));
        dl->PathLineTo(P(-0.6f, 0.85f));
        dl->PathStroke(col, t, ImDrawFlags_Closed);
        for (int i = 0; i < 3; i++) {
            float x = -0.35f + i * 0.25f;
            dl->AddLine(P(x, -0.6f), P(x, -0.25f), col, t * 0.8f);
        }
        break;
    case IC_NET:
        dl->AddRect(P(-0.75f, -0.7f), P(0.75f, 0.45f), col, t * 0.5f, t);
        dl->AddRectFilled(P(-0.3f, 0.45f), P(0.3f, 0.8f), col);
        for (int i = 0; i < 4; i++) {
            float x = -0.45f + i * 0.3f;
            dl->AddLine(P(x, -0.7f), P(x, -0.35f), col, t * 0.8f);
        }
        break;
    case IC_SOUND:
        dl->AddQuadFilled(P(-0.85f, -0.3f), P(-0.4f, -0.3f), P(-0.4f, 0.3f),
                          P(-0.85f, 0.3f), col);
        dl->AddTriangleFilled(P(-0.45f, -0.3f), P(0.05f, -0.8f), P(0.05f, 0.8f), col);
        dl->AddTriangleFilled(P(-0.45f, -0.3f), P(0.05f, 0.8f), P(-0.45f, 0.3f), col);
        dl->PathArcTo(P(0.05f, 0), h * 0.4f, -0.9f, 0.9f, 10);
        dl->PathStroke(col, t);
        dl->PathArcTo(P(0.05f, 0), h * 0.75f, -0.9f, 0.9f, 12);
        dl->PathStroke(col, t);
        break;
    case IC_MOUSE:
        dl->AddRect(P(-0.5f, -0.85f), P(0.5f, 0.85f), col, h * 0.45f, t);
        dl->AddLine(P(0, -0.85f), P(0, -0.25f), col, t);
        break;
    case IC_KEYBOARD:
        dl->AddRect(P(-0.95f, -0.55f), P(0.95f, 0.55f), col, t, t);
        for (int r = 0; r < 2; r++) {
            for (int k = 0; k < 5; k++) {
                ImVec2 kp = P(-0.66f + k * 0.33f, -0.22f + r * 0.28f);
                dl->AddRectFilled(ImVec2(kp.x - t * 0.6f, kp.y - t * 0.6f),
                                  ImVec2(kp.x + t * 0.6f, kp.y + t * 0.6f), col);
            }
        }
        dl->AddLine(P(-0.4f, 0.3f), P(0.4f, 0.3f), col, t);
        break;
    }
}

} /* namespace ml */
