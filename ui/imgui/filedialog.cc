/*
 * QEMU Dear ImGui frontend: the host's own file-open dialog
 *
 * Windows: IFileOpenDialog, on a thread of its own so the machine keeps
 * running while it is up, with a "read-only" check box added to it.
 * Linux and the BSDs: the xdg-desktop-portal FileChooser over D-Bus,
 * which GNOME (GTK) and KDE (Qt) desktops both answer and which takes a
 * "read-only" choice as well.  macOS: NSOpenPanel and NSSavePanel as a
 * sheet on the main window (filedialog-mac.m), with a "Read-only" box.
 * Elsewhere, or with no portal running, the caller falls back to the
 * picker drawn in ImGui.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config-host.h"         /* CONFIG_GIO */

#include <SDL.h>

#include "imgui.h"
#include "frontend.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>
#include <thread>
#elif defined(__APPLE__)
#include "filedialog-mac.h"
#elif defined(CONFIG_GIO)
#include <gio/gio.h>
#include <SDL_syswm.h>
#define QIMGUI_PORTAL 1
#endif

namespace qimgui {

static struct {
    std::mutex lock;
    bool busy = false;          /* a dialog is up                      */
    bool finished = false;      /* its answer is waiting for poll      */
    DialogResult result = DIALOG_CANCELLED;
    std::string path;
    bool read_only = false;
    int filter = 0;
    DialogDone done;
    std::function<void(DialogResult, const std::string &, int)> save_done;
} g_dlg;

static void finish(DialogResult r, const std::string &path, bool ro,
                   int filter = 0)
{
    std::lock_guard<std::mutex> g(g_dlg.lock);
    g_dlg.result = r;
    g_dlg.path = path;
    g_dlg.read_only = ro;
    g_dlg.filter = filter;
    g_dlg.finished = true;
}

bool native_dialog_busy()
{
    std::lock_guard<std::mutex> g(g_dlg.lock);
    return g_dlg.busy;
}

void native_dialog_poll()
{
    DialogDone done;
    std::function<void(DialogResult, const std::string &, int)> save_done;
    DialogResult r;
    std::string path;
    bool ro;
    int filter;

    {
        std::lock_guard<std::mutex> g(g_dlg.lock);
        if (!g_dlg.finished) {
            return;
        }
        g_dlg.finished = false;
        g_dlg.busy = false;
        done = std::move(g_dlg.done);
        save_done = std::move(g_dlg.save_done);
        r = g_dlg.result;
        path = g_dlg.path;
        ro = g_dlg.read_only;
        filter = g_dlg.filter;
    }
    if (done) {
        done(r, path, ro);
    }
    if (save_done) {
        save_done(r, path, filter);
    }
}

/* ------------------------------------------------------------------ */
#ifdef _WIN32

static std::wstring wide(const std::string &s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) {
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    }
    return w;
}

static std::string narrow(const wchar_t *w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) {
        WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    }
    return s;
}

enum { CHECK_READ_ONLY = 1 };

static void win_dialog(HWND owner, std::wstring title,
                       std::vector<std::wstring> names,
                       std::vector<std::wstring> specs,
                       std::wstring dir, bool ro)
{
    HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED |
                                           COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog *d = nullptr;
    IFileDialogCustomize *c = nullptr;
    DialogResult r = DIALOG_CANCELLED;
    std::string path;
    HRESULT hr;

    hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&d));
    if (FAILED(hr)) {
        r = DIALOG_UNAVAILABLE;
        goto out;
    }
    {
        std::vector<COMDLG_FILTERSPEC> fs(names.size());
        DWORD opt = 0;

        for (size_t i = 0; i < names.size(); i++) {
            fs[i].pszName = names[i].c_str();
            fs[i].pszSpec = specs[i].c_str();
        }
        d->GetOptions(&opt);
        d->SetOptions(opt | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST |
                      FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
        if (!fs.empty()) {
            d->SetFileTypes((UINT)fs.size(), fs.data());
            d->SetFileTypeIndex(1);
        }
        d->SetTitle(title.c_str());
        d->SetOkButtonLabel(L"Insert");
        if (!dir.empty()) {
            IShellItem *folder = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr,
                                                      IID_PPV_ARGS(&folder)))) {
                d->SetFolder(folder);
                folder->Release();
            }
        }
        if (SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(&c)))) {
            c->AddCheckButton(CHECK_READ_ONLY, L"Read-only", ro ? TRUE : FALSE);
        }
    }
    hr = d->Show(owner);
    if (SUCCEEDED(hr)) {
        IShellItem *item = nullptr;
        if (SUCCEEDED(d->GetResult(&item))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                path = narrow(p);
                CoTaskMemFree(p);
                r = DIALOG_OK;
            }
            item->Release();
        }
        if (c) {
            BOOL b = ro;
            if (SUCCEEDED(c->GetCheckButtonState(CHECK_READ_ONLY, &b))) {
                ro = b != FALSE;
            }
        }
    }
out:
    if (c) {
        c->Release();
    }
    if (d) {
        d->Release();
    }
    if (SUCCEEDED(init)) {
        CoUninitialize();
    }
    finish(r, path, ro);
}

static void win_save(HWND owner, std::wstring title,
                     std::vector<std::wstring> names,
                     std::vector<std::wstring> specs,
                     std::wstring dir, std::wstring name)
{
    HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED |
                                           COINIT_DISABLE_OLE1DDE);
    IFileSaveDialog *d = nullptr;
    DialogResult r = DIALOG_CANCELLED;
    std::string path;
    int filter = 0;

    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&d)))) {
        finish(DIALOG_UNAVAILABLE, "", false);
        if (SUCCEEDED(init)) {
            CoUninitialize();
        }
        return;
    }
    std::vector<COMDLG_FILTERSPEC> fs(names.size());
    DWORD opt = 0;
    for (size_t i = 0; i < names.size(); i++) {
        fs[i].pszName = names[i].c_str();
        fs[i].pszSpec = specs[i].c_str();
    }
    d->GetOptions(&opt);
    d->SetOptions(opt | FOS_OVERWRITEPROMPT | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
    if (!fs.empty()) {
        d->SetFileTypes((UINT)fs.size(), fs.data());
        d->SetFileTypeIndex(1);
        /* the extension follows the type picked: "*.png" -> "png" */
        d->SetDefaultExtension(specs[0].size() > 2 ? specs[0].c_str() + 2 : L"");
    }
    d->SetTitle(title.c_str());
    d->SetFileName(name.c_str());
    if (!dir.empty()) {
        IShellItem *folder = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr,
                                                  IID_PPV_ARGS(&folder)))) {
            d->SetFolder(folder);
            folder->Release();
        }
    }
    if (SUCCEEDED(d->Show(owner))) {
        IShellItem *item = nullptr;
        UINT idx = 1;
        d->GetFileTypeIndex(&idx);
        filter = (int)idx - 1;
        if (SUCCEEDED(d->GetResult(&item))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                path = narrow(p);
                CoTaskMemFree(p);
                r = DIALOG_OK;
            }
            item->Release();
        }
    }
    d->Release();
    if (SUCCEEDED(init)) {
        CoUninitialize();
    }
    finish(r, path, false, filter);
}

static bool start_save(const std::string &title,
                       const std::vector<DialogFilter> &filters,
                       const std::string &dir, const std::string &name)
{
    HWND owner = (HWND)ImGui::GetMainViewport()->PlatformHandleRaw;
    std::vector<std::wstring> names, specs;

    for (const DialogFilter &f : filters) {
        names.push_back(wide(f.name));
        specs.push_back(wide(f.patterns));
    }
    std::string d = dir;
    for (char &ch : d) {
        if (ch == '/') {
            ch = '\\';
        }
    }
    std::thread(win_save, owner, wide(title), std::move(names), std::move(specs),
                wide(d), wide(name)).detach();
    return true;
}

static bool start(const std::string &title,
                  const std::vector<DialogFilter> &filters,
                  const std::string &dir, bool ro)
{
    HWND owner = (HWND)ImGui::GetMainViewport()->PlatformHandleRaw;
    std::vector<std::wstring> names, specs;

    for (const DialogFilter &f : filters) {
        names.push_back(wide(f.name));
        specs.push_back(wide(f.patterns));
    }
    std::string d = dir;
    for (char &ch : d) {
        if (ch == '/') {
            ch = '\\';
        }
    }
    /* the dialog is modal to the main window, but it runs on a thread of
     * its own: on this one it would stop the machine while it is up */
    std::thread(win_dialog, owner, wide(title), std::move(names),
                std::move(specs), wide(d), ro).detach();
    return true;
}

/* ------------------------------------------------------------------ */
#elif defined(QIMGUI_PORTAL)

#define PORTAL_BUS   "org.freedesktop.portal.Desktop"
#define PORTAL_PATH  "/org/freedesktop/portal/desktop"
#define PORTAL_FC    "org.freedesktop.portal.FileChooser"
#define PORTAL_REQ   "org.freedesktop.portal.Request"

static struct {
    GDBusConnection *bus = nullptr;
    guint sub = 0;
    std::string handle;
    bool ro = false;
} g_portal;

/* portal globs are case-sensitive: "*.iso" becomes "*.[iI][sS][oO]" */
static std::string any_case(const std::string &glob)
{
    std::string out;
    for (unsigned char ch : glob) {
        if (g_ascii_isalpha(ch)) {
            out += '[';
            out += (char)g_ascii_tolower(ch);
            out += (char)g_ascii_toupper(ch);
            out += ']';
        } else {
            out += (char)ch;
        }
    }
    return out;
}

static GVariant *portal_filter(const DialogFilter &f)
{
    GVariantBuilder globs;
    gchar **pats = g_strsplit(f.patterns.c_str(), ";", -1);

    g_variant_builder_init(&globs, G_VARIANT_TYPE("a(us)"));
    for (int i = 0; pats[i]; i++) {
        if (!pats[i][0]) {
            continue;
        }
        std::string g = strcmp(pats[i], "*.*") == 0 ? "*" : any_case(pats[i]);
        g_variant_builder_add(&globs, "(us)", 0, g.c_str());
    }
    g_strfreev(pats);
    return g_variant_new("(s@a(us))", f.name.c_str(),
                         g_variant_builder_end(&globs));
}

static void portal_done(DialogResult r, const std::string &path, bool ro)
{
    if (g_portal.sub) {
        g_dbus_connection_signal_unsubscribe(g_portal.bus, g_portal.sub);
        g_portal.sub = 0;
    }
    finish(r, path, ro);
}

static std::vector<std::string> g_portal_filters;   /* names, for save */

static void on_response(GDBusConnection *, const gchar *, const gchar *,
                        const gchar *, const gchar *, GVariant *params,
                        gpointer)
{
    guint32 code = 2;
    GVariant *results = nullptr;
    std::string path;
    bool ro = g_portal.ro;
    int filter = 0;

    g_variant_get(params, "(u@a{sv})", &code, &results);
    if (code == 0 && results) {
        const gchar **uris = nullptr;
        GVariant *choices = nullptr;

        if (g_variant_lookup(results, "uris", "^a&s", &uris) && uris && uris[0]) {
            gchar *fn = g_filename_from_uri(uris[0], nullptr, nullptr);
            if (fn) {
                path = fn;
                g_free(fn);
            }
        }
        g_free(uris);
        GVariant *cf = nullptr;
        if (g_variant_lookup(results, "current_filter", "@(sa(us))", &cf)) {
            const gchar *fname = nullptr;
            g_variant_get_child(cf, 0, "&s", &fname);
            for (size_t i = 0; fname && i < g_portal_filters.size(); i++) {
                if (g_portal_filters[i] == fname) {
                    filter = (int)i;
                }
            }
            g_variant_unref(cf);
        }
        if (g_variant_lookup(results, "choices", "@a(ss)", &choices)) {
            GVariantIter it;
            const gchar *id, *val;
            g_variant_iter_init(&it, choices);
            while (g_variant_iter_next(&it, "(&s&s)", &id, &val)) {
                if (strcmp(id, "readonly") == 0) {
                    ro = strcmp(val, "true") == 0;
                }
            }
            g_variant_unref(choices);
        }
    }
    if (results) {
        g_variant_unref(results);
    }
    if (g_portal.sub) {
        g_dbus_connection_signal_unsubscribe(g_portal.bus, g_portal.sub);
        g_portal.sub = 0;
    }
    finish(code == 0 && !path.empty() ? DIALOG_OK : DIALOG_CANCELLED, path, ro,
           filter);
}

static void on_called(GObject *src, GAsyncResult *res, gpointer)
{
    GError *err = nullptr;
    GVariant *ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src),
                                                  res, &err);
    if (!ret) {
        /* no portal on this session bus: the ImGui picker instead */
        g_error_free(err);
        portal_done(DIALOG_UNAVAILABLE, "", g_portal.ro);
        return;
    }
    /* an old portal may answer on a request path other than the one
     * asked for with handle_token: follow it */
    const gchar *h = nullptr;
    g_variant_get(ret, "(&o)", &h);
    if (h && g_portal.handle != h) {
        g_dbus_connection_signal_unsubscribe(g_portal.bus, g_portal.sub);
        g_portal.handle = h;
        g_portal.sub = g_dbus_connection_signal_subscribe(
            g_portal.bus, PORTAL_BUS, PORTAL_REQ, "Response",
            g_portal.handle.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE,
            on_response, nullptr, nullptr);
    }
    g_variant_unref(ret);
}

static std::string parent_window()
{
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    if (SDL_GetWindowWMInfo(st().win, &wm)) {
#if defined(SDL_VIDEO_DRIVER_X11)
        if (wm.subsystem == SDL_SYSWM_X11) {
            char buf[32];
            snprintf(buf, sizeof buf, "x11:%lx", (unsigned long)wm.info.x11.window);
            return buf;
        }
#endif
    }
    /* Wayland needs an xdg-foreign handle; without one the dialog is
     * simply not parented */
    return "";
}

static bool portal_call(const char *method, const std::string &title,
                        const std::vector<DialogFilter> &filters,
                        const std::string &dir, bool ro, const std::string *name);

static bool start(const std::string &title,
                  const std::vector<DialogFilter> &filters,
                  const std::string &dir, bool ro)
{
    return portal_call("OpenFile", title, filters, dir, ro, nullptr);
}

static bool start_save(const std::string &title,
                       const std::vector<DialogFilter> &filters,
                       const std::string &dir, const std::string &name)
{
    return portal_call("SaveFile", title, filters, dir, false, &name);
}

static bool portal_call(const char *method, const std::string &title,
                        const std::vector<DialogFilter> &filters,
                        const std::string &dir, bool ro, const std::string *name)
{
    GVariantBuilder opts, flist, choices, none;
    GError *err = nullptr;
    char token[32];

    if (!g_portal.bus) {
        g_portal.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
        if (!g_portal.bus) {
            g_error_free(err);
            return false;
        }
    }
    snprintf(token, sizeof token, "qemu%u", g_random_int());
    {
        /* the request object's path is known in advance; listen on it
         * before calling, or a fast answer is lost */
        std::string sender = g_dbus_connection_get_unique_name(g_portal.bus) + 1;
        for (char &ch : sender) {
            if (ch == '.') {
                ch = '_';
            }
        }
        g_portal.handle = std::string(PORTAL_PATH "/request/") + sender + "/" + token;
    }
    g_portal.ro = ro;
    g_portal.sub = g_dbus_connection_signal_subscribe(
        g_portal.bus, PORTAL_BUS, PORTAL_REQ, "Response",
        g_portal.handle.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE,
        on_response, nullptr, nullptr);

    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string(token));
    g_variant_builder_add(&opts, "{sv}", "modal", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&opts, "{sv}", "accept_label",
                          g_variant_new_string(name ? "Save" : "Insert"));
    if (name) {
        g_variant_builder_add(&opts, "{sv}", "current_name",
                              g_variant_new_string(name->c_str()));
    }
    g_portal_filters.clear();
    for (const DialogFilter &f : filters) {
        g_portal_filters.push_back(f.name);
    }
    if (!filters.empty()) {
        g_variant_builder_init(&flist, G_VARIANT_TYPE("a(sa(us))"));
        for (const DialogFilter &f : filters) {
            g_variant_builder_add_value(&flist, portal_filter(f));
        }
        g_variant_builder_add(&opts, "{sv}", "filters", g_variant_builder_end(&flist));
        g_variant_builder_add(&opts, "{sv}", "current_filter", portal_filter(filters[0]));
    }
    if (!dir.empty()) {
        g_variant_builder_add(&opts, "{sv}", "current_folder",
                              g_variant_new_bytestring(dir.c_str()));
    }
    if (!name) {
        g_variant_builder_init(&choices, G_VARIANT_TYPE("a(ssa(ss)s)"));
        g_variant_builder_init(&none, G_VARIANT_TYPE("a(ss)"));
        g_variant_builder_add(&choices, "(ss@a(ss)s)", "readonly", "Read-only",
                              g_variant_builder_end(&none), ro ? "true" : "false");
        g_variant_builder_add(&opts, "{sv}", "choices", g_variant_builder_end(&choices));
    }

    g_dbus_connection_call(g_portal.bus, PORTAL_BUS, PORTAL_PATH, PORTAL_FC,
                           method,
                           g_variant_new("(ss@a{sv})", parent_window().c_str(),
                                         title.c_str(), g_variant_builder_end(&opts)),
                           G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE,
                           G_MAXINT, nullptr, on_called, nullptr);
    return true;
}

/* ------------------------------------------------------------------ */
#elif defined(__APPLE__)

/* on the main thread, from the panel's completion handler */
static void mac_done(void *, int r, const char *path, bool ro, int filter)
{
    finish(r == QIMGUI_MAC_OK ? DIALOG_OK : DIALOG_CANCELLED,
           path ? path : "", ro, filter);
}

static bool mac_panel(const std::string &title,
                      const std::vector<DialogFilter> &filters,
                      const std::string &dir, const char *name, bool ro)
{
    std::vector<const char *> names, patterns;
    QImguiMacPanel p = {};

    for (const DialogFilter &f : filters) {
        names.push_back(f.name.c_str());
        patterns.push_back(f.patterns.c_str());
    }
    p.window = ImGui::GetMainViewport()->PlatformHandleRaw;
    p.title = title.c_str();
    p.names = names.data();
    p.patterns = patterns.data();
    p.nfilters = (int)filters.size();
    p.dir = dir.c_str();
    p.name = name;
    p.read_only = ro;
    /* the panel copies all of this before it returns */
    return qimgui_mac_file_panel(&p, mac_done, nullptr);
}

static bool start(const std::string &title,
                  const std::vector<DialogFilter> &filters,
                  const std::string &dir, bool ro)
{
    return mac_panel(title, filters, dir, nullptr, ro);
}

static bool start_save(const std::string &title,
                       const std::vector<DialogFilter> &filters,
                       const std::string &dir, const std::string &name)
{
    return mac_panel(title, filters, dir, name.c_str(), false);
}

/* ------------------------------------------------------------------ */
#else   /* no GIO */

static bool start(const std::string &, const std::vector<DialogFilter> &,
                  const std::string &, bool)
{
    return false;
}

static bool start_save(const std::string &, const std::vector<DialogFilter> &,
                       const std::string &, const std::string &)
{
    return false;
}

#endif

bool native_open_file(const std::string &title,
                      const std::vector<DialogFilter> &filters,
                      const std::string &start_dir, bool read_only,
                      DialogDone done)
{
    {
        std::lock_guard<std::mutex> g(g_dlg.lock);
        if (g_dlg.busy) {
            return true;        /* one is up already; it has the focus */
        }
        g_dlg.busy = true;
        g_dlg.finished = false;
        g_dlg.done = std::move(done);
        g_dlg.save_done = nullptr;
    }
    if (!start(title, filters, start_dir, read_only)) {
        std::lock_guard<std::mutex> g(g_dlg.lock);
        g_dlg.busy = false;
        g_dlg.done = nullptr;
        return false;
    }
    return true;
}

bool native_save_file(const std::string &title,
                      const std::vector<DialogFilter> &filters,
                      const std::string &start_dir, const std::string &name,
                      std::function<void(DialogResult, const std::string &, int)> done)
{
    {
        std::lock_guard<std::mutex> g(g_dlg.lock);
        if (g_dlg.busy) {
            return true;
        }
        g_dlg.busy = true;
        g_dlg.finished = false;
        g_dlg.done = nullptr;
        g_dlg.save_done = std::move(done);
    }
    if (!start_save(title, filters, start_dir, name)) {
        std::lock_guard<std::mutex> g(g_dlg.lock);
        g_dlg.busy = false;
        g_dlg.save_done = nullptr;
        return false;
    }
    return true;
}

} /* namespace qimgui */
