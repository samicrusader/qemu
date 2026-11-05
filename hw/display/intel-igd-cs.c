/*
 * Intel GMA integrated graphics (Gen4 / i965 class): command streamer
 *
 * The render ring is executed when the driver moves its tail, in time
 * slices so that a long batch does not hold up the rest of the machine.  MI commands and the 2D blitter are emulated, and the 3D commands
 * that X's RENDER composites use (intel-igd-render.c).  Other 3D (and
 * media) commands are length-decoded and skipped, each opcode being
 * reported once under -d unimp and every one traced, so what a guest needs
 * from the 3D pipeline can be watched for.
 *
 * Copyright (c) 2026
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "intel-igd.h"
#include "intel-igd-regs.h"
#include "trace.h"

/* work (dwords parsed plus pixels/16 blitted) one batch may cause */
#define IGD_CS_BUDGET           (64u << 20)
/* how long the ring runs at a time, and the pause between two runs */
#define IGD_CS_SLICE_NS         (2 * SCALE_MS)
#define IGD_CS_GAP_NS           (250 * SCALE_US)
/* a single command taking this long is traced */
#define IGD_CS_SLOW_NS          (5 * SCALE_MS)
#define IGD_CMD_MAX             (0xff + 2)
#define IGD_BATCH_CHAIN_MAX     1024
#define IGD_BLT_MAX_DIM         8192

static uint32_t igd_cmd_len(uint32_t dw)
{
    switch (CMD_CLIENT(dw)) {
    case CLIENT_MI:
        return MI_OPCODE(dw) < 0x10 ? 1 : (dw & 0x3f) + 2;
    case CLIENT_2D:
        return (dw & 0xff) + 2;
    case CLIENT_3D:
        switch (dw >> 16) {
        case 0x6104:            /* PIPELINE_SELECT */
        case 0x6904:            /* PIPELINE_SELECT (G4x) */
        case 0x680b:            /* 3DSTATE_VF_STATISTICS (G4x) */
        case 0x780b:            /* 3DSTATE_VF_STATISTICS */
            return 1;
        }
        return (dw & 0xff) + 2;
    }
    return 0;                   /* not a command */
}

static uint32_t igd_cs_read32(IntelIGDState *s, uint32_t gaddr)
{
    uint32_t v = 0;

    igd_gtt_rw(s, gaddr, &v, 4, false);
    return le32_to_cpu(v);
}

/*
 * 3D: names of the commands the X driver's RENDER and Xv paths emit
 */

static const struct {
    uint16_t op;
    const char *name;
} igd_3d_names[] = {
    { 0x6000, "URB_FENCE" },
    { 0x6001, "CS_URB_STATE" },
    { 0x6002, "CONSTANT_BUFFER" },
    { 0x6101, "STATE_BASE_ADDRESS" },
    { 0x6102, "STATE_SIP" },
    { 0x6104, "PIPELINE_SELECT" },
    { 0x7800, "3DSTATE_PIPELINED_POINTERS" },
    { 0x7801, "3DSTATE_BINDING_TABLE_POINTERS" },
    { 0x7808, "3DSTATE_VERTEX_BUFFERS" },
    { 0x7809, "3DSTATE_VERTEX_ELEMENTS" },
    { 0x780a, "3DSTATE_INDEX_BUFFER" },
    { 0x780b, "3DSTATE_VF_STATISTICS" },
    { 0x7900, "3DSTATE_DRAWING_RECTANGLE" },
    { 0x7901, "3DSTATE_CONSTANT_COLOR" },
    { 0x7905, "3DSTATE_DEPTH_BUFFER" },
    { 0x7a00, "PIPE_CONTROL" },
    { 0x7b00, "3DPRIMITIVE" },
};

static const char *igd_3d_name(uint32_t op)
{
    int i;

    for (i = 0; i < ARRAY_SIZE(igd_3d_names); i++) {
        if (igd_3d_names[i].op == op) {
            return igd_3d_names[i].name;
        }
    }
    return "?";
}

/*
 * 2D blitter
 */

/* does the ROP read the source, destination? */
static bool rop_uses_src(uint8_t rop)
{
    return ((rop >> 2) ^ rop) & 0x33;
}

static bool rop_uses_dst(uint8_t rop)
{
    return ((rop >> 1) ^ rop) & 0x55;
}

static uint8_t rop3(uint8_t rop, uint8_t p, uint8_t s, uint8_t d)
{
    uint8_t r = 0;
    int i;

    for (i = 0; i < 8; i++) {
        if (rop & (1 << i)) {
            r |= ((i & 4) ? p : ~p) & ((i & 2) ? s : ~s) & ((i & 1) ? d : ~d);
        }
    }
    return r;
}

typedef struct IGDBlt {
    IntelIGDSurf dst, src;
    int dx, dy, sx, sy, w, h;   /* w in pixels */
    uint8_t rop;
    uint32_t color;
    bool has_src;
    uint8_t keep;               /* per-pixel byte mask of bytes to keep */
} IGDBlt;

static int igd_blt_cpp(uint32_t br13)
{
    static const int cpp[4] = { 1, 2, 2, 4 };

    return cpp[(br13 >> BR13_DEPTH_SHIFT) & 3];
}

static void igd_blt_run(IntelIGDState *s, IGDBlt *b)
{
    int cpp = b->dst.cpp;
    uint32_t bytes;
    g_autofree uint8_t *srow = NULL;
    g_autofree uint8_t *drow = NULL;
    g_autofree uint8_t *prow = NULL;
    bool need_dst = rop_uses_dst(b->rop) || b->keep;
    bool need_src = b->has_src && rop_uses_src(b->rop);
    bool bottom_up;
    int i, r;

    if (b->w <= 0 || b->h <= 0) {
        return;
    }
    if (b->w > IGD_BLT_MAX_DIM || b->h > IGD_BLT_MAX_DIM ||
        b->dx < 0 || b->dy < 0 || (b->has_src && (b->sx < 0 || b->sy < 0))) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "intel-igd: blit %dx%d at %d,%d out of range\n",
                      b->w, b->h, b->dx, b->dy);
        return;
    }
    bytes = b->w * cpp;
    s->cs_budget -= MIN(s->cs_budget, (uint64_t)bytes * b->h / 64);

    drow = g_malloc(bytes);
    if (need_src) {
        srow = g_malloc(bytes);
    }
    prow = g_malloc(bytes);
    for (i = 0; i < b->w; i++) {
        memcpy(prow + i * cpp, &b->color, cpp);     /* little endian */
    }

    /* an overlapping copy downwards has to start at the bottom */
    bottom_up = need_src && b->src.base == b->dst.base && b->dy > b->sy;

    for (r = 0; r < b->h; r++) {
        int y = bottom_up ? b->h - 1 - r : r;

        if (need_src) {
            igd_surf_rw_row(s, &b->src, b->sx * cpp, b->sy + y, srow, bytes,
                            false);
        }
        if (need_dst) {
            igd_surf_rw_row(s, &b->dst, b->dx * cpp, b->dy + y, drow, bytes,
                            false);
        }

        if (b->rop == 0xcc && need_src && !b->keep) {
            memcpy(drow, srow, bytes);
        } else if (b->rop == 0xf0 && !b->keep) {
            memcpy(drow, prow, bytes);
        } else {
            for (i = 0; i < bytes; i++) {
                uint8_t v = rop3(b->rop, prow[i], need_src ? srow[i] : 0,
                                 drow[i]);

                if (b->keep & (1 << (i % cpp))) {
                    v = drow[i];
                }
                drow[i] = v;
            }
        }
        igd_surf_rw_row(s, &b->dst, b->dx * cpp, b->dy + y, drow, bytes, true);
    }
}

static void igd_blt_surf(IntelIGDSurf *sf, uint32_t base, uint32_t pitch,
                         bool tiled, int cpp)
{
    sf->base = base;
    sf->tiled = tiled;
    sf->cpp = cpp;
    /* in dwords for tiled surfaces; signed (bottom-up) for linear ones */
    sf->pitch = tiled ? (pitch & 0xffff) * 4 : (uint32_t)(int16_t)pitch;
}

static void igd_cmd_2d(IntelIGDState *s, const uint32_t *cmd, uint32_t len)
{
    uint32_t op = BLT_OPCODE(cmd[0]);
    IGDBlt b = { 0 };
    int cpp;

    trace_intel_igd_blt(op, len);
    switch (op) {
    case XY_COLOR_BLT:
    case XY_SRC_COPY_BLT:
        if (len < (op == XY_COLOR_BLT ? 6 : 8)) {
            break;
        }
        cpp = igd_blt_cpp(cmd[1]);
        b.rop = cmd[1] >> BR13_ROP_SHIFT;
        igd_blt_surf(&b.dst, cmd[4], cmd[1], cmd[0] & XY_BLT_DST_TILED, cpp);
        b.dx = (int16_t)cmd[2];
        b.dy = (int16_t)(cmd[2] >> 16);
        b.w = (int16_t)cmd[3] - b.dx;
        b.h = (int16_t)(cmd[3] >> 16) - b.dy;
        if (cpp == 4) {
            b.keep = ((cmd[0] & XY_BLT_WRITE_ALPHA) ? 0 : 0x8) |
                     ((cmd[0] & XY_BLT_WRITE_RGB) ? 0 : 0x7);
        }
        if (op == XY_COLOR_BLT) {
            b.color = cmd[5];
        } else {
            b.has_src = true;
            b.sx = (int16_t)cmd[5];
            b.sy = (int16_t)(cmd[5] >> 16);
            igd_blt_surf(&b.src, cmd[7], cmd[6], cmd[0] & XY_BLT_SRC_TILED,
                         cpp);
        }
        trace_intel_igd_blt_rect(op, b.dst.base, b.dx, b.dy, b.w, b.h, b.rop);
        igd_blt_run(s, &b);
        return;
    case COLOR_BLT:
    case SRC_COPY_BLT:
        /* byte-addressed: the rectangle is given as width in bytes */
        if (len < (op == COLOR_BLT ? 5 : 6)) {
            break;
        }
        b.rop = cmd[1] >> BR13_ROP_SHIFT;
        igd_blt_surf(&b.dst, cmd[3], cmd[1], false, 1);
        b.w = cmd[2] & 0xffff;
        b.h = cmd[2] >> 16;
        if (op == COLOR_BLT) {
            cpp = igd_blt_cpp(cmd[1]);
            b.dst.cpp = cpp;
            b.w /= cpp;
            b.color = cmd[4];
        } else {
            b.has_src = true;
            igd_blt_surf(&b.src, cmd[5], cmd[4], false, 1);
        }
        igd_blt_run(s, &b);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "intel-igd: 2D command 0x%02x (len %u)\n",
                  op, len);
}

/*
 * MI commands
 */

static uint64_t igd_hws_addr(IntelIGDState *s)
{
    uint32_t v = igd_reg(s, HWS_PGA);

    return (v & 0xfffff000) | ((uint64_t)(v & 0xf0) << 28);
}

static void igd_store_dword(IntelIGDState *s, bool virt, uint32_t addr,
                            uint32_t val)
{
    val = cpu_to_le32(val);
    if (virt) {
        igd_gtt_rw(s, addr & ~3, &val, 4, true);
    } else {
        igd_phys_rw(s, addr & ~3, &val, 4, true);
    }
}

/* returns false to stop the current buffer */
static bool igd_cmd_mi(IntelIGDState *s, const uint32_t *cmd, uint32_t len)
{
    uint32_t op = MI_OPCODE(cmd[0]);
    uint32_t i, val;

    trace_intel_igd_mi(op, len);
    switch (op) {
    case MI_NOOP:
    case MI_FLUSH:
    case MI_WAIT_FOR_EVENT:
    case MI_REPORT_HEAD:
    case MI_LOAD_SCAN_LINES_INCL:
    case MI_LOAD_SCAN_LINES_EXCL:
    case MI_SET_CONTEXT:
    case 0x05:                  /* MI_ARB_CHECK */
    case 0x08:                  /* MI_ARB_ON_OFF */
        return true;
    case MI_USER_INTERRUPT:
        igd_raise_user_interrupt(s);
        return true;
    case MI_STORE_DWORD_IMM:
        if (len == 3) {
            igd_store_dword(s, cmd[0] & MI_MEM_VIRTUAL, cmd[1], cmd[2]);
        } else if (len >= 4) {
            igd_store_dword(s, cmd[0] & MI_MEM_VIRTUAL, cmd[2], cmd[3]);
            if (len >= 5) {
                igd_store_dword(s, cmd[0] & MI_MEM_VIRTUAL, cmd[2] + 4,
                                cmd[4]);
            }
        }
        return true;
    case MI_STORE_DWORD_INDEX:
        if (len >= 3) {
            val = cpu_to_le32(cmd[2]);
            igd_phys_rw(s, igd_hws_addr(s) + (cmd[1] & 0xffc), &val, 4, true);
        }
        return true;
    case MI_LOAD_REGISTER_IMM:
        for (i = 1; i + 1 < len; i += 2) {
            igd_mmio_reg_write(s, cmd[i], cmd[i + 1]);
        }
        return true;
    case MI_STORE_REGISTER_MEM:
        if (len >= 3) {
            igd_store_dword(s, cmd[0] & MI_MEM_VIRTUAL, cmd[2],
                            igd_mmio_reg_read(s, cmd[1]));
        }
        return true;
    case MI_DISPLAY_FLIP:
        if (len >= 3) {
            igd_queue_flip(s, (cmd[0] >> 20) & 3, cmd[1], cmd[2]);
        }
        return true;
    }
    qemu_log_mask(LOG_UNIMP, "intel-igd: MI command 0x%02x (len %u)\n",
                  op, len);
    return true;
}

static void igd_cmd_3d(IntelIGDState *s, const uint32_t *cmd, uint32_t len)
{
    uint32_t op = cmd[0] >> 16;

    trace_intel_igd_3d(op, igd_3d_name(op), len);
    if (igd_render_cmd(s, cmd, len)) {
        return;
    }
    if (!test_and_set_bit(op, s->warned_3d)) {
        qemu_log_mask(LOG_UNIMP,
                      "intel-igd: 3D command 0x%04x %s not emulated\n",
                      op, igd_3d_name(op));
    }
}

/*
 * Buffers
 */

/*
 * Run one command, traced when it alone takes long enough to be felt by
 * the guest: the command streamer works under the BQL, so everything else
 * waits for it.
 */
static void igd_cmd_run(IntelIGDState *s, const uint32_t *cmd, uint32_t len)
{
    int64_t t0 = get_clock();
    int64_t ns;

    switch (CMD_CLIENT(cmd[0])) {
    case CLIENT_MI:
        igd_cmd_mi(s, cmd, len);
        break;
    case CLIENT_2D:
        igd_cmd_2d(s, cmd, len);
        break;
    case CLIENT_3D:
        igd_cmd_3d(s, cmd, len);
        break;
    }
    ns = get_clock() - t0;
    if (ns >= IGD_CS_SLOW_NS) {
        trace_intel_igd_cmd_slow(cmd[0], ns / SCALE_US);
    }
}

/*
 * Run the current batch buffer until it ends or the time slice is used
 * up.  Returns false in the second case, the batch is then picked up where
 * it stopped.
 */
static bool igd_batch_step(IntelIGDState *s, int64_t deadline)
{
    uint32_t cmd[IGD_CMD_MAX];

    while (s->cs_budget) {
        uint32_t addr = s->batch_addr;
        uint32_t len, i;

        if (get_clock() >= deadline) {
            return false;
        }
        cmd[0] = igd_cs_read32(s, addr);
        len = igd_cmd_len(cmd[0]);
        if (!len) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "intel-igd: bad command 0x%08x in batch at 0x%x\n",
                          cmd[0], addr);
            return true;
        }
        for (i = 1; i < len; i++) {
            cmd[i] = igd_cs_read32(s, addr + i * 4);
        }
        igd_reg_set(s, ACTHD_I965, addr);
        s->cs_budget -= MIN(s->cs_budget, len);

        if (CMD_CLIENT(cmd[0]) == CLIENT_MI) {
            if (MI_OPCODE(cmd[0]) == MI_BATCH_BUFFER_END) {
                return true;
            }
            if (MI_OPCODE(cmd[0]) == MI_BATCH_BUFFER_START) {
                /* on this generation a batch can only chain to another */
                if (++s->batch_chain > IGD_BATCH_CHAIN_MAX) {
                    qemu_log_mask(LOG_GUEST_ERROR,
                                  "intel-igd: batch chain too long\n");
                    return true;
                }
                s->batch_addr = cmd[1] & ~3;
                continue;
            }
        }
        igd_cmd_run(s, cmd, len);
        s->batch_addr = addr + len * 4;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "intel-igd: batch at 0x%x runs away\n",
                  s->batch_addr);
    return true;
}

/*
 * Execute the ring from HEAD to TAIL, a time slice at a time.  The rest
 * is left to igd_ring_timer(), so that the vCPUs and the other devices
 * (above all the audio, which the EAS software watches closely) get the
 * BQL in between.  HEAD and ACTHD move as the work is done, as they do on
 * the hardware.
 */
void igd_ring_run(IntelIGDState *s)
{
    uint32_t ctl = igd_reg(s, PRB0_CTL);
    uint32_t start = igd_reg(s, PRB0_START);
    uint32_t size = (((ctl & RING_NR_PAGES) >> 12) + 1) * 4096;
    uint32_t cmd[IGD_CMD_MAX];
    int64_t t0 = get_clock();
    int64_t deadline = t0 + IGD_CS_SLICE_NS;
    bool more = false;

    if (s->ring_busy || !(ctl & RING_VALID)) {
        return;
    }
    s->ring_busy = true;

    for (;;) {
        uint32_t head = igd_reg(s, PRB0_HEAD);
        uint32_t tail = igd_reg(s, PRB0_TAIL) & TAIL_ADDR;
        uint32_t pos = (head & HEAD_ADDR) % size;
        uint32_t avail, len, i;

        if (s->batch_ring_len) {
            /* HEAD still points at the MI_BATCH_BUFFER_START */
            if (!igd_batch_step(s, deadline)) {
                more = true;
                break;
            }
            len = s->batch_ring_len;
            s->batch_ring_len = 0;
            goto advance;
        }
        if (pos == tail % size) {
            break;
        }
        if (get_clock() >= deadline) {
            more = true;
            break;
        }
        avail = ((tail % size) - pos + size) % size;
        cmd[0] = igd_cs_read32(s, start + pos);
        len = igd_cmd_len(cmd[0]);
        if (!len) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "intel-igd: bad command 0x%08x in ring at 0x%x\n",
                          cmd[0], pos);
            len = 1;
        } else if (len * 4 > avail) {
            break;              /* the rest has not been written yet */
        }
        for (i = 1; i < len; i++) {
            cmd[i] = igd_cs_read32(s, start + (pos + i * 4) % size);
        }
        igd_reg_set(s, ACTHD_I965, start + pos);

        if (CMD_CLIENT(cmd[0]) == CLIENT_MI &&
            MI_OPCODE(cmd[0]) == MI_BATCH_BUFFER_START && len >= 2) {
            trace_intel_igd_batch(cmd[1] & ~3);
            s->batch_addr = cmd[1] & ~3;
            s->batch_chain = 0;
            s->batch_ring_len = len;
            s->cs_budget = IGD_CS_BUDGET;
            continue;
        }
        if (CMD_CLIENT(cmd[0]) != CLIENT_MI ||
            MI_OPCODE(cmd[0]) != MI_BATCH_BUFFER_END) {
            s->cs_budget = IGD_CS_BUDGET;
            igd_cmd_run(s, cmd, len);
        }

advance:
        head = igd_reg(s, PRB0_HEAD);
        pos = (head & HEAD_ADDR) % size + len * 4;
        if (pos >= size) {
            pos -= size;
            head += HEAD_WRAP_ONE;
        }
        igd_reg_set(s, PRB0_HEAD, (head & HEAD_WRAP_COUNT) | pos);
    }
    igd_reg_set(s, ACTHD, igd_reg(s, ACTHD_I965));
    s->ring_busy = false;
    trace_intel_igd_ring_slice((get_clock() - t0) / SCALE_US, more);
    if (more) {
        timer_mod(s->ring_timer, qemu_clock_get_ns(QEMU_CLOCK_REALTIME) +
                  IGD_CS_GAP_NS);
    }
}

static void igd_ring_timer(void *opaque)
{
    igd_ring_run(opaque);
}

void igd_ring_init(IntelIGDState *s)
{
    s->ring_timer = timer_new_ns(QEMU_CLOCK_REALTIME, igd_ring_timer, s);
}

void igd_ring_fini(IntelIGDState *s)
{
    timer_free(s->ring_timer);
}

void igd_ring_reset(IntelIGDState *s)
{
    s->ring_busy = false;
    s->batch_ring_len = 0;
    if (s->ring_timer) {
        timer_del(s->ring_timer);
    }
    igd_reg_set(s, PRB0_HEAD, 0);
    igd_reg_set(s, PRB0_TAIL, 0);
    igd_reg_set(s, PRB0_CTL, 0);
}
