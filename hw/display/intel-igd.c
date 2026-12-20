/*
 * Intel GMA integrated graphics (Gen4 / i965 class)
 *
 * intel-gme965 models the Mobile 965 Express (GME965, 8086:2a12) graphics
 * function closely enough for the Linux i915 driver of the 2.6.3x era to
 * run it natively with kernel mode setting:
 *
 *  - BAR0: the register file, with the 512K GTT in its upper half
 *  - BAR2: the 256M graphics aperture, translated through the GTT and the
 *    fence registers (X/Y tiling) on every access
 *  - BAR4: the MMIO index/data I/O window
 *  - stolen memory, which doubles as the VGA/VBE framebuffer: a VGA BIOS
 *    with a VBT appended is supplied as the option ROM
 *  - two pipes with planes and cursors, LVDS (with EDID on GPIOC) and the
 *    integrated TV encoder as separate consoles (heads 0 and 1), CRT
 *    reported absent
 *  - interrupts (IIR/IER/IMR, pipe status, vblank, MSI), the hardware status
 *    page and the ring with the MI and BLT commands; see intel-igd-cs.c
 *
 * The 3D pipeline is not emulated, except for the RENDER composites X's
 * intel driver does with it (intel-igd-render.c); other 3D commands are
 * parsed, skipped and logged (-d unimp) the first time each one is seen.
 *
 * intel-gma3600 is a VGA/VBE-only model with the GMA 3600 identity for
 * guests that drive that part through VESA.
 *
 * intel-gme965-hb gives the guest the GME965 host bridge identity that
 * intel-agp binds to, and mirrors the graphics control register (GGC,
 * where the stolen memory size lives) into whatever host bridge sits at
 * 00:00.0, which is where i915 reads it from.
 *
 * Copyright (c) 2026
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/datadir.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci.h"
#include "hw/pci/msi.h"
#include "hw/i2c/i2c.h"
#include "hw/core/boards.h"
#include "hw/display/edid.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "qemu/main-loop.h"
#include "qemu/bitmap.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "intel-igd.h"
#include "intel-igd-regs.h"
#include "trace.h"

#define IGD_VBLANK_NS           (NANOSECONDS_PER_SECOND / 60)

static bool igd_native(IntelIGDState *s)
{
    return INTEL_IGD_GET_CLASS(s)->native;
}

/*
 * Memory
 */

bool igd_phys_rw(IntelIGDState *s, uint64_t paddr, void *buf, uint32_t len,
                 bool is_write)
{
    uint64_t vsize = s->vga.vram_size;

    if (paddr >= s->bsm && paddr - s->bsm < vsize &&
        len <= vsize - (paddr - s->bsm)) {
        uint64_t off = paddr - s->bsm;

        if (is_write) {
            memcpy(s->vga.vram_ptr + off, buf, len);
            memory_region_set_dirty(&s->vga.vram, off, len);
        } else {
            memcpy(buf, s->vga.vram_ptr + off, len);
        }
        return true;
    }
    return pci_dma_rw(PCI_DEVICE(s), paddr, buf, len,
                      is_write ? DMA_DIRECTION_FROM_DEVICE
                               : DMA_DIRECTION_TO_DEVICE,
                      MEMTXATTRS_UNSPECIFIED) == MEMTX_OK;
}

static uint64_t igd_pte_addr(uint32_t pte)
{
    return (pte & 0xfffff000) | ((uint64_t)(pte & 0xf0) << 28);
}

static uint32_t igd_make_pte(uint64_t addr)
{
    return (addr & 0xfffff000) | ((addr >> 28) & 0xf0) | 1;
}

bool igd_gtt_rw(IntelIGDState *s, uint32_t gaddr, void *buf, uint32_t len,
                bool is_write)
{
    uint8_t *p = buf;
    bool ok = true;

    while (len) {
        uint32_t idx = (gaddr >> 12) & (IGD_GTT_ENTRIES - 1);
        uint32_t chunk = MIN(len, 4096 - (gaddr & 0xfff));
        uint32_t pte = s->gtt[idx];

        if (pte & 1) {
            if (!igd_phys_rw(s, igd_pte_addr(pte) | (gaddr & 0xfff), p, chunk,
                             is_write)) {
                ok = false;
            }
        } else {
            trace_intel_igd_gtt_fault(gaddr, is_write);
            if (!is_write) {
                memset(p, 0, chunk);
            }
            ok = false;
        }
        gaddr += chunk;
        p += chunk;
        len -= chunk;
    }
    return ok;
}

/* byte offset of pixel row y, byte column x in an X-tiled or linear surface */
uint32_t igd_surf_offset(const IntelIGDSurf *sf, uint32_t x, uint32_t y)
{
    if (!sf->tiled) {
        return sf->base + y * sf->pitch + x;
    }
    return sf->base + (y / 8) * (sf->pitch * 8) + (x / 512) * 4096 +
           (y % 8) * 512 + (x % 512);
}

/* read or write bytes [x, x + bytes) of row y */
void igd_surf_rw_row(IntelIGDState *s, const IntelIGDSurf *sf,
                     uint32_t x, uint32_t y, uint8_t *buf, uint32_t bytes,
                     bool is_write)
{
    if (!sf->tiled) {
        igd_gtt_rw(s, igd_surf_offset(sf, x, y), buf, bytes, is_write);
        return;
    }
    while (bytes) {
        uint32_t chunk = MIN(bytes, 512 - (x % 512));

        igd_gtt_rw(s, igd_surf_offset(sf, x, y), buf, chunk, is_write);
        x += chunk;
        buf += chunk;
        bytes -= chunk;
    }
}

/*
 * The first stolen_pages of the aperture are what the BIOS mapped onto
 * stolen memory.  While the GTT still maps them that way and no fence
 * covers them, map the VGA RAM there directly instead of trapping: that is
 * the VBE linear framebuffer.
 */
static void igd_update_stolen_alias(IntelIGDState *s)
{
    uint32_t i;
    bool identity = true;
    uint64_t end = (uint64_t)s->stolen_pages * 4096;

    if (!igd_native(s)) {
        return;
    }
    for (i = 0; i < s->stolen_pages && identity; i++) {
        identity = s->gtt[i] == igd_make_pte(s->bsm + i * 4096ULL);
    }
    for (i = 0; i < IGD_NUM_FENCES && identity; i++) {
        uint32_t lo = igd_reg(s, FENCE_REG_965_0 + i * 8);

        if ((lo & I965_FENCE_VALID) && (lo & 0xfffff000) < end) {
            identity = false;
        }
    }
    memory_region_set_enabled(&s->stolen_alias, identity);
}

/* fence detiling of a CPU access through the aperture */
static uint32_t igd_fence_xlate(IntelIGDState *s, uint32_t off)
{
    int i;

    for (i = 0; i < IGD_NUM_FENCES; i++) {
        uint32_t lo = igd_reg(s, FENCE_REG_965_0 + i * 8);
        uint32_t hi = igd_reg(s, FENCE_REG_965_0 + i * 8 + 4);
        uint32_t start = lo & 0xfffff000;
        uint32_t end = (hi & 0xfffff000) + 4096;
        uint32_t pitch, rel, x, y;

        if (!(lo & I965_FENCE_VALID) || off < start || off >= end) {
            continue;
        }
        pitch = (((lo >> I965_FENCE_PITCH_SHIFT) & 0x3ff) + 1) * 128;
        rel = off - start;
        y = rel / pitch;
        x = rel % pitch;
        if (lo & I965_FENCE_TILING_Y) {
            return start + (y / 32) * (pitch * 32) + (x / 128) * 4096 +
                   ((x % 128) / 16) * 512 + (y % 32) * 16 + (x % 16);
        }
        return start + (y / 8) * (pitch * 8) + (x / 512) * 4096 +
               (y % 8) * 512 + (x % 512);
    }
    return off;
}

/*
 * Untiled aperture pages that map guest RAM get a direct mapping of that
 * page, so CPU access through the aperture (the fbcon framebuffer, GTT
 * mmaps and pwrites of untiled objects) runs at RAM speed.  A page is
 * mapped the first time it traps (with the ones after it); mapped pages
 * whose GTT entry or fence changed are remapped together at the driver's
 * posting read of the GTT (or soon after, from a bottom half), so a run
 * of PTE updates costs one memory transaction; until then the old
 * mapping stays, which a driver that waits for its posting read never
 * notices.
 */
#define IGD_MAP_AHEAD           32
#define IGD_MAP_PAGES_MIN       (4 * IGD_MAP_AHEAD)

/*
 * The mappings come from a pool of at most map-pages regions, reused
 * oldest first.  Every memory transaction renders the whole aperture at a
 * cost that grows with the square of its subregions, so an unbounded set
 * (one for each page X ever touched) ends up stalling the machine for a
 * second at a time.
 */
static MemoryRegion *igd_map_take(IntelIGDState *s, uint32_t page,
                                  MemoryRegionSection *sec)
{
    uint32_t slot = s->ap_pool_next;
    MemoryRegion *mr = s->ap_pool[slot];

    if (!mr) {
        mr = g_new0(MemoryRegion, 1);
        memory_region_init_alias(mr, OBJECT(s), "intel-igd.gtt-page",
                                 sec->mr, sec->offset_within_region, 4096);
        memory_region_add_subregion_overlap(&s->aperture, page * 4096ULL,
                                            mr, 1);
        s->ap_pool[slot] = mr;
    } else {
        if (mr->alias != sec->mr) {
            return NULL;
        }
        s->ap_map[s->ap_pool_page[slot]] = NULL;
        memory_region_set_alias_offset(mr, sec->offset_within_region);
        memory_region_set_address(mr, page * 4096ULL);
        memory_region_set_enabled(mr, true);
    }
    s->ap_pool_page[slot] = page;
    s->ap_map[page] = mr;
    s->ap_pool_next = (slot + 1) % s->map_pages;
    return mr;
}

static bool igd_fenced(IntelIGDState *s, uint32_t page)
{
    uint32_t off = page * 4096;
    int i;

    for (i = 0; i < IGD_NUM_FENCES; i++) {
        uint32_t lo = igd_reg(s, FENCE_REG_965_0 + i * 8);
        uint32_t hi = igd_reg(s, FENCE_REG_965_0 + i * 8 + 4);

        if ((lo & I965_FENCE_VALID) && off >= (lo & 0xfffff000) &&
            off <= (hi & 0xfffff000)) {
            return true;
        }
    }
    return false;
}

static bool igd_map_page(IntelIGDState *s, uint32_t page)
{
    MemoryRegionSection sec;
    MemoryRegion *mr;
    uint32_t pte = s->gtt[page];
    uint64_t phys = igd_pte_addr(pte);
    bool ok = false;

    if (page < s->stolen_pages || page >= s->aperture_pages ||
        !(pte & 1) || (phys >= s->bsm && phys - s->bsm < s->vga.vram_size) ||
        igd_fenced(s, page)) {
        return false;
    }
    if (s->ap_map[page] && memory_region_is_mapped(s->ap_map[page]) &&
        s->ap_map[page]->enabled) {
        return false;           /* mapped, but still trapping: stale */
    }
    sec = memory_region_find(get_system_memory(), phys, 4096);
    if (!sec.mr) {
        return false;
    }
    if (memory_region_is_ram(sec.mr) && !memory_region_is_rom(sec.mr) &&
        int128_get64(sec.size) == 4096) {
        mr = s->ap_map[page];
        if (!mr) {
            ok = igd_map_take(s, page, &sec) != NULL;
        } else if (mr->alias == sec.mr) {
            memory_region_set_alias_offset(mr, sec.offset_within_region);
            memory_region_set_enabled(mr, true);
            ok = true;
        }
    }
    memory_region_unref(sec.mr);
    return ok;
}

static void igd_map_flush(IntelIGDState *s)
{
    uint32_t page;

    uint32_t n = 0;
    int64_t t0;

    if (!s->ap_unmap_pending) {
        return;
    }
    t0 = get_clock();
    s->ap_unmap_pending = false;
    memory_region_transaction_begin();
    for (page = find_first_bit(s->ap_unmap, s->aperture_pages);
         page < s->aperture_pages;
         page = find_next_bit(s->ap_unmap, s->aperture_pages, page + 1)) {
        clear_bit(page, s->ap_unmap);
        /* only retarget: fresh pages map when first touched */
        if (s->ap_map[page] && s->ap_map[page]->enabled) {
            memory_region_set_enabled(s->ap_map[page], false);
            igd_map_page(s, page);
            n++;
        }
    }
    memory_region_transaction_commit();
    if (n) {
        trace_intel_igd_map_flush(n, (get_clock() - t0) / SCALE_US);
    }
}

static void igd_map_flush_bh(void *opaque)
{
    igd_map_flush(opaque);
}

/* a page's translation changed: remap it at the next flush */
static void igd_unmap_page(IntelIGDState *s, uint32_t page, bool now)
{
    if (!s->ap_map || page >= s->aperture_pages || page < s->stolen_pages) {
        return;
    }
    set_bit(page, s->ap_unmap);
    s->ap_unmap_pending = true;
    if (now) {
        igd_map_flush(s);
    } else {
        qemu_bh_schedule(s->ap_flush_bh);
    }
}

static void igd_unmap_all(IntelIGDState *s)
{
    uint32_t page;

    memory_region_transaction_begin();
    for (page = 0; page < s->aperture_pages; page++) {
        if (s->ap_map[page] && s->ap_map[page]->enabled) {
            memory_region_set_enabled(s->ap_map[page], false);
        }
    }
    bitmap_zero(s->ap_unmap, s->aperture_pages);
    s->ap_unmap_pending = false;
    memory_region_transaction_commit();
}

/* a trapped access to an untiled RAM page: map it and the ones after it */
static void igd_map_around(IntelIGDState *s, hwaddr addr)
{
    uint32_t page = addr >> 12, end;
    int64_t t0 = get_clock();

    igd_map_flush(s);
    if (!igd_native(s) || !s->ap_map) {
        return;
    }
    end = MIN(page + IGD_MAP_AHEAD, s->aperture_pages);
    memory_region_transaction_begin();
    for (; page < end; page++) {
        if (!igd_map_page(s, page) && page != (addr >> 12)) {
            break;
        }
    }
    memory_region_transaction_commit();
    trace_intel_igd_map(addr >> 12, page - (addr >> 12),
                        (get_clock() - t0) / SCALE_US);
}

static uint64_t igd_aperture_read(void *opaque, hwaddr addr, unsigned size)
{
    IntelIGDState *s = opaque;
    uint64_t val = 0;

    igd_map_around(s, addr);

    igd_gtt_rw(s, igd_fence_xlate(s, addr), &val, size, false);
    return le64_to_cpu(val);
}

static void igd_aperture_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    IntelIGDState *s = opaque;

    igd_map_around(s, addr);
    val = cpu_to_le64(val);
    igd_gtt_rw(s, igd_fence_xlate(s, addr), &val, size, true);
}

static const MemoryRegionOps igd_aperture_ops = {
    .read = igd_aperture_read,
    .write = igd_aperture_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    /* split so that a tile row (16 bytes for Y) is never straddled */
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/*
 * Interrupts
 */

static void igd_update_irq(IntelIGDState *s)
{
    PCIDevice *d = PCI_DEVICE(s);
    bool level = (igd_reg(s, IIR) & igd_reg(s, IER)) != 0;

    if (msi_enabled(d)) {
        if (level && !s->irq_level) {
            msi_notify(d, 0);
        }
    } else {
        pci_set_irq(d, level);
    }
    s->irq_level = level;
}

/* drive an ISR bit; a rising edge latches into IIR unless masked */
static void igd_set_isr(IntelIGDState *s, uint32_t bit, bool level)
{
    bool was = s->isr_level & bit;

    if (level) {
        s->isr_level |= bit;
        if (!was && !(igd_reg(s, IMR) & bit)) {
            igd_reg_set(s, IIR, igd_reg(s, IIR) | bit);
        }
    } else {
        s->isr_level &= ~bit;
    }
    igd_update_irq(s);
}

void igd_raise_user_interrupt(IntelIGDState *s)
{
    igd_set_isr(s, I915_USER_INTERRUPT, true);
    igd_set_isr(s, I915_USER_INTERRUPT, false);
}

static void igd_update_pipe_event(IntelIGDState *s, int pipe)
{
    uint32_t stat = igd_reg(s, PIPE_REG(pipe, PIPEASTAT));
    bool level = (stat & (stat >> 16) & 0x7fff) != 0;

    igd_set_isr(s, pipe ? I915_DISPLAY_PIPE_B_EVENT
                        : I915_DISPLAY_PIPE_A_EVENT, level);
}

/*
 * Display timing: every enabled pipe runs at 60Hz from the moment it was
 * enabled; the frame counter, scanline and vblank events derive from that.
 */

static bool igd_pipe_enabled(IntelIGDState *s, int pipe)
{
    return igd_reg(s, PIPE_REG(pipe, PIPEACONF)) & PIPECONF_ENABLE;
}

static uint32_t igd_pipe_frame(IntelIGDState *s, int pipe)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!igd_pipe_enabled(s, pipe)) {
        return 0;
    }
    return (now - s->pipe_epoch[pipe]) / IGD_VBLANK_NS;
}

static uint32_t igd_pipe_scanline(IntelIGDState *s, int pipe)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t vtotal = (igd_reg(s, PIPE_TIMING(pipe, VTOTAL_A)) >> 16) + 1;

    if (!igd_pipe_enabled(s, pipe)) {
        return 0;
    }
    return ((now - s->pipe_epoch[pipe]) % IGD_VBLANK_NS) * vtotal /
           IGD_VBLANK_NS;
}

static void igd_schedule_vblank(IntelIGDState *s)
{
    int64_t next = INT64_MAX;
    int p;

    for (p = 0; p < IGD_NUM_PIPES; p++) {
        if (igd_pipe_enabled(s, p)) {
            next = MIN(next, s->pipe_epoch[p] +
                       (int64_t)(s->pipe_frame[p] + 1) * IGD_VBLANK_NS);
        }
    }
    if (next == INT64_MAX) {
        timer_del(s->vblank_timer);
    } else {
        timer_mod(s->vblank_timer, next);
    }
}

static void igd_vblank(void *opaque)
{
    IntelIGDState *s = opaque;
    int p;

    for (p = 0; p < IGD_NUM_PIPES; p++) {
        uint32_t f = igd_pipe_frame(s, p);
        uint32_t stat;

        if (!igd_pipe_enabled(s, p) || f == s->pipe_frame[p]) {
            continue;
        }
        s->pipe_frame[p] = f;

        if (s->flip_pending[p]) {
            igd_reg_set(s, PLANE_REG(p, DSPASURF), s->flip_base[p]);
            s->flip_pending[p] = false;
            igd_set_isr(s, p ? I915_DISPLAY_PLANE_B_FLIP_PENDING
                             : I915_DISPLAY_PLANE_A_FLIP_PENDING, false);
        }
        stat = igd_reg(s, PIPE_REG(p, PIPEASTAT));
        igd_reg_set(s, PIPE_REG(p, PIPEASTAT),
                    stat | PIPE_VBLANK_STATUS | PIPE_START_VBLANK_STATUS);
        igd_update_pipe_event(s, p);
    }
    igd_schedule_vblank(s);
}

void igd_queue_flip(IntelIGDState *s, int plane, uint32_t pitch,
                    uint32_t base)
{
    plane &= 1;
    igd_reg_set(s, PLANE_REG(plane, DSPASTRIDE), pitch & ~0x3f);
    s->flip_base[plane] = base & 0xfffff000;
    s->flip_pending[plane] = true;
    igd_set_isr(s, plane ? I915_DISPLAY_PLANE_B_FLIP_PENDING
                         : I915_DISPLAY_PLANE_A_FLIP_PENDING, true);
    if (!igd_pipe_enabled(s, plane)) {
        /* nothing will scan it out: complete at once */
        igd_reg_set(s, PLANE_REG(plane, DSPASURF), s->flip_base[plane]);
        s->flip_pending[plane] = false;
        igd_set_isr(s, plane ? I915_DISPLAY_PLANE_B_FLIP_PENDING
                             : I915_DISPLAY_PLANE_A_FLIP_PENDING, false);
    }
}

/*
 * GPIO pins, bit-banged DDC
 */

static uint32_t igd_gpio_read(IntelIGDState *s, int n)
{
    IntelIGDGpio *g = &s->gpio[n];
    bool clk = g->clk_out ? g->clk_val : true;
    bool data = g->data_in;
    uint32_t v = g->pullups;

    v |= g->clk_out ? GPIO_CLOCK_DIR_OUT : 0;
    v |= g->clk_val ? GPIO_CLOCK_VAL_OUT : 0;
    v |= clk ? GPIO_CLOCK_VAL_IN : 0;
    v |= g->data_out ? GPIO_DATA_DIR_OUT : 0;
    v |= g->data_val ? GPIO_DATA_VAL_OUT : 0;
    v |= data ? GPIO_DATA_VAL_IN : 0;
    return v;
}

static void igd_gpio_write(IntelIGDState *s, int n, uint32_t v)
{
    IntelIGDGpio *g = &s->gpio[n];
    bool clk, data;

    if (v & GPIO_CLOCK_DIR_MASK) {
        g->clk_out = v & GPIO_CLOCK_DIR_OUT;
    }
    if (v & GPIO_CLOCK_VAL_MASK) {
        g->clk_val = v & GPIO_CLOCK_VAL_OUT;
    }
    if (v & GPIO_DATA_DIR_MASK) {
        g->data_out = v & GPIO_DATA_DIR_OUT;
    }
    if (v & GPIO_DATA_VAL_MASK) {
        g->data_val = v & GPIO_DATA_VAL_OUT;
    }
    g->pullups = v & (GPIO_CLOCK_PULLUP_DIS | GPIO_DATA_PULLUP_DIS);

    clk = g->clk_out ? g->clk_val : true;
    data = g->data_out ? g->data_val : true;
    if (g->i2c) {
        bitbang_i2c_set(g->i2c, BITBANG_I2C_SCL, clk);
        data = bitbang_i2c_set(g->i2c, BITBANG_I2C_SDA, data) && data;
    }
    g->data_in = data;
}

/*
 * Register file
 */

static bool igd_reg_known(uint32_t off)
{
    static const struct { uint32_t start, end; } known[] = {
        { 0x00000, 0x00800 },   /* VGA mirror */
        { 0x02000, 0x02200 },   /* command streamer, interrupts */
        { 0x03000, 0x03080 },   /* fences */
        { 0x03200, 0x03300 },   /* FBC */
        { 0x05000, 0x05200 },   /* GPIO, GMBUS */
        { 0x06000, 0x06300 },   /* clocks */
        { 0x0a000, 0x0b000 },   /* palettes */
        { 0x10000, 0x14000 },   /* MCHBAR mirror */
        { 0x30000, 0x40000 },   /* overlay */
        { 0x60000, 0x62000 },   /* pipe timings, ports, panel */
        { 0x68000, 0x69000 },   /* TV */
        { 0x70000, 0x72000 },   /* pipes, planes, cursors, VGA control */
    };
    int i;

    for (i = 0; i < ARRAY_SIZE(known); i++) {
        if (off >= known[i].start && off < known[i].end) {
            return true;
        }
    }
    return false;
}

static void igd_check_known(IntelIGDState *s, uint32_t off, bool is_write)
{
    if (!igd_native(s) || igd_reg_known(off) ||
        test_and_set_bit(off >> 2, s->unknown_seen)) {
        return;
    }
    qemu_log_mask(LOG_UNIMP, "intel-igd: %s of unknown register 0x%05x\n",
                  is_write ? "write" : "read", off);
}

uint32_t igd_mmio_reg_read(IntelIGDState *s, uint32_t off)
{
    uint32_t v;
    int p;

    off &= (IGD_REGS_SIZE - 1) & ~3;
    v = igd_reg(s, off);
    igd_check_known(s, off, false);

    switch (off) {
    case ISR:
        return s->isr_level;
    case INSTDONE:
    case INSTDONE_I965:
    case INSTDONE1:
        return 0xffffffff;      /* every unit idle */
    case IPEHR:
    case IPEHR_I965:
    case IPEIR:
    case IPEIR_I965:
        return 0;
    case DCC:
        /*
         * Single channel: neither CPU nor GPU swizzle bit 6.  All ones
         * makes i915 disable tiling altogether.
         */
        return s->tiling ? 0 : 0xffffffff;
    case FBC_STATUS:
        return 0;
    case DOVSTA:
        return 0;
    case GMBUS2:
        return 0;
    case PP_STATUS:
        return (igd_reg(s, PP_CONTROL) & POWER_TARGET_ON) ? PP_ON | PP_READY
                                                          : PP_READY;
    case PORT_HOTPLUG_STAT:
        return v & ~CRT_HOTPLUG_MONITOR_MASK;   /* no CRT */
    case SDVOB:
    case SDVOC:
        return v & ~SDVO_DETECTED;
    case TV_CTL:
        v &= ~TV_FUSE_STATE_MASK;
        if (s->tv == IGD_TV_NONE) {
            v |= TV_FUSE_STATE_DISABLED;
        }
        return v;
    case TV_DAC:
        v &= ~(TVDAC_SENSE_MASK | TVDAC_STATE_CHG);
        if ((igd_reg(s, TV_CTL) & TV_TEST_MODE_MASK) ==
            TV_TEST_MODE_MONITOR_DETECT && (v & TVDAC_STATE_CHG_EN)) {
            switch (s->tv) {
            case IGD_TV_COMPOSITE:
                v |= TVDAC_B_SENSE | TVDAC_C_SENSE;
                break;
            case IGD_TV_SVIDEO:
                v |= TVDAC_A_SENSE;
                break;
            case IGD_TV_COMPONENT:
                break;
            default:
                v |= TVDAC_SENSE_MASK;
                break;
            }
        }
        return v;
    }

    if (off >= GPIOA && off <= GPIOH) {
        return igd_gpio_read(s, (off - GPIOA) / 4);
    }
    for (p = 0; p < IGD_NUM_PIPES; p++) {
        if (off == PIPE_REG(p, PIPEACONF)) {
            return (v & ~PIPECONF_ACTIVE) |
                   ((v & PIPECONF_ENABLE) ? PIPECONF_ACTIVE : 0);
        }
        if (off == PIPE_REG(p, PIPEA_DSL)) {
            return igd_pipe_scanline(s, p);
        }
        if (off == PIPE_REG(p, PIPEAFRAMEHIGH)) {
            return (igd_pipe_frame(s, p) >> 8) & 0xffff;
        }
        if (off == PIPE_REG(p, PIPEAFRAMEPIXEL)) {
            return (igd_pipe_frame(s, p) & 0xff) << 24;
        }
    }
    return v;
}

void igd_mmio_reg_write(IntelIGDState *s, uint32_t off, uint32_t val)
{
    uint32_t old;
    int p;

    off &= (IGD_REGS_SIZE - 1) & ~3;
    old = igd_reg(s, off);
    igd_check_known(s, off, true);

    switch (off) {
    case PRB0_TAIL:
        igd_reg_set(s, off, val & TAIL_ADDR);
        igd_ring_run(s);
        return;
    case PRB0_HEAD:
        igd_reg_set(s, off, val & (HEAD_ADDR | HEAD_WRAP_COUNT));
        return;
    case PRB0_START:
        igd_reg_set(s, off, val & 0xfffff000);
        return;
    case PRB0_CTL:
        igd_reg_set(s, off, val);
        igd_ring_run(s);
        return;
    case ISR:
    case INSTDONE:
    case INSTDONE_I965:
    case INSTDONE1:
    case PP_STATUS:
    case DCC:
        return;                 /* read only */
    case IIR:
        igd_reg_set(s, IIR, old & ~val);
        /* a level that is still high re-latches */
        igd_reg_set(s, IIR, igd_reg(s, IIR) |
                    (s->isr_level & ~igd_reg(s, IMR) &
                     (I915_DISPLAY_PIPE_A_EVENT | I915_DISPLAY_PIPE_B_EVENT)));
        igd_update_irq(s);
        return;
    case IER:
    case IMR:
        igd_reg_set(s, off, val);
        igd_update_irq(s);
        return;
    case EIR:
        igd_reg_set(s, off, old & ~val);
        return;
    case INSTPM:
        /* masked: the high half selects which low bits change */
        igd_reg_set(s, off, (old & ~(val >> 16)) | (val & (val >> 16) &
                                                     0xffff));
        return;
    case PORT_HOTPLUG_EN:
        igd_reg_set(s, off, val & ~CRT_HOTPLUG_FORCE_DETECT);
        return;
    case PORT_HOTPLUG_STAT:
        igd_reg_set(s, off, old & ~(val & HOTPLUG_STAT_W1C));
        return;
    case TV_CTL:
        igd_reg_set(s, off, val & ~TV_FUSE_STATE_MASK);
        return;
    }

    if (off >= GPIOA && off <= GPIOH) {
        igd_gpio_write(s, (off - GPIOA) / 4, val);
        return;
    }
    if (off >= FENCE_REG_965_0 && off < FENCE_REG_965_0 + IGD_NUM_FENCES * 8) {
        uint32_t lo = igd_reg(s, off & ~7), hi = igd_reg(s, (off & ~7) + 4);
        uint32_t page;

        /* pages the old and the new fence cover go back to trapping */
        if (lo & I965_FENCE_VALID) {
            for (page = lo >> 12; page <= hi >> 12; page++) {
                igd_unmap_page(s, page, false);
            }
        }
        igd_reg_set(s, off, val);
        lo = igd_reg(s, off & ~7);
        hi = igd_reg(s, (off & ~7) + 4);
        if (lo & I965_FENCE_VALID) {
            for (page = lo >> 12; page <= hi >> 12; page++) {
                igd_unmap_page(s, page, false);
            }
        }
        igd_map_flush(s);
        igd_update_stolen_alias(s);
        return;
    }
    for (p = 0; p < IGD_NUM_PIPES; p++) {
        if (off == PIPE_REG(p, PIPEACONF)) {
            igd_reg_set(s, off, val & ~PIPECONF_ACTIVE);
            if ((val & PIPECONF_ENABLE) && !(old & PIPECONF_ENABLE)) {
                s->pipe_epoch[p] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                s->pipe_frame[p] = 0;
            }
            trace_intel_igd_pipe(p, !!(val & PIPECONF_ENABLE));
            igd_schedule_vblank(s);
            return;
        }
        if (off == PIPE_REG(p, PIPEASTAT)) {
            uint32_t w1c = val & (0xffff | PIPE_FIFO_UNDERRUN);

            igd_reg_set(s, off, ((old & ~w1c) & (0xffff | PIPE_FIFO_UNDERRUN)) |
                                (val & 0x7fff0000));
            igd_update_pipe_event(s, p);
            return;
        }
    }
    igd_reg_set(s, off, val);
}

static uint64_t igd_regs_read(void *opaque, hwaddr addr, unsigned size)
{
    IntelIGDState *s = opaque;
    uint32_t v = igd_mmio_reg_read(s, addr);

    v >>= (addr & 3) * 8;
    trace_intel_igd_mmio_read(addr, size, v);
    return size == 4 ? v : v & ((1u << (size * 8)) - 1);
}

static void igd_regs_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    IntelIGDState *s = opaque;

    trace_intel_igd_mmio_write(addr, size, val);
    if (size != 4) {
        uint32_t shift = (addr & 3) * 8;
        uint32_t mask = ((1ULL << (size * 8)) - 1) << shift;

        val = (igd_reg(s, addr & ~3) & ~mask) | ((val << shift) & mask);
    }
    igd_mmio_reg_write(s, addr, val);
}

static const MemoryRegionOps igd_regs_ops = {
    .read = igd_regs_read,
    .write = igd_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static uint64_t igd_gtt_read(void *opaque, hwaddr addr, unsigned size)
{
    IntelIGDState *s = opaque;

    igd_map_flush(s);           /* the driver's posting read */
    return s->gtt[addr >> 2];
}

static void igd_gtt_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    IntelIGDState *s = opaque;
    uint32_t idx = addr >> 2;

    if (s->gtt[idx] != val) {
        igd_unmap_page(s, idx, false);
    }
    s->gtt[idx] = val;
    if (idx < s->stolen_pages) {
        igd_update_stolen_alias(s);
    }
}

static const MemoryRegionOps igd_gtt_ops = {
    .read = igd_gtt_read,
    .write = igd_gtt_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static uint64_t igd_pio_read(void *opaque, hwaddr addr, unsigned size)
{
    IntelIGDState *s = opaque;

    if (addr == IGD_PIO_INDEX) {
        return s->pio_index;
    }
    return igd_mmio_reg_read(s, s->pio_index);
}

static void igd_pio_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    IntelIGDState *s = opaque;

    if (addr == IGD_PIO_INDEX) {
        s->pio_index = val & (IGD_REGS_SIZE - 4);
    } else {
        igd_mmio_reg_write(s, s->pio_index, val);
    }
}

static const MemoryRegionOps igd_pio_ops = {
    .read = igd_pio_read,
    .write = igd_pio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/*
 * Scanout
 */

/* the pipe an output is fed from, or -1 when the output is off */
static int igd_head_pipe(IntelIGDState *s, int head)
{
    uint32_t v;

    switch (head) {
    case IGD_HEAD_LVDS:
        v = igd_reg(s, LVDS);
        if (!(v & LVDS_PORT_EN) ||
            !(igd_reg(s, PP_CONTROL) & POWER_TARGET_ON)) {
            return -1;
        }
        return (v & LVDS_PIPEB_SELECT) ? 1 : 0;
    case IGD_HEAD_TV:
        v = igd_reg(s, TV_CTL);
        if (!(v & TV_ENC_ENABLE)) {
            return -1;
        }
        return (v & TV_ENC_PIPEB_SELECT) ? 1 : 0;
    }
    return -1;
}

static bool igd_vga_active(IntelIGDState *s)
{
    return !igd_native(s) || !(igd_reg(s, VGACNTRL) & VGA_DISP_DISABLE);
}

/*
 * Native scanout always draws into a surface of its own: the one VGA left
 * behind may be a window onto stolen memory.
 */
static void igd_head_resize(IntelIGDHead *h, int w, int hgt)
{
    DisplaySurface *ds = qemu_console_surface(h->con);

    if (!ds || h->vga_shown || surface_width(ds) != w ||
        surface_height(ds) != hgt || surface_format(ds) != PIXMAN_x8r8g8b8) {
        h->vga_shown = false;
        ds = qemu_create_displaysurface(w, hgt);
        qemu_console_set_surface(h->con, ds);
        g_free(h->frame);
        h->frame_size = (size_t)w * hgt * 4;
        h->frame = g_malloc0(h->frame_size);
        h->blank = false;
    }
}

static void igd_head_blank(IntelIGDHead *h)
{
    DisplaySurface *ds = qemu_console_surface(h->con);

    if (!ds || h->vga_shown) {
        igd_head_resize(h, ds && !h->vga_shown ? surface_width(ds) : 640,
                        ds && !h->vga_shown ? surface_height(ds) : 480);
        ds = qemu_console_surface(h->con);
    }
    if (!h->blank) {
        memset(surface_data(ds), 0, surface_stride(ds) * surface_height(ds));
        qemu_console_update_full(h->con);
        h->blank = true;
    }
}

static void igd_convert_row(IntelIGDState *s, int pipe, uint32_t fmt,
                            const uint8_t *src, uint32_t *dst, int w)
{
    int x;

    switch (fmt) {
    case DISPPLANE_8BPP:
        for (x = 0; x < w; x++) {
            dst[x] = igd_reg(s, PALETTE_A + pipe * 0x800 + src[x] * 4) &
                     0xffffff;
        }
        break;
    case DISPPLANE_16BPP:
        for (x = 0; x < w; x++) {
            uint16_t v = lduw_le_p(src + x * 2);

            dst[x] = rgb_to_pixel32((v >> 8) & 0xf8, (v >> 3) & 0xfc,
                                    (v << 3) & 0xf8);
        }
        break;
    case DISPPLANE_15_16BPP:
        for (x = 0; x < w; x++) {
            uint16_t v = lduw_le_p(src + x * 2);

            dst[x] = rgb_to_pixel32((v >> 7) & 0xf8, (v >> 2) & 0xf8,
                                    (v << 3) & 0xf8);
        }
        break;
    default:
        for (x = 0; x < w; x++) {
            dst[x] = ldl_le_p(src + x * 4) & 0xffffff;
        }
        break;
    }
}

static void igd_draw_cursor(IntelIGDState *s, int pipe, uint32_t *frame,
                            int w, int hgt)
{
    int c;

    for (c = 0; c < IGD_NUM_PIPES; c++) {
        uint32_t cntr = igd_reg(s, CUR_REG(c, CURACNTR));
        uint32_t pos = igd_reg(s, CUR_REG(c, CURAPOS));
        uint32_t img[64 * 64];
        int cx, cy, x, y;

        if ((cntr & CURSOR_MODE) == CURSOR_MODE_DISABLE ||
            ((cntr >> CURSOR_PIPE_SELECT_SHIFT) & 3) != pipe) {
            continue;
        }
        if ((cntr & CURSOR_MODE) != CURSOR_MODE_64_ARGB_AX) {
            qemu_log_mask(LOG_UNIMP, "intel-igd: cursor mode 0x%x\n",
                          cntr & CURSOR_MODE);
            continue;
        }
        cx = pos & CURSOR_POS_MASK;
        if (pos & CURSOR_POS_SIGN) {
            cx = -cx;
        }
        cy = (pos >> 16) & CURSOR_POS_MASK;
        if (pos & (CURSOR_POS_SIGN << 16)) {
            cy = -cy;
        }
        igd_gtt_rw(s, igd_reg(s, CUR_REG(c, CURABASE)), img, sizeof(img),
                   false);
        for (y = 0; y < 64; y++) {
            if (cy + y < 0 || cy + y >= hgt) {
                continue;
            }
            for (x = 0; x < 64; x++) {
                uint32_t sp = le32_to_cpu(img[y * 64 + x]), dp, a;
                uint32_t *d;
                int ch;

                if (cx + x < 0 || cx + x >= w || !(sp >> 24)) {
                    continue;
                }
                d = &frame[(cy + y) * w + cx + x];
                a = sp >> 24;
                dp = 0;
                for (ch = 0; ch < 24; ch += 8) {
                    uint32_t sc = (sp >> ch) & 0xff;
                    uint32_t dc = (*d >> ch) & 0xff;

                    /* premultiplied ARGB */
                    dp |= MIN(255, sc + dc * (255 - a) / 255) << ch;
                }
                *d = dp;
            }
        }
    }
}

static bool igd_scanout(IntelIGDState *s, IntelIGDHead *h, int pipe)
{
    uint32_t src = igd_reg(s, PIPE_TIMING(pipe, PIPEASRC));
    int w = ((src >> 16) & 0xfff) + 1;
    int hgt = (src & 0xfff) + 1;
    int q, plane = -1;
    uint32_t cntr = 0, fmt, tileoff;
    IntelIGDSurf sf;
    DisplaySurface *ds;
    uint8_t *row;
    uint32_t *frame;
    int y, y0 = -1, y1 = -1, x0;

    for (q = 0; q < IGD_NUM_PIPES; q++) {
        cntr = igd_reg(s, PLANE_REG(q, DSPACNTR));
        if ((cntr & DISPLAY_PLANE_ENABLE) &&
            !!(cntr & DISPPLANE_SEL_PIPE_B) == pipe) {
            plane = q;
            break;
        }
    }
    if (w < 16 || hgt < 16) {
        return false;
    }
    igd_head_resize(h, w, hgt);
    frame = (uint32_t *)h->frame;

    if (plane < 0) {
        memset(frame, 0, h->frame_size);
    } else {
        fmt = cntr & DISPPLANE_PIXFORMAT_MASK;
        switch (fmt) {
        case DISPPLANE_8BPP:
            sf.cpp = 1;
            break;
        case DISPPLANE_16BPP:
        case DISPPLANE_15_16BPP:
            sf.cpp = 2;
            break;
        default:
            sf.cpp = 4;
            break;
        }
        sf.pitch = igd_reg(s, PLANE_REG(plane, DSPASTRIDE)) & 0x7fc0;
        sf.tiled = cntr & DISPPLANE_TILED;
        if (sf.tiled) {
            sf.base = igd_reg(s, PLANE_REG(plane, DSPASURF)) & 0xfffff000;
            tileoff = igd_reg(s, PLANE_REG(plane, DSPATILEOFF));
        } else {
            sf.base = (igd_reg(s, PLANE_REG(plane, DSPASURF)) & 0xfffff000) +
                      igd_reg(s, PLANE_REG(plane, DSPALINOFF));
            tileoff = 0;
        }
        x0 = (tileoff & 0xfff) * sf.cpp;
        row = g_alloca(w * sf.cpp);
        for (y = 0; y < hgt; y++) {
            igd_surf_rw_row(s, &sf, x0, y + ((tileoff >> 16) & 0xfff),
                            row, w * sf.cpp, false);
            igd_convert_row(s, pipe, fmt, row, frame + y * w, w);
        }
    }
    igd_draw_cursor(s, pipe, frame, w, hgt);

    ds = qemu_console_surface(h->con);
    for (y = 0; y < hgt; y++) {
        uint8_t *d = surface_data(ds) + y * surface_stride(ds);

        if (h->blank || memcmp(d, frame + y * w, w * 4)) {
            memcpy(d, frame + y * w, w * 4);
            if (y0 < 0) {
                y0 = y;
            }
            y1 = y;
        }
    }
    h->blank = false;
    if (y0 >= 0) {
        qemu_console_update(h->con, 0, y0, w, y1 - y0 + 1);
    }
    return true;
}

static bool igd_head_update(void *opaque)
{
    IntelIGDHead *h = opaque;
    IntelIGDState *s = h->s;
    int pipe;

    if (h->index == IGD_HEAD_LVDS && igd_vga_active(s)) {
        if (!h->vga_shown) {
            /* coming back from native mode: make VGA redo its surface */
            s->vga.hw_ops->invalidate(&s->vga);
            h->vga_shown = true;
        }
        return s->vga.hw_ops->gfx_update(&s->vga);
    }
    pipe = igd_head_pipe(s, h->index);
    if (pipe < 0 || !igd_pipe_enabled(s, pipe) || !igd_scanout(s, h, pipe)) {
        igd_head_blank(h);
    }
    return true;
}

static void igd_head_invalidate(void *opaque)
{
    IntelIGDHead *h = opaque;

    if (h->index == IGD_HEAD_LVDS && igd_vga_active(h->s)) {
        h->s->vga.hw_ops->invalidate(&h->s->vga);
    }
    h->blank = true;            /* forces a full copy */
}

static void igd_head_text_update(void *opaque, uint32_t *chardata)
{
    IntelIGDHead *h = opaque;

    if (h->index == IGD_HEAD_LVDS && igd_vga_active(h->s) &&
        h->s->vga.hw_ops->text_update) {
        h->s->vga.hw_ops->text_update(&h->s->vga, chardata);
    }
}

static const GraphicHwOps igd_head_ops = {
    .invalidate = igd_head_invalidate,
    .gfx_update = igd_head_update,
    .text_update = igd_head_text_update,
};

/*
 * Option ROM: the VGA BIOS with a Video BIOS Table appended
 */

#define VBT_HEADER_SIZE         48
#define BDB_HEADER_SIZE         22

static size_t igd_build_vbt(uint8_t *p)
{
    size_t total = VBT_HEADER_SIZE + BDB_HEADER_SIZE;
    uint8_t *bdb = p + VBT_HEADER_SIZE;
    uint8_t sum = 0;
    size_t i;

    /*
     * An empty BDB: no child device list, so the driver assumes LVDS and
     * TV are present, takes integrated TV and CRT support as given and
     * gets the panel mode from EDID.
     */
    memset(p, 0, total);
    memcpy(p, "$VBT QEMU", 9);
    stw_le_p(p + 20, 100);                      /* version */
    stw_le_p(p + 22, VBT_HEADER_SIZE);
    stw_le_p(p + 24, total);
    stl_le_p(p + 28, VBT_HEADER_SIZE);          /* bdb_offset */
    memcpy(bdb, "BIOS_DATA_BLOCK ", 16);
    stw_le_p(bdb + 16, 155);                    /* version */
    stw_le_p(bdb + 18, BDB_HEADER_SIZE);
    stw_le_p(bdb + 20, BDB_HEADER_SIZE);        /* bdb_size */
    for (i = 0; i < total; i++) {
        sum += p[i];
    }
    p[26] = -sum;
    return total;
}

static bool igd_build_rom(IntelIGDState *s, Error **errp)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    g_autofree char *path = NULL;
    g_autofree uint8_t *data = NULL;
    g_autoptr(GError) gerr = NULL;
    g_autofree uint8_t *rom = NULL;
    gsize len;
    size_t image, total, size;
    uint16_t pcir;
    uint8_t sum = 0;
    size_t i;

    if (!s->vbios || !*s->vbios) {
        return true;
    }
    path = qemu_find_file(QEMU_FILE_TYPE_BIOS, s->vbios);
    if (!path) {
        error_setg(errp, "failed to find VGA BIOS '%s'", s->vbios);
        return false;
    }
    if (!g_file_get_contents(path, (char **)&data, &len, &gerr)) {
        error_setg(errp, "failed to read '%s': %s", path, gerr->message);
        return false;
    }
    if (len < 0x1a || data[0] != 0x55 || data[1] != 0xaa) {
        error_setg(errp, "'%s' is not an option ROM", path);
        return false;
    }
    image = data[2] * 512;
    if (!image || image > len) {
        image = len;
    }
    image = ROUND_UP(image, 16);
    total = ROUND_UP(image + VBT_HEADER_SIZE + BDB_HEADER_SIZE, 512);
    if (total > 255 * 512) {
        error_setg(errp, "'%s' is too large to append a VBT to", path);
        return false;
    }
    size = pow2ceil(total);
    rom = g_malloc0(size);
    memcpy(rom, data, MIN(len, image));
    igd_build_vbt(rom + image);

    /* the PCI data structure must name this device, and cover the VBT */
    pcir = lduw_le_p(rom + 0x18);
    if (pcir && pcir + 0x18 <= image && !memcmp(rom + pcir, "PCIR", 4)) {
        stw_le_p(rom + pcir + 4, pci_get_word(pdev->config + PCI_VENDOR_ID));
        stw_le_p(rom + pcir + 6, pci_get_word(pdev->config + PCI_DEVICE_ID));
        stw_le_p(rom + pcir + 16, total / 512);
    }
    rom[2] = total / 512;
    rom[6] = 0;
    for (i = 0; i < total; i++) {
        sum += rom[i];
    }
    rom[6] = -sum;

    if (!memory_region_init_rom(&s->rom, OBJECT(s), "intel-igd.rom", size,
                                errp)) {
        return false;
    }
    memcpy(memory_region_get_ram_ptr(&s->rom), rom, size);
    pci_register_bar(pdev, PCI_ROM_SLOT, 0, &s->rom);
    return true;
}

/*
 * Device
 */

static void igd_write_config(PCIDevice *d, uint32_t addr, uint32_t val,
                             int len)
{
    IntelIGDState *s = INTEL_IGD(d);

    pci_default_write_config(d, addr, val, len);
    msi_write_config(d, addr, val, len);

    if (ranges_overlap(addr, len, IGD_CFG_GDRST, 1) &&
        (d->config[IGD_CFG_GDRST] & GDRST_RESET)) {
        /* the reset completes at once */
        igd_ring_reset(s);
        d->config[IGD_CFG_GDRST] &= ~GDRST_RESET;
    }
}

static void igd_reset(DeviceState *dev)
{
    IntelIGDState *s = INTEL_IGD(dev);
    uint64_t gtt_base;
    uint32_t i;
    int p;

    vga_common_reset(&s->vga);

    if (s->ap_map) {
        igd_unmap_all(s);
    }
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->gtt, 0, sizeof(s->gtt));
    memset(&s->r3d, 0, sizeof(s->r3d));
    s->isr_level = 0;
    s->irq_level = false;
    s->pio_index = 0;
    for (p = 0; p < IGD_NUM_PIPES; p++) {
        s->flip_pending[p] = false;
        s->pipe_frame[p] = 0;
    }
    for (i = 0; i < IGD_NUM_GPIO; i++) {
        IntelIGDGpio *g = &s->gpio[i];

        g->clk_out = g->clk_val = false;
        g->data_out = g->data_val = false;
        g->data_in = true;
        g->pullups = 0;
    }
    timer_del(s->vblank_timer);

    if (igd_native(s)) {
        /* what the video BIOS leaves behind */
        for (i = 0; i < s->stolen_pages; i++) {
            s->gtt[i] = igd_make_pte(s->bsm + i * 4096ULL);
        }
        gtt_base = s->bsm + (uint64_t)s->stolen_mb * MiB - IGD_GTT_SIZE;
        igd_reg_set(s, PGETBL_CTL, igd_make_pte(gtt_base) |
                    PGETBL_SIZE_512KB);
        igd_reg_set(s, HWS_PGA, 0x1ffff000);
        igd_reg_set(s, IMR, 0xffffffff);
        igd_reg_set(s, HWSTAM, 0xffffffff);
        igd_reg_set(s, PRB0_CTL, 0);
    }
    igd_ring_reset(s);
    igd_update_stolen_alias(s);
    pci_set_irq(PCI_DEVICE(s), 0);
}

/* GGC graphics mode select encoding of the stolen memory size */
static uint16_t igd_gms(uint32_t mb)
{
    switch (mb) {
    case 1:
        return 1;
    case 4:
        return 2;
    case 8:
        return 3;
    case 16:
        return 4;
    case 32:
        return 5;
    case 64:
        return 7;
    }
    return 0;
}

static void igd_realize(PCIDevice *pdev, Error **errp)
{
    IntelIGDState *s = INTEL_IGD(pdev);
    IntelIGDClass *ic = INTEL_IGD_GET_CLASS(s);
    MachineState *ms = MACHINE(qdev_get_machine());
    VGACommonState *vga = &s->vga;
    uint8_t *c = pdev->config;
    int heads = ic->native ? IGD_NUM_HEADS : 1;
    int i;

    if (s->stolen_mb != 1 && s->stolen_mb != 4 && s->stolen_mb != 8 &&
        s->stolen_mb != 16 && s->stolen_mb != 32 && s->stolen_mb != 64) {
        error_setg(errp, "stolen-mb must be 1, 4, 8, 16, 32 or 64");
        return;
    }
    if (s->aperture_mb != 128 && s->aperture_mb != 256 &&
        s->aperture_mb != 512) {
        error_setg(errp, "aperture-mb must be 128, 256 or 512");
        return;
    }
    if (ic->native && s->stolen_mb * MiB <= IGD_GTT_SIZE + 4096) {
        error_setg(errp, "stolen-mb too small to hold the GTT");
        return;
    }

    /*
     * Stolen memory is only ever reached through the GTT, so it can sit
     * anywhere guest RAM does not: above all of it.
     */
    s->bsm = ROUND_UP(4 * GiB + ms->ram_size, GiB);
    s->stolen_pages = ic->native
        ? (s->stolen_mb * MiB - IGD_GTT_SIZE - 4096) / 4096
        : s->stolen_mb * MiB / 4096;

    pci_set_byte(c + PCI_REVISION_ID, 0x0c);
    pci_set_word(c + IGD_CFG_MGGC, igd_gms(s->stolen_mb) << GGC_GMS_SHIFT);
    pci_set_long(c + IGD_CFG_BSM, s->bsm);
    pci_set_byte(c + IGD_CFG_MSAC, ctz32(s->aperture_mb / 128) << 1);
    pci_set_byte(pdev->wmask + IGD_CFG_GDRST, 0xff);
    pci_set_byte(c + PCI_INTERRUPT_PIN, 1);

    vga->vram_size_mb = s->stolen_mb;
    if (!vga_common_init(vga, OBJECT(s), errp)) {
        return;
    }
    vga_init(vga, OBJECT(s), pci_address_space(pdev),
             pci_address_space_io(pdev), true);

    for (i = 0; i < heads; i++) {
        IntelIGDHead *h = &s->heads[i];

        h->s = s;
        h->index = i;
        h->con = qemu_graphic_console_create(DEVICE(s), i, &igd_head_ops, h);
    }
    vga->con = s->heads[IGD_HEAD_LVDS].con;

    /* BAR0 */
    memory_region_init(&s->mmio, OBJECT(s), "intel-igd.mmio", IGD_MMIO_SIZE);
    memory_region_init_io(&s->regs_mr, OBJECT(s), &igd_regs_ops, s,
                          "intel-igd.regs", IGD_REGS_SIZE);
    memory_region_add_subregion(&s->mmio, 0, &s->regs_mr);
    if (ic->native) {
        memory_region_init_io(&s->gtt_mr, OBJECT(s), &igd_gtt_ops, s,
                              "intel-igd.gtt", IGD_GTT_SIZE);
        memory_region_add_subregion(&s->mmio, IGD_REGS_SIZE, &s->gtt_mr);
    }
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64, &s->mmio);

    /* BAR2 */
    memory_region_init(&s->aperture, OBJECT(s), "intel-igd.aperture",
                       (uint64_t)s->aperture_mb * MiB);
    if (ic->native) {
        memory_region_init_io(&s->aperture_io, OBJECT(s), &igd_aperture_ops,
                              s, "intel-igd.gmadr",
                              (uint64_t)s->aperture_mb * MiB);
        memory_region_add_subregion(&s->aperture, 0, &s->aperture_io);
    }
    memory_region_init_alias(&s->stolen_alias, OBJECT(s), "intel-igd.lfb",
                             &vga->vram, 0, (uint64_t)s->stolen_pages * 4096);
    memory_region_add_subregion_overlap(&s->aperture, 0, &s->stolen_alias, 1);
    /*
     * 64-bit on the real part, but old kernels size BARs with decoding on,
     * which would map the RAM-backed LFB at 0xffffffff_f0000000 for a
     * moment: some accelerators cannot map RAM there.
     */
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_PREFETCH, &s->aperture);

    /* BAR4 */
    memory_region_init_io(&s->pio, OBJECT(s), &igd_pio_ops, s,
                          "intel-igd.pio", IGD_PIO_SIZE);
    pci_register_bar(pdev, 4, PCI_BASE_ADDRESS_SPACE_IO, &s->pio);

    if (ic->native) {
        if (msi_init(pdev, IGD_CFG_MSI, 1, false, false, errp) < 0) {
            return;
        }

        /* LVDS panel EDID on GPIOC, nothing on the CRT's GPIOA */
        bitbang_i2c_init(&s->lvds_i2c, i2c_init_bus(DEVICE(s), "lvds-ddc"));
        i2c_slave_set_address(I2C_SLAVE(&s->lvds_ddc), 0x50);
        /* i2c-ddc builds its EDID at init, before properties are set */
        qemu_edid_generate(s->lvds_ddc.edid_blob,
                           sizeof(s->lvds_ddc.edid_blob),
                           &s->lvds_ddc.edid_info);
        if (!qdev_realize(DEVICE(&s->lvds_ddc), BUS(s->lvds_i2c.bus),
                          errp)) {
            return;
        }
        bitbang_i2c_init(&s->crt_i2c, i2c_init_bus(DEVICE(s), "crt-ddc"));
        s->gpio[(GPIOC - GPIOA) / 4].i2c = &s->lvds_i2c;
        s->gpio[0].i2c = &s->crt_i2c;
    }

    s->vblank_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, igd_vblank, s);
    igd_ring_init(s);
    s->aperture_pages = s->aperture_mb * MiB / 4096;
    if (ic->native) {
        s->ap_map = g_new0(MemoryRegion *, s->aperture_pages);
        s->map_pages = MAX(s->map_pages, IGD_MAP_PAGES_MIN);
        s->ap_pool = g_new0(MemoryRegion *, s->map_pages);
        s->ap_pool_page = g_new0(uint32_t, s->map_pages);
        s->ap_unmap = bitmap_new(s->aperture_pages);
        s->ap_flush_bh = qemu_bh_new_guarded(igd_map_flush_bh, s,
                                             &DEVICE(s)->mem_reentrancy_guard);
    }
    s->unknown_seen = bitmap_new(IGD_NREGS);

    igd_build_rom(s, errp);
}

static void igd_exit(PCIDevice *pdev)
{
    IntelIGDState *s = INTEL_IGD(pdev);
    int i;

    timer_free(s->vblank_timer);
    igd_ring_fini(s);
    g_free(s->unknown_seen);
    if (s->ap_map) {
        uint32_t page;

        qemu_bh_delete(s->ap_flush_bh);
        for (page = 0; page < s->map_pages; page++) {
            if (s->ap_pool[page]) {
                memory_region_del_subregion(&s->aperture, s->ap_pool[page]);
                object_unparent(OBJECT(s->ap_pool[page]));
            }
        }
        g_free(s->ap_map);
        g_free(s->ap_pool);
        g_free(s->ap_pool_page);
        g_free(s->ap_unmap);
    }
    for (i = 0; i < IGD_NUM_HEADS; i++) {
        if (s->heads[i].con) {
            qemu_graphic_console_close(s->heads[i].con);
        }
        g_free(s->heads[i].frame);
    }
    msi_uninit(pdev);
}

static void igd_init(Object *obj)
{
    IntelIGDState *s = INTEL_IGD(obj);

    object_initialize_child(obj, "lvds-edid", &s->lvds_ddc, TYPE_I2CDDC);
    s->vbios = g_strdup("vgabios-intel.bin");
}

static int igd_post_load(void *opaque, int version_id)
{
    IntelIGDState *s = opaque;

    if (s->ap_map) {
        igd_unmap_all(s);
    }
    igd_update_stolen_alias(s);
    igd_schedule_vblank(s);
    return 0;
}

static const VMStateDescription vmstate_intel_igd = {
    .name = "intel-igd",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = igd_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, IntelIGDState),
        VMSTATE_STRUCT(vga, IntelIGDState, 0, vmstate_vga_common,
                       VGACommonState),
        VMSTATE_UINT32_ARRAY(regs, IntelIGDState, IGD_NREGS),
        VMSTATE_UINT32_ARRAY(gtt, IntelIGDState, IGD_GTT_ENTRIES),
        VMSTATE_UINT32(pio_index, IntelIGDState),
        VMSTATE_UINT32(isr_level, IntelIGDState),
        VMSTATE_BOOL(irq_level, IntelIGDState),
        VMSTATE_BOOL_ARRAY(flip_pending, IntelIGDState, IGD_NUM_PIPES),
        VMSTATE_UINT32_ARRAY(flip_base, IntelIGDState, IGD_NUM_PIPES),
        VMSTATE_INT64_ARRAY(pipe_epoch, IntelIGDState, IGD_NUM_PIPES),
        VMSTATE_UINT32_ARRAY(pipe_frame, IntelIGDState, IGD_NUM_PIPES),
        VMSTATE_END_OF_LIST()
    },
};

static const Property igd_properties[] = {
    DEFINE_PROP_UINT32("stolen-mb", IntelIGDState, stolen_mb, 8),
    DEFINE_PROP_UINT32("aperture-mb", IntelIGDState, aperture_mb, 256),
    DEFINE_PROP_UINT32("tv", IntelIGDState, tv, IGD_TV_COMPOSITE),
    DEFINE_PROP_BOOL("tiling", IntelIGDState, tiling, true),
    DEFINE_PROP_UINT32("map-pages", IntelIGDState, map_pages, 2048),
    DEFINE_PROP_STRING("vbios", IntelIGDState, vbios),
    DEFINE_EDID_PROPERTIES(IntelIGDState, lvds_ddc.edid_info),
};

static void igd_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = igd_realize;
    k->exit = igd_exit;
    k->config_write = igd_write_config;
    k->vendor_id = PCI_VENDOR_ID_INTEL;
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    device_class_set_legacy_reset(dc, igd_reset);
    dc->vmsd = &vmstate_intel_igd;
    device_class_set_props(dc, igd_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static void gme965_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    IntelIGDClass *ic = INTEL_IGD_CLASS(klass);

    k->device_id = 0x2a12;
    k->subsystem_vendor_id = PCI_VENDOR_ID_INTEL;
    k->subsystem_id = 0x2a12;
    ic->native = true;
    dc->desc = "Intel GME965 integrated graphics";
}

static void gma3600_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->device_id = 0x0be2;
    k->subsystem_vendor_id = PCI_VENDOR_ID_INTEL;
    k->subsystem_id = 0x0be2;
    dc->desc = "Intel GMA 3600 integrated graphics (VGA/VBE only)";
}

static void gme965_instance_init(Object *obj)
{
    IntelIGDState *s = INTEL_IGD(obj);

    s->lvds_ddc.edid_info.prefx = 640;
    s->lvds_ddc.edid_info.prefy = 480;
    s->lvds_ddc.edid_info.maxx = 640;
    s->lvds_ddc.edid_info.maxy = 480;
}

/*
 * The GME965 host bridge identity
 */

#define INTEL_GME965_HB(obj) \
    OBJECT_CHECK(IntelGME965HBState, (obj), TYPE_INTEL_GME965_HB)

typedef struct IntelGME965HBState {
    PCIDevice parent_obj;
    IntelIGDState *igd;
} IntelGME965HBState;

static void gme965_hb_realize(PCIDevice *pdev, Error **errp)
{
    IntelGME965HBState *hb = INTEL_GME965_HB(pdev);
    PCIBus *bus = pci_get_bus(pdev);
    PCIDevice *host;
    uint16_t ggc;
    int devfn;

    if (!hb->igd) {
        for (devfn = 0; devfn < PCI_DEVFN_MAX && !hb->igd; devfn++) {
            PCIDevice *d = pci_find_device(bus, pci_bus_num(bus), devfn);

            if (d && object_dynamic_cast(OBJECT(d), TYPE_INTEL_GME965)) {
                hb->igd = INTEL_IGD(d);
            }
        }
    }
    if (!hb->igd) {
        error_setg(errp, "no %s on this bus; create it first",
                   TYPE_INTEL_GME965);
        return;
    }

    pci_set_byte(pdev->config + PCI_REVISION_ID, 0x0c);
    ggc = pci_get_word(hb->igd->parent_obj.config + IGD_CFG_MGGC);
    pci_set_word(pdev->config + HB_CFG_GGC, ggc);
    pci_set_word(pdev->wmask + HB_CFG_GGC, GGC_VGA_DISABLE | GGC_GMCH_ENABLED);
    pci_set_quad(pdev->wmask + HB_CFG_MCHBAR, 0x0000000fffffc001ULL);
    pci_set_quad(pdev->wmask + HB_CFG_IFPADDR, 0x0000000ffffff001ULL);

    /*
     * i915 looks for GGC on whatever sits at 00:00.0, not on the bridge
     * intel-agp bound to.  The register is unused on the other bridges we
     * can sit next to (i440FX: DETURBO/DBC), so show it there read-only.
     */
    host = pci_find_device(bus, 0, PCI_DEVFN(0, 0));
    if (host && host != pdev) {
        pci_set_word(host->config + HB_CFG_GGC, ggc);
    }
}

static const Property gme965_hb_properties[] = {
    DEFINE_PROP_LINK("igd", IntelGME965HBState, igd, TYPE_INTEL_GME965,
                     IntelIGDState *),
};

static void gme965_hb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = gme965_hb_realize;
    k->vendor_id = PCI_VENDOR_ID_INTEL;
    k->device_id = 0x2a10;
    k->class_id = PCI_CLASS_BRIDGE_HOST;
    dc->desc = "Intel GME965 host bridge identity (for intel-agp)";
    dc->vmsd = &vmstate_pci_device;
    device_class_set_props(dc, gme965_hb_properties);
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
}

static const TypeInfo igd_types[] = {
    {
        .name = TYPE_INTEL_IGD,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(IntelIGDState),
        .instance_init = igd_init,
        .class_size = sizeof(IntelIGDClass),
        .class_init = igd_class_init,
        .abstract = true,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    }, {
        .name = TYPE_INTEL_GME965,
        .parent = TYPE_INTEL_IGD,
        .instance_init = gme965_instance_init,
        .class_init = gme965_class_init,
    }, {
        .name = TYPE_INTEL_GMA3600,
        .parent = TYPE_INTEL_IGD,
        .class_init = gma3600_class_init,
    }, {
        .name = TYPE_INTEL_GME965_HB,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(IntelGME965HBState),
        .class_init = gme965_hb_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};

DEFINE_TYPES(igd_types)
