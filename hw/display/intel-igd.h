/*
 * Intel GMA integrated graphics (Gen4 / i965 class)
 *
 * Copyright (c) 2026
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_DISPLAY_INTEL_IGD_H
#define HW_DISPLAY_INTEL_IGD_H

#include "qemu/units.h"
#include "hw/pci/pci_device.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/display/i2c-ddc.h"
#include "qemu/timer.h"
#include "vga_int.h"
#include "qom/object.h"

#define TYPE_INTEL_IGD          "intel-igd"
#define TYPE_INTEL_GME965       "intel-gme965"
#define TYPE_INTEL_GMA3600      "intel-gma3600"
#define TYPE_INTEL_GME965_HB    "intel-gme965-hb"

OBJECT_DECLARE_TYPE(IntelIGDState, IntelIGDClass, INTEL_IGD)

#define IGD_MMIO_SIZE           (1 * MiB)       /* BAR0: registers + GTT */
#define IGD_REGS_SIZE           (512 * KiB)
#define IGD_GTT_SIZE            (512 * KiB)
#define IGD_NREGS               (IGD_REGS_SIZE / 4)
#define IGD_GTT_ENTRIES         (IGD_GTT_SIZE / 4)
#define IGD_PIO_SIZE            8               /* BAR4: MMIO index/data */
#define IGD_NUM_PIPES           2
#define IGD_NUM_FENCES          16
#define IGD_NUM_GPIO            8

/* outputs, one console each */
enum {
    IGD_HEAD_LVDS,
    IGD_HEAD_TV,
    IGD_NUM_HEADS,
};

/* what the TV DACs sense (the "tv" property) */
enum {
    IGD_TV_NONE,
    IGD_TV_COMPOSITE,
    IGD_TV_SVIDEO,
    IGD_TV_COMPONENT,
};

typedef struct IntelIGDHead {
    IntelIGDState *s;
    int index;
    QemuConsole *con;
    uint8_t *frame;             /* scratch, one frame in host format */
    size_t frame_size;
    bool blank;
    bool vga_shown;             /* the VGA core owns the surface */
} IntelIGDHead;

typedef struct IntelIGDGpio {
    bool clk_out, clk_val;      /* clock driven, and its driven level */
    bool data_out, data_val;
    bool data_in;               /* data line as last seen on the bus */
    uint32_t pullups;
    bitbang_i2c_interface *i2c; /* NULL: nothing on these pins */
} IntelIGDGpio;

/* one surface the blitter or the display reads/writes, in GTT space */
typedef struct IntelIGDSurf {
    uint32_t base;
    uint32_t pitch;             /* in bytes */
    bool tiled;                 /* X-major tiles */
    int cpp;
} IntelIGDSurf;

#define IGD_NUM_VB              17
#define IGD_NUM_VE              18

/* 3D state the RENDER composites read, see intel-igd-render.c */
typedef struct IntelIGD3D {
    uint32_t general_base, surface_base;
    uint32_t pp[6];             /* VS GS CLIP SF WM CC unit states */
    uint32_t bt_ps;
    uint32_t drect_min, drect_max, drect_origin;
    struct {
        uint32_t addr, pitch;
    } vb[IGD_NUM_VB];
    uint32_t ve[IGD_NUM_VE][2];
    int nve;
    uint32_t warned_kernel;
} IntelIGD3D;

struct IntelIGDClass {
    PCIDeviceClass parent_class;
    bool native;                /* has the i965 engine and display */
    uint16_t default_did;
};

struct IntelIGDState {
    PCIDevice parent_obj;

    VGACommonState vga;
    MemoryRegion mmio;          /* BAR0 */
    MemoryRegion regs_mr;
    MemoryRegion gtt_mr;
    MemoryRegion aperture;      /* BAR2 */
    MemoryRegion aperture_io;
    MemoryRegion stolen_alias;
    MemoryRegion pio;           /* BAR4 */
    MemoryRegion rom;

    /* properties */
    uint32_t stolen_mb;
    uint32_t aperture_mb;
    uint32_t tv;
    bool tiling;
    uint32_t map_pages;
    char *vbios;

    uint32_t regs[IGD_NREGS];
    uint32_t gtt[IGD_GTT_ENTRIES];
    uint32_t pio_index;

    /* direct mappings of aperture pages, see igd_map_page() */
    uint32_t aperture_pages;
    MemoryRegion **ap_map;      /* by aperture page, NULL: traps */
    MemoryRegion **ap_pool;     /* the regions behind ap_map, in use order */
    uint32_t *ap_pool_page;     /* the page each one maps */
    uint32_t ap_pool_next;      /* the one to take next */
    unsigned long *ap_unmap;
    bool ap_unmap_pending;
    QEMUBH *ap_flush_bh;

    uint64_t bsm;               /* "physical" base of stolen memory */
    uint32_t stolen_pages;      /* pages the BIOS maps in the GTT */
    bool stolen_alias_dirty;

    /* interrupts */
    uint32_t isr_level;
    bool irq_level;
    bool flip_pending[IGD_NUM_PIPES];
    uint32_t flip_base[IGD_NUM_PIPES];

    /* display timing */
    QEMUTimer *vblank_timer;
    int64_t pipe_epoch[IGD_NUM_PIPES];
    uint32_t pipe_frame[IGD_NUM_PIPES];

    IntelIGDHead heads[IGD_NUM_HEADS];

    IntelIGDGpio gpio[IGD_NUM_GPIO];
    bitbang_i2c_interface lvds_i2c;
    I2CDDCState lvds_ddc;
    bitbang_i2c_interface crt_i2c;

    /* command streamer */
    IntelIGD3D r3d;
    bool ring_busy;
    uint64_t cs_budget;
    QEMUTimer *ring_timer;      /* runs the next time slice */
    uint32_t batch_ring_len;    /* in a batch: length of its ring command */
    uint32_t batch_addr;        /* next command of the batch */
    int batch_chain;
    unsigned long *unknown_seen;            /* registers logged once */
    unsigned long warned_3d[BITS_TO_LONGS(0x10000)]; /* 3D opcodes logged */
};

/* register access */
static inline uint32_t igd_reg(IntelIGDState *s, uint32_t off)
{
    return s->regs[(off & (IGD_REGS_SIZE - 1)) >> 2];
}

static inline void igd_reg_set(IntelIGDState *s, uint32_t off, uint32_t v)
{
    s->regs[(off & (IGD_REGS_SIZE - 1)) >> 2] = v;
}

/* intel-igd.c */
bool igd_gtt_rw(IntelIGDState *s, uint32_t gaddr, void *buf, uint32_t len,
                bool is_write);
bool igd_phys_rw(IntelIGDState *s, uint64_t paddr, void *buf, uint32_t len,
                 bool is_write);
uint32_t igd_surf_offset(const IntelIGDSurf *sf, uint32_t x, uint32_t y);
void igd_surf_rw_row(IntelIGDState *s, const IntelIGDSurf *sf,
                     uint32_t x, uint32_t y, uint8_t *buf, uint32_t bytes,
                     bool is_write);
void igd_raise_user_interrupt(IntelIGDState *s);
void igd_queue_flip(IntelIGDState *s, int plane, uint32_t pitch,
                    uint32_t base);
void igd_mmio_reg_write(IntelIGDState *s, uint32_t off, uint32_t val);
uint32_t igd_mmio_reg_read(IntelIGDState *s, uint32_t off);

/* intel-igd-cs.c */
void igd_ring_run(IntelIGDState *s);
void igd_ring_reset(IntelIGDState *s);
void igd_ring_init(IntelIGDState *s);
void igd_ring_fini(IntelIGDState *s);

/* intel-igd-render.c */
bool igd_render_cmd(IntelIGDState *s, const uint32_t *cmd, uint32_t len);

#endif
