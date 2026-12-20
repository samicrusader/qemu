/*
 * NVIDIA RIVA TNT (NV4) - scan-out of the extended (driver) modes.
 *
 * The VGA core keeps drawing every standard mode (VBIOS text, VGA.SYS).
 * Once CR28 selects a pixel depth the NVIDIA driver's mode is live and the
 * picture comes from here (ref/nv4-rm.md 9):
 *   depth   CR28[1:0] 1 = 8 bpp, 2 = 15/16 (PRAMDAC_GENERAL_CONTROL bit 12 =
 *           565), 3 = 32
 *   width   (CR01 + 1 + CR2D bit 1 * 256) * 8
 *   height  CR12 | CR07 b1 <<8 | CR07 b6 <<9 | CR25 b1 <<10, + 1
 *   pitch   (CR13 | CR19[7:5] << 8) * 8 bytes
 *   start   PCRTC 0x600800 (byte offset)
 *   LUT     the VGA DAC, 8-bit when GENERAL_CONTROL bit 20
 *   cursor  32x32 A1R5G5B5 at CR2F b0 <<24 | CR30[6:0] <<17 |
 *           CR31[7:2] <<11 - in VRAM when CR30 bit 7 is set, else in
 *           instance memory (PRAMIN offset: the 3.68 RM keeps it there,
 *           CR30 = 0, CR31 = 0xCD -> RAMIN 0x19800); enabled by CR31 bit 0,
 *           position PRAMDAC 0x680300 = x | y << 16
 *   overlay PVIDEO, in the PRAMDAC block on NV4 (0x680100 INTR, 0x680200..):
 *           two YUY2/UYVY buffers (START 0x68020C/+4, PITCH 0x680214/+4),
 *           window START/SIZE 0x680230/4, STEP 0x680200 (source pixels per
 *           screen pixel, 11 fraction bits), KEY 0x680240, OVERLAY 0x680244
 *           (1 on, 0x10 colour key, 0x100 YUY2). The RM queues a buffer
 *           by toggling SU_STATE bit 16/20 (queued while SU and OE agree
 *           there); the scanout takes one per vblank, toggling OE bit
 *           16/20 and the done bit 0/4 with a PVIDEO interrupt, which the
 *           RM acks in RM_STATE (3.90 nvcore.vxd C003C4CA); the buffer
 *           taken last stays on screen
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "hw/pci/pci_device.h"
#include "nv4.h"

static void nv4_disp_mode(NV4State *s, int *w, int *h, int *bpp,
                          uint32_t *pitch, uint32_t *start)
{
    uint8_t *cr = s->vga.cr;
    uint32_t gc = nv4_rreg(s, NV_PRAMDAC_GENERAL_CONTROL);

    switch (cr[0x28] & 3) {
    case 1: *bpp = 8; break;
    case 2: *bpp = (gc & 0x1000) ? 16 : 15; break;
    default: *bpp = 32; break;
    }
    *w = (cr[0x01] + 1 + ((cr[0x2d] & 2) ? 256 : 0)) * 8;
    *h = (cr[0x12] | ((cr[0x07] & 2) << 7) | ((cr[0x07] & 0x40) << 3) |
          ((cr[0x25] & 2) << 9)) + 1;
    if (cr[0x09] & 0x80) {
        *h /= 2;                                /* double scan */
    }
    *pitch = (cr[0x13] | ((cr[0x19] & 0xe0) << 3)) * 8;
    *start = nv4_rreg(s, NV_PCRTC_START) & (s->vga.vram_size - 1);
}

static inline uint32_t nv4_pal(NV4State *s, int i)
{
    const uint8_t *p = s->vga.palette + i * 3;

    if (s->disp_dac8) {
        return rgb_to_pixel32(p[0], p[1], p[2]);
    }
    return rgb_to_pixel32(p[0] << 2, p[1] << 2, p[2] << 2);
}

static void nv4_disp_line(NV4State *s, uint32_t *dst, const uint8_t *src,
                          int w, int bpp)
{
    for (int x = 0; x < w; x++) {
        uint32_t v;

        switch (bpp) {
        case 8:
            dst[x] = nv4_pal(s, src[x]);
            break;
        case 15:
            v = lduw_le_p(src + x * 2);
            dst[x] = rgb_to_pixel32(((v >> 10) & 0x1f) << 3,
                                    ((v >> 5) & 0x1f) << 3, (v & 0x1f) << 3);
            break;
        case 16:
            v = lduw_le_p(src + x * 2);
            dst[x] = rgb_to_pixel32(((v >> 11) & 0x1f) << 3,
                                    ((v >> 5) & 0x3f) << 2, (v & 0x1f) << 3);
            break;
        default:
            dst[x] = ldl_le_p(src + x * 4) & 0xffffff;
            break;
        }
    }
}

static bool nv4_cursor(NV4State *s, int *cx, int *cy, uint32_t *addr,
                       bool *vram)
{
    uint8_t *cr = s->vga.cr;
    uint32_t pos = nv4_rreg(s, NV_PRAMDAC_CU_START_POS);

    if (!(cr[0x31] & 1)) {
        return false;
    }
    *addr = ((cr[0x2f] & 1) << 24) | ((cr[0x30] & 0x7f) << 17) |
            ((cr[0x31] >> 2) << 11);
    *vram = !!(cr[0x30] & 0x80);
    *cx = (int16_t)(pos & 0xffff);
    *cy = (int16_t)(pos >> 16);
    return *addr + 2048 <= (*vram ? s->vga.vram_size : NV_PRAMIN_SIZE);
}

static void nv4_cursor_line(NV4State *s, uint32_t *dst, int y, int w,
                            int cx, int cy, uint32_t addr, bool vram)
{
    int r = y - cy;

    if (r < 0 || r >= 32) {
        return;
    }
    for (int c = 0; c < 32; c++) {
        int x = cx + c;
        uint16_t v;
        uint32_t rgb;

        if (x < 0 || x >= w) {
            continue;
        }
        if (vram) {
            v = lduw_le_p(s->vga.vram_ptr + addr + (r * 32 + c) * 2);
        } else {
            uint32_t a = addr + (r * 32 + c) * 2;

            v = nv4_ramin_rd32(s, a) >> ((a & 2) * 8);
        }
        rgb = rgb_to_pixel32(((v >> 10) & 0x1f) << 3, ((v >> 5) & 0x1f) << 3,
                             (v & 0x1f) << 3);
        if (v & 0x8000) {
            dst[x] = rgb;
        } else if (v & 0x7fff) {
            dst[x] ^= rgb;
        }
    }
}

/* ------------------------------------------------------------------ */
/* PVIDEO overlay                                                      */

void nv4_overlay_vblank(NV4State *s)
{
    uint32_t su = nv4_rreg(s, NV_PVIDEO_SU_STATE);
    uint32_t oe = nv4_rreg(s, NV_PVIDEO_OE_STATE);
    int first = s->ov_cur >= 0 ? s->ov_cur ^ 1 : 0;

    /*
     * The 3.90 RM (nvcore.vxd C003BE02/BF97/C4CA): buffer n is queued
     * while SU_STATE and OE_STATE agree in bit 16 + 4n. The RM starts
     * them apart (SU 110000h, OE 1000000h) and toggles SU to queue a
     * buffer, a new frame or the one on screen again. Each vblank the
     * scanout takes one queued buffer, the one not on screen first, and
     * shows it until it takes another; taking it toggles OE bit 16 + 4n
     * back (consumed) and the done bit 4n against RM_STATE, with a
     * PVIDEO interrupt, which the RM acks before queueing what's next.
     * One per vblank: the RM's buffer 0 path may queue buffer 1 before
     * it gets to buffer 1's own done.
     */
    for (int i = 0; i < 2; i++) {
        int n = first ^ i;
        uint32_t q = 0x10000u << (4 * n);

        if (!((su ^ oe) & q)) {
            nv4_wreg(s, NV_PVIDEO_OE_STATE, oe ^ (q | (1u << (4 * n))));
            s->ov_cur = n;
            s->pvideo_intr |= 1;
            break;
        }
    }
}

static bool nv4_overlay_on(NV4State *s, int *wx, int *wy, int *ww, int *wh)
{
    uint32_t st = nv4_rreg(s, NV_PVIDEO_WIN_START);
    uint32_t sz = nv4_rreg(s, NV_PVIDEO_WIN_SIZE);

    if (!(nv4_rreg(s, NV_PVIDEO_OVERLAY) & 1)) {
        return false;
    }
    if (s->ov_cur < 0) {
        return false;                           /* nothing latched yet */
    }
    if (!(nv4_rreg(s, NV_PVIDEO_BUF_PITCH + 4 * s->ov_cur) & 0x7ff0)) {
        return false;
    }
    *wx = (int16_t)(st & 0xffff);
    *wy = (int16_t)(st >> 16);
    *ww = sz & 0xffff;
    *wh = sz >> 16;
    return *ww > 0 && *wh > 0;
}

static inline uint8_t nv4_clamp8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

/* BT.601, studio range */
static inline uint32_t nv4_yuv(int y, int u, int v)
{
    int c = 298 * (y - 16), d = u - 128, e = v - 128;

    return rgb_to_pixel32(nv4_clamp8((c + 409 * e + 128) >> 8),
                          nv4_clamp8((c - 100 * d - 208 * e + 128) >> 8),
                          nv4_clamp8((c + 516 * d + 128) >> 8));
}

static void nv4_overlay_line(NV4State *s, uint32_t *dst, const uint8_t *fb,
                             int y, int w, int bpp, int wx, int wy, int ww)
{
    uint32_t ctl = nv4_rreg(s, NV_PVIDEO_OVERLAY);
    uint32_t step = nv4_rreg(s, NV_PVIDEO_STEP);
    uint32_t key = nv4_rreg(s, NV_PVIDEO_KEY);
    uint32_t base = nv4_rreg(s, NV_PVIDEO_BUF_START + 4 * s->ov_cur);
    uint32_t pitch = nv4_rreg(s, NV_PVIDEO_BUF_PITCH + 4 * s->ov_cur) & 0x7ff0;
    int bypp = bpp == 8 ? 1 : bpp == 32 ? 4 : 2;
    uint32_t kmask = bpp == 8 ? 0xff : bpp == 32 ? 0xffffff : 0xffff;
    bool yuy2 = ctl & 0x100, keyed = ctl & 0x10;
    uint32_t sy = ((uint32_t)(y - wy) * (step >> 16)) >> 11;
    uint64_t row = (uint64_t)base + (uint64_t)sy * pitch;

    for (int x = MAX(wx, 0); x < MIN(wx + ww, w); x++) {
        uint32_t sx = ((uint32_t)(x - wx) * (step & 0xffff)) >> 11;
        uint64_t a = row + (sx & ~1u) * 2;
        const uint8_t *p;
        int yy;

        if (keyed) {
            uint32_t pix = bypp == 1 ? fb[x] :
                           bypp == 2 ? lduw_le_p(fb + x * 2) :
                           ldl_le_p(fb + x * 4);

            if ((pix & kmask) != (key & kmask)) {
                continue;
            }
        }
        if (a + 4 > s->vga.vram_size) {
            break;
        }
        p = s->vga.vram_ptr + a;
        if (yuy2) {             /* Y0 U Y1 V */
            yy = (sx & 1) ? p[2] : p[0];
            dst[x] = nv4_yuv(yy, p[1], p[3]);
        } else {                /* U Y0 V Y1 */
            yy = (sx & 1) ? p[3] : p[1];
            dst[x] = nv4_yuv(yy, p[0], p[2]);
        }
    }
}

static bool nv4_gfx_update(void *opaque)
{
    NV4State *s = opaque;
    DisplaySurface *surf;
    DirtyBitmapSnapshot *snap;
    int w, h, bpp, ymin = -1, ymax = -1;
    uint32_t pitch, start;
    int cx = 0, cy = 0;
    uint32_t caddr = 0;
    bool cvram = false;
    bool con, full, ovl;
    int ox = 0, oy = 0, ow = 0, oh = 0;
    int bpl;

    if (!(s->vga.cr[0x28] & 3)) {
        if (s->disp_ext) {
            s->disp_ext = false;
            s->vga_hw_ops->invalidate(&s->vga);
        }
        return s->vga_hw_ops->gfx_update(&s->vga);
    }

    nv4_disp_mode(s, &w, &h, &bpp, &pitch, &start);
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || !pitch) {
        return true;
    }
    full = s->disp_full || !s->disp_ext || w != s->disp_w || h != s->disp_h ||
           bpp != s->disp_bpp || pitch != s->disp_pitch ||
           start != s->disp_start;
    if (!s->disp_ext || w != s->disp_w || h != s->disp_h) {
        qemu_console_resize(s->vga.con, w, h);
    }
    s->disp_ext = true;
    s->disp_w = w;
    s->disp_h = h;
    s->disp_bpp = bpp;
    s->disp_pitch = pitch;
    s->disp_start = start;
    s->disp_full = false;

    s->disp_dac8 = !!(nv4_rreg(s, NV_PRAMDAC_GENERAL_CONTROL) & 0x100000);
    if (bpp == 8 && memcmp(s->disp_pal_raw, s->vga.palette, 768)) {
        memcpy(s->disp_pal_raw, s->vga.palette, 768);
        full = true;
    }

    surf = qemu_console_surface(s->vga.con);
    if (surface_bits_per_pixel(surf) != 32) {
        return true;
    }
    bpl = (bpp == 8 ? 1 : bpp == 32 ? 4 : 2) * w;
    if (start >= s->vga.vram_size) {
        return true;
    }
    /* every line's [a, a + bpl) is checked against this, so it runs to the
     * end of the last line, not just h pitches, and stops at the end of
     * VRAM like the loop below does */
    snap = memory_region_snapshot_and_clear_dirty(&s->vga.vram, start,
                                                  MIN((uint64_t)pitch * (h - 1) + bpl,
                                                      s->vga.vram_size - start),
                                                  DIRTY_MEMORY_VGA);
    con = nv4_cursor(s, &cx, &cy, &caddr, &cvram);
    ovl = nv4_overlay_on(s, &ox, &oy, &ow, &oh);
    {
        /* switched off, moved or resized: repaint what it covered */
        uint64_t ost = ovl ? ((uint64_t)nv4_rreg(s, NV_PVIDEO_WIN_START) << 32 |
                              nv4_rreg(s, NV_PVIDEO_WIN_SIZE)) : 0;

        if (ovl != s->ov_drawn || ost != s->ov_win) {
            full = true;
            s->ov_drawn = ovl;
            s->ov_win = ost;
        }
    }

    for (int y = 0; y < h; y++) {
        uint64_t a = start + (uint64_t)y * pitch;
        bool dirty = full;
        bool curs = (con && y >= cy && y < cy + 32) ||
                    (s->cur_last_on && y >= s->cur_last_y &&
                     y < s->cur_last_y + 32);

        if (a + bpl > s->vga.vram_size) {
            break;
        }
        if (!dirty) {
            dirty = memory_region_snapshot_get_dirty(&s->vga.vram, snap, a, bpl);
        }
        if (!dirty && curs && (cx != s->cur_last_x || cy != s->cur_last_y ||
                               con != s->cur_last_on)) {
            dirty = true;
        }
        if (ovl && y >= oy && y < oy + oh) {
            dirty = true;       /* video frames don't dirty the scanout */
        }
        if (!dirty && con && y >= cy && y < cy + 32) {
            /* the cursor image may have changed, and it lives outside the
             * scanout the snapshot covers; cheap enough to just redo */
            dirty = true;
        }
        if (!dirty) {
            continue;
        }
        {
            uint32_t *d = (uint32_t *)((uint8_t *)surface_data(surf) +
                                       y * surface_stride(surf));

            nv4_disp_line(s, d, s->vga.vram_ptr + a, w, bpp);
            if (ovl && y >= oy && y < oy + oh) {
                nv4_overlay_line(s, d, s->vga.vram_ptr + a, y, w, bpp,
                                 ox, oy, ow);
            }
            if (con) {
                nv4_cursor_line(s, d, y, w, cx, cy, caddr, cvram);
            }
        }
        if (ymin < 0) {
            ymin = y;
        }
        ymax = y;
    }
    g_free(snap);
    s->cur_last_x = cx;
    s->cur_last_y = cy;
    s->cur_last_on = con;
    if (ymin >= 0) {
        qemu_console_update(s->vga.con, 0, ymin, w, ymax - ymin + 1);
    }
    return true;
}

static void nv4_invalidate(void *opaque)
{
    NV4State *s = opaque;

    s->disp_full = true;
    s->vga_hw_ops->invalidate(&s->vga);
}

static void nv4_text_update(void *opaque, uint32_t *chardata)
{
    NV4State *s = opaque;

    if (s->vga_hw_ops->text_update) {
        s->vga_hw_ops->text_update(&s->vga, chardata);
    }
}

const GraphicHwOps nv4_hw_ops = {
    .invalidate  = nv4_invalidate,
    .gfx_update  = nv4_gfx_update,
    .text_update = nv4_text_update,
};
