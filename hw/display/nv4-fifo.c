/*
 * NVIDIA RIVA TNT (NV4) - PFIFO DMA pusher/puller and the PGRAPH 2D engine,
 * at the level NVIDIA's NT 4.0 driver 3.68 uses them (ref/nv4-disp.md,
 * ref/nv4-rm.md).
 *
 * The pusher runs synchronously when the driver writes DMA_PUT (USER +0x40):
 * it walks the channel's push buffer through its DMA object (system memory,
 * page list in RAMIN), decodes headers (count<<18 | subc<<13 | method) and
 * jumps (0x20000000 | offset), and hands each method to the puller.
 *
 * The puller resolves method 0 (bind) through RAMHT.  Objects whose RAMHT
 * entry says engine 1 go to the PGRAPH model below; engine 0 (software:
 * the RM's own classes 0xFF8/0xFF9 and anything it handles itself) stops the
 * pusher, parks the method in CACHE1 (METHOD/DATA at GET) and raises
 * PFIFO_INTR CACHE_ERROR with PULL0 bit 8, which is what the RM's
 * fifoService looks for (ref/nv4-rm.md 5.5).  When the RM has consumed it
 * (GET advanced, PULL0 and CACHES re-enabled) the pusher resumes.
 *
 * PGRAPH is high-level: objects are kept by instance, SetContext* methods
 * resolve handles through RAMHT here instead of trapping to the RM, the
 * drawing methods execute at once (PGRAPH_STATUS is always idle) and NOTIFY
 * writes the notifier entry itself.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "hw/pci/pci_device.h"
#include "ui/console.h"
#include "trace.h"
#include "nv4.h"

/* ------------------------------------------------------------------ */
/* objects                                                             */

typedef struct NV4Obj {
    uint32_t inst;
    uint32_t cls;
    uint32_t ctx[16];           /* 0x180 + 4*i: SetContext*, as instances */
    uint32_t r[0x100];          /* methods 0x200..0x5fc, raw (R()) */
    uint32_t ra_point;          /* GDI rect A point */
    int32_t l32[4];             /* LINE32 / POLYLINE32 operands */
    /* data streams (IFC / index / GDI mono) */
    int sx, sy;                 /* position inside SIZE_IN */
    uint32_t lut[256];
    bool notify_armed;
    bool notify_awaken;         /* NOTIFY 1: write, then awaken the RM */
    /* line */
    int32_t lx, ly;
    bool lhave;
    /* GDI shared state */
    int32_t clip_l, clip_t, clip_r, clip_b;
    uint32_t color0, color1;
    int32_t px, py;
    uint32_t in_w, in_h, out_w, out_h;
    uint32_t font;
    bool opaque;
    /* pattern */
    uint32_t pat_color[64];
} NV4Obj;

#define R(o, m) ((o)->r[((m) - 0x200) >> 2])

static NV4Obj *nv4_obj(NV4State *s, uint32_t inst)
{
    NV4Obj *o = g_hash_table_lookup(s->objs, GUINT_TO_POINTER(inst));

    if (!o) {
        o = g_new0(NV4Obj, 1);
        o->inst = inst;
        o->clip_r = o->clip_b = 0x7fff;
        g_hash_table_insert(s->objs, GUINT_TO_POINTER(inst), o);
    }
    /* the class word is the RM's; re-read it on every use */
    o->cls = nv4_ramin_rd32(s, inst) & 0xff;
    return o;
}

/* ------------------------------------------------------------------ */
/* RAMHT / RAMFC / DMA objects                                         */

static bool nv4_ramht_find(NV4State *s, int chid, uint32_t handle,
                           uint32_t *inst, uint32_t *engine)
{
    uint32_t ht = nv4_rreg(s, NV_PFIFO_RAMHT);
    uint32_t base = (ht & 0x1f0) << 8;
    uint32_t size = 0x1000u << ((ht >> 16) & 3);
    uint32_t h = handle;
    uint32_t start = ((h ^ (h >> 11) ^ (h >> 22) ^ (chid << 7)) & 0x7ff) * 8;

    if (start >= size) {
        start = 0;
    }
    /* the RM probes linearly past collisions: walk the whole table */
    for (uint32_t i = 0; i < size; i += 8) {
        uint32_t e = base + ((start + i) % size);
        uint32_t w0 = nv4_ramin_rd32(s, e);
        uint32_t w1 = nv4_ramin_rd32(s, e + 4);

        if ((w1 & 0x80000000u) && w0 == handle &&
            ((w1 >> 24) & 0x7f) == (uint32_t)chid) {
            *inst = (w1 & 0xffff) << 4;
            *engine = (w1 >> 16) & 0xff;
            return true;
        }
    }
    return false;
}

static uint32_t nv4_ramfc(NV4State *s, int chid)
{
    return ((nv4_rreg(s, NV_PFIFO_RAMFC) & 0x1fe) << 8) + chid * 32;
}

static bool nv4_chan_current(NV4State *s, int chid)
{
    return (nv4_rreg(s, NV_PFIFO_CACHE1_PUSH1) & 0x1f) == (uint32_t)chid;
}

static uint32_t nv4_chan_get(NV4State *s, int chid, int field)
{
    static const hwaddr live[] = { NV_PFIFO_CACHE1_DMA_PUT,
                                   NV_PFIFO_CACHE1_DMA_GET,
                                   NV_PFIFO_CACHE1_DMA_INSTANCE };

    if (nv4_chan_current(s, chid)) {
        return nv4_rreg(s, live[field]);
    }
    return nv4_ramin_rd32(s, nv4_ramfc(s, chid) + field * 4);
}

static void nv4_chan_set(NV4State *s, int chid, int field, uint32_t v)
{
    static const hwaddr live[] = { NV_PFIFO_CACHE1_DMA_PUT,
                                   NV_PFIFO_CACHE1_DMA_GET,
                                   NV_PFIFO_CACHE1_DMA_INSTANCE };

    if (nv4_chan_current(s, chid)) {
        nv4_wreg(s, live[field], v);
    } else {
        nv4_ramin_wr32(s, nv4_ramfc(s, chid) + field * 4, v);
    }
}

/*
 * DMA object: word0 class | 0x1000 page table | 0x2000 linear | target
 * 17:16 (0 VRAM, 2 PCI, 3 AGP) | adjust 31:20; word1 limit; word2.. page
 * entries (address | flags).
 */
typedef struct NV4Dma {
    bool ok;
    bool vram;
    uint32_t w0, limit, adjust;
    uint32_t inst;
} NV4Dma;

static NV4Dma nv4_dma(NV4State *s, uint32_t inst)
{
    NV4Dma d = { 0 };

    if (!inst) {
        return d;
    }
    d.inst = inst;
    d.w0 = nv4_ramin_rd32(s, inst);
    d.limit = nv4_ramin_rd32(s, inst + 4);
    d.adjust = d.w0 >> 20;
    d.vram = ((d.w0 >> 16) & 3) == 0;
    d.ok = true;
    return d;
}

/* translate one offset; *run = bytes until the end of its page */
static bool nv4_dma_addr(NV4State *s, NV4Dma *d, uint32_t off,
                         uint64_t *addr, uint32_t *run)
{
    uint32_t o = off + d->adjust;
    uint32_t pte;

    if (!d->ok || off > d->limit) {
        return false;
    }
    if (d->w0 & 0x2000) {                       /* linear */
        pte = nv4_ramin_rd32(s, d->inst + 8);
        *addr = (pte & ~0xfffu) + o;
        *run = d->limit - off + 1;
        return true;
    }
    pte = nv4_ramin_rd32(s, d->inst + 8 + (o >> 12) * 4);
    *addr = (pte & ~0xfffu) | (o & 0xfff);
    *run = MIN(0x1000 - (o & 0xfff), d->limit - off + 1);
    return true;
}

static void nv4_dma_rw(NV4State *s, NV4Dma *d, uint32_t off, void *buf,
                       uint32_t len, bool write)
{
    uint8_t *p = buf;

    while (len) {
        uint64_t a;
        uint32_t run;

        if (!nv4_dma_addr(s, d, off, &a, &run)) {
            if (!write) {
                memset(p, 0, len);
            }
            return;
        }
        run = MIN(run, len);
        if (d->vram) {
            if (a + run <= s->vga.vram_size) {
                if (write) {
                    memcpy(s->vga.vram_ptr + a, p, run);
                    memory_region_set_dirty(&s->vga.vram, a, run);
                } else {
                    memcpy(p, s->vga.vram_ptr + a, run);
                }
            }
        } else if (write) {
            pci_dma_write(&s->parent_obj, a, p, run);
        } else {
            pci_dma_read(&s->parent_obj, a, p, run);
        }
        p += run;
        off += run;
        len -= run;
    }
}

/* the VRAM byte offset a VRAM DMA object maps `off` to, or -1 */
static int64_t nv4_dma_vram(NV4State *s, uint32_t inst, uint32_t off)
{
    NV4Dma d = nv4_dma(s, inst);
    uint64_t a;
    uint32_t run;

    if (!d.ok || !d.vram || !nv4_dma_addr(s, &d, off, &a, &run)) {
        return -1;
    }
    return a;
}

/* notifier entry n: 8-byte timestamp, info32, info16, status16 = 0 (done) */
static void nv4_notify(NV4State *s, uint32_t dma_inst, int n)
{
    NV4Dma d = nv4_dma(s, dma_inst);
    uint8_t e[16];
    uint64_t t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!d.ok) {
        return;
    }
    stq_le_p(e, t);
    stl_le_p(e + 8, 0);
    stw_le_p(e + 12, 0);
    stw_le_p(e + 14, 0);
    nv4_dma_rw(s, &d, n * 16, e, 16, true);
}

/* ------------------------------------------------------------------ */
/* PGRAPH 2D                                                           */

typedef struct NV4Surf {
    bool ok;
    int64_t dst, src;           /* VRAM byte offsets */
    uint32_t dpitch, spitch;
    int bpp;                    /* bytes per pixel */
} NV4Surf;

static int nv4_surf_bpp(uint32_t fmt)
{
    switch (fmt) {
    case 1:                     /* Y8 */
        return 1;
    case 2: case 3: case 4:     /* X1R5G5B5, A1R5G5B5?, R5G6B5 */
        return 2;
    default:                    /* X8R8G8B8 variants, Y32 */
        return 4;
    }
}

static NV4Surf nv4_surf(NV4State *s, uint32_t inst)
{
    NV4Surf sf = { 0 };
    NV4Obj *o;

    if (!inst) {
        return sf;
    }
    o = nv4_obj(s, inst);
    if (o->cls != 0x42) {
        return sf;
    }
    sf.bpp = nv4_surf_bpp(R(o, 0x300));
    sf.spitch = R(o, 0x304) & 0xffff;
    sf.dpitch = R(o, 0x304) >> 16;
    sf.src = nv4_dma_vram(s, o->ctx[1], R(o, 0x308));
    sf.dst = nv4_dma_vram(s, o->ctx[2], R(o, 0x30c));
    sf.ok = sf.dst >= 0;
    return sf;
}

static inline uint32_t nv4_px_rd(NV4State *s, uint64_t a, int bpp)
{
    const uint8_t *p = s->vga.vram_ptr + a;

    switch (bpp) {
    case 1: return p[0];
    case 2: return lduw_le_p(p);
    default: return ldl_le_p(p);
    }
}

static inline void nv4_px_wr(NV4State *s, uint64_t a, int bpp, uint32_t v)
{
    uint8_t *p = s->vga.vram_ptr + a;

    switch (bpp) {
    case 1: p[0] = v; break;
    case 2: stw_le_p(p, v); break;
    default: stl_le_p(p, v); break;
    }
}

static inline uint32_t nv4_rop3(uint8_t rop, uint32_t p, uint32_t sv,
                                uint32_t d)
{
    uint32_t r = 0;

    switch (rop) {
    case 0xcc: return sv;
    case 0xf0: return p;
    case 0xaa: return d;
    case 0x00: return 0;
    case 0xff: return ~0u;
    case 0x66: return sv ^ d;
    case 0x5a: return p ^ d;
    case 0x88: return sv & d;
    case 0xee: return sv | d;
    case 0x33: return ~sv;
    case 0x55: return ~d;
    }
    for (int i = 0; i < 8; i++) {
        if (rop & (1 << i)) {
            r |= ((i & 4) ? p : ~p) & ((i & 2) ? sv : ~sv) & ((i & 1) ? d : ~d);
        }
    }
    return r;
}

/* everything a drawing method needs from its object's contexts */
typedef struct NV4Draw {
    NV4State *s;
    NV4Surf sf;
    bool use_rop;
    uint8_t rop;
    bool clip;
    int32_t cx0, cy0, cx1, cy1; /* exclusive right/bottom */
    NV4Obj *pat;
    uint32_t mask;              /* bits of the destination pixel */
    bool key;                   /* source colour key active */
    uint32_t keyval;
    int64_t dirty_lo, dirty_hi;
} NV4Draw;

/*
 * CHROMA (0x57) colour key on an image object's SetContextColorKey (ctx 1,
 * method 0x184).  The driver enables it by writing SET_COLOR (0x304) with
 * the alpha bits for the destination depth set (8 bpp 0xFF00, 16 bpp
 * 0xFFFF0000, 32 bpp 0xFF000000) and disables it by writing 0; source
 * pixels equal to the key are not written.
 */
static void nv4_draw_key(NV4State *s, NV4Obj *o, NV4Draw *dw);

static void nv4_draw_setup(NV4State *s, NV4Obj *o, NV4Draw *dw,
                           int clip_i, int pat_i, int rop_i, int surf_i)
{
    memset(dw, 0, sizeof(*dw));
    dw->s = s;
    dw->sf = nv4_surf(s, surf_i >= 0 ? o->ctx[surf_i] : 0);
    dw->mask = dw->sf.bpp == 1 ? 0xff : dw->sf.bpp == 2 ? 0xffff : 0xffffffff;
    dw->cx0 = dw->cy0 = 0;
    dw->cx1 = dw->cy1 = 0x8000;
    if (clip_i >= 0 && o->ctx[clip_i]) {
        NV4Obj *c = nv4_obj(s, o->ctx[clip_i]);

        if (c->cls == 0x19) {
            int32_t x = (int16_t)(R(c, 0x300) & 0xffff);
            int32_t y = (int16_t)(R(c, 0x300) >> 16);

            dw->cx0 = MAX(0, x);
            dw->cy0 = MAX(0, y);
            dw->cx1 = x + (int32_t)(R(c, 0x304) & 0xffff);
            dw->cy1 = y + (int32_t)(R(c, 0x304) >> 16);
        }
    }
    dw->rop = 0xcc;
    /* operation 1 = ROP_AND: the ROP object's rop3 */
    if (R(o, 0x2fc) == 1 && rop_i >= 0 && o->ctx[rop_i]) {
        NV4Obj *r = nv4_obj(s, o->ctx[rop_i]);

        if (r->cls == 0x43) {
            dw->rop = R(r, 0x300) & 0xff;
            dw->use_rop = true;
        }
    }
    if (pat_i >= 0 && o->ctx[pat_i]) {
        NV4Obj *p = nv4_obj(s, o->ctx[pat_i]);

        if (p->cls == 0x44 || p->cls == 0x18) {
            dw->pat = p;
        }
    }
    dw->dirty_lo = INT64_MAX;
    dw->dirty_hi = -1;
}

static uint32_t nv4_pat_px(NV4Draw *dw, int x, int y)
{
    NV4Obj *p = dw->pat;
    uint32_t sel, mono, bits, row;

    if (!p) {
        return ~0u;
    }
    sel = R(p, 0x30c);          /* 1 mono, 2 colour */
    if (sel == 2) {
        return p->pat_color[(y & 7) * 8 + (x & 7)];
    }
    mono = R(p, 0x304);         /* 1 CGA6 (MSB first), 2 LE */
    x &= 7;
    y &= 7;
    bits = y < 4 ? R(p, 0x318) : R(p, 0x31c);
    row = (bits >> ((y & 3) * 8)) & 0xff;
    if (mono == 2) {
        return ((row >> x) & 1) ? R(p, 0x314) : R(p, 0x310);
    }
    return ((row >> (7 - x)) & 1) ? R(p, 0x314) : R(p, 0x310);
}

static inline void nv4_plot(NV4Draw *dw, int x, int y, uint32_t src)
{
    NV4State *s = dw->s;
    uint64_t a;
    uint32_t d, v;

    if (x < dw->cx0 || y < dw->cy0 || x >= dw->cx1 || y >= dw->cy1 ||
        x < 0 || y < 0) {
        return;
    }
    a = dw->sf.dst + (uint64_t)y * dw->sf.dpitch + (uint64_t)x * dw->sf.bpp;
    if (a + dw->sf.bpp > s->vga.vram_size) {
        return;
    }
    if (dw->key && !((src ^ dw->keyval) & dw->mask)) {
        return;
    }
    if (dw->rop == 0xcc) {
        v = src;
    } else {
        d = nv4_px_rd(s, a, dw->sf.bpp);
        v = nv4_rop3(dw->rop, nv4_pat_px(dw, x, y), src, d);
    }
    nv4_px_wr(s, a, dw->sf.bpp, v & dw->mask);
    if ((int64_t)a < dw->dirty_lo) {
        dw->dirty_lo = a;
    }
    if ((int64_t)a + dw->sf.bpp > dw->dirty_hi) {
        dw->dirty_hi = a + dw->sf.bpp;
    }
}

static void nv4_draw_done(NV4Draw *dw)
{
    if (dw->dirty_hi > dw->dirty_lo) {
        memory_region_set_dirty(&dw->s->vga.vram, dw->dirty_lo,
                                dw->dirty_hi - dw->dirty_lo);
    }
    dw->s->gr_ops++;
}

static void nv4_fill(NV4Draw *dw, int x, int y, int w, int h, uint32_t c)
{
    int x0 = MAX(x, dw->cx0), y0 = MAX(y, dw->cy0);
    int x1 = MIN(x + w, dw->cx1), y1 = MIN(y + h, dw->cy1);

    if (!dw->sf.ok) {
        return;
    }
    for (int yy = y0; yy < y1; yy++) {
        for (int xx = x0; xx < x1; xx++) {
            nv4_plot(dw, xx, yy, c);
        }
    }
}

/* mono expansion: bit stream MSB-first per byte, `stride` bits per row */
static void nv4_mono(NV4Draw *dw, const uint8_t *bits, int stride,
                     int x, int y, int w, int h,
                     bool opaque, uint32_t c0, uint32_t c1)
{
    for (int r = 0; r < h; r++) {
        for (int c = 0; c < w; c++) {
            int b = r * stride + c;
            bool on = (bits[b >> 3] >> (7 - (b & 7))) & 1;

            if (on) {
                nv4_plot(dw, x + c, y + r, c1);
            } else if (opaque) {
                nv4_plot(dw, x + c, y + r, c0);
            }
        }
    }
}

static void nv4_blit(NV4State *s, NV4Obj *o)
{
    NV4Draw dw;
    int sx = (int16_t)(R(o, 0x300) & 0xffff), sy = (int16_t)(R(o, 0x300) >> 16);
    int dx = (int16_t)(R(o, 0x304) & 0xffff), dy = (int16_t)(R(o, 0x304) >> 16);
    int w = R(o, 0x308) & 0xffff, h = R(o, 0x308) >> 16;
    uint32_t *tmp;

    nv4_draw_setup(s, o, &dw, 2, 3, 4, 7);
    if (!dw.sf.ok || dw.sf.src < 0 || !w || !h) {
        return;
    }
    nv4_draw_key(s, o, &dw);
    tmp = g_new(uint32_t, (size_t)w * h);
    for (int r = 0; r < h; r++) {
        for (int c = 0; c < w; c++) {
            uint64_t a = dw.sf.src + (uint64_t)(sy + r) * dw.sf.spitch +
                         (uint64_t)(sx + c) * dw.sf.bpp;

            tmp[r * w + c] = (sx + c >= 0 && sy + r >= 0 &&
                              a + dw.sf.bpp <= s->vga.vram_size)
                             ? nv4_px_rd(s, a, dw.sf.bpp) : 0;
        }
    }
    for (int r = 0; r < h; r++) {
        for (int c = 0; c < w; c++) {
            nv4_plot(&dw, dx + c, dy + r, tmp[r * w + c]);
        }
    }
    g_free(tmp);
    nv4_draw_done(&dw);
}

/* IFC / index image: one source pixel at the stream position */
static void nv4_stream_px(NV4Draw *dw, NV4Obj *o, int32_t px, int32_t py,
                          uint32_t ow, uint32_t iw, uint32_t ih, uint32_t v)
{
    if (o->sy >= (int)ih) {
        return;
    }
    if (o->sx < (int)ow) {
        nv4_plot(dw, px + o->sx, py + o->sy, v);
    }
    if (++o->sx >= (int)iw) {
        o->sx = 0;
        o->sy++;
    }
}

static void nv4_ifc_data(NV4State *s, NV4Obj *o, uint32_t data)
{
    NV4Draw dw;
    int32_t px = (int16_t)(R(o, 0x304) & 0xffff), py = (int16_t)(R(o, 0x304) >> 16);
    uint32_t ow = R(o, 0x308) & 0xffff;
    uint32_t iw = R(o, 0x30c) & 0xffff, ih = R(o, 0x30c) >> 16;
    int n;

    nv4_draw_setup(s, o, &dw, 2, 3, 4, 7);
    if (!dw.sf.ok) {
        return;
    }
    nv4_draw_key(s, o, &dw);
    /* the driver sends native-depth pixels, packed in little-endian dwords */
    n = 4 / dw.sf.bpp;
    for (int i = 0; i < n; i++) {
        uint32_t v = dw.sf.bpp == 4 ? data : (data >> (i * 8 * dw.sf.bpp));

        nv4_stream_px(&dw, o, px, py, ow, iw, ih, v & dw.mask);
    }
    nv4_draw_done(&dw);
}

static void nv4_draw_key(NV4State *s, NV4Obj *o, NV4Draw *dw)
{
    NV4Obj *k;
    uint32_t amask, kv;

    if (!o->ctx[1]) {
        return;
    }
    k = nv4_obj(s, o->ctx[1]);
    if (k->cls != 0x57 && k->cls != 0x17) {
        return;
    }
    amask = dw->sf.bpp == 1 ? 0xff00 : dw->sf.bpp == 2 ? 0xffff0000
                                                       : 0xff000000;
    kv = R(k, 0x304);
    if (kv & amask) {
        dw->key = true;
        dw->keyval = kv & dw->mask;
    }
}

/*
 * Stretched image from CPU (0x76), nearest neighbour: 0x304 SIZE_IN
 * (w | h << 16, w even), 0x308 DELTA_DX_DU / 0x30C DELTA_DY_DV (dst per
 * src, 12.20), 0x310/0x314 clip point/size, 0x318 POINT_12D4 (x | y << 16,
 * 12.4; restarts the stream), pixels at 0x400.. in native depth.
 * Contexts: 0x184 colour key, 0x188 pattern, 0x18C rop, 0x198 surface.
 */
static void nv4_sifc_data(NV4State *s, NV4Obj *o, uint32_t data)
{
    NV4Draw dw;
    uint32_t iw = R(o, 0x304) & 0xffff, ih = R(o, 0x304) >> 16;
    uint64_t dxdu = R(o, 0x308), dydv = R(o, 0x30c);
    int32_t x0 = (int16_t)(R(o, 0x318) & 0xffff) >> 4;
    int32_t y0 = (int16_t)(R(o, 0x318) >> 16) >> 4;
    int32_t clx = (int16_t)(R(o, 0x310) & 0xffff);
    int32_t cly = (int16_t)(R(o, 0x310) >> 16);
    int n;

    nv4_draw_setup(s, o, &dw, -1, 2, 3, 6);
    if (!dw.sf.ok || !iw || !ih) {
        return;
    }
    nv4_draw_key(s, o, &dw);
    dw.cx0 = MAX(dw.cx0, clx);
    dw.cy0 = MAX(dw.cy0, cly);
    dw.cx1 = MIN(dw.cx1, clx + (int32_t)(R(o, 0x314) & 0xffff));
    dw.cy1 = MIN(dw.cy1, cly + (int32_t)(R(o, 0x314) >> 16));
    n = 4 / dw.sf.bpp;
    for (int i = 0; i < n && o->sy < (int)ih; i++) {
        uint32_t v = (dw.sf.bpp == 4 ? data : data >> (i * 8 * dw.sf.bpp)) &
                     dw.mask;
        int xa = x0 + (int)(((uint64_t)o->sx * dxdu) >> 20);
        int xb = x0 + (int)(((uint64_t)(o->sx + 1) * dxdu) >> 20);
        int ya = y0 + (int)(((uint64_t)o->sy * dydv) >> 20);
        int yb = y0 + (int)(((uint64_t)(o->sy + 1) * dydv) >> 20);

        for (int y = ya; y < yb; y++) {
            for (int x = xa; x < xb; x++) {
                nv4_plot(&dw, x, y, v);
            }
        }
        if (++o->sx >= (int)iw) {
            o->sx = 0;
            o->sy++;
        }
    }
    nv4_draw_done(&dw);
}

/* x8r8g8b8 -> destination depth (8 bpp: 3:3:2 approximation) */
static uint32_t nv4_rgb_to_dst(NV4Draw *dw, uint32_t c)
{
    switch (dw->sf.bpp) {
    case 2:
        return ((c >> 8) & 0xf800) | ((c >> 5) & 0x7e0) | ((c >> 3) & 0x1f);
    case 1:
        return ((c >> 16) & 0xe0) | ((c >> 11) & 0x1c) | ((c >> 6) & 0x03);
    default:
        return c & 0xffffff;
    }
}

static uint32_t nv4_yuv_rgb(int y, int u, int v)
{
    int c = y - 16, d = u - 128, e = v - 128;
    int r = (298 * c + 409 * e + 128) >> 8;
    int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
    int b = (298 * c + 516 * d + 128) >> 8;

    r = MIN(MAX(r, 0), 255);
    g = MIN(MAX(g, 0), 255);
    b = MIN(MAX(b, 0), 255);
    return r << 16 | g << 8 | b;
}

/*
 * Scaled image from memory (0x77), nearest neighbour.  0x300 colour format
 * (1 A1R5G5B5, 2 X1R5G5B5, 3 A8R8G8B8, 4 X8R8G8B8, 5 YUY2, 6 UYVY,
 * 7 R5G6B5, 8 Y8), 0x308/0x30C clip point/size, 0x310/0x314 out point/size,
 * 0x318 DU_DX, 0x31C DV_DY (12.20), 0x400 in size (w | h << 16), 0x404 in
 * pitch (15:0; origin 23:16, filter 31:24 ignored), 0x408 in offset in the
 * image DMA (0x184), 0x40C in point (12.4): starts the draw.  Contexts:
 * 0x188 pattern, 0x18C rop, 0x198 surface.  The driver uses it for every
 * VRAM->VRAM stretch and for FOURCC (YUV) sources.
 */
static void nv4_sifm(NV4State *s, NV4Obj *o)
{
    NV4Draw dw;
    NV4Dma src = nv4_dma(s, o->ctx[1]);
    uint32_t fmt = R(o, 0x300);
    int sbpp = (fmt == 3 || fmt == 4) ? 4 : fmt == 8 || fmt == 9 ? 1 : 2;
    bool yuv = fmt == 5 || fmt == 6;
    uint32_t iw = R(o, 0x400) & 0xffff, ih = R(o, 0x400) >> 16;
    uint32_t pitch = R(o, 0x404) & 0xffff, off = R(o, 0x408);
    int32_t ox = (int16_t)(R(o, 0x310) & 0xffff);
    int32_t oy = (int16_t)(R(o, 0x310) >> 16);
    int32_t ow = R(o, 0x314) & 0xffff, oh = R(o, 0x314) >> 16;
    int32_t clx = (int16_t)(R(o, 0x308) & 0xffff);
    int32_t cly = (int16_t)(R(o, 0x308) >> 16);
    uint64_t dudx = R(o, 0x318), dvdy = R(o, 0x31c);
    /* in point 12.4 -> 12.20 */
    uint64_t u0 = (uint64_t)(R(o, 0x40c) & 0xffff) << 16;
    uint64_t v0 = (uint64_t)(R(o, 0x40c) >> 16) << 16;
    uint8_t *row;
    int last = -1;

    nv4_draw_setup(s, o, &dw, -1, 2, 3, 6);
    if (!dw.sf.ok || !iw || !ih || !src.ok) {
        return;
    }
    dw.cx0 = MAX(dw.cx0, MAX(clx, ox));
    dw.cy0 = MAX(dw.cy0, MAX(cly, oy));
    dw.cx1 = MIN(dw.cx1, MIN(clx + (int32_t)(R(o, 0x30c) & 0xffff), ox + ow));
    dw.cy1 = MIN(dw.cy1, MIN(cly + (int32_t)(R(o, 0x30c) >> 16), oy + oh));
    row = g_malloc((size_t)iw * sbpp + 4);
    for (int y = dw.cy0; y < dw.cy1; y++) {
        int sy = (v0 + (uint64_t)(y - oy) * dvdy) >> 20;

        if (sy >= (int)ih) {
            break;
        }
        if (sy != last) {
            nv4_dma_rw(s, &src, off + sy * pitch, row, iw * sbpp, false);
            last = sy;
        }
        for (int x = dw.cx0; x < dw.cx1; x++) {
            int sx = (u0 + (uint64_t)(x - ox) * dudx) >> 20;
            uint32_t v;

            if (sx >= (int)iw) {
                break;
            }
            if (yuv) {
                const uint8_t *p = row + (sx & ~1) * 2;
                int y0 = fmt == 5 ? p[(sx & 1) * 2] : p[1 + (sx & 1) * 2];
                int cb = fmt == 5 ? p[1] : p[0];
                int cr = fmt == 5 ? p[3] : p[2];

                v = nv4_rgb_to_dst(&dw, nv4_yuv_rgb(y0, cb, cr));
            } else if (sbpp == 2) {
                v = lduw_le_p(row + sx * 2);
            } else if (sbpp == 4) {
                v = ldl_le_p(row + sx * 4);
            } else {
                v = row[sx];
            }
            nv4_plot(&dw, x, y, v & dw.mask);
        }
    }
    g_free(row);
    nv4_draw_done(&dw);
}

static uint32_t nv4_lut_conv(NV4Draw *dw, uint32_t c)
{
    if (dw->sf.bpp == 2) {
        return ((c >> 8) & 0xf800) | ((c >> 5) & 0x7e0) | ((c >> 3) & 0x1f);
    }
    return c;
}

static void nv4_index_data(NV4State *s, NV4Obj *o, uint32_t data)
{
    NV4Draw dw;
    /* 0x3f4 POINT, 0x3f8 SIZE_OUT, 0x3fc SIZE_IN, 0x3ec INDEX_FORMAT */
    uint32_t pt = R(o, 0x3f4);
    int32_t px = (int16_t)(pt & 0xffff), py = (int16_t)(pt >> 16);
    uint32_t ow = R(o, 0x3f8) & 0xffff;
    uint32_t in = R(o, 0x3fc);
    bool four = R(o, 0x3ec) == 1;

    nv4_draw_setup(s, o, &dw, 3, 4, 5, 8);
    if (!dw.sf.ok) {
        return;
    }
    for (int i = 0; i < 4; i++) {
        uint8_t b = data >> (i * 8);

        if (four) {
            nv4_stream_px(&dw, o, px, py, ow, in & 0xffff, in >> 16,
                          nv4_lut_conv(&dw, o->lut[b >> 4]) & dw.mask);
            nv4_stream_px(&dw, o, px, py, ow, in & 0xffff, in >> 16,
                          nv4_lut_conv(&dw, o->lut[b & 15]) & dw.mask);
        } else {
            nv4_stream_px(&dw, o, px, py, ow, in & 0xffff, in >> 16,
                          nv4_lut_conv(&dw, o->lut[b]) & dw.mask);
        }
    }
    nv4_draw_done(&dw);
}

/* GDI mono data words: accumulate a row, then expand it */
static void nv4_gdi_mono(NV4State *s, NV4Obj *o, uint32_t data)
{
    NV4Draw dw;
    uint8_t b[4];
    int nbits = 32;

    nv4_draw_setup(s, o, &dw, -1, 2, 3, 6);
    if (!dw.sf.ok) {
        return;
    }
    dw.cx0 = MAX(dw.cx0, o->clip_l);
    dw.cy0 = MAX(dw.cy0, o->clip_t);
    dw.cx1 = MIN(dw.cx1, o->clip_r);
    dw.cy1 = MIN(dw.cy1, o->clip_b);
    stl_le_p(b, data);
    for (int i = 0; i < nbits; i++) {
        bool on = (b[i >> 3] >> (7 - (i & 7))) & 1;

        if (o->sy >= (int)o->in_h) {
            break;
        }
        if (o->sx < (int)o->out_w) {
            if (on) {
                nv4_plot(&dw, o->px + o->sx, o->py + o->sy, o->color1);
            } else if (o->opaque) {
                nv4_plot(&dw, o->px + o->sx, o->py + o->sy, o->color0);
            }
        }
        if (++o->sx >= (int)o->in_w) {
            o->sx = 0;
            o->sy++;
        }
    }
    nv4_draw_done(&dw);
}

/* GDI type F: one cached glyph out of the font block in VRAM */
static void nv4_gdi_char(NV4State *s, NV4Obj *o, uint32_t data)
{
    NV4Draw dw;
    int idx = data & 0xff;
    int x = sextract32(data, 8, 12), y = sextract32(data, 20, 12);
    int64_t base = nv4_dma_vram(s, o->ctx[1], (o->font & 0x0fffffff) + idx * 128);
    uint32_t hdr;
    int w, h;

    nv4_draw_setup(s, o, &dw, -1, 2, 3, 6);
    if (!dw.sf.ok || base < 0 || base + 128 > s->vga.vram_size) {
        return;
    }
    dw.cx0 = MAX(dw.cx0, o->clip_l);
    dw.cy0 = MAX(dw.cy0, o->clip_t);
    dw.cx1 = MIN(dw.cx1, o->clip_r);
    dw.cy1 = MIN(dw.cy1, o->clip_b);
    hdr = ldl_le_p(s->vga.vram_ptr + base);
    w = hdr & 0xffff;
    h = hdr >> 16;
    if (w * h > 124 * 8) {
        return;
    }
    nv4_mono(&dw, s->vga.vram_ptr + base + 4, (w + 7) & ~7, x, y, w, h,
             false, 0, o->color1);
    nv4_draw_done(&dw);
}

static void nv4_line(NV4State *s, NV4Obj *o, int x0, int y0, int x1, int y1)
{
    NV4Draw dw;
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    uint32_t c = R(o, 0x304);   /* COLOR */

    nv4_draw_setup(s, o, &dw, 1, 2, 3, 6);
    if (!dw.sf.ok) {
        return;
    }
    c &= dw.mask;
    /* the last pixel is not drawn (GDI cosmetic lines) */
    while (x0 != x1 || y0 != y1) {
        int e2 = 2 * err;

        nv4_plot(&dw, x0, y0, c);
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
    nv4_draw_done(&dw);
}

static void nv4_m2mf(NV4State *s, NV4Obj *o)
{
    NV4Dma in = nv4_dma(s, o->ctx[1]), out = nv4_dma(s, o->ctx[2]);
    uint32_t oin = R(o, 0x30c), oout = R(o, 0x310);
    int32_t pin = R(o, 0x314), pout = R(o, 0x318);
    uint32_t len = R(o, 0x31c), cnt = R(o, 0x320);
    g_autofree uint8_t *buf = g_malloc(MAX(len, 1));

    if (len > 16 * MiB || cnt > 0x10000) {
        return;
    }
    for (uint32_t i = 0; i < cnt; i++) {
        nv4_dma_rw(s, &in, oin + i * pin, buf, len, false);
        nv4_dma_rw(s, &out, oout + i * pout, buf, len, true);
    }
    s->gr_ops++;
}

/* NV4 PATTERN colour arrays: 0x400 Y8 x4, 0x500 R5G6B5 x2, 0x600 X1R5G5B5 x2, 0x700 X8R8G8B8 */
static void nv4_pattern_color(NV4Obj *o, uint32_t m, uint32_t v)
{
    if (m >= 0x400 && m < 0x440) {
        int i = (m - 0x400) / 4 * 4;
        for (int k = 0; k < 4; k++) {
            o->pat_color[i + k] = (v >> (8 * k)) & 0xff;
        }
    } else if (m >= 0x500 && m < 0x600) {
        int i = (m & 0xff) / 4 * 2;
        if (i < 64) {
            o->pat_color[i] = v & 0xffff;
            o->pat_color[i + 1] = v >> 16;
        }
    } else if (m >= 0x700 && m < 0x800) {
        o->pat_color[(m - 0x700) / 4] = v;
    }
}

/*
 * GDI block B: CLIPPED_RECTANGLE pairs (0x600 + 8n POINT_0, 0x604 + 8n
 * POINT_1, both x | y << 16, POINT_1 exclusive), clipped to CLIP_B
 * (0x5F4/0x5F8) and filled with COLOR1_B (0x5FC).  The Windows 9x driver
 * draws its solid fills this way; NT4's uses block A.
 */
static void nv4_gdi_rect_b(NV4State *s, NV4Obj *o, uint32_t p1)
{
    NV4Draw dw;
    int x0 = (int16_t)(o->ra_point & 0xffff);
    int y0 = (int16_t)(o->ra_point >> 16);
    int x1 = (int16_t)(p1 & 0xffff), y1 = (int16_t)(p1 >> 16);

    nv4_draw_setup(s, o, &dw, -1, 2, 3, 6);
    dw.cx0 = MAX(dw.cx0, o->clip_l);
    dw.cy0 = MAX(dw.cy0, o->clip_t);
    dw.cx1 = MIN(dw.cx1, o->clip_r);
    dw.cy1 = MIN(dw.cy1, o->clip_b);
    nv4_fill(&dw, x0, y0, x1 - x0, y1 - y0, o->color1 & dw.mask);
    nv4_draw_done(&dw);
}

/*
 * NV04_DVD_SUBPICTURE (class 38h): scales a YUV 4:2:2 image into a YUV
 * surface, the way the 9x driver feeds the video overlay (WMP uploads
 * each decoded frame to VRAM and has this copy it into the next PVIDEO
 * buffer). Methods, all latched until 0x33C:
 *   300 POINT_OUT (y << 16 | x)   304 SIZE_OUT (h << 16 | w)
 *   308 FORMAT_OUT (fmt << 16 | pitch)  30C OFFSET_OUT
 *   310 DU_DX, 314 DV_DY (12.20)  318 SIZE_IN  31C FORMAT_IN
 *   320 OFFSET_IN  324 POINT_IN (12.4)
 *   328..33C the same for the subpicture, 33C (OVERLAY_POINT) launches
 * Contexts: 184 subpicture, 188 image, 18C out (any VRAM one stands in
 * for an unset one). In and out share the 4:2:2 layout, so macropixels
 * are copied as they are, nearest-sampled. The subpicture blend is not
 * done: WMP points it at the image itself.
 */
static void nv4_dvd_subpicture(NV4State *s, NV4Obj *o)
{
    uint32_t cin = o->ctx[2] ? o->ctx[2] : o->ctx[3];
    uint32_t cout = o->ctx[3] ? o->ctx[3] : o->ctx[2];
    NV4Dma din = nv4_dma(s, cin ? cin : o->ctx[1]);
    NV4Dma dout = nv4_dma(s, cout ? cout : o->ctx[1]);
    uint32_t pout = R(o, 0x300), sout = R(o, 0x304);
    uint32_t sin = R(o, 0x318), pin = R(o, 0x324);
    int ox = (int16_t)(pout & 0xffff) & ~1, oy = (int16_t)(pout >> 16);
    int ow = sout & 0xffff, oh = sout >> 16;
    int iw = sin & 0xffff, ih = sin >> 16;
    uint32_t opitch = R(o, 0x308) & 0xffff, ipitch = R(o, 0x31c) & 0xffff;
    uint32_t oout = R(o, 0x30c), oin = R(o, 0x320);
    uint32_t dudx = R(o, 0x310), dvdy = R(o, 0x314);
    uint64_t u0 = (uint64_t)(pin & 0xffff) << 16;
    uint64_t v = (uint64_t)(pin >> 16) << 16;
    g_autofree uint8_t *row = NULL, *line = NULL;

    if (!ow || !oh || !iw || !ih || ow > 4096 || oh > 4096 || iw > 4096 ||
        ih > 4096 || ox < 0 || oy < 0 || !din.ok || !dout.ok) {
        return;
    }
    ow = (ow + 1) & ~1;
    row = g_malloc(iw * 2 + 4);
    line = g_malloc(ow * 2);
    for (int y = 0; y < oh; y++, v += dvdy) {
        uint64_t u = u0;
        int sy = MIN((int)(v >> 20), ih - 1);

        nv4_dma_rw(s, &din, oin + sy * ipitch, row, iw * 2, false);
        for (int x = 0; x < ow; x += 2, u += 2 * (uint64_t)dudx) {
            int sx = MIN((int)(u >> 20), iw - 1) & ~1;

            memcpy(line + x * 2, row + sx * 2, 4);
        }
        nv4_dma_rw(s, &dout, oout + (oy + y) * opitch + ox * 2, line,
                   ow * 2, true);
    }
    s->gr_ops++;
}

static void nv4_gr_method(NV4State *s, int chid, NV4Obj *o, uint32_t m,
                          uint32_t v)
{
    s->gr_methods++;

    if (m == 0x100) {                           /* NOP */
        return;
    }
    if (m == 0x104) {
        /*
         * NOTIFY 0 writes the notifier, done here at once since the work
         * before it is; NOTIFY 1 (write then awaken) is the RM's to do
         * after the object's next operation (nv4_gr_awaken).
         */
        if (v & 1) {
            o->notify_awaken = true;
        } else {
            nv4_notify(s, o->ctx[0], 0);
        }
        return;
    }
    if (m >= 0x180 && m < 0x1c0) {              /* SetContext* (handles) */
        uint32_t inst = 0, eng;

        if (v && !nv4_ramht_find(s, chid, v, &inst, &eng)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "nv4: class %02x SetContext %03x: handle %08x "
                          "not in RAMHT (ch %d)\n", o->cls, m, v, chid);
        }
        o->ctx[(m - 0x180) / 4] = inst;
        return;
    }
    if (m >= 0x200 && m < 0x600) {
        R(o, m) = v;
    }

    switch (o->cls) {
    case 0x19:                                  /* clip */
    case 0x42:                                  /* surfaces 2d */
    case 0x43:                                  /* rop */
    case 0x57: case 0x12: case 0x72:            /* chroma, beta1, beta4 */
        return;
    case 0x44:                                  /* pattern */
        if (m >= 0x400) {
            nv4_pattern_color(o, m, v);
        }
        return;
    case 0x5f:                                  /* image blit */
        if (m == 0x308) {
            nv4_blit(s, o);
        }
        return;
    case 0x77:                                  /* scaled image from mem */
        if (m == 0x40c) {
            nv4_sifm(s, o);
        }
        return;
    case 0x76:                                  /* stretched IFC */
        if (m == 0x318) {
            o->sx = o->sy = 0;
        } else if (m >= 0x400 && m < 0x2000) {
            nv4_sifc_data(s, o, v);
        }
        return;
    case 0x61:                                  /* IFC */
        if (m == 0x30c) {
            o->sx = o->sy = 0;
        } else if (m >= 0x400 && m < 0x2000) {
            nv4_ifc_data(s, o, v);
        }
        return;
    case 0x60:                                  /* indexed image from CPU */
        if (m == 0x3fc) {
            NV4Dma lut = nv4_dma(s, o->ctx[1]);
            uint8_t raw[1024];

            o->sx = o->sy = 0;
            nv4_dma_rw(s, &lut, R(o, 0x3f0), raw, sizeof(raw), false);
            for (int i = 0; i < 256; i++) {
                o->lut[i] = ldl_le_p(raw + i * 4);
            }
        } else if (m >= 0x400 && m < 0x2000) {
            nv4_index_data(s, o, v);
        }
        return;
    case 0x4a: {                                /* GDI rectangle and text */
        switch (m) {
        case 0x3fc:
            o->color1 = v;                      /* COLOR1_A */
            return;
        case 0x2fc: case 0x300: case 0x304:     /* operation, formats */
            return;                             /* kept in R() */
        case 0x5fc:                             /* COLOR1_B */
            o->color1 = v;
            return;
        case 0x5f4: case 0x7ec: case 0xbe4: case 0xff4: /* CLIP_x_POINT0 */
            o->clip_l = (int16_t)(v & 0xffff);
            o->clip_t = (int16_t)(v >> 16);
            return;
        case 0x5f8: case 0x7f0: case 0xbe8: case 0xff8: /* CLIP_x_POINT1 */
            o->clip_r = (int16_t)(v & 0xffff);
            o->clip_b = (int16_t)(v >> 16);
            return;
        case 0x7f4: case 0xbf0: case 0xffc:     /* COLOR1_C/E/F */
            o->color1 = v;
            return;
        case 0xbec:                             /* COLOR0_E */
            o->color0 = v;
            return;
        case 0x7f8: case 0xbf4:                 /* SIZE_C, SIZE_IN_E */
            o->in_w = v & 0xffff;
            o->in_h = v >> 16;
            if (m == 0x7f8) {
                o->out_w = o->in_w;
                o->out_h = o->in_h;
            }
            o->sx = o->sy = 0;
            return;
        case 0xbf8:                             /* SIZE_OUT_E */
            o->out_w = v & 0xffff;
            o->out_h = v >> 16;
            return;
        case 0x7fc: case 0xbfc:                 /* POINT_C/E */
            o->px = (int16_t)(v & 0xffff);
            o->py = (int16_t)(v >> 16);
            o->sx = o->sy = 0;
            return;
        case 0xff0:                             /* FONT_F */
            o->font = v;
            return;
        }
        if (m >= 0x600 && m < 0x700) {          /* CLIPPED_RECTANGLE_B */
            if (!(m & 4)) {
                o->ra_point = v;                /* POINT_0: x | y << 16 */
            } else {
                nv4_gdi_rect_b(s, o, v);        /* POINT_1, exclusive */
            }
            return;
        }
        if (m >= 0x800 && m < 0xa00) {          /* MONOCHROME_COLOR1_C */
            o->opaque = false;
            nv4_gdi_mono(s, o, v);
            return;
        }
        if (m >= 0xc00 && m < 0xe00) {          /* MONOCHROME_COLOR01_E */
            o->opaque = true;
            nv4_gdi_mono(s, o, v);
            return;
        }
        if (m >= 0x1000 && m < 0x1400) {        /* CHARACTER_COLOR1_F */
            nv4_gdi_char(s, o, v);
            return;
        }
        s->gr_unknown++;
        qemu_log_mask(LOG_UNIMP, "nv4: PGRAPH class 4a method %04x = %08x\n",
                      m, v);
        return;
    }
    case 0x5c: case 0x1c:                       /* line */
        if (m >= 0x400 && m < 0x480) {          /* LINE xy16 pairs */
            if (!(m & 4)) {
                o->lx = (int16_t)(v & 0xffff);
                o->ly = (int16_t)(v >> 16);
            } else {
                nv4_line(s, o, o->lx, o->ly, (int16_t)(v & 0xffff),
                         (int16_t)(v >> 16));
            }
        } else if (m >= 0x480 && m < 0x500) {   /* LINE32 x0 y0 x1 y1 */
            o->l32[(m & 0xc) / 4] = v;
            if ((m & 0xc) == 0xc) {
                nv4_line(s, o, o->l32[0], o->l32[1], o->l32[2], (int32_t)v);
                o->lx = o->l32[2];
                o->ly = v;
                o->lhave = true;
            }
        } else if (m >= 0x500 && m < 0x580) {   /* POLYLINE xy16 */
            int x = (int16_t)(v & 0xffff), y = (int16_t)(v >> 16);

            if (o->lhave) {
                nv4_line(s, o, o->lx, o->ly, x, y);
            }
            o->lx = x;
            o->ly = y;
            o->lhave = true;
        } else if (m >= 0x580 && m < 0x600) {   /* POLYLINE32 x, y */
            if (!(m & 4)) {
                o->l32[0] = v;
            } else {
                if (o->lhave) {
                    nv4_line(s, o, o->lx, o->ly, o->l32[0], (int32_t)v);
                }
                o->lx = o->l32[0];
                o->ly = v;
                o->lhave = true;
            }
        }
        return;
    case 0x5e:                                  /* solid rectangle */
        /*
         * NV04_RENDER_SOLID_RECTANGLE: contexts as the line class (clip 1,
         * pattern 2, rop 3, surface 6), 0x2FC operation, 0x300 colour
         * format, 0x304 COLOR, then 16 pairs at 0x400 + 8n: POINT
         * (x << 16 | y) and SIZE (w << 16 | h), as GDI block A.
         */
        if (m >= 0x400 && m < 0x480) {
            if (!(m & 4)) {
                o->ra_point = v;
            } else {
                NV4Draw dw;
                int x = (int16_t)(o->ra_point >> 16);
                int y = (int16_t)(o->ra_point & 0xffff);

                nv4_draw_setup(s, o, &dw, 1, 2, 3, 6);
                nv4_fill(&dw, x, y, v >> 16, v & 0xffff,
                         R(o, 0x304) & dw.mask);
                nv4_draw_done(&dw);
            }
        }
        return;
    case 0x38:                                  /* DVD subpicture */
        if (m == 0x33c) {
            nv4_dvd_subpicture(s, o);
        }
        if (m >= 0x300 && m < 0x340) {
            return;
        }
        break;
    case 0x52: case 0x53:                       /* swizzled, 3D surfaces */
        if (m >= 0x300 && m < 0x310) {
            return;                             /* latched for D3D */
        }
        break;
    case 0x39:                                  /* M2MF */
        if (m == 0x328) {
            nv4_m2mf(s, o);
            nv4_notify(s, o->ctx[0], 1);
        }
        return;
    }
    s->gr_unknown++;
    qemu_log_mask(LOG_UNIMP, "nv4: PGRAPH class %02x method %04x = %08x\n",
                  o->cls, m, v);
}

/* GDI rect A needs its point; keep both halves in the object */
static void nv4_gdi_rect_a(NV4State *s, NV4Obj *o, uint32_t m, uint32_t v)
{
    if (!(m & 4)) {
        o->ra_point = v;                        /* point: x<<16 | y */
        return;
    }
    {
        NV4Draw dw;
        uint32_t pt = o->ra_point;
        int x = (int16_t)(pt >> 16), y = (int16_t)(pt & 0xffff);
        int w = v >> 16, h = v & 0xffff;

        nv4_draw_setup(s, o, &dw, -1, 2, 3, 6);
        nv4_fill(&dw, x, y, w, h, o->color1 & dw.mask);
        nv4_draw_done(&dw);
    }
}

/* ------------------------------------------------------------------ */
/* puller                                                              */

/* park a software method in CACHE1 for the RM; the pusher stops */
static void nv4_fifo_trap(NV4State *s, int chid, uint32_t subc, uint32_t m,
                          uint32_t v, uint32_t why)
{
    uint32_t get = nv4_rreg(s, NV_PFIFO_CACHE1_GET) & 0x3fc;
    uint32_t i = get / 4;
    uint32_t push1 = nv4_rreg(s, NV_PFIFO_CACHE1_PUSH1);
    int cur = push1 & 0x1f;
    /* a trap from inside the pusher is a DMA channel's; else PIO */
    bool dma = s->fifo_busy;

    if (cur != chid) {
        /* CACHE1 context switch: park the old channel, load the new one */
        static const hwaddr live[] = { NV_PFIFO_CACHE1_DMA_PUT,
                                       NV_PFIFO_CACHE1_DMA_GET,
                                       NV_PFIFO_CACHE1_DMA_INSTANCE };

        for (int f = 0; f < 3; f++) {
            nv4_ramin_wr32(s, nv4_ramfc(s, cur) + f * 4,
                           nv4_rreg(s, live[f]));
            nv4_wreg(s, live[f], nv4_ramin_rd32(s, nv4_ramfc(s, chid) + f * 4));
        }
    }
    s->fifo_stall_dma = dma;
    if (dma) {
        s->dma_resume_chid = chid;
    }
    nv4_wreg(s, NV_PFIFO_CACHE1_PUSH1,
             (push1 & ~0x11fu) | chid | (dma ? 0x100 : 0));
    nv4_wreg(s, NV_PFIFO_CACHE1_METHOD + i * 8, m | (subc << 13));
    nv4_wreg(s, NV_PFIFO_CACHE1_DATA + i * 8, v);
    nv4_wreg(s, NV_PFIFO_CACHE1_PUT, (get + 4) & 0x3fc);
    /*
     * PULL0 bits 4 (hash failed) / 8 (software engine) are status: the RM's
     * fifoService writes PULL0 = 0 and only then reads them (ref/nv4-rm.md
     * 13.3), so they must survive the write.
     */
    s->pull0_status = why;
    s->fifo_stalled = true;
    s->fifo_stall_chid = chid;
    s->fifo_traps++;
    s->pfifo_intr |= NV_PFIFO_INTR_CACHE_ERROR;
    nv4_update_irq(s);
}

/*
 * NOTIFY 1 on an object: after its next operation PGRAPH raises its
 * NOTIFY interrupt and holds the puller for the RM (3.90 nvcore.vxd
 * C0029704). The RM reads the object back from CTX_SWITCH (0x400160 word
 * 0, 0x400164 the notifier instance in the high half, 0x40016C the
 * object, both in 16-byte units), the method from TRAPPED_ADDR (channel
 * in bits 24..27) and TRAPPED_DATA, pending and awaken from NOTIFY bits
 * 16 and 20 (C00387A6), writes the notifier and wakes the waiting client,
 * then re-enables FIFO access (0x400720 = 1), which lets the puller go on.
 * A client sleeping on that wake-up holds the Win16 lock in 9x DirectDraw.
 */
static void nv4_gr_awaken(NV4State *s, int chid, uint32_t subc, NV4Obj *o,
                          uint32_t m, uint32_t v)
{
    uint32_t w1 = nv4_ramin_rd32(s, o->inst + 4);
    uint32_t notify = o->ctx[0] ? o->ctx[0] >> 4 : w1 >> 16;

    o->notify_awaken = false;
    nv4_wreg(s, 0x400160, nv4_ramin_rd32(s, o->inst));
    nv4_wreg(s, 0x400164, (notify << 16) | (w1 & 0xffff));
    nv4_wreg(s, 0x400168, nv4_ramin_rd32(s, o->inst + 8));
    nv4_wreg(s, 0x40016c, (o->inst >> 4) & 0xffff);
    nv4_wreg(s, 0x400704, (uint32_t)chid << 24 | subc << 13 | m);
    nv4_wreg(s, 0x400708, v);
    nv4_wreg(s, 0x400714, 0x110000);            /* pending | awaken */
    nv4_wreg(s, NV_PGRAPH_NSOURCE, 1);          /* notification */
    s->pgraph_intr |= 1;                        /* NOTIFY */
    s->gr_notify_stall = true;
    s->fifo_stalled = true;
    if (s->fifo_busy) {
        s->dma_resume_chid = chid;
    }
    nv4_update_irq(s);
}

/* returns false when the method went to the RM (pusher must stop) */
static bool nv4_pull(NV4State *s, int chid, uint32_t subc, uint32_t m,
                     uint32_t v)
{
    NV4Chan *c = &s->chan[chid];

    if (m == 0) {                               /* bind object */
        uint32_t inst, eng;

        if (!nv4_ramht_find(s, chid, v, &inst, &eng)) {
            qemu_log_mask(LOG_UNIMP,
                          "nv4: ch %d subc %u bind %08x: not in RAMHT (RM object)\n",
                          chid, subc, v);
            /* the RM's own objects live outside RAMHT: it takes the bind
             * and every method on that subchannel until the next bind */
            c->subc_inst[subc] = 0;
            c->subc_handle[subc] = v;
            c->subc_engine[subc] = 0;
            nv4_fifo_trap(s, chid, subc, m, v, 0x10);
            return false;
        }
        c->subc_inst[subc] = inst;
        c->subc_handle[subc] = v;
        c->subc_engine[subc] = eng;
        nv4_wreg(s, NV_PFIFO_CACHE1_ENGINE,
                 (nv4_rreg(s, NV_PFIFO_CACHE1_ENGINE) & ~(3u << (subc * 4))) |
                 ((eng & 3) << (subc * 4)));
        if (eng != 1) {
            nv4_fifo_trap(s, chid, subc, m, v, 0x100);
            return false;
        }
        nv4_obj(s, inst);
        return true;
    }
    if (m < 0x100) {
        /* channel-level methods below 0x100 are the RM's */
        nv4_fifo_trap(s, chid, subc, m, v, 0x100);
        return false;
    }
    if (c->subc_engine[subc] != 1 || !c->subc_inst[subc]) {
        nv4_fifo_trap(s, chid, subc, m, v, 0x100);
        return false;
    }
    {
        NV4Obj *o = nv4_obj(s, c->subc_inst[subc]);
        bool awaken = o->notify_awaken && m != 0x104 &&
                      !(m >= 0x180 && m < 0x200);

        trace_nv4_gr_method(chid, o->cls, o->inst, m, v);
        if (o->cls == 0x4a && m >= 0x400 && m < 0x500) {
            nv4_gdi_rect_a(s, o, m, v);
            s->gr_methods++;
        } else {
            nv4_gr_method(s, chid, o, m, v);
        }
        if (awaken) {
            nv4_gr_awaken(s, chid, subc, o, m, v);
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* DMA pusher                                                          */

static void nv4_push_run(NV4State *s, int chid)
{
    NV4Chan *c = &s->chan[chid];
    NV4Dma pb;
    uint32_t put, get;
    int budget = 1 << 22;

    if (s->fifo_busy || s->fifo_stalled) {
        return;
    }
    s->fifo_busy = true;
    pb = nv4_dma(s, nv4_chan_get(s, chid, 2) << 4);
    put = nv4_chan_get(s, chid, 0);
    get = nv4_chan_get(s, chid, 1);
    trace_nv4_push_kick(chid, get, put, pb.limit);

    while (get != put && budget-- > 0) {
        uint32_t w;

        if (!pb.ok || get + 3 > pb.limit) {
            /* real hardware raises a DMA pusher error here; reading on
             * would only see zeros, i.e. empty headers, for ever */
            qemu_log_mask(LOG_GUEST_ERROR,
                          "nv4: ch %d pushbuf GET %08x past limit %08x "
                          "(PUT %08x); pusher stopped\n",
                          chid, get, pb.limit, put);
            break;
        }
        nv4_dma_rw(s, &pb, get, &w, 4, false);
        w = le32_to_cpu(w);
        get += 4;
        if (c->count) {
            uint32_t m = c->mthd, subc = c->subc;

            c->mthd += 4;
            c->count--;
            if (!nv4_pull(s, chid, subc, m, w)) {
                break;
            }
            continue;
        }
        if ((w & 0xe0000003) == 0x20000000) {   /* jump */
            trace_nv4_push_jump(chid, get - 4, w & 0x1ffffffc);
            get = w & 0x1ffffffc;
            continue;
        }
        if (w & 0xe0000003) {
            /*
             * The hardware stops with a DMA pusher error on an invalid
             * command; carrying on reads data words as headers, and a
             * stray "jump" sends GET anywhere.  GET stays on the word.
             */
            qemu_log_mask(LOG_GUEST_ERROR,
                          "nv4: ch %d pushbuf %08x: unsupported command %08x "
                          "(PUT %08x); pusher stopped\n",
                          chid, get - 4, w, put);
            get -= 4;
            break;
        }
        c->count = (w >> 18) & 0x7ff;
        c->subc = (w >> 13) & 7;
        c->mthd = w & 0x1ffc;
        trace_nv4_push_cmd(chid, get - 4, w, c->subc, c->mthd, c->count);
    }
    nv4_chan_set(s, chid, 1, get);
    s->fifo_busy = false;
    if (!s->fifo_stalled && get == put) {
        s->dma_resume_chid = -1;
    }
}

/*
 * Once the puller is free again, every DMA channel with PUT != GET gets
 * its turn, as the hardware's channel arbiter gives it: a PUT written
 * while another channel sat trapped in CACHE1 only recorded the work.
 * Channels are DMA ones by PFIFO_MODE (0x2504, a bit each), or by
 * having a push buffer instance while the RM leaves MODE at 0.
 */
static void nv4_push_pending(NV4State *s)
{
    uint32_t mode = nv4_rreg(s, 0x002504);

    for (int ch = 0; ch < NV4_CHANNELS && !s->fifo_stalled; ch++) {
        if (mode ? !(mode & (1u << ch)) : !nv4_chan_get(s, ch, 2)) {
            continue;
        }
        if (nv4_chan_get(s, ch, 0) != nv4_chan_get(s, ch, 1)) {
            nv4_push_run(s, ch);
        }
    }
}

/* ------------------------------------------------------------------ */
/* register / USER hooks                                               */

uint32_t nv4_fifo_user_read(NV4State *s, hwaddr off)
{
    int chid = (off >> 16) & 0xf;

    if ((off & 0x1fff) == 0x10) {               /* FREE, any subchannel */
        return s->pioq_n >= 31 ? 0 : 0x7c - 4 * s->pioq_n;
    }
    switch (off & 0xffff) {
    case 0x40:
        return nv4_chan_get(s, chid, 0);
    case 0x44:
        return nv4_chan_get(s, chid, 1);
    }
    return 0;
}

void nv4_fifo_user_write(NV4State *s, hwaddr off, uint32_t val)
{
    int chid = (off >> 16) & 0xf;
    uint32_t sub = off & 0xffff;

    if (sub == 0x40) {                          /* DMA_PUT */
        nv4_chan_set(s, chid, 0, val & 0x1ffffffc);
        nv4_push_run(s, chid);
        nv4_push_pending(s);
        return;
    }
    /* PIO: subchannel (sub >> 13), method (sub & 0x1ffc) */
    if ((sub & 0x1fff) >= 0x100 || (sub & 0x1fff) == 0) {
        if (s->fifo_stalled || s->pioq_n) {
            if (s->pioq_n < NV4_PIOQ) {
                unsigned i = (s->pioq_head + s->pioq_n++) % NV4_PIOQ;

                s->pioq[i].chid = chid;
                s->pioq[i].subc = (sub >> 13) & 7;
                s->pioq[i].m = sub & 0x1ffc;
                s->pioq[i].v = val;
            } else {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "nv4: PIO write %05x dropped (queue full)\n",
                              (unsigned)off);
            }
            return;
        }
        nv4_pull(s, chid, (sub >> 13) & 7, sub & 0x1ffc, val);
    }
}

/* replay PIO writes queued during a stall; stops if one traps again */
static void nv4_pioq_drain(NV4State *s)
{
    while (s->pioq_n && !s->fifo_stalled) {
        unsigned i = s->pioq_head;

        s->pioq_head = (s->pioq_head + 1) % NV4_PIOQ;
        s->pioq_n--;
        nv4_pull(s, s->pioq[i].chid, s->pioq[i].subc, s->pioq[i].m,
                 s->pioq[i].v);
    }
}

bool nv4_fifo_reg_read(NV4State *s, hwaddr a4, uint32_t *val)
{
    switch (a4) {
    case NV_PFIFO_CACHE1_STATUS: {
        uint32_t get = nv4_rreg(s, NV_PFIFO_CACHE1_GET) & 0x3fc;
        uint32_t put = nv4_rreg(s, NV_PFIFO_CACHE1_PUT) & 0x3fc;

        *val = get == put ? 0x10 : 0;           /* bit 4 empty */
        return true;
    }
    case NV_PFIFO_CACHE1_DMA_PUSH:
        /* bit 4 busy never, bit 8 empty */
        *val = (nv4_rreg(s, a4) & ~0x10u) | 0x100;
        return true;
    case 0x002080:
        *val = 0;
        return true;
    case NV_PFIFO_CACHE1_PULL0:
        *val = (nv4_rreg(s, a4) & ~0x1110u) | s->pull0_status;
        return true;
    }
    return false;
}

void nv4_fifo_reg_written(NV4State *s, hwaddr a4)
{
    uint32_t get, put;

    if (!s->fifo_stalled || s->gr_notify_stall) {
        return;
    }
    switch (a4) {
    case NV_PFIFO_CACHES:
    case NV_PFIFO_CACHE1_PULL0:
    case NV_PFIFO_CACHE1_GET:
        break;
    default:
        return;
    }
    get = nv4_rreg(s, NV_PFIFO_CACHE1_GET) & 0x3fc;
    put = nv4_rreg(s, NV_PFIFO_CACHE1_PUT) & 0x3fc;
    if (get != put || !(nv4_rreg(s, NV_PFIFO_CACHE1_PULL0) & 1) ||
        !(nv4_rreg(s, NV_PFIFO_CACHES) & 1)) {
        return;
    }
    /* the RM took the software method: carry on with the push buffer */
    s->pull0_status = 0;
    s->fifo_stalled = false;
    nv4_pioq_drain(s);
    if (!s->fifo_stalled && s->dma_resume_chid >= 0) {
        nv4_push_run(s, s->dma_resume_chid);
    }
    nv4_push_pending(s);
}

/* the RM is done with a PGRAPH NOTIFY: let the puller carry on */
void nv4_fifo_gr_access(NV4State *s, uint32_t val)
{
    if (!s->gr_notify_stall || !(val & 1)) {
        return;
    }
    s->gr_notify_stall = false;
    s->fifo_stalled = false;
    nv4_pioq_drain(s);
    if (!s->fifo_stalled && s->dma_resume_chid >= 0) {
        nv4_push_run(s, s->dma_resume_chid);
    }
    nv4_push_pending(s);
}

static void nv4_obj_free(gpointer p)
{
    g_free(p);
}

void nv4_fifo_init(NV4State *s)
{
    s->objs = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                    nv4_obj_free);
}

void nv4_fifo_reset(NV4State *s)
{
    memset(s->chan, 0, sizeof(s->chan));
    s->fifo_stalled = false;
    s->gr_notify_stall = false;
    s->fifo_busy = false;
    s->pull0_status = 0;
    s->pioq_head = s->pioq_n = 0;
    s->dma_resume_chid = -1;
    g_hash_table_remove_all(s->objs);
}

void nv4_fifo_finalize(NV4State *s)
{
    g_hash_table_destroy(s->objs);
}
