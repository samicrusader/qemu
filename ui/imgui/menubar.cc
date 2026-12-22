/*
 * QEMU Dear ImGui frontend: menus written once, for two menu bars
 *
 * panels.cc writes the menus in ImGui's immediate-mode way, through the
 * m* calls here, and most of the time those are just ImGui's own.  On
 * macOS the same code is also read for the menu bar at the top of the
 * screen:
 *
 *  - a record pass, as a menu there is about to open, runs the code with
 *    every submenu "open" and keeps what it says as a tree, which
 *    menubar-mac.m turns into NSMenus;
 *  - a pick there is kept until the next frame, when a fire pass runs
 *    the code again with only the picked item's menus open and only that
 *    item saying it was clicked.
 *
 * So what an item does still runs where it always has: in a frame, with
 * the BQL.  An item is known by its path of labels, as written ("##"
 * parts and all), with a count for the same label twice in one menu.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "imgui.h"
#include "frontend.h"

#include <map>
#include <string>
#include <vector>

#ifdef __APPLE__
#include "menubar-mac.h"
#endif

namespace qimgui {

enum Mode { M_IMGUI, M_RECORD, M_FIRE };
static Mode g_mode = M_IMGUI;

struct Node {
    enum Kind { ITEM, SUB, SEP, NOTE } kind = ITEM;
    std::string key;                    /* the label as written         */
    std::string shortcut, tip;
    bool checked = false, enabled = true;
    std::vector<std::string> path;      /* ITEM: how to find it again   */
    std::vector<Node> kids;             /* SUB                          */
};

/* a menu that is open while the code is read */
struct Level {
    Node *node = nullptr;               /* record: where items go       */
    bool on_path = false;               /* fire: the picked item's way  */
    std::map<std::string, int> seen;    /* labels so far, for repeats   */
    std::vector<std::string> path;
};

static std::vector<Level> g_levels;
static Node g_root;
static Node *g_last;                    /* for mtip()                   */
static std::vector<std::string> g_fire; /* the picked item's path       */
static bool g_fired;

static std::string step(Level &l, const char *label)
{
    int n = l.seen[label]++;
    return n ? std::string(label) + "\x1f" + std::to_string(n)
             : std::string(label);
}

bool mb_describing()
{
    return g_mode != M_IMGUI;
}

bool mb_open(const char *label)
{
    Level &p = g_levels.back();
    Level l;

    l.path = p.path;
    l.path.push_back(step(p, label));
    if (g_mode == M_RECORD) {
        p.node->kids.emplace_back();
        Node &n = p.node->kids.back();
        n.kind = Node::SUB;
        n.key = label;
        g_last = &n;
        l.node = &n;
        g_levels.push_back(std::move(l));
        return true;
    }
    /* fire: open only the menus the picked item is in */
    size_t d = l.path.size();
    if (!p.on_path || g_fired || d >= g_fire.size() ||
        g_fire[d - 1] != l.path.back()) {
        return false;
    }
    l.on_path = true;
    g_levels.push_back(std::move(l));
    return true;
}

void mend()
{
    if (g_mode == M_IMGUI) {
        ImGui::EndMenu();
    } else {
        g_levels.pop_back();
    }
}

bool mitem(const char *label, const char *shortcut, bool selected,
           bool enabled)
{
    if (g_mode == M_IMGUI) {
        return ImGui::MenuItem(label, shortcut, selected, enabled);
    }
    Level &p = g_levels.back();
    std::string s = step(p, label);
    if (g_mode == M_RECORD) {
        p.node->kids.emplace_back();
        Node &n = p.node->kids.back();
        n.key = label;
        n.shortcut = shortcut ? shortcut : "";
        n.checked = selected;
        n.enabled = enabled;
        n.path = p.path;
        n.path.push_back(s);
        g_last = &n;
        return false;
    }
    if (p.on_path && !g_fired && enabled &&
        p.path.size() + 1 == g_fire.size() && g_fire.back() == s) {
        g_fired = true;
        return true;
    }
    return false;
}

bool mitem(const char *label, const char *shortcut, bool *p_selected,
           bool enabled)
{
    if (g_mode == M_IMGUI) {
        return ImGui::MenuItem(label, shortcut, p_selected, enabled);
    }
    bool r = mitem(label, shortcut, p_selected && *p_selected, enabled);
    if (r && p_selected) {
        *p_selected = !*p_selected;
    }
    return r;
}

void msep()
{
    if (g_mode == M_IMGUI) {
        ImGui::Separator();
    } else if (g_mode == M_RECORD) {
        g_levels.back().node->kids.emplace_back();
        g_levels.back().node->kids.back().kind = Node::SEP;
        g_last = nullptr;
    }
}

void mnote(const char *text)
{
    if (g_mode == M_IMGUI) {
        ImGui::BeginDisabled();
        ImGui::MenuItem(text);
        ImGui::EndDisabled();
    } else if (g_mode == M_RECORD) {
        g_levels.back().node->kids.emplace_back();
        Node &n = g_levels.back().node->kids.back();
        n.kind = Node::NOTE;
        n.key = text;
        n.enabled = false;
        g_last = &n;
    }
}

void mtip(const char *text)
{
    if (g_mode == M_RECORD && g_last && text) {
        g_last->tip = text;
    }
}

/* ------------------------------------------------------------------ */
#ifdef __APPLE__

static bool g_installed;
static bool g_fire_pending;
static std::vector<std::vector<std::vector<std::string>>> g_actions;

/* "eject##m2" -> "eject" */
static std::string shown(const std::string &key)
{
    size_t h = key.find("##");
    return h == std::string::npos ? key : key.substr(0, h);
}

/* "ctrl+alt+shift+d" -> 'd' and its modifiers; false if it isn't one */
static bool parse_shortcut(const std::string &sc, std::string *key,
                           unsigned *mods)
{
    std::vector<std::string> parts;
    size_t a = 0;

    if (sc.empty()) {
        return false;
    }
    while (a <= sc.size()) {
        size_t b = sc.find('+', a);
        parts.push_back(sc.substr(a, b == std::string::npos ? b : b - a));
        if (b == std::string::npos) {
            break;
        }
        a = b + 1;
    }
    *mods = 0;
    for (size_t i = 0; i + 1 < parts.size(); i++) {
        const std::string &m = parts[i];
        if (m == "ctrl" || m == "right ctrl" || m == "lctrl" || m == "rctrl") {
            *mods |= QIMGUI_MAC_MOD_CTRL;
        } else if (m == "alt" || m == "lalt" || m == "ralt") {
            *mods |= QIMGUI_MAC_MOD_ALT;
        } else if (m == "shift" || m == "lshift" || m == "rshift") {
            *mods |= QIMGUI_MAC_MOD_SHIFT;
        } else if (m == "cmd" || m == "gui") {
            *mods |= QIMGUI_MAC_MOD_CMD;
        } else {
            return false;
        }
    }
    *key = parts.back();
    return key->size() == 1;
}

/* read every menu, with the BQL as a frame would have it */
static void record_all()
{
    bool take = !qimgui_have_lock();

    if (take) {
        qimgui_lock();
    }
    g_root = Node();
    g_root.kind = Node::SUB;
    g_levels.clear();
    g_levels.emplace_back();
    g_levels.back().node = &g_root;
    g_last = nullptr;
    g_mode = M_RECORD;
    menu_bodies();
    g_mode = M_IMGUI;
    g_levels.clear();
    g_last = nullptr;
    if (take) {
        qimgui_unlock();
    }
}

static void build(void *menu, const Node &n, int top,
                  std::vector<std::vector<std::string>> &acts)
{
    bool sep = false, any = false;

    for (const Node &k : n.kids) {
        if (k.kind == Node::SEP) {
            sep = any;          /* none first, last or twice running */
            continue;
        }
        if (sep) {
            qimgui_mac_menu_separator(menu);
            sep = false;
        }
        any = true;
        std::string t = shown(k.key);
        const char *tip = k.tip.empty() ? nullptr : k.tip.c_str();
        switch (k.kind) {
        case Node::NOTE:
            qimgui_mac_menu_item(menu, t.c_str(), nullptr, 0, false, false,
                                 tip, -1);
            break;
        case Node::SUB: {
            void *sub = qimgui_mac_menu_submenu(menu, t.c_str(),
                                                !k.kids.empty(), tip);
            build(sub, k, top, acts);
            break;
        }
        default: {
            std::string key;
            unsigned mods = 0;
            bool has = parse_shortcut(k.shortcut, &key, &mods);
            int id = (int)acts.size();
            acts.push_back(k.path);
            qimgui_mac_menu_item(menu, t.c_str(), has ? key.c_str() : nullptr,
                                 mods, k.checked, k.enabled, tip,
                                 (top << 16) | id);
            break;
        }
        }
    }
}

static void on_populate(void *, int top, void *menu)
{
    record_all();
    int i = 0;
    for (const Node &k : g_root.kids) {
        if (k.kind != Node::SUB) {
            continue;
        }
        if (i++ == top) {
            if (top < (int)g_actions.size()) {
                g_actions[top].clear();
                build(menu, k, top, g_actions[top]);
            }
            return;
        }
    }
}

static void on_activate(void *, int action)
{
    int top = action >> 16, id = action & 0xffff;

    if (top < (int)g_actions.size() && id < (int)g_actions[top].size()) {
        g_fire = g_actions[top][id];
        g_fire_pending = true;
    }
}

/* the application menu's own two, for the panels the help and tools
 * menus open; read by the next frame, on this same (main) thread */
static void on_about(void *)
{
    open_about_panel();
}

static void on_settings(void *)
{
    open_settings_panel();
}

static void install()
{
    static const QImguiMacMenuOps ops = { on_populate, on_activate,
                                          on_about, on_settings };
    std::vector<std::string> titles;
    std::vector<const char *> ptrs;
    int help = -1;

    record_all();
    for (const Node &k : g_root.kids) {
        if (k.kind == Node::SUB) {
            if (shown(k.key) == "help") {
                help = (int)titles.size();
            }
            titles.push_back(shown(k.key));
        }
    }
    for (const std::string &t : titles) {
        ptrs.push_back(t.c_str());
    }
    g_actions.assign(titles.size(), {});
    g_installed = qimgui_mac_menubar_install(ptrs.data(), (int)ptrs.size(),
                                             help, &ops, nullptr);
}

void native_menus_frame()
{
    bool want = st().set.native_menus;

    if (want && !g_installed) {
        install();
    } else if (!want && g_installed) {
        qimgui_mac_menubar_remove();
        g_installed = false;
    }
    if (g_fire_pending) {
        g_fire_pending = false;
        g_fired = false;
        g_levels.clear();
        g_levels.emplace_back();
        g_levels.back().on_path = true;
        g_mode = M_FIRE;
        menu_bodies();
        g_mode = M_IMGUI;
        g_levels.clear();
        g_fire.clear();
    }
}

bool native_menus_on()
{
    return g_installed;
}

#else

void native_menus_frame()
{
}

bool native_menus_on()
{
    return false;
}

#endif

} /* namespace qimgui */
