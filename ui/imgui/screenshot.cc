/*
 * QEMU Dear ImGui frontend: screenshots
 *
 * What the console shows, saved as PNG, BMP, TGA or PPM, or put on the
 * clipboard as a plain device-independent bitmap that any program that
 * takes pictures can paste (Windows; elsewhere still to come).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <SDL.h>

#include "imgui.h"
#include "frontend.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>
#include <zlib.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace qimgui {

struct Shot {
    int w = 0, h = 0;
    std::vector<uint8_t> rgb;   /* packed R,G,B rows, top first */
};

static std::shared_ptr<Shot> take_shot()
{
    State &s = st();
    int w = 0, h = 0;
    uint8_t *px = qimgui_console_snapshot(s.active, &w, &h);
    if (!px) {
        return nullptr;
    }
    auto shot = std::make_shared<Shot>();
    shot->w = w;
    shot->h = h;
    shot->rgb.assign(px, px + (size_t)w * h * 3);
    qimgui_free(px);
    return shot;
}

static void put32be(std::vector<uint8_t> &v, uint32_t x)
{
    v.push_back(x >> 24);
    v.push_back(x >> 16);
    v.push_back(x >> 8);
    v.push_back(x);
}

static void png_chunk(std::vector<uint8_t> &out, const char *type,
                      const std::vector<uint8_t> &data)
{
    put32be(out, (uint32_t)data.size());
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    put32be(out, (uint32_t)crc32(0, out.data() + start, (uInt)(out.size() - start)));
}

static bool encode_png(const Shot &s, std::vector<uint8_t> &out)
{
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    std::vector<uint8_t> raw, hdr, z;
    size_t row = (size_t)s.w * 3;

    raw.reserve((row + 1) * s.h);
    for (int y = 0; y < s.h; y++) {
        raw.push_back(0);                   /* filter: none */
        raw.insert(raw.end(), s.rgb.begin() + y * row, s.rgb.begin() + (y + 1) * row);
    }
    uLongf zlen = compressBound((uLong)raw.size());
    z.resize(zlen);
    if (compress2(z.data(), &zlen, raw.data(), (uLong)raw.size(), 6) != Z_OK) {
        return false;
    }
    z.resize(zlen);
    put32be(hdr, s.w);
    put32be(hdr, s.h);
    hdr.insert(hdr.end(), { 8, 2, 0, 0, 0 });   /* 8-bit RGB */
    out.assign(sig, sig + 8);
    png_chunk(out, "IHDR", hdr);
    png_chunk(out, "IDAT", z);
    png_chunk(out, "IEND", {});
    return true;
}

static void put16le(std::vector<uint8_t> &v, uint32_t x)
{
    v.push_back(x);
    v.push_back(x >> 8);
}

static void put32le(std::vector<uint8_t> &v, uint32_t x)
{
    put16le(v, x & 0xffff);
    put16le(v, x >> 16);
}

/* a BITMAPINFOHEADER and its 24-bit rows, bottom first, as BMP and the
 * clipboard's CF_DIB both want them */
static std::vector<uint8_t> dib(const Shot &s)
{
    std::vector<uint8_t> v;
    size_t pitch = ((size_t)s.w * 3 + 3) & ~(size_t)3;

    put32le(v, 40);
    put32le(v, s.w);
    put32le(v, s.h);
    put16le(v, 1);
    put16le(v, 24);
    put32le(v, 0);                          /* BI_RGB */
    put32le(v, (uint32_t)(pitch * s.h));
    put32le(v, 2835);                       /* 72 dpi */
    put32le(v, 2835);
    put32le(v, 0);
    put32le(v, 0);
    for (int y = s.h - 1; y >= 0; y--) {
        const uint8_t *p = s.rgb.data() + (size_t)y * s.w * 3;
        for (int x = 0; x < s.w; x++) {
            v.push_back(p[x * 3 + 2]);
            v.push_back(p[x * 3 + 1]);
            v.push_back(p[x * 3]);
        }
        for (size_t k = (size_t)s.w * 3; k < pitch; k++) {
            v.push_back(0);
        }
    }
    return v;
}

static void encode_bmp(const Shot &s, std::vector<uint8_t> &out)
{
    std::vector<uint8_t> d = dib(s);
    out.clear();
    out.push_back('B');
    out.push_back('M');
    put32le(out, (uint32_t)(14 + d.size()));
    put32le(out, 0);
    put32le(out, 14 + 40);
    out.insert(out.end(), d.begin(), d.end());
}

static void encode_tga(const Shot &s, std::vector<uint8_t> &out)
{
    out.assign(18, 0);
    out[2] = 2;                             /* uncompressed true colour */
    out[12] = s.w & 0xff;
    out[13] = s.w >> 8;
    out[14] = s.h & 0xff;
    out[15] = s.h >> 8;
    out[16] = 24;
    out[17] = 0x20;                         /* rows top first */
    for (size_t i = 0; i < s.rgb.size(); i += 3) {
        out.push_back(s.rgb[i + 2]);
        out.push_back(s.rgb[i + 1]);
        out.push_back(s.rgb[i]);
    }
}

static void encode_ppm(const Shot &s, std::vector<uint8_t> &out)
{
    char hdr[48];
    int n = snprintf(hdr, sizeof hdr, "P6\n%d %d\n255\n", s.w, s.h);
    out.assign(hdr, hdr + n);
    out.insert(out.end(), s.rgb.begin(), s.rgb.end());
}

enum Format { F_PNG, F_BMP, F_TGA, F_PPM };

static const struct { const char *name, *ext; } formats[] = {
    { "PNG image (*.png)", "png" },
    { "Windows bitmap (*.bmp)", "bmp" },
    { "Targa image (*.tga)", "tga" },
    { "Portable pixmap (*.ppm)", "ppm" },
};

static bool write_shot(const Shot &s, const std::string &path, int fmt,
                       std::string *err)
{
    std::vector<uint8_t> out;

    /* a typed extension wins over the type picked in the dialog */
    std::string ext = u8s(u8p(path).extension());
    for (char &c : ext) {
        c = (char)std::tolower((unsigned char)c);
    }
    for (int i = 0; i < 4; i++) {
        if (ext == std::string(".") + formats[i].ext) {
            fmt = i;
        }
    }
    switch (fmt) {
    case F_BMP: encode_bmp(s, out); break;
    case F_TGA: encode_tga(s, out); break;
    case F_PPM: encode_ppm(s, out); break;
    default:
        if (!encode_png(s, out)) {
            *err = "the picture could not be compressed";
            return false;
        }
    }
    std::ofstream f(u8p(path), std::ios::binary);
    f.write((const char *)out.data(), (std::streamsize)out.size());
    if (!f) {
        *err = "could not write " + path;
        return false;
    }
    return true;
}

static std::string shot_name()
{
    State &s = st();
    const char *vm = s.mach.vm_name ? s.mach.vm_name : s.mach.machine;
    char when[32];
    time_t now = time(nullptr);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    strftime(when, sizeof when, "%Y%m%d-%H%M%S", &tmv);
    std::string n = std::string("qemu-") + (vm ? vm : "vm") + "-" + when;
    for (char &c : n) {
        if (!isalnum((unsigned char)c) && c != '-' && c != '_' && c != '.') {
            c = '_';
        }
    }
    return n;
}

void screenshot_save()
{
    State &s = st();
    std::shared_ptr<Shot> shot = take_shot();
    std::error_code ec;

    if (!shot) {
        toast("there is nothing on the screen to save", false);
        return;
    }
    std::vector<DialogFilter> filters;
    for (const auto &f : formats) {
        filters.push_back({ f.name, std::string("*.") + f.ext });
    }
    std::string dir = !s.set.last_dir.empty() ? s.set.last_dir
                                              : u8s(fs::current_path(ec));
    std::string name = shot_name() + ".png";
    bool native = native_save_file(
        "Save a screenshot", filters, dir, name,
        [shot, dir, name](DialogResult r, const std::string &path, int filter) {
            std::string err, p = path;
            if (r == DIALOG_CANCELLED) {
                return;
            }
            if (r == DIALOG_UNAVAILABLE) {
                p = u8s(u8p(dir) / u8p(name));
                filter = F_PNG;
            }
            if (write_shot(*shot, p, filter, &err)) {
                toast("saved " + basename_of(p));
            } else {
                toast(err, false);
            }
        });
    if (!native) {
        std::string err, p = u8s(u8p(dir) / u8p(name));
        if (write_shot(*shot, p, F_PNG, &err)) {
            toast("saved " + p);
        } else {
            toast(err, false);
        }
    }
}

void screenshot_copy()
{
    std::shared_ptr<Shot> shot = take_shot();

    if (!shot) {
        toast("there is nothing on the screen to copy", false);
        return;
    }
#ifdef _WIN32
    std::vector<uint8_t> d = dib(*shot);
    HWND owner = (HWND)ImGui::GetMainViewport()->PlatformHandleRaw;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, d.size());
    if (!mem) {
        toast("not enough memory to copy the picture", false);
        return;
    }
    memcpy(GlobalLock(mem), d.data(), d.size());
    GlobalUnlock(mem);
    if (!OpenClipboard(owner)) {
        GlobalFree(mem);
        toast("the clipboard is busy", false);
        return;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_DIB, mem)) {
        GlobalFree(mem);
        CloseClipboard();
        toast("the picture could not go on the clipboard", false);
        return;
    }
    CloseClipboard();
    char buf[64];
    snprintf(buf, sizeof buf, "copied the screen (%d\xc3\x97%d)", shot->w, shot->h);
    toast(buf);
#else
    toast("copying a picture is only on Windows for now", false);
#endif
}

} /* namespace qimgui */
