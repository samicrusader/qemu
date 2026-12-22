/*
 * QEMU Dear ImGui display: the menu bar and the panels
 *
 * Lowercase and plain, as modemlab speaks: menus and labels are
 * lowercase, numbers are in the mono face, and the cursive face only
 * carries the friendly lines (empty states, the about panel).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "imgui.h"
#include "imgui_internal.h"
#include "frontend.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <filesystem>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace ml;

namespace qimgui {

std::string basename_of(const std::string &path)
{
    size_t i = path.find_last_of("/\\");
    return i == std::string::npos ? path : path.substr(i + 1);
}

static std::string human_bytes(uint64_t b)
{
    char buf[64];
    if (b >= (1ull << 30)) {
        snprintf(buf, sizeof(buf), "%.1f GiB", b / (double)(1ull << 30));
    } else if (b >= (1ull << 20)) {
        snprintf(buf, sizeof(buf), "%.0f MiB", b / (double)(1ull << 20));
    } else if (b >= 1024) {
        snprintf(buf, sizeof(buf), "%.0f KiB", b / 1024.0);
    } else {
        snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)b);
    }
    return buf;
}

/* ------------------------------------------------------------------ */
/* Removable media, shared by the menu and the panel                  */

struct MediaList {
    std::vector<QImguiMedia> items;
    QImguiMedia *raw = nullptr;
    int n = 0;
    double t = -10;

    void refresh(bool force = false)
    {
        double now = ImGui::GetTime();
        if (!force && now - t < 0.5) {
            return;
        }
        if (raw) {
            qimgui_media_free(raw, n);
        }
        n = qimgui_media_list(&raw);
        t = now;
    }
};
static MediaList media;

void media_eject(const char *device, const char *id, const char *label)
{
    char *err = qimgui_media_eject(device, id);
    if (err) {
        toast(std::string("eject failed: ") + err, false);
        qimgui_free(err);
    } else {
        toast(std::string("ejected ") + label);
    }
    media.refresh(true);
    st().dev_poll = -10;
}

/* ------------------------------------------------------------------ */
/* The menu bar                                                       */

/* Every menu opens as a borderless OS window of its own, so a long one
 * runs past the main window instead of being cut off by it. */
static void own_window_popup()
{
    ImGuiWindowClass wc;
    wc.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoAutoMerge;
    ImGui::SetNextWindowClass(&wc);
}

static bool menu(const char *label)
{
    bool open;

    if (mb_describing()) {
        return mb_open(label);
    }

    ImGui::PushStyleColor(ImGuiCol_Text, pink);
    ImGui::PushStyleColor(ImGuiCol_Header, bezel_hi);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, bezel_hi);
    own_window_popup();
    open = ImGui::BeginMenu(label);
    ImGui::PopStyleColor(3);
    return open;
}

static bool submenu(const char *label)
{
    if (mb_describing()) {
        return mb_open(label);
    }
    own_window_popup();
    return ImGui::BeginMenu(label);
}

/* Canned key chords: the GTK frontend's Macros set and the Windows key's,
 * in submenus by what is held.  The second field is sendkey's syntax. */
struct Macro { const char *label, *combo; };
struct MacroGroup { const char *label; std::vector<Macro> keys; };

static const std::vector<MacroGroup> key_groups = {
    { "ctrl+alt +", {
        { "del", "ctrl-alt-delete" }, { "backspace", "ctrl-alt-backspace" } } },
    { "ctrl +", {
        { "esc", "ctrl-esc" }, { "shift+esc", "ctrl-shift-esc" },
        { "enter", "ctrl-ret" }, { "prtscrn", "ctrl-print" } } },
    { "alt +", {
        { "tab", "alt-tab" }, { "shift+tab", "alt-shift-tab" }, { "esc", "alt-esc" },
        { "space", "alt-spc" }, { "enter", "alt-ret" }, { "hyphen", "alt-minus" },
        { "f4", "alt-f4" }, { "prtscrn", "alt-print" }, { "sysrq", "alt-sysrq" } } },
    { "win +", {
        { "(on its own)", "meta_l" }, { "r", "meta_l-r" }, { "e", "meta_l-e" },
        { "d", "meta_l-d" }, { "l", "meta_l-l" }, { "m", "meta_l-m" },
        { "x", "meta_l-x" }, { "tab", "meta_l-tab" }, { "pause", "meta_l-pause" } } },
    { "on their own", {
        { "tab", "tab" }, { "enter", "ret" }, { "esc", "esc" }, { "pause", "pause" },
        { "prtscrn", "print" }, { "sysrq", "sysrq" } } },
};

static const struct { const char *label, *label_prefix, *combo_prefix; }
fkey_groups[] = {
    { "f1 - f12",          "",          "" },
    { "ctrl + f1 - f12",   "ctrl+",     "ctrl-" },
    { "alt + f1 - f12",    "alt+",      "alt-" },
    { "shift + f1 - f12",  "shift+",    "shift-" },
    { "ctrl+alt + f1 - f12", "ctrl+alt+", "ctrl-alt-" },
};

static void send_macro(const char *label, const char *combo)
{
    if (!qimgui_send_combo(combo)) {
        toast(std::string("couldn't send ") + label, false);
    }
}

static void keys_menu()
{
    if (mitem("ctrl+alt+del")) {
        send_macro("ctrl+alt+del", "ctrl-alt-delete");
    }
    msep();
    for (const MacroGroup &g : key_groups) {
        if (submenu(g.label)) {
            std::string prefix = g.label;
            prefix = prefix.substr(0, prefix.find(' '));
            for (const Macro &m : g.keys) {
                std::string full = g.label[0] == 'o' ? m.label : prefix + "+" + m.label;
                if (mitem(m.label)) {
                    send_macro(full.c_str(), m.combo);
                }
            }
            mend();
        }
    }
    if (submenu("function keys")) {
        for (const auto &g : fkey_groups) {
            if (submenu(g.label)) {
                for (int i = 1; i <= 12; i++) {
                    char label[32], combo[32];
                    snprintf(label, sizeof label, "%sf%d", g.label_prefix, i);
                    snprintf(combo, sizeof combo, "%sf%d", g.combo_prefix, i);
                    if (mitem(label)) {
                        send_macro(label, combo);
                    }
                }
                mend();
            }
        }
        mend();
    }
    msep();
    /* the clipboard's text, typed in a key at a time */
    int left = qimgui_type_pending();
    if (left > 0) {
        char buf[48];
        snprintf(buf, sizeof buf, "stop typing (%d to go)", left);
        if (mitem(buf)) {
            qimgui_type_stop();
        }
    } else {
        const char *clip = ImGui::GetClipboardText();
        if (mitem("type the clipboard", nullptr, false, clip && *clip)) {
            std::string text = clip;
            int skipped = qimgui_type_text(text.c_str(), st().set.type_delay);
            char buf[96];
            snprintf(buf, sizeof buf, "typing %d characters%s", qimgui_type_pending(),
                     skipped ? " (some have no key and are left out)" : "");
            toast(buf, !skipped);
        }
    }
}

static void open_plug_picker(int plug, const std::string &bus);

/* A tool window's name: "monitor · my vm" for its taskbar entry, the same
 * ImGui window whatever the VM is called (the part after ###) */
static std::string tool_title(const char *what, const char *key)
{
    const QImguiMachine &m = st().mach;
    const char *vm = m.vm_name ? m.vm_name : m.machine;
    return std::string(what) + (vm ? std::string(" \xC2\xB7 ") + vm : "") +
           "###tool-" + key;
}

/* the media menu's lower half: drives that are plugged in and out */
static void plug_item(const char *label, int plug, int bus_kind,
                      const QImguiBus *buses, int nb)
{
    std::vector<const QImguiBus *> on;
    for (int i = 0; i < nb; i++) {
        if (buses[i].kind == bus_kind) {
            on.push_back(&buses[i]);
        }
    }
    if (on.empty()) {
        return;
    }
    if (on.size() == 1) {
        if (mitem(label)) {
            open_plug_picker(plug, on[0]->name);
        }
        return;
    }
    /* more than one bus: say which */
    if (submenu(label)) {
        for (const QImguiBus *b : on) {
            std::string l = std::string(b->name) + "  (" + b->owner + ")";
            if (mitem(l.c_str())) {
                open_plug_picker(plug, b->name);
            }
        }
        mend();
    }
}

static void hotplug_menu()
{
    QImguiBus *buses = nullptr;
    QImguiPlugged *pl = nullptr;
    int nb = qimgui_buses(&buses);
    int np = qimgui_plugged(&pl);
    plug_item("plug in a usb flash drive...", QIMGUI_PLUG_USB_STORAGE,
              QIMGUI_BUS_USB, buses, nb);
    plug_item("plug in a scsi disk...", QIMGUI_PLUG_SCSI_HD,
              QIMGUI_BUS_SCSI, buses, nb);
    plug_item("plug in a scsi cd drive...", QIMGUI_PLUG_SCSI_CD,
              QIMGUI_BUS_SCSI, buses, nb);
    if (submenu("unplug")) {
        if (np == 0) {
            mnote("nothing that unplugs");
        }
        for (int i = 0; i < np; i++) {
            std::string l = std::string(pl[i].label) + "  [" + pl[i].model +
                            (pl[i].file ? ", " + basename_of(pl[i].file) : "") +
                            "]##u" + std::to_string(i);
            if (mitem(l.c_str())) {
                char *e = qimgui_unplug(pl[i].path);
                toast(e ? std::string("unplug failed: ") + e
                        : std::string(pl[i].label) + " is being unplugged", !e);
                qimgui_free(e);
                media.refresh(true);
            }
        }
        mend();
    }
    qimgui_buses_free(buses, nb);
    qimgui_plugged_free(pl, np);
}

static bool quit_popup;
static void path_text(const char *text, ImU32 col = ink_soft);

/* ---- snapshots: QEMU's own savevm/loadvm/delvm ---- */
static bool g_snap_name_open;
static char g_snap_name[64];

static void snapshot_result(char *err, const std::string &ok)
{
    if (err) {
        toast(err, false);
        qimgui_free(err);
    } else {
        toast(ok);
    }
}

static void snapshots_menu()
{
    if (!submenu("snapshots")) {
        return;
    }
    QImguiSnapshot *list = nullptr;
    char *why = nullptr;
    int n = qimgui_snapshots(&list, &why);
    char *left_out = qimgui_snapshot_left_out();

    if (left_out && mb_describing()) {
        char buf[256];
        snprintf(buf, sizeof buf, "heads up: %s %s left out of snapshots",
                 left_out, strchr(left_out, ',') ? "are" : "is");
        mnote(buf);
        msep();
        qimgui_free(left_out);
    } else if (left_out) {
        ImGui::PushStyleColor(ImGuiCol_Text, error_ink);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + S(300));
        {
            FontScope fs(SANS, px::small);
            ImGui::TextWrapped("heads up: %s %s left out: going back to a snapshot keeps "
                               "what is in %s then, which the guest may not expect",
                               left_out, strchr(left_out, ',') ? "are" : "is",
                               strchr(left_out, ',') ? "them" : "it");
        }
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        msep();
        qimgui_free(left_out);
    }

    if (why) {
        mitem("save a snapshot...", nullptr, false, false);
        item_tip("%s", why);
    } else if (mitem("save a snapshot...")) {
        time_t now = time(nullptr);
        struct tm tmv;
#ifdef _WIN32
        localtime_s(&tmv, &now);
#else
        localtime_r(&now, &tmv);
#endif
        strftime(g_snap_name, sizeof g_snap_name, "snapshot-%Y%m%d-%H%M%S", &tmv);
        g_snap_name_open = true;
    }
    if (n) {
        msep();
    }
    for (int i = 0; i < n; i++) {
        char when[32] = "";
        time_t t = (time_t)list[i].date_sec;
        struct tm tmv;
#ifdef _WIN32
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tmv);
        std::string l = std::string(list[i].name) + "  [" + when + "]##s" + std::to_string(i);
        if (submenu(l.c_str())) {
            std::string name = list[i].name;
            if (mitem("go back to it")) {
                snapshot_result(qimgui_snapshot_load(name.c_str()), "back at " + name);
            }
            if (mitem("delete it")) {
                snapshot_result(qimgui_snapshot_delete(name.c_str()), name + " is gone");
            }
            mend();
        }
    }
    qimgui_free(why);
    qimgui_snapshots_free(list, n);
    mend();
}

/* the name box for a new snapshot: a small dialog of its own */
static void center_on_main(ImGuiWindow *win, ImGuiCond cond);

static void snapshot_name_dialog()
{
    static int settle;
    if (g_snap_name_open) {
        ImGui::OpenPopup("save a snapshot##name");
        g_snap_name_open = false;
        settle = 3;
    }
    /* centred on the main window for the first few frames, while an
     * auto-sized window finds its size; movable after that */
    center_on_main(ImGui::FindWindowByName("save a snapshot##name"),
                   settle > 0 ? ImGuiCond_Always : ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("save a snapshot##name", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        label("name");
        ImGui::SetNextItemWidth(S(280));
        if (ImGui::IsWindowAppearing()) {
            ImGui::SetKeyboardFocusHere();
        }
        bool enter = ImGui::InputText("##snapname", g_snap_name, sizeof g_snap_name,
                                      ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + S(280));
        cute("the machine pauses while it is saved; removable drives are left out");
        ImGui::PopTextWrapPos();
        if (button("cancel")) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if ((button("save", BTN_PRIMARY, g_snap_name[0] != 0) || enter) && g_snap_name[0]) {
            std::string name = g_snap_name;
            char *skipped = nullptr;
            char *err = qimgui_snapshot_save(name.c_str(), &skipped);
            if (!err && skipped) {
                toast("saved " + name + "; " + skipped + " is not in it, and keeps "
                      "whatever is in it when you go back", true);
                qimgui_free(err);
            } else {
                snapshot_result(err, "saved " + name);
            }
            qimgui_free(skipped);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
        if (settle > 0) {
            settle--;
        }
    }
}
static bool g_about_open, g_demo_open;

/* every menu of the bar, for ImGui's bar or (menubar.cc) the macOS one */
void menu_bodies()
{
    State &s = st();
    int ncon = qimgui_console_count();
    char sc[32];

    if (menu("machine")) {
        bool running = qimgui_vm_running();
        if (mitem(running ? "pause" : "resume")) {
            qimgui_vm_set_paused(running);
        }
        if (mitem("reset")) {
            qimgui_vm_reset();
        }
        if (mitem("power button")) {
            qimgui_vm_powerdown();
        }
        msep();
        snapshots_menu();
        msep();
        if (mitem("quit")) {
            quit_popup = true;
        }
        mend();
    }
    if (menu("keys")) {
        keys_menu();
        mend();
    }
    if (menu("media")) {
        media.refresh();
        if (media.n == 0) {
            mnote("no removable media");
        }
        for (int i = 0; i < media.n; i++) {
            QImguiMedia &m = media.raw[i];
            std::string lbl = std::string(m.label) + "  [" +
                (m.inserted && m.file ? basename_of(m.file) : "empty") +
                "]##m" + std::to_string(i);
            bool sub_open = submenu(lbl.c_str());
            if (m.inserted && m.file && mb_describing()) {
                mtip(m.file);
            } else if (m.inserted && m.file && ImGui::IsItemHovered() &&
                       tip_begin()) {
                path_text(m.file, ink);
                tip_end();
            }
            if (sub_open) {
                if (mitem(m.inserted ? "change image..." : "insert image...")) {
                    open_file_picker(m.device, m.id, m.label, m.model);
                }
                recent_items(m.device, m.id, m.label, m.model);
                if (mitem("eject", nullptr, false, m.inserted)) {
                    media_eject(m.device, m.id, m.label);
                }
                if (m.locked) {
                    mnote("tray locked by guest");
                }
                mend();
            }
        }
        msep();
        hotplug_menu();
        mend();
    }
    if (menu("view")) {
        for (int i = 0; i < ncon; i++) {
            std::string lbl = std::to_string(i + 1) + "  " + console_label(i);
            snprintf(sc, sizeof(sc), "%s+%d", grab_hint(), i + 1);
            if (mitem(lbl.c_str(), i < 9 ? sc : nullptr,
                      s.active == i && !s.views[i].detached)) {
                set_active(i);
            }
        }
        snprintf(sc, sizeof(sc), "%s+d", grab_hint());
        {
            bool det = s.views[s.active].detached;
            std::string lbl = std::string(det ? "put back " : "detach ") +
                              console_label(s.active);
            if (mitem(lbl.c_str(), sc)) {
                set_detached(s.active, !det);
            }
        }
        if (submenu("own windows")) {
            for (int i = 0; i < ncon; i++) {
                bool det = s.views[i].detached;
                if (mitem(console_label(i).c_str(), nullptr, det)) {
                    set_detached(i, !det);
                }
            }
            mend();
        }
        msep();
        static const char *zooms[] = { "fit", "integer", "1:1", "stretch" };
        for (int z = 0; z < 4; z++) {
            if (mitem(zooms[z], nullptr, s.set.zoom == z)) {
                s.set.zoom = z;
                s.user_resized = false;
                save_settings();
            }
        }
        if (mitem("smooth scaling", nullptr, &s.set.smooth)) {
            save_settings();
        }
        msep();
        snprintf(sc, sizeof(sc), "%s+f", grab_hint());
        if (mitem("full screen", sc, s.fullscreen)) {
            set_fullscreen(!s.fullscreen);
        }
        snprintf(sc, sizeof(sc), "%s+m", grab_hint());
        if (mitem("hide the interface", sc)) {
            set_chrome(false);
            toast(std::string(sc) + " brings it back");
        }
        if (mitem("buttons", nullptr, &s.set.toolbar)) {
            s.user_resized = false;
            save_settings();
        }
        msep();
        mitem("settings", nullptr, &s.set.p_settings);
        mend();
    }
    if (menu("tools")) {
        mitem("monitor", nullptr, &s.set.p_monitor);
        mitem("consoles", nullptr, &s.set.p_consoles);
        msep();
        if (mitem("save a screenshot...")) {
            screenshot_save();
        }
        if (mitem("copy the screen")) {
            screenshot_copy();
        }
        msep();
        snprintf(sc, sizeof(sc), "%s+g", grab_hint());
        if (mitem("grab the mouse", sc, s.grabbed,
                  !qimgui_mouse_absolute(s.active) || s.grabbed)) {
            set_grab(!s.grabbed, s.active);
        }
        mend();
    }
    if (menu("help")) {
        mitem("about", nullptr, &g_about_open);
        mitem("imgui demo", nullptr, &g_demo_open);
        mend();
    }
}

float draw_menubar()
{
    float h = 0;

    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        ImVec2(std::round(S(10)), std::round(S(7))));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(std::round(S(6)), std::round(S(5))));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize,
                        ricky_mode() ? 1.0f : std::round(S(2)));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(std::round(S(8)), std::round(S(3))));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding,
                        std::round(S(ricky_mode() ? 4 : 6)));
    ImGui::PushStyleColor(ImGuiCol_MenuBarBg, chr);
    ImGui::PushStyleColor(ImGuiCol_Border, ricky_mode() ? edge : chr);
    if (ImGui::BeginMainMenuBar()) {
        if (!native_menus_on()) {
            menu_bodies();
        }
        menubar_indicators();
        h = ImGui::GetWindowHeight();
        ImGui::EndMainMenuBar();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(5);
    return h;
}

/* ------------------------------------------------------------------ */
/* Panels                                                             */

/*
 * Where a panel opens.  Dialogs (about, settings) open in the middle of
 * the main window; tool windows (monitor, consoles) open beside it, on its
 * screen.  Until one is dragged it keeps to that place as the main window
 * moves or resizes itself for a new guest video mode; once dragged it
 * stays where it was put, until it is closed and opened again.
 */
struct Glue {
    bool glued = false;
};
static std::map<std::string, Glue> g_glue;

/* the screen the main window is on, in desktop coordinates */
static void main_monitor(ImVec2 *a, ImVec2 *b)
{
    ImGuiViewportP *mv = (ImGuiViewportP *)ImGui::GetMainViewport();
    ImGuiPlatformIO &pio = ImGui::GetPlatformIO();
    int i = mv->PlatformMonitor;

    if (i >= 0 && i < pio.Monitors.Size) {
        *a = pio.Monitors[i].WorkPos;
        *b = ImVec2(a->x + pio.Monitors[i].WorkSize.x, a->y + pio.Monitors[i].WorkSize.y);
    } else {
        *a = mv->Pos;
        *b = ImVec2(a->x + mv->Size.x, a->y + mv->Size.y);
    }
}

/* true while the panel should still follow the main window */
static bool glued(const char *name, ImGuiWindow **out)
{
    ImGuiWindow *win = ImGui::FindWindowByName(name);
    Glue &g = g_glue[name];

    *out = win;
    if (!win || !win->WasActive) {
        g.glued = true;             /* opening: placed afresh */
    } else if (GImGui->MovingWindow &&
               GImGui->MovingWindow->RootWindow == win) {
        g.glued = false;            /* the user has it */
    }
    return g.glued;
}

/*
 * In the middle of the main window, at a whole point. A window asked to be
 * at x.5 is put at x by SDL, which reports the move; ImGui reads x back,
 * and the next frame asks for x.5 again: on a Mac at a scaled resolution
 * that was a move through the window server every frame for each centred
 * panel (an auto-sizing one is often half a point off), which kept it
 * busy and the UI waiting on it. So from the window's own size, rounded;
 * only a window with no size yet (its first frame) goes by the pivot.
 */
static void center_on_main(ImGuiWindow *win, ImGuiCond cond)
{
    ImVec2 c = ImGui::GetMainViewport()->GetCenter();

    if (win && win->Size.x > 0 && win->Size.y > 0) {
        ImGui::SetNextWindowPos(ImVec2(std::round(c.x - win->Size.x * 0.5f),
                                       std::round(c.y - win->Size.y * 0.5f)),
                                cond);
    } else {
        ImGui::SetNextWindowPos(c, cond, ImVec2(0.5f, 0.5f));
    }
}

static void place_center(const char *name, float w, float h)
{
    ImGuiWindow *win;

    ImGui::SetNextWindowSize(ImVec2(S(w), S(h)), ImGuiCond_FirstUseEver);
    if (glued(name, &win)) {
        center_on_main(win, ImGuiCond_Always);
    }
}

/* on one side of the main window if it fits on the screen there, else on
 * the other, else over the main window's edge; the monitor takes the right
 * and the consoles the left, so both can be up at once */
/*
 * Tool windows snap to the main window like ImgBurn's log does: one sits
 * flush against a side of the main window's frame and goes wherever it
 * goes, during a drag as well as after (frontend.cc moves them from the
 * main window's own move messages, while the OS has the drag).  Dragging
 * one away unsnaps it; dropping it against a side again snaps it there.
 */
enum Side { SIDE_RIGHT, SIDE_LEFT, SIDE_BOTTOM, SIDE_TOP };

struct Snap {
    bool open = false;          /* up last frame                       */
    bool snapped = false;
    bool moving = false;        /* the user is dragging it             */
    Side side = SIDE_RIGHT;
    float off = 0;              /* along the side, from its start      */
    ImVec2 size;
};
static std::map<std::string, Snap> g_snap;

static ImVec2 snap_pos(const Snap &sn, ImVec2 fa, ImVec2 fb)
{
    switch (sn.side) {
    case SIDE_LEFT:   return ImVec2(fa.x - sn.size.x, fa.y + sn.off);
    case SIDE_BOTTOM: return ImVec2(fa.x + sn.off, fb.y);
    case SIDE_TOP:    return ImVec2(fa.x + sn.off, fa.y - sn.size.y);
    default:          return ImVec2(fb.x, fa.y + sn.off);
    }
}

bool tool_snap_pos(const char *name, ImVec2 *pos)
{
    auto it = g_snap.find(name);
    ImVec2 fa, fb;

    if (it == g_snap.end() || !it->second.open || !it->second.snapped ||
        it->second.moving || !main_frame(&fa, &fb)) {
        return false;
    }
    *pos = snap_pos(it->second, fa, fb);
    pos->x = std::round(pos->x);
    pos->y = std::round(pos->y);
    return true;
}

/* dropped: snap to the side it was let go against, if any */
static void snap_on_drop(Snap &sn, ImVec2 wa, ImVec2 wsz)
{
    ImVec2 fa, fb;
    float thr = std::round(S(20));

    if (!main_frame(&fa, &fb)) {
        return;
    }
    ImVec2 wb(wa.x + wsz.x, wa.y + wsz.y);
    bool v_overlap = wb.y > fa.y && wa.y < fb.y;
    bool h_overlap = wb.x > fa.x && wa.x < fb.x;

    sn.snapped = true;
    sn.size = wsz;
    if (v_overlap && std::fabs(wa.x - fb.x) < thr) {
        sn.side = SIDE_RIGHT;
        sn.off = wa.y - fa.y;
    } else if (v_overlap && std::fabs(wb.x - fa.x) < thr) {
        sn.side = SIDE_LEFT;
        sn.off = wa.y - fa.y;
    } else if (h_overlap && std::fabs(wa.y - fb.y) < thr) {
        sn.side = SIDE_BOTTOM;
        sn.off = wa.x - fa.x;
    } else if (h_overlap && std::fabs(wb.y - fa.y) < thr) {
        sn.side = SIDE_TOP;
        sn.off = wa.x - fa.x;
    } else {
        sn.snapped = false;
    }
    /* within a few pixels of lining up with a corner: line it up */
    if (sn.snapped && std::fabs(sn.off) < thr) {
        sn.off = 0;
    }
}

static void place_beside(const char *name, float w, float h, bool left)
{
    ImGuiWindow *win = ImGui::FindWindowByName(name);
    Snap &sn = g_snap[name];
    ImVec2 ma, mb, fa, fb;

    ImGui::SetNextWindowSize(ImVec2(S(w), S(h)), ImGuiCond_FirstUseEver);
    sn.size = win && win->SizeFull.x > 0 ? win->SizeFull : ImVec2(S(w), S(h));
    if (!main_frame(&fa, &fb)) {
        return;
    }
    if (!win || !win->WasActive) {
        /* opening: snapped to the side it was asked for if it fits on the
         * screen there, else the other, else over the main window's edge */
        main_monitor(&ma, &mb);
        bool r_fits = fb.x + sn.size.x <= mb.x, l_fits = fa.x - sn.size.x >= ma.x;
        sn.off = 0;
        sn.moving = false;
        if (left ? l_fits : !r_fits && l_fits) {
            sn.side = SIDE_LEFT;
            sn.snapped = true;
        } else if (r_fits) {
            sn.side = SIDE_RIGHT;
            sn.snapped = true;
        } else {
            sn.snapped = false;
            ImVec2 p(left ? ma.x : mb.x - sn.size.x, std::max(ma.y, fa.y));
            ImGui::SetNextWindowPos(p, ImGuiCond_Always);
        }
    } else {
        bool moving = GImGui->MovingWindow && GImGui->MovingWindow->RootWindow == win;
        if (moving) {
            sn.snapped = false;
            sn.moving = true;
        } else if (sn.moving) {
            sn.moving = false;
            snap_on_drop(sn, win->Pos, win->SizeFull);
        }
    }
    sn.open = true;
    if (sn.snapped && !sn.moving) {
        ImVec2 p = snap_pos(sn, fa, fb), mp = ImGui::GetMainViewport()->Pos, abs;
        ImVec2 rel(std::round(p.x) - mp.x, std::round(p.y) - mp.y);
        if (!rides_main(name, rel, &abs)) {
            ImGui::SetNextWindowPos(ImVec2(std::round(abs.x), std::round(abs.y)),
                                    ImGuiCond_Always);
        }
    }
}

/* closed: forget it was up, so the main window stops moving it */
static void tool_closed(const char *name)
{
    auto it = g_snap.find(name);
    if (it != g_snap.end()) {
        it->second.open = false;
    }
}

/* Paths go in the VGA face: mikachan, a Japanese font, draws 0x5C as
 * the yen sign, which turns every Windows path into a row of yen signs */
static void path_text(const char *text, ImU32 col)
{
    FontScope fs(TERM, term_px());
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

/* ---- the monitor: the design system's Terminal ---- */

/*
 * The monitor's output.  The lines keep what QEMU wrote, tabs and all, so
 * a copy of them is exactly what came out.  The VGA face is fixed-width,
 * which makes this a character grid: tabs are drawn to 8-column stops,
 * long lines wrap at the last space that fits, each line keeps its colour,
 * and a mouse position maps straight to a character for selecting.
 */
struct MonLine {
    std::string text;
    ImU32 col;
};
struct MonPos {
    int line = 0, byte = 0;
    bool operator<(const MonPos &o) const {
        return line != o.line ? line < o.line : byte < o.byte;
    }
    bool operator==(const MonPos &o) const {
        return line == o.line && byte == o.byte;
    }
};
struct MonRow {
    int line, b0, b1;           /* bytes of the line on this row        */
    int col0;                   /* the line's column at the row's start */
};

static std::vector<MonLine> mon_lines;
static std::vector<MonRow> mon_rows;
static int mon_rows_cols = -1;
static uint64_t mon_ver, mon_rows_ver = ~0ull;
static MonPos mon_anchor, mon_caret;
static bool mon_selecting;
static std::vector<std::string> mon_hist;
static int mon_hist_pos = -1;
static char mon_buf[1024];
static bool mon_scroll, mon_focus, mon_select_all;
static ImGuiID mon_cmd_id;

enum { MON_KEEP_LINES = 6000, TAB_STOP = 8 };

static bool mon_has_sel()
{
    return !(mon_anchor == mon_caret);
}

static void mon_clear()
{
    mon_lines.clear();
    mon_anchor = mon_caret = MonPos();
    mon_ver++;
}

static void mon_add(const std::string &text, ImU32 col)
{
    size_t start = 0;
    std::string t = text;

    while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) {
        t.pop_back();
    }
    for (;;) {
        size_t nl = t.find('\n', start);
        std::string l = t.substr(start, nl == std::string::npos ? std::string::npos
                                                                : nl - start);
        if (!l.empty() && l.back() == '\r') {
            l.pop_back();
        }
        mon_lines.push_back({ l, col });
        if (nl == std::string::npos) {
            break;
        }
        start = nl + 1;
    }
    if (mon_lines.size() > MON_KEEP_LINES) {
        int drop = (int)mon_lines.size() - MON_KEEP_LINES * 3 / 4;
        mon_lines.erase(mon_lines.begin(), mon_lines.begin() + drop);
        mon_anchor = mon_caret = MonPos();
    }
    mon_ver++;
    mon_scroll = true;
}

/* one character of a line: its bytes and the columns it covers */
static int mon_char(const std::string &l, int b, int col, int *next_col)
{
    unsigned char c = (unsigned char)l[b];
    if (c == '\t') {
        *next_col = (col / TAB_STOP + 1) * TAB_STOP;
        return 1;
    }
    *next_col = col + 1;
    if (c < 0x80) {
        return 1;
    }
    unsigned int cp;
    int n = ImTextCharFromUtf8(&cp, l.c_str() + b, l.c_str() + l.size());
    return n > 0 ? n : 1;
}

static void mon_layout(int cols)
{
    if (cols == mon_rows_cols && mon_ver == mon_rows_ver) {
        return;
    }
    mon_rows_cols = cols;
    mon_rows_ver = mon_ver;
    mon_rows.clear();
    for (int li = 0; li < (int)mon_lines.size(); li++) {
        const std::string &l = mon_lines[li].text;
        int b = 0, col = 0;
        do {
            MonRow r { li, b, b, col };
            int last_space = -1, b_end = b;
            while (b_end < (int)l.size()) {
                int nc, n = mon_char(l, b_end, col, &nc);
                if (nc - r.col0 > cols && b_end > r.b0) {
                    break;
                }
                if (l[b_end] == ' ' || l[b_end] == '\t') {
                    last_space = b_end + n;
                }
                b_end += n;
                col = nc;
            }
            /* break after the last blank that fits, if the line goes on */
            if (b_end < (int)l.size() && last_space > r.b0) {
                b_end = last_space;
                col = r.col0;
                for (int k = r.b0; k < b_end;) {
                    int nc;
                    k += mon_char(l, k, col, &nc);
                    col = nc;
                }
            }
            r.b1 = b_end;
            mon_rows.push_back(r);
            b = b_end;
        } while (b < (int)l.size());
    }
}

/* the column a byte of a row starts at */
static int mon_col_of(const MonRow &r, int byte)
{
    const std::string &l = mon_lines[r.line].text;
    int col = r.col0;
    for (int b = r.b0; b < byte && b < r.b1;) {
        int nc;
        b += mon_char(l, b, col, &nc);
        col = nc;
    }
    return col - r.col0;
}

/* the character boundary nearest a column of a row */
static int mon_byte_at(const MonRow &r, float col_f)
{
    const std::string &l = mon_lines[r.line].text;
    int col = r.col0;
    for (int b = r.b0; b < r.b1;) {
        int nc, n = mon_char(l, b, col, &nc);
        if (col_f < ((col + nc) * 0.5f - r.col0)) {
            return b;
        }
        b += n;
        col = nc;
    }
    return r.b1;
}

static std::string mon_selected()
{
    MonPos a = std::min(mon_anchor, mon_caret), b = std::max(mon_anchor, mon_caret);
    std::string out;

    for (int li = a.line; li <= b.line && li < (int)mon_lines.size(); li++) {
        const std::string &l = mon_lines[li].text;
        int s0 = li == a.line ? a.byte : 0;
        int s1 = li == b.line ? b.byte : (int)l.size();
        out += l.substr(s0, std::max(0, s1 - s0));
        if (li != b.line) {
            out += '\n';
        }
    }
    return out;
}

static std::string mon_everything()
{
    std::string out;
    for (size_t i = 0; i < mon_lines.size(); i++) {
        out += mon_lines[i].text;
        if (i + 1 < mon_lines.size()) {
            out += '\n';
        }
    }
    return out;
}

static void mon_select_word(MonPos p)
{
    const std::string &l = mon_lines[p.line].text;
    int a = p.byte, b = p.byte;
    auto word = [](char c) { return c != ' ' && c != '\t'; };
    while (a > 0 && word(l[a - 1])) {
        a--;
    }
    while (b < (int)l.size() && word(l[b])) {
        b++;
    }
    mon_anchor = { p.line, a };
    mon_caret = { p.line, b };
}

static void mon_output_menu()
{
    if (ImGui::BeginPopupContextWindow("##outmenu")) {
        if (ImGui::MenuItem("copy", "ctrl+c", false, mon_has_sel())) {
            ImGui::SetClipboardText(mon_selected().c_str());
        }
        if (ImGui::MenuItem("copy everything")) {
            ImGui::SetClipboardText(mon_everything().c_str());
        }
        if (ImGui::MenuItem("select all", "ctrl+a", false, !mon_lines.empty())) {
            mon_anchor = MonPos();
            mon_caret = { (int)mon_lines.size() - 1,
                          (int)mon_lines.back().text.size() };
        }
        ImGui::Separator();
        if (ImGui::MenuItem("clear")) {
            mon_clear();
        }
        ImGui::EndPopup();
    }
}

/* the output, in a child window of its own with room round the text */
static void mon_view(float height)
{
    float pad = std::round(S(10));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, chr);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::BeginChild("##out", ImVec2(0, height), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoMove);
    ImGui::PopStyleVar();
    {
        FontScope fs(TERM, term_px());
        ImGuiWindow *w = ImGui::GetCurrentWindow();
        ImGuiIO &io = ImGui::GetIO();
        ImFont *font = ImGui::GetFont();
        float fsz = ImGui::GetFontSize();
        float cw = ImGui::CalcTextSize("M").x, lh = std::round(fsz);
        float avail = ImGui::GetContentRegionAvail().x;
        int cols = std::max(8, (int)std::floor(avail / cw));
        ImVec2 origin = ImGui::GetCursorScreenPos();
        ImDrawList *dl = ImGui::GetWindowDrawList();
        MonPos sa = std::min(mon_anchor, mon_caret), sb = std::max(mon_anchor, mon_caret);
        bool sel = mon_has_sel();

        mon_layout(cols);
        ImGui::Dummy(ImVec2(avail, std::max(1.0f, mon_rows.size() * lh)));

        /* only the rows that show: the grid makes them easy to find */
        int first = std::max(0, (int)std::floor((w->ClipRect.Min.y - origin.y) / lh));
        int last = std::min((int)mon_rows.size(),
                            (int)std::ceil((w->ClipRect.Max.y - origin.y) / lh) + 1);
        {
            for (int ri = first; ri < last; ri++) {
                const MonRow &r = mon_rows[ri];
                const MonLine &ml = mon_lines[r.line];
                float y = origin.y + ri * lh;

                if (sel && r.line >= sa.line && r.line <= sb.line) {
                    int s0 = r.line == sa.line ? std::max(sa.byte, r.b0) : r.b0;
                    int s1 = r.line == sb.line ? std::min(sb.byte, r.b1) : r.b1;
                    bool last_row = ri + 1 >= (int)mon_rows.size() ||
                                    mon_rows[ri + 1].line != r.line;
                    float x0 = origin.x + mon_col_of(r, s0) * cw;
                    float x1 = origin.x + mon_col_of(r, s1) * cw;
                    /* the selection runs on past this line: its newline */
                    if (r.line < sb.line && last_row) {
                        x1 += cw;
                    }
                    if (s1 > s0 || x1 > x0) {
                        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + lh), lav_deep);
                    }
                }
                /* draw it a run at a time, the runs split at tabs */
                const std::string &l = ml.text;
                int col = r.col0, b = r.b0;
                while (b < r.b1) {
                    int e = b, c = col;
                    while (e < r.b1 && l[e] != '\t') {
                        int nc;
                        e += mon_char(l, e, c, &nc);
                        c = nc;
                    }
                    if (e > b) {
                        dl->AddText(font, fsz, ImVec2(origin.x + (col - r.col0) * cw, y),
                                    ml.col, l.c_str() + b, l.c_str() + e);
                    }
                    col = c;
                    b = e;
                    if (b < r.b1) {         /* a tab */
                        int nc;
                        b += mon_char(l, b, col, &nc);
                        col = nc;
                    }
                }
            }
        }

        /* selecting: anywhere in the child, padding included, but not on
         * its scroll bar */
        auto hit = [&](ImVec2 m) {
            MonPos p;
            if (mon_rows.empty()) {
                return p;
            }
            int ri = (int)std::floor((m.y - origin.y) / lh);
            if (ri < 0) {
                ri = 0;
            }
            if (ri >= (int)mon_rows.size()) {
                const MonRow &r = mon_rows.back();
                return MonPos { r.line, r.b1 };
            }
            const MonRow &r = mon_rows[ri];
            p.line = r.line;
            p.byte = mon_byte_at(r, std::max(0.0f, (m.x - origin.x) / cw));
            return p;
        };
        bool hovered = ImGui::IsWindowHovered();
        bool on_bar = w->ScrollbarY && io.MousePos.x >= w->Pos.x + w->Size.x -
                                                       ImGui::GetStyle().ScrollbarSize;
        if (hovered && !on_bar && GImGui->ActiveId == 0 &&
            ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            MonPos p = hit(io.MousePos);
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !mon_rows.empty()) {
                mon_select_word(p);
            } else {
                if (!io.KeyShift) {
                    mon_anchor = p;
                }
                mon_caret = p;
                mon_selecting = true;
            }
        }
        if (mon_selecting) {
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                mon_caret = hit(io.MousePos);
                /* dragged past an edge: scroll that way */
                float top = w->InnerRect.Min.y, bot = w->InnerRect.Max.y;
                if (io.MousePos.y < top) {
                    ImGui::SetScrollY(ImGui::GetScrollY() - lh);
                } else if (io.MousePos.y > bot) {
                    ImGui::SetScrollY(ImGui::GetScrollY() + lh);
                }
            } else {
                mon_selecting = false;
            }
        }
        if (ImGui::IsWindowFocused() && io.KeyCtrl) {
            if (ImGui::IsKeyPressed(ImGuiKey_C, false) && mon_has_sel()) {
                ImGui::SetClipboardText(mon_selected().c_str());
            } else if (ImGui::IsKeyPressed(ImGuiKey_A, false) && !mon_lines.empty()) {
                mon_anchor = MonPos();
                mon_caret = { (int)mon_lines.size() - 1,
                              (int)mon_lines.back().text.size() };
            }
        }
        if (hovered && !on_bar) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
        }
        if (mon_scroll) {
            ImGui::SetScrollY(FLT_MAX);
            static int frames;
            if (++frames >= 2) {
                mon_scroll = false;
                frames = 0;
            }
        }
    }
    mon_output_menu();
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

/* the selection of a text field that has one, as [start, end) in buf */
static bool text_selection(ImGuiID id, int *a, int *b)
{
    ImGuiInputTextState *t = ImGui::GetInputTextState(id);
    if (!t || !t->HasSelection()) {
        return false;
    }
    *a = std::min(t->GetSelectionStart(), t->GetSelectionEnd());
    *b = std::max(t->GetSelectionStart(), t->GetSelectionEnd());
    return true;
}

static void mon_command_menu()
{
    if (ImGui::BeginPopupContextItem("##cmdmenu")) {
        int len = (int)strlen(mon_buf), a = len, b = len;
        bool sel = text_selection(mon_cmd_id, &a, &b) && b <= len;
        ImGuiInputTextState *t = ImGui::GetInputTextState(mon_cmd_id);
        int cur = t ? std::min(t->GetCursorPos(), len) : len;
        const char *clip = ImGui::GetClipboardText();
        std::string line = mon_buf;

        if (ImGui::MenuItem("cut", "ctrl+x", false, sel)) {
            ImGui::SetClipboardText(line.substr(a, b - a).c_str());
            line.erase(a, b - a);
        }
        if (ImGui::MenuItem("copy", "ctrl+c", false, sel)) {
            ImGui::SetClipboardText(line.substr(a, b - a).c_str());
        }
        if (ImGui::MenuItem("paste", "ctrl+v", false, clip && *clip)) {
            std::string c = clip;
            for (char &ch : c) {
                if (ch == '\n' || ch == '\r' || ch == '\t') {
                    ch = ' ';
                }
            }
            if (sel) {
                line.replace(a, b - a, c);
            } else {
                line.insert(cur, c);
            }
        }
        ImGui::Separator();
        if (ImGui::MenuItem("select all", "ctrl+a", false, len > 0)) {
            mon_select_all = true;
        }
        if (ImGui::MenuItem("clear", nullptr, false, len > 0)) {
            line.clear();
        }
        if (line != mon_buf) {
            snprintf(mon_buf, sizeof mon_buf, "%s", line.c_str());
            if (t) {
                t->ReloadUserBufAndMoveToEnd();
            }
        }
        mon_focus = true;
        ImGui::EndPopup();
    }
}

static int mon_cb(ImGuiInputTextCallbackData *d)
{
    if (d->EventFlag != ImGuiInputTextFlags_CallbackHistory || mon_hist.empty()) {
        return 0;
    }
    if (d->EventKey == ImGuiKey_UpArrow) {
        mon_hist_pos = mon_hist_pos < 0 ? (int)mon_hist.size() - 1
                                        : std::max(0, mon_hist_pos - 1);
    } else if (d->EventKey == ImGuiKey_DownArrow && mon_hist_pos >= 0) {
        mon_hist_pos++;
        if (mon_hist_pos >= (int)mon_hist.size()) {
            mon_hist_pos = -1;
        }
    }
    d->DeleteChars(0, d->BufTextLen);
    if (mon_hist_pos >= 0) {
        d->InsertChars(0, mon_hist[mon_hist_pos].c_str());
    }
    return 0;
}

static void panel_monitor()
{
    State &s = st();
    bool open = s.set.p_monitor;

    if (mon_lines.empty()) {
        mon_add(std::string("QEMU ") + s.mach.qemu_version +
                " monitor - type 'help' for more information", aqua);
    }
    std::string name = tool_title("monitor", "monitor");
    place_beside(name.c_str(), 680, 420, false);
    if (begin_panel(name.c_str(), &open, chr)) {
        float tp = term_px();
        float in_h = tp + std::round(S(8)) * 2 + std::round(S(8));

        mon_view(-in_h);

        {
            FontScope fs(TERM, tp);
            ImGui::PushStyleColor(ImGuiCol_Text, pink_deep);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("(qemu)");
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_FrameBg, bezel_hi);
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, bezel_hi);
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, bezel_hi);
            ImGui::PushStyleColor(ImGuiCol_Text, aqua);
            ImGui::PushStyleColor(ImGuiCol_Border, lav_deep);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                ImVec2(std::round(S(8)), std::round(S(8))));
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (mon_focus && !ImGui::IsPopupOpen("##cmdmenu")) {
                ImGui::SetKeyboardFocusHere();
                mon_focus = false;
            }
            bool entered = ImGui::InputText("##cmd", mon_buf, sizeof(mon_buf),
                                 ImGuiInputTextFlags_EnterReturnsTrue |
                                 ImGuiInputTextFlags_CallbackHistory |
                                 (mon_select_all ? ImGuiInputTextFlags_AutoSelectAll : 0),
                                 mon_cb);
            mon_cmd_id = ImGui::GetItemID();
            if (mon_select_all && ImGui::IsItemActive()) {
                if (ImGuiInputTextState *t = ImGui::GetInputTextState(mon_cmd_id)) {
                    t->SelectAll();
                }
                mon_select_all = false;
            }
            mon_command_menu();
            if (entered) {
                std::string cmd = mon_buf;
                mon_buf[0] = 0;
                mon_hist_pos = -1;
                mon_add("(qemu) " + cmd, pink_deep);
                if (!cmd.empty()) {
                    if (mon_hist.empty() || mon_hist.back() != cmd) {
                        mon_hist.push_back(cmd);
                    }
                    if (cmd == "clear") {
                        mon_clear();
                    } else {
                        char *out = qimgui_hmp(cmd.c_str());
                        if (out) {
                            mon_add(out, aqua);
                            qimgui_free(out);
                        }
                    }
                }
                mon_focus = true;
            }
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(5);
        }
    }
    end_panel();
    if (open != s.set.p_monitor) {
        s.set.p_monitor = open;
        if (open) {
            mon_focus = true;
        }
        save_settings();
    }
}

static void panel_consoles()
{
    State &s = st();
    bool open = s.set.p_consoles;
    int n = qimgui_console_count();

    std::string name = tool_title("consoles", "consoles");
    place_beside(name.c_str(), 420, 260, true);
    if (begin_panel(name.c_str(), &open, aqua,
                    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize)) {
        for (int i = 0; i < n; i++) {
            char *l = qimgui_console_label(i);
            char buf[64];
            ImGui::PushID(i);
            if (i) {
                dashed_rule();
            }
            snprintf(buf, sizeof(buf), "%d", i + 1);
            tag(buf);
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            label(l);
            ImGui::SameLine();
            const View &v = s.views[i];
            if (v.w > 0) {
                snprintf(buf, sizeof(buf), "%d\xc3\x97%d", v.w, v.h);
            } else {
                snprintf(buf, sizeof(buf), "%s",
                         qimgui_console_is_graphic(i) ? "graphic" : "text");
            }
            num(buf, ink_soft);
            qimgui_free(l);
            if (s.views[i].detached) {
                pill("own window", aqua_deep);
                ImGui::SameLine();
                if (button("put back")) {
                    set_detached(i, false);
                }
            } else {
                if (i == s.active) {
                    pill("on the screen", aqua_deep);
                    ImGui::SameLine();
                } else if (button("show")) {
                    set_active(i);
                }
                if (i != s.active) {
                    ImGui::SameLine();
                }
                if (button("detach")) {
                    set_detached(i, true);
                }
            }
            ImGui::PopID();
        }
    }
    end_panel();
    if (open != s.set.p_consoles) {
        s.set.p_consoles = open;
        save_settings();
    }
}

static void panel_settings()
{
    State &s = st();
    bool open = s.set.p_settings;

    place_center("settings##panel", 440, 440);
    if (begin_panel("settings##panel", &open, aqua,
                    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize)) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + S(400));
        bool changed = false;
        static const char *zooms[] = { "fit", "integer", "1:1", "stretch" };

        label("zoom");
        for (int z = 0; z < 4; z++) {
            if (z) {
                ImGui::SameLine();
            }
            if (button(zooms[z], s.set.zoom == z ? BTN_PRIMARY : BTN_NORMAL)) {
                s.set.zoom = z;
                s.user_resized = false;
                changed = true;
            }
        }
        if (ImGui::Checkbox("resize the window to each guest mode", &s.set.follow_guest)) {
            refit_window();
            changed = true;
        }
        changed |= ImGui::Checkbox("smooth scaling", &s.set.smooth);
        changed |= ImGui::Checkbox("buttons under the menu bar", &s.set.toolbar);
#ifdef __APPLE__
        changed |= ImGui::Checkbox("menus in the mac menu bar", &s.set.native_menus);
        item_tip("machine, keys, media and the rest at the top of the screen, "
                 "with the other apps' menus; the window keeps the lamps");
#endif
        changed |= ImGui::Checkbox("reduce motion", &s.set.reduce_motion);
        if (ImGui::Checkbox("ricky mode", &s.set.ricky)) {
            s.restyle = true;
            changed = true;
        }
        item_tip("the system's own UI fonts and plain colours, for those "
                 "who don't like pastel");
        if (ImGui::Checkbox("4:3 for PC text and CGA/EGA modes", &s.set.aspect43)) {
            refit_window();
            changed = true;
        }
        item_tip("720x400, 640x350, 320x200 and the like had tall pixels "
                              "on a 4:3 screen; this shows them that way");
        dashed_rule();
        label("POST codes");
        if (ImGui::Checkbox("add a POST card for the indicator", &s.set.post_card)) {
            qimgui_post_card_set(s.set.post_card);     /* the build holds the BQL */
            changed = true;
        }
        {
            FontScope fs(SANS, px::small);
            ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + S(380));
            ImGui::TextUnformatted(
                "While this display is open it puts a POST card in the machine, "
                "as you would a diagnostic card: in a spare ISA slot of its own, "
                "after the machine's own cards. The guest has no way to see it. "
                "ISA cards can't be enumerated, and this one claims no port: it "
                "listens at the board's POST port (80h; 84h on Compaq's ROMs) and "
                "passes every read and write on to whatever the board has there. "
                "Off takes it out, and with it the cost of watching that port. A "
                "-device post-card of your own stands in for it and stays "
                "either way.");
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
        dashed_rule();
        label("typing the clipboard in");
        ImGui::SetNextItemWidth(S(220));
        if (ImGui::SliderInt("##typedelay", &s.set.type_delay, 1, 500, "%d ms between keys",
                             ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic)) {
            changed = true;
        }
        dashed_rule();
        label("interface scale");
        {
            bool autos = s.set.ui_scale <= 0;
            if (s.opts.scale > 0) {
                cute("set by -display imgui,scale=", ink_soft, px::body);
            } else {
                if (ImGui::Checkbox("from the display's dpi", &autos)) {
                    s.set.ui_scale = autos ? 0.0f : s.scale;
                    apply_scale();
                    changed = true;
                }
                if (!autos) {
                    float v = s.set.ui_scale;
                    ImGui::SetNextItemWidth(S(200));
                    if (ImGui::SliderFloat("##scale", &v, 0.75f, 3.0f, "%.2f\xc3\x97")) {
                        s.set.ui_scale = std::round(v * 20) / 20;
                    }
                    if (ImGui::IsItemDeactivatedAfterEdit()) {
                        apply_scale();
                        changed = true;
                    }
                }
            }
        }
        dashed_rule();
        label("renderer");
        cute(s.renderer.c_str(), ink_soft, px::body);
#ifdef __APPLE__
        cute("QEMU_IMGUI_RENDERER=gl or metal picks it", ink_soft, px::body);
#endif
        dashed_rule();
        label("fonts");
        {
            /* one line a face: its role, the file, and the path on hover */
            std::string rep = s.font_report;
            size_t pos = 0;
            while (pos < rep.size()) {
                size_t nl = rep.find('\n', pos);
                std::string line = rep.substr(pos, nl == std::string::npos
                                                   ? std::string::npos : nl - pos);
                pos = nl == std::string::npos ? rep.size() : nl + 1;
                size_t colon = line.find(": ");
                if (line.empty() || colon == std::string::npos) {
                    continue;
                }
                std::string role = line.substr(0, colon), path = line.substr(colon + 2);
                bool fallback = path.size() > 11 &&
                                path.compare(path.size() - 11, 11, " (fallback)") == 0;
                if (fallback) {
                    path.resize(path.size() - 11);
                }
                {
                    FontScope fm(MONO, 13.5f);
                    ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
                    ImGui::TextUnformatted(role.c_str());
                    ImGui::PopStyleColor();
                }
                ImGui::SameLine(ImGui::GetCursorStartPos().x + S(90));
                path_text(basename_of(path).c_str(), fallback ? error_ink : ink);
                if (ImGui::IsItemHovered() && tip_begin()) {
                    path_text(path.c_str(), ink);
                    if (fallback) {
                        FontScope ft(SANS, px::small);
                        ImGui::TextUnformatted("(a fallback)");
                    }
                    tip_end();
                }
            }
        }
        ImGui::PopTextWrapPos();
        if (changed) {
            save_settings();
        }
    }
    end_panel();
    s.set.p_settings = open;
}

static void panel_about()
{
    State &s = st();

    place_center("about##panel", 440, 400);
    if (begin_panel("about##panel", &g_about_open, lav,
                    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize)) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + S(400));
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 p = ImGui::GetCursorScreenPos();
        float w = std::round(S(400));
        float bh = std::round(S(64));

        hard_box(dl, p, ImVec2(p.x + w, p.y + bh), chr, S(10), 0);
        ImVec2 ts = text_size(BRAND, S(42), "qemu");
        wordmark(dl, ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (bh - ts.y) * 0.5f),
                 S(42), "qemu");
        ImGui::Dummy(ImVec2(w, bh + S(6)));

        cute("a machine emulator, in a nicer frame", pink_ink, px::greet);
        kv("version", s.mach.qemu_version);
        kv("ui", s.metal ? "dear imgui " IMGUI_VERSION ", sdl2, metal"
                         : "dear imgui " IMGUI_VERSION ", sdl2, opengl");
        dashed_rule();
        label("fonts");
        {
            FontScope fs(SANS, px::small);
            ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
            if (ricky_mode()) {
                ImGui::TextWrapped(
                    "the system's own UI and monospace faces, as the settings "
                    "list them; none are shipped with QEMU.");
            } else {
                ImGui::TextWrapped(
                    "Mx437 IBM VGA 8x16 by VileR (int10h.org, The Ultimate "
                    "Oldschool PC Font Pack), CC BY-SA 4.0.  NanumGothic by "
                    "NHN and Sandoll, SIL OFL 1.1.  Blackout 2AM by Tyler "
                    "Finck (The League of Moveable Type), SIL OFL 1.1.  "
                    "mikachan by the mikachan font project.  Kumoya \xc2\xa9 "
                    "Morisawa.  laCartoonerie \xc2\xa9 laCartoonerie.  None "
                    "of them are shipped with QEMU: they are read from the "
                    "host.");
            }
            ImGui::PopStyleColor();
        }
        ImGui::PopTextWrapPos();
    }
    end_panel();
}

/* ------------------------------------------------------------------ */
/* The file picker                                                    */

struct Entry {
    std::string name;
    bool dir;
    uint64_t size;
};

/* what kind of drive an image is for, from the drive's QOM type */
enum MediaKind { MEDIA_FLOPPY, MEDIA_DISC, MEDIA_DISK };

static MediaKind media_kind(const char *model)
{
    if (model && strstr(model, "floppy")) {
        return MEDIA_FLOPPY;
    }
    if (model && (strstr(model, "-cd") || strstr(model, "cdrom"))) {
        return MEDIA_DISC;
    }
    return MEDIA_DISK;
}

/* image formats QEMU can open for each kind of drive */
static const std::vector<std::string> &kind_exts(MediaKind k)
{
    static const std::vector<std::string> floppy = {
        "img", "ima", "vfd", "flp", "dsk", "fd", "144", "ufi",
    };
    static const std::vector<std::string> disc = {
        "iso", "cdr", "toast", "img", "dmg",
    };
    static const std::vector<std::string> disk = {
        "img", "raw", "bin", "qcow2", "qcow", "qed", "vhd", "vhdx", "vpc",
        "vmdk", "vdi", "hdd", "hds", "dmg",
    };
    return k == MEDIA_FLOPPY ? floppy : k == MEDIA_DISC ? disc : disk;
}

static const char *kind_name(MediaKind k)
{
    return k == MEDIA_FLOPPY ? "Floppy disk images" :
           k == MEDIA_DISC ? "CD/DVD images" : "Disk images";
}

static std::string globs(const std::vector<std::string> &exts)
{
    std::string g;
    for (const std::string &e : exts) {
        if (!g.empty()) {
            g += ';';
        }
        g += "*." + e;
    }
    return g;
}

static std::vector<DialogFilter> kind_filters(MediaKind k)
{
    std::vector<std::string> all;
    for (MediaKind m : { MEDIA_FLOPPY, MEDIA_DISC, MEDIA_DISK }) {
        for (const std::string &e : kind_exts(m)) {
            if (std::find(all.begin(), all.end(), e) == all.end()) {
                all.push_back(e);
            }
        }
    }
    return {
        { std::string(kind_name(k)) + " (" + globs(kind_exts(k)) + ")",
          globs(kind_exts(k)) },
        { "All disk images", globs(all) },
        { "All files (*.*)", "*.*" },
    };
}

/* what the picked image is for: a drive that is there, or a new one */
enum PickFor { PICK_CHANGE, PICK_PLUG };

struct PickTarget {
    PickFor what = PICK_CHANGE;
    std::string device, id, label;
    bool has_device = false, has_id = false;
    MediaKind kind = MEDIA_DISK;
    int plug = 0;               /* QIMGUI_PLUG_*                    */
    std::string bus;
};

static struct {
    bool open = false;
    PickTarget t;
    std::string device, id, label;
    MediaKind kind = MEDIA_DISK;
    bool has_device = false, has_id = false;
    std::string cwd;
    std::vector<Entry> entries;
    int sel = -1;
    char path[1024] = "";
    bool read_only = false;
    bool images_only = true;
    std::string error;
    bool refocus = false;
} fp;

static bool is_image(const std::string &n)
{
    std::string l = n;
    std::transform(l.begin(), l.end(), l.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    for (const std::string &e : kind_exts(fp.kind)) {
        size_t el = e.size() + 1;
        if (l.size() > el && l[l.size() - el] == '.' &&
            l.compare(l.size() - e.size(), e.size(), e) == 0) {
            return true;
        }
    }
    return false;
}

static void fp_list(const std::string &dir)
{
    std::error_code ec;
    fs::path p = u8p(dir);

    fp.entries.clear();
    fp.sel = -1;
    fp.error.clear();
    if (!fs::is_directory(p, ec)) {
        fp.error = "that is not a folder";
        return;
    }
    fp.cwd = u8s(fs::absolute(p, ec));
    for (fs::directory_iterator it(p, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        Entry e;
        std::error_code ec2;
        e.name = u8s(it->path().filename());
        if (e.name.empty() || e.name[0] == '.') {
            continue;
        }
        e.dir = it->is_directory(ec2);
        e.size = e.dir ? 0 : (uint64_t)it->file_size(ec2);
        if (!e.dir && fp.images_only && !is_image(e.name)) {
            continue;
        }
        fp.entries.push_back(e);
    }
    if (ec) {
        fp.error = ec.message();
    }
    std::sort(fp.entries.begin(), fp.entries.end(), [](const Entry &a, const Entry &b) {
        if (a.dir != b.dir) {
            return a.dir;
        }
        return a.name < b.name;
    });
    snprintf(fp.path, sizeof(fp.path), "%s", fp.cwd.c_str());
}

static void fp_pick(const std::string &file);

/* the newest first, ten of each kind, no repeats */
static void add_recent(MediaKind k, const std::string &file)
{
    std::vector<std::string> &r = st().set.recent[k];
    r.erase(std::remove(r.begin(), r.end(), file), r.end());
    r.insert(r.begin(), file);
    if (r.size() > 10) {
        r.resize(10);
    }
}

static PickTarget change_target(const char *device, const char *id,
                                const char *label, const char *model)
{
    PickTarget t;
    t.what = PICK_CHANGE;
    t.has_device = device != nullptr;
    t.has_id = id != nullptr;
    t.device = device ? device : "";
    t.id = id ? id : "";
    t.label = label ? label : "?";
    t.kind = media_kind(model);
    return t;
}

/* put an image straight into a target, no dialog */
static void pick_now(const PickTarget &t, const std::string &path, bool ro)
{
    fp.t = t;
    fp.has_device = t.has_device;
    fp.has_id = t.has_id;
    fp.device = t.device;
    fp.id = t.id;
    fp.label = t.label;
    fp.kind = t.kind;
    fp.read_only = ro;
    fp.cwd = u8s(u8p(path).parent_path());
    fp_pick(path);
}

void recent_items(const char *device, const char *id, const char *label,
                  const char *model)
{
    PickTarget t = change_target(device, id, label, model);
    const std::vector<std::string> &r = st().set.recent[t.kind];

    if (r.empty()) {
        return;
    }
    if (submenu("recent")) {
        std::vector<std::string> copy = r;      /* picking reorders it */
        for (size_t i = 0; i < copy.size(); i++) {
            std::string l = basename_of(copy[i]) + "##r" + std::to_string(i);
            if (mitem(l.c_str())) {
                pick_now(t, copy[i], false);
            }
            if (mb_describing()) {
                mtip(copy[i].c_str());
            } else if (ImGui::IsItemHovered() && tip_begin()) {
                path_text(copy[i].c_str(), ink);
                tip_end();
            }
        }
        msep();
        if (mitem("forget these")) {
            st().set.recent[t.kind].clear();
            save_settings();
        }
        mend();
    }
}

static std::string start_dir()
{
    std::error_code ec;
    State &s = st();
    return !s.set.last_dir.empty() ? s.set.last_dir : u8s(fs::current_path(ec));
}

static void open_imgui_picker()
{
    fp.open = true;
    fp.refocus = true;
    fp_list(start_dir());
}

static void pick_for(const PickTarget &t, const std::string &title)
{
    fp.t = t;
    fp.has_device = t.has_device;
    fp.has_id = t.has_id;
    fp.device = t.device;
    fp.id = t.id;
    fp.label = t.label;
    fp.kind = t.kind;
    fp.read_only = false;

    /* the host's own dialog when there is one; the answer comes back on a
     * later frame, by which time fp may be for another drive, so the
     * target travels with it */
    bool native = native_open_file(
        title, kind_filters(t.kind), start_dir(), false,
        [t](DialogResult r, const std::string &path, bool ro) {
            fp.t = t;
            fp.has_device = t.has_device;
            fp.has_id = t.has_id;
            fp.device = t.device;
            fp.id = t.id;
            fp.label = t.label;
            fp.kind = t.kind;
            if (r == DIALOG_UNAVAILABLE) {
                open_imgui_picker();
            } else if (r == DIALOG_OK) {
                fp.read_only = ro;
                fp.cwd = u8s(u8p(path).parent_path());
                fp_pick(path);
            }
        });
    if (!native) {
        open_imgui_picker();
    }
}

void open_file_picker(const char *device, const char *id, const char *label,
                      const char *model)
{
    PickTarget t;
    t.what = PICK_CHANGE;
    t.has_device = device != nullptr;
    t.has_id = id != nullptr;
    t.device = device ? device : "";
    t.id = id ? id : "";
    t.label = label ? label : "?";
    t.kind = media_kind(model);
    pick_for(t, "Insert an image into " + t.label);
}

static void open_plug_picker(int plug, const std::string &bus)
{
    PickTarget t;
    t.what = PICK_PLUG;
    t.plug = plug;
    t.bus = bus;
    t.kind = plug == QIMGUI_PLUG_SCSI_CD ? MEDIA_DISC : MEDIA_DISK;
    t.label = plug == QIMGUI_PLUG_USB_STORAGE ? "a new USB flash drive" :
              plug == QIMGUI_PLUG_SCSI_CD ? "a new SCSI CD drive" :
              "a new SCSI disk";
    pick_for(t, "An image for " + t.label);
}

/* ---- an image dropped on a window: where does it go? ---- */

struct Sniff {
    MediaKind kind = MEDIA_DISK;
    std::string what;           /* "a 1.44 MB floppy image", ... */
};

static bool has_at(const std::vector<uint8_t> &b, size_t off, const char *sig)
{
    size_t n = strlen(sig);
    return b.size() >= off + n && memcmp(b.data() + off, sig, n) == 0;
}

/* what an image file most likely is, from what is in it, then its size,
 * then its name */
static Sniff sniff_image(const std::string &path)
{
    static const struct { uint64_t size; const char *name; } floppies[] = {
        { 163840, "160 KB" }, { 184320, "180 KB" }, { 327680, "320 KB" },
        { 368640, "360 KB" }, { 737280, "720 KB" }, { 1228800, "1.2 MB" },
        { 1474560, "1.44 MB" }, { 1720320, "1.68 MB DMF" },
        { 1763328, "1.72 MB" }, { 2949120, "2.88 MB" },
    };
    Sniff sn;
    std::error_code ec;
    uint64_t size = fs::file_size(u8p(path), ec);
    std::vector<uint8_t> b(0x9400);
    std::ifstream f(u8p(path), std::ios::binary);
    std::string ext = u8s(u8p(path).extension());

    for (char &c : ext) {
        c = (char)std::tolower((unsigned char)c);
    }
    f.read((char *)b.data(), (std::streamsize)b.size());
    b.resize((size_t)std::max<std::streamsize>(0, f.gcount()));

    if (has_at(b, 0, "QFI\xfb")) {
        sn.what = "a qcow2 disk image";
    } else if (has_at(b, 0, "QED")) {
        sn.what = "a QED disk image";
    } else if (has_at(b, 0, "vhdxfile")) {
        sn.what = "a VHDX disk image";
    } else if (has_at(b, 0, "conectix")) {
        sn.what = "a VHD disk image";
    } else if (has_at(b, 0, "KDMV") || has_at(b, 0, "# Disk DescriptorFile")) {
        sn.what = "a VMDK disk image";
    } else if (has_at(b, 0x40, "\x7f\x10\xda\xbe")) {
        sn.what = "a VirtualBox disk image";
    } else if (has_at(b, 0x8001, "CD001") || has_at(b, 0x8001, "BEA01") ||
               has_at(b, 0x8001, "NSR0")) {
        sn.kind = MEDIA_DISC;
        sn.what = "a CD/DVD image";
    } else if (has_at(b, 0x9319, "CD001") || has_at(b, 0x9311, "CD001")) {
        sn.kind = MEDIA_DISC;
        sn.what = "a raw CD image with 2352-byte sectors (a .bin that needs its "
                  ".cue; QEMU may not read it as a CD)";
    } else {
        for (const auto &fl : floppies) {
            if (size == fl.size) {
                sn.kind = MEDIA_FLOPPY;
                sn.what = std::string("a ") + fl.name + " floppy image";
            }
        }
        if (sn.what.empty()) {
            bool mbr = b.size() >= 512 && b[510] == 0x55 && b[511] == 0xaa;
            if (ext == ".iso" || ext == ".cdr" || ext == ".toast") {
                sn.kind = MEDIA_DISC;
                sn.what = "a CD/DVD image, by its name";
            } else if (mbr) {
                sn.what = "a raw disk image with a partition table";
            } else if (ext == ".ima" || ext == ".vfd" || ext == ".flp") {
                sn.kind = MEDIA_FLOPPY;
                sn.what = "a floppy image, by its name";
            } else {
                sn.what = "a raw image";
            }
        }
    }
    return sn;
}

/* one place an image could go, and how well it fits there */
struct Dest {
    std::string label;          /* what the row says                  */
    std::string note;           /* what is in it now, or "new"        */
    int tier;                   /* 0 recommended, 1 fits, 2 other     */
    PickTarget t;
};

static struct {
    bool open = false;
    bool appear = false;
    std::string path;
    Sniff sn;
    bool read_only = false;
    std::vector<Dest> dests;
} ap;

void open_attach_prompt(const std::string &path)
{
    std::error_code ec;

    if (!fs::is_regular_file(u8p(path), ec)) {
        toast(basename_of(path) + " is not a file that can go in a drive", false);
        return;
    }
    ap = {};
    ap.open = ap.appear = true;
    ap.path = path;
    ap.sn = sniff_image(path);
    ap.read_only = ap.sn.kind == MEDIA_DISC;

    /* the drives that are there */
    media.refresh(true);
    for (int i = 0; i < media.n; i++) {
        const QImguiMedia &m = media.raw[i];
        Dest d;
        d.t = change_target(m.device, m.id, m.label, m.model);
        d.label = std::string(m.label) + "  (" + (m.model ? m.model : "?") + ")";
        d.note = m.inserted && m.file ? "holds " + basename_of(m.file) : "empty";
        d.tier = d.t.kind != ap.sn.kind ? 2 : m.inserted ? 1 : 0;
        if (m.locked && m.inserted) {
            d.note += ", locked by the guest";
        }
        ap.dests.push_back(d);
    }
    /* and new ones, on the buses the machine has */
    QImguiBus *buses = nullptr;
    int nb = qimgui_buses(&buses);
    bool usb = false;
    std::vector<std::string> scsi;
    std::string usb_bus;
    for (int i = 0; i < nb; i++) {
        if (buses[i].kind == QIMGUI_BUS_USB && !usb) {
            usb = true;
            usb_bus = buses[i].name;
        } else if (buses[i].kind == QIMGUI_BUS_SCSI) {
            scsi.push_back(buses[i].name);
        }
    }
    qimgui_buses_free(buses, nb);
    auto plug = [](int what, const std::string &bus, const std::string &label,
                   MediaKind k, int tier) {
        Dest d;
        d.t.what = PICK_PLUG;
        d.t.plug = what;
        d.t.bus = bus;
        d.t.kind = k;
        d.t.label = label;
        d.label = label;
        d.note = "plugged in new";
        d.tier = tier;
        ap.dests.push_back(d);
    };
    if (usb) {
        plug(QIMGUI_PLUG_USB_STORAGE, usb_bus, "a new usb flash drive", MEDIA_DISK,
             ap.sn.kind == MEDIA_DISK ? 0 : 2);
    }
    for (const std::string &b : scsi) {
        std::string on = scsi.size() > 1 ? " on " + b : "";
        plug(QIMGUI_PLUG_SCSI_HD, b, "a new scsi disk" + on, MEDIA_DISK,
             ap.sn.kind == MEDIA_DISK ? 0 : 2);
        plug(QIMGUI_PLUG_SCSI_CD, b, "a new scsi cd drive" + on, MEDIA_DISC,
             ap.sn.kind == MEDIA_DISC ? 0 : 2);
    }
    std::stable_sort(ap.dests.begin(), ap.dests.end(),
                     [](const Dest &a, const Dest &b) { return a.tier < b.tier; });
    if (ap.dests.empty()) {
        ap.open = false;
        toast("this machine has no drive an image can go in", false);
    }
}

static void panel_attach()
{
    if (!ap.open) {
        return;
    }
    if (ap.appear) {
        ImGui::SetNextWindowFocus();
        ap.appear = false;
    }
    place_center("attach an image##panel", 460, 400);
    if (begin_panel("attach an image##panel", &ap.open, aqua,
                    ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize)) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + S(420));
        path_text(ap.path.c_str(), ink);
        cute(("it looks like " + ap.sn.what).c_str());
        ImGui::PopTextWrapPos();
        ImGui::Checkbox("read-only", &ap.read_only);
        static const char *heads[] = {
            "recommended", "also fits (takes the place of what is in it)",
            "anywhere else",
        };
        int last = -1;
        for (size_t i = 0; i < ap.dests.size(); i++) {
            const Dest &d = ap.dests[i];
            if (d.tier != last) {
                dashed_rule();
                label(heads[d.tier]);
                last = d.tier;
            }
            std::string row = d.label + "##d" + std::to_string(i);
            ImGui::PushStyleColor(ImGuiCol_Text, d.tier == 2 ? ink_soft : ink);
            bool go;
            {
                FontScope fs(d.tier == 0 ? SANS_BOLD : SANS, px::body);
                go = ImGui::Selectable(row.c_str(), false, 0, ImVec2(S(420), 0));
            }
            ImGui::PopStyleColor();
            ImGui::SameLine(S(260));
            {
                FontScope fs(SANS, px::small);
                ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
                ImGui::TextUnformatted(d.note.c_str());
                ImGui::PopStyleColor();
            }
            if (go) {
                Dest pick = d;
                std::string path = ap.path;
                bool ro = ap.read_only;
                ap.open = false;
                pick_now(pick.t, path, ro);
                break;
            }
        }
        dashed_rule();
        if (button("cancel")) {
            ap.open = false;
        }
    }
    end_panel();
}

static void fp_pick(const std::string &file)
{
    State &s = st();
    char *err, *id = nullptr;

    if (fp.t.what == PICK_PLUG) {
        err = qimgui_hotplug(fp.t.plug, fp.t.bus.empty() ? nullptr : fp.t.bus.c_str(),
                             file.c_str(), fp.read_only, &id);
    } else {
        err = qimgui_media_change(fp.has_device ? fp.device.c_str() : nullptr,
                                  fp.has_id ? fp.id.c_str() : nullptr,
                                  file.c_str(), fp.read_only);
    }
    if (err) {
        fp.error = err;
        toast(std::string(fp.t.what == PICK_PLUG ? "plugging in failed: "
                                                 : "change failed: ") + err, false);
        qimgui_free(err);
        return;
    }
    if (fp.t.what == PICK_PLUG) {
        toast(basename_of(file) + " is plugged in as " + (id ? id : "?"));
        qimgui_free(id);
    } else {
        toast(basename_of(file) + " is in " + fp.label);
    }
    add_recent(fp.kind, file);
    s.set.last_dir = fp.cwd;
    save_settings();
    media.refresh(true);
    fp.open = false;
}

static void panel_file_picker()
{
    if (!fp.open) {
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(S(620), S(500)), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(),
                            ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
    if (fp.refocus) {
        ImGui::SetNextWindowFocus();
        fp.refocus = false;
    }
    std::string title = "an image for " + fp.label + "##picker";
    if (begin_panel(title.c_str(), &fp.open, aqua)) {
        fs::path cwd = u8p(fp.cwd);

        if (button("up")) {
            fp_list(u8s(cwd.parent_path()));
        }
#ifdef _WIN32
        {
            DWORD drives = GetLogicalDrives();
            for (int d = 0; d < 26; d++) {
                if (drives & (1u << d)) {
                    char lbl[4] = { (char)('A' + d), ':', 0, 0 };
                    ImGui::SameLine();
                    if (button(lbl)) {
                        std::string root = std::string(lbl) + "\\";
                        fp_list(root);
                    }
                }
            }
        }
#endif
        ImGui::SetNextItemWidth(-FLT_MIN);
        {
            FontScope fs(TERM, term_px());
            if (ImGui::InputText("##path", fp.path, sizeof(fp.path),
                                 ImGuiInputTextFlags_EnterReturnsTrue)) {
                std::error_code ec;
                fs::path p = u8p(fp.path);
                if (fs::is_directory(p, ec)) {
                    fp_list(fp.path);
                } else if (fs::is_regular_file(p, ec)) {
                    fp_pick(fp.path);
                } else {
                    fp.error = "nothing there";
                }
            }
        }

        float foot = ImGui::GetFrameHeightWithSpacing() * 2 + S(16);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, pink);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(10));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, std::round(S(2)));
        ImGui::BeginChild("##files", ImVec2(0, -foot), ImGuiChildFlags_Borders);
        if (fp.entries.empty()) {
            cute(fp.error.empty() ? "nothing to pick here" : fp.error.c_str());
        }
        for (int i = 0; i < (int)fp.entries.size(); i++) {
            const Entry &e = fp.entries[i];
            std::string row = e.dir ? e.name + "/" : e.name;
            float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
            ImGui::PushID(i);
            ImGui::PushStyleColor(ImGuiCol_Text, e.dir ? lav_ink : ink);
            {
                FontScope fs(e.dir ? SANS_BOLD : SANS, px::body);
                if (ImGui::Selectable(row.c_str(), fp.sel == i,
                                      ImGuiSelectableFlags_AllowDoubleClick)) {
                    std::string full = u8s(u8p(fp.cwd) / u8p(e.name));
                    fp.sel = i;
                    snprintf(fp.path, sizeof(fp.path), "%s", full.c_str());
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        ImGui::PopStyleColor();
                        ImGui::PopID();
                        if (e.dir) {
                            fp_list(full);
                        } else {
                            fp_pick(full);
                        }
                        break;
                    }
                }
            }
            ImGui::PopStyleColor();
            if (!e.dir) {
                std::string sz = human_bytes(e.size);
                FontScope fs(MONO, 13.5f);
                float w = ImGui::CalcTextSize(sz.c_str()).x;
                ImGui::SameLine(right - w);
                ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
                ImGui::TextUnformatted(sz.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();

        if (ImGui::Checkbox("images only", &fp.images_only)) {
            fp_list(fp.cwd);
        }
        ImGui::SameLine();
        ImGui::Checkbox("read-only", &fp.read_only);
        if (!fp.error.empty() && !fp.entries.empty()) {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, error_ink);
            ImGui::TextUnformatted(fp.error.c_str());
            ImGui::PopStyleColor();
        }
        if (button("cancel")) {
            fp.open = false;
        }
        ImGui::SameLine();
        bool can = fp.sel >= 0 && fp.sel < (int)fp.entries.size() &&
                   !fp.entries[fp.sel].dir;
        if (button("insert", BTN_PRIMARY, can)) {
            fp_pick(fp.path);
        }
    }
    end_panel();
}

static void quit_confirm()
{
    if (quit_popup) {
        ImGui::OpenPopup("quit qemu?##confirm");
        quit_popup = false;
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, lav);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(18), S(16)));
    if (ImGui::BeginPopupModal("quit qemu?##confirm", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize |
                               ImGuiWindowFlags_NoTitleBar)) {
        heading("quit qemu?");
        cute("the guest is switched off, not shut down", ink_soft, px::body + 2);
        if (button("stay")) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (button("quit", BTN_DANGER)) {
            ImGui::CloseCurrentPopup();
            qimgui_vm_quit();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void open_about_panel()
{
    g_about_open = true;
}

void open_settings_panel()
{
    st().set.p_settings = true;
}

void draw_panels()
{
    State &s = st();

    native_dialog_poll();

    if (s.set.p_monitor) {
        panel_monitor();
    } else {
        tool_closed(tool_title("monitor", "monitor").c_str());
    }
    if (s.set.p_consoles) {
        panel_consoles();
    } else {
        tool_closed(tool_title("consoles", "consoles").c_str());
    }
    if (s.set.p_settings) {
        panel_settings();
    }
    if (g_about_open) {
        panel_about();
    }
    panel_file_picker();
    panel_attach();
    snapshot_name_dialog();
    quit_confirm();
    if (g_demo_open) {
        ImGui::ShowDemoWindow(&g_demo_open);
    }
}

} /* namespace qimgui */
