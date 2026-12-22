/*
 * QEMU Dear ImGui display: the bars around the screen
 *
 * The button row under the menu bar (power, reset, pause, Ctrl+Alt+Del,
 * full screen, detach, the panels), the status bar (the mode and frame
 * rate, then an icon per disk, removable drive, disc drive, network card
 * and sound device, then the guest keyboard's lamps), and the menu bar's
 * own indicators: machine power, disk access and the last POST code on
 * two little 7-segment digits, as a POST card would show it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "imgui.h"
#include "imgui_internal.h"     /* BeginViewportSideBar() */
#include "frontend.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

using namespace ml;

namespace qimgui {

static const ImGuiWindowFlags bar_flags =
    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
    ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollbar |
    ImGuiWindowFlags_NoScrollWithMouse;

float toolbar_height()
{
    return std::round(S(30));
}

float statusbar_height()
{
    return std::round(S(30));
}

static void tooltip(const char *text)
{
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort) &&
        tip_begin()) {
        {
            FontScope fs(SANS, px::small);
            ImGui::TextUnformatted(text);
        }
        tip_end();
    }
}

/* ------------------------------------------------------------------ */
/* Devices                                                            */

void update_devices()
{
    State &s = st();
    double now = ImGui::GetTime();
    QImguiDevice *d;
    int n = qimgui_devices(&d);
    std::vector<Device> nd;

    for (int i = 0; i < n; i++) {
        Device x;
        x.kind = d[i].kind;
        x.label = d[i].label ? d[i].label : "?";
        x.model = d[i].model ? d[i].model : "";
        x.has_device = d[i].device != nullptr;
        x.has_id = d[i].id != nullptr;
        x.device = d[i].device ? d[i].device : "";
        x.id = d[i].id ? d[i].id : "";
        x.file = d[i].file ? d[i].file : "";
        x.present = d[i].present;
        x.locked = d[i].locked;
        x.read_only = d[i].read_only;
        x.a = d[i].act_a;
        x.b = d[i].act_b;
        x.bytes_a = d[i].bytes_a;
        x.bytes_b = d[i].bytes_b;
        bool net = x.kind == QIMGUI_DEV_NET;
        uint64_t ca = net ? x.a : x.bytes_a, cb = net ? x.b : x.bytes_b;
        x.rate_t = now;
        x.base_a = ca;
        x.base_b = cb;
        for (const Device &o : s.devices) {
            if (o.kind == x.kind && o.label == x.label) {
                x.active_t = o.active_t;
                x.read_t = o.read_t;
                x.write_t = o.write_t;
                if (o.a != x.a || o.b != x.b) {
                    x.active_t = now;
                }
                if (x.kind == QIMGUI_DEV_SOUND ? x.a != 0 : o.a != x.a) {
                    x.read_t = now;
                }
                if (x.kind != QIMGUI_DEV_SOUND && o.b != x.b) {
                    x.write_t = now;
                }
                /* a rate over half a second at least, so it reads steadily */
                x.rate_t = o.rate_t;
                x.base_a = o.base_a;
                x.base_b = o.base_b;
                x.rate_a = o.rate_a;
                x.rate_b = o.rate_b;
                double dt = now - o.rate_t;
                if (dt >= 0.5) {
                    x.rate_a = ca >= o.base_a ? (ca - o.base_a) / dt : 0;
                    x.rate_b = cb >= o.base_b ? (cb - o.base_b) / dt : 0;
                    x.rate_t = now;
                    x.base_a = ca;
                    x.base_b = cb;
                }
                break;
            }
        }
        nd.push_back(x);
    }
    qimgui_devices_free(d, n);
    s.devices.swap(nd);
}

/* ------------------------------------------------------------------ */
/* The button row                                                     */

static bool tool_button(const char *id, Icon ic, const char *tip, ImU32 col,
                        bool on = false)
{
    float sz = std::round(S(24));
    ImVec2 p = ImGui::GetCursorScreenPos();
    bool pressed = ImGui::InvisibleButton(id, ImVec2(sz, sz));
    bool hov = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float r = std::round(S(6));

    if (hov || on) {
        dl->AddRectFilled(p, ImVec2(p.x + sz, p.y + sz),
                          held ? aqua_deep : on ? aqua : pink_deep, r);
        dl->AddRect(p, ImVec2(p.x + sz, p.y + sz), chr, r, std::max(1.0f, S(1.5f)));
    }
    icon(dl, ic, ImVec2(p.x + sz * 0.5f, p.y + sz * 0.5f), std::round(S(15)), col);
    tooltip(tip);
    ImGui::SameLine();
    return pressed;
}

static void tool_gap()
{
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = std::round(S(10)), h = std::round(S(24));

    dl->AddLine(ImVec2(std::floor(p.x + w * 0.5f) + 0.5f, p.y + S(4)),
                ImVec2(std::floor(p.x + w * 0.5f) + 0.5f, p.y + h - S(4)),
                lav_deep, 1.0f);
    ImGui::Dummy(ImVec2(w, h));
    ImGui::SameLine();
}

static float indicators_width();
static void draw_indicators(float right, float cy, float top, float bottom);

void draw_toolbar()
{
    State &s = st();
    ImGuiViewport *vp = ImGui::GetMainViewport();
    bool running = qimgui_vm_running();

    ImGui::PushStyleColor(ImGuiCol_WindowBg, lav);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(std::round(S(8)), std::round(S(3))));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(std::round(S(2)), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    if (ImGui::BeginViewportSideBar("##toolbar", vp, ImGuiDir_Up,
                                    toolbar_height(), bar_flags)) {
        bool inds = indicators_in_toolbar();
        float rule = std::round(S(2)), ind_pad = std::round(S(14));
        if (inds) {
            /* under the buttons: the dark block, then the lavender over it
             * with its top-right corner rounded into the dark */
            ImDrawList *bl = ImGui::GetWindowDrawList();
            ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
            float r = std::round(S(10));
            float x0 = std::round(wp.x + ws.x - indicators_width() - ind_pad * 2);
            bl->AddRectFilled(ImVec2(x0 - r, wp.y), ImVec2(wp.x + ws.x, wp.y + ws.y), chr);
            bl->AddRectFilled(ImVec2(wp.x, wp.y), ImVec2(x0, wp.y + ws.y - rule), lav,
                              r, ImDrawFlags_RoundCornersTopRight);
        }
        if (tool_button("##power", IC_POWER, "power button", pink_ink)) {
            qimgui_vm_powerdown();
        }
        if (tool_button("##reset", IC_RESET, "reset", aqua_ink)) {
            qimgui_vm_reset();
        }
        if (tool_button("##pause", running ? IC_PAUSE : IC_PLAY,
                        running ? "pause" : "resume", lav_ink, !running)) {
            qimgui_vm_set_paused(running);
        }
        tool_gap();
        if (tool_button("##cad", IC_CAD, "send ctrl+alt+del", ink)) {
            qimgui_send_ctrl_alt_del();
        }
        tool_gap();
        if (tool_button("##fs", IC_FULLSCREEN, "full screen", ink, s.fullscreen)) {
            set_fullscreen(!s.fullscreen);
        }
        bool det = s.views[s.active].detached;
        if (tool_button("##detach", IC_DETACH,
                        det ? "put the console back" : "detach the console",
                        ink, det)) {
            set_detached(s.active, !det);
        }
        tool_gap();
        if (tool_button("##mon", IC_MONITOR, "monitor", ink, s.set.p_monitor)) {
            s.set.p_monitor = !s.set.p_monitor;
            save_settings();
        }
        tool_gap();
        if (tool_button("##shot", IC_CAMERA, "screenshot: click to save, "
                        "right-click to copy", ink)) {
            screenshot_save();
        }
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
            screenshot_copy();
        }
        ImGui::NewLine();

        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
        float t = std::round(S(2));
        dl->AddRectFilled(ImVec2(wp.x, wp.y + ws.y - t), ImVec2(wp.x + ws.x, wp.y + ws.y), chr);
        if (inds) {
            draw_indicators(wp.x + ws.x - ind_pad, wp.y + (ws.y - rule) * 0.5f,
                            wp.y, wp.y + ws.y);
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor();
}

/* ------------------------------------------------------------------ */
/* The status bar                                                     */

static bool is_usb(const std::string &model)
{
    return model.find("usb") != std::string::npos;
}

static bool is_sd(const std::string &model)
{
    return model.rfind("sd-card", 0) == 0 || model == "sd";
}

static Icon kind_icon(int kind, const std::string &model)
{
    switch (kind) {
    case QIMGUI_DEV_REMOVABLE:
        return is_usb(model) ? IC_USB : is_sd(model) ? IC_SD : IC_FLOPPY;
    case QIMGUI_DEV_DISC:      return IC_DISC;
    case QIMGUI_DEV_NET:       return IC_NET;
    case QIMGUI_DEV_SOUND:     return IC_SOUND;
    default:                   return IC_HDD;
    }
}

static const char *kind_name(int kind, const std::string &model)
{
    switch (kind) {
    case QIMGUI_DEV_REMOVABLE:
        return is_usb(model) ? "usb drive" : is_sd(model) ? "sd card" :
               model.find("floppy") != std::string::npos ? "floppy drive" :
               "removable drive";
    case QIMGUI_DEV_DISC:      return "disc drive";
    case QIMGUI_DEV_NET:       return "network";
    case QIMGUI_DEV_SOUND:     return "sound";
    default:                   return "fixed disk";
    }
}

/* a small mono tag on the status bar; returns its width */
static float status_tag(ImDrawList *dl, float x, float cy, const char *text,
                        ImU32 fill, ImU32 ink_col, const char *tip)
{
    float fs = S(12);
    ImVec2 ts = text_size(MONO, fs, text);
    ImVec2 pad(std::round(S(6)), std::round(S(1)));
    ImVec2 a(std::round(x), std::round(cy - ts.y * 0.5f - pad.y));
    ImVec2 b(a.x + ts.x + pad.x * 2, a.y + ts.y + pad.y * 2);

    dl->AddRectFilled(a, b, fill, S(4));
    text_at(dl, MONO, fs, ImVec2(a.x + pad.x, a.y + pad.y), ink_col, text);
    if (ImGui::IsMouseHoveringRect(a, b) && tip_begin()) {
        {
            FontScope f(SANS, px::small);
            ImGui::TextUnformatted(tip);
        }
        tip_end();
    }
    return b.x - a.x;
}

static void status_icon(ImDrawList *dl, Icon ic, ImVec2 c, bool present,
                        bool active, ImU32 active_col)
{
    float sz = std::round(S(14));

    if (active) {
        dl->AddCircleFilled(c, S(9), (active_col & 0x00ffffff) | 0x38000000u);
    }
    icon(dl, ic, c, sz, active ? active_col : present ? pink : grey);
}

/* the little lights under a status icon: reading (or receiving) on the
 * left in aqua, writing (or sending) on the right in pink; one light for
 * a device that only goes one way */
static void activity_lights(ImDrawList *dl, float cx, float y, bool pair,
                            bool a_on, bool b_on)
{
    float w = std::round(S(6)), h = std::round(S(3)), sp = std::round(S(2));
    if (!pair) {
        float x0 = std::round(cx - w * 0.5f);
        lamp(dl, ImVec2(x0, y), ImVec2(x0 + w, y + h), led_aqua, a_on);
        return;
    }
    float x0 = std::round(cx - w - sp * 0.5f);
    lamp(dl, ImVec2(x0, y), ImVec2(x0 + w, y + h), led_aqua, a_on);
    x0 = std::round(cx + sp * 0.5f);
    lamp(dl, ImVec2(x0, y), ImVec2(x0 + w, y + h), led_on, b_on);
}

/* the guest keyboard's locks, drawn as keycaps: 1, A and a down arrow */
static void lock_cap(ImDrawList *dl, ImVec2 c, int which, ImU32 col)
{
    float w = std::round(S(13)), h = std::round(S(11));
    ImVec2 a(std::round(c.x - w * 0.5f), std::round(c.y - h * 0.5f));
    ImVec2 b(a.x + w, a.y + h);
    float t = std::max(1.0f, std::round(S(1.2f)));

    dl->AddRect(a, b, col, S(2.5f), t);
    dl->AddLine(ImVec2(a.x + S(2), b.y - S(2)), ImVec2(b.x - S(2), b.y - S(2)),
                (col & 0x00ffffff) | 0x60000000u, 1.0f);
    if (which == 2) {
        float x = std::round(c.x) + 0.5f, top = a.y + S(2.5f), bot = b.y - S(3.5f);
        dl->AddLine(ImVec2(x, top), ImVec2(x, bot), col, t);
        dl->AddTriangleFilled(ImVec2(x - S(2.5f), bot - S(2)), ImVec2(x + S(2.5f), bot - S(2)),
                              ImVec2(x, bot + S(0.5f)), col);
        return;
    }
    const char *g = which == 0 ? "1" : "A";
    ImVec2 ts = text_size(MONO, S(9.5f), g);
    text_at(dl, MONO, S(9.5f), ImVec2(std::round(c.x - ts.x * 0.5f),
                                      std::round(c.y - ts.y * 0.5f - S(0.5f))), col, g);
}

static std::string per_second(double bytes);

/* what a device's status says, in a tooltip or pinned */
static void device_status(const Device &d)
{
    FontScope f2(SANS, px::small);
    ImGui::Text("%s: %s", kind_name(d.kind, d.model), d.label.c_str());
    if (!d.file.empty()) {
        FontScope f3(TERM, term_px());
        ImGui::TextUnformatted(basename_of(d.file).c_str());
    } else if (!d.present) {
        ImGui::TextUnformatted(d.kind == QIMGUI_DEV_NET ? "unplugged" : "empty");
    }
    if (d.kind == QIMGUI_DEV_NET && d.present) {
        FontScope f3(MONO, 13.0f);
        ImGui::Text("%.0f packets/s in \xc2\xb7 %.0f out", d.rate_a, d.rate_b);
    } else if (d.kind != QIMGUI_DEV_SOUND && d.present) {
        FontScope f3(MONO, 13.0f);
        ImGui::Text("reading %s \xc2\xb7 writing %s", per_second(d.rate_a).c_str(),
                    per_second(d.rate_b).c_str());
    }
}

static std::string pin_key(const Device &d)
{
    return std::to_string(d.kind) + ":" + d.label;
}

/* where each device's tooltip last showed, so a click can leave it there */
static std::map<std::string, ImVec2> g_tip_pos;
static std::map<std::string, int> g_tip_frame;

static void pinned_hint()
{
    FontScope f2(SANS, px::small);
    ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
    ImGui::TextUnformatted("click its icon again to put this away");
    ImGui::PopStyleColor();
}

/* the tooltips left up by a click on their icons: the same tooltip, where
 * it was, kept there relative to the main window (frontend.cc moves them
 * with it while the OS has it in a drag) */
void draw_pinned()
{
    State &s = st();
    ImGuiViewport *mv = ImGui::GetMainViewport();

    if (!s.chrome || s.fullscreen || s.minimized) {
        return;
    }
    for (auto it = s.pinned.begin(); it != s.pinned.end();) {
        const Device *d = nullptr;
        for (const Device &x : s.devices) {
            if (pin_key(x) == *it) {
                d = &x;
            }
        }
        if (!d) {
            s.pin_off.erase(*it);
            it = s.pinned.erase(it);    /* unplugged */
            continue;
        }
        ImVec2 off = s.pin_off.count(*it) ? s.pin_off[*it] : ImVec2(d->icon_x - mv->Pos.x,
                                                                   s.bar_top - mv->Pos.y + S(34));
        ImGuiWindowClass wc;
        wc.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoDecoration |
                                      ImGuiViewportFlags_NoTaskBarIcon |
                                      ImGuiViewportFlags_NoFocusOnAppearing |
                                      ImGuiViewportFlags_NoFocusOnClick |
                                      ImGuiViewportFlags_NoInputs;
        ImGui::SetNextWindowClass(&wc);
        std::string name = "##pinned" + *it;
        ImVec2 at;
        if (!rides_main(name.c_str(), off, &at)) {
            ImGui::SetNextWindowPos(ImVec2(std::round(at.x), std::round(at.y)),
                                    ImGuiCond_Always);
        }
        ImGui::PushStyleColor(ImGuiCol_WindowBg, tip_bg);
        ImGui::PushStyleColor(ImGuiCol_Border, tip_edge);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                            ImVec2(std::round(S(10)), std::round(S(7))));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ImGui::GetStyle().PopupRounding);
        if (ImGui::Begin(name.c_str(), nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs)) {
            ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
            ImGui::PushStyleColor(ImGuiCol_Text, ink);
            device_status(*d);
            pinned_hint();
            ImGui::PopStyleColor();
        }
        ImGui::End();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
        ++it;
    }
}

/* a pinned status's place on the desktop for the main window's client
 * area at (x, y); false if it is not one */
bool pinned_pos(const char *window_name, float x, float y, ImVec2 *pos)
{
    State &s = st();
    const char *tag = "##pinned";
    if (strncmp(window_name, tag, strlen(tag)) != 0) {
        return false;
    }
    auto it = s.pin_off.find(window_name + strlen(tag));
    if (it == s.pin_off.end()) {
        return false;
    }
    *pos = ImVec2(std::round(x + it->second.x), std::round(y + it->second.y));
    return true;
}

static std::string per_second(double bytes)
{
    static const char *units[] = { "B", "KB", "MB", "GB" };
    int u = 0;
    char buf[32];

    while (bytes >= 1024 && u < 3) {
        bytes /= 1024;
        u++;
    }
    snprintf(buf, sizeof buf, u ? "%.1f %s/s" : "%.0f %s/s", bytes, units[u]);
    return buf;
}

static void device_popup(Device &d)
{
    {
        FontScope fs(SANS_BOLD, px::label);
        ImGui::TextUnformatted(d.label.c_str());
    }
    {
        FontScope fs(MONO, 13.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
        ImGui::Text("%s \xc2\xb7 %s", kind_name(d.kind, d.model), d.model.c_str());
        ImGui::PopStyleColor();
    }
    if (!d.file.empty()) {
        {
            FontScope fs(TERM, term_px());
            ImGui::PushStyleColor(ImGuiCol_Text, ink);
            ImGui::TextUnformatted(basename_of(d.file).c_str());
            ImGui::PopStyleColor();
        }
        if (ImGui::IsItemHovered() && tip_begin()) {
            {
                /* closed before tip_end(): its PopFont must come first */
                FontScope fs(TERM, term_px());
                ImGui::TextWrapped("%s", d.file.c_str());
            }
            tip_end();
        }
    }
    ImGui::Spacing();
    ImGui::Separator();
    switch (d.kind) {
    case QIMGUI_DEV_REMOVABLE:
    case QIMGUI_DEV_DISC:
        if (ImGui::MenuItem(d.present ? "change image..." : "insert image...")) {
            open_file_picker(d.has_device ? d.device.c_str() : nullptr,
                             d.has_id ? d.id.c_str() : nullptr, d.label.c_str(),
                             d.model.c_str());
        }
        recent_items(d.has_device ? d.device.c_str() : nullptr,
                     d.has_id ? d.id.c_str() : nullptr, d.label.c_str(),
                     d.model.c_str());
        if (ImGui::MenuItem("eject", nullptr, false, d.present)) {
            media_eject(d.has_device ? d.device.c_str() : nullptr,
                        d.has_id ? d.id.c_str() : nullptr, d.label.c_str());
        }
        if (d.locked) {
            ImGui::BeginDisabled();
            ImGui::MenuItem("tray locked by guest");
            ImGui::EndDisabled();
        }
        break;
    case QIMGUI_DEV_NET:
        if (ImGui::MenuItem("cable plugged in", nullptr, d.present)) {
            char *err = qimgui_net_set_link(d.label.c_str(), !d.present);
            if (err) {
                toast(std::string("link: ") + err, false);
                qimgui_free(err);
            }
            st().dev_poll = -10;
        }
        break;
    default:
        ImGui::BeginDisabled();
        ImGui::MenuItem(d.kind == QIMGUI_DEV_SOUND ? "sound card" : "fixed disk");
        ImGui::EndDisabled();
        break;
    }
}

void draw_statusbar()
{
    State &s = st();
    ImGuiViewport *vp = ImGui::GetMainViewport();
    double now = ImGui::GetTime();

    ImGui::PushStyleColor(ImGuiCol_WindowBg, chr);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(std::round(S(12)), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    if (ImGui::BeginViewportSideBar("##statusbar", vp, ImGuiDir_Down,
                                    statusbar_height(), bar_flags)) {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
        float cy = wp.y + ws.y * 0.5f;
        float fs = S(13.5f);
        s.bar_top = wp.y;
        const View &v = s.views[s.active];
        char buf[64];

        /* left: the mode and the frame rate */
        snprintf(buf, sizeof(buf), "%d\xc3\x97%d", v.w, v.h);
        ImVec2 ts = text_size(MONO, fs, buf);
        float x = wp.x + S(12);
        ImGui::SetCursorScreenPos(ImVec2(x - S(4), wp.y));
        if (ImGui::InvisibleButton("##res", ImVec2(ts.x + S(8), ws.y))) {
            snap_one_to_one();
        }
        bool res_hot = ImGui::IsItemHovered();
        item_tip("the window back to the size that shows this 1:1");
        text_at(dl, MONO, fs, ImVec2(x, cy - ts.y * 0.5f), res_hot ? aqua : pink, buf);
        x += ts.x + S(12);
        snprintf(buf, sizeof(buf), "%.0f fps", v.fps);
        ts = text_size(MONO, fs, buf);
        text_at(dl, MONO, fs, ImVec2(x, cy - ts.y * 0.5f), aqua, buf);
        x += ts.x + S(14);

        /* the accelerator, and how busy the guest CPU keeps it */
        x += status_tag(dl, x, cy, s.mach.accel ? s.mach.accel : "?", lav, lav_ink,
                        "accelerator") + S(6);
        if (qimgui_vm_running() && s.busy >= 0) {
            snprintf(buf, sizeof(buf), "busy %.0f%%", s.busy);
            x += status_tag(dl, x, cy, buf, s.busy >= 95 ? pink_deep : aqua_deep, ink,
                            "guest CPU: share of time not idle. Pegged near 100%, "
                            "the guest wants more than the host gives it and "
                            "likely runs slower than the real machine");
        } else if (qimgui_vm_running()) {
            x += status_tag(dl, x, cy, "busy --", aqua_deep, ink,
                            "guest CPU: measuring");
        } else {
            x += status_tag(dl, x, cy, qimgui_vm_state(), led_off, pink,
                            "the guest's clock is stopped");
        }
        float left_end = x;

        /* right: devices, capture, keyboard lamps; laid out from the right */
        float slot = std::round(S(22)), gap = std::round(S(10));
        static const char *led_names[3] = { "num", "caps", "scrl" };
        static const uint32_t led_bits[3] = { QIMGUI_LED_NUM, QIMGUI_LED_CAPS,
                                              QIMGUI_LED_SCROLL };
        float lamp_w = std::round(S(9)), lamp_h = std::round(S(4));
        float cap_slot = std::round(S(18));
        float leds_w = 3 * cap_slot, leds_bare = leds_w;
        (void)led_names;
        static const int order[] = { QIMGUI_DEV_DISK, QIMGUI_DEV_REMOVABLE,
                                     QIMGUI_DEV_DISC, QIMGUI_DEV_NET,
                                     QIMGUI_DEV_SOUND };
        float dev_w = 0;
        int last_kind = -1;
        for (int k : order) {
            for (const Device &d : s.devices) {
                if (d.kind == k) {
                    if (last_kind >= 0 && last_kind != k) {
                        dev_w += gap;
                    }
                    dev_w += slot;
                    last_kind = k;
                }
            }
        }
        float cap_w = slot * 2;
        float total = dev_w + (dev_w > 0 ? gap * 2 : 0) + cap_w + gap * 2 + leds_w;
        float right = wp.x + ws.x - S(12);
        /* narrow window: the lamps lose their labels before anything overlaps */
        bool led_labels = right - total >= left_end + gap * 2;
        if (!led_labels) {
            total += leds_bare - leds_w;
        }
        x = std::max(right - total, left_end + gap * 2);

        last_kind = -1;
        int idx = 0;
        for (int k : order) {
            for (Device &d : s.devices) {
                if (d.kind != k) {
                    continue;
                }
                if (last_kind >= 0 && last_kind != k) {
                    x += gap;
                }
                last_kind = k;
                ImGui::SetCursorScreenPos(ImVec2(x, wp.y));
                ImGui::PushID(idx++);
                /* left: keep the status up; right: the device's menu */
                bool pinned = s.pinned.count(pin_key(d)) != 0;
                if (ImGui::InvisibleButton("##dev", ImVec2(slot, ws.y))) {
                    std::string key = pin_key(d);
                    if (pinned) {
                        s.pinned.erase(key);
                        s.pin_off.erase(key);
                    } else {
                        /* where its tooltip is showing, or would show */
                        ImGuiViewport *mv = ImGui::GetMainViewport();
                        ImVec2 at = g_tip_frame.count(key) &&
                                    ImGui::GetFrameCount() - g_tip_frame[key] <= 2
                                    ? g_tip_pos[key]
                                    : ImVec2(ImGui::GetIO().MousePos.x + S(16),
                                             ImGui::GetIO().MousePos.y + S(16));
                        s.pin_off[key] = ImVec2(at.x - mv->Pos.x, at.y - mv->Pos.y);
                        s.pinned.insert(key);
                    }
                    pinned = !pinned;
                }
                bool has_menu = d.kind != QIMGUI_DEV_DISK;
                if (has_menu && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                    ImGui::OpenPopup("##devmenu");
                }
                d.icon_x = x + slot * 0.5f;
                bool active = now - d.active_t < 0.15;
                float icy = std::round(cy - S(3.5f));
                status_icon(dl, kind_icon(d.kind, d.model), ImVec2(d.icon_x, icy),
                            d.present, active,
                            d.kind == QIMGUI_DEV_NET ? led_aqua : led_on);
                if (pinned) {
                    dl->AddLine(ImVec2(x + S(3), wp.y + S(1)), ImVec2(x + slot - S(3), wp.y + S(1)),
                                aqua, std::round(S(2)));
                }
                activity_lights(dl, d.icon_x, std::round(wp.y + ws.y - S(7)),
                                d.kind != QIMGUI_DEV_SOUND,
                                now - d.read_t < 0.12, now - d.write_t < 0.12);
                if (!pinned && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort) &&
                    !ImGui::IsPopupOpen("##devmenu") && tip_begin()) {
                    device_status(d);
                    {
                        FontScope f2(SANS, px::small);
                        ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
                        ImGui::TextUnformatted(has_menu
                            ? "click to keep this up \xc2\xb7 right-click for its menu"
                            : "click to keep this up");
                        ImGui::PopStyleColor();
                    }
                    g_tip_pos[pin_key(d)] = ImGui::GetWindowPos();
                    g_tip_frame[pin_key(d)] = ImGui::GetFrameCount();
                    tip_end();
                }
                {
                    ImGuiWindowClass wc;
                    wc.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoAutoMerge;
                    ImGui::SetNextWindowClass(&wc);
                }
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                                    ImVec2(std::round(S(12)), std::round(S(9))));
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                                    ImVec2(std::round(S(8)), std::round(S(5))));
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                    ImVec2(std::round(S(6)), std::round(S(4))));
                bool menu_open = ImGui::BeginPopup("##devmenu");
                ImGui::PopStyleVar(3);
                if (menu_open) {
                    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                                        ImVec2(std::round(S(8)), std::round(S(5))));
                    device_popup(d);
                    ImGui::PopStyleVar();
                    ImGui::EndPopup();
                }
                ImGui::PopID();
                x += slot;
            }
        }
        if (dev_w > 0) {
            x += gap;
            dl->AddLine(ImVec2(std::floor(x) + 0.5f, wp.y + S(5)),
                        ImVec2(std::floor(x) + 0.5f, wp.y + ws.y - S(5)),
                        bezel_hi, 1.0f);
            x += gap;
        }

        /* who has the keyboard and the mouse */
        bool kb = s.kb_target >= 0, absm = qimgui_mouse_absolute(s.active);
        ImGui::SetCursorScreenPos(ImVec2(x, wp.y));
        /* left click: keyboard capture off and on */
        if (ImGui::InvisibleButton("##kb", ImVec2(slot, ws.y))) {
            s.kb_off = !s.kb_off;
            toast(s.kb_off ? "the keyboard stays with the interface; click it to give it back"
                           : "the keyboard goes to the guest again");
        }
        status_icon(dl, IC_KEYBOARD, ImVec2(x + slot * 0.5f, std::round(cy - S(3.5f))),
                    !s.kb_off, kb, led_on);
        if (s.kb_off) {
            /* struck through while it is off */
            ImVec2 c(x + slot * 0.5f, std::round(cy - S(3.5f)));
            dl->AddLine(ImVec2(c.x - S(8), c.y + S(6)), ImVec2(c.x + S(8), c.y - S(6)),
                        error_ink, std::round(S(2)));
        }
        activity_lights(dl, x + slot * 0.5f, std::round(wp.y + ws.y - S(7)), false, kb, false);
        tooltip(s.kb_off ? "keyboard capture is off: click to turn it back on"
                : kb ? "the keyboard goes to the guest; click to keep it for the interface"
                     : "the keyboard is the interface's: focus the screen to type into the guest");
        x += slot;
        ImGui::SetCursorScreenPos(ImVec2(x, wp.y));
        ImGui::InvisibleButton("##ms", ImVec2(slot, ws.y));
        status_icon(dl, IC_MOUSE, ImVec2(x + slot * 0.5f, std::round(cy - S(3.5f))), true,
                    s.grabbed, led_on);
        activity_lights(dl, x + slot * 0.5f, std::round(wp.y + ws.y - S(7)), false,
                        s.grabbed, false);
        {
            char tip[96];
            if (s.grabbed) {
                snprintf(tip, sizeof(tip), "mouse grabbed: %s+g lets go", grab_hint());
            } else {
                snprintf(tip, sizeof(tip), "%s mouse", absm ? "absolute" : "relative");
            }
            tooltip(tip);
        }
        x += slot + gap;
        dl->AddLine(ImVec2(std::floor(x) + 0.5f, wp.y + S(5)),
                    ImVec2(std::floor(x) + 0.5f, wp.y + ws.y - S(5)), bezel_hi, 1.0f);
        x += gap;

        /* the guest keyboard's lamps, under keycaps that say which is which */
        for (int i = 0; i < 3; i++) {
            bool lit = (s.leds & led_bits[i]) != 0;
            float cx = x + cap_slot * 0.5f;
            lock_cap(dl, ImVec2(cx, std::round(cy - S(3.5f))), i, lit ? led_aqua : grey);
            ImVec2 la(std::round(cx - lamp_w * 0.5f), std::round(wp.y + ws.y - S(7)));
            lamp(dl, la, ImVec2(la.x + lamp_w, la.y + lamp_h), led_aqua, lit);
            if (ImGui::IsMouseHoveringRect(ImVec2(x, wp.y), ImVec2(x + cap_slot, wp.y + ws.y)) &&
                tip_begin()) {
                {
                    FontScope f(SANS, px::small);
                    ImGui::Text("%s lock is %s", i == 0 ? "num" : i == 1 ? "caps" : "scroll",
                                lit ? "on" : "off");
                }
                tip_end();
            }
            x += cap_slot;
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor();
}

/* guest time as s.mmm, m:ss.mmm or h:mm:ss.mmm */
static void post_time(char *buf, size_t len, int64_t ns)
{
    int64_t ms = ns / 1000000;
    unsigned h = ms / 3600000, m = ms / 60000 % 60;
    double sec = (ms % 60000) / 1000.0;

    if (ms < 60000) {
        snprintf(buf, len, "%.3f s", sec);
    } else if (ms < 3600000) {
        snprintf(buf, len, "%u:%06.3f", m, sec);
    } else {
        snprintf(buf, len, "%u:%02u:%06.3f", h, m, sec);
    }
}

/*
 * The POST indicator's tooltip: the latest codes, newest first, each timed
 * from the reset before it (from QEMU's start before the first one), with
 * repeats of a code in a row folded into one line.
 */
static void post_history_tip(bool have_code, uint8_t code)
{
    enum { ROWS = 16 };
    static QImguiPost h[256];
    size_t n = qimgui_post_history(h, 256), shown = n < ROWS ? n : ROWS;
    bool ports = false;
    char t[32];
    for (size_t i = 1; i < n; i++) {
        ports |= !h[i].reset && h[i].port != h[0].port;
    }
    {
        FontScope fs(SANS, px::small);
        if (!have_code) {
            ImGui::TextUnformatted("no POST code yet");
            return;
        }
        size_t c = 0;
        while (c < n && h[c].reset) {
            c++;
        }
        if (c < n && !ports) {
            ImGui::Text("last POST code: %02Xh, at port %Xh", code, h[c].port);
        } else {
            ImGui::Text("last POST code: %02Xh", code);
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
        ImGui::TextUnformatted("newest first; guest time since reset");
        ImGui::PopStyleColor();
    }
    ImGui::Spacing();
    {
        FontScope fs(MONO, px::small);
        for (size_t i = 0; i < shown; i++) {
            post_time(t, sizeof(t), h[i].when_ns - h[i].base_ns);
            if (h[i].reset) {
                ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
                ImGui::Text("-- reset --  %10s", t);
                ImGui::PopStyleColor();
                continue;
            }
            char rep[16] = "";
            if (h[i].count > 1) {
                snprintf(rep, sizeof(rep), "  x%u", h[i].count);
            }
            if (ports) {
                ImGui::Text("%02X  %4Xh  %10s%s", h[i].code, h[i].port, t, rep);
            } else {
                ImGui::Text("%02X  %10s%s", h[i].code, t, rep);
            }
        }
        if (n > shown) {
            ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
            ImGui::Text("... %zu older", n - shown);
            ImGui::PopStyleColor();
        }
    }
}

/* ------------------------------------------------------------------ */
/* The menu bar's indicators                                          */

/*
 * power, disk and (with a POST card) post, right-aligned to `right` and
 * centred on cy; top..bottom is the band their tooltips answer to.  The
 * width of the whole group comes back from indicators_width().
 */
static float indicators_width()
{
    float lfs = S(12);
    float lamp_w = std::round(S(10));
    float dh = std::round(S(13)), dw = seg7_width(dh), dgap = std::round(S(3));
    float bpad = std::round(S(5));
    float box_w = dw * 2 + dgap + bpad * 2;
    ImVec2 pw = text_size(MONO, lfs, "power"), dk = text_size(MONO, lfs, "disk"),
           ps = text_size(MONO, lfs, "post");

    return pw.x + S(5) + lamp_w + S(14) + dk.x + S(5) + lamp_w +
           (qimgui_post_card_present() ? S(14) + ps.x + S(5) + box_w : 0);
}

static void draw_indicators(float right, float cy, float top, float bottom)
{
    State &s = st();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 wp(0, top);
    float wh = bottom - top;
    double now = ImGui::GetTime();
    float lfs = S(12);
    float lamp_w = std::round(S(10)), lamp_h = std::round(S(6));
    float dh = std::round(S(13)), dw = seg7_width(dh), dgap = std::round(S(3));
    float bpad = std::round(S(5));
    float box_w = dw * 2 + dgap + bpad * 2, box_h = dh + std::round(S(6));
    ImVec2 pw = text_size(MONO, lfs, "power"), dk = text_size(MONO, lfs, "disk"),
           ps = text_size(MONO, lfs, "post");
    /* the POST box only with a POST card in the machine */
    bool card = qimgui_post_card_present();
    float x = right - indicators_width();
    const char *state = qimgui_vm_state();
    bool running = qimgui_vm_running();
    bool paused = !running && (!strcmp(state, "paused") || !strcmp(state, "debug") ||
                               !strcmp(state, "suspended"));
    uint8_t code;
    bool have_code = qimgui_post_code(&code);

    /* power: aqua while running, yellow while paused, dark once off */
    text_at(dl, MONO, lfs, ImVec2(x, cy - pw.y * 0.5f), grey, "power");
    x += pw.x + S(5);
    {
        ImVec2 a(x, std::round(cy - lamp_h * 0.5f));
        lamp(dl, a, ImVec2(a.x + lamp_w, a.y + lamp_h),
             running ? led_aqua : term_warn, running || paused);
        if (ImGui::IsMouseHoveringRect(ImVec2(x - pw.x, wp.y), ImVec2(x + lamp_w, wp.y + wh)) &&
            tip_begin()) {
            {
                FontScope fs(SANS, px::small);
                ImGui::Text("machine: %s", state);
                /* the board's own NVRAM: not disks, so not on the status bar */
                char *nv = qimgui_nvram_files();
                if (nv) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ink_soft);
                    ImGui::TextUnformatted("non-volatile memory:");
                    {
                        /* the sans face draws a backslash as a won sign */
                        FontScope mono(MONO, px::small);
                        ImGui::TextUnformatted(nv);
                    }
                    ImGui::PopStyleColor();
                    qimgui_free(nv);
                }
            }
            tip_end();
        }
    }
    x += lamp_w + S(14);

    text_at(dl, MONO, lfs, ImVec2(x, cy - dk.y * 0.5f), grey, "disk");
    x += dk.x + S(5);
    {
        ImVec2 a(x, std::round(cy - lamp_h * 0.5f));
        lamp(dl, a, ImVec2(a.x + lamp_w, a.y + lamp_h), led_on, now - s.disk_t < 0.08);
    }
    if (!card) {
        return;
    }
    x += lamp_w + S(14);

    /* dark, not even the "--" or ghost segments, until the first code */
    text_at(dl, MONO, lfs, ImVec2(x, cy - ps.y * 0.5f),
            have_code ? grey : (grey & 0x00ffffff) | 0x80000000, "post");
    x += ps.x + S(5);
    {
        ImVec2 a(x, std::round(cy - box_h * 0.5f));
        ImVec2 b(a.x + box_w, a.y + box_h);
        ImU32 off = (led_on & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 0x26);

        dl->AddRectFilled(a, b, IM_COL32(0x1c, 0x1c, 0x1c, 255), S(3));
        dl->AddRect(a, b, bezel_hi, S(3), 1.0f);
        if (have_code) {
            seg7(dl, ImVec2(a.x + bpad, a.y + S(3)), dh, code >> 4, led_on, off);
            seg7(dl, ImVec2(a.x + bpad + dw + dgap, a.y + S(3)), dh, code & 15,
                 led_on, off);
        }
        if (ImGui::IsMouseHoveringRect(a, b) && tip_begin()) {
            post_history_tip(have_code, code);
            tip_end();
        }
    }
}

void menubar_indicators()
{
    ImVec2 wp = ImGui::GetWindowPos();
    float wh = ImGui::GetWindowHeight();

    draw_indicators(wp.x + ImGui::GetWindowWidth() - S(14), wp.y + wh * 0.5f,
                    wp.y, wp.y + wh);
}

/*
 * With the menus in the macOS menu bar the dark bar above the buttons held
 * only the indicators; they go at the end of the button row instead, on a
 * dark block that the title bar runs down into, and the bar goes.
 */
bool indicators_in_toolbar()
{
    return native_menus_on() && st().set.toolbar;
}

} /* namespace qimgui */
