/*
 * NVIDIA RIVA TNT (NV4, 10de:0020) for the STB Velocity 4400 that sits in the
 * Compaq AP500's AGP slot (ref/ap500.md, the original box's lspci: 01:00.0
 * NV4 rev 04).
 *
 * Two levels, one device:
 *  - VGA: what the card's own VBIOS needs to POST and set VGA modes, and what
 *    NT 4.0's stock VGA.SYS uses (the units ran VGA.SYS).
 *  - The NVIDIA NT 4.0 driver 3.68 (nv4_mini.sys resource manager +
 *    nv4_disp.dll): the engines it initialises and the 2D path it draws with
 *    (ref/nv4-rm.md, ref/nv4-disp.md).
 *
 *   BAR0  16 MiB  NV registers.  Engines with behaviour (PMC, PBUS, PFIFO,
 *                 PTIMER, PFB, PGRAPH, PCRTC, PRAMDAC) are decoded; anything
 *                 else is a plain register file.  Interrupt status registers
 *                 are write-1-to-clear and roll up into PMC_INTR_0 -> INTA.
 *                 0x700000 PRAMIN = the last 1 MiB of VRAM; 0x800000 USER =
 *                 the PFIFO channel submission area.
 *   BAR1  16 MiB  framebuffer = the VGA core's VRAM.
 *   ROM           the board's VBIOS: nv4/<card>.rom in the firmware
 *                 folders (-L), card= naming the board (default the STB
 *                 Velocity 4400, VBIOS 1.10); romfile= overrides it.  The
 *                 subsystem ID comes from the VBIOS, as on the chip.
 *   I/O 3D0-3D3   real-mode access (RMA) to BAR0, register picked by CR38.
 *   CR3E/CR3F     DDC: bit-banged I2C to an EDID (i2c-ddc at 0x50).
 *
 * Register offsets: envytools rnndb (pmc, pbus, nv4_pfifo, ptimer, nv3_pfb,
 * pstraps, prma, nv4_pgraph), Linux nouveau nvkm nv04 engines and the X.org
 * nv driver's NV4 paths.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/pci_bus.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/vga.h"
#include "hw/display/i2c-ddc.h"
#include "hw/i2c/bitbang_i2c.h"
#include "vga_int.h"
#include "ui/console.h"
#include "qemu/timer.h"
#include "qemu/datadir.h"
#include "qom/object.h"
#include "trace.h"

#include "nv4.h"

/* ------------------------------------------------------------------ */
/* interrupts                                                          */

static uint32_t nv4_pmc_intr(NV4State *s)
{
    uint32_t v = s->pmc_soft;

    if (s->pmedia_intr & nv4_rreg(s, NV_PMEDIA_INTR_0 + 0x40)) {
        v |= NV_PMC_INTR_PMEDIA;
    }
    if (s->pfifo_intr & nv4_rreg(s, NV_PFIFO_INTR_EN_0)) {
        v |= NV_PMC_INTR_PFIFO;
    }
    if (s->pgraph_intr & nv4_rreg(s, NV_PGRAPH_INTR_EN)) {
        v |= NV_PMC_INTR_PGRAPH;
    }
    if (s->pvideo_intr & nv4_rreg(s, NV_PVIDEO_INTR + 0x40)) {
        v |= NV_PMC_INTR_PVIDEO;
    }
    if (s->ptimer_intr & nv4_rreg(s, NV_PTIMER_INTR_EN_0)) {
        v |= NV_PMC_INTR_PTIMER;
    }
    if (s->pcrtc_intr & nv4_rreg(s, NV_PCRTC_INTR_EN_0)) {
        v |= NV_PMC_INTR_PCRTC;
    }
    if (s->pbus_intr & nv4_rreg(s, NV_PBUS_INTR_EN_0)) {
        v |= NV_PMC_INTR_PBUS;
    }
    return v;
}

void nv4_update_irq(NV4State *s)
{
    uint32_t en = nv4_rreg(s, NV_PMC_INTR_EN_0);
    uint32_t pend = nv4_pmc_intr(s);
    bool level = ((en & 1) && (pend & ~NV_PMC_INTR_SOFTWARE)) ||
                 ((en & 2) && (pend & NV_PMC_INTR_SOFTWARE));

    pci_set_irq(&s->parent_obj, level);
}

/* ------------------------------------------------------------------ */
/* PTIMER: TIME counts nanoseconds (what the RM programs NUM/DEN for)  */

static uint64_t nv4_ptimer_now(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void nv4_alarm_arm(NV4State *s)
{
    uint32_t alarm = nv4_rreg(s, NV_PTIMER_ALARM_0);
    uint64_t now = nv4_ptimer_now();
    uint32_t delta = alarm - (uint32_t)now;   /* wraps like the 32-bit compare */

    timer_mod(s->alarm_timer, now + (delta ? delta : 1));
}

static void nv4_alarm_cb(void *opaque)
{
    NV4State *s = opaque;

    s->ptimer_intr |= 1;
    nv4_update_irq(s);
}

/* PCRTC vertical blank, 60 Hz */
/*
 * Vertical timing from the CRTC: displayed lines (CR12/CR07/CR25) and the
 * vertical total (CR06/CR07/CR25).  The frame is a fixed 60 Hz; the raster
 * counter (0x600808) and the vblank interrupt both run on it, so the IRQ
 * lands exactly as bit 16 goes up (the RM's vblank ISR spins on it).
 */
static void nv4_vtiming(NV4State *s, uint32_t *vis, uint32_t *tot)
{
    const uint8_t *cr = s->vga.cr;
    uint32_t v = (cr[0x12] | ((cr[0x07] & 0x02) << 7) |
                  ((cr[0x07] & 0x40) << 3) | ((cr[0x25] & 0x02) << 9)) + 1;
    uint32_t t = (cr[0x06] | ((cr[0x07] & 0x01) << 8) |
                  ((cr[0x07] & 0x20) << 4) | ((cr[0x25] & 0x01) << 10)) + 2;

    if (v < 200 || t <= v || t > 2048) {
        v = 480;
        t = 525;
    }
    *vis = v;
    *tot = t;
}

static uint32_t nv4_raster(NV4State *s)
{
    uint64_t f = NANOSECONDS_PER_SECOND / 60;
    uint64_t t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) % f;
    uint32_t vis, tot, line;

    nv4_vtiming(s, &vis, &tot);
    line = t * tot / f;
    return (line >= vis ? 0x10000 : 0) | (line & 0x7ff);
}

static void nv4_vblank_arm(NV4State *s)
{
    uint64_t f = NANOSECONDS_PER_SECOND / 60;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t vis, tot;
    int64_t next;

    nv4_vtiming(s, &vis, &tot);
    /* first line of vblank: ceil so the raster already reads bit 16 */
    next = now - now % f + (f * vis + tot - 1) / tot;
    if (next <= now) {
        next += f;
    }
    timer_mod(s->vblank_timer, next);
}

static void nv4_vblank_cb(void *opaque)
{
    NV4State *s = opaque;

    s->pcrtc_intr |= NV_PCRTC_INTR_VBLANK;
    nv4_overlay_vblank(s);
    nv4_update_irq(s);
    nv4_vblank_arm(s);
}

/* ------------------------------------------------------------------ */
/* VGA ports with the NV extended CRTC hooks                           */

static bool nv4_crtc_port(NV4State *s, uint32_t port)
{
    /* 3D5, or 3B5 in mono mode */
    return port == 0x3d5 || port == 0x3b5;
}

static uint32_t nv4_vga_read(NV4State *s, uint32_t port)
{
    if (nv4_crtc_port(s, port) && s->vga.cr_index == NV_CIO_CRE_DDC_STATUS) {
        /* lines read back as driven and-ed with the device */
        uint8_t v = s->vga.cr[NV_CIO_CRE_DDC_STATUS] & ~0x0c;

        if (s->ddc_out & 0x20) {
            v |= 0x04;
        }
        if ((s->ddc_out & 0x10) && s->ddc_sda_in) {
            v |= 0x08;
        }
        return v;
    }
    return vga_ioport_read(&s->vga, port);
}

static void nv4_vga_write(NV4State *s, uint32_t port, uint32_t val)
{
    vga_ioport_write(&s->vga, port, val);
    if (nv4_crtc_port(s, port) && s->vga.cr_index == NV_CIO_CRE_DDC_WR) {
        s->ddc_out = val;
        bitbang_i2c_set(&s->ddc_bb, BITBANG_I2C_SCL, !!(val & 0x20));
        s->ddc_sda_in = bitbang_i2c_set(&s->ddc_bb, BITBANG_I2C_SDA,
                                        !!(val & 0x10));
    }
}

static uint32_t nv4_portio_read(void *opaque, uint32_t addr)
{
    return nv4_vga_read(opaque, addr);
}

static void nv4_portio_write(void *opaque, uint32_t addr, uint32_t val)
{
    nv4_vga_write(opaque, addr, val);
}

static const MemoryRegionPortio nv4_vga_portio[] = {
    { 0x04,  2, 1, .read = nv4_portio_read, .write = nv4_portio_write }, /* 3b4 */
    { 0x0a,  1, 1, .read = nv4_portio_read, .write = nv4_portio_write }, /* 3ba */
    { 0x10, 16, 1, .read = nv4_portio_read, .write = nv4_portio_write }, /* 3c0 */
    { 0x24,  2, 1, .read = nv4_portio_read, .write = nv4_portio_write }, /* 3d4 */
    { 0x2a,  1, 1, .read = nv4_portio_read, .write = nv4_portio_write }, /* 3da */
    PORTIO_END_OF_LIST(),
};

static bool nv4_vga_window(hwaddr addr, hwaddr base, uint32_t *port)
{
    if (addr >= base && addr < base + 0x1000) {
        *port = addr & 0xfff;
        return *port >= 0x3b0 && *port < 0x3e0;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* PRAMIN                                                              */

static inline uint32_t nv4_pramin_off(NV4State *s, hwaddr addr)
{
    return nv4_ramin_off(s, addr - NV_PRAMIN_BASE);
}

/* ------------------------------------------------------------------ */
/* BAR0                                                                */

static uint32_t *nv4_intr_reg(NV4State *s, hwaddr a4)
{
    switch (a4) {
    case NV_PBUS_INTR_0:    return &s->pbus_intr;
    case NV_PFIFO_INTR_0:   return &s->pfifo_intr;
    case NV_PMEDIA_INTR_0:  return &s->pmedia_intr;
    case NV_PVIDEO_INTR:    return &s->pvideo_intr;
    case NV_PTIMER_INTR_0:  return &s->ptimer_intr;
    case NV_PGRAPH_INTR:    return &s->pgraph_intr;
    case NV_PCRTC_INTR_0:   return &s->pcrtc_intr;
    }
    return NULL;
}

static uint32_t nv4_read32(NV4State *s, hwaddr a4)
{
    uint32_t *ip = nv4_intr_reg(s, a4);
    PCIDevice *d = &s->parent_obj;

    uint32_t fv;

    if (ip) {
        return *ip;
    }
    if (a4 >= 0x2000 && a4 < 0x4000 && nv4_fifo_reg_read(s, a4, &fv)) {
        return fv;
    }
    switch (a4) {
    case NV_PMC_BOOT_0:
        return s->boot0;
    case NV_PMC_INTR_0:
        return nv4_pmc_intr(s);
    case NV_PFB_BOOT_0:
        return s->pfb_boot0;
    case NV_PEXTDEV_STRAPS:
        return s->straps;
    case NV_PTIMER_TIME_0:
        return (uint32_t)nv4_ptimer_now() & ~0x1fu;
    case NV_PTIMER_TIME_1:
        return nv4_ptimer_now() >> 32;
    case NV_PFIFO_RUNOUT_STATUS:
    case NV_PFIFO_CACHE0_STATUS:
        return 0x10;                    /* empty */
    case NV_PGRAPH_STATUS:
        return 0;                       /* idle */
    case NV_PCRTC_RASTER:
        /* bit 16 = in vertical blank, 10:0 = scan line */
        return nv4_raster(s);
    }
    if (a4 >= NV_PBUS_PCI && a4 < NV_PBUS_PCI + 0x100) {
        return pci_default_read_config(d, a4 - NV_PBUS_PCI, 4);
    }
    return nv4_rreg(s, a4);
}

static void nv4_write32(NV4State *s, hwaddr a4, uint32_t val)
{
    uint32_t *ip = nv4_intr_reg(s, a4);
    PCIDevice *d = &s->parent_obj;

    if (ip) {
        *ip &= ~val;
        nv4_update_irq(s);
        return;
    }
    switch (a4) {
    case NV_PMC_BOOT_0:
    case NV_PFB_BOOT_0:
    case NV_PTIMER_TIME_0:
    case NV_PTIMER_TIME_1:
        return;
    case NV_PMC_INTR_0:
        s->pmc_soft = val & NV_PMC_INTR_SOFTWARE;
        nv4_update_irq(s);
        return;
    case NV_PEXTDEV_STRAPS:
        /* bit 31 = override enable: the written value replaces the straps */
        if (val & 0x80000000u) {
            s->straps = val & 0x7fffffffu;
        }
        return;
    case NV_PTIMER_ALARM_0:
        nv4_wreg(s, a4, val);
        nv4_alarm_arm(s);
        return;
    case NV_PMC_INTR_EN_0:
    case NV_PBUS_INTR_EN_0:
    case NV_PFIFO_INTR_EN_0:
    case NV_PMEDIA_INTR_0 + 0x40:
    case NV_PVIDEO_INTR + 0x40:
    case NV_PTIMER_INTR_EN_0:
    case NV_PGRAPH_INTR_EN:
    case NV_PCRTC_INTR_EN_0:
        nv4_wreg(s, a4, val);
        nv4_update_irq(s);
        return;
    }
    if (a4 >= NV_PBUS_PCI && a4 < NV_PBUS_PCI + 0x100) {
        pci_default_write_config(d, a4 - NV_PBUS_PCI, val, 4);
        return;
    }
    nv4_wreg(s, a4, val);
    if (a4 >= 0x2000 && a4 < 0x4000) {
        nv4_fifo_reg_written(s, a4);
    }
    if (a4 == 0x400720) {                       /* PGRAPH FIFO access */
        nv4_fifo_gr_access(s, val);
    }
}

static uint64_t nv4_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    NV4State *s = opaque;
    uint32_t port, val;
    hwaddr a4 = addr & ~3;

    if (nv4_vga_window(addr, NV_PRMVIO_BASE, &port) ||
        nv4_vga_window(addr, NV_PRMCIO_BASE, &port) ||
        nv4_vga_window(addr, NV_PRMDIO_BASE, &port)) {
        val = nv4_vga_read(s, port);
        trace_nv4_mmio_vga(addr, port, val, 0);
        return val;
    }
    if (addr >= NV_PRAMIN_BASE && addr < NV_PRAMIN_BASE + NV_PRAMIN_SIZE) {
        uint32_t off = nv4_pramin_off(s, addr);

        val = 0;
        for (unsigned i = 0; i < size; i++) {
            val |= s->vga.vram_ptr[off + i] << (8 * i);
        }
        return val;
    }
    if (addr >= NV_USER_BASE) {
        val = nv4_fifo_user_read(s, (addr - NV_USER_BASE) & ~3);
        trace_nv4_mmio_read(addr, size, val);
        return val >> ((addr & 3) * 8);
    }
    if (addr >= NV_PROM_BASE && addr < NV_PROM_BASE + 0x10000) {
        val = 0xffffffffu;
        if (s->parent_obj.has_rom) {
            /* PROM: the VBIOS image */
            uint8_t *rom = memory_region_get_ram_ptr(&s->parent_obj.rom);
            uint32_t off = addr - NV_PROM_BASE;
            uint32_t rsz = memory_region_size(&s->parent_obj.rom);

            val = 0;
            for (unsigned i = 0; i < size; i++) {
                val |= (off + i < rsz ? rom[off + i] : 0xff) << (8 * i);
            }
        }
        return size == 4 ? val : val & ((1u << (size * 8)) - 1);
    }

    val = nv4_read32(s, a4);
    val >>= (addr & 3) * 8;
    if (size < 4) {
        val &= (1u << (size * 8)) - 1;
    }
    if (a4 != NV_PTIMER_TIME_0 && a4 != NV_PTIMER_TIME_1) {
        trace_nv4_mmio_read(addr, size, val);
    }
    return val;
}

static void nv4_mmio_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    NV4State *s = opaque;
    uint32_t port, old, mask, shift;
    hwaddr a4 = addr & ~3;

    if (nv4_vga_window(addr, NV_PRMVIO_BASE, &port) ||
        nv4_vga_window(addr, NV_PRMCIO_BASE, &port) ||
        nv4_vga_window(addr, NV_PRMDIO_BASE, &port)) {
        trace_nv4_mmio_vga(addr, port, val, 1);
        for (unsigned i = 0; i < size; i++) {
            nv4_vga_write(s, port + i, (val >> (8 * i)) & 0xff);
        }
        return;
    }
    if (addr >= NV_PRAMIN_BASE && addr < NV_PRAMIN_BASE + NV_PRAMIN_SIZE) {
        uint32_t off = nv4_pramin_off(s, addr);

        for (unsigned i = 0; i < size; i++) {
            s->vga.vram_ptr[off + i] = val >> (8 * i);
        }
        memory_region_set_dirty(&s->vga.vram, off, size);
        return;
    }
    trace_nv4_mmio_write(addr, size, val);
    if (addr >= NV_USER_BASE) {
        if (size == 4) {
            nv4_fifo_user_write(s, addr - NV_USER_BASE, val);
        }
        return;
    }
    if (addr >= NV_PROM_BASE && addr < NV_PROM_BASE + 0x10000) {
        return;
    }
    if (size == 4) {
        nv4_write32(s, a4, val);
        return;
    }
    shift = (addr & 3) * 8;
    mask = ((1u << (size * 8)) - 1) << shift;
    old = nv4_read32(s, a4);
    if (nv4_intr_reg(s, a4)) {
        /* sub-dword W1C: only the written bytes clear */
        nv4_write32(s, a4, ((uint32_t)val << shift) & mask);
        return;
    }
    nv4_write32(s, a4, (old & ~mask) | (((uint32_t)val << shift) & mask));
}

static const MemoryRegionOps nv4_mmio_ops = {
    .read = nv4_mmio_read,
    .write = nv4_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/*
 * RMA: CR38 bit 0 enables the window at 3D0-3D3; bits 3:1 pick the register
 * (0 SIG, 1 ADDR, 2 DATA, 3 DATA_PARTIAL, 4 DATA_INC, 5 DATA_PARTIAL_INC).
 */
static uint64_t nv4_rma_read(void *opaque, hwaddr addr, unsigned size)
{
    NV4State *s = opaque;
    uint8_t cr38 = s->vga.cr[0x38];
    uint32_t reg = (cr38 >> 1) & 7, val;

    if (!(cr38 & 1)) {
        return ~0ull;
    }
    switch (reg) {
    case 0:
        val = NV_RMA_SIG;
        break;
    case 1:
        val = s->rma_addr;
        break;
    case 2:
    case 4:
        val = nv4_mmio_read(s, s->rma_addr, 4);
        if (reg == 4) {
            s->rma_addr += 4;
        }
        break;
    default:
        val = s->rma_partial;
        break;
    }
    val >>= (addr & 3) * 8;
    trace_nv4_rma(reg, addr, size, val, 0);
    return size == 4 ? val : val & ((1u << (size * 8)) - 1);
}

static void nv4_rma_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    NV4State *s = opaque;
    uint8_t cr38 = s->vga.cr[0x38];
    uint32_t reg = (cr38 >> 1) & 7, shift = (addr & 3) * 8;
    uint32_t mask = (size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1))
                    << shift;

    trace_nv4_rma(reg, addr, size, val, 1);
    if (!(cr38 & 1)) {
        return;
    }
    switch (reg) {
    case 1:
        s->rma_addr = (s->rma_addr & ~mask) | (((uint32_t)val << shift) & mask);
        break;
    case 2:
    case 4:
        if (size == 4) {
            nv4_mmio_write(s, s->rma_addr, val, 4);
        } else {
            /* sub-dword: lands in place, flushed at the top byte */
            s->rma_partial = (s->rma_partial & ~mask) |
                             (((uint32_t)val << shift) & mask);
            if (shift + size * 8 == 32) {
                nv4_mmio_write(s, s->rma_addr, s->rma_partial, 4);
            }
        }
        if (reg == 4) {
            s->rma_addr += 4;
        }
        break;
    case 3:
    case 5:
        s->rma_partial = (s->rma_partial & ~mask) |
                         (((uint32_t)val << shift) & mask);
        if (shift + size * 8 == 32) {
            nv4_mmio_write(s, s->rma_addr, s->rma_partial, 4);
            if (reg == 5) {
                s->rma_addr += 4;
            }
        }
        break;
    }
}

static const MemoryRegionOps nv4_rma_ops = {
    .read = nv4_rma_read,
    .write = nv4_rma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .valid.unaligned = true,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
    .impl.unaligned = true,
};

/*
 * The NV4 was on many boards (STB, Diamond, Creative, Canopus, ELSA...),
 * each with its own VBIOS and so its own subsystem ID.  card= picks one:
 * nv4/<card>.rom, looked up like any other firmware.  An explicit
 * romfile= (empty for none) wins.
 */
#define NV4_DEFAULT_CARD "stb-velocity4400-1.10"   /* the AP500's card */

/*
 * The vendor:device of an option ROM's PCI data structure, or -1 if @path
 * is not an x86 option ROM. A TNT2 (10de:0028/0029/002d) or Vanta image
 * POSTs other hardware than this model and fails in obscure ways, so say so.
 */
static int64_t nv4_rom_pci_id(const char *path)
{
    g_autofree char *buf = NULL;
    gsize len;
    size_t pcir;

    if (!g_file_get_contents(path, &buf, &len, NULL) || len < 0x20 ||
        (uint8_t)buf[0] != 0x55 || (uint8_t)buf[1] != 0xaa) {
        return -1;
    }
    pcir = lduw_le_p(buf + 0x18);
    if (pcir + 8 > len || memcmp(buf + pcir, "PCIR", 4)) {
        return -1;
    }
    return ((uint32_t)lduw_le_p(buf + pcir + 4) << 16) |
           lduw_le_p(buf + pcir + 6);
}

static bool nv4_check_vbios(const char *what, const char *path, Error **errp)
{
    int64_t id = nv4_rom_pci_id(path);

    if (id == ((PCI_VENDOR_ID_NVIDIA << 16) | 0x0020)) {
        return true;
    }
    if (id < 0) {
        error_setg(errp, "nv4-vga: %s is not a VGA option ROM", what);
    } else {
        error_setg(errp, "nv4-vga: %s is a VBIOS for %04x:%04x, not the "
                   "RIVA TNT (10de:0020)", what, (unsigned)(id >> 16),
                   (unsigned)(id & 0xffff));
        if ((id >> 16) == PCI_VENDOR_ID_NVIDIA) {
            error_append_hint(errp, "TNT2/TNT2 Ultra/M64/Vanta images "
                              "(10de:0028/0029/002d/002c) need an NV5 "
                              "model, which there is not yet.\n");
        }
    }
    return false;
}

static bool nv4_find_vbios(NV4State *s, Error **errp)
{
    PCIDevice *pd = PCI_DEVICE(s);
    g_autofree char *name = NULL;
    g_autofree char *path = NULL;

    if (pd->romfile) {
        return true;
    }
    if (!s->card) {
        s->card = g_strdup(NV4_DEFAULT_CARD);
    }
    if (!*s->card || strchr(s->card, '/') || strchr(s->card, '\\')) {
        error_setg(errp, "nv4-vga: card= must name a VBIOS, e.g. "
                   "card=stb-velocity4400-1.10");
        return false;
    }
    name = g_strdup_printf("nv4/%s.rom", s->card);
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
    if (!path) {
        error_setg(errp, "nv4-vga: no VBIOS for card '%s'", s->card);
        error_append_hint(errp, "Put it in a firmware folder (-L) as %s, "
                          "or give romfile=<file> (romfile= for none).\n",
                          name);
        return false;
    }
    if (!nv4_check_vbios(name, path, errp)) {
        return false;
    }
    pd->romfile = g_strdup(name);
    return true;
}

static void nv4_realize(PCIDevice *dev, Error **errp)
{
    NV4State *s = NV4_VGA(dev);
    VGACommonState *vga = &s->vga;

    if (!nv4_find_vbios(s, errp)) {
        return;
    }

    s->reg = g_malloc0(NV4_REGFILE);

    vga->vram_size_mb = NV4_VRAM_MB;
    if (!vga_common_init(vga, OBJECT(dev), errp)) {
        return;
    }
    /* legacy ports go through nv4_vga_read/write for the CRTC extensions */
    vga_init(vga, OBJECT(dev), pci_address_space(dev),
             pci_address_space_io(dev), false);
    portio_list_init(&s->vga_port_list, OBJECT(dev), nv4_vga_portio, s, "vga");
    portio_list_set_flush_coalesced(&s->vga_port_list);
    portio_list_add(&s->vga_port_list, pci_address_space_io(dev), 0x3b0);
    s->vga_hw_ops = vga->hw_ops;
    vga->con = qemu_graphic_console_create(DEVICE(dev), 0, &nv4_hw_ops, s);

    memory_region_init_io(&s->mmio, OBJECT(dev), &nv4_mmio_ops, s,
                          "nv4.mmio", NV4_MMIO_SIZE);
    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);
    pci_register_bar(dev, 1, PCI_BASE_ADDRESS_MEM_PREFETCH, &vga->vram);

    memory_region_init_io(&s->rma_io, OBJECT(dev), &nv4_rma_ops, s,
                          "nv4.rma", 4);
    memory_region_add_subregion(pci_address_space_io(dev), 0x3d0, &s->rma_io);

    /* DDC on CR3E/CR3F */
    s->ddc_bus = i2c_init_bus(DEVICE(dev), "nv4.ddc");
    bitbang_i2c_init(&s->ddc_bb, s->ddc_bus);
    i2c_slave_set_address(I2C_SLAVE(&s->ddc), 0x50);
    qdev_realize(DEVICE(&s->ddc), BUS(s->ddc_bus), &error_abort);
    s->ddc_sda_in = 1;

    if (s->straps == UINT32_MAX) {
        s->straps = 0x000000d1 |
                    (pci_bus_is_root(pci_get_bus(dev)) ? 0 : 0x00004000);
    }
    s->straps_init = s->straps;

    nv4_fifo_init(s);
    s->alarm_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, nv4_alarm_cb, s);
    s->vblank_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, nv4_vblank_cb, s);

    pci_config_set_interrupt_pin(dev->config, 1);
}

static void nv4_init(Object *obj)
{
    NV4State *s = NV4_VGA(obj);

    object_initialize_child(obj, "edid", &s->ddc, TYPE_I2CDDC);
}

static void nv4_exit(PCIDevice *dev)
{
    NV4State *s = NV4_VGA(dev);

    timer_free(s->alarm_timer);
    timer_free(s->vblank_timer);
    nv4_fifo_finalize(s);
    g_free(s->reg);
}

/*
 * The chip loads its PCI subsystem ID from the VBIOS at power-up: offset
 * 54h of the image (every STB Velocity 4400 image: 10B4:274D).  Without a
 * ROM, QEMU's default stays.
 */
static void nv4_load_subsystem(NV4State *s)
{
    PCIDevice *pd = &s->parent_obj;
    const uint8_t *rom;
    uint16_t sv, sd;

    if (!pd->has_rom || memory_region_size(&pd->rom) < 0x58) {
        return;
    }
    rom = memory_region_get_ram_ptr(&pd->rom);
    if (rom[0] != 0x55 || rom[1] != 0xaa) {
        return;
    }
    sv = lduw_le_p(rom + 0x54);
    sd = lduw_le_p(rom + 0x56);
    if (sv && sv != 0xffff) {
        pci_set_word(pd->config + PCI_SUBSYSTEM_VENDOR_ID, sv);
        pci_set_word(pd->config + PCI_SUBSYSTEM_ID, sd);
    }
}

static void nv4_reset(DeviceState *d)
{
    NV4State *s = NV4_VGA(d);

    memset(s->reg, 0, NV4_REGFILE);
    s->straps = s->straps_init;
    nv4_load_subsystem(s);
    s->rma_addr = 0;
    s->rma_partial = 0;
    s->pbus_intr = s->pfifo_intr = s->pgraph_intr = 0;
    s->ptimer_intr = s->pcrtc_intr = s->pmedia_intr = s->pvideo_intr = 0;
    s->pmc_soft = 0;
    s->ddc_out = 0x30;
    s->ddc_sda_in = 1;
    timer_del(s->alarm_timer);
    nv4_vblank_arm(s);
    nv4_fifo_reset(s);
    s->disp_ext = false;
    s->disp_full = true;
    s->ov_cur = -1;
    vga_common_reset(&s->vga);
    pci_set_irq(&s->parent_obj, 0);
}

static const Property nv4_properties[] = {
    /* PMC_BOOT_0: architecture 4 in bits 15:12, foundry TSMC (2) */
    DEFINE_PROP_UINT32("boot0", NV4State, boot0, 0x20004000),
    /*
     * PEXTDEV straps: PCI_AD normal (0), 128-bit RAM (4), 14.318 MHz crystal
     * (6), TV NTSC (7:8 = 1; the Velocity 4400 has a Bt869), AGP bus (14).
     * Default (all ones) = auto: 0xd1, plus the AGP bit when the card sits
     * behind a bridge (the AGP slot) rather than on the root bus.
     */
    DEFINE_PROP_UINT32("straps", NV4State, straps, UINT32_MAX),
    /* the board, i.e. which VBIOS: nv4/<card>.rom (nv4_find_vbios) */
    DEFINE_PROP_STRING("card", NV4State, card),
    /* PFB_BOOT_0: 16 MiB (1:0 = 3), 128-bit (2) */
    DEFINE_PROP_UINT32("pfb-boot0", NV4State, pfb_boot0, 0x00000007),
    DEFINE_EDID_PROPERTIES(NV4State, ddc.edid_info),
};

static void nv4_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = nv4_realize;
    k->exit = nv4_exit;
    k->vendor_id = 0x10de;
    k->device_id = 0x0020;
    k->revision = 0x04;
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    device_class_set_legacy_reset(dc, nv4_reset);
    device_class_set_props(dc, nv4_properties);
    dc->desc = "NVIDIA RIVA TNT (NV4); card= picks the board's VBIOS";
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo nv4_info = {
    .name          = TYPE_NV4_VGA,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(NV4State),
    .instance_init = nv4_init,
    .class_init    = nv4_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void nv4_register_types(void)
{
    type_register_static(&nv4_info);
}

type_init(nv4_register_types)
