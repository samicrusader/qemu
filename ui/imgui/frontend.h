/*
 * QEMU Dear ImGui display: state shared by the C++ files
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef UI_IMGUI_FRONTEND_H
#define UI_IMGUI_FRONTEND_H

#include "imgui.h"
#include "qimgui.h"
#include "theme.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

struct SDL_Window;

namespace qimgui {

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

enum Zoom { ZOOM_FIT, ZOOM_INTEGER, ZOOM_ONE, ZOOM_STRETCH };

struct Settings {
    int zoom = ZOOM_FIT;
    bool smooth = true;
    bool reduce_motion = false;
    bool toolbar = true;
    bool follow_guest = false;      /* resize the window to each mode   */
    bool aspect43 = false;          /* PC modes with tall pixels at 4:3 */
    bool post_card = true;          /* the display adds a POST card */
    bool ricky = false;             /* system fonts and plain colours */
    int type_delay = 30;            /* ms between keys typed in         */
    std::vector<std::string> recent[3];     /* by MediaKind, newest first */
    float ui_scale = 0.0f;          /* 0: from the DPI                 */
    std::string last_dir;
    std::string detached;           /* consoles in their own windows    */
    bool p_monitor = false;
    bool p_consoles = false;
    bool native_menus = true;       /* macOS: menus in the menu bar     */
    /* not saved: dialogs (settings, about) start closed every run */
    bool p_settings = false;
};

/* one console's textures: a GL texture name, or a retained id<MTLTexture>
 * with the Metal renderer (render-metal.h); 0 = none */
struct View {
    uintptr_t tex = 0;
    int w = 0, h = 0;
    uint32_t gen = 0xffffffffu;
    uintptr_t cur_tex = 0;
    uint32_t cur_gen = 0xffffffffu;
    int cur_w = 0, cur_h = 0;
    uint64_t frames = 0;        /* UI frames in which the guest drew   */
    uint64_t upd_mark = 0;
    double upd_t = 0;
    float fps = 0;
    double last_update = -10;
    bool detached = false;      /* shown in an OS window of its own    */
    int det_w = 0, det_h = 0;   /* the mode its window was sized for   */
};

/* a status bar device, with when it last did something */
struct Device {
    int kind;
    std::string label, model, device, id, file;
    bool has_device = false, has_id = false;
    bool present = false, locked = false, read_only = false;
    uint64_t a = 0, b = 0;
    uint64_t bytes_a = 0, bytes_b = 0;
    double active_t = -10;
    double read_t = -10, write_t = -10;     /* last activity each way */
    float icon_x = 0;                       /* where its icon was drawn */
    /* how fast: bytes (disks) or packets (network) a second */
    double rate_t = -10, rate_a = 0, rate_b = 0;
    uint64_t base_a = 0, base_b = 0;
};

struct Toast {
    std::string text;
    bool ok;
    double until;
};

/* where a console is drawn, in desktop coordinates, for mouse routing */
struct Target {
    int con = -1;
    ImVec2 a, b;
};

struct State {
    QImguiOptions opts {};
    std::string font_dir, exe_dir, config_dir, icon, font_report;
    std::string glsl;
    SDL_Window *win = nullptr;
    void *gl = nullptr;
    bool metal = false;         /* macOS: drawing with Metal, not GL    */
    std::string renderer;       /* what draws, for the settings panel   */
    Settings set;
    float scale = 1.0f;

    std::vector<View> views;
    int active = 0;             /* the console in the main window      */
    int kb_target = -1;         /* the console that gets the keyboard  */
    bool kb_off = false;        /* the user switched it off: UI's only */
    bool restyle = false;       /* Ricky mode changed: fonts and style
                                   to redo before the next frame */
    bool grabbed = false;       /* relative mouse grab                 */
    int grab_con = 0;
    uint32_t buttons_down = 0;  /* buttons sent down to the guest      */
    int buttons_con = -1;

    bool chrome = true;
    bool fullscreen = false;
    bool minimized = false;
    bool user_resized = false;
    bool user_sized = false;        /* the user has sized the window    */
    int big_w = 0, big_h = 0;       /* the largest guest mode yet       */
    int expect_w = 0, expect_h = 0;

    Target hover;               /* last frame: the console under the mouse */

    QImguiMachine mach {};
    uint64_t rd = 0, wr = 0;
    double disk_t = -10;
    std::vector<Device> devices;
    std::set<std::string> pinned;   /* devices whose status stays up    */
    /* where each pinned status sits, from the main window's top left */
    std::map<std::string, ImVec2> pin_off;
    float bar_top = 0;              /* the status bar's top edge        */
    double dev_poll = -10;
    uint32_t leds = 0;
    float busy = -1;            /* guest CPU time not idle, percent */
    int64_t clk_idle = 0, clk_real = 0;
    double quit_armed = -10;
    double title_t = -10;

    std::vector<Toast> toasts;
};

State &st();
void toast(const std::string &text, bool ok = true);
void set_fullscreen(bool on);
void set_grab(bool on, int con);
void set_active(int con);
void set_detached(int con, bool on);
void set_chrome(bool on);
void save_settings();
void apply_scale();
bool upload(int con);
void draw_console(ImDrawList *dl, int con, ImVec2 a, ImVec2 b, bool smooth);
const char *grab_hint();
std::string console_label(int con);

void refit_window();            /* frontend.cc */
void snap_one_to_one();
int shown_height(int w, int h);
/* panels.cc: an image dropped on a window: where should it go? */
void open_attach_prompt(const std::string &path);
/* panels.cc: recent images for a drive, as menu items */
void recent_items(const char *device, const char *id, const char *label,
                  const char *model);
void screenshot_save();
void screenshot_copy();
/* the main window's frame as it looks (the shadow and the invisible
 * resize borders left out), in desktop coordinates */
bool main_frame(ImVec2 *a, ImVec2 *b);
/* panels.cc: where a snapped tool window goes, for the main window's
 * current frame; false when it is not snapped */
bool tool_snap_pos(const char *name, ImVec2 *pos);
/* frontend.cc: for a window kept at rel from the main window's content
 * origin: true when it is already there and needn't be moved (macOS: it
 * is a child of the main window); else *abs is where to put it */
bool rides_main(const char *name, ImVec2 rel, ImVec2 *abs);

/* chrome.cc: the bars around the screen */
float toolbar_height();
float statusbar_height();
void menubar_indicators();
bool indicators_in_toolbar();      /* macOS menus: no dark bar     */
void draw_toolbar();
void draw_statusbar();
void update_devices();
void draw_pinned();
bool pinned_pos(const char *window_name, float x, float y, ImVec2 *pos);

/* panels.cc */
float draw_menubar();
void menu_bodies();             /* every menu of the bar */

/* menubar.cc: the menus are written once, through these.  Mostly they
 * are ImGui's own calls; while menubar.cc reads the menus for the macOS
 * menu bar (mb_describing) they describe instead of draw. */
bool mb_describing();
bool mb_open(const char *label);
bool mitem(const char *label, const char *shortcut = nullptr,
           bool selected = false, bool enabled = true);
bool mitem(const char *label, const char *shortcut, bool *p_selected,
           bool enabled = true);
void mend();
void msep();
void mnote(const char *text);       /* a line that can't be picked */
void mtip(const char *text);        /* for the item just made      */
void native_menus_frame();          /* once a frame, with the BQL  */
bool native_menus_on();
void draw_panels();
/* open the about panel / the settings panel (macOS application menu) */
void open_about_panel();
void open_settings_panel();
void open_file_picker(const char *device, const char *id, const char *label,
                      const char *model);
std::string basename_of(const std::string &path);
void media_eject(const char *device, const char *id, const char *label);

/* filedialog.cc: the host's own file-open dialog */
enum DialogResult { DIALOG_OK, DIALOG_CANCELLED, DIALOG_UNAVAILABLE };
struct DialogFilter {
    std::string name;
    std::string patterns;       /* "*.iso;*.img"; "*.*" for everything */
};
using DialogDone = std::function<void(DialogResult, const std::string &path,
                                      bool read_only)>;
/* false when there is no native dialog here (the caller falls back); the
 * answer comes to done, on this thread, from native_dialog_poll() --
 * which can also be DIALOG_UNAVAILABLE, when that is only found out later */
bool native_open_file(const std::string &title,
                      const std::vector<DialogFilter> &filters,
                      const std::string &start_dir, bool read_only,
                      DialogDone done);
/* A save dialog: done gets the path, and in read_only's place nothing;
 * *filter_out (if given) the index of the filter the user chose. */
bool native_save_file(const std::string &title,
                      const std::vector<DialogFilter> &filters,
                      const std::string &start_dir, const std::string &name,
                      std::function<void(DialogResult, const std::string &path,
                                         int filter)> done);
void native_dialog_poll();
bool native_dialog_busy();

} /* namespace qimgui */

#endif
