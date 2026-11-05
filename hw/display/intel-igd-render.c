/*
 * Intel GMA integrated graphics (Gen4 / i965 class): RENDER composites
 *
 * The 3D pipeline is not emulated.  What is emulated is the one way X's
 * intel driver (UXA) uses it on this generation: RENDER Composite as a
 * RECTLIST of textured rectangles through one of a handful of fixed pixel
 * shaders, with the result blended into the destination by the colour
 * calculator.  The shader is recognised by its binary; the state it reads
 * (binding table, surface and sampler states, vertex elements, blend
 * factors) is decoded from guest memory as the hardware would, and the
 * composite is done in C.  Anything else is skipped, and reported once
 * under -d unimp.
 *
 * Copyright (c) 2026
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "intel-igd.h"
#include "intel-igd-regs.h"
#include "trace.h"

/* 3D command opcodes (dw0 >> 16) */
#define CMD_URB_FENCE                   0x6000
#define CMD_CS_URB_STATE                0x6001
#define CMD_CONSTANT_BUFFER             0x6002
#define CMD_STATE_BASE_ADDRESS          0x6101
#define CMD_STATE_SIP                   0x6102
#define CMD_PIPELINE_SELECT             0x6104
#define CMD_PIPELINE_SELECT_G4X         0x6904
#define CMD_PIPELINED_POINTERS          0x7800
#define CMD_BINDING_TABLE_POINTERS      0x7801
#define CMD_VERTEX_BUFFERS              0x7808
#define CMD_VERTEX_ELEMENTS             0x7809
#define CMD_VF_STATISTICS               0x780b
#define CMD_VF_STATISTICS_G4X           0x680b
#define CMD_DRAWING_RECTANGLE           0x7900
#define CMD_CONSTANT_COLOR              0x7901
#define CMD_PIPE_CONTROL                0x7a00
#define CMD_3DPRIMITIVE                 0x7b00

#define PRIM_RECTLIST                   0x0f

/* surface formats */
#define SF_R32G32B32A32_FLOAT           0x000
#define SF_R32G32B32_FLOAT              0x040
#define SF_R32G32_FLOAT                 0x085
#define SF_B8G8R8A8_UNORM               0x0c0
#define SF_R10G10B10A2_UNORM            0x0c2
#define SF_R8G8B8A8_UNORM               0x0c7
#define SF_B10G10R10A2_UNORM            0x0d1
#define SF_R32_FLOAT                    0x0d8
#define SF_B8G8R8X8_UNORM               0x0e9
#define SF_R8G8B8X8_UNORM               0x0eb
#define SF_B10G10R10X2_UNORM            0x0ee
#define SF_B5G6R5_UNORM                 0x100
#define SF_B5G5R5A1_UNORM               0x102
#define SF_B4G4R4A4_UNORM               0x104
#define SF_A8_UNORM                     0x144
#define SF_R8G8B8_UNORM                 0x193

/* vertex fetch component controls */
#define VFC_NOSTORE                     0
#define VFC_STORE_SRC                   1
#define VFC_STORE_0                     2
#define VFC_STORE_1_FLT                 3

/* blend factors and functions */
#define BF_ONE                          0x01
#define BF_SRC_COLOR                    0x02
#define BF_SRC_ALPHA                    0x03
#define BF_DST_ALPHA                    0x04
#define BF_DST_COLOR                    0x05
#define BF_SRC_ALPHA_SATURATE           0x06
#define BF_ZERO                         0x11
#define BF_INV_SRC_COLOR                0x12
#define BF_INV_SRC_ALPHA                0x13
#define BF_INV_DST_ALPHA                0x14
#define BF_INV_DST_COLOR                0x15
#define BFN_ADD                         0
#define BFN_SUBTRACT                    1
#define BFN_REVERSE_SUBTRACT            2
#define BFN_MIN                         3
#define BFN_MAX                         4

/* sampler */
#define MAPFILTER_LINEAR                1
#define TEXCOORD_WRAP                   0
#define TEXCOORD_MIRROR                 1
#define TEXCOORD_CLAMP                  2
#define TEXCOORD_CLAMP_BORDER           4

#define VUE_DWORDS                      32
#define MAX_RENDER_DIM                  8192

/*
 * The pixel shaders of xf86-video-intel's i965_render.c (2.x), which differ
 * in where the colour comes from.  Recognised by length and FNV-1a hash.
 */
enum {
    PS_UNKNOWN,
    PS_NOMASK,                  /* src */
    PS_MASKCA,                  /* src * mask, per channel */
    PS_MASKCA_SRCALPHA,         /* src.a * mask, per channel */
    PS_MASKNOCA,                /* src * mask.a */
};

static const struct {
    uint16_t insns;
    uint64_t hash;
    int kind;
    bool projective;
} igd_ps_kernels[] = {
    { 32, 0xeec69c7d450c2ea0ULL, PS_NOMASK, false },
    { 40, 0x0fe255f346ef3a2cULL, PS_NOMASK, true },
    { 46, 0x1c7c0a2ff18c8ac3ULL, PS_MASKCA, false },
    { 62, 0x8ae584dbd8808b57ULL, PS_MASKCA, true },
    { 46, 0xb15d85f799c1d0fdULL, PS_MASKCA_SRCALPHA, false },
    { 62, 0xb7a3da1841f42fedULL, PS_MASKCA_SRCALPHA, true },
    { 46, 0x61e245200edce2ddULL, PS_MASKNOCA, false },
    { 62, 0x81a0fbfca881b241ULL, PS_MASKNOCA, true },
};

#define PS_MAX_INSNS    64

typedef struct IGDTex {
    IntelIGDSurf sf;
    uint32_t format;
    int w, h;
    bool linear;
    int wrap_s, wrap_t;
    /* a couple of whole rows, read on demand */
    uint8_t *row[2];
    int row_y[2];
    int row_next;
} IGDTex;

static uint32_t rd32(IntelIGDState *s, uint32_t gaddr)
{
    uint32_t v = 0;

    igd_gtt_rw(s, gaddr, &v, 4, false);
    return le32_to_cpu(v);
}

static void rdn(IntelIGDState *s, uint32_t gaddr, uint32_t *dw, int n)
{
    int i;

    igd_gtt_rw(s, gaddr, dw, n * 4, false);
    for (i = 0; i < n; i++) {
        dw[i] = le32_to_cpu(dw[i]);
    }
}

static uint64_t fnv1a(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ULL;

    while (n--) {
        h ^= *p++;
        h *= 0x100000001b3ULL;
    }
    return h;
}

static int igd_ps_identify(IntelIGDState *s, uint32_t kernel, bool *proj)
{
    uint8_t code[PS_MAX_INSNS * 16];
    int i;

    igd_gtt_rw(s, kernel, code, sizeof(code), false);
    for (i = 0; i < ARRAY_SIZE(igd_ps_kernels); i++) {
        if (fnv1a(code, igd_ps_kernels[i].insns * 16) ==
            igd_ps_kernels[i].hash) {
            *proj = igd_ps_kernels[i].projective;
            return igd_ps_kernels[i].kind;
        }
    }
    return PS_UNKNOWN;
}

/*
 * Pixel formats
 */

static int igd_fmt_cpp(uint32_t fmt)
{
    switch (fmt) {
    case SF_A8_UNORM:
        return 1;
    case SF_B5G6R5_UNORM:
    case SF_B5G5R5A1_UNORM:
    case SF_B4G4R4A4_UNORM:
        return 2;
    case SF_R8G8B8_UNORM:
        return 3;
    case SF_B8G8R8A8_UNORM:
    case SF_B8G8R8X8_UNORM:
    case SF_R8G8B8A8_UNORM:
    case SF_R8G8B8X8_UNORM:
    case SF_B10G10R10A2_UNORM:
    case SF_B10G10R10X2_UNORM:
    case SF_R10G10B10A2_UNORM:
        return 4;
    }
    return 0;
}

static void igd_unpack(uint32_t fmt, const uint8_t *p, float c[4])
{
    uint32_t v;

    switch (fmt) {
    case SF_A8_UNORM:
        c[0] = c[1] = c[2] = 0;
        c[3] = p[0] / 255.0f;
        return;
    case SF_B5G6R5_UNORM:
        v = lduw_le_p(p);
        c[0] = ((v >> 11) & 31) / 31.0f;
        c[1] = ((v >> 5) & 63) / 63.0f;
        c[2] = (v & 31) / 31.0f;
        c[3] = 1;
        return;
    case SF_B5G5R5A1_UNORM:
        v = lduw_le_p(p);
        c[0] = ((v >> 10) & 31) / 31.0f;
        c[1] = ((v >> 5) & 31) / 31.0f;
        c[2] = (v & 31) / 31.0f;
        c[3] = (v >> 15) & 1;
        return;
    case SF_B4G4R4A4_UNORM:
        v = lduw_le_p(p);
        c[0] = ((v >> 8) & 15) / 15.0f;
        c[1] = ((v >> 4) & 15) / 15.0f;
        c[2] = (v & 15) / 15.0f;
        c[3] = ((v >> 12) & 15) / 15.0f;
        return;
    case SF_R8G8B8_UNORM:
        c[0] = p[0] / 255.0f;
        c[1] = p[1] / 255.0f;
        c[2] = p[2] / 255.0f;
        c[3] = 1;
        return;
    case SF_R8G8B8A8_UNORM:
    case SF_R8G8B8X8_UNORM:
        c[0] = p[0] / 255.0f;
        c[1] = p[1] / 255.0f;
        c[2] = p[2] / 255.0f;
        c[3] = fmt == SF_R8G8B8X8_UNORM ? 1 : p[3] / 255.0f;
        return;
    case SF_B10G10R10A2_UNORM:
    case SF_B10G10R10X2_UNORM:
    case SF_R10G10B10A2_UNORM:
        v = ldl_le_p(p);
        c[fmt == SF_R10G10B10A2_UNORM ? 0 : 2] = (v & 1023) / 1023.0f;
        c[1] = ((v >> 10) & 1023) / 1023.0f;
        c[fmt == SF_R10G10B10A2_UNORM ? 2 : 0] = ((v >> 20) & 1023) /
                                                 1023.0f;
        c[3] = fmt == SF_B10G10R10X2_UNORM ? 1 : (v >> 30) / 3.0f;
        return;
    default:                    /* B8G8R8A8, B8G8R8X8 */
        c[2] = p[0] / 255.0f;
        c[1] = p[1] / 255.0f;
        c[0] = p[2] / 255.0f;
        c[3] = fmt == SF_B8G8R8X8_UNORM ? 1 : p[3] / 255.0f;
        return;
    }
}

static unsigned unorm(float f, unsigned max)
{
    return f <= 0 ? 0 : f >= 1 ? max : (unsigned)(f * max + 0.5f);
}

/* pack c into p, leaving the channels in keep (bit 0 = R .. 3 = A) */
static void igd_pack(uint32_t fmt, uint8_t *p, const float c[4], int keep)
{
    float o[4];
    int i;

    if (keep) {
        igd_unpack(fmt, p, o);
        for (i = 0; i < 4; i++) {
            o[i] = (keep & (1 << i)) ? o[i] : c[i];
        }
        c = o;
    }
    switch (fmt) {
    case SF_A8_UNORM:
        p[0] = unorm(c[3], 255);
        return;
    case SF_B5G6R5_UNORM:
        stw_le_p(p, unorm(c[0], 31) << 11 | unorm(c[1], 63) << 5 |
                 unorm(c[2], 31));
        return;
    case SF_B5G5R5A1_UNORM:
        stw_le_p(p, unorm(c[3], 1) << 15 | unorm(c[0], 31) << 10 |
                 unorm(c[1], 31) << 5 | unorm(c[2], 31));
        return;
    case SF_B4G4R4A4_UNORM:
        stw_le_p(p, unorm(c[3], 15) << 12 | unorm(c[0], 15) << 8 |
                 unorm(c[1], 15) << 4 | unorm(c[2], 15));
        return;
    case SF_R8G8B8_UNORM:
        p[0] = unorm(c[0], 255);
        p[1] = unorm(c[1], 255);
        p[2] = unorm(c[2], 255);
        return;
    case SF_R8G8B8A8_UNORM:
    case SF_R8G8B8X8_UNORM:
        p[0] = unorm(c[0], 255);
        p[1] = unorm(c[1], 255);
        p[2] = unorm(c[2], 255);
        p[3] = unorm(c[3], 255);
        return;
    case SF_B10G10R10A2_UNORM:
    case SF_B10G10R10X2_UNORM:
        stl_le_p(p, unorm(c[3], 3) << 30 | unorm(c[0], 1023) << 20 |
                 unorm(c[1], 1023) << 10 | unorm(c[2], 1023));
        return;
    case SF_R10G10B10A2_UNORM:
        stl_le_p(p, unorm(c[3], 3) << 30 | unorm(c[2], 1023) << 20 |
                 unorm(c[1], 1023) << 10 | unorm(c[0], 1023));
        return;
    default:
        p[0] = unorm(c[2], 255);
        p[1] = unorm(c[1], 255);
        p[2] = unorm(c[0], 255);
        p[3] = unorm(c[3], 255);
        return;
    }
}

/*
 * Surfaces and sampling
 */

/* SURFACE_STATE at gaddr; false if it is not a 2D surface we can do */
static bool igd_surface(IntelIGDState *s, uint32_t gaddr, IntelIGDSurf *sf,
                        uint32_t *fmt, int *w, int *h, int *wdis)
{
    uint32_t ss[4];

    rdn(s, gaddr, ss, 4);
    if (((ss[0] >> 29) & 7) != 1) {                     /* SURFTYPE_2D */
        return false;
    }
    *fmt = (ss[0] >> 18) & 0x1ff;
    sf->cpp = igd_fmt_cpp(*fmt);
    if (!sf->cpp || (ss[3] & 3) == 3) {                 /* Y-major tiles */
        return false;
    }
    if (wdis) {
        *wdis = ((ss[0] >> 16) & 1) | ((ss[0] >> 14) & 2) |
                ((ss[0] >> 12) & 4) | ((ss[0] >> 14) & 8);
    }
    sf->base = ss[1];
    *w = ((ss[2] >> 6) & 0x1fff) + 1;
    *h = ((ss[2] >> 19) & 0x1fff) + 1;
    sf->pitch = ((ss[3] >> 3) & 0x3ffff) + 1;
    sf->tiled = ss[3] & 2;
    return true;
}

static const uint8_t *igd_tex_row(IntelIGDState *s, IGDTex *t, int y)
{
    int i;

    for (i = 0; i < 2; i++) {
        if (t->row_y[i] == y) {
            return t->row[i];
        }
    }
    i = t->row_next;
    t->row_next ^= 1;
    igd_surf_rw_row(s, &t->sf, 0, y, t->row[i], t->w * t->sf.cpp, false);
    t->row_y[i] = y;
    return t->row[i];
}

static int igd_wrap(int mode, int i, int n, bool *border)
{
    switch (mode) {
    case TEXCOORD_WRAP:
        i %= n;
        return i < 0 ? i + n : i;
    case TEXCOORD_MIRROR:
        i %= 2 * n;
        if (i < 0) {
            i += 2 * n;
        }
        return i < n ? i : 2 * n - 1 - i;
    case TEXCOORD_CLAMP_BORDER:
        if (i < 0 || i >= n) {
            *border = true;
        }
        return i;
    default:
        return MIN(MAX(i, 0), n - 1);
    }
}

static void igd_texel(IntelIGDState *s, IGDTex *t, int x, int y, float c[4])
{
    bool border = false;

    x = igd_wrap(t->wrap_s, x, t->w, &border);
    y = igd_wrap(t->wrap_t, y, t->h, &border);
    if (border) {
        c[0] = c[1] = c[2] = c[3] = 0;  /* RENDER: transparent */
        return;
    }
    igd_unpack(t->format, igd_tex_row(s, t, y) + x * t->sf.cpp, c);
}

static void igd_sample(IntelIGDState *s, IGDTex *t, float u, float v,
                       float c[4])
{
    float x = u * t->w, y = v * t->h;
    float a[4], b[4], d[4], e[4], fx, fy;
    int x0, y0, i;

    if (!t->linear) {
        igd_texel(s, t, floorf(x), floorf(y), c);
        return;
    }
    x -= 0.5f;
    y -= 0.5f;
    x0 = floorf(x);
    y0 = floorf(y);
    fx = x - x0;
    fy = y - y0;
    igd_texel(s, t, x0, y0, a);
    igd_texel(s, t, x0 + 1, y0, b);
    igd_texel(s, t, x0, y0 + 1, d);
    igd_texel(s, t, x0 + 1, y0 + 1, e);
    for (i = 0; i < 4; i++) {
        c[i] = (a[i] * (1 - fx) + b[i] * fx) * (1 - fy) +
               (d[i] * (1 - fx) + e[i] * fx) * fy;
    }
}

static bool igd_tex_init(IntelIGDState *s, IGDTex *t, uint32_t ss_addr,
                         uint32_t sampler_addr)
{
    uint32_t smp[2];

    memset(t, 0, sizeof(*t));
    if (!igd_surface(s, ss_addr, &t->sf, &t->format, &t->w, &t->h, NULL)) {
        return false;
    }
    rdn(s, sampler_addr, smp, 2);
    t->linear = ((smp[0] >> 17) & 7) == MAPFILTER_LINEAR;      /* mag */
    t->wrap_s = (smp[1] >> 6) & 7;
    t->wrap_t = (smp[1] >> 3) & 7;
    t->row[0] = g_malloc(t->w * t->sf.cpp);
    t->row[1] = g_malloc(t->w * t->sf.cpp);
    t->row_y[0] = t->row_y[1] = -1;
    return true;
}

static void igd_tex_fini(IGDTex *t)
{
    g_free(t->row[0]);
    g_free(t->row[1]);
}

/*
 * Blending
 */

typedef struct IGDBlend {
    bool enable;
    int func, sf, df;           /* colour */
    int ia_func, ia_sf, ia_df;  /* alpha, when separate */
    bool ia;
} IGDBlend;

/*
 * Vertex fetch: build each vertex's URB entry from the vertex elements.
 */

static bool igd_fetch_vertex(IntelIGDState *s, uint32_t index, float *vue)
{
    IntelIGD3D *r = &s->r3d;
    int e, c;

    memset(vue, 0, VUE_DWORDS * sizeof(float));
    for (e = 0; e < r->nve; e++) {
        uint32_t ve0 = r->ve[e][0], ve1 = r->ve[e][1];
        int vb = (ve0 >> 27) & 31;
        uint32_t fmt = (ve0 >> 16) & 0x1ff;
        uint32_t dst = ve1 & 0xff;
        float src[4] = { 0, 0, 0, 1 };
        int n;

        if (!(ve0 & (1 << 26))) {
            continue;
        }
        switch (fmt) {
        case SF_R32_FLOAT:
            n = 1;
            break;
        case SF_R32G32_FLOAT:
            n = 2;
            break;
        case SF_R32G32B32_FLOAT:
            n = 3;
            break;
        case SF_R32G32B32A32_FLOAT:
            n = 4;
            break;
        default:
            qemu_log_mask(LOG_UNIMP,
                          "intel-igd: vertex element format 0x%x\n", fmt);
            return false;
        }
        if (vb >= IGD_NUM_VB) {
            return false;
        }
        for (c = 0; c < n; c++) {
            uint32_t v = rd32(s, r->vb[vb].addr + index * r->vb[vb].pitch +
                              (ve0 & 0x7ff) + c * 4);

            memcpy(&src[c], &v, 4);
        }
        for (c = 0; c < 4; c++) {
            int ctl = (ve1 >> (28 - c * 4)) & 7;
            float f;

            switch (ctl) {
            case VFC_STORE_SRC:
                f = src[c];
                break;
            case VFC_STORE_0:
                f = 0;
                break;
            case VFC_STORE_1_FLT:
                f = 1;
                break;
            default:
                continue;
            }
            if (dst + c < VUE_DWORDS) {
                vue[dst + c] = f;
            }
        }
    }
    return true;
}

/*
 * One RECTLIST rectangle: three corners, the fourth implied.
 */

typedef struct IGDRect {
    float pos[3][2];
    float attr[3][2][3];        /* [vertex][attribute][u v w] */
} IGDRect;

/* plane through three corners: a(x, y) = a0 + ax * x + ay * y */
static void igd_plane(const IGDRect *q, const float *val, float *p)
{
    float x0 = q->pos[0][0], y0 = q->pos[0][1];
    float x1 = q->pos[1][0] - x0, y1 = q->pos[1][1] - y0;
    float x2 = q->pos[2][0] - x0, y2 = q->pos[2][1] - y0;
    float d1 = val[1] - val[0], d2 = val[2] - val[0];
    float det = x1 * y2 - x2 * y1;

    if (det == 0) {
        p[0] = val[0];
        p[1] = p[2] = 0;
        return;
    }
    p[1] = (d1 * y2 - d2 * y1) / det;
    p[2] = (x1 * d2 - x2 * d1) / det;
    p[0] = val[0] - p[1] * x0 - p[2] * y0;
}

/*
 * The pixel pipeline works a row at a time on 8-bit RGBA: the textures are
 * fetched for the whole span (directly when they map texel-for-pixel, as
 * nearly every composite X does, or are a 1x1 repeating solid), combined as
 * the shader does, and blended into the destination row.
 */

static inline unsigned mul8(unsigned a, unsigned b)
{
    unsigned t = a * b + 128;

    return (t + (t >> 8)) >> 8;
}

static void igd_unpack_row(uint32_t fmt, const uint8_t *p, uint8_t *o, int n)
{
    int i;

    switch (fmt) {
    case SF_B8G8R8A8_UNORM:
    case SF_B8G8R8X8_UNORM:
        for (i = 0; i < n; i++, p += 4, o += 4) {
            o[0] = p[2];
            o[1] = p[1];
            o[2] = p[0];
            o[3] = fmt == SF_B8G8R8X8_UNORM ? 255 : p[3];
        }
        return;
    case SF_A8_UNORM:
        for (i = 0; i < n; i++, o += 4) {
            o[0] = o[1] = o[2] = 0;
            o[3] = p[i];
        }
        return;
    default: {
        int cpp = igd_fmt_cpp(fmt), c;
        float f[4];

        for (i = 0; i < n; i++, p += cpp, o += 4) {
            igd_unpack(fmt, p, f);
            for (c = 0; c < 4; c++) {
                o[c] = unorm(f[c], 255);
            }
        }
        return;
    }
    }
}

static void igd_pack_row(uint32_t fmt, uint8_t *p, const uint8_t *in, int n,
                         int keep)
{
    int i, c;

    if (!keep) {
        switch (fmt) {
        case SF_B8G8R8A8_UNORM:
        case SF_B8G8R8X8_UNORM:
            for (i = 0; i < n; i++, p += 4, in += 4) {
                p[0] = in[2];
                p[1] = in[1];
                p[2] = in[0];
                p[3] = in[3];
            }
            return;
        case SF_A8_UNORM:
            for (i = 0; i < n; i++, in += 4) {
                p[i] = in[3];
            }
            return;
        }
    }
    for (i = 0; i < n; i++, in += 4) {
        float f[4];

        for (c = 0; c < 4; c++) {
            f[c] = in[c] / 255.0f;
        }
        igd_pack(fmt, p + i * igd_fmt_cpp(fmt), f, keep);
    }
}

/* one texel, wrapped, as 8-bit RGBA */
static void igd_texel8(IntelIGDState *s, IGDTex *t, int x, int y, uint8_t *o)
{
    bool border = false;

    x = igd_wrap(t->wrap_s, x, t->w, &border);
    y = igd_wrap(t->wrap_t, y, t->h, &border);
    if (border) {
        memset(o, 0, 4);
        return;
    }
    igd_unpack_row(t->format, igd_tex_row(s, t, y) + x * t->sf.cpp, o, 1);
}

/* texels for pixels x0..x0+n-1 of row py (pixel centres) */
static void igd_tex_span(IntelIGDState *s, IGDTex *t, const float pl[3][3],
                         bool proj, int x0, int n, float py, uint8_t *out)
{
    const float eps = 1.0f / 4096;
    float u = pl[0][0] + pl[0][1] * (x0 + 0.5f) + pl[0][2] * py;
    float v = pl[1][0] + pl[1][1] * (x0 + 0.5f) + pl[1][2] * py;
    int i;

    if (t->w == 1 && t->h == 1 && t->wrap_s == TEXCOORD_WRAP &&
        t->wrap_t == TEXCOORD_WRAP) {
        /* a solid colour */
        igd_texel8(s, t, 0, 0, out);
        for (i = 1; i < n; i++) {
            memcpy(out + i * 4, out, 4);
        }
        return;
    }

    if (!proj && fabsf(pl[0][2]) * t->w < eps && fabsf(pl[1][1]) * t->h < eps &&
        fabsf(pl[0][1] * t->w - 1) < eps && fabsf(pl[1][2] * t->h - 1) < eps) {
        /* one texel per pixel: a straight copy of part of a texture row */
        float fx = u * t->w, fy = v * t->h;
        int sx = floorf(fx), sy = floorf(fy);
        bool aligned = fabsf(fx - sx - 0.5f) < 0.01f &&
                       fabsf(fy - sy - 0.5f) < 0.01f;

        if (!t->linear || aligned) {
            bool border = false;
            int wy = igd_wrap(t->wrap_t, sy, t->h, &border);

            if (border) {
                memset(out, 0, n * 4);
                return;
            }
            if (sx >= 0 && sx + n <= t->w) {
                igd_unpack_row(t->format,
                               igd_tex_row(s, t, wy) + sx * t->sf.cpp,
                               out, n);
                return;
            }
            for (i = 0; i < n; i++) {
                igd_texel8(s, t, sx + i, sy, out + i * 4);
            }
            return;
        }
    }

    for (i = 0; i < n; i++) {
        float px = x0 + i + 0.5f, uvw[3], c[4];
        int k;

        for (k = 0; k < 3; k++) {
            uvw[k] = pl[k][0] + pl[k][1] * px + pl[k][2] * py;
        }
        if (proj && uvw[2] != 0) {
            uvw[0] /= uvw[2];
            uvw[1] /= uvw[2];
        }
        igd_sample(s, t, uvw[0], uvw[1], c);
        for (k = 0; k < 4; k++) {
            out[i * 4 + k] = unorm(c[k], 255);
        }
    }
}

static unsigned igd_factor8(int f, const uint8_t *src, const uint8_t *dst,
                            int ch)
{
    switch (f) {
    case BF_ONE:
        return 255;
    case BF_SRC_COLOR:
        return src[ch];
    case BF_SRC_ALPHA:
        return src[3];
    case BF_DST_ALPHA:
        return dst[3];
    case BF_DST_COLOR:
        return dst[ch];
    case BF_SRC_ALPHA_SATURATE:
        return ch == 3 ? 255 : MIN(src[3], 255 - dst[3]);
    case BF_INV_SRC_COLOR:
        return 255 - src[ch];
    case BF_INV_SRC_ALPHA:
        return 255 - src[3];
    case BF_INV_DST_ALPHA:
        return 255 - dst[3];
    case BF_INV_DST_COLOR:
        return 255 - dst[ch];
    }
    return 0;
}

static void igd_blend_row(const IGDBlend *b, const uint8_t *src,
                          uint8_t *dst, int n)
{
    int i, ch;

    if (!b->enable) {
        memcpy(dst, src, n * 4);
        return;
    }
    if (b->func == BFN_ADD && !b->ia && b->sf == BF_ONE &&
        b->df == BF_INV_SRC_ALPHA) {
        /* OVER, by far the most common */
        for (i = 0; i < n; i++, src += 4, dst += 4) {
            unsigned ia = 255 - src[3];

            if (ia == 0) {
                memcpy(dst, src, 4);
            } else if (ia != 255) {
                for (ch = 0; ch < 4; ch++) {
                    dst[ch] = MIN(255u, src[ch] + mul8(dst[ch], ia));
                }
            } else {
                for (ch = 0; ch < 4; ch++) {
                    dst[ch] = MIN(255u, src[ch] + dst[ch]);
                }
            }
        }
        return;
    }
    for (i = 0; i < n; i++, src += 4, dst += 4) {
        uint8_t out[4];

        for (ch = 0; ch < 4; ch++) {
            bool alpha = ch == 3 && b->ia;
            int sfac = igd_factor8(alpha ? b->ia_sf : b->sf, src, dst, ch);
            int dfac = igd_factor8(alpha ? b->ia_df : b->df, src, dst, ch);
            int sv = mul8(src[ch], sfac), dv = mul8(dst[ch], dfac), r;

            switch (alpha ? b->ia_func : b->func) {
            case BFN_SUBTRACT:
                r = sv - dv;
                break;
            case BFN_REVERSE_SUBTRACT:
                r = dv - sv;
                break;
            case BFN_MIN:
                r = MIN(src[ch], dst[ch]);
                break;
            case BFN_MAX:
                r = MAX(src[ch], dst[ch]);
                break;
            default:
                r = sv + dv;
                break;
            }
            out[ch] = MIN(MAX(r, 0), 255);
        }
        memcpy(dst, out, 4);
    }
}

static void igd_draw_rect(IntelIGDState *s, const IGDRect *q, int kind,
                          bool proj, IGDTex *tex, int ntex,
                          const IntelIGDSurf *dsf, uint32_t dfmt, int dw,
                          int dh, int wdis, const IGDBlend *blend)
{
    IntelIGD3D *r = &s->r3d;
    float plane[2][3][3];       /* [attribute][u v w][a0 ax ay] */
    int xmin = r->drect_min & 0xffff, ymin = r->drect_min >> 16;
    int xmax = r->drect_max & 0xffff, ymax = r->drect_max >> 16;
    int x0, x1, y0, y1, y, a, k, i, n;
    float lx = q->pos[0][0], hx = q->pos[0][0];
    float ly = q->pos[0][1], hy = q->pos[0][1];
    g_autofree uint8_t *row = NULL;
    g_autofree uint8_t *buf = NULL;
    uint8_t *c0, *c1, *src, *dst;

    for (i = 1; i < 3; i++) {
        lx = MIN(lx, q->pos[i][0]);
        hx = MAX(hx, q->pos[i][0]);
        ly = MIN(ly, q->pos[i][1]);
        hy = MAX(hy, q->pos[i][1]);
    }
    /* pixels whose centres are inside, within the drawing rectangle */
    x0 = MAX((int)ceilf(lx - 0.5f), MAX(xmin, 0));
    x1 = MIN((int)ceilf(hx - 0.5f), MIN(xmax + 1, dw));
    y0 = MAX((int)ceilf(ly - 0.5f), MAX(ymin, 0));
    y1 = MIN((int)ceilf(hy - 0.5f), MIN(ymax + 1, dh));
    if (x0 >= x1 || y0 >= y1) {
        return;
    }
    if (x1 - x0 > MAX_RENDER_DIM || y1 - y0 > MAX_RENDER_DIM) {
        return;
    }
    n = x1 - x0;
    s->cs_budget -= MIN(s->cs_budget, (uint64_t)n * (y1 - y0) / 16);

    for (a = 0; a < ntex; a++) {
        for (k = 0; k < 3; k++) {
            float v[3] = { q->attr[0][a][k], q->attr[1][a][k],
                           q->attr[2][a][k] };

            igd_plane(q, v, plane[a][k]);
        }
    }

    row = g_malloc(n * dsf->cpp);
    buf = g_malloc(n * 4 * 4);
    c0 = buf;
    c1 = buf + n * 4;
    src = buf + n * 8;
    dst = buf + n * 12;
    for (y = y0; y < y1; y++) {
        float py = y + 0.5f;

        igd_tex_span(s, &tex[0], plane[0], proj, x0, n, py, c0);
        if (ntex > 1) {
            igd_tex_span(s, &tex[1], plane[1], proj, x0, n, py, c1);
        }
        switch (kind) {
        case PS_MASKCA:
            for (i = 0; i < n * 4; i++) {
                src[i] = mul8(c0[i], c1[i]);
            }
            break;
        case PS_MASKCA_SRCALPHA:
            for (i = 0; i < n * 4; i++) {
                src[i] = mul8(c0[(i & ~3) + 3], c1[i]);
            }
            break;
        case PS_MASKNOCA:
            for (i = 0; i < n * 4; i++) {
                src[i] = mul8(c0[i], c1[(i & ~3) + 3]);
            }
            break;
        default:
            memcpy(src, c0, n * 4);
            break;
        }

        igd_surf_rw_row(s, dsf, x0 * dsf->cpp, y, row, n * dsf->cpp, false);
        igd_unpack_row(dfmt, row, dst, n);
        igd_blend_row(blend, src, dst, n);
        igd_pack_row(dfmt, row, dst, n, wdis);
        igd_surf_rw_row(s, dsf, x0 * dsf->cpp, y, row, n * dsf->cpp, true);
    }
}

static void igd_3dprimitive(IntelIGDState *s, const uint32_t *cmd,
                            uint32_t len)
{
    IntelIGD3D *r = &s->r3d;
    uint32_t topology = (cmd[0] >> 10) & 0x1f;
    uint32_t count = len > 1 ? cmd[1] : 0, start = len > 2 ? cmd[2] : 0;
    uint32_t wm[5], cc[7], bt[3];
    uint32_t kernel, samplers, bt_addr, dfmt;
    IntelIGDSurf dsf;
    IGDTex tex[2];
    IGDBlend blend;
    int kind, ntex, dw, dh, wdis, i, a;
    bool proj = false;

    if (topology != PRIM_RECTLIST || (cmd[0] & (1 << 15))) {
        qemu_log_mask(LOG_UNIMP, "intel-igd: 3DPRIMITIVE topology 0x%x%s\n",
                      topology, (cmd[0] & (1 << 15)) ? " (indexed)" : "");
        return;
    }

    /* the pixel shader decides what is composited */
    rdn(s, r->general_base + (r->pp[4] & ~31), wm, 5);
    kernel = r->general_base + (wm[0] & ~63);
    kind = igd_ps_identify(s, kernel, &proj);
    if (kind == PS_UNKNOWN) {
        if (kernel != r->warned_kernel) {
            r->warned_kernel = kernel;
            qemu_log_mask(LOG_UNIMP,
                          "intel-igd: unknown pixel shader at 0x%08x, "
                          "primitive skipped\n", kernel);
        }
        return;
    }
    ntex = kind == PS_NOMASK ? 1 : 2;
    samplers = r->general_base + (wm[4] & ~31);

    bt_addr = r->surface_base + (r->bt_ps & ~31);
    rdn(s, bt_addr, bt, 3);
    if (!igd_surface(s, r->surface_base + (bt[0] & ~31), &dsf, &dfmt, &dw,
                     &dh, &wdis)) {
        qemu_log_mask(LOG_UNIMP, "intel-igd: unsupported render target\n");
        return;
    }
    for (a = 0; a < ntex; a++) {
        if (!igd_tex_init(s, &tex[a], r->surface_base + (bt[a + 1] & ~31),
                          samplers + a * 16)) {
            qemu_log_mask(LOG_UNIMP, "intel-igd: unsupported texture\n");
            while (a--) {
                igd_tex_fini(&tex[a]);
            }
            return;
        }
    }

    rdn(s, r->general_base + (r->pp[5] & ~31), cc, 7);
    blend.enable = cc[3] & (1 << 12);
    blend.ia = cc[3] & (1 << 13);
    blend.func = (cc[6] >> 29) & 7;
    blend.sf = (cc[6] >> 24) & 31;
    blend.df = (cc[6] >> 19) & 31;
    blend.ia_func = (cc[5] >> 12) & 7;
    blend.ia_sf = (cc[5] >> 7) & 31;
    blend.ia_df = (cc[5] >> 2) & 31;

    trace_intel_igd_render(kind, proj, dsf.base, dfmt, count);

    for (i = 0; i + 3 <= count && s->cs_budget; i += 3) {
        IGDRect q;
        float vue[VUE_DWORDS];
        int v;

        for (v = 0; v < 3; v++) {
            if (!igd_fetch_vertex(s, start + i + v, vue)) {
                goto out;
            }
            /* position at VUE dwords 4..7, attributes from 8 on */
            q.pos[v][0] = vue[4] + (int16_t)r->drect_origin;
            q.pos[v][1] = vue[5] + (int16_t)(r->drect_origin >> 16);
            for (a = 0; a < ntex; a++) {
                q.attr[v][a][0] = vue[8 + a * 4];
                q.attr[v][a][1] = vue[9 + a * 4];
                q.attr[v][a][2] = proj ? vue[10 + a * 4] : 1;
            }
        }
        igd_draw_rect(s, &q, kind, proj, tex, ntex, &dsf, dfmt, dw, dh, wdis,
                      &blend);
    }
out:
    for (a = 0; a < ntex; a++) {
        igd_tex_fini(&tex[a]);
    }
}

static void igd_pipe_control(IntelIGDState *s, const uint32_t *cmd,
                             uint32_t len)
{
    uint32_t val;

    if (len < 4 || ((cmd[0] >> 14) & 3) != 1) {        /* write immediate */
        return;
    }
    val = cpu_to_le32(cmd[2]);
    if (cmd[1] & (1 << 2)) {
        igd_gtt_rw(s, cmd[1] & ~7, &val, 4, true);
    } else {
        igd_phys_rw(s, cmd[1] & ~7, &val, 4, true);
    }
}

/* returns false for what is not emulated */
bool igd_render_cmd(IntelIGDState *s, const uint32_t *cmd, uint32_t len)
{
    IntelIGD3D *r = &s->r3d;
    uint32_t i;

    switch (cmd[0] >> 16) {
    case CMD_PIPELINE_SELECT:
    case CMD_PIPELINE_SELECT_G4X:
    case CMD_URB_FENCE:
    case CMD_CS_URB_STATE:
    case CMD_CONSTANT_BUFFER:
    case CMD_STATE_SIP:
    case CMD_VF_STATISTICS:
    case CMD_VF_STATISTICS_G4X:
    case CMD_CONSTANT_COLOR:
        return true;            /* nothing the composites depend on */
    case CMD_STATE_BASE_ADDRESS:
        if (len >= 3) {
            if (cmd[1] & 1) {
                r->general_base = cmd[1] & ~0xfff;
            }
            if (cmd[2] & 1) {
                r->surface_base = cmd[2] & ~0xfff;
            }
        }
        return true;
    case CMD_PIPELINED_POINTERS:
        for (i = 0; i < 6 && i + 1 < len; i++) {
            r->pp[i] = cmd[i + 1];
        }
        return true;
    case CMD_BINDING_TABLE_POINTERS:
        if (len >= 6) {
            r->bt_ps = cmd[5];
        }
        return true;
    case CMD_DRAWING_RECTANGLE:
        if (len >= 4) {
            r->drect_min = cmd[1];
            r->drect_max = cmd[2];
            r->drect_origin = cmd[3];
        }
        return true;
    case CMD_VERTEX_BUFFERS:
        for (i = 1; i + 1 < len; i += 4) {
            int n = (cmd[i] >> 27) & 31;

            if (n < IGD_NUM_VB) {
                r->vb[n].pitch = cmd[i] & 0x7ff;
                r->vb[n].addr = cmd[i + 1];
            }
        }
        return true;
    case CMD_VERTEX_ELEMENTS:
        r->nve = 0;
        for (i = 1; i + 1 < len && r->nve < IGD_NUM_VE; i += 2) {
            r->ve[r->nve][0] = cmd[i];
            r->ve[r->nve][1] = cmd[i + 1];
            r->nve++;
        }
        return true;
    case CMD_PIPE_CONTROL:
        igd_pipe_control(s, cmd, len);
        return true;
    case CMD_3DPRIMITIVE:
        igd_3dprimitive(s, cmd, len);
        return true;
    }
    return false;
}
