/*
 * QEMU Dear ImGui display: the look
 *
 * Ported from the modemlab design system: pink graph paper, lavender
 * and aqua cards with 2px charcoal outlines and hard offset shadows, a
 * charcoal front panel with pink lamps, and a VGA terminal.  The token
 * names below are the design system's.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef UI_IMGUI_THEME_H
#define UI_IMGUI_THEME_H

#include "imgui.h"
#include <string>

namespace ml {

#define ML_RGB(r, g, b) IM_COL32(r, g, b, 255)

/*
 * The palette.  These are the modemlab tokens; Ricky mode (settings) swaps
 * in plain values under the same names: system fonts, neutral greys and a
 * blue accent, thin grey outlines, no hard shadows and no graph paper.
 */
/* the five chosen colours */
extern ImU32 pink;
extern ImU32 lav;
extern ImU32 aqua;
extern ImU32 grey;
extern ImU32 chr;   /* "char" */
/* inks: text on the pastels */
extern ImU32 ink;
extern ImU32 tip_bg;     /* pastel yellow */
extern ImU32 tip_edge;
extern ImU32 ink_soft;
extern ImU32 lav_ink;
extern ImU32 aqua_ink;
extern ImU32 pink_ink;
/* deep tints: fills for state, never text */
extern ImU32 lav_deep;
extern ImU32 aqua_deep;
extern ImU32 pink_deep;
/* the front panel */
extern ImU32 bezel;
extern ImU32 bezel_hi;
extern ImU32 led_off;
extern ImU32 led_on;
extern ImU32 led_on_core;
extern ImU32 led_aqua;
/* feedback */
extern ImU32 error_bg;
extern ImU32 error_ink;
extern ImU32 ok_ink;
extern ImU32 term_warn;
extern ImU32 term_debug;
/* links */
extern ImU32 link;
extern ImU32 link_active;
/* data */
extern ImU32 grid_line;
extern ImU32 data_pink;
extern ImU32 data_teal;
/* the outline of boxes and controls: chr in the modemlab look */
extern ImU32 edge;

bool ricky_mode();
void set_ricky_mode(bool on);

/* type families */
enum Face { SANS, SANS_BOLD, SERIF, CURSIVE, BRAND, MONO, TERM, NFACES };

/* sizes from the design system's type scale, in px at scale 1 */
namespace px {
constexpr float body = 15.0f, label = 13.5f, small = 13.0f, stat_label = 11.25f;
constexpr float h1 = 30.0f, h2 = 21.0f, h3 = 16.5f, modulation = 19.5f;
constexpr float greet = 20.25f, empty = 19.5f, stat = 15.75f;
constexpr float wordmark = 28.5f, term = 16.0f;
}

/* ---- theme.cc ---- */
/* Load every face; returns a line per face saying where it came from. */
std::string load_fonts(const char *font_dir, const char *exe_dir);
/* system_ui: the platform's own UI and monospace faces (Ricky mode) */
std::string load_fonts(const char *font_dir, const char *exe_dir,
                       bool system_ui);
ImFont *font(Face f);
bool face_found(Face f);
void apply_style(float scale);
float scale();
inline float S(float v) { return v * scale(); }
/* the terminal face is a pixel font: keep it at whole multiples of 16 */
float term_px();

/* ---- widgets.cc ---- */
struct FontScope {
    FontScope(Face f, float size);
    ~FontScope();
};

void graph_paper(ImDrawList *dl, ImVec2 a, ImVec2 b);
/* fill + 2px charcoal outline + a hard offset shadow (0: none) */
void hard_box(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 fill, float rounding,
              float shadow, ImDrawFlags corners = 0);
void hard_box2(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 fill,
               float r_top, float r_bottom, float shadow);
void text_at(ImDrawList *dl, Face f, float size, ImVec2 pos, ImU32 col,
             const char *text);
ImVec2 text_size(Face f, float size, const char *text);
void wordmark(ImDrawList *dl, ImVec2 pos, float size, const char *text);

/* A panel: a window drawn as a modemlab card, with its own title row.  */
bool begin_panel(const char *title, bool *open, ImU32 fill = aqua,
                 ImGuiWindowFlags flags = 0);
void end_panel();

enum ButtonKind { BTN_NORMAL, BTN_PRIMARY, BTN_DANGER, BTN_ARMED };
bool button(const char *label, ButtonKind kind = BTN_NORMAL,
            bool enabled = true);
void pill(const char *text, ImU32 fill, ImU32 text_col = ink);
void tag(const char *text);
void heading(const char *text, float size = px::h2);
void cute(const char *text, ImU32 col = ink_soft, float size = px::empty);
/* tooltips: pastel yellow, roomy, wrapped at a readable width */
bool tip_begin();
void tip_end();
void item_tip(const char *fmt, ...) IM_FMTARGS(1);
void num(const char *text, ImU32 col = ink);
void label(const char *text);
/* a key/value row: key in mono ink-soft, value in mono ink */
void kv(const char *key, const char *value);
void dashed_rule();

/* a small rectangular lamp; lit ones glow in their own colour */
void lamp(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 on, bool lit);

/* one 7-segment digit, as on a POST card: 0-15, or -1 for a dash */
float seg7_width(float h);
void seg7(ImDrawList *dl, ImVec2 pos, float h, int digit, ImU32 on, ImU32 off);

/* icons drawn from primitives, centred in a size x size box */
enum Icon {
    IC_POWER, IC_RESET, IC_PAUSE, IC_PLAY, IC_CAD, IC_FULLSCREEN, IC_DETACH,
    IC_MONITOR, IC_MEDIA, IC_HDD, IC_FLOPPY, IC_DISC, IC_NET, IC_SOUND,
    IC_MOUSE, IC_KEYBOARD, IC_USB, IC_SD, IC_CAMERA,
};
void icon(ImDrawList *dl, Icon ic, ImVec2 c, float size, ImU32 col);

} /* namespace ml */

#endif
