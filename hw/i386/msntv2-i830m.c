/*
 * MSN TV 2: Intel 82830M GMCH host bridge (00:00.0, 8086:3575).
 *
 * The CPU-facing side (configuration mechanism #1 at CF8h/CFCh, the root
 * PCI bus) and the PCI-facing device 0. Device 0 decodes what the MSN TV 2
 * BIOS programs:
 *
 *   52h      GMCH_CTRL: bit 2 IGD enable, 6:4 graphics stolen memory (GMS)
 *   58h      FDHC
 *   59h-5Fh  PAM0-PAM6, the C0000-FFFFF shadow attributes (440BX layout)
 *   60h-65h  DRB0-5, 70h-72h DRA, 78h DRT, 7Ch DRC: the DRAM controller, as
 *            programmed by the boot block's DRAM init (BIOS file 0xf0020).
 *            Stored only: the RAM itself is always the machine's.
 *
 * Everything else from 40h up is read/write storage, and every write is
 * traced (msntv2_i830m_write), so the BIOS's register use can be followed.
 * The 830M's AGP bridge (device 1) is not present on the box.
 *
 * See docs/msntv2/MSNTV2.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/range.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_host.h"
#include "hw/pci-host/pam.h"
#include "hw/i386/pc.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "msntv2.h"
#include "trace.h"

#define I830M_GMCH_CTRL     0x52
#define I830M_PAM           0x59
#define I830M_PAM_SIZE      7
#define I830M_DRB           0x60

OBJECT_DECLARE_SIMPLE_TYPE(I830MHostState, I830M_PCI_HOST)
OBJECT_DECLARE_SIMPLE_TYPE(I830MState, I830M)

/*
 * One PAM segment. QEMU's shared PAM helper (hw/pci-host/pam.c) maps
 * attribute 10b (write DRAM, read PCI) as plain RAM; the MSN TV 2 BIOS sets
 * exactly that on the F segment while it runs from it, to shadow itself,
 * and then executes zeros. So the 830M keeps its own segments:
 *   00b  PCI (the FWH alias / ISA side)
 *   01b  read DRAM, writes dropped (they would go to PCI)
 *   10b  read PCI, write DRAM: a ROM device whose contents are a copy of
 *        the PCI side (the FWH alias for E/F, open bus below), taken when
 *        the segment enters 10b, with writes going to DRAM. The BIOS runs
 *        from the F segment in this mode while it copies itself, so reads
 *        and instruction fetches must be memory to an accelerator (WHPX
 *        and KVM can't execute from an I/O region); the PCI side doesn't
 *        change during the copy
 *   11b  DRAM
 */
typedef struct I830MPam {
    MemoryRegion mode[4];
    unsigned current;
    hwaddr start;
    struct I830MState *s;
} I830MPam;

struct I830MState {
    PCIDevice parent_obj;

    I830MPam pam[PAM_REGIONS_COUNT];
    AddressSpace pci_as;
    AddressSpace ram_as;
};

struct I830MHostState {
    PCIHostState parent_obj;

    MemoryRegion *system_memory;
    MemoryRegion *io_memory;
    MemoryRegion *pci_address_space;
    MemoryRegion *ram_memory;
    uint8_t revision;
};

static uint64_t i830m_pam_wo_read(void *opaque, hwaddr addr, unsigned size)
{
    I830MPam *p = opaque;
    uint64_t val = 0;

    address_space_read(&p->s->pci_as, p->start + addr, MEMTXATTRS_UNSPECIFIED,
                       &val, size);
    return le64_to_cpu(val);
}

static void i830m_pam_wo_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned size)
{
    I830MPam *p = opaque;
    uint64_t le = cpu_to_le64(val);

    address_space_write(&p->s->ram_as, p->start + addr,
                        MEMTXATTRS_UNSPECIFIED, &le, size);
}

static const MemoryRegionOps i830m_pam_wo_ops = {
    .read = i830m_pam_wo_read,
    .write = i830m_pam_wo_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

static void i830m_init_pam(I830MState *d, I830MPam *p, MemoryRegion *ram,
                           MemoryRegion *system, MemoryRegion *pci,
                           hwaddr start, uint64_t size)
{
    Object *owner = OBJECT(d);
    g_autofree char *name = NULL;
    int i;

    p->s = d;
    p->start = start;
    memory_region_init_alias(&p->mode[0], owner, "pam-pci", pci, start, size);
    memory_region_init_alias(&p->mode[1], owner, "pam-ro", ram, start, size);
    memory_region_set_readonly(&p->mode[1], true);
    name = g_strdup_printf("msntv2-pam-wo-%05" HWADDR_PRIx, start);
    memory_region_init_rom_device(&p->mode[2], owner, &i830m_pam_wo_ops, p,
                                  name, size, &error_fatal);
    memory_region_init_alias(&p->mode[3], owner, "pam-ram", ram, start, size);
    for (i = 0; i < 4; i++) {
        memory_region_set_enabled(&p->mode[i], false);
        memory_region_add_subregion_overlap(system, start, &p->mode[i], 1);
    }
    p->current = 0;
    memory_region_set_enabled(&p->mode[0], true);
}

/* 10b: fill the segment's ROM device with what the PCI side reads now */
static void i830m_pam_snapshot(I830MState *d, I830MPam *p)
{
    MemoryRegion *mr = &p->mode[2];
    uint64_t size = memory_region_size(mr);

    address_space_read(&d->pci_as, p->start, MEMTXATTRS_UNSPECIFIED,
                       memory_region_get_ram_ptr(mr), size);
    memory_region_flush_rom_device(mr, 0, size);
}

static void i830m_update_pam(I830MState *d)
{
    PCIDevice *pd = PCI_DEVICE(d);
    int i;

    memory_region_transaction_begin();
    for (i = 0; i < ARRAY_SIZE(d->pam); i++) {
        I830MPam *p = &d->pam[i];
        uint8_t reg = pd->config[I830M_PAM + DIV_ROUND_UP(i, 2)];

        unsigned mode = (reg >> ((!(i & 1)) * 4)) & PAM_ATTR_MASK;

        if (mode == 2 && p->current != 2) {
            i830m_pam_snapshot(d, p);
        }
        memory_region_set_enabled(&p->mode[p->current], false);
        p->current = mode;
        memory_region_set_enabled(&p->mode[p->current], true);
    }
    memory_region_transaction_commit();
}

static void i830m_write_config(PCIDevice *dev, uint32_t addr, uint32_t val,
                               int len)
{
    I830MState *d = I830M(dev);

    trace_msntv2_i830m_write(addr, val, len);
    pci_default_write_config(dev, addr, val, len);
    if (ranges_overlap(addr, len, I830M_PAM, I830M_PAM_SIZE)) {
        i830m_update_pam(d);
    }
}

static uint32_t i830m_read_config(PCIDevice *dev, uint32_t addr, int len)
{
    uint32_t val = pci_default_read_config(dev, addr, len);

    if (addr >= PCI_CONFIG_HEADER_SIZE) {
        trace_msntv2_i830m_read(addr, val, len);
    }
    return val;
}

static void i830m_realize(PCIDevice *dev, Error **errp)
{
    /* the BIOS's DRAM init and chipset setup own 40h-FFh */
    memset(dev->wmask + PCI_CONFIG_HEADER_SIZE, 0xff,
           PCI_CONFIG_SPACE_SIZE - PCI_CONFIG_HEADER_SIZE);
}

static void i830m_reset(DeviceState *dev)
{
    PCIDevice *pd = PCI_DEVICE(dev);
    I830MState *d = I830M(dev);

    memset(pd->config + PCI_CONFIG_HEADER_SIZE, 0,
           PCI_CONFIG_SPACE_SIZE - PCI_CONFIG_HEADER_SIZE);
    i830m_update_pam(d);
}

static int i830m_post_load(void *opaque, int version_id)
{
    i830m_update_pam(opaque);
    return 0;
}

static const VMStateDescription vmstate_i830m = {
    .name = "msntv2-i830m",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = i830m_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, I830MState),
        VMSTATE_END_OF_LIST()
    }
};

static void i830m_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = i830m_realize;
    k->config_write = i830m_write_config;
    k->config_read = i830m_read_config;
    k->vendor_id = PCI_VENDOR_ID_INTEL;
    k->device_id = 0x3575;
    k->revision = 0x04;
    k->class_id = PCI_CLASS_BRIDGE_HOST;
    k->subsystem_vendor_id = PCI_VENDOR_ID_INTEL;
    k->subsystem_id = 0x3575;
    dc->desc = "Intel 82830M GMCH host bridge (MSN TV 2)";
    dc->vmsd = &vmstate_i830m;
    device_class_set_legacy_reset(dc, i830m_reset);
    dc->user_creatable = false;
    dc->hotpluggable = false;
}

static const TypeInfo i830m_info = {
    .name          = TYPE_I830M,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(I830MState),
    .class_init    = i830m_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void i830m_host_initfn(Object *obj)
{
    PCIHostState *phb = PCI_HOST_BRIDGE(obj);

    memory_region_init_io(&phb->conf_mem, obj, &pci_host_conf_le_ops, phb,
                          "pci-conf-idx", 4);
    memory_region_init_io(&phb->data_mem, obj, &pci_host_data_le_ops, phb,
                          "pci-conf-data", 4);

    object_property_add_link(obj, PCI_HOST_PROP_RAM_MEM, TYPE_MEMORY_REGION,
                             (Object **) &I830M_PCI_HOST(obj)->ram_memory,
                             qdev_prop_allow_set_link_before_realize, 0);
    object_property_add_link(obj, PCI_HOST_PROP_PCI_MEM, TYPE_MEMORY_REGION,
                             (Object **) &I830M_PCI_HOST(obj)->pci_address_space,
                             qdev_prop_allow_set_link_before_realize, 0);
    object_property_add_link(obj, PCI_HOST_PROP_SYSTEM_MEM, TYPE_MEMORY_REGION,
                             (Object **) &I830M_PCI_HOST(obj)->system_memory,
                             qdev_prop_allow_set_link_before_realize, 0);
    object_property_add_link(obj, PCI_HOST_PROP_IO_MEM, TYPE_MEMORY_REGION,
                             (Object **) &I830M_PCI_HOST(obj)->io_memory,
                             qdev_prop_allow_set_link_before_realize, 0);
}

static void i830m_host_realize(DeviceState *dev, Error **errp)
{
    I830MHostState *s = I830M_PCI_HOST(dev);
    PCIHostState *phb = PCI_HOST_BRIDGE(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    PCIDevice *d;
    I830MState *f;
    unsigned i;

    memory_region_add_subregion(s->io_memory, 0xcf8, &phb->conf_mem);
    sysbus_init_ioports(sbd, 0xcf8, 4);
    memory_region_add_subregion(s->io_memory, 0xcfc, &phb->data_mem);
    sysbus_init_ioports(sbd, 0xcfc, 4);

    phb->bus = pci_root_bus_new(dev, NULL, s->pci_address_space,
                                s->io_memory, 0, TYPE_PCI_BUS);

    d = pci_new(PCI_DEVFN(0, 0), TYPE_I830M);
    pci_realize_and_unref(d, phb->bus, &error_fatal);
    d->config[PCI_REVISION_ID] = s->revision;
    f = I830M(d);

    /* PCI memory (everything not RAM) below system RAM */
    pc_pci_as_mapping_init(s->system_memory, s->pci_address_space);

    address_space_init(&f->pci_as, s->pci_address_space, "msntv2-pam-pci");
    address_space_init(&f->ram_as, s->ram_memory, "msntv2-pam-ram");
    i830m_init_pam(f, &f->pam[0], s->ram_memory, s->system_memory,
                   s->pci_address_space, PAM_BIOS_BASE, PAM_BIOS_SIZE);
    for (i = 0; i < ARRAY_SIZE(f->pam) - 1; ++i) {
        i830m_init_pam(f, &f->pam[i + 1], s->ram_memory, s->system_memory,
                       s->pci_address_space,
                       PAM_EXPAN_BASE + i * PAM_EXPAN_SIZE, PAM_EXPAN_SIZE);
    }
    i830m_update_pam(f);
}

static const char *i830m_host_root_bus_path(PCIHostState *host_bridge,
                                            PCIBus *rootbus)
{
    return "0000:00";
}

static const Property i830m_host_props[] = {
    DEFINE_PROP_UINT8("revision", I830MHostState, revision, 0x04),
};

static void i830m_host_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIHostBridgeClass *hc = PCI_HOST_BRIDGE_CLASS(klass);

    hc->root_bus_path = i830m_host_root_bus_path;
    dc->realize = i830m_host_realize;
    dc->fw_name = "pci";
    device_class_set_props(dc, i830m_host_props);
    dc->user_creatable = false;
}

static const TypeInfo i830m_host_info = {
    .name          = TYPE_I830M_PCI_HOST,
    .parent        = TYPE_PCI_HOST_BRIDGE,
    .instance_size = sizeof(I830MHostState),
    .instance_init = i830m_host_initfn,
    .class_init    = i830m_host_class_init,
};

static void i830m_register_types(void)
{
    type_register_static(&i830m_info);
    type_register_static(&i830m_host_info);
}

type_init(i830m_register_types)
