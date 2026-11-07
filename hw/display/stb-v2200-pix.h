/*
 * Rendition Verite V2200 Pixel and Fill Engines.
 *
 * Spec chapter 4 for the register set, 2.6 to 2.11 for the instructions.
 * The RISC core hands every spr write and every step/draw/fill instruction
 * here; this is where they turn into pixels.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef STB_V2200_PIX_H
#define STB_V2200_PIX_H

#include "stb-v2200.h"

/* Pixel Engine register indices that matter here (spec table 4). */
#define PIX_SRCBASE   0
#define PIX_SRCMODE   1
#define PIX_SRCMASK   2
#define PIX_STRIDE    3
#define PIX_DSTBASE   4
#define PIX_DSTMODE   5
#define PIX_DSTFMT    6
#define PIX_PMASK     7
#define PIX_PATTERN   8
#define PIX_IPAT     10
#define PIX_PATMODE  12
#define PIX_PATOFFSET 13
#define PIX_SCISSORX 14
#define PIX_SCISSORY 15
#define PIX_ZBASE    16
#define PIX_DITHEROFF 17
#define PIX_FGCOLOR  19
#define PIX_BGCOLOR  20
#define PIX_FOGCOLOR 21
#define PIX_DSTCOLOR 22
#define PIX_CHROMACOLOR 23
#define PIX_YUVCONTRAST 24
#define PIX_CHROMAMASK 26
#define PIX_ALPHATHRES 29
#define PIX_SYNC     31

/* DstMode bits (spec table 4.4). */
#define DSTMODE_ALU        0x0000000Fu
#define DSTMODE_ZBUFMODE   0x00007000u
#define DSTMODE_ZBUFWR     0x00010000u
#define DSTMODE_YUV2RGB    0x00040000u
#define DSTMODE_BLEND      0x00080000u
#define DSTMODE_DITHER     0x00100000u
#define DSTMODE_FOG        0x00200000u
#define DSTMODE_DSTRDDIS   0x00800000u
#define DSTMODE_DSTBGR     0x01000000u
#define DSTMODE_TRANSPREJ  0x02000000u

/* SrcMode bits (spec table 4.1). */
#define SRCMODE_FMT        0x0000000Fu
#define SRCMODE_FUNC       0x00000070u   /* b6:4, NOT b7:4 - b7 is filter */
#define SRCMODE_FILTER     0x00000080u
#define SRCMODE_SWAPUV     0x00000400u
#define SRCMODE_CHROMAKEY  0x00000800u
#define SRCMODE_BGR        0x00002000u
#define SRCMODE_CHROMABLKY 0x00004000u
#define SRCMODE_UCLAMP     0x00008000u
#define SRCMODE_VCLAMP     0x00010000u

typedef struct V2200Pix {
    uint32_t reg[256];          /* the raw spr values */

    /* Shadow state the step instructions maintain (spec 2.6). */
    uint32_t xshadow;           /* 16.16 */
    uint32_t y;                 /* 16.16 */
    uint32_t cnt;               /* pixels, from b31:b16 of step cnt */
    uint32_t u, v;              /* 16.16 texture coordinates */
    uint32_t z;                 /* 21.11 depth                */
    uint32_t fog;               /* 0..255, 255 = no fog       */
    int      xdir, udir, vdir;

    V2200ReadFn  read;
    V2200WriteFn write;
    void        *opaque;
    /*
     * Optional direct view of local memory (section 192), so a pixel is
     * not two indirect calls and a byte loop.  mem_lanes says how RISC
     * byte A is stored: 0 = at A (the harness), 3 = at A^3 (QEMU, whose
     * vram is the host's no-swap view).  Out-of-range addresses still go
     * through read/write.  Results are identical to the callbacks'.
     */
    uint8_t     *mem;
    uint32_t     mem_size;
    unsigned     mem_lanes;

    uint64_t pixels;            /* how many have been written */
    uint64_t spans;
    uint64_t fills;
    uint64_t tris;
    uint64_t zrejects;
} V2200Pix;

void v2200_pix_reset(V2200Pix *p);
void v2200_pix_spr(V2200Pix *p, unsigned index, uint32_t value);
void v2200_pix_engine(V2200Pix *p, V2200Core *c, unsigned op, unsigned d,
                      unsigned s2, unsigned s1);
unsigned v2200_pix_bpp(const V2200Pix *p);

#endif
