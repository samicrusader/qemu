/*
 * MSN TV 2: Intel 82830M integrated graphics (00:02.0, 8086:3577) and the
 * Conexant CX25873 TV encoder behind it.
 *
 * PCI: BAR0 GMADR, the 128 MB graphics aperture; BAR1 MMADR, 512 KB of
 * registers. GMADR is an IOMMU region that translates through the GTT, so
 * under TCG CPU accesses to the aperture run at RAM speed; a GTT write
 * invalidates that page. Long contiguous GTT runs are also RAM aliases on
 * top of it ("ram" link), which an accelerator can map (i830_runs_rebuild). On the 830 the GTT lives in memory (PGTBL_CTL 2020h holds its
 * physical base) and software writes its entries through MMADR + 10000h.
 *
 * Display (the gen2 layout, as Linux i915 / intel-gtt know it):
 *   06000h   DPLLs and dividers (stored)
 *   60000h   pipe A timings, PIPEASRC 6001Ch; pipe B at 61000h
 *   61100h   ADPA / DVO A-C ports (stored)
 *   70000h   PIPEA_DSL (scan line), 70008h PIPEACONF, 70024h PIPEASTAT
 *   70080h   cursor A (CNTR, BASE = physical, POS), palette 70090h
 *   70180h   plane A (CNTR, BASE = graphics address, STRIDE); plane B at
 *            71180h; 0A000h / 0A800h pipe palettes
 *   70410h / 71410h  software flag scratch registers
 *   020A0h   IER, IIR, IMR, ISR: pipe vblank interrupts
 *   02030h   the low-priority ring (PRB0), run to TAIL when TAIL is written:
 *            MI commands, the 2D blitter, 3D state skipped (see below);
 *            02080h HWS_PGA, the status page STORE_DATA_INDEX writes to
 *   05010h   GPIO A-F; GPIOB is the bit-banged I2C bus to the CX25873 (88h)
 *
 * The planes are what is shown: the first enabled one of A / B, 8 (paletted),
 * 15, 16 or 32 bpp, at its pipe's source size, with cursor A on top.
 * Vertical blank runs off a 59.94 Hz clock, 525 lines (NTSC: the box only
 * drives the TV encoder).
 *
 * CX25873: a 256-register I2C slave. Register 00h reads the part ID: bits
 * 7:5 = 5 is what the BIOS's check (sub_82E160) wants, with the low bits
 * its "MacroVision version". Writes elsewhere read back.
 *
 * See docs/msntv2/MSNTV2.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/bitops.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/i2c/i2c.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "qom/object.h"
#include "msntv2.h"
#include "trace.h"

#define I830_GMADR_SIZE     (128 * MiB)
#define I830_MMADR_SIZE     (512 * KiB)
#define I830_GTT_ENTRIES    (I830_GMADR_SIZE / 4096)

#define TYPE_I830_GTT_IOMMU "msntv2-i830-gtt-iommu"

/* aperture runs mapped straight onto RAM (see i830_runs_rebuild) */
#define I830_RUNS_MAX       1024
#define I830_RUN_LONG_PAGES 16      /* always mapped */
#define I830_RUN_HOT_HITS   64      /* slow-path accesses that make a page hot */
#define I830_RUN_SETTLE_MS  20

/* registers (MMADR offsets) */
#define FENCE0              0x2000
#define PGTBL_CTL           0x2020
#define PRB0_TAIL           0x2030
#define PRB0_HEAD           0x2034
#define PRB0_START          0x2038
#define PRB0_CTL            0x203c
#define HWS_PGA             0x2080
#define IER                 0x20a0
#define IIR                 0x20a4
#define IMR                 0x20a8
#define ISR                 0x20ac
#define GPIOA               0x5010
#define GPIOF               0x5024
#define PIPEA_SRC           0x6001c
#define PIPEB_SRC           0x6101c
#define PIPEA_DSL           0x70000
#define PIPEA_CONF          0x70008
#define PIPEA_STAT          0x70024
#define PIPEB_DSL           0x71000
#define PIPEB_CONF          0x71008
#define PIPEB_STAT          0x71024
#define CURA_CNTR           0x70080
#define CURA_BASE           0x70084
#define CURA_POS            0x70088
#define DSPA_CNTR           0x70180
#define DSPA_BASE           0x70184
#define DSPA_STRIDE         0x70188
#define DSPB_CNTR           0x71180
#define DSPB_BASE           0x71184
#define DSPB_STRIDE         0x71188
#define PALETTE_A           0x0a000
#define PALETTE_B           0x0a800
#define GTT_WINDOW          0x10000

#define PIPECONF_ENABLE     (1u << 31)
#define PIPECONF_STATE      (1u << 30)
#define PIPESTAT_VBL_EN     (1u << 17)
#define PIPESTAT_VBL        (1u << 1)
#define IRQ_PIPEA_VBL       (1u << 7)
#define IRQ_PIPEB_VBL       (1u << 5)
#define DISP_ENABLE         (1u << 31)
#define DISP_FMT_SHIFT      26
#define DISP_PIPE_B         (1u << 24)
#define CUR_MODE_MASK       0x27
#define CUR_PIPE_B          (1u << 28)

#define NTSC_LINES          525
#define NTSC_FRAME_NS       16683350        /* 1001 / 60000 s */

OBJECT_DECLARE_SIMPLE_TYPE(I830State, MSNTV2_I830)
OBJECT_DECLARE_SIMPLE_TYPE(CX25873State, MSNTV2_CX25873)

struct I830State {
    PCIDevice parent_obj;

    MemoryRegion aperture;          /* BAR0: gmadr + RAM alias runs */
    IOMMUMemoryRegion gmadr;
    MemoryRegion mmadr;
    MemoryRegion *ram;              /* link: the machine's RAM */
    MemoryRegion *run[I830_RUNS_MAX];
    int nruns;
    uint32_t hits[I830_GMADR_SIZE / 4096];   /* slow-path accesses per page */
    QEMUTimer *run_timer;
    QemuConsole *con;
    QEMUTimer *vbl_timer;
    I2CBus *i2c;
    bitbang_i2c_interface bitbang;

    uint32_t regs[I830_MMADR_SIZE / 4];
    uint32_t gtt[I830_GTT_ENTRIES];
    uint32_t palette[2][256];
    uint8_t gpio_scl[6], gpio_sda[6];
    int width, height;
    bool invalidate;
    bool ring_busy;
};

struct CX25873State {
    I2CSlave parent_obj;

    uint8_t regs[256];
    uint8_t index;
    bool have_index;
    uint8_t id;
};

#define R(off)  (s->regs[(off) >> 2])

/* ---- the GTT and the aperture -------------------------------------------- */

/*
 * The table is in memory (PGTBL_CTL), and the BIOS writes it there
 * directly rather than through the MMADR window, so entries are read from
 * memory on every TLB fill; s->gtt is the copy the last frame saw, used to
 * notice those direct writes (i830_gtt_sync).
 */
static uint32_t i830_gtt_pte(I830State *s, uint32_t index)
{
    index %= I830_GTT_ENTRIES;
    if (R(PGTBL_CTL) & 1) {
        return address_space_ldl_le(&address_space_memory,
                                    (R(PGTBL_CTL) & 0xfffff000) + index * 4,
                                    MEMTXATTRS_UNSPECIFIED, NULL);
    }
    return s->gtt[index];
}

static hwaddr i830_gtt_lookup(I830State *s, uint64_t gfx, bool *valid)
{
    uint32_t pte = i830_gtt_pte(s, gfx >> 12);

    *valid = pte & 1;
    return (pte & 0xfffff000) | (gfx & 0xfff);
}

static IOMMUTLBEntry i830_gtt_translate(IOMMUMemoryRegion *iommu, hwaddr addr,
                                        IOMMUAccessFlags flag, int iommu_idx)
{
    I830State *s = container_of(iommu, I830State, gmadr);
    bool valid;
    hwaddr pa = i830_gtt_lookup(s, addr, &valid);
    uint32_t *hits = &s->hits[(addr >> 12) % ARRAY_SIZE(s->hits)];

    /* a page used a lot through here: map it as RAM (i830_runs_rebuild) */
    if (valid && qatomic_fetch_inc(hits) + 1 == I830_RUN_HOT_HITS) {
        timer_mod(s->run_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
                  I830_RUN_SETTLE_MS);
    }
    IOMMUTLBEntry ret = {
        .target_as = &address_space_memory,
        .iova = addr & ~0xfffULL,
        .translated_addr = pa & ~0xfffULL,
        .addr_mask = 0xfff,
        .perm = valid ? IOMMU_RW : IOMMU_NONE,
    };

    return ret;
}

static void i830_gtt_invalidate(I830State *s, uint32_t index)
{
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = {
            .target_as = &address_space_memory,
            .iova = (hwaddr)index << 12,
            .translated_addr = 0,
            .addr_mask = 0xfff,
            .perm = IOMMU_NONE,
        },
    };

    memory_region_notify_iommu(&s->gmadr, 0, event);
}

/* one event covering the aperture: TCG flushes its TLBs for any unmap */
static void i830_gtt_flush(I830State *s)
{
    IOMMUTLBEvent event = {
        .type = IOMMU_NOTIFIER_UNMAP,
        .entry = {
            .target_as = &address_space_memory,
            .iova = 0,
            .translated_addr = 0,
            .addr_mask = I830_GMADR_SIZE - 1,
            .perm = IOMMU_NONE,
        },
    };

    memory_region_notify_iommu(&s->gmadr, 0, event);
}

/*
 * The aperture is an IOMMU region, translated through the GTT on every
 * access the TLB misses. An accelerator (WHPX, KVM) cannot map that, so
 * every guest access to it would be a VM exit plus instruction emulation,
 * and CE draws through it. So runs of pages the GTT maps contiguously are
 * also plain aliases of RAM above the IOMMU region, which an accelerator
 * maps like RAM: every long run (the framebuffers), and shorter ones once
 * a page in them is hot (I830_RUN_HOT_HITS accesses through the IOMMU
 * region). CE's surfaces are single scattered pages; mapping all of them
 * would be thousands of regions to rebuild on every GTT change. A GTT change that touches a run drops all
 * runs at once; any change rebuilds them once the table has been quiet for
 * I830_RUN_SETTLE_MS (the driver rewrites thousands of entries at a time).
 */
static void i830_runs_drop(I830State *s)
{
    int i;

    if (!s->nruns) {
        return;
    }
    memory_region_transaction_begin();
    for (i = 0; i < s->nruns; i++) {
        memory_region_del_subregion(&s->aperture, s->run[i]);
        object_unparent(OBJECT(s->run[i]));
    }
    memory_region_transaction_commit();
    s->nruns = 0;
}

static void i830_runs_rebuild(void *opaque)
{
    I830State *s = opaque;
    uint64_t ram_size = s->ram ? memory_region_size(s->ram) : 0;
    uint32_t i, len, n;

    i830_runs_drop(s);
    if (!ram_size) {
        trace_msntv2_i830_runs(-1, 0);
        return;
    }
    memory_region_transaction_begin();
    for (i = 0; i < I830_GTT_ENTRIES && s->nruns < I830_RUNS_MAX; i += len) {
        uint32_t phys = s->gtt[i] & 0xfffff000;
        MemoryRegion *mr;

        len = 1;
        if (!(s->gtt[i] & 1)) {
            continue;
        }
        while (i + len < I830_GTT_ENTRIES &&
               (s->gtt[i + len] & 0xfffff001) == ((phys + len * 4096) | 1)) {
            len++;
        }
        /* past the end of RAM (stolen memory at the top, mapped further
           than it goes) stays with the IOMMU region */
        if (phys >= ram_size) {
            continue;
        }
        if (len < I830_RUN_LONG_PAGES) {
            uint32_t j;

            for (j = 0; j < len; j++) {
                if (qatomic_read(&s->hits[i + j]) >= I830_RUN_HOT_HITS) {
                    break;
                }
            }
            if (j == len) {
                continue;
            }
        }
        n = MIN(len, (ram_size - phys) >> 12);
        mr = g_new0(MemoryRegion, 1);
        memory_region_init_alias(mr, OBJECT(s), "i830-aperture-run", s->ram,
                                 phys, (uint64_t)n * 4096);
        OBJECT(mr)->free = g_free;
        memory_region_add_subregion_overlap(&s->aperture, (hwaddr)i * 4096,
                                            mr, 1);
        s->run[s->nruns++] = mr;
    }
    memory_region_transaction_commit();
    trace_msntv2_i830_runs(s->nruns, ram_size);
}

/* entry @index changed (or, with @index < 0, any of them may have) */
static void i830_runs_changed(I830State *s, int index)
{
    int i;

    for (i = 0; i < s->nruns; i++) {
        hwaddr start = s->run[i]->addr >> 12;

        if (index < 0 || (index >= start &&
                          index < start + (memory_region_size(s->run[i]) >> 12))) {
            i830_runs_drop(s);
            break;
        }
    }
    timer_mod(s->run_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
              I830_RUN_SETTLE_MS);
}

/* pick up entries the guest wrote straight into the table in memory */
static void i830_gtt_sync(I830State *s)
{
    static uint32_t now[I830_GTT_ENTRIES];
    uint32_t i;

    if (!(R(PGTBL_CTL) & 1)) {
        return;
    }
    address_space_read(&address_space_memory, R(PGTBL_CTL) & 0xfffff000,
                       MEMTXATTRS_UNSPECIFIED, now, sizeof(now));
    for (i = 0; i < I830_GTT_ENTRIES; i++) {
        now[i] = le32_to_cpu(now[i]);
    }
    if (memcmp(now, s->gtt, sizeof(now))) {
        memcpy(s->gtt, now, sizeof(now));
        i830_gtt_flush(s);
        i830_runs_changed(s, -1);
    }
}

static void i830_gtt_write(I830State *s, uint32_t index, uint32_t pte)
{
    uint32_t base = R(PGTBL_CTL) & 0xfffff000;
    uint32_t le = cpu_to_le32(pte);

    if (index >= I830_GTT_ENTRIES) {
        return;
    }
    if (s->gtt[index] != pte) {
        s->gtt[index] = pte;
        i830_gtt_invalidate(s, index);
        i830_runs_changed(s, index);
    }
    /* the table itself is in memory, where PGTBL_CTL says */
    if (R(PGTBL_CTL) & 1) {
        address_space_write(&address_space_memory, base + index * 4,
                            MEMTXATTRS_UNSPECIFIED, &le, 4);
    }
    s->invalidate = true;
}

/* PGTBL_CTL moved: take the table from memory */
static void i830_gtt_reload(I830State *s)
{
    uint32_t base = R(PGTBL_CTL) & 0xfffff000;
    uint32_t i;

    if (!(R(PGTBL_CTL) & 1)) {
        return;
    }
    address_space_read(&address_space_memory, base, MEMTXATTRS_UNSPECIFIED,
                       s->gtt, sizeof(s->gtt));
    for (i = 0; i < I830_GTT_ENTRIES; i++) {
        s->gtt[i] = le32_to_cpu(s->gtt[i]);
    }
    i830_gtt_flush(s);
    i830_runs_changed(s, -1);
    s->invalidate = true;
}

/* one translation for every requester: TCG asks for an index */
static int i830_gtt_attrs_to_index(IOMMUMemoryRegion *iommu, MemTxAttrs attrs)
{
    return 0;
}

static void i830_gtt_iommu_class_init(ObjectClass *klass, const void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(klass);

    imrc->translate = i830_gtt_translate;
    imrc->attrs_to_index = i830_gtt_attrs_to_index;
}

static const TypeInfo i830_gtt_iommu_info = {
    .name = TYPE_I830_GTT_IOMMU,
    .parent = TYPE_IOMMU_MEMORY_REGION,
    .class_init = i830_gtt_iommu_class_init,
};

/* ---- interrupts and vertical blank --------------------------------------- */

static void i830_update_irq(I830State *s)
{
    pci_set_irq(PCI_DEVICE(s), !!(R(IIR) & R(IER) & ~R(IMR)));
}

static void i830_gtt_sync(I830State *s);

static void i830_vblank(void *opaque)
{
    I830State *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    /* catch direct GTT writes even with no display refreshing */
    i830_gtt_sync(s);
    if (R(PIPEA_STAT) & PIPESTAT_VBL_EN) {
        R(PIPEA_STAT) |= PIPESTAT_VBL;
        R(IIR) |= IRQ_PIPEA_VBL & ~R(IMR);
    }
    if (R(PIPEB_STAT) & PIPESTAT_VBL_EN) {
        R(PIPEB_STAT) |= PIPESTAT_VBL;
        R(IIR) |= IRQ_PIPEB_VBL & ~R(IMR);
    }
    i830_update_irq(s);
    timer_mod(s->vbl_timer, now + NTSC_FRAME_NS);
}

static uint32_t i830_scanline(void)
{
    int64_t t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) % NTSC_FRAME_NS;

    return t * NTSC_LINES / NTSC_FRAME_NS;
}

/* ---- GPIO / I2C ---------------------------------------------------------- */

static uint32_t i830_gpio_read(I830State *s, int n)
{
    uint32_t v = s->regs[(GPIOA >> 2) + n] & 0x0f0f;
    int scl = (v & 2) ? !!(v & 8) : 1;
    int sda = (v & 0x200) ? !!(v & 0x800) : 1;

    if (n == 1) {                           /* GPIOB: the encoder's bus */
        sda &= s->bitbang.device_out;
    }
    return (v & ~0x1010) | (scl << 4) | (sda << 12);
}

static void i830_gpio_write(I830State *s, int n, uint32_t val)
{
    uint32_t *r = &s->regs[(GPIOA >> 2) + n];
    int scl, sda;

    /* bits 0, 2, 8, 10 are write enables for 1, 3, 9, 11 */
    if (val & 1) {
        *r = (*r & ~2) | (val & 2);
    }
    if (val & 4) {
        *r = (*r & ~8) | (val & 8);
    }
    if (val & 0x100) {
        *r = (*r & ~0x200) | (val & 0x200);
    }
    if (val & 0x400) {
        *r = (*r & ~0x800) | (val & 0x800);
    }
    if (n != 1) {
        return;
    }
    scl = (*r & 2) ? !!(*r & 8) : 1;
    sda = (*r & 0x200) ? !!(*r & 0x800) : 1;
    if (scl != s->gpio_scl[n]) {
        s->gpio_scl[n] = scl;
        bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SCL, scl);
    }
    if (sda != s->gpio_sda[n]) {
        s->gpio_sda[n] = sda;
        bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SDA, sda);
    }
}

/* ---- MMIO ---------------------------------------------------------------- */

static uint32_t i830_reg_read(I830State *s, hwaddr addr)
{
    uint32_t val;

    if (addr >= GTT_WINDOW && addr < GTT_WINDOW + I830_GTT_ENTRIES * 4) {
        return s->gtt[(addr - GTT_WINDOW) >> 2];
    }
    switch (addr) {
    case PIPEA_DSL:
    case PIPEB_DSL:
        val = i830_scanline();
        break;
    case PIPEA_CONF:
    case PIPEB_CONF:
        val = R(addr) & ~PIPECONF_STATE;
        if (val & PIPECONF_ENABLE) {
            val |= PIPECONF_STATE;
        }
        break;
    case GPIOA ... GPIOF:
        val = i830_gpio_read(s, (addr - GPIOA) >> 2);
        break;
    case PRB0_HEAD:
        val = (R(PRB0_HEAD) & ~0x1ffffc) | (R(PRB0_TAIL) & 0x1ffff8);
        break;
    case ISR:
        val = R(IIR);
        break;
    default:
        val = R(addr);
        break;
    }
    trace_msntv2_i830_read(addr, val);
    return val;
}

/* the write-1-to-clear bits of a register */
static uint32_t i830_reg_w1c(hwaddr addr)
{
    switch (addr) {
    case IIR:
        return 0xffffffff;
    case PIPEA_STAT:
    case PIPEB_STAT:
        return 0x0000ffff;
    }
    return 0;
}

static void i830_reg_write(I830State *s, hwaddr addr, uint32_t val);
static void i830_ring_run(I830State *s);

/*
 * The registers are 32 bits wide, but the BIOS's display code also uses
 * byte accesses (DSPACNTR's enable byte at 70183h, ADPA's DPMS byte at
 * 61101h), so narrower accesses are merged here: a write keeps the other
 * bytes, except write-1-to-clear bits, which it leaves alone.
 */
static uint64_t i830_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    unsigned shift = (addr & 3) * 8;

    return extract32(i830_reg_read(opaque, addr & ~3), shift, size * 8);
}

static void i830_mmio_write(void *opaque, hwaddr addr, uint64_t val64,
                            unsigned size)
{
    I830State *s = opaque;
    hwaddr reg = addr & ~3;
    unsigned shift = (addr & 3) * 8;
    uint32_t val = val64;

    if (size < 4) {
        uint32_t cur = reg >= GTT_WINDOW &&
                       reg < GTT_WINDOW + I830_GTT_ENTRIES * 4 ?
                       s->gtt[(reg - GTT_WINDOW) >> 2] : R(reg);

        cur &= ~i830_reg_w1c(reg);
        val = deposit32(cur, shift, size * 8, val);
    }
    i830_reg_write(s, reg, val);
}

static void i830_reg_write(I830State *s, hwaddr addr, uint32_t val)
{
    if (addr >= GTT_WINDOW && addr < GTT_WINDOW + I830_GTT_ENTRIES * 4) {
        i830_gtt_write(s, (addr - GTT_WINDOW) >> 2, val);
        return;
    }
    trace_msntv2_i830_write(addr, val);
    switch (addr) {
    case IIR:
        R(IIR) &= ~val;
        i830_update_irq(s);
        return;
    case IER:
    case IMR:
        R(addr) = val;
        i830_update_irq(s);
        return;
    case PIPEA_STAT:
    case PIPEB_STAT:
        /* status bits 15:0 are write-1-to-clear, enables 31:16 */
        R(addr) = (val & 0xffff0000) | (R(addr) & 0xffff & ~val);
        return;
    case PGTBL_CTL:
        R(addr) = val;
        i830_gtt_reload(s);
        return;
    case GPIOA ... GPIOF:
        i830_gpio_write(s, (addr - GPIOA) >> 2, val);
        return;
    case PRB0_TAIL:
        R(addr) = val;
        i830_ring_run(s);
        return;
    case PALETTE_A ... PALETTE_A + 0x3fc:
        s->palette[0][(addr - PALETTE_A) >> 2] = val;
        break;
    case PALETTE_B ... PALETTE_B + 0x3fc:
        s->palette[1][(addr - PALETTE_B) >> 2] = val;
        break;
    }
    R(addr) = val;
    s->invalidate = true;
}

/* ---- the command streamer (PRB0) and the 2D engine ----------------------- */

/*
 * Commands run when TAIL is written, all the way to it, so HEAD always
 * catches up at once. What the stock CE display driver (ddi_iceg) and the
 * BIOS's IEGD use: MI NOOP / FLUSH / WAIT_FOR_EVENT / USER_INTERRUPT,
 * STORE_DATA_INDEX (fences in the status page at HWS_PGA), LOAD_REGISTER_IMM,
 * DISPLAY_BUFFER_INFO (flips), batch buffers; the 2D blits COLOR_BLT,
 * SRC_COPY_BLT and their XY_ forms with any ROP3 at 8/16/32 bpp. 3D state
 * is skipped by its length; nothing 3D is drawn.
 */

#define MI_OP(cmd)              (((cmd) >> 23) & 0x3f)
#define MI_NOOP                 0x00
#define MI_USER_INTERRUPT       0x02
#define MI_BATCH_BUFFER_END     0x0a
#define MI_DISPLAY_BUFFER_INFO  0x14
#define MI_STORE_DATA_INDEX     0x21
#define MI_LOAD_REGISTER_IMM    0x22
#define MI_BATCH_BUFFER         0x30
#define MI_BATCH_BUFFER_START   0x31
#define IRQ_USER                (1u << 1)

#define BLT_OP(cmd)             (((cmd) >> 22) & 0x7f)
#define BLT_COLOR               0x40
#define BLT_SRC_COPY            0x43
#define BLT_XY_COLOR            0x50
#define BLT_XY_SRC_COPY         0x53
#define BLT_WRITE_ALPHA         (1u << 21)
#define BLT_WRITE_RGB           (1u << 20)

#define I830_BLT_MAX            4096        /* pixels on a side */
#define I830_CMD_MAX            64          /* dwords in one command */

/* copy between a buffer and graphics memory, through the GTT */
static void i830_gfx_rw(I830State *s, uint32_t gfx, void *buf, int len,
                        bool is_write)
{
    uint8_t *p = buf;

    while (len > 0) {
        bool valid;
        hwaddr pa = i830_gtt_lookup(s, gfx, &valid);
        int chunk = MIN(len, 4096 - (gfx & 0xfff));

        if (valid) {
            address_space_rw(&address_space_memory, pa,
                             MEMTXATTRS_UNSPECIFIED, p, chunk, is_write);
        } else if (!is_write) {
            memset(p, 0, chunk);
        }
        gfx += chunk;
        p += chunk;
        len -= chunk;
    }
}

static uint32_t i830_rop3(uint8_t rop, uint32_t pat, uint32_t src,
                          uint32_t dst)
{
    uint32_t r = 0;
    int i;

    switch (rop) {
    case 0xf0:
        return pat;
    case 0xcc:
        return src;
    case 0xaa:
        return dst;
    case 0x00:
        return 0;
    case 0xff:
        return ~0u;
    }
    for (i = 0; i < 8; i++) {
        if (rop & (1 << i)) {
            r |= (i & 4 ? pat : ~pat) & (i & 2 ? src : ~src) &
                 (i & 1 ? dst : ~dst);
        }
    }
    return r;
}

static uint32_t i830_ld(const uint8_t *p, int cpp)
{
    return cpp == 4 ? ldl_le_p(p) : cpp == 2 ? lduw_le_p(p) : *p;
}

static void i830_st(uint8_t *p, int cpp, uint32_t v)
{
    if (cpp == 4) {
        stl_le_p(p, v);
    } else if (cpp == 2) {
        stw_le_p(p, v);
    } else {
        *p = v;
    }
}

/*
 * One blit: w x h pixels to dst (graphics address of its top left), with
 * the pattern a solid color and, if src_pitch is set, a source copied
 * first so overlapping copies come out right.
 */
static void i830_blit(I830State *s, uint32_t cmd, uint32_t br13,
                      uint32_t dst, int w, int h, uint32_t color,
                      bool has_src, uint32_t src, int src_pitch)
{
    static const int cpp_of[4] = { 1, 2, 2, 4 };
    int cpp = cpp_of[(br13 >> 24) & 3];
    int dst_pitch = (int16_t)br13;
    uint8_t rop = br13 >> 16;
    bool need_dst = ((rop >> 1) ^ rop) & 0x55;
    uint32_t keep = 0;
    g_autofree uint8_t *sbuf = NULL;
    g_autofree uint8_t *row = NULL;
    int x, y;

    if (w <= 0 || h <= 0 || w > I830_BLT_MAX || h > I830_BLT_MAX) {
        return;
    }
    /* XY_ blits at 32 bpp say which channels they write */
    if (cpp == 4 && (BLT_OP(cmd) & 0x10)) {
        keep = (cmd & BLT_WRITE_ALPHA ? 0 : 0xff000000) |
               (cmd & BLT_WRITE_RGB ? 0 : 0x00ffffff);
        if (keep) {
            need_dst = true;
        }
    }
    if (has_src) {
        sbuf = g_malloc((size_t)w * h * cpp);
        for (y = 0; y < h; y++) {
            i830_gfx_rw(s, src + y * src_pitch, sbuf + (size_t)y * w * cpp,
                        w * cpp, false);
        }
    }
    row = g_malloc(w * cpp);
    for (y = 0; y < h; y++) {
        uint32_t line = dst + y * dst_pitch;

        if (need_dst) {
            i830_gfx_rw(s, line, row, w * cpp, false);
        }
        for (x = 0; x < w; x++) {
            uint32_t d = need_dst ? i830_ld(row + x * cpp, cpp) : 0;
            uint32_t sv = has_src ?
                i830_ld(sbuf + ((size_t)y * w + x) * cpp, cpp) : 0;
            uint32_t v = i830_rop3(rop, color, sv, d);

            i830_st(row + x * cpp, cpp, (v & ~keep) | (d & keep));
        }
        i830_gfx_rw(s, line, row, w * cpp, true);
    }
    s->invalidate = true;
}

static void i830_blt_cmd(I830State *s, const uint32_t *c)
{
    static const int cpp_of[4] = { 1, 2, 2, 4 };
    uint32_t br13 = c[1];
    int cpp = cpp_of[(br13 >> 24) & 3];
    int dst_pitch = (int16_t)br13;
    int x1, y1, x2, y2, sx, sy;

    switch (BLT_OP(c[0])) {
    case BLT_COLOR:
        i830_blit(s, c[0], br13, c[3], (c[2] & 0xffff) / cpp, c[2] >> 16,
                  c[4], false, 0, 0);
        break;
    case BLT_SRC_COPY:
        i830_blit(s, c[0], br13, c[3], (c[2] & 0xffff) / cpp, c[2] >> 16,
                  0, true, c[5], (int16_t)c[4]);
        break;
    case BLT_XY_COLOR:
        x1 = (int16_t)c[2];
        y1 = (int16_t)(c[2] >> 16);
        x2 = (int16_t)c[3];
        y2 = (int16_t)(c[3] >> 16);
        i830_blit(s, c[0], br13, c[4] + y1 * dst_pitch + x1 * cpp,
                  x2 - x1, y2 - y1, c[5], false, 0, 0);
        break;
    case BLT_XY_SRC_COPY:
        x1 = (int16_t)c[2];
        y1 = (int16_t)(c[2] >> 16);
        x2 = (int16_t)c[3];
        y2 = (int16_t)(c[3] >> 16);
        sx = (int16_t)c[5];
        sy = (int16_t)(c[5] >> 16);
        i830_blit(s, c[0], br13, c[4] + y1 * dst_pitch + x1 * cpp,
                  x2 - x1, y2 - y1, 0, true,
                  c[7] + sy * (int16_t)c[6] + sx * cpp, (int16_t)c[6]);
        break;
    default:
        trace_msntv2_i830_cmd_unimp(c[0]);
        break;
    }
}

/* dwords in the command starting with cmd */
static int i830_cmd_len(uint32_t cmd)
{
    int op;

    switch (cmd >> 29) {
    case 0:                                     /* MI */
        return MI_OP(cmd) < 0x10 ? 1 : (cmd & 0x3f) + 2;
    case 2:                                     /* 2D */
        return (cmd & 0xff) + 2;
    case 3:                                     /* 3D */
        op = (cmd >> 24) & 0x1f;
        if (op == 0x1d) {
            return (cmd & 0xff) + 2;
        }
        if (op == 0x1f) {                       /* 3DPRIMITIVE */
            return cmd & (1u << 23) ? 1 : (cmd & 0xffff) + 2;
        }
        return 1;
    }
    return 1;
}

typedef struct I830CmdStream {
    uint32_t base;          /* graphics address */
    uint32_t size;          /* bytes; 0 = no wrap (a batch) */
    uint32_t pos;
    uint32_t end;
} I830CmdStream;

static uint32_t i830_cmd_fetch(I830State *s, I830CmdStream *cs)
{
    uint32_t v;

    i830_gfx_rw(s, cs->base + cs->pos, &v, 4, false);
    cs->pos += 4;
    if (cs->size && cs->pos >= cs->size) {
        cs->pos = 0;
    }
    return le32_to_cpu(v);
}

static void i830_cmd_run(I830State *s, I830CmdStream *cs, int depth);

static void i830_mi_cmd(I830State *s, const uint32_t *c, int len, int depth)
{
    I830CmdStream batch;
    hwaddr hws;
    int i;

    switch (MI_OP(c[0])) {
    case MI_USER_INTERRUPT:
        R(IIR) |= IRQ_USER & ~R(IMR);
        i830_update_irq(s);
        break;
    case MI_DISPLAY_BUFFER_INFO:
        /* a flip: pitch in dword 1, the new base in dword 2 */
        if (len >= 3) {
            hwaddr plane = c[0] & (1u << 20) ? DSPB_BASE : DSPA_BASE;

            R(plane) = c[2] & ~0xfu;
            s->invalidate = true;
        }
        break;
    case MI_STORE_DATA_INDEX:
        if (len >= 3) {
            uint32_t le = cpu_to_le32(c[2]);

            hws = (R(HWS_PGA) & 0xfffff000) + (c[1] & 0xffc);
            address_space_write(&address_space_memory, hws,
                                MEMTXATTRS_UNSPECIFIED, &le, 4);
        }
        break;
    case MI_LOAD_REGISTER_IMM:
        for (i = 1; i + 1 < len; i += 2) {
            i830_reg_write(s, c[i] & 0x7fffc, c[i + 1]);
        }
        break;
    case MI_BATCH_BUFFER:                       /* start, end (inclusive) */
    case MI_BATCH_BUFFER_START:                 /* start; ends at BB_END */
        if (depth > 0 || len < 2) {
            break;
        }
        batch.base = c[1] & ~7u;
        batch.size = 0;
        batch.pos = 0;
        batch.end = MI_OP(c[0]) == MI_BATCH_BUFFER && len >= 3 ?
                    (c[2] & ~3u) - batch.base + 4 : 1 * MiB;
        i830_cmd_run(s, &batch, depth + 1);
        break;
    }
}

static void i830_cmd_run(I830State *s, I830CmdStream *cs, int depth)
{
    uint32_t c[I830_CMD_MAX];
    int budget = 1 * MiB / 4;

    while (cs->pos != cs->end && budget-- > 0) {
        int len, i;

        c[0] = i830_cmd_fetch(s, cs);
        len = i830_cmd_len(c[0]);
        for (i = 1; i < len; i++) {
            uint32_t v = i830_cmd_fetch(s, cs);

            if (i < I830_CMD_MAX) {
                c[i] = v;
            }
        }
        len = MIN(len, I830_CMD_MAX);
        if (c[0] >> 29 == 0) {
            if (depth && MI_OP(c[0]) == MI_BATCH_BUFFER_END) {
                return;
            }
            i830_mi_cmd(s, c, len, depth);
        } else if (c[0] >> 29 == 2) {
            i830_blt_cmd(s, c);
        }
    }
}

/* TAIL moved: run the ring up to it */
static void i830_ring_run(I830State *s)
{
    I830CmdStream ring;
    uint32_t head = R(PRB0_HEAD);

    /* a LOAD_REGISTER_IMM to TAIL from the ring itself is not followed */
    if (s->ring_busy) {
        return;
    }
    s->ring_busy = true;
    if (R(PRB0_CTL) & 1) {
        ring.base = R(PRB0_START) & 0xfffff000;
        ring.size = ((((R(PRB0_CTL) >> 12) & 0x1ff) + 1) * 4096);
        ring.pos = (head & 0x1ffffc) % ring.size;
        ring.end = (R(PRB0_TAIL) & 0x1ffff8) % ring.size;
        i830_cmd_run(s, &ring, 0);
    }
    R(PRB0_HEAD) = (head & ~0x1ffffc) | (R(PRB0_TAIL) & 0x1ffff8);
    s->ring_busy = false;
}

static const MemoryRegionOps i830_mmio_ops = {
    .read = i830_mmio_read,
    .write = i830_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .valid.unaligned = false,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- scanout ------------------------------------------------------------- */

static uint32_t i830_pixel(I830State *s, const uint8_t *p, int fmt, int pal)
{
    uint32_t v;

    switch (fmt) {
    case 0x2:                               /* 8 bpp, palette */
        return s->palette[pal][*p] & 0xffffff;
    case 0x4:                               /* x1r5g5b5 */
        v = lduw_le_p(p);
        return rgb_to_pixel32((v >> 7) & 0xf8, (v >> 2) & 0xf8,
                              (v << 3) & 0xf8);
    case 0x5:                               /* r5g6b5 */
        v = lduw_le_p(p);
        return rgb_to_pixel32((v >> 8) & 0xf8, (v >> 3) & 0xfc,
                              (v << 3) & 0xf8);
    default:                                /* x8r8g8b8 */
        return ldl_le_p(p) & 0xffffff;
    }
}

static void i830_draw_cursor(I830State *s, DisplaySurface *surf, int pipe)
{
    uint32_t cntr = R(CURA_CNTR), pos = R(CURA_POS);
    uint32_t base = R(CURA_BASE);
    int x, y, cx, cy;
    uint32_t argb[64 * 64];

    if ((cntr & CUR_MODE_MASK) != CUR_MODE_MASK ||
        !!(cntr & CUR_PIPE_B) != pipe) {
        return;                     /* only the 64x64 ARGB mode for now */
    }
    cx = pos & 0x7ff;
    if (pos & 0x8000) {
        cx = -cx;
    }
    cy = (pos >> 16) & 0x7ff;
    if (pos & 0x80000000) {
        cy = -cy;
    }
    address_space_read(&address_space_memory, base, MEMTXATTRS_UNSPECIFIED,
                       argb, sizeof(argb));
    for (y = 0; y < 64; y++) {
        int sy = cy + y;
        uint32_t *row;

        if (sy < 0 || sy >= s->height) {
            continue;
        }
        row = (uint32_t *)((uint8_t *)surface_data(surf) +
                           sy * surface_stride(surf));
        for (x = 0; x < 64; x++) {
            int sx = cx + x;
            uint32_t c = le32_to_cpu(argb[y * 64 + x]);
            uint32_t a = c >> 24, d;

            if (sx < 0 || sx >= s->width || !a) {
                continue;
            }
            d = row[sx];
            row[sx] = ((((c >> 16 & 0xff) * a + (d >> 16 & 0xff) * (255 - a)) /
                        255) << 16) |
                      ((((c >> 8 & 0xff) * a + (d >> 8 & 0xff) * (255 - a)) /
                        255) << 8) |
                      (((c & 0xff) * a + (d & 0xff) * (255 - a)) / 255);
        }
    }
}

static bool i830_update_display(void *opaque)
{
    I830State *s = opaque;
    uint32_t cntr, base, stride, src;
    int pipe, fmt, bpp, w, h, x, y;
    DisplaySurface *surf;
    uint8_t *line;

    i830_gtt_sync(s);
    if (R(DSPA_CNTR) & DISP_ENABLE) {
        cntr = R(DSPA_CNTR);
        base = R(DSPA_BASE);
        stride = R(DSPA_STRIDE);
    } else if (R(DSPB_CNTR) & DISP_ENABLE) {
        cntr = R(DSPB_CNTR);
        base = R(DSPB_BASE);
        stride = R(DSPB_STRIDE);
    } else {
        cntr = 0;
        base = stride = 0;
    }
    pipe = !!(cntr & DISP_PIPE_B);
    src = R(pipe ? PIPEB_SRC : PIPEA_SRC);
    w = ((src >> 16) & 0xfff) + 1;
    h = (src & 0xfff) + 1;
    if (!cntr || w < 16 || h < 16 || w > 2048 || h > 2048) {
        w = 640;
        h = 480;
    }
    if (w != s->width || h != s->height) {
        s->width = w;
        s->height = h;
        qemu_console_resize(s->con, w, h);
    }
    surf = qemu_console_surface(s->con);
    if (surface_bits_per_pixel(surf) != 32) {
        return true;
    }
    if (!cntr) {
        memset(surface_data(surf), 0, surface_stride(surf) * h);
        qemu_console_update(s->con, 0, 0, w, h);
        return true;
    }

    fmt = (cntr >> DISP_FMT_SHIFT) & 0xf;
    bpp = fmt == 0x2 ? 1 : (fmt == 0x4 || fmt == 0x5) ? 2 : 4;
    line = g_malloc(w * bpp);
    for (y = 0; y < h; y++) {
        uint32_t *d = (uint32_t *)((uint8_t *)surface_data(surf) +
                                   y * surface_stride(surf));
        uint64_t gfx = base + (uint64_t)y * stride;
        int done = 0;

        /* the line may span several GTT pages */
        while (done < w * bpp) {
            bool valid;
            hwaddr pa = i830_gtt_lookup(s, gfx + done, &valid);
            int chunk = MIN(w * bpp - done, 4096 - ((gfx + done) & 0xfff));

            if (valid) {
                address_space_read(&address_space_memory, pa,
                                   MEMTXATTRS_UNSPECIFIED, line + done,
                                   chunk);
            } else {
                memset(line + done, 0, chunk);
            }
            done += chunk;
        }
        for (x = 0; x < w; x++) {
            d[x] = i830_pixel(s, line + x * bpp, fmt, pipe);
        }
    }
    g_free(line);
    i830_draw_cursor(s, surf, pipe);
    qemu_console_update(s->con, 0, 0, w, h);
    return true;
}

static void i830_invalidate_display(void *opaque)
{
    MSNTV2_I830(opaque)->invalidate = true;
}

static const GraphicHwOps i830_gfx_ops = {
    .invalidate = i830_invalidate_display,
    .gfx_update = i830_update_display,
};

/* ---- device -------------------------------------------------------------- */

static void i830_reset(DeviceState *dev)
{
    I830State *s = MSNTV2_I830(dev);
    int i;

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->gtt, 0, sizeof(s->gtt));
    memset(s->palette, 0, sizeof(s->palette));
    timer_del(s->run_timer);
    i830_runs_drop(s);
    memset(s->hits, 0, sizeof(s->hits));
    for (i = 0; i < 6; i++) {
        s->gpio_scl[i] = s->gpio_sda[i] = 1;
    }
    i830_gtt_flush(s);
    timer_mod(s->vbl_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NTSC_FRAME_NS);
}

static void i830_realize(PCIDevice *d, Error **errp)
{
    I830State *s = MSNTV2_I830(d);

    pci_config_set_interrupt_pin(d->config, 1);

    memory_region_init(&s->aperture, OBJECT(d), "i830-aperture",
                       I830_GMADR_SIZE);
    memory_region_init_iommu(&s->gmadr, sizeof(s->gmadr), TYPE_I830_GTT_IOMMU,
                             OBJECT(d), "i830-gmadr", I830_GMADR_SIZE);
    memory_region_add_subregion(&s->aperture, 0, MEMORY_REGION(&s->gmadr));
    pci_register_bar(d, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_PREFETCH, &s->aperture);
    s->run_timer = timer_new_ms(QEMU_CLOCK_REALTIME, i830_runs_rebuild, s);
    memory_region_init_io(&s->mmadr, OBJECT(d), &i830_mmio_ops, s,
                          "i830-mmadr", I830_MMADR_SIZE);
    pci_register_bar(d, 1, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmadr);

    s->i2c = i2c_init_bus(DEVICE(d), "i830-gpiob");
    bitbang_i2c_init(&s->bitbang, s->i2c);
    i2c_slave_create_simple(s->i2c, TYPE_MSNTV2_CX25873, 0x88 >> 1);

    s->vbl_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, i830_vblank, s);
    s->con = qemu_graphic_console_create(DEVICE(d), 0, &i830_gfx_ops, s);
    s->width = 640;
    s->height = 480;
    qemu_console_resize(s->con, s->width, s->height);
}

static void i830_exit(PCIDevice *d)
{
    I830State *s = MSNTV2_I830(d);

    timer_free(s->vbl_timer);
    timer_free(s->run_timer);
    i830_runs_drop(s);
    qemu_graphic_console_close(s->con);
}

static int i830_post_load(void *opaque, int version_id)
{
    I830State *s = opaque;

    i830_gtt_flush(s);
    i830_runs_changed(s, -1);
    s->invalidate = true;
    return 0;
}

static const VMStateDescription vmstate_i830 = {
    .name = "msntv2-i830",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = i830_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, I830State),
        VMSTATE_UINT32_ARRAY(regs, I830State, I830_MMADR_SIZE / 4),
        VMSTATE_UINT32_ARRAY(gtt, I830State, I830_GTT_ENTRIES),
        VMSTATE_UINT32_2DARRAY(palette, I830State, 2, 256),
        VMSTATE_TIMER_PTR(vbl_timer, I830State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property i830_props[] = {
    DEFINE_PROP_LINK("ram", I830State, ram, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void i830_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    device_class_set_props(dc, i830_props);

    k->realize = i830_realize;
    k->exit = i830_exit;
    k->vendor_id = PCI_VENDOR_ID_INTEL;
    k->device_id = 0x3577;
    k->revision = 0x04;
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    k->subsystem_vendor_id = PCI_VENDOR_ID_INTEL;
    k->subsystem_id = 0x3577;
    dc->desc = "Intel 82830M integrated graphics (MSN TV 2)";
    dc->vmsd = &vmstate_i830;
    device_class_set_legacy_reset(dc, i830_reset);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    dc->user_creatable = false;
}

static const TypeInfo i830_info = {
    .name          = TYPE_MSNTV2_I830,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(I830State),
    .class_init    = i830_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

/* ---- CX25873 ------------------------------------------------------------- */

static int cx25873_event(I2CSlave *i2c, enum i2c_event event)
{
    CX25873State *s = MSNTV2_CX25873(i2c);

    if (event == I2C_START_SEND) {
        s->have_index = false;
    }
    return 0;
}

static int cx25873_send(I2CSlave *i2c, uint8_t data)
{
    CX25873State *s = MSNTV2_CX25873(i2c);

    if (!s->have_index) {
        s->index = data;
        s->have_index = true;
        return 0;
    }
    trace_msntv2_cx25873_write(s->index, data);
    if (s->index != 0x00) {
        s->regs[s->index] = data;
    }
    s->index++;
    return 0;
}

static uint8_t cx25873_recv(I2CSlave *i2c)
{
    CX25873State *s = MSNTV2_CX25873(i2c);
    uint8_t val = s->index == 0x00 ? s->id : s->regs[s->index];

    trace_msntv2_cx25873_read(s->index, val);
    s->index++;
    return val;
}

static void cx25873_reset(DeviceState *dev)
{
    CX25873State *s = MSNTV2_CX25873(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->index = 0;
    s->have_index = false;
}

static const VMStateDescription vmstate_cx25873 = {
    .name = "msntv2-cx25873",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, CX25873State),
        VMSTATE_UINT8_ARRAY(regs, CX25873State, 256),
        VMSTATE_UINT8(index, CX25873State),
        VMSTATE_BOOL(have_index, CX25873State),
        VMSTATE_END_OF_LIST()
    }
};

static const Property cx25873_props[] = {
    DEFINE_PROP_UINT8("id", CX25873State, id, 0xa2),
};

static void cx25873_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = cx25873_event;
    k->send = cx25873_send;
    k->recv = cx25873_recv;
    dc->vmsd = &vmstate_cx25873;
    dc->desc = "Conexant CX25873 TV encoder (MSN TV 2)";
    device_class_set_legacy_reset(dc, cx25873_reset);
    device_class_set_props(dc, cx25873_props);
}

static const TypeInfo cx25873_info = {
    .name          = TYPE_MSNTV2_CX25873,
    .parent        = TYPE_I2C_SLAVE,
    .instance_size = sizeof(CX25873State),
    .class_init    = cx25873_class_init,
};

static void i830_register_types(void)
{
    type_register_static(&i830_gtt_iommu_info);
    type_register_static(&i830_info);
    type_register_static(&cx25873_info);
}

type_init(i830_register_types)
