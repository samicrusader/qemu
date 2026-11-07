/*
 * Rendition Verite V2200 Pixel and Fill Engines.  See stb-v2200-pix.h.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <string.h>
#include "stb-v2200-pix.h"

/*
 * Stride, spec 4.3.  Two shift distances are summed, and three of the
 * eight encodings are themselves a sum of two shifts - which is how a
 * power-of-two shifter reaches 800 and 1600 byte scanlines.
 *
 *   Address = Base + (Y << dist0) + (Y << dist1) + X * bytes_per_pixel
 */
static uint32_t stride_term(uint32_t y, unsigned v0, unsigned v1)
{
    static const int d0a[8] = { -1, 8, 9, 10, 2, 8, 9, 10 };
    static const int d0b[8] = { -1, -1, -1, -1, -1, 9, 6, 7 };
    static const int d1[8]  = { -1, 4, 5, 6, 7, 10, 11, 12 };
    uint32_t a = 0;

    if (d0a[v0] >= 0) {
        a += y << d0a[v0];
    }
    if (d0b[v0] >= 0) {
        a += y << d0b[v0];
    }
    if (d1[v1] >= 0) {
        a += y << d1[v1];
    }
    return a;
}

static unsigned fmt_bpp(unsigned fmt);

unsigned v2200_pix_bpp(const V2200Pix *p)
{
    switch (p->reg[PIX_DSTFMT] & 0xF) {
    case 1: case 2: case 3: return 1;
    case 4: case 5: case 6: case 7: return 2;
    case 0xC: case 0xD: return 4;
    default: return 1;
    }
}

static uint32_t dst_addr(const V2200Pix *p, uint32_t x, uint32_t y)
{
    uint32_t s = p->reg[PIX_STRIDE];

    return p->reg[PIX_DSTBASE] +
           stride_term(y, (s >> 8) & 7, (s >> 12) & 7) +
           x * v2200_pix_bpp(p);
}

static uint32_t src_addr(const V2200Pix *p, uint32_t u, uint32_t v)
{
    uint32_t s = p->reg[PIX_STRIDE];
    unsigned sfmt = p->reg[PIX_SRCMODE] & 0xF;

    return p->reg[PIX_SRCBASE] +
           stride_term(v, s & 7, (s >> 4) & 7) +
           u * (sfmt == 0xD ? 2 : sfmt ? fmt_bpp(sfmt)
                                       : v2200_pix_bpp(p));
}

/* The sixteen raster ops of DstMode b3:b0 (spec 4.4). */
static uint32_t alu_mode(unsigned mode, uint32_t s, uint32_t d)
{
    switch (mode) {
    case 0x0: return 0;
    case 0x1: return ~(s | d);
    case 0x2: return ~s & d;
    case 0x3: return ~s;
    case 0x4: return s & ~d;
    case 0x5: return ~d;
    case 0x6: return s ^ d;
    case 0x7: return ~(s & d);
    case 0x8: return s & d;
    case 0x9: return ~(s ^ d);
    case 0xA: return d;
    case 0xB: return s | ~d;
    case 0xC: return s;                 /* Replace */
    case 0xD: return ~s | d;
    case 0xE: return s | d;
    default:  return 0xFFFFFFFFu;
    }
}

static uint32_t rd(V2200Pix *p, uint32_t a, unsigned n)
{
    uint8_t b[4];
    uint32_t v = 0;
    unsigned i;

    if (p->mem && a < p->mem_size && p->mem_size - a >= n) {
        const uint8_t *m = p->mem;

        if (n == 4 && !(a & 3)) {
            if (p->mem_lanes == 3) {
                return (uint32_t)m[a] | (uint32_t)m[a + 1] << 8 |
                       (uint32_t)m[a + 2] << 16 | (uint32_t)m[a + 3] << 24;
            }
            if (p->mem_lanes == 0) {
                return (uint32_t)m[a] << 24 | (uint32_t)m[a + 1] << 16 |
                       (uint32_t)m[a + 2] << 8 | (uint32_t)m[a + 3];
            }
        }
        for (i = 0; i < n; i++) {
            v = (v << 8) | m[(a + i) ^ p->mem_lanes];
        }
        return v;
    }
    if (!p->read || !p->read(p->opaque, a, b, n)) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        v = (v << 8) | b[i];
    }
    return v;
}

static void wr(V2200Pix *p, uint32_t a, unsigned n, uint32_t v)
{
    uint8_t b[4];
    unsigned i;

    if (p->mem && a < p->mem_size && p->mem_size - a >= n) {
        uint8_t *m = p->mem;

        if (n == 4 && !(a & 3) && p->mem_lanes == 3) {
            m[a] = v; m[a + 1] = v >> 8; m[a + 2] = v >> 16; m[a + 3] = v >> 24;
            return;
        }
        for (i = 0; i < n; i++) {
            m[(a + i) ^ p->mem_lanes] = (uint8_t)(v >> ((n - 1 - i) * 8));
        }
        return;
    }

    for (i = 0; i < n; i++) {
        b[i] = (uint8_t)(v >> ((n - 1 - i) * 8));
    }
    if (p->write) {
        p->write(p->opaque, a, b, n);
    }
}

/*
 * Pixel formats, spec table 4.5.  Everything inside the engine is 8888
 * ARGB and the format conversion happens at the edges, which is what lets
 * dither, fog and blending see real colour components.  A format that
 * round-trips (332 to 332, 565 to 565) is bit-exact through here, so the
 * plain BitBlt path is unaffected.
 */
static unsigned fmt_bpp(unsigned fmt)
{
    switch (fmt & 0xF) {
    case 1: case 2: case 3: return 1;
    case 4: case 5: case 6: case 7: return 2;
    case 0xC: case 0xD: return 4;
    default: return 1;
    }
}

static uint32_t unpack(unsigned fmt, uint32_t v)
{
    unsigned r, g, b, a = 255;

    switch (fmt & 0xF) {
    case 1:                                     /* 8-bit 332        */
        r = ((v >> 5) & 7) * 255 / 7;
        g = ((v >> 2) & 7) * 255 / 7;
        b = (v & 3) * 255 / 3;
        break;
    case 2:                                     /* 8-bit intensity  */
        r = g = b = v & 0xFF;
        break;
    case 3:                                     /* 8-bit alpha      */
        r = g = b = 255;
        a = v & 0xFF;
        break;
    case 4:                                     /* 16-bit 565       */
        r = ((v >> 11) & 0x1F) * 255 / 31;
        g = ((v >> 5) & 0x3F) * 255 / 63;
        b = (v & 0x1F) * 255 / 31;
        break;
    case 5:                                     /* 16-bit 4444      */
        a = ((v >> 12) & 0xF) * 17;
        r = ((v >> 8) & 0xF) * 17;
        g = ((v >> 4) & 0xF) * 17;
        b = (v & 0xF) * 17;
        break;
    case 6:                                     /* 16-bit 1555      */
        a = (v & 0x8000) ? 255 : 0;
        r = ((v >> 10) & 0x1F) * 255 / 31;
        g = ((v >> 5) & 0x1F) * 255 / 31;
        b = (v & 0x1F) * 255 / 31;
        break;
    default:                                    /* 32-bit 8888      */
        return v;
    }
    return ((uint32_t)a << 24) | ((uint32_t)r << 16) |
           ((uint32_t)g << 8) | b;
}

/*
 * The 4x4 perfect-magic-square dither of spec 4.8.  DitherOffset carries
 * two-bit X and Y offsets (b1:b0 and b5:b4) that are added to the low two
 * bits of the integer coordinates, so a dithered image is bit-identical
 * wherever the window sits.
 */
static const uint8_t dither_matrix[4][4] = {
    {  0, 12,  3, 15 },
    {  7, 11,  4,  8 },
    { 13,  1, 14,  2 },
    { 10,  6,  9,  5 },
};

static unsigned dither_bias(const V2200Pix *p, uint32_t x, uint32_t y,
                            unsigned keep)
{
    uint32_t off = p->reg[PIX_DITHEROFF];
    unsigned dx = (x + (off & 3)) & 3;
    unsigned dy = (y + ((off >> 4) & 3)) & 3;
    unsigned drop = 8 - keep;

    if (!(p->reg[PIX_DSTMODE] & DSTMODE_DITHER) || drop == 0 || drop > 8) {
        return 0;
    }
    /* Spread the 4-bit matrix value across the bits being discarded. */
    return ((unsigned)dither_matrix[dy][dx] << drop) >> 4;
}

static unsigned clamp8(unsigned v)
{
    return v > 255 ? 255 : v;
}

static uint32_t pack(const V2200Pix *p, unsigned fmt, uint32_t argb,
                     uint32_t x, uint32_t y)
{
    unsigned a = (argb >> 24) & 0xFF, r = (argb >> 16) & 0xFF;
    unsigned g = (argb >> 8) & 0xFF, b = argb & 0xFF;

    switch (fmt & 0xF) {
    case 1:
        r = clamp8(r + dither_bias(p, x, y, 3));
        g = clamp8(g + dither_bias(p, x, y, 3));
        b = clamp8(b + dither_bias(p, x, y, 2));
        return ((r >> 5) << 5) | ((g >> 5) << 2) | (b >> 6);
    case 2:
        return (r * 77 + g * 151 + b * 28) >> 8;
    case 3:
        return a;
    case 4:
        r = clamp8(r + dither_bias(p, x, y, 5));
        g = clamp8(g + dither_bias(p, x, y, 6));
        b = clamp8(b + dither_bias(p, x, y, 5));
        return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
    case 5:
        return ((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) |
               (b >> 4);
    case 6:
        return (a >= 128 ? 0x8000u : 0) | ((r >> 3) << 10) |
               ((g >> 3) << 5) | (b >> 3);
    default:
        return argb;
    }
}

/*
 * Fog, spec 4.11: NewColor = f * (SrcColor - FogColor) + FogColor, with
 * f = 0 full fog and f = 255 none.
 */
static uint32_t apply_fog(const V2200Pix *p, uint32_t argb)
{
    uint32_t fc = p->reg[PIX_FOGCOLOR];
    unsigned f = p->fog & 0xFF;
    unsigned i, out = argb & 0xFF000000u;

    if (!(p->reg[PIX_DSTMODE] & DSTMODE_FOG) ||
        (p->reg[PIX_DSTMODE] & DSTMODE_YUV2RGB)) {
        return argb;                    /* spec 4.15 forbids both at once */
    }
    for (i = 0; i < 3; i++) {
        int sc = (int)((argb >> (i * 8)) & 0xFF);
        int fo = (int)((fc >> (i * 8)) & 0xFF);
        int nv = (f * (sc - fo)) / 255 + fo;

        if (nv < 0) {
            nv = 0;
        }
        if (nv > 255) {
            nv = 255;
        }
        out |= (uint32_t)nv << (i * 8);
    }
    return out;
}

/*
 * The Z buffer, spec 4.4.  ZBufMode picks the comparison, ZBufWrMode says
 * whether a passing pixel writes it back, and the buffer is 16-bit,
 * half-word aligned, addressed with the Stride register's own ZStride
 * pair.  Nothing in the Tulsa microcode programs ZBase or ZStride, so
 * this path is written from the specification and is not exercised by
 * anything on this card - it is here so that it exists, and it is
 * deliberately inert until a caller sets ZBufMode to something other
 * than "replace always".
 */
static bool z_test(V2200Pix *p, uint32_t x, uint32_t y)
{
    unsigned mode = (p->reg[PIX_DSTMODE] & DSTMODE_ZBUFMODE) >> 12;
    uint32_t s = p->reg[PIX_STRIDE];
    uint32_t addr, oldz, newz = (p->z >> 11) & 0xFFFF;
    bool pass;

    if (mode == 0) {
        return true;                            /* no Z read at all */
    }
    if (mode == 7) {
        return false;                           /* replace never    */
    }
    addr = p->reg[PIX_ZBASE] +
           stride_term(y, (s >> 16) & 7, (s >> 20) & 7) + x * 2;
    oldz = rd(p, addr, 2);
    switch (mode) {
    case 1: pass = newz <  oldz; break;
    case 2: pass = newz == oldz; break;
    case 3: pass = newz <= oldz; break;
    case 4: pass = newz >  oldz; break;
    case 6: pass = newz >= oldz; break;
    default: pass = true; break;
    }
    if (!pass) {
        p->zrejects++;
        return false;
    }
    if (p->reg[PIX_DSTMODE] & DSTMODE_ZBUFWR) {
        wr(p, addr, 2, newz);
    }
    return true;
}

/*
 * One pixel.  PMask is the plane mask and the ALU mode comes from
 * DstMode; scissoring uses ScissorX/ScissorY, which the microcode
 * programs from CMD_SETCLIPPING.
 */
/*
 * The blend unit, spec table 4.4.  BlendSrcFunc is DstMode b7:4 and
 * BlendDstFunc b11:8, and the two function tables are *not* the same:
 * code 0 is BlendDstColor on the source side and BlendSrcColor on the
 * destination side, 10 and 11 likewise swap.  The result is
 * src * SrcFunc + dst * DstFunc per channel, saturated, and it feeds
 * the ALU as the new source.  "Other blend functions are disabled when
 * [YUV2RGB] is set", so the caller keeps the two apart.
 */
static unsigned blend_factor(unsigned code, bool for_dst, unsigned chan,
                             uint32_t s, uint32_t d)
{
    unsigned sa = (s >> 24) & 0xFF, da = (d >> 24) & 0xFF;
    unsigned sc = (s >> (chan * 8)) & 0xFF;
    unsigned dc = (d >> (chan * 8)) & 0xFF;
    unsigned sat = sa < 255 - da ? sa : 255 - da;

    switch (code) {
    case 0:  return for_dst ? sc : dc;
    case 1:  return 255 - (for_dst ? sc : dc);
    case 2:  return sa;
    case 3:  return 255 - sa;
    case 4:  return da;
    case 5:  return 255 - da;
    case 6:  return 0;
    case 7:  return 255;
    case 8:  return sat;
    case 9:  return 255 - sat;
    case 10: return for_dst ? dc : sc;
    case 11: return 255 - (for_dst ? dc : sc);
    default: return 255;                /* 15, AddSigned, handled above */
    }
}

static uint32_t blend(const V2200Pix *p, uint32_t s, uint32_t d)
{
    unsigned sf = (p->reg[PIX_DSTMODE] >> 4) & 0xF;
    unsigned df = (p->reg[PIX_DSTMODE] >> 8) & 0xF;
    /*
     * Only the colour factors (0, 1, 10, 11) differ per channel; the
     * alpha, constant and saturate factors are worked out once per pixel
     * (section 193), which is the same arithmetic in fewer steps.
     */
    bool sper = sf <= 1 || sf == 10 || sf == 11;
    bool dper = df <= 1 || df == 10 || df == 11;
    unsigned fs = sper ? 0 : blend_factor(sf, false, 0, s, d);
    unsigned fd = dper ? 0 : blend_factor(df, true, 0, s, d);
    uint32_t out = 0;
    unsigned k;

    for (k = 0; k < 4; k++) {
        int sc = (int)((s >> (k * 8)) & 0xFF);
        int dc = (int)((d >> (k * 8)) & 0xFF);
        int v;

        if (sf == 0xF) {                        /* BlendAddSignedSrc   */
            v = sc + dc - 128;
        } else if (df == 0xF) {                 /* BlendAddSignedDst   */
            v = dc + sc - 128;
        } else {
            v = (sc * (int)(sper ? blend_factor(sf, false, k, s, d) : fs) +
                 dc * (int)(dper ? blend_factor(df, true, k, s, d) : fd) +
                 127) / 255;
        }
        if (v < 0) {
            v = 0;
        } else if (v > 255) {
            v = 255;
        }
        out |= (uint32_t)v << (k * 8);
    }
    return out;
}

static void put_pixel(V2200Pix *p, uint32_t x, uint32_t y, uint32_t argb)
{
    unsigned fmt = p->reg[PIX_DSTFMT] & 0xF;
    unsigned bpp = v2200_pix_bpp(p);
    uint32_t sx = p->reg[PIX_SCISSORX], sy = p->reg[PIX_SCISSORY];
    uint32_t a, d, r, mask, src;

    /*
     * DstMode b25: "pixels with texture unit output of Alpha <=
     * AlphaThres will not be written".  This is how the colour-key
     * handlers drop the keyed texels that chroma_black() zeroed.
     */
    if ((p->reg[PIX_DSTMODE] & DSTMODE_TRANSPREJ) &&
        ((argb >> 24) & 0xFF) <= (p->reg[PIX_ALPHATHRES] & 0xFF)) {
        return;
    }
    if (sx) {
        uint32_t l = (sx >> 16) & 0xFFF, rt = sx & 0xFFF;

        if (rt && (x < l || x >= rt)) {
            return;
        }
    }
    if (sy) {
        uint32_t t = (sy >> 16) & 0xFFF, b = sy & 0xFFF;

        if (b && (y < t || y >= b)) {
            return;
        }
    }
    if (!z_test(p, x, y)) {
        return;
    }
    src = pack(p, fmt, apply_fog(p, argb), x, y);
    a = dst_addr(p, x, y);
    d = (p->reg[PIX_DSTMODE] & DSTMODE_DSTRDDIS)
      ? pack(p, fmt, p->reg[PIX_DSTCOLOR], x, y)
      : rd(p, a, bpp);
    if ((p->reg[PIX_DSTMODE] & DSTMODE_BLEND) &&
        !(p->reg[PIX_DSTMODE] & DSTMODE_YUV2RGB)) {
        src = pack(p, fmt, blend(p, apply_fog(p, argb),
                                 unpack(fmt, d)), x, y);
    }
    r = alu_mode(p->reg[PIX_DSTMODE] & 0xF, src, d);
    mask = p->reg[PIX_PMASK];
    if (bpp < 4) {
        mask &= (1u << (bpp * 8)) - 1;
    }
    if (mask) {
        r = (r & mask) | (d & ~mask);
    }
    wr(p, a, bpp, r);
    p->pixels++;
}

/*
 * The pattern register, spec 4.7.  The current bit is ~PatOffset & 0x1F of
 * Pat - bit 31 is the leftmost - and PatOffset advances after every pixel
 * even when the pixel is scissored away, wrapping at PatLengthM1.  A clear
 * bit selects the background, which is not drawn at all unless PatOpaque.
 */
#define PATMODE_ENABLE  (1u << 16)
#define PATMODE_OPAQUE  (1u << 17)

static bool pattern_pixel(V2200Pix *p, uint32_t *colour)
{
    uint32_t mode = p->reg[PIX_PATMODE];
    uint32_t off, bit;

    if (!(mode & PATMODE_ENABLE)) {
        return true;
    }
    off = p->reg[PIX_PATOFFSET] & 0x1F;
    bit = (p->reg[PIX_PATTERN] >> (~off & 0x1F)) & 1;
    p->reg[PIX_PATOFFSET] = (off != (mode & 0x1F)) ? off + 1 : 0;
    if (bit) {
        return true;
    }
    if (!(mode & PATMODE_OPAQUE)) {
        return false;                   /* transparent background */
    }
    *colour = p->reg[PIX_BGCOLOR];
    return true;
}

/*
 * Colour-space conversion, spec 4.15.  The source is 4:2:2 - two pixels
 * per 32-bit word sharing one Cb/Cr pair - and the conversion runs in the
 * blend hardware, which is why the spec forbids blending and fog while it
 * is on and why FogColor is reused to carry YUVBlack in its green byte.
 *
 *   sY = (YUVContrast + 256) * (Y - YUVBlack) + 128
 *   R  = (sY + 407*(Cr-128)) / 255
 *   G  = (sY - 207*(Cr-128) - 100*(Cb-128)) / 255
 *   B  = (sY + 515*(Cb-128)) / 255
 *
 * YUVBlack is nominally 16 and YUVContrast 41, which is MPEG's range.
 */
static uint32_t yuv_to_rgb(const V2200Pix *p, unsigned y, unsigned cb,
                           unsigned cr)
{
    int black = (int)((p->reg[PIX_FOGCOLOR] >> 8) & 0xFF);
    int contrast = (int)(p->reg[PIX_YUVCONTRAST] & 0xFF);
    int sy = (contrast + 256) * ((int)y - black) + 128;
    int dr = (int)cr - 128, db = (int)cb - 128;
    int r = (sy + 407 * dr) / 255;
    int g = (sy - 207 * dr - 100 * db) / 255;
    int b = (sy + 515 * db) / 255;

    if (r < 0) { r = 0; } else if (r > 255) { r = 255; }
    if (g < 0) { g = 0; } else if (g > 255) { g = 255; }
    if (b < 0) { b = 0; } else if (b > 255) { b = 255; }
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) |
           (uint32_t)b;
}

/*
 * SrcMask wraps the texture, SwapUV exchanges the two coordinates, and
 * SrcFmt - SrcMode b3:b0 - says how to unpack what comes back.  The
 * result is 8888 ARGB like everything else inside the engine.
 */
/*
 * "If set and chroma key matches, texture data (a, r, g, b) =
 * (0, 128, 16, 128)" - the YUV black triple, which the conversion then
 * turns into real black.  With the bit clear the texel is simply zero.
 * Either way alpha is 0, so TranspReject drops it.
 */
static uint32_t chroma_black(const V2200Pix *p)
{
    if (!(p->reg[PIX_SRCMODE] & SRCMODE_CHROMABLKY)) {
        return 0;
    }
    if (p->reg[PIX_DSTMODE] & DSTMODE_YUV2RGB) {
        return yuv_to_rgb(p, 16, 128, 128) & 0x00FFFFFFu;
    }
    return 0x00801080u;
}

/*
 * The chroma compare of spec 4.14 runs on "LeftJustifiedRawTexelData" -
 * the texel as read, with 8- and 16-bit sources replicated up to 32
 * bits so one mask covers every format.
 */
static uint32_t raw_left(unsigned sbpp, uint32_t w)
{
    switch (sbpp) {
    case 1:  return (w & 0xFFu) * 0x01010101u;
    case 2:  return ((w & 0xFFFFu) << 16) | (w & 0xFFFFu);
    default: return w;
    }
}

static bool chroma_hit(const V2200Pix *p, uint32_t left)
{
    uint32_t m = p->reg[PIX_CHROMAMASK];

    return (left & m) == (p->reg[PIX_CHROMACOLOR] & m);
}

static uint32_t texel_point(V2200Pix *p, uint32_t u, uint32_t v,
                            unsigned bpp)
{
    uint32_t mask = p->reg[PIX_SRCMASK];
    uint32_t umask = mask & 0x7FF, vmask = (mask >> 16) & 0x7FF;
    uint32_t ui = u >> 16, vi = v >> 16;

    if (p->reg[PIX_SRCMODE] & (1u << 10)) {     /* SwapUV */
        uint32_t t = ui; ui = vi; vi = t;
        t = umask; umask = vmask; vmask = t;
    }
    /*
     * SrcMode b15/b16 are UClamp and VClamp - "clamp the texture U value
     * such that 0 <= U <= UMask" (spec 4.1) - and when they are set the
     * mask is a bound rather than an AND mask.  DDScale's SrcMode b7
     * path ORs both of them in and computes UMask/VMask as the source
     * bounding box, which is not a power of two minus one, so reading
     * SrcMask as an AND mask there tears the image apart.
     */
    if (p->reg[PIX_SRCMODE] & (1u << 15)) {
        ui = (int32_t)ui < 0 ? 0 : (ui > umask ? umask : ui);
    } else if (umask) {
        ui &= umask;
    }
    if (p->reg[PIX_SRCMODE] & (1u << 16)) {
        vi = (int32_t)vi < 0 ? 0 : (vi > vmask ? vmask : vi);
    } else if (vmask) {
        vi &= vmask;
    }
    {
        unsigned sfmt = p->reg[PIX_SRCMODE] & 0xF;
        unsigned sbpp = sfmt ? fmt_bpp(sfmt) : bpp;

        if (sfmt == 0xD) {
            /* 4:2:2 - the word holds Y0, Cr, Y1, Cb for two pixels. */
            uint32_t w = rd(p, src_addr(p, ui & ~1u, vi), 4);
            unsigned y;

            if ((p->reg[PIX_SRCMODE] & SRCMODE_CHROMAKEY) &&
                chroma_hit(p, w)) {
                return chroma_black(p);
            }
            y = (ui & 1) ? ((w >> 8) & 0xFF) : ((w >> 24) & 0xFF);
            unsigned c1 = (w >> 16) & 0xFF, c0 = w & 0xFF;
            unsigned cr, cb;

            if (p->reg[PIX_SRCMODE] & (1u << 13)) {     /* SrcBGR: Y0CbY1Cr */
                cb = c1;
                cr = c0;
            } else {                                     /* Y0CrY1Cb       */
                cr = c1;
                cb = c0;
            }
            if (p->reg[PIX_DSTMODE] & DSTMODE_YUV2RGB) {
                return yuv_to_rgb(p, y, cb, cr);
            }
            return 0xFF000000u | (y << 16) | (y << 8) | y;
        }
        {
            uint32_t w = rd(p, src_addr(p, ui, vi), sbpp);

            if ((p->reg[PIX_SRCMODE] & SRCMODE_CHROMAKEY) &&
                chroma_hit(p, raw_left(sbpp, w))) {
                return chroma_black(p);
            }
            return unpack(sfmt ? sfmt : (p->reg[PIX_DSTFMT] & 0xF), w);
        }
    }
}

/*
 * Whether a draw takes its colour from a source surface is SrcFunc, bits
 * 6:4 of SrcMode (spr 49) - b7 is SrcFilter, not part of the field - 1 is Replace, the BitBlt case - and not
 * SrcFmt in bits 3:0.  Setup leaves SrcMode at 0x0010, so testing the low
 * nibble makes every blit draw FGColor instead of copying, which looks
 * exactly like a correct blit of the wrong data.
 */
/*
 * SrcMode b7 is SrcFilter: "=0: BitBlt and point sample; =1: bilinear
 * filtering".  The four taps are point samples so they pick up the
 * clamp, wrap and chroma-key handling for free.  A 4:2:2 source is
 * filtered after conversion rather than in Y, Cb and Cr, which is an
 * approximation - the part almost certainly filters chroma separately.
 */
static uint32_t texel(V2200Pix *p, uint32_t u, uint32_t v, unsigned bpp)
{
    uint32_t c00, c10, c01, c11, fu, fv, out = 0;
    unsigned k;

    if (!(p->reg[PIX_SRCMODE] & SRCMODE_FILTER)) {
        return texel_point(p, u, v, bpp);
    }
    fu = (u >> 8) & 0xFF;
    fv = (v >> 8) & 0xFF;
    c00 = texel_point(p, u, v, bpp);
    c10 = texel_point(p, u + 0x10000u, v, bpp);
    c01 = texel_point(p, u, v + 0x10000u, bpp);
    c11 = texel_point(p, u + 0x10000u, v + 0x10000u, bpp);
    for (k = 0; k < 4; k++) {
        unsigned sh = k * 8;
        uint32_t a = (c00 >> sh) & 0xFF, b = (c10 >> sh) & 0xFF;
        uint32_t c = (c01 >> sh) & 0xFF, d = (c11 >> sh) & 0xFF;
        uint32_t top = a * (256 - fu) + b * fu;
        uint32_t bot = c * (256 - fu) + d * fu;

        out |= (((top * (256 - fv) + bot * fv) >> 16) & 0xFF) << sh;
    }
    return out;
}

static bool src_in_use(const V2200Pix *p)
{
    return ((p->reg[PIX_SRCMODE] & SRCMODE_FUNC) >> 4) != 0;
}

/* A run of Cnt pixels along a scanline, source either solid or a blit. */
/*
 * Section 192: the span the Tulsa's overlay handlers spend their time in -
 * a point-sampled 32-bit 8888 texture onto a 32-bit 8888 destination with
 * no pattern, Z, fog, chroma key or SwapUV, through the direct memory
 * view - with every per-span invariant hoisted out of the pixel loop.  It
 * computes exactly what texel()/pattern_pixel()/put_pixel() compute for
 * that state (vrun A/B: identical memory images); anything else takes
 * the general path.  Section 193 widened it to 565 onto 565 and added
 * the untextured fill_fast() beside it.
 */
static inline uint32_t mem_rd32(const V2200Pix *p, uint32_t a)
{
    const uint8_t *m = p->mem;

    if (p->mem_lanes == 3) {
        return (uint32_t)m[a] | (uint32_t)m[a + 1] << 8 |
               (uint32_t)m[a + 2] << 16 | (uint32_t)m[a + 3] << 24;
    }
    return (uint32_t)m[a] << 24 | (uint32_t)m[a + 1] << 16 |
           (uint32_t)m[a + 2] << 8 | (uint32_t)m[a + 3];
}

static inline void mem_wr32(V2200Pix *p, uint32_t a, uint32_t v)
{
    uint8_t *m = p->mem;

    if (p->mem_lanes == 3) {
        m[a] = v; m[a + 1] = v >> 8; m[a + 2] = v >> 16; m[a + 3] = v >> 24;
    } else {
        m[a] = v >> 24; m[a + 1] = v >> 16; m[a + 2] = v >> 8; m[a + 3] = v;
    }
}

static inline uint32_t mem_rd16(const V2200Pix *p, uint32_t a)
{
    const uint8_t *m = p->mem;

    return (uint32_t)m[a ^ p->mem_lanes] << 8 | m[(a + 1) ^ p->mem_lanes];
}

static inline void mem_wr16(V2200Pix *p, uint32_t a, uint32_t v)
{
    uint8_t *m = p->mem;

    m[a ^ p->mem_lanes] = v >> 8;
    m[(a + 1) ^ p->mem_lanes] = v;
}

/*
 * Section 193: the per-span invariants of put_pixel() for the states the
 * fast spans take - a 32-bit 8888 or 16-bit 565 destination through the
 * direct memory view, no pattern, Z, fog or DstRdDis.  Blend, dither,
 * TranspRej, scissor, the ALU and PMask are all still honoured.
 */
typedef struct FastPx {
    unsigned bpp, fmt, alu, thres;
    bool transp, blending, dither, need_d, scx, scy;
    uint32_t pm, sl, sr, st, sb, drow;
} FastPx;

static bool fast_setup(V2200Pix *p, FastPx *f, uint32_t y)
{
    uint32_t dm = p->reg[PIX_DSTMODE], s = p->reg[PIX_STRIDE];
    uint32_t sx = p->reg[PIX_SCISSORX], sy = p->reg[PIX_SCISSORY];
    uint32_t full;

    f->fmt = p->reg[PIX_DSTFMT] & 0xF;
    if (!p->mem || (p->mem_lanes != 0 && p->mem_lanes != 3) ||
        (f->fmt != 0xC && f->fmt != 4) ||
        (p->reg[PIX_PATMODE] & PATMODE_ENABLE) ||
        (dm & (DSTMODE_ZBUFMODE | DSTMODE_DSTRDDIS)) ||
        ((dm & DSTMODE_FOG) && !(dm & DSTMODE_YUV2RGB)) ||
        p->mem_size < 4) {
        return false;
    }
    f->bpp = f->fmt == 0xC ? 4 : 2;
    f->alu = dm & 0xF;
    f->thres = p->reg[PIX_ALPHATHRES] & 0xFF;
    f->transp = dm & DSTMODE_TRANSPREJ;
    f->blending = (dm & DSTMODE_BLEND) && !(dm & DSTMODE_YUV2RGB);
    f->dither = f->fmt == 4 && (dm & DSTMODE_DITHER);
    full = f->bpp == 4 ? 0xFFFFFFFFu : 0xFFFFu;
    f->pm = p->reg[PIX_PMASK] & full;
    f->need_d = f->blending || f->alu != 0xC || (f->pm && f->pm != full);
    f->scx = sx && (sx & 0xFFF);
    f->sl = (sx >> 16) & 0xFFF;
    f->sr = sx & 0xFFF;
    f->scy = sy && (sy & 0xFFF);
    f->st = (sy >> 16) & 0xFFF;
    f->sb = sy & 0xFFF;
    f->drow = p->reg[PIX_DSTBASE] +
              stride_term(y, (s >> 8) & 7, (s >> 12) & 7);
    return true;
}

/*
 * put_pixel() for that state.  argb is the colour put_pixel() would be
 * handed and raw the same colour in the destination format (what pack()
 * gives without dither).  Returns false, having changed nothing, when the
 * pixel is outside the direct view; the caller leaves it to the general
 * path.
 */
static inline bool fast_put(V2200Pix *p, const FastPx *f, uint32_t x,
                            uint32_t y, uint32_t argb, uint32_t raw)
{
    uint32_t da = f->drow + x * f->bpp, d = 0, src, r;

    if (da > p->mem_size - f->bpp || (f->bpp == 4 && (da & 3))) {
        return false;
    }
    if (f->transp && ((argb >> 24) & 0xFF) <= f->thres) {
        return true;
    }
    if (f->scx && (x < f->sl || x >= f->sr)) {
        return true;
    }
    if (f->scy && (y < f->st || y >= f->sb)) {
        return true;
    }
    src = f->bpp == 4 ? argb : f->dither ? pack(p, f->fmt, argb, x, y) : raw;
    if (f->need_d) {
        d = f->bpp == 4 ? mem_rd32(p, da) : mem_rd16(p, da);
    }
    if (f->blending) {
        src = f->bpp == 4 ? blend(p, argb, d)
                          : pack(p, f->fmt, blend(p, argb, unpack(f->fmt, d)),
                                 x, y);
    }
    r = alu_mode(f->alu, src, d);
    if (f->pm) {
        r = (r & f->pm) | (d & ~f->pm);
    }
    if (f->bpp == 4) {
        mem_wr32(p, da, r);
    } else {
        mem_wr16(p, da, r & 0xFFFF);
    }
    p->pixels++;
    return true;
}

/*
 * x16/u16 are the 16.16 X and U the parameterised draw iterates, dx/du
 * their per-pixel deltas; V is constant.  The texture is point-sampled
 * in the destination's own format (8888 or 565) with no filter, SwapUV
 * or chroma key.  Returns the number of pixels it did NOT handle (0
 * normally); the caller finishes those itself, from the X and U left in
 * *x16 and *u16.  Does nothing and returns n when the state is outside
 * the fast path.
 */
static uint32_t span_fast(V2200Pix *p, uint32_t *x16, uint32_t dx,
                          uint32_t *u16, uint32_t du, uint32_t v,
                          uint32_t y, uint32_t n)
{
    uint32_t sm = p->reg[PIX_SRCMODE];
    unsigned sfmt = sm & 0xF;
    uint32_t mask = p->reg[PIX_SRCMASK];
    uint32_t umask = mask & 0x7FF, vmask = (mask >> 16) & 0x7FF;
    uint32_t s = p->reg[PIX_STRIDE];
    uint32_t vi = v >> 16, srow;
    bool uclamp = sm & SRCMODE_UCLAMP;
    uint32_t xv = *x16, uv = *u16, i;
    FastPx f;

    if (!fast_setup(p, &f, y) || !(sfmt == f.fmt || sfmt == 0) ||
        (sm & (SRCMODE_FILTER | SRCMODE_SWAPUV | SRCMODE_CHROMAKEY))) {
        return n;
    }
    if (sm & SRCMODE_VCLAMP) {
        vi = (int32_t)vi < 0 ? 0 : (vi > vmask ? vmask : vi);
    } else if (vmask) {
        vi &= vmask;
    }
    srow = p->reg[PIX_SRCBASE] + stride_term(vi, s & 7, (s >> 4) & 7);
    for (i = 0; i < n; i++) {
        uint32_t ui = uv >> 16, sa, w;

        if (uclamp) {
            ui = (int32_t)ui < 0 ? 0 : (ui > umask ? umask : ui);
        } else if (umask) {
            ui &= umask;
        }
        sa = srow + ui * f.bpp;
        if (sa > p->mem_size - f.bpp || (f.bpp == 4 && (sa & 3))) {
            break;                      /* the general path takes over */
        }
        w = f.bpp == 4 ? mem_rd32(p, sa) : mem_rd16(p, sa);
        if (!fast_put(p, &f, xv >> 16, y,
                      f.bpp == 4 ? w : unpack(f.fmt, w), w)) {
            break;
        }
        p->u = uv;                      /* what the general loop leaves */
        xv += dx;
        uv += du;
    }
    *x16 = xv;
    *u16 = uv;
    return n - i;
}

static inline uint32_t fg_set(uint32_t fg, unsigned shift, uint32_t v)
{
    int32_t t = (int32_t)v >> 16;               /* as fgchan()          */

    t = t < 0 ? 0 : t > 255 ? 255 : t;
    return (fg & ~(0xFFu << shift)) | ((uint32_t)t << shift);
}

static void span(V2200Pix *p, bool textured, bool keep_x)
{
    uint32_t x = p->xshadow >> 16;
    uint32_t y = p->y >> 16;
    uint32_t u = p->u, v = p->v;
    unsigned bpp = v2200_pix_bpp(p);
    uint32_t n = p->cnt;
    uint32_t i;

    p->spans++;
    for (i = 0; i < n && i < 8192; i++) {
        uint32_t s = textured ? texel(p, u, v, bpp) : p->reg[PIX_FGCOLOR];

        if (pattern_pixel(p, &s)) {
            put_pixel(p, x, y, s);
        }
        x += (uint32_t)p->xdir;
        u += (uint32_t)(p->udir << 16);
    }
    /*
     * drawp and rdrawp advance XShadow and U; the resetting drawpxy and
     * rdrawpxy restart from the shadow every time, which is what makes a
     * rectangle out of one instruction in a delay slot.
     */
    if (keep_x) {
        p->xshadow = (p->xshadow & 0xFFFF) | (x << 16);
        p->u = u;
    }
    (void)v;
}

void v2200_pix_reset(V2200Pix *p)
{
    uint32_t **keep = NULL;

    (void)keep;
    memset(p->reg, 0, sizeof(p->reg));
    p->xshadow = p->y = p->u = p->v = 0;
    p->cnt = 0;
    p->xdir = 1;
    p->udir = p->vdir = 1;
    p->pixels = p->spans = p->fills = p->tris = p->zrejects = 0;
    p->fog = 255;
    p->reg[PIX_YUVCONTRAST] = 41;       /* MPEG range, spec 4.15 */
}

void v2200_pix_spr(V2200Pix *p, unsigned index, uint32_t value)
{
    p->reg[index & 0xFF] = value;
    /*
     * Bit-field spr's fold into their parent register (spec table 4).  The
     * value arrives already at the field's position, not right-aligned:
     * the microcode's one DstStride write (FlickerFilter, 0x2344) shifts
     * the stride left by 8 first.  Reading it right-aligned gave DstStride
     * 0, so the in-place filter wrote every row of the listings surface
     * onto its first line - the stray grey line in the grid (section 203).
     */
    switch (index) {
    case 58: p->reg[PIX_STRIDE] = (p->reg[PIX_STRIDE] & ~0xFFu) |
                                  (value & 0xFF); break;
    case 59: p->reg[PIX_STRIDE] = (p->reg[PIX_STRIDE] & ~0xFF00u) |
                                  (value & 0xFF00); break;
    case 64: p->reg[PIX_DSTMODE] = (p->reg[PIX_DSTMODE] & ~0xFu) |
                                   (value & 0xF); break;
    default: break;
    }
}

/*
 * The twelve things a parameterized draw can carry.  P_STAR is the
 * spec's asterisk - "the register file entry is modified, but the field
 * is not used by the Pixel Engine" - and P_I is V1000 monochrome
 * shading, which sets R, G and B together.
 */
enum { P_NONE = 0, P_STAR, P_X, P_Y, P_Z, P_U, P_V, P_Q,
       P_R, P_G, P_B, P_A, P_I, P_F };

static void fgchan(V2200Pix *p, unsigned shift, uint32_t v)
{
    int32_t t = (int32_t)v >> 16;               /* 16I.16F, saturated   */

    if (t < 0) {
        t = 0;
    } else if (t > 255) {
        t = 255;
    }
    p->reg[PIX_FGCOLOR] = (p->reg[PIX_FGCOLOR] & ~(0xFFu << shift)) |
                          ((uint32_t)t << shift);
}

/*
 * Section 193: an untextured parameterised draw - the flat and shaded
 * fills (X with R, G, B and A iterating) that are half of what the YUV
 * chip draws.  The same per-pixel order as the general loop in
 * v2200_pix_engine(), with put_pixel() done by fast_put().  Returns how
 * many of the n pixels it drew; the general loop carries on from val[]
 * for the rest.
 */
static uint32_t fill_fast(V2200Pix *p, uint32_t *val, const uint32_t *del,
                          const bool *use, uint32_t y, uint32_t n)
{
    uint8_t adv[14];
    unsigned na = 0, k;
    uint32_t i, fg = p->reg[PIX_FGCOLOR];
    FastPx f;

    if (!fast_setup(p, &f, y)) {
        return 0;
    }
    for (k = 0; k < 14; k++) {
        if (use[k] || k == P_X || k == P_U || k == P_V || k == P_Z) {
            adv[na++] = k;
        }
    }
    for (i = 0; i < n; i++) {
        uint32_t x = val[P_X] >> 16;

        p->u = val[P_U];
        p->v = val[P_V];
        p->z = val[P_Z];
        if (use[P_F]) {
            p->fog = (val[P_F] >> 16) & 0xFF;
        }
        if (use[P_R]) { fg = fg_set(fg, 16, val[P_R]); }
        if (use[P_G]) { fg = fg_set(fg, 8, val[P_G]); }
        if (use[P_B]) { fg = fg_set(fg, 0, val[P_B]); }
        if (use[P_A]) { fg = fg_set(fg, 24, val[P_A]); }
        if (use[P_I]) {
            fg = fg_set(fg, 16, val[P_I]);
            fg = fg_set(fg, 8, val[P_I]);
            fg = fg_set(fg, 0, val[P_I]);
        }
        p->reg[PIX_FGCOLOR] = fg;
        if (!fast_put(p, &f, x, y, fg,
                      f.bpp == 4 || f.dither ? fg
                                             : pack(p, f.fmt, fg, x, y))) {
            break;
        }
        for (k = 0; k < na; k++) {
            val[adv[k]] += del[adv[k]];
        }
    }
    return i;
}


void v2200_pix_engine(V2200Pix *p, V2200Core *c, unsigned op, unsigned d,
                      unsigned s2, unsigned s1)
{
    uint32_t s2a = v2200_src(c, s2 & ~1u), s2b = v2200_src(c, s2 | 1);
    uint32_t s1a = v2200_src(c, s1 & ~1u);

    switch (op) {
    /* ---- step: load one Pixel Engine interpolator (spec 2.6) ---- */
    case 0xD0:                                  /* step x / step y     */
        if (s2 & 1) {
            p->y = s2b;
        } else {
            p->xshadow = s2a;
            p->xdir = ((int32_t)s1a < 0) ? -1 : 1;
        }
        return;
    case 0xD2:                                  /* step r / step v     */
        if (s2 & 1) {
            p->v = s2b;
            p->vdir = ((int32_t)s1a < 0) ? -1 : 1;
        }
        return;
    case 0xD3:                                  /* step i / step u     */
        if (s2 & 1) {
            p->u = s2b;
            p->udir = ((int32_t)s1a < 0) ? -1 : 1;
        }
        return;
    case 0xD6:                                  /* step z / step a     */
        if (s2 & 1) {
            p->reg[PIX_FGCOLOR] = (p->reg[PIX_FGCOLOR] & 0x00FFFFFFu) |
                                  ((s2b >> 16) << 24);
        } else {
            p->z = s2a;
        }
        return;
    case 0xD4:                                  /* step f              */
        p->fog = (s2b >> 16) & 0xFF;
        return;
    case 0xD7:                                  /* step cnt            */
        p->cnt = s2a >> 16;
        return;
    case 0xD8:                                  /* stepv xy            */
        p->xshadow = s2a;
        p->y = s2b;
        p->xdir = ((int32_t)s1a < 0) ? -1 : 1;
        return;
    case 0xDF:                                  /* stepv cnt           */
        p->cnt = s2a >> 16;
        return;

    /* ---- parallel draws (spec 2.8) ------------------------------- */
    case 0xE0:                                  /* drawp               */
    case 0xE1:                                  /* rdrawp              */
        /*
         * "Explicit drawing parameters are written to the Pixel Engine as
         * they are read into S2" - so a parallel draw carries U in the odd
         * half of its S2 pair rather than needing a step u before it,
         * which is why the microcode's blit loop issues step v and step x
         * but never a step u.
         */
        p->u = s2b;
        span(p, src_in_use(p), true);
        return;
    case 0xE4:                                  /* drawpxy             */
    case 0xE5: {                                /* rdrawpxy            */
        /*
         * The resetting forms take their Y from the odd half of the S2
         * pair and restart the span at XShadow.  FillRectSolid's whole
         * body is one of these in a branch delay slot, with S1 = %allfs
         * so that the pair delta is (-1, +1.0) - the row counter and the
         * next scanline, straight out of the constant register file.
         */
        p->y = s2b;
        span(p, src_in_use(p), false);
        return;
    }

    /* ---- parameterized draws (spec 2.9) -------------------------- */
    case 0xF0: case 0xF1:                       /* draw1  / rdraw1     */
    case 0xF2: case 0xF3:                       /* draw2  / rdraw2     */
    case 0xF8: case 0xF9:                       /* draw3  / rdraw3     */
    case 0xFA: case 0xFB:                       /* draw4  / rdraw4     */
    case 0xFC: case 0xFD: {                     /* draw5  / rdraw5     */
        /*
         * A parameterized draw names no parameters: DrawCtl's four
         * pair fields (spec table 2.9b) say which of X, Y, Z, U, V, Q,
         * R, G, B, A, I and F the register run at D carries, two per
         * pair, at "parameter offset from base" (table 2.9a).  The
         * caller is expected to have loaded everything else through the
         * step instructions, which is why DDScale's inner loop is a
         * step y, a step v and one rdraw1: X and U ride in the register
         * pair, Y and V come from the interpolators, and Cnt comes from
         * the stepv cnt that also counts the rows down.
         */
        static const uint8_t npairs[16] = {
            /* F0..FF */ 1, 1, 2, 2, 0, 0, 0, 0, 3, 3, 4, 4, 5, 5, 0, 0
        };
        /* table 2.9c, pair1: XShadow source, E1, O1 */
        static const uint8_t pair1[16][3] = {
            { P_NONE, P_X,    P_STAR }, { P_X,    P_Q,    P_STAR },
            { P_NONE, P_X,    P_Y    }, { P_X,    P_Q,    P_Y    },
            { P_NONE, P_X,    P_U    }, { P_X,    P_Q,    P_U    },
            { P_NONE, P_X,    P_R    }, { P_X,    P_Q,    P_R    },
            { P_NONE, P_X,    P_A    }, { P_X,    P_Q,    P_A    },
            { P_NONE, P_Z,    P_X    }, { P_NONE, P_NONE, P_NONE },
            { P_NONE, P_X,    P_F    }, { P_X,    P_Q,    P_F    },
            { P_NONE, P_Y,    P_U    }, { P_Y,    P_Q,    P_U    },
        };
        /* table 2.9c, pair2: E2, O2 - only 8..31 are defined */
        static const uint8_t pair2[32][2] = {
            { P_NONE, P_NONE }, { P_NONE, P_NONE }, { P_NONE, P_NONE },
            { P_NONE, P_NONE }, { P_NONE, P_NONE }, { P_NONE, P_NONE },
            { P_NONE, P_NONE }, { P_NONE, P_NONE },
            { P_X, P_V }, { P_Y, P_V }, { P_R, P_V }, { P_STAR, P_V },
            { P_I, P_V }, { P_Z, P_V }, { P_A, P_V }, { P_Z, P_U },
            { P_G, P_B }, { P_Z, P_A }, { P_Z, P_STAR }, { P_STAR, P_F },
            { P_Z, P_F }, { P_F, P_V }, { P_R, P_F }, { P_R, P_A },
            { P_R, P_STAR }, { P_Z, P_R }, { P_STAR, P_A }, { P_F, P_A },
            { P_I, P_STAR }, { P_Z, P_I }, { P_I, P_A }, { P_I, P_F },
        };
        /* table 2.9c, pair3 and pair4 share one column pair */
        static const uint8_t pair34[16][2] = {
            { P_G, P_B }, { P_Z, P_A }, { P_Z, P_STAR }, { P_STAR, P_F },
            { P_Z, P_F }, { P_NONE, P_NONE }, { P_R, P_F }, { P_R, P_A },
            { P_R, P_STAR }, { P_Z, P_R }, { P_STAR, P_A }, { P_F, P_A },
            { P_I, P_STAR }, { P_Z, P_I }, { P_I, P_A }, { P_I, P_F },
        };
        uint32_t ctl = c->reg[V2200_R_DRAWCTL];
        unsigned np = npairs[op & 0xF];
        unsigned f1 = ctl & 0xF, f2 = (ctl >> 4) & 0x1F;
        unsigned f3 = (ctl >> 9) & 0xF, f4 = (ctl >> 13) & 7;
        unsigned base = d & ~1u, dbase = s1 & ~1u;
        uint8_t slot[10];
        uint32_t val[14], del[14];
        bool use[14];
        unsigned k, i, n;
        unsigned bpp = v2200_pix_bpp(p);
        bool textured = src_in_use(p);
        uint32_t y;

        /* "Cnt is treated as a signed 16-bit number.  If Cnt <= 0, no
         * draw occurs and Cnt is unchanged." */
        if ((int16_t)(uint16_t)p->cnt <= 0) {
            return;
        }
        memset(use, 0, sizeof(use));
        memset(slot, P_NONE, sizeof(slot));
        slot[0] = pair1[f1][1];
        slot[1] = pair1[f1][2];
        if (np >= 2) {
            slot[2] = pair2[f2][0];
            slot[3] = pair2[f2][1];
        }
        if (np >= 3) {
            slot[4] = pair34[f3][0];
            slot[5] = pair34[f3][1];
        }
        if (np >= 4) {
            slot[6] = pair34[f4][0];
            slot[7] = pair34[f4][1];
        }
        if (np >= 5) {                          /* table 2.9a: G then B */
            slot[8] = P_G;
            slot[9] = P_B;
        }
        /*
         * S2 is the run of starting values and S1 the run of per-pixel
         * deltas at the same offsets (spec 2.7), so a parameterized draw
         * iterates its own parameters along the span.  That is where a
         * scaling blit's dU/dx lives: DDScale's `rdraw1 r64,r64,r74`
         * pairs 1.0 with word 5, and OverlayScaleHandler's
         * `rdraw1 r80,r80,r72` pairs it with the dU/dx that
         * ScaleVideoPRead computed from the source and destination
         * widths.
         */
        for (k = 0; k < 2 * np && k < 10; k++) {
            unsigned which = slot[k];

            if (which == P_NONE || which == P_STAR || which == P_Q) {
                continue;
            }
            val[which] = v2200_src(c, base + k);
            del[which] = v2200_src(c, dbase + k);
            use[which] = true;
        }
        /* Anything not named by DrawCtl keeps the interpolator's value. */
        if (!use[P_X]) {
            val[P_X] = p->xshadow;
            del[P_X] = (uint32_t)(p->xdir << 16);
        }
        if (!use[P_U]) {
            val[P_U] = p->u;
            del[P_U] = (uint32_t)(p->udir << 16);
        }
        if (!use[P_V]) {
            val[P_V] = p->v;
            del[P_V] = 0;
        }
        if (!use[P_Z]) {
            val[P_Z] = p->z;
            del[P_Z] = 0;
        }
        if (use[P_Y]) {
            p->y = val[P_Y];
        }
        y = p->y >> 16;

        /*
         * "A draw instruction takes 3 cycles and an rdraw takes
         * (2 + 2 * ParamPairs + 1 * pixels) cycles" - the single forms
         * draw one pixel, the repeated forms draw Cnt of them.
         */
        n = (op & 1) ? p->cnt : 1;
        p->spans++;
        i = 0;
        if (textured && use[P_X] && use[P_U] && n) {
            bool only_xu = true;

            for (k = 0; k < 14; k++) {
                if (use[k] && k != P_X && k != P_U) {
                    only_xu = false;
                }
            }
            if (only_xu) {
                uint32_t todo = n < 8192 ? n : 8192;
                uint32_t left;

                p->v = val[P_V];
                p->z = val[P_Z];
                left = span_fast(p, &val[P_X], del[P_X], &val[P_U],
                                 del[P_U], val[P_V], y, todo);
                i = todo - left;
            }
        }
        if (!textured && n) {
            i = fill_fast(p, val, del, use, y, n < 8192 ? n : 8192);
        }
        for (; i < n && i < 8192; i++) {
            uint32_t col;

            p->u = val[P_U];
            p->v = val[P_V];
            p->z = val[P_Z];
            if (use[P_F]) {
                p->fog = (val[P_F] >> 16) & 0xFF;
            }
            if (use[P_R]) { fgchan(p, 16, val[P_R]); }
            if (use[P_G]) { fgchan(p, 8, val[P_G]); }
            if (use[P_B]) { fgchan(p, 0, val[P_B]); }
            if (use[P_A]) { fgchan(p, 24, val[P_A]); }
            if (use[P_I]) {
                fgchan(p, 16, val[P_I]);
                fgchan(p, 8, val[P_I]);
                fgchan(p, 0, val[P_I]);
            }
            col = textured ? texel(p, val[P_U], val[P_V], bpp)
                           : p->reg[PIX_FGCOLOR];
            if (pattern_pixel(p, &col)) {
                put_pixel(p, val[P_X] >> 16, y, col);
            }
            for (k = 0; k < 14; k++) {
                if (use[k]) {
                    val[k] += del[k];
                }
            }
            val[P_X] += use[P_X] ? 0 : del[P_X];
            val[P_U] += use[P_U] ? 0 : del[P_U];
            val[P_V] += use[P_V] ? 0 : del[P_V];
            val[P_Z] += use[P_Z] ? 0 : del[P_Z];
        }
        return;
    }

    /* ---- the Triangle Engine (spec 2.10) ------------------------- */
    case 0xFE: {
        /*
         * tri takes no operands worth the name: the Triangle Engine reads
         * a fixed block of the register file (spec table 2.10d), %128 for
         * the start values and %144/%160 for the two gradient banks, which
         * is why the microcode issues `tri a12, %zero, %zero`.  DrawCtl
         * b3:0 = 0xB enables the shadowing that keeps those registers and
         * the engine in step; b4 to b11 say which parameters iterate.
         */
        const uint32_t *r = c->reg;
        int32_t xtop = (int32_t)r[128], ytop = (int32_t)r[129];
        int32_t xmid = (int32_t)r[144], ymid = (int32_t)r[145];
        int32_t ybot = (int32_t)r[161];
        int32_t dxlong = (int32_t)r[142];       /* a14 dXLong/dy        */
        int32_t dxtop  = (int32_t)r[158];       /* a30 dXTop/dy         */
        int32_t dxbot  = (int32_t)r[174];       /* q14 dXBot/dy         */
        uint32_t dx    = r[160];                /* q0, b31 = direction  */
        bool long_right = (dx & 0x80000000u) != 0;
        uint32_t ctl = c->reg[V2200_R_DRAWCTL];
        bool do_uv = (ctl & ((1u << 6) | (1u << 7))) != 0;
        bool do_z = (ctl & (1u << 4)) != 0;
        int32_t z = (int32_t)r[130], dzdx = (int32_t)r[146];
        int32_t dzdy = (int32_t)r[162];
        int32_t u = (int32_t)r[140], v = (int32_t)r[141];
        int32_t dudx = (int32_t)r[156], dvdx = (int32_t)r[157];
        int32_t dudy = (int32_t)r[172], dvdy = (int32_t)r[173];
        int32_t xa = xtop, xb = xtop;
        int32_t y, ylast = ybot >> 16;
        unsigned bpp = v2200_pix_bpp(p);
        bool textured = src_in_use(p);

        p->tris++;
        for (y = ytop >> 16; y < ylast && y - (ytop >> 16) < 4096; y++) {
            int32_t left = long_right ? xb : xa;
            int32_t right = long_right ? xa : xb;
            int32_t xi, x0 = left >> 16, x1 = right >> 16;
            int32_t su = u, sv = v, sz = z;

            if (y == (ymid >> 16)) {
                xb = xmid;
                right = long_right ? xa : xb;
                left = long_right ? xb : xa;
                x0 = left >> 16;
                x1 = right >> 16;
            }
            for (xi = x0; xi < x1 && xi - x0 < 8192; xi++) {
                uint32_t col = textured
                             ? texel(p, (uint32_t)su, (uint32_t)sv, bpp)
                             : p->reg[PIX_FGCOLOR];

                if (do_z) {
                    p->z = (uint32_t)sz;
                }
                put_pixel(p, (uint32_t)xi, (uint32_t)y, col);
                if (do_uv) {
                    su += dudx;
                    sv += dvdx;
                }
                if (do_z) {
                    sz += dzdx;
                }
            }
            xa += dxlong;
            xb += (y < (ymid >> 16)) ? dxtop : dxbot;
            if (do_uv) {
                u += dudy;
                v += dvdy;
            }
            if (do_z) {
                z += dzdy;
            }
        }
        return;
    }

    /* ---- the Fill Engine (spec 2.11) ----------------------------- */
    case 0xE8: {                                /* fill                */
        uint32_t addr = s2a, len = s2b;
        unsigned bpp = (p->reg[PIX_DSTFMT] & 0xF) >= 0xC ? 4
                     : (p->reg[PIX_DSTFMT] & 0xF) >= 4 ? 2 : 1;
        uint32_t colour = c->reg[130];          /* a2 */
        uint32_t i;

        p->fills++;
        for (i = 0; i < len && i < 8192; i++) {
            wr(p, addr + i * bpp, bpp, colour);
            p->pixels++;
        }
        return;
    }
    default:
        break;
    }
    (void)d;
}
