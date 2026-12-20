/*
 * NVIDIA RIVA TNT (NV4) model - shared state (nv4.c core, nv4-fifo.c PFIFO
 * pusher/puller + PGRAPH 2D, nv4-disp.c extended-mode scan-out).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_DISPLAY_NV4_H
#define HW_DISPLAY_NV4_H

#include "hw/pci/pci_device.h"
#include "hw/display/i2c-ddc.h"
#include "hw/i2c/bitbang_i2c.h"
#include "vga_int.h"
#include "qom/object.h"

#define TYPE_NV4_VGA "nv4-vga"
OBJECT_DECLARE_SIMPLE_TYPE(NV4State, NV4_VGA)

#define NV4_MMIO_SIZE   (16 * MiB)
#define NV4_VRAM_MB     16
#define NV4_REGFILE     0x700000        /* plain register file below PRAMIN */

/* PMC */
#define NV_PMC_BOOT_0       0x000000
#define NV_PMC_INTR_0       0x000100
#define NV_PMC_INTR_EN_0    0x000140
#define NV_PMC_ENABLE       0x000200
#define   NV_PMC_INTR_PMEDIA    0x00000001
#define   NV_PMC_INTR_PFIFO     0x00000100
#define   NV_PMC_INTR_PGRAPH    0x00001000
#define   NV_PMC_INTR_PVIDEO    0x00010000
#define   NV_PMC_INTR_PTIMER    0x00100000
#define   NV_PMC_INTR_PCRTC     0x01000000
#define   NV_PMC_INTR_PBUS      0x10000000
#define   NV_PMC_INTR_SOFTWARE  0x80000000
/* PBUS */
#define NV_PBUS_INTR_0      0x001100
#define NV_PBUS_INTR_EN_0   0x001140
#define NV_PBUS_PCI         0x001800        /* 0x1800-0x18ff: PCI config */
/* PFIFO */
#define NV_PFIFO_INTR_0     0x002100
#define NV_PFIFO_INTR_EN_0  0x002140
#define NV_PFIFO_RUNOUT_STATUS 0x002400
#define NV_PFIFO_CACHE0_STATUS 0x003014
#define NV_PFIFO_CACHE1_STATUS 0x003214
/* PMEDIA / PVIDEO */
#define NV_PMEDIA_INTR_0    0x004100
/* NV4's PVIDEO sits in the PRAMDAC block (NV10+ moved it to 0x8000) */
#define NV_PVIDEO_INTR      0x680100    /* bit 0 buffer done, W1C; +0x40 EN */
#define NV_PVIDEO_STEP      0x680200    /* dy << 16 | dx, 11 fraction bits */
#define NV_PVIDEO_BUF_START 0x68020c    /* +4 buffer 1; VRAM offset */
#define NV_PVIDEO_BUF_PITCH 0x680214    /* +4 buffer 1; bytes, & 0x7ff0 */
#define NV_PVIDEO_OE_STATE  0x680224    /* bits 0/4: buffer done toggles */
#define NV_PVIDEO_SU_STATE  0x680228    /* bits 16/20: buffer submit toggles */
#define NV_PVIDEO_RM_STATE  0x68022c    /* bits 0/4: the RM's acks */
#define NV_PVIDEO_WIN_START 0x680230    /* y << 16 | x */
#define NV_PVIDEO_WIN_SIZE  0x680234    /* h << 16 | w */
#define NV_PVIDEO_KEY       0x680240    /* colour key, framebuffer format */
#define NV_PVIDEO_OVERLAY   0x680244    /* 1 on, 0x10 colour key, 0x100 YUY2 */
/* PTIMER */
#define NV_PTIMER_INTR_0    0x009100
#define NV_PTIMER_INTR_EN_0 0x009140
#define NV_PTIMER_NUMERATOR 0x009200
#define NV_PTIMER_DENOMINATOR 0x009210
#define NV_PTIMER_TIME_0    0x009400
#define NV_PTIMER_TIME_1    0x009410
#define NV_PTIMER_ALARM_0   0x009420
/* PFB / PEXTDEV / PROM */
#define NV_PFB_BOOT_0       0x100000
#define NV_PEXTDEV_STRAPS   0x101000
#define NV_PROM_BASE        0x300000
/* PGRAPH */
#define NV_PGRAPH_INTR      0x400100
#define NV_PGRAPH_NSTATUS   0x400104
#define NV_PGRAPH_NSOURCE   0x400108
#define NV_PGRAPH_INTR_EN   0x400140
#define NV_PGRAPH_STATUS    0x400700
/* PCRTC */
#define NV_PCRTC_INTR_0     0x600100
#define NV_PCRTC_INTR_EN_0  0x600140
#define   NV_PCRTC_INTR_VBLANK  0x00000001
#define NV_PCRTC_RASTER     0x600808
/* windows onto the VGA core */
#define NV_PRMVIO_BASE      0x0c0000
#define NV_PRMCIO_BASE      0x601000
#define NV_PRMDIO_BASE      0x681000
/* PRAMIN / USER */
#define NV_PRAMIN_BASE      0x700000
#define NV_PRAMIN_SIZE      0x100000
#define NV_USER_BASE        0x800000

/* RMA (NV3:NV4 layout), selected through CR38 */
#define NV_RMA_SIG          0x2b16d065

/* CRTC extended registers the model decodes */
#define NV_CIO_CRE_DDC_STATUS   0x3e    /* read: bit 2 SCL in, bit 3 SDA in */
#define NV_CIO_CRE_DDC_WR       0x3f    /* write: bit 5 SCL, bit 4 SDA */

/* PFIFO registers the pusher/puller use */
#define NV_PFIFO_RAMHT          0x002210
#define NV_PFIFO_RAMFC          0x002214
#define NV_PFIFO_CACHES         0x002500
#define NV_PFIFO_CACHE1_PUSH0   0x003200
#define NV_PFIFO_CACHE1_PUSH1   0x003204
#define NV_PFIFO_CACHE1_PUT     0x003210
#define NV_PFIFO_CACHE1_DMA_PUSH 0x003220
#define NV_PFIFO_CACHE1_DMA_INSTANCE 0x00322c
#define NV_PFIFO_CACHE1_DMA_PUT 0x003240
#define NV_PFIFO_CACHE1_DMA_GET 0x003244
#define NV_PFIFO_CACHE1_PULL0   0x003250
#define NV_PFIFO_CACHE1_GET     0x003270
#define NV_PFIFO_CACHE1_ENGINE  0x003280
#define NV_PFIFO_CACHE1_METHOD  0x003800
#define NV_PFIFO_CACHE1_DATA    0x003804
#define   NV_PFIFO_INTR_CACHE_ERROR 0x00000001

/* PRAMDAC / PCRTC registers the scan-out uses */
#define NV_PCRTC_START          0x600800
#define NV_PRAMDAC_CU_START_POS 0x680300
#define NV_PRAMDAC_GENERAL_CONTROL 0x680600

#define NV4_CHANNELS 16

typedef struct NV4Chan {
    uint32_t subc_inst[8];      /* object instance (PRAMIN byte offset) */
    uint32_t subc_handle[8];
    uint8_t  subc_engine[8];    /* 0 software, 1 PGRAPH */
    /* pusher: the header being worked through */
    uint32_t mthd;
    uint32_t subc;
    uint32_t count;
} NV4Chan;

struct NV4State {
    PCIDevice parent_obj;

    char *card;             /* VBIOS nv4/<card>.rom in the firmware folders */

    VGACommonState vga;
    MemoryRegion mmio;
    MemoryRegion rma_io;
    PortioList vga_port_list;
    uint32_t *reg;              /* BAR0 0..NV4_REGFILE, by dword */

    uint32_t boot0;             /* properties */
    uint32_t straps;
    uint32_t straps_init;       /* power-up straps (property or auto) */
    uint32_t pfb_boot0;

    uint32_t rma_addr;
    uint32_t rma_partial;

    /* interrupt status, write-1-to-clear */
    uint32_t pbus_intr, pfifo_intr, pgraph_intr, ptimer_intr, pcrtc_intr;
    uint32_t pmedia_intr, pvideo_intr;
    uint32_t pmc_soft;          /* PMC_INTR_0 bit 31, software-set */

    QEMUTimer *alarm_timer;
    QEMUTimer *vblank_timer;

    /* DDC */
    I2CBus *ddc_bus;
    bitbang_i2c_interface ddc_bb;
    I2CDDCState ddc;
    uint8_t ddc_out;            /* last CR3F written */
    uint8_t ddc_sda_in;

    /* PFIFO / PGRAPH */
    NV4Chan chan[NV4_CHANNELS];
    bool fifo_stalled;          /* a software method waits in CACHE1 */
    int fifo_stall_chid;
    bool fifo_stall_dma;        /* the stalled method came from the pusher */
    int dma_resume_chid;        /* DMA channel parked mid-buffer, or -1 */
    bool fifo_busy;             /* re-entry guard */
    bool gr_notify_stall;       /* PGRAPH waits for the RM to take a NOTIFY */
    uint32_t pull0_status;
    /* PIO writes that arrive while the puller is stalled on a trap */
#define NV4_PIOQ 32
    struct { uint8_t chid, subc; uint16_t m; uint32_t v; } pioq[NV4_PIOQ];
    unsigned pioq_head, pioq_n;      /* CACHE1_PULL0 bits 4/8: read-only status */
    GHashTable *objs;           /* instance -> NV4Obj */
    uint64_t gr_ops;            /* counters, for QOM */
    uint64_t gr_methods;
    uint64_t gr_unknown;
    uint64_t fifo_traps;

    /* extended-mode scan-out */
    const GraphicHwOps *vga_hw_ops;
    bool disp_ext;
    int disp_w, disp_h, disp_bpp;
    uint32_t disp_start, disp_pitch;
    uint8_t disp_pal_raw[768];
    /* PVIDEO overlay: buffer shown */
    int ov_cur;
    bool ov_drawn;              /* last frame had the overlay in it */
    uint64_t ov_win;            /* and its WIN_START << 32 | WIN_SIZE */
    bool disp_dac8;
    bool disp_full;
    int cur_last_x, cur_last_y;
    bool cur_last_on;
};

static inline uint32_t nv4_rreg(NV4State *s, hwaddr a)
{
    return a < NV4_REGFILE ? s->reg[a >> 2] : 0;
}

static inline void nv4_wreg(NV4State *s, hwaddr a, uint32_t v)
{
    if (a < NV4_REGFILE) {
        s->reg[a >> 2] = v;
    }
}

/*
 * PRAMIN grows down from the end of VRAM in 32-bit words (the NV1 RAMIN
 * scheme in envytools: flip every address bit but the low two).  The 3.68
 * RM relies on that: its instance memory (PRAMIN 0..0x30000) is "the top
 * 0x30000 bytes of VRAM", which it keeps out of the framebuffer heap and
 * copies out and back through BAR1 around a PFB_CONFIG_0 change
 * (ref/nv4-rm.md 3, 5.1).
 */
static inline uint32_t nv4_ramin_off(NV4State *s, uint32_t a)
{
    return s->vga.vram_size - 4 - (a & ~3u) + (a & 3);
}

static inline uint32_t nv4_ramin_rd32(NV4State *s, uint32_t a)
{
    return ldl_le_p(s->vga.vram_ptr + nv4_ramin_off(s, a & ~3u));
}

static inline void nv4_ramin_wr32(NV4State *s, uint32_t a, uint32_t v)
{
    uint32_t off = nv4_ramin_off(s, a & ~3u);

    stl_le_p(s->vga.vram_ptr + off, v);
    memory_region_set_dirty(&s->vga.vram, off, 4);
}

void nv4_update_irq(NV4State *s);

/* nv4-fifo.c */
void nv4_fifo_init(NV4State *s);
void nv4_fifo_reset(NV4State *s);
void nv4_fifo_finalize(NV4State *s);
uint32_t nv4_fifo_user_read(NV4State *s, hwaddr off);
void nv4_fifo_user_write(NV4State *s, hwaddr off, uint32_t val);
bool nv4_fifo_reg_read(NV4State *s, hwaddr a4, uint32_t *val);
void nv4_fifo_reg_written(NV4State *s, hwaddr a4);
void nv4_fifo_gr_access(NV4State *s, uint32_t val);

/* nv4-disp.c */
extern const GraphicHwOps nv4_hw_ops;
void nv4_overlay_vblank(NV4State *s);

#endif
