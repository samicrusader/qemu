/*
 * QEMU Dear ImGui display: the window, input and the screen
 *
 * The main window is a menu bar, a row of buttons, the guest's screen and
 * a status bar.  The screen fills the space between the bars; where the
 * window is bigger than the screen (it is not scaled to fill it), the
 * space around it is graph paper rather than black.
 *
 * A console can be detached into an OS window of its own that holds the
 * console and nothing else, for window capture; closing that window puts
 * it back.  Panels (the monitor and the rest) float inside the main
 * window, or sit in OS windows of their own: ImGui's multi-viewport
 * support makes both the same code.  Everything is positioned in desktop
 * coordinates because of it.
 *
 * Every refresh of console 0's listener runs one frame here: drain SDL's
 * events (routing each to ImGui or to the console under the mouse),
 * upload what the guest changed, then draw every window.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <epoxy/gl.h>

#include "imgui.h"
#include "imgui_internal.h"     /* MovingWindow */
#include "imgui_impl_opengl3.h"
#include "imgui_impl_sdl2.h"
#ifdef QIMGUI_METAL
#include "render-metal.h"
#endif

#include "frontend.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>
#elif defined(__APPLE__)
#include "macos.h"
#endif

namespace fs = std::filesystem;
using namespace ml;

void qimgui_draw_frame();       /* below, outside the namespace */

namespace qimgui {

static State g_state;
State &st() { return g_state; }

static std::string ini_path, settings_path;

void toast(const std::string &text, bool ok)
{
    g_state.toasts.push_back({ text, ok, ImGui::GetTime() + (ok ? 3.5 : 7.0) });
    if (g_state.toasts.size() > 5) {
        g_state.toasts.erase(g_state.toasts.begin());
    }
}

std::string console_label(int con)
{
    char *l = qimgui_console_label(con);
    std::string s = l ? l : "?";
    qimgui_free(l);
    return s;
}

/* ------------------------------------------------------------------ */
/* Settings, kept beside imgui.ini as plain key=value lines           */

static void load_settings()
{
    std::ifstream in(u8p(settings_path));
    std::string line;
    Settings &s = g_state.set;

    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (!v.empty() && v.back() == '\r') {
            v.pop_back();
        }
        bool b = v == "1";
        if (k == "zoom") s.zoom = std::clamp(atoi(v.c_str()), 0, 3);
        else if (k == "smooth") s.smooth = b;
        else if (k == "reduce_motion") s.reduce_motion = b;
        else if (k == "toolbar") s.toolbar = b;
        else if (k == "follow_guest") s.follow_guest = b;
        else if (k == "aspect43") s.aspect43 = b;
        else if (k == "post_card") s.post_card = b;
        else if (k == "ricky") s.ricky = b;
        else if (k == "type_delay") s.type_delay = std::clamp(atoi(v.c_str()), 1, 2000);
        else if (k.rfind("recent.", 0) == 0) {
            int kind = atoi(k.c_str() + 7);
            if (kind >= 0 && kind < 3 && !v.empty() && s.recent[kind].size() < 10) {
                s.recent[kind].push_back(v);
            }
        }
        else if (k == "ui_scale") s.ui_scale = (float)atof(v.c_str());
        else if (k == "last_dir") s.last_dir = v;
        else if (k == "detached") s.detached = v;
        else if (k == "panel.monitor") s.p_monitor = b;
        else if (k == "panel.consoles") s.p_consoles = b;
        else if (k == "native_menus") s.native_menus = b;
    }
}

void save_settings()
{
    std::error_code ec;
    Settings &s = g_state.set;
    std::string det;

    for (int i = 0; i < (int)g_state.views.size(); i++) {
        if (g_state.views[i].detached) {
            det += (det.empty() ? "" : ",") + std::to_string(i);
        }
    }
    s.detached = det;
    fs::create_directories(u8p(g_state.config_dir), ec);
    std::ofstream out(u8p(settings_path));
    out << "zoom=" << s.zoom << "\n"
        << "smooth=" << s.smooth << "\n"
        << "reduce_motion=" << s.reduce_motion << "\n"
        << "toolbar=" << s.toolbar << "\n"
        << "follow_guest=" << s.follow_guest << "\n"
        << "aspect43=" << s.aspect43 << "\n"
        << "post_card=" << s.post_card << "\n"
        << "ricky=" << s.ricky << "\n"
        << "type_delay=" << s.type_delay << "\n"
        << "ui_scale=" << s.ui_scale << "\n"
        << "last_dir=" << s.last_dir << "\n"
        << "detached=" << s.detached << "\n"
        << "panel.monitor=" << s.p_monitor << "\n"
        << "panel.consoles=" << s.p_consoles << "\n"
        << "native_menus=" << s.native_menus << "\n";
    for (int k = 0; k < 3; k++) {
        for (const std::string &r : s.recent[k]) {
            out << "recent." << k << "=" << r << "\n";
        }
    }
}

static bool os_reduce_motion()
{
#ifdef _WIN32
    BOOL anim = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0)) {
        return !anim;
    }
#endif
    return false;
}

static float dpi_scale()
{
#ifdef __APPLE__
    /*
     * macOS works in points and the Retina backing scale is applied
     * under us (ALLOW_HIGHDPI and DisplayFramebufferScale), so the UI
     * is already the right size; SDL's DPI is in pixels and would
     * scale it a second time.
     */
    return 1.0f;
#else
    float ddpi = 0;
    int d = g_state.win ? SDL_GetWindowDisplayIndex(g_state.win) : 0;

    if (SDL_GetDisplayDPI(d < 0 ? 0 : d, &ddpi, nullptr, nullptr) == 0 &&
        ddpi > 0) {
        return std::round(ddpi / 96.0f * 4.0f) / 4.0f;
    }
    return 1.0f;
#endif
}

void apply_scale()
{
    float s = g_state.opts.scale > 0 ? (float)g_state.opts.scale
            : g_state.set.ui_scale > 0 ? g_state.set.ui_scale
            : dpi_scale();

    g_state.scale = std::clamp(s, 0.75f, 4.0f);
    apply_style(g_state.scale);
}

/* ------------------------------------------------------------------ */
/* Window state                                                       */

static bool mods_held(SDL_Keymod m)
{
    switch (g_state.opts.grab_mod) {
    case QIMGUI_GRAB_LSHIFT_LCTRL_LALT:
        return (m & KMOD_LSHIFT) && (m & KMOD_LCTRL) && (m & KMOD_LALT);
    case QIMGUI_GRAB_RCTRL:
        return (m & KMOD_RCTRL) && !(m & KMOD_SHIFT);
    default:
        /* with shift as well, the chord is the guest's */
        return (m & KMOD_LCTRL) && (m & KMOD_LALT) && !(m & KMOD_SHIFT);
    }
}

const char *grab_hint()
{
    switch (g_state.opts.grab_mod) {
    case QIMGUI_GRAB_LSHIFT_LCTRL_LALT: return "ctrl+alt+shift";
    case QIMGUI_GRAB_RCTRL: return "right ctrl";
    default: return "ctrl+alt";
    }
}

/*
 * Who the keyboard is for: whichever console the focused window shows --
 * the main window's, or a detached one's -- whether or not the mouse is
 * grabbed.  The interface has it while one of its menus or dialogs is up,
 * or while one of its own windows (monitor, settings...) has the focus.
 */
static int focus_target(Uint32 wid)
{
    State &s = g_state;

    if (s.grabbed) {
        return s.grab_con;
    }
    if (s.kb_off) {
        return -1;              /* switched off in the status bar */
    }
    if (!wid || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) ||
        ImGui::GetIO().WantTextInput) {
        return -1;
    }
    if (wid == SDL_GetWindowID(s.win)) {
        return s.views.empty() || s.views[s.active].detached ? -1 : s.active;
    }
    for (ImGuiViewport *vp : ImGui::GetPlatformIO().Viewports) {
        ImGuiViewportP *vpp = (ImGuiViewportP *)vp;
        if ((Uint32)(intptr_t)vp->PlatformHandle != wid || !vpp->Window) {
            continue;
        }
        if (const char *d = strstr(vpp->Window->Name, "###detached")) {
            int con = atoi(d + strlen("###detached"));
            if (con >= 0 && con < (int)s.views.size() && s.views[con].detached) {
                return con;
            }
        }
        break;
    }
    return -1;
}

static void update_key_target(Uint32 wid)
{
    State &s = g_state;
    int t = focus_target(wid);

    if (t != s.kb_target) {
        if (s.kb_target >= 0) {
            qimgui_release_keys(s.kb_target);
        }
        s.kb_target = t;
    }
}

/* system chords (the Windows key, alt+tab...) go to the guest too while
 * it has the keyboard and the mouse is over its screen, or grabbed; move
 * the mouse off the screen and they are the host's again */
static void update_keyboard_grab()
{
    State &s = g_state;
    static SDL_Window *held;
    SDL_Window *want = nullptr;

    if (s.kb_target >= 0 && (s.grabbed || s.hover.con == s.kb_target)) {
        want = SDL_GetKeyboardFocus();
    }
    if (want != held) {
        if (held) {
            SDL_SetWindowKeyboardGrab(held, SDL_FALSE);
        }
        if (want) {
            SDL_SetWindowKeyboardGrab(want, SDL_TRUE);
        }
        held = want;
    }
}

static void release_keyboard()
{
    if (g_state.kb_target >= 0) {
        qimgui_release_keys(g_state.kb_target);
    }
    g_state.kb_target = -1;
}

static void release_buttons()
{
    if (g_state.buttons_con >= 0 && g_state.buttons_down) {
        for (int b = 0; b < 5; b++) {
            if (g_state.buttons_down & (1u << b)) {
                qimgui_mouse_button(g_state.buttons_con, b, false);
            }
        }
        qimgui_mouse_sync();
    }
    g_state.buttons_down = 0;
    g_state.buttons_con = -1;
}

void set_grab(bool on, int con)
{
    State &s = g_state;
    SDL_Window *w;

    if (on == s.grabbed) {
        return;
    }
    w = SDL_GetKeyboardFocus();
    if (!w) {
        w = s.win;
    }
    if (on) {
        s.grabbed = true;
        s.grab_con = con;
        s.kb_target = con;
        SDL_SetRelativeMouseMode(SDL_TRUE);
        SDL_SetWindowGrab(w, SDL_TRUE);
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouse;
        toast(std::string("mouse grabbed: ") + grab_hint() + "+g lets go");
    } else {
        release_buttons();
        s.grabbed = false;
        SDL_SetRelativeMouseMode(SDL_FALSE);
        SDL_SetWindowGrab(w, SDL_FALSE);
        SDL_SetWindowGrab(s.win, SDL_FALSE);
        ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
        release_keyboard();
    }
}

void set_fullscreen(bool on)
{
    g_state.fullscreen = on;
    SDL_SetWindowFullscreen(g_state.win, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
}

void set_chrome(bool on)
{
    g_state.chrome = on;
    g_state.user_resized = false;
}

void set_active(int con)
{
    if (con < 0 || con >= qimgui_console_count()) {
        return;
    }
    if (g_state.views[con].detached) {
        set_detached(con, false);
    }
    if (con == g_state.active) {
        return;
    }
    set_grab(false, 0);
    release_keyboard();
    g_state.active = con;
    g_state.user_resized = false;   /* let the window fit the new console */
    g_state.views[con].gen = 0xffffffffu;
}

void set_detached(int con, bool on)
{
    View &v = g_state.views[con];

    if (v.detached == on) {
        return;
    }
    if (g_state.grabbed && g_state.grab_con == con) {
        set_grab(false, 0);
    }
    if (g_state.kb_target == con) {
        release_keyboard();
    }
    v.detached = on;
    v.det_w = v.det_h = 0;
    g_state.user_resized = false;
    save_settings();
}

/* ------------------------------------------------------------------ */
/* Textures                                                           */

#ifdef QIMGUI_METAL
/* upload() for the Metal renderer: the same textures, as MTLTextures */
static bool upload_metal(int con)
{
    View &v = g_state.views[con];
    QImguiFrame f;
    QImguiCursor c;

    if (qimgui_console_cursor(con, &c) && c.generation != v.cur_gen &&
        c.pixels && c.width > 0 && c.height > 0) {
        v.cur_tex = qimgui_metal_texture(v.cur_tex, c.width, c.height,
                                         true, false);
        qimgui_metal_texture_update(v.cur_tex, 0, 0, c.width, c.height,
                                    c.pixels, c.width * 4);
        v.cur_gen = c.generation;
        v.cur_w = c.width;
        v.cur_h = c.height;
    }

    if (!qimgui_console_take_frame(con, &f) || f.width <= 0 || f.height <= 0) {
        return v.tex != 0;
    }
    if (f.generation != v.gen || f.width != v.w || f.height != v.h) {
        /* the guest's X byte is junk: the texture reads alpha as 1 */
        v.tex = qimgui_metal_texture(v.tex, f.width, f.height, f.bgra, true);
        qimgui_metal_texture_update(v.tex, 0, 0, f.width, f.height,
                                    f.pixels, f.stride);
        v.last_update = ImGui::GetTime();
        v.frames++;
        v.w = f.width;
        v.h = f.height;
        v.gen = f.generation;
    } else if (f.dirty_w > 0 && f.dirty_h > 0) {
        qimgui_metal_texture_update(v.tex, f.dirty_x, f.dirty_y, f.dirty_w,
                                    f.dirty_h, f.pixels, f.stride);
        v.last_update = ImGui::GetTime();
        v.frames++;
    }
    return true;
}
#endif

bool upload(int con)
{
    View &v = g_state.views[con];
    QImguiFrame f;
    QImguiCursor c;
    GLenum fmt;
    GLuint name;

#ifdef QIMGUI_METAL
    if (g_state.metal) {
        return upload_metal(con);
    }
#endif
    if (qimgui_console_cursor(con, &c) && c.generation != v.cur_gen &&
        c.pixels && c.width > 0 && c.height > 0) {
        if (!v.cur_tex) {
            glGenTextures(1, &name);
            v.cur_tex = name;
        }
        glBindTexture(GL_TEXTURE_2D, (GLuint)v.cur_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, c.width, c.height, 0,
                     GL_BGRA, GL_UNSIGNED_BYTE, c.pixels);
        v.cur_gen = c.generation;
        v.cur_w = c.width;
        v.cur_h = c.height;
    }

    if (!qimgui_console_take_frame(con, &f) || f.width <= 0 || f.height <= 0) {
        return v.tex != 0;
    }
    fmt = f.bgra ? GL_BGRA : GL_RGBA;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, f.stride / 4);
    if (f.generation != v.gen || f.width != v.w || f.height != v.h) {
        if (!v.tex) {
            glGenTextures(1, &name);
            v.tex = name;
        }
        glBindTexture(GL_TEXTURE_2D, (GLuint)v.tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, f.width, f.height, 0, fmt,
                     GL_UNSIGNED_BYTE, f.pixels);
        v.last_update = ImGui::GetTime();
        v.frames++;
        v.w = f.width;
        v.h = f.height;
        v.gen = f.generation;
    } else if (f.dirty_w > 0 && f.dirty_h > 0) {
        glBindTexture(GL_TEXTURE_2D, (GLuint)v.tex);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, f.dirty_x);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, f.dirty_y);
        glTexSubImage2D(GL_TEXTURE_2D, 0, f.dirty_x, f.dirty_y, f.dirty_w,
                        f.dirty_h, fmt, GL_UNSIGNED_BYTE, f.pixels);
        v.last_update = ImGui::GetTime();
        v.frames++;
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    return true;
}

static void cb_blend_off(const ImDrawList *, const ImDrawCmd *)
{
    glDisable(GL_BLEND);
}

/*
 * ImDrawList::AddCallback asserts if the list's last command is itself a
 * callback. That happens when a window is submitted twice in one frame:
 * End() pops the empty command AddCallback left after the first one.
 */
static void add_callback(ImDrawList *dl, ImDrawCallback cb)
{
    if (dl->CmdBuffer.Size && dl->CmdBuffer.back().UserCallback) {
        dl->AddDrawCmd();
    }
    dl->AddCallback(cb, nullptr);
}

void draw_console(ImDrawList *dl, int con, ImVec2 a, ImVec2 b, bool smooth)
{
    View &v = g_state.views[con];
    ImGuiPlatformIO &pio = ImGui::GetPlatformIO();
    ImDrawCallback sampler = smooth ? pio.DrawCallback_SetSamplerLinear
                                    : pio.DrawCallback_SetSamplerNearest;

    if (!v.tex) {
        dl->AddRectFilled(a, b, IM_COL32(0, 0, 0, 255));
        return;
    }
    /* guests leave junk in the X byte: draw with blending off (with
     * Metal, the texture itself reads alpha as 1); the backend's
     * sampler, not a texture parameter, picks the filter */
    if (!g_state.metal) {
        add_callback(dl, cb_blend_off);
    }
    if (sampler) {
        add_callback(dl, sampler);
    }
    dl->AddImage((ImTextureID)(intptr_t)v.tex, a, b);
    add_callback(dl, pio.DrawCallback_ResetRenderState);
}

bool may_upscale();

/*
 * The PC's text and CGA/EGA modes were drawn on 4:3 tubes with pixels
 * taller than they are wide.  With aspect correction on, those modes are
 * shown (and the window sized) at 4:3; everything else stays square.
 */
int shown_height(int w, int h)
{
    static const int tall[][2] = {
        { 320, 200 }, { 640, 200 }, { 640, 350 }, { 640, 400 },
        { 720, 348 }, { 720, 350 }, { 720, 400 }, { 360, 400 },
        { 320, 400 }, { 360, 200 },
    };
    if (!g_state.set.aspect43) {
        return h;
    }
    for (const auto &m : tall) {
        if (m[0] == w && m[1] == h) {
            return (int)std::lround(w * 3.0 / 4.0);
        }
    }
    return h;
}

/* where a console of w x h goes in an area, by the zoom setting */
static void place(int w, int h, ImVec2 aa, ImVec2 ab, ImVec2 *sa, ImVec2 *sb,
                  bool *scaled)
{
    int real_h = h;
    h = shown_height(w, h);
    float aw = std::max(ab.x - aa.x, 16.0f), ah = std::max(ab.y - aa.y, 16.0f);
    float fit = std::min(aw / w, ah / h);
    float sx, sy;

    if (!may_upscale()) {
        fit = std::min(fit, 1.0f);
    }
    switch (g_state.set.zoom) {
    case ZOOM_INTEGER:
        sx = sy = fit >= 1.0f ? std::floor(fit) : fit;
        break;
    case ZOOM_ONE:
        sx = sy = std::min(1.0f, fit);
        break;
    case ZOOM_STRETCH:
        sx = aw / w;
        sy = ah / h;
        break;
    default:
        sx = sy = fit;
        break;
    }
    float sw = std::round(w * sx), sh = std::round(h * sy);
    *sa = ImVec2(std::round(aa.x + (aw - sw) * 0.5f), std::round(aa.y + (ah - sh) * 0.5f));
    *sb = ImVec2(sa->x + sw, sa->y + sh);
    *scaled = sx != 1.0f || sy != 1.0f || h != real_h;
}

/* ------------------------------------------------------------------ */
/* Events                                                             */

static bool hotkey(SDL_Scancode sc)
{
    State &s = g_state;

    switch (sc) {
    case SDL_SCANCODE_G:
        if (s.grabbed) {
            set_grab(false, 0);
        } else if (!qimgui_mouse_absolute(s.active)) {
            set_grab(true, s.active);
        }
        return true;
    case SDL_SCANCODE_F:
        set_fullscreen(!s.fullscreen);
        return true;
    case SDL_SCANCODE_M:
        set_chrome(!s.chrome);
        return true;
    case SDL_SCANCODE_D:
        set_detached(s.active, !s.views[s.active].detached);
        return true;
    case SDL_SCANCODE_INSERT:
        /* the host keeps ctrl+alt+del for itself; this is the guest's */
        qimgui_send_ctrl_alt_del();
        return true;
    default:
        if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) {
            set_active(sc - SDL_SCANCODE_1);
            return true;
        }
        return false;
    }
}

#ifdef _WIN32
/*
 * Another program can claim a chord such as ctrl+alt+M for itself with
 * RegisterHotKey(), and then Windows hands it over before SDL ever sees
 * it.  A low-level keyboard hook runs ahead of that: while one of QEMU's
 * own windows is in front, the grab modifier with one of the hotkey keys
 * is taken here and passed on as an SDL event.  With anything else in
 * front, the hook lets everything through.
 */
static HHOOK g_kbhook;
enum { HOTKEY_GUEST_WIN_L = 0x10000 };
static Uint32 g_hotkey_ev = (Uint32)-1;

static bool key_down(int vk)
{
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static bool hook_mods()
{
    switch (g_state.opts.grab_mod) {
    case QIMGUI_GRAB_LSHIFT_LCTRL_LALT:
        return key_down(VK_LSHIFT) && key_down(VK_LCONTROL) && key_down(VK_LMENU);
    case QIMGUI_GRAB_RCTRL:
        return key_down(VK_RCONTROL) && !key_down(VK_SHIFT);
    default:
        return key_down(VK_LCONTROL) && key_down(VK_LMENU) && !key_down(VK_SHIFT);
    }
}

static int hook_scancode(DWORD vk)
{
    switch (vk) {
    case 'G': return SDL_SCANCODE_G;
    case 'F': return SDL_SCANCODE_F;
    case 'M': return SDL_SCANCODE_M;
    case 'D': return SDL_SCANCODE_D;
    case VK_INSERT: return SDL_SCANCODE_INSERT;
    default:
        if (vk >= '1' && vk <= '9') {
            return SDL_SCANCODE_1 + (int)(vk - '1');
        }
        return 0;
    }
}

static bool ours_in_front()
{
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    char cls[32];

    if (!fg) {
        return false;
    }
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId() &&
           GetClassNameA(fg, cls, sizeof cls) && strcmp(cls, "SDL_app") == 0;
}

static LRESULT CALLBACK kb_hook(int code, WPARAM wp, LPARAM lp)
{
    static DWORD held;      /* a hotkey key taken here, until it is let go */

    if (code == HC_ACTION) {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
        bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;

        if (held && k->vkCode == held) {
            if (!down) {
                held = 0;
            }
            return 1;       /* its auto-repeat and its release */
        }
        /* win+shift+L: the guest's win+L (the host keeps win+L, and its
         * lock screen comes before any program sees the key) */
        if (down && k->vkCode == 'L' && g_state.kb_target >= 0 && ours_in_front() &&
            (key_down(VK_LWIN) || key_down(VK_RWIN)) && key_down(VK_SHIFT)) {
            SDL_Event e = {};
            e.type = g_hotkey_ev;
            e.user.code = HOTKEY_GUEST_WIN_L;
            SDL_PushEvent(&e);
            held = k->vkCode;
            return 1;
        }
        if (down && ours_in_front()) {
            int sc = hook_scancode(k->vkCode);
            if (sc && hook_mods()) {
                SDL_Event e = {};
                e.type = g_hotkey_ev;
                e.user.code = sc;
                SDL_PushEvent(&e);
                held = k->vkCode;
                return 1;
            }
        }
    }
    return CallNextHookEx(g_kbhook, code, wp, lp);
}

static void hook_install()
{
    g_hotkey_ev = SDL_RegisterEvents(1);
    if (g_hotkey_ev != (Uint32)-1) {
        g_kbhook = SetWindowsHookExW(WH_KEYBOARD_LL, kb_hook,
                                     GetModuleHandleW(nullptr), 0);
    }
}

#endif

/* SDL gives window coordinates; the targets are in desktop ones */
static ImVec2 to_desktop(uint32_t window_id, int x, int y)
{
    SDL_Window *w = SDL_GetWindowFromID(window_id);
    int wx = 0, wy = 0;

    if (w) {
        SDL_GetWindowPosition(w, &wx, &wy);
    }
    return ImVec2((float)(wx + x), (float)(wy + y));
}

static bool map_abs(const Target &t, ImVec2 m, int *gx, int *gy)
{
    if (t.con < 0) {
        return false;
    }
    View &v = g_state.views[t.con];
    float w = t.b.x - t.a.x, h = t.b.y - t.a.y;

    if (v.w <= 0 || w <= 0 || h <= 0) {
        return false;
    }
    *gx = std::clamp((int)((m.x - t.a.x) * v.w / w), 0, v.w - 1);
    *gy = std::clamp((int)((m.y - t.a.y) * v.h / h), 0, v.h - 1);
    return m.x >= t.a.x && m.y >= t.a.y && m.x < t.b.x && m.y < t.b.y;
}

static int sdl_button(uint8_t b)
{
    switch (b) {
    case SDL_BUTTON_LEFT:   return QIMGUI_BTN_LEFT;
    case SDL_BUTTON_MIDDLE: return QIMGUI_BTN_MIDDLE;
    case SDL_BUTTON_RIGHT:  return QIMGUI_BTN_RIGHT;
    case SDL_BUTTON_X1:     return QIMGUI_BTN_SIDE;
    case SDL_BUTTON_X2:     return QIMGUI_BTN_EXTRA;
    default:                return -1;
    }
}

static void wheel(int con, int b)
{
    qimgui_mouse_button(con, b, true);
    qimgui_mouse_sync();
    qimgui_mouse_button(con, b, false);
    qimgui_mouse_sync();
}

static void hide_tool_windows(bool hide);
static void raise_tool_windows();

/* Metal (macOS 14+): frames come from the display's refresh (see
 * render-metal.h); g_pace_ev is the SDL event that wakes the loop for one */
static bool g_paced;
static Uint32 g_pace_ev = (Uint32)-1;
#ifdef QIMGUI_METAL
static void pace_wake(void)
{
    SDL_Event e = {};
    e.type = g_pace_ev;
    SDL_PushEvent(&e);
}
#endif

static void handle_event(const SDL_Event &ev)
{
    State &s = g_state;
    ImGuiIO &io = ImGui::GetIO();
    bool to_imgui = true;
    bool main_win = false;

#ifdef _WIN32
    if (g_hotkey_ev != (Uint32)-1 && ev.type == g_hotkey_ev) {
        int target = s.grabbed ? s.grab_con : s.kb_target;
        if (target >= 0) {
            qimgui_release_keys(target);    /* shift and win, as held */
        }
        if (ev.user.code == HOTKEY_GUEST_WIN_L) {
            qimgui_send_combo("meta_l-l");
        } else {
            hotkey((SDL_Scancode)ev.user.code);
        }
        return;
    }
#endif
    if (ev.type == SDL_WINDOWEVENT) {
        main_win = ev.window.windowID == SDL_GetWindowID(s.win);
    }
    if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
        update_key_target(ev.key.windowID);
    } else if (ev.type == SDL_TEXTINPUT) {
        update_key_target(ev.text.windowID);
    }
    if (s.grabbed && (ev.type == SDL_MOUSEMOTION ||
                      ev.type == SDL_MOUSEBUTTONDOWN ||
                      ev.type == SDL_MOUSEBUTTONUP ||
                      ev.type == SDL_MOUSEWHEEL ||
                      ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP ||
                      ev.type == SDL_TEXTINPUT)) {
        to_imgui = false;
    }
    /* while the guest has the keyboard, ImGui does not see the keys */
    if (s.kb_target >= 0 && !io.WantTextInput &&
        (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP ||
         ev.type == SDL_TEXTINPUT)) {
        to_imgui = false;
    }
    if (to_imgui) {
        ImGui_ImplSDL2_ProcessEvent(&ev);
    }

    switch (ev.type) {
    case SDL_DROPFILE:
        if (ev.drop.file) {
            open_attach_prompt(ev.drop.file);
            SDL_free(ev.drop.file);
        }
        break;

    case SDL_QUIT:
        if (qimgui_window_close_allowed()) {
            qimgui_vm_quit();
        }
        break;

    case SDL_WINDOWEVENT:
        if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
            if (s.grabbed && !s.fullscreen) {
                set_grab(false, 0);
            }
            release_buttons();
            if (s.kb_target >= 0) {
                qimgui_release_keys(s.kb_target);
            }
        }
        if (!main_win) {
            break;      /* the rest is the backend's, for its viewports */
        }
        switch (ev.window.event) {
        case SDL_WINDOWEVENT_FOCUS_GAINED:
            raise_tool_windows();
            break;
        case SDL_WINDOWEVENT_CLOSE:
            if (qimgui_window_close_allowed()) {
                qimgui_vm_quit();
            }
            break;
        case SDL_WINDOWEVENT_MINIMIZED:
            s.minimized = true;
            hide_tool_windows(true);
            qimgui_set_refresh_ms(100);
            break;
        case SDL_WINDOWEVENT_RESTORED:
        case SDL_WINDOWEVENT_SHOWN:
        case SDL_WINDOWEVENT_EXPOSED:
            if (s.minimized) {
                s.minimized = false;
                hide_tool_windows(false);
                qimgui_set_refresh_ms(16);
            }
            break;
        case SDL_WINDOWEVENT_MAXIMIZED:
            s.user_resized = true;
            break;
        case SDL_WINDOWEVENT_RESIZED:
            if (ev.window.data1 != s.expect_w || ev.window.data2 != s.expect_h) {
                s.user_resized = true;
                if (!(SDL_GetWindowFlags(s.win) &
                      (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN)) &&
                    !s.fullscreen) {
                    s.user_sized = true;
                }
            }
            break;
        case SDL_WINDOWEVENT_DISPLAY_CHANGED:
            if (s.opts.scale <= 0 && s.set.ui_scale <= 0) {
                apply_scale();
            }
            break;
        }
        break;

    case SDL_KEYDOWN:
    case SDL_KEYUP: {
        bool down = ev.type == SDL_KEYDOWN;
        int target = s.grabbed ? s.grab_con : s.kb_target;

        if (down && !ev.key.repeat && mods_held((SDL_Keymod)ev.key.keysym.mod) &&
            hotkey(ev.key.keysym.scancode)) {
            if (target >= 0) {
                qimgui_release_keys(target);
            }
            break;
        }
        /*
         * Print Screen is the host's (its screenshot tools, ShareX's
         * ctrl+prtscr, alt+prtscr) unless shift is held, as with the
         * hotkeys: Windows takes such a chord on the press but still sends
         * the release, which SDL turns into a whole press, and in DOS
         * ctrl+prtscr turns printer echo on.
         */
        if (ev.key.keysym.scancode == SDL_SCANCODE_PRINTSCREEN &&
            !(ev.key.keysym.mod & KMOD_SHIFT)) {
            break;
        }
        if (target >= 0 && (s.grabbed || !io.WantTextInput)) {
            qimgui_key(target, ev.key.keysym.scancode, down);
        }
        break;
    }

    case SDL_TEXTINPUT: {
        int target = s.grabbed ? s.grab_con : s.kb_target;
        if (target >= 0 && !qimgui_console_is_graphic(target) &&
            (s.grabbed || !io.WantTextInput)) {
            qimgui_text(target, ev.text.text);
        }
        break;
    }

    case SDL_MOUSEMOTION:
        if (s.grabbed) {
            qimgui_mouse_rel(s.grab_con, ev.motion.xrel, ev.motion.yrel);
            qimgui_mouse_sync();
        } else if (s.hover.con >= 0 && qimgui_mouse_absolute(s.hover.con)) {
            int gx, gy;
            ImVec2 m = to_desktop(ev.motion.windowID, ev.motion.x, ev.motion.y);
            if (map_abs(s.hover, m, &gx, &gy) || s.buttons_con == s.hover.con) {
                qimgui_mouse_abs(s.hover.con, gx, gy);
                qimgui_mouse_sync();
            }
        }
        break;

    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP: {
        bool down = ev.type == SDL_MOUSEBUTTONDOWN;
        int b = sdl_button(ev.button.button);

        if (b < 0) {
            break;
        }
        if (s.grabbed) {
            qimgui_mouse_button(s.grab_con, b, down);
            qimgui_mouse_sync();
            break;
        }
        if (!down) {
            if (s.buttons_con >= 0 && (s.buttons_down & (1u << b))) {
                qimgui_mouse_button(s.buttons_con, b, false);
                qimgui_mouse_sync();
                s.buttons_down &= ~(1u << b);
            }
            break;
        }
        if (s.hover.con < 0) {
            break;
        }
        if (qimgui_mouse_absolute(s.hover.con)) {
            int gx, gy;
            map_abs(s.hover, to_desktop(ev.button.windowID, ev.button.x,
                                        ev.button.y), &gx, &gy);
            qimgui_mouse_abs(s.hover.con, gx, gy);
            qimgui_mouse_button(s.hover.con, b, true);
            qimgui_mouse_sync();
            s.buttons_con = s.hover.con;
            s.buttons_down |= 1u << b;
        } else if (qimgui_console_is_graphic(s.hover.con)) {
            set_grab(true, s.hover.con);
        }
        break;
    }

    case SDL_MOUSEWHEEL: {
        int con = s.grabbed ? s.grab_con
                : (s.hover.con >= 0 && qimgui_mouse_absolute(s.hover.con))
                  ? s.hover.con : -1;
        if (con < 0) {
            break;
        }
        if (ev.wheel.y) {
            wheel(con, ev.wheel.y > 0 ? QIMGUI_BTN_WHEEL_UP : QIMGUI_BTN_WHEEL_DOWN);
        }
        if (ev.wheel.x) {
            wheel(con, ev.wheel.x > 0 ? QIMGUI_BTN_WHEEL_RIGHT : QIMGUI_BTN_WHEEL_LEFT);
        }
        break;
    }
    }
}

/* ------------------------------------------------------------------ */
/* Layout                                                             */

static float menubar_height()
{
    return std::round(S(px::body) + S(7) * 2);
}

static void size_window(int w, int h)
{
    State &s = g_state;
    SDL_Rect r;
    int ww = w, wh = h;
    if (s.chrome) {
        wh += (int)((indicators_in_toolbar() ? 0 : menubar_height()) +
                    statusbar_height() +
                    (s.set.toolbar ? toolbar_height() : 0));
    }
    if (SDL_GetDisplayUsableBounds(std::max(0, SDL_GetWindowDisplayIndex(s.win)),
                                   &r) == 0) {
        ww = std::min(ww, r.w - 16);
        wh = std::min(wh, r.h - 48);
    }
    s.expect_w = ww;
    s.expect_h = wh;
    SDL_SetWindowSize(s.win, ww, wh);
}

/*
 * A guest mode change.  By default the window works like SDL's: it grows
 * to the largest mode seen and stays there, and a smaller mode is drawn
 * 1:1 in the middle of it instead of being blown up.  With "resize the
 * window to each guest mode" it follows every mode, down as well as up.
 * Either way a window the user has sized, maximised or made full screen
 * is left alone.
 */
static void fit_window(int w, int h)
{
    State &s = g_state;
    uint32_t flags = SDL_GetWindowFlags(s.win);

    h = shown_height(w, h);
    if (s.fullscreen || (flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN))) {
        return;
    }
    if (s.set.follow_guest) {
        if (!s.user_resized) {
            size_window(w, h);
        }
        return;
    }
    bool grew = w > s.big_w || h > s.big_h;
    s.big_w = std::max(s.big_w, w);
    s.big_h = std::max(s.big_h, h);
    if (!s.user_sized && (grew || !s.user_resized)) {
        size_window(s.big_w, s.big_h);
    }
}

/* the status bar's mode, clicked: the window back to the size that
 * shows the mode 1:1 */
void snap_one_to_one()
{
    State &s = g_state;
    View &v = s.views[s.active];

    if (s.fullscreen || v.w <= 0 || v.detached) {
        return;
    }
    if (SDL_GetWindowFlags(s.win) & SDL_WINDOW_MAXIMIZED) {
        SDL_RestoreWindow(s.win);
    }
    s.user_resized = s.user_sized = false;
    s.big_w = v.w;
    s.big_h = v.h;
    size_window(v.w, shown_height(v.w, v.h));
}

/* after the sizing setting changes: start over from the current mode */
void refit_window()
{
    State &s = g_state;
    View &v = s.views[s.active];

    s.user_resized = s.user_sized = false;
    s.big_w = s.big_h = 0;
    if (v.w > 0 && !v.detached) {
        fit_window(v.w, v.h);
    }
}

/* whether "fit" and "integer" may draw a mode bigger than it is: not
 * while the window is only the size SDL's would be */
bool may_upscale()
{
    State &s = g_state;
    uint32_t flags = SDL_GetWindowFlags(s.win);

    return s.set.follow_guest || s.user_sized || s.fullscreen ||
           (flags & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN));
}

static void hover_console(ImGuiViewport *vp, int con, ImVec2 sa, ImVec2 sb,
                          float k)
{
    State &s = g_state;
    ImGuiIO &io = ImGui::GetIO();
    View &v = s.views[con];
    ImVec2 mp = io.MousePos;
    QImguiCursor cur;

    if (s.grabbed || mp.x < sa.x || mp.y < sa.y || mp.x >= sb.x || mp.y >= sb.y) {
        return;
    }
    s.hover.con = con;
    s.hover.a = sa;
    s.hover.b = sb;
    if (!qimgui_mouse_absolute(con) || s.opts.show_cursor) {
        return;
    }
    ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    if (qimgui_console_cursor(con, &cur) && cur.visible && v.cur_tex) {
        ImGuiPlatformIO &pio = ImGui::GetPlatformIO();
        ImDrawList *fg = ImGui::GetForegroundDrawList(vp);
        ImVec2 p(mp.x - cur.hot_x * k, mp.y - cur.hot_y * k);
        if (pio.DrawCallback_SetSamplerNearest) {
            add_callback(fg, pio.DrawCallback_SetSamplerNearest);
        }
        fg->AddImage((ImTextureID)(intptr_t)v.cur_tex, p,
                     ImVec2(p.x + v.cur_w * k, p.y + v.cur_h * k));
        add_callback(fg, pio.DrawCallback_ResetRenderState);
    }
}

static void draw_screen_area()
{
    State &s = g_state;
    ImGuiIO &io = ImGui::GetIO();
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImDrawList *bg = ImGui::GetBackgroundDrawList(vp);
    ImVec2 aa = vp->WorkPos, ab(vp->WorkPos.x + vp->WorkSize.x,
                                 vp->WorkPos.y + vp->WorkSize.y);
    View &v = s.views[s.active];
    ImVec2 sa, sb;
    bool scaled;

    if (!s.chrome || s.fullscreen) {
        aa = vp->Pos;
        ab = ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y);
    }
    if (v.detached) {
        std::string msg = console_label(s.active) + " is in its own window";
        graph_paper(bg, aa, ab);
        ImVec2 ts = text_size(CURSIVE, S(px::empty), msg.c_str());
        text_at(bg, CURSIVE, S(px::empty),
                ImVec2((aa.x + ab.x - ts.x) * 0.5f, (aa.y + ab.y - ts.y) * 0.5f),
                ink_soft, msg.c_str());
        return;
    }

    int gw = v.w > 0 ? v.w : 640, gh = v.h > 0 ? v.h : 480;
    place(gw, gh, aa, ab, &sa, &sb, &scaled);

    /* paper only where the screen does not reach */
    if (sb.x - sa.x < ab.x - aa.x - 1 || sb.y - sa.y < ab.y - aa.y - 1) {
        graph_paper(bg, aa, ab);
        if (s.chrome && !s.fullscreen) {
            float m = std::round(S(2));
            hard_box(bg, ImVec2(sa.x - m, sa.y - m), ImVec2(sb.x + m, sb.y + m),
                     IM_COL32(0, 0, 0, 255), 0, std::round(S(3)));
        }
    } else {
        bg->AddRectFilled(aa, ab, IM_COL32(0, 0, 0, 255));
    }
    draw_console(bg, s.active, sa, sb,
                 s.set.smooth && s.set.zoom != ZOOM_INTEGER && scaled);

    /* ask a resizable guest (virtio-gpu, ...) for a mode that fits */
    if (s.set.zoom == ZOOM_FIT || s.set.zoom == ZOOM_STRETCH) {
        static int last_w, last_h;
        int uw = (int)(ab.x - aa.x), uh = (int)(ab.y - aa.y);
        if (uw != last_w || uh != last_h) {
            last_w = uw;
            last_h = uh;
            qimgui_console_set_ui_size(s.active, uw, uh);
        }
    }
    if (!io.WantCaptureMouse) {
        hover_console(vp, s.active, sa, sb, (sb.x - sa.x) / gw);
    }
}

/* a detached console: an OS window holding the console and nothing else */
static void draw_detached(int con)
{
    State &s = g_state;
    View &v = s.views[con];
    ImGuiWindowClass wc;
    bool open = true;
    std::string title = console_label(con);
    const char *name = s.mach.vm_name ? s.mach.vm_name : s.mach.machine;
    int w = v.w > 0 ? v.w : 640, h = v.h > 0 ? v.h : 480;

    title += std::string(" \xc2\xb7 ") + name + "###detached" + std::to_string(con);
    wc.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoAutoMerge;
    ImGui::SetNextWindowClass(&wc);
    /* sized to the guest's mode whenever the mode changes */
    if (v.det_w != w || v.det_h != h) {
        ImGuiViewport *vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowSize(ImVec2((float)w, (float)shown_height(w, h)));
        if (v.det_w == 0) {
            ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x + S(24), vp->Pos.y),
                                    ImGuiCond_FirstUseEver);
        }
        v.det_w = w;
        v.det_h = h;
    }
    ImGui::SetNextWindowSizeConstraints(ImVec2(160, 120), ImVec2(FLT_MAX, FLT_MAX));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 255));
    if (ImGui::Begin(title.c_str(), &open,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse |
                     ImGuiWindowFlags_NoCollapse)) {
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImVec2 avail = ImGui::GetContentRegionAvail();
        ImVec2 sa, sb;
        bool scaled;

        ImGui::InvisibleButton("##screen", avail);
        place(w, h, p, ImVec2(p.x + avail.x, p.y + avail.y), &sa, &sb, &scaled);
        draw_console(ImGui::GetWindowDrawList(), con, sa, sb,
                     s.set.smooth && s.set.zoom != ZOOM_INTEGER && scaled);
        if (ImGui::IsItemHovered()) {
            hover_console(ImGui::GetWindowViewport(), con, sa, sb, (sb.x - sa.x) / w);
        }
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
    if (!open) {
        set_detached(con, false);   /* its window was closed: put it back */
    }
}

static void draw_toasts()
{
    State &s = g_state;
    ImGuiViewport *vp = ImGui::GetMainViewport();
    ImDrawList *dl = ImGui::GetForegroundDrawList(vp);
    double now = ImGui::GetTime();
    float y = vp->WorkPos.y + vp->WorkSize.y - S(14);
    float wrap = std::round(S(380));

    s.toasts.erase(std::remove_if(s.toasts.begin(), s.toasts.end(),
                                  [now](const Toast &t) { return t.until < now; }),
                   s.toasts.end());
    for (auto it = s.toasts.rbegin(); it != s.toasts.rend(); ++it) {
        ImFont *f = font(SANS);
        float fs = S(px::body);
        ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, wrap, it->text.c_str());
        ImVec2 pad(std::round(S(12)), std::round(S(7)));
        ImVec2 b(vp->WorkPos.x + vp->WorkSize.x - S(16), y);
        ImVec2 a(b.x - ts.x - 2 * pad.x, b.y - ts.y - 2 * pad.y);

        hard_box(dl, a, b, it->ok ? aqua : error_bg, std::round(S(8)),
                 std::round(S(2)));
        dl->AddText(f, fs, ImVec2(a.x + pad.x, a.y + pad.y),
                    it->ok ? ok_ink : error_ink, it->text.c_str(), nullptr, wrap);
        y = a.y - S(8);
    }
}

/* ------------------------------------------------------------------ */
/* The frame                                                          */

/*
 * Panels, menus and tooltips are OS windows of their own.  On Windows the
 * main window becomes their owner, which is what makes them tool windows
 * of it: minimising the main window hides them, restoring or focusing it
 * brings them back above it.  The detached consoles are left alone: they
 * are top-level windows with task bar buttons, for window capture.
 */
bool main_frame(ImVec2 *a, ImVec2 *b)
{
    State &s = g_state;
#ifdef _WIN32
    HWND h = (HWND)ImGui::GetMainViewport()->PlatformHandleRaw;
    RECT r;
    if (h && (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS,
                                              &r, sizeof r)) ||
              GetWindowRect(h, &r))) {
        *a = ImVec2((float)r.left, (float)r.top);
        *b = ImVec2((float)r.right, (float)r.bottom);
        return true;
    }
#endif
    if (!s.win) {
        return false;
    }
    int x, y, w, h2, t = 0, l = 0, bt = 0, rr = 0;
    SDL_GetWindowPosition(s.win, &x, &y);
    SDL_GetWindowSize(s.win, &w, &h2);
    SDL_GetWindowBordersSize(s.win, &t, &l, &bt, &rr);
#ifdef __APPLE__
    /* SDL has no border sizes here: the title bar is all there is */
    t = (int)std::round(qimgui_mac_title_height(
        ImGui::GetMainViewport()->PlatformHandleRaw));
#endif
    *a = ImVec2((float)(x - l), (float)(y - t));
    *b = ImVec2((float)(x + w + rr), (float)(y + h2 + bt));
    return true;
}

#ifdef _WIN32
/*
 * While the user drags or sizes the main window, Windows runs its own
 * loop and QEMU draws nothing, so snapped tool windows are moved from the
 * main window's own messages instead, as it goes.
 */
static WNDPROC g_main_proc;

static void follow_main_window()
{
    HWND mh = (HWND)ImGui::GetMainViewport()->PlatformHandleRaw;
    POINT origin = { 0, 0 };
    if (mh) {
        ClientToScreen(mh, &origin);
    }
    for (ImGuiViewport *vp : ImGui::GetPlatformIO().Viewports) {
        ImGuiViewportP *vpp = (ImGuiViewportP *)vp;
        HWND h = (HWND)vp->PlatformHandleRaw;
        ImVec2 p;
        if (!h || !vpp->Window || vp == ImGui::GetMainViewport()) {
            continue;
        }
        if (!(strstr(vpp->Window->Name, "###tool-") &&
              tool_snap_pos(vpp->Window->Name, &p)) &&
            !pinned_pos(vpp->Window->Name, (float)origin.x, (float)origin.y, &p)) {
            continue;
        }
        SetWindowPos(h, nullptr, (int)p.x, (int)p.y, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        vp->Pos = p;
    }
}

static bool g_sizing;           /* the user is dragging an edge */

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    enum { MODAL_TIMER = 0x51e1 };

    if (msg == WM_SIZING) {
        /* the user is sizing it: it is theirs from now on */
        g_sizing = true;
        g_state.user_resized = g_state.user_sized = true;
    } else if (msg == WM_ENTERSIZEMOVE) {
        /* Windows has the UI thread in its own move/size loop now: keep
         * drawing from its timer messages so the guest's picture stays
         * live (the guest itself runs on regardless, on QEMU's thread) */
        SetTimer(h, MODAL_TIMER, 16, nullptr);
    } else if (msg == WM_EXITSIZEMOVE) {
        g_sizing = false;
        KillTimer(h, MODAL_TIMER);
    } else if (msg == WM_TIMER && wp == MODAL_TIMER) {
        ::qimgui_draw_frame();
        return 0;
    }
    LRESULT r = CallWindowProcW(g_main_proc, h, msg, wp, lp);
    if (msg == WM_SIZE && g_sizing && ImGui::GetCurrentContext() && wp != SIZE_MINIMIZED) {
        ::qimgui_draw_frame();
    }
    if (msg == WM_WINDOWPOSCHANGED && ImGui::GetCurrentContext()) {
        const WINDOWPOS *p = (const WINDOWPOS *)lp;
        if (!(p->flags & SWP_NOMOVE) || !(p->flags & SWP_NOSIZE)) {
            follow_main_window();
        }
    }
    return r;
}

static void hook_main_window()
{
    HWND h = (HWND)ImGui::GetMainViewport()->PlatformHandleRaw;
    if (h && !g_main_proc) {
        g_main_proc = (WNDPROC)SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)main_proc);
    }
}
#endif

/* the tool windows are not owned, so they are hidden and shown with the
 * main window by hand */
static void hide_tool_windows(bool hide)
{
    for (ImGuiViewport *vp : ImGui::GetPlatformIO().Viewports) {
        ImGuiViewportP *vpp = (ImGuiViewportP *)vp;
        if (!vpp->Window || !strstr(vpp->Window->Name, "###tool-")) {
            continue;
        }
#ifdef _WIN32
        if (HWND h = (HWND)vp->PlatformHandleRaw) {
            ShowWindow(h, hide ? SW_HIDE : SW_SHOWNOACTIVATE);
        }
#else
        if (SDL_Window *w = SDL_GetWindowFromID((Uint32)(intptr_t)vp->PlatformHandle)) {
            if (hide) {
                SDL_HideWindow(w);
            } else {
                SDL_ShowWindow(w);
            }
        }
#endif
    }
}

/* the main window came to the front: bring the tool windows up with it,
 * just under it, so they come over other programs' windows but the main
 * window still covers them where they overlap it */
static void raise_tool_windows()
{
#ifdef _WIN32
    HWND main = (HWND)ImGui::GetMainViewport()->PlatformHandleRaw;
    if (!main) {
        return;
    }
    for (ImGuiViewport *vp : ImGui::GetPlatformIO().Viewports) {
        ImGuiViewportP *vpp = (ImGuiViewportP *)vp;
        HWND h = (HWND)vp->PlatformHandleRaw;
        if (h && vpp->Window && strstr(vpp->Window->Name, "###tool-")) {
            SetWindowPos(h, main, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    }
#endif
}

bool rides_main(const char *name, ImVec2 rel, ImVec2 *abs)
{
    ImGuiViewport *mv = ImGui::GetMainViewport();

    *abs = ImVec2(mv->Pos.x + rel.x, mv->Pos.y + rel.y);
#ifdef __APPLE__
    void *main = mv->PlatformHandleRaw;
    ImGuiWindow *w = ImGui::FindWindowByName(name);
    float x, y, dx, dy;

    /* from where the main window is now, not where SDL last heard it was */
    if (qimgui_mac_content_origin(main, &x, &y)) {
        *abs = ImVec2(x + rel.x, y + rel.y);
    }
    /* a child is moved with the main window by the window server; moving
     * it again from here, a frame late, is what makes it jitter */
    if (w && w->Viewport && w->Viewport != mv &&
        qimgui_mac_child_offset(main, w->Viewport->PlatformHandleRaw, &dx, &dy) &&
        std::fabs(dx - rel.x) < 0.5f && std::fabs(dy - rel.y) < 0.5f) {
        return true;
    }
#endif
    return false;
}

#ifdef __APPLE__
static void (*g_destroy_window)(ImGuiViewport *);

/* a child window is taken off its parent before SDL closes it */
static void destroy_window_mac(ImGuiViewport *vp)
{
    qimgui_mac_set_child(ImGui::GetMainViewport()->PlatformHandleRaw,
                         vp->PlatformHandleRaw, false);
    g_destroy_window(vp);
}
#endif

static void own_platform_windows()
{
#ifdef __APPLE__
    /*
     * Child windows of the main window stand in for Windows' owned windows
     * and for its moving snapped tool windows from the move loop: panels,
     * menus, tooltips and pinned popups are children, so they stay above
     * it; a tool window is one while it is snapped, so it moves with it.
     * The detached consoles are windows of their own.
     */
    void *main = ImGui::GetMainViewport()->PlatformHandleRaw;
    for (ImGuiViewport *vp : ImGui::GetPlatformIO().Viewports) {
        ImGuiViewportP *vpp = (ImGuiViewportP *)vp;
        ImVec2 p;
        bool child;

        if (vp == ImGui::GetMainViewport() || !vp->PlatformHandleRaw ||
            !vpp->Window) {
            continue;
        }
        if (strstr(vpp->Window->Name, "###detached")) {
            child = false;
        } else if (strstr(vpp->Window->Name, "###tool-")) {
            child = tool_snap_pos(vpp->Window->Name, &p);
        } else {
            child = true;
        }
        qimgui_mac_set_child(main, vp->PlatformHandleRaw, child);
    }
#endif
#ifdef _WIN32
    ImGuiPlatformIO &pio = ImGui::GetPlatformIO();
    HWND owner = (HWND)ImGui::GetMainViewport()->PlatformHandleRaw;

    if (!owner) {
        return;
    }
    for (ImGuiViewport *vp : pio.Viewports) {
        ImGuiViewportP *vpp = (ImGuiViewportP *)vp;
        HWND hwnd = (HWND)vp->PlatformHandleRaw;

        if (vp == ImGui::GetMainViewport() || !hwnd || !vpp->Window) {
            continue;
        }
        if (strstr(vpp->Window->Name, "###detached") ||
            strstr(vpp->Window->Name, "###tool-")) {
            continue;
        }
        if ((HWND)GetWindowLongPtrW(hwnd, GWLP_HWNDPARENT) != owner) {
            SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, (LONG_PTR)owner);
        }
    }
#endif
}

static void update_title()
{
    State &s = g_state;
    double now = ImGui::GetTime();
    char buf[256];

    if (now - s.title_t < 0.5) {
        return;
    }
    s.title_t = now;
    const char *name = s.mach.vm_name ? s.mach.vm_name : s.mach.machine;
    snprintf(buf, sizeof(buf), "%s \xc2\xb7 qemu%s%s", name,
             qimgui_vm_running() ? "" : " (paused)",
             s.grabbed ? " \xe2\x80\x94 mouse grabbed" : "");
    SDL_SetWindowTitle(s.win, buf);
}

static void update_activity()
{
    State &s = g_state;
    double now = ImGui::GetTime();
    uint64_t rd, wr;

    qimgui_block_ops(&rd, &wr);
    if (rd != s.rd || wr != s.wr) {
        s.rd = rd;
        s.wr = wr;
        s.disk_t = now;
    }
    s.leds = qimgui_kbd_leds();
    {
        /*
         * TCG's virtual clock follows the host's, so clock against clock
         * always read 100%. How much of the time the vCPUs are not idle
         * says how hard the guest is being pushed instead.
         */
        int64_t ci, cr;
        int n;

        qimgui_cpu_idle(&ci, &cr, &n);
        if (s.clk_real == 0 || !qimgui_vm_running()) {
            s.clk_idle = ci;
            s.clk_real = cr;
            s.busy = -1;
        } else if (cr - s.clk_real >= 500000000) {
            float idle = (float)(ci - s.clk_idle) / ((float)(cr - s.clk_real) * n);
            float now_busy = 100.0f * (1.0f - std::min(1.0f, std::max(0.0f, idle)));

            s.busy = s.busy < 0 ? now_busy : s.busy * 0.5f + now_busy * 0.5f;
            s.clk_idle = ci;
            s.clk_real = cr;
        }
    }
    if (now - s.dev_poll > 0.1) {
        update_devices();
        s.dev_poll = now;
    }
    for (int i = 0; i < (int)s.views.size(); i++) {
        View &v = s.views[i];
        if (now - v.upd_t >= 1.0) {
            v.fps = (float)((v.frames - v.upd_mark) / (now - v.upd_t));
            v.upd_mark = v.frames;
            v.upd_t = now;
        }
    }
}

} /* namespace qimgui */

using namespace qimgui;

extern "C" bool qimgui_ui_init(const QImguiOptions *o)
{
    State &s = st();
    char *base;

    s.opts = *o;
    if (o->font_dir) {
        s.font_dir = o->font_dir;
    }
    s.config_dir = o->config_dir ? o->config_dir : ".";
    if (o->icon_bmp) {
        s.icon = o->icon_bmp;
    }
    s.chrome = o->show_menubar;
    ini_path = u8s(u8p(s.config_dir) / "imgui.ini");
    settings_path = u8s(u8p(s.config_dir) / "imgui-settings.txt");
    {
        std::error_code ec;
        if (!fs::exists(u8p(settings_path), ec)) {
            s.set.reduce_motion = os_reduce_motion();
        }
    }
    load_settings();
    /* before the guest runs, so the first code is seen (BQL held here) */
    qimgui_post_card_set(s.set.post_card);

    SDL_SetMainReady();
#ifdef SDL_HINT_WINDOWS_DPI_AWARENESS
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
#endif
#ifdef SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
#endif
    SDL_SetHint(SDL_HINT_GRAB_KEYBOARD, "1");
#ifdef SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED
    SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0");
#endif
    SDL_SetHint(SDL_HINT_WINDOWS_NO_CLOSE_ON_ALT_F4, "1");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    /* the detached windows must not end QEMU when they are closed */
#ifdef SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");
#endif
#ifdef SDL_HINT_IME_SHOW_UI
    SDL_SetHint(SDL_HINT_IME_SHOW_UI, "1");
#endif
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "imgui: SDL video: %s\n", SDL_GetError());
        return false;
    }
    SDL_EnableScreenSaver();

    base = SDL_GetBasePath();
    if (base) {
        s.exe_dir = base;
        while (!s.exe_dir.empty() &&
               (s.exe_dir.back() == '/' || s.exe_dir.back() == '\\')) {
            s.exe_dir.pop_back();
        }
        SDL_free(base);
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);

    auto make_window = [&](Uint32 api) {
        return SDL_CreateWindow("qemu", SDL_WINDOWPOS_CENTERED,
                                SDL_WINDOWPOS_CENTERED, 640, 480,
                                api | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN
#ifdef __APPLE__
                                /* a Retina drawable, not a 1x one blown up */
                                | SDL_WINDOW_ALLOW_HIGHDPI
#endif
                                );
    };
#ifdef QIMGUI_METAL
    /* macOS: Metal on 14+ with a device (QEMU_IMGUI_RENDERER=gl, or older: GL) */
    if (qimgui_metal_wanted()) {
        s.win = make_window(SDL_WINDOW_METAL);
        s.metal = s.win && qimgui_metal_create(s.win);
        if (!s.metal) {
            fprintf(stderr, "imgui: Metal: %s; using OpenGL\n",
                    s.win ? "no layer" : SDL_GetError());
            if (s.win) {
                SDL_DestroyWindow(s.win);
                s.win = nullptr;
            }
        }
    }
#endif
    if (!s.win) {
        s.win = make_window(SDL_WINDOW_OPENGL);
    }
    if (!s.win) {
        fprintf(stderr, "imgui: window: %s\n", SDL_GetError());
        return false;
    }
#ifdef _WIN32
    hook_install();
#endif
    if (!s.metal) {
        s.gl = SDL_GL_CreateContext(s.win);
    s.glsl = "#version 330 core";
    if (!s.gl) {
        /* an older driver: a 3.0 context with GLSL 1.30 */
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, 0);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        s.gl = SDL_GL_CreateContext(s.win);
        s.glsl = "#version 130";
    }
    if (!s.gl) {
        fprintf(stderr, "imgui: OpenGL 3: %s\n", SDL_GetError());
        return false;
    }
    SDL_GL_MakeCurrent(s.win, s.gl);
    SDL_GL_SetSwapInterval(0);
    {
        const char *r = (const char *)glGetString(GL_RENDERER);
        const char *ver = (const char *)glGetString(GL_VERSION);
        s.renderer = std::string("OpenGL ") + (ver ? ver : "") +
                     (r ? std::string(", ") + r : std::string());
    }
    }
#ifdef QIMGUI_METAL
    else {
        s.renderer = std::string("Metal, ") + qimgui_metal_device_name();
    }
#endif

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    {
        ImGuiIO &io = ImGui::GetIO();
        std::error_code ec;
        fs::create_directories(u8p(s.config_dir), ec);
        io.IniFilename = ini_path.c_str();
        io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
        io.ConfigViewportsNoDecoration = false;   /* OS title bars       */
        io.ConfigViewportsNoTaskBarIcon = false;  /* findable for capture */
        io.ConfigWindowsMoveFromTitleBarOnly = false;
        io.ConfigInputTextCursorBlink = true;
    }
    set_ricky_mode(s.set.ricky);
    s.font_report = load_fonts(s.font_dir.empty() ? nullptr : s.font_dir.c_str(),
                               s.exe_dir.c_str(), s.set.ricky);
    apply_scale();
#ifdef QIMGUI_METAL
    if (s.metal) {
        ImGui_ImplSDL2_InitForMetal(s.win);
        qimgui_metal_imgui_init();
    } else
#endif
    {
        ImGui_ImplSDL2_InitForOpenGL(s.win, s.gl);
        ImGui_ImplOpenGL3_Init(s.glsl.c_str());
    }
#ifdef __APPLE__
    /* everything a frame needs is up now */
    qimgui_mac_keep_drawing(::qimgui_draw_frame);
#ifdef QIMGUI_METAL
    if (s.metal) {
        g_pace_ev = SDL_RegisterEvents(1);
        g_paced = g_pace_ev != (Uint32)-1 && qimgui_metal_pace(pace_wake);
    }
#endif
    {
        ImGuiPlatformIO &pio = ImGui::GetPlatformIO();
        g_destroy_window = pio.Platform_DestroyWindow;
        pio.Platform_DestroyWindow = destroy_window_mac;
    }
#endif

    if (!s.icon.empty()) {
        SDL_Surface *icon = SDL_LoadBMP(s.icon.c_str());
        if (icon) {
            SDL_SetColorKey(icon, SDL_TRUE, SDL_MapRGB(icon->format, 255, 255, 255));
            SDL_SetWindowIcon(s.win, icon);
            SDL_FreeSurface(icon);
        }
    }

    s.views.resize(qimgui_console_count());
    {
        std::stringstream ss(s.set.detached);
        std::string item;
        while (std::getline(ss, item, ',')) {
            int i = atoi(item.c_str());
            if (!item.empty() && i >= 0 && i < (int)s.views.size()) {
                s.views[i].detached = true;
            }
        }
    }
    qimgui_machine_info(&s.mach);
    size_window(640, 480);
    SDL_ShowWindow(s.win);
    if (o->full_screen) {
        set_fullscreen(true);
    }
    return true;
}

/* the interface, drawn and shown: everything a frame does but take in
 * events and the guest's new pictures, so it can also run from inside the
 * OS's own sizing loop (main_proc) */
/*
 * One frame of the interface.  With the BQL held: take in what the guest
 * drew, then build the interface, which calls into QEMU all over.  Without
 * it: draw and show what was built, which can wait on the GPU and vsync.
 * Runs from the UI's loop, and from inside the OS's own move/size loop
 * (main_proc), so the window keeps drawing while it is dragged; on macOS
 * from a timer that runs while AppKit tracks a menu or a resize.
 */
static bool g_in_frame;
static int g_frame_ms = 16;

void qimgui_draw_frame()
{
    State &s = st();
    ImGuiIO &io = ImGui::GetIO();

    if (!s.win || g_in_frame) {
        return;
    }
    g_in_frame = true;
    qimgui_lock();
    if ((int)s.views.size() != qimgui_console_count()) {
        s.views.resize(qimgui_console_count());
    }
    if (!s.metal) {
        SDL_GL_MakeCurrent(s.win, s.gl);
    }

    /* upload what the guest drew; fit the window to a new mode */
    for (int i = 0; i < (int)s.views.size(); i++) {
        bool shown = s.views[i].detached || (i == s.active && !s.minimized);
        qimgui_console_set_shown(i, shown);
        if (shown) {
            int ow = s.views[i].w, oh = s.views[i].h;
            upload(i);
            if (i == s.active && !s.views[i].detached &&
                (s.views[i].w != ow || s.views[i].h != oh) && s.views[i].w > 0) {
                fit_window(s.views[i].w, s.views[i].h);
            }
        }
    }
    bool any_detached = false;
    for (const View &v : s.views) {
        any_detached |= v.detached;
    }
    if (s.minimized && !any_detached) {
        qimgui_unlock();
        g_in_frame = false;
        return;
    }
    update_activity();
    update_title();
    {
        SDL_Window *fw = SDL_GetKeyboardFocus();
        update_key_target(fw ? SDL_GetWindowID(fw) : 0);
    }
    if (s.kb_target >= 0 && !qimgui_console_is_graphic(s.kb_target) &&
        !SDL_IsTextInputActive()) {
        SDL_StartTextInput();
    }

    if (s.restyle) {
        /* between frames: the font atlas is rebuilt, and nothing may still
         * hold a face from the old one */
        s.restyle = false;
        set_ricky_mode(s.set.ricky);
        s.font_report = load_fonts(s.font_dir.empty() ? nullptr : s.font_dir.c_str(),
                                   s.exe_dir.c_str(), s.set.ricky);
        apply_scale();
    }
#ifdef QIMGUI_METAL
    if (s.metal) {
        qimgui_metal_new_frame(!s.minimized);
    } else
#endif
    {
        ImGui_ImplOpenGL3_NewFrame();
    }
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();

    native_menus_frame();
    s.hover = Target();
    if (s.chrome && !s.fullscreen) {
        if (!indicators_in_toolbar()) {
            draw_menubar();
        }
        if (s.set.toolbar) {
            draw_toolbar();
        }
        draw_statusbar();
    }
    draw_screen_area();
    for (int i = 0; i < (int)s.views.size(); i++) {
        if (s.views[i].detached) {
            draw_detached(i);
        }
    }
    draw_pinned();
    draw_panels();
    draw_toasts();
    update_keyboard_grab();

    ImGui::Render();
    /* while a window is dragged, draw twice as often: the OS window and
     * what is drawn in it then lag each other by half as much */
    {
        static bool fast;
        bool moving = GImGui->MovingWindow != nullptr;
        if (moving != fast && !s.minimized) {
            fast = moving;
            g_frame_ms = fast ? 8 : 16;
            qimgui_set_refresh_ms(g_frame_ms);
        }
    }
    qimgui_unlock();

#ifdef QIMGUI_METAL
    if (s.metal) {
        qimgui_metal_render(ImGui::GetDrawData());
    } else
#endif
    if (!s.minimized) {
        glViewport(0, 0,
                   (int)(io.DisplaySize.x * io.DisplayFramebufferScale.x),
                   (int)(io.DisplaySize.y * io.DisplayFramebufferScale.y));
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    }
    /* the detached consoles and panels in their own windows */
    ImGui::UpdatePlatformWindows();
    own_platform_windows();
#ifdef _WIN32
    hook_main_window();
#endif
    ImGui::RenderPlatformWindowsDefault();
    if (!s.metal) {
        SDL_GL_MakeCurrent(s.win, s.gl);
        if (!s.minimized) {
            SDL_GL_SwapWindow(s.win);
        }
    }
    g_in_frame = false;
}

/* The UI's own loop, on the main thread: events as they come (with the
 * BQL), a frame every 16 ms or so (8 while a panel is dragged, 100 while
 * minimised).  QEMU runs on its own thread the whole time. */
extern "C" void qimgui_ui_run(void)
{
    State &s = st();
    Uint64 next = SDL_GetTicks64();

    for (;;) {
        Uint64 now = SDL_GetTicks64();
        /* paced: a frame per refresh, or every 50 ms if the display link
         * goes quiet (it can stop for a window out of sight) */
        bool tick = false;
#ifdef QIMGUI_METAL
        tick = g_paced && qimgui_metal_tick() && !s.minimized;
#endif
        if (tick || now >= next) {
            qimgui_draw_frame();
            Uint64 ms = s.minimized ? 100 : g_paced ? 50 : (Uint64)g_frame_ms;
            /* paced, the 50 ms counts from this frame: from the last
             * deadline it would run ahead a refresh at a time */
            next = !g_paced && next + ms > now ? next + ms : now + ms;
            now = SDL_GetTicks64();
        }
        /*
         * Events every time round, without waiting when the next frame is
         * already due. A frame can take its whole slot: with Metal the
         * present waits for the display (16.7 ms at 60 Hz, more than the
         * 16 ms slot), so the next frame was always due, the loop only
         * drew, and the window server's events went unread: macOS put up
         * the beach ball over a window that was drawing fine.
         */
        SDL_Event ev;
        if (next > now ? SDL_WaitEventTimeout(&ev, (int)(next - now))
                       : SDL_PollEvent(&ev)) {
            std::vector<SDL_Event> evs;
            do {
                if (ev.type != g_pace_ev) {     /* only wakes the loop */
                    evs.push_back(ev);
                }
            } while (SDL_PollEvent(&ev));
            if (!evs.empty()) {
                qimgui_lock();
                for (const SDL_Event &e : evs) {
                    handle_event(e);
                }
                qimgui_unlock();
            }
        }
    }
}

extern "C" void qimgui_ui_cleanup(void)
{
    /* on QEMU's thread, at exit, with the UI thread still running: save
     * the settings and leave the window and the GL context to the exit */
    if (st().win) {
        save_settings();
    }
}
