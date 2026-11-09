/*
 * NVIDIA RIVA TNT (NV4, 10de:0020) - VGA-level model for the STB Velocity 4400
 * that sits in the Compaq AP500's AGP slot (ref/ap500.md, the original box's
 * lspci: 01:00.0 NV4 rev 04).
 *
 * Scope: what the card's own VBIOS needs to POST and set VGA modes, and what
 * NT 4.0's stock VGA.SYS uses - the units never had an NVIDIA driver installed
 * (only VGA.SYS/vga.dll/vga256.dll in their SYSTEM hive). There is no PGRAPH,
 * PFIFO, DMA or 3D here.
 *
 *   BAR0  16 MiB  NV registers: a sparse register store with the identity and
 *                 strap registers fixed, PTIMER from the virtual clock, and the
 *                 PRMVIO/PRMCIO/PRMDIO windows forwarded to the VGA core.
 *   BAR1  16 MiB  framebuffer = the VGA core's VRAM.
 *   ROM           the STB VBIOS (romfile=).
 *   I/O 3D0-3D3   real-mode access (RMA) to BAR0, register picked by CR38.
 *
 * Register offsets: envytools rnndb (pmc, nv3_pfb, pstraps, prma) and the
 * X.org nv driver's NV4 paths.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/vga.h"
#include "vga_int.h"
#include "ui/console.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_NV4_VGA "nv4-vga"
OBJECT_DECLARE_SIMPLE_TYPE(NV4State, NV4_VGA)

#define NV4_MMIO_SIZE   (16 * MiB)
#define NV4_VRAM_MB     16

/* registers with fixed contents */
#define NV_PMC_BOOT_0       0x000000
#define NV_PFB_BOOT_0       0x100000
#define NV_PEXTDEV_STRAPS   0x101000
#define NV_PTIMER_TIME_0    0x009400
#define NV_PTIMER_TIME_1    0x009410
#define NV_PRMVIO_BASE      0x0c0000
#define NV_PRMCIO_BASE      0x601000
#define NV_PRMDIO_BASE      0x681000
#define NV_PROM_BASE        0x300000

/* RMA (NV3:NV4 layout), selected through CR38 */
#define NV_RMA_SIG          0x2b16d065

struct NV4State {
    PCIDevice parent_obj;

    VGACommonState vga;
    MemoryRegion mmio;
    MemoryRegion rma_io;
    GHashTable *regs;           /* offset -> value, everything not fixed */

    uint32_t boot0;             /* properties */
    uint32_t straps;
    uint32_t pfb_boot0;

    uint32_t rma_addr;
    uint32_t rma_partial;
};

static uint32_t nv4_reg_get(NV4State *s, hwaddr addr)
{
    gpointer v = g_hash_table_lookup(s->regs, GUINT_TO_POINTER(addr));

    return GPOINTER_TO_UINT(v);
}

static bool nv4_vga_window(hwaddr addr, hwaddr base, uint32_t *port)
{
    if (addr >= base && addr < base + 0x1000) {
        *port = addr & 0xfff;
        return *port >= 0x3b0 && *port < 0x3e0;
    }
    return false;
}

static uint64_t nv4_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    NV4State *s = opaque;
    uint32_t port, val;
    uint64_t ns;

    if (nv4_vga_window(addr, NV_PRMVIO_BASE, &port) ||
        nv4_vga_window(addr, NV_PRMCIO_BASE, &port) ||
        nv4_vga_window(addr, NV_PRMDIO_BASE, &port)) {
        val = vga_ioport_read(&s->vga, port);
        trace_nv4_mmio_vga(addr, port, val, 0);
        return val;
    }

    switch (addr & ~3) {
    case NV_PMC_BOOT_0:
        val = s->boot0;
        break;
    case NV_PFB_BOOT_0:
        val = s->pfb_boot0;
        break;
    case NV_PEXTDEV_STRAPS:
        val = s->straps;
        break;
    case NV_PTIMER_TIME_0:
        ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        val = (uint32_t)ns & ~0x1fu;
        break;
    case NV_PTIMER_TIME_1:
        ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        val = ns >> 32;
        break;
    default:
        if (addr >= NV_PROM_BASE && addr < NV_PROM_BASE + 0x10000 &&
            s->parent_obj.has_rom) {
            /* PROM: the VBIOS image */
            uint8_t *rom = memory_region_get_ram_ptr(&s->parent_obj.rom);
            uint32_t off = addr - NV_PROM_BASE;
            uint32_t rsz = memory_region_size(&s->parent_obj.rom);

            val = 0;
            for (unsigned i = 0; i < size; i++) {
                val |= (off + i < rsz ? rom[off + i] : 0xff) << (8 * i);
            }
            trace_nv4_mmio_read(addr, size, val);
            return val;
        }
        val = nv4_reg_get(s, addr & ~3);
        break;
    }
    val >>= (addr & 3) * 8;
    if (size < 4) {
        val &= (1u << (size * 8)) - 1;
    }
    trace_nv4_mmio_read(addr, size, val);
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
            vga_ioport_write(&s->vga, port + i, (val >> (8 * i)) & 0xff);
        }
        return;
    }
    trace_nv4_mmio_write(addr, size, val);

    switch (a4) {
    case NV_PMC_BOOT_0:
    case NV_PFB_BOOT_0:
    case NV_PTIMER_TIME_0:
    case NV_PTIMER_TIME_1:
        return;
    case NV_PEXTDEV_STRAPS:
        /* bit 31 = override enable: the written value replaces the straps */
        if (size == 4 && (val & 0x80000000u)) {
            s->straps = val & 0x7fffffffu;
        }
        return;
    }
    shift = (addr & 3) * 8;
    mask = (size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1)) << shift;
    old = nv4_reg_get(s, a4);
    g_hash_table_insert(s->regs, GUINT_TO_POINTER(a4),
                        GUINT_TO_POINTER((old & ~mask) |
                                         (((uint32_t)val << shift) & mask)));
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

static void nv4_realize(PCIDevice *dev, Error **errp)
{
    NV4State *s = NV4_VGA(dev);
    VGACommonState *vga = &s->vga;

    s->regs = g_hash_table_new(g_direct_hash, g_direct_equal);

    vga->vram_size_mb = NV4_VRAM_MB;
    if (!vga_common_init(vga, OBJECT(dev), errp)) {
        return;
    }
    vga_init(vga, OBJECT(dev), pci_address_space(dev),
             pci_address_space_io(dev), true);
    vga->con = qemu_graphic_console_create(DEVICE(dev), 0, vga->hw_ops, vga);

    memory_region_init_io(&s->mmio, OBJECT(dev), &nv4_mmio_ops, s,
                          "nv4.mmio", NV4_MMIO_SIZE);
    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->mmio);
    pci_register_bar(dev, 1, PCI_BASE_ADDRESS_MEM_PREFETCH, &vga->vram);

    memory_region_init_io(&s->rma_io, OBJECT(dev), &nv4_rma_ops, s,
                          "nv4.rma", 4);
    memory_region_add_subregion(pci_address_space_io(dev), 0x3d0, &s->rma_io);

    pci_config_set_interrupt_pin(dev->config, 1);
}

static void nv4_exit(PCIDevice *dev)
{
    NV4State *s = NV4_VGA(dev);

    g_hash_table_destroy(s->regs);
}

static void nv4_reset(DeviceState *d)
{
    NV4State *s = NV4_VGA(d);

    g_hash_table_remove_all(s->regs);
    s->rma_addr = 0;
    s->rma_partial = 0;
    vga_common_reset(&s->vga);
}

static const Property nv4_properties[] = {
    /* PMC_BOOT_0: architecture 4 in bits 15:12, foundry TSMC (2) */
    DEFINE_PROP_UINT32("boot0", NV4State, boot0, 0x20004000),
    /*
     * PEXTDEV straps: PCI_AD normal (0), 128-bit RAM (4), 14.318 MHz crystal
     * (6), TV NTSC (7:8 = 1; the Velocity 4400 has a Bt869), AGP bus (14).
     */
    DEFINE_PROP_UINT32("straps", NV4State, straps, 0x000040d1),
    /* PFB_BOOT_0: 16 MiB (1:0 = 3), 128-bit (2) */
    DEFINE_PROP_UINT32("pfb-boot0", NV4State, pfb_boot0, 0x00000007),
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
    k->romfile = "";
    device_class_set_legacy_reset(dc, nv4_reset);
    device_class_set_props(dc, nv4_properties);
    dc->desc = "NVIDIA RIVA TNT (NV4), VGA-level (STB Velocity 4400)";
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo nv4_info = {
    .name          = TYPE_NV4_VGA,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(NV4State),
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
