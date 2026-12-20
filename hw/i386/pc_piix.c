/*
 * QEMU PC System Emulator
 *
 * Copyright (c) 2003-2004 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pci_bridge.h"
#include CONFIG_DEVICES

#include "qemu/units.h"
#include "qemu/option.h"
#include "hw/char/parallel-isa.h"
#include "hw/char/serial-isa.h"
#include "chardev/char.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/i386/x86.h"
#include "hw/i386/pc.h"
#include "hw/i386/apic.h"
#include "hw/pci-host/i440fx.h"
#include "hw/southbridge/piix.h"
#include "hw/acpi/piix4.h"
#include "hw/display/ramfb.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_ids.h"
#include "hw/usb/usb.h"
#include "net/net.h"
#include "qom/compat-properties.h"
#include "hw/ide/pci.h"
#include "hw/core/irq.h"
#include "system/kvm.h"
#include "system/system.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "monitor/qdev.h"
#include "hw/i386/kvm/clock.h"
#include "hw/core/sysbus.h"
#include "hw/i2c/smbus_eeprom.h"
#include "system/memory.h"
#include "hw/acpi/acpi.h"
#include "hw/vfio/types.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "system/xen.h"
#ifdef CONFIG_XEN
#include <xen/hvm/hvm_info_table.h>
#include "hw/xen/xen_pt.h"
#include "hw/xen/xen_igd.h"
#endif
#include "hw/xen/xen-x86.h"
#include "hw/xen/xen.h"
#include "migration/global_state.h"
#include "migration/misc.h"
#include "system/runstate.h"
#include "system/numa.h"
#include "hw/hyperv/vmbus-bridge.h"
#include "hw/mem/nvdimm.h"
#include "hw/uefi/var-service-api.h"
#include "hw/i386/acpi-build.h"
#include "target/i386/cpu.h"

#define XEN_IOAPIC_NUM_PIRQS 128ULL

static GlobalProperty pc_piix_compat_defaults[] = {
    { TYPE_RAMFB_DEVICE, "use-legacy-x86-rom", "true" },
    { TYPE_VFIO_PCI_NOHOTPLUG, "use-legacy-x86-rom", "true" },
};
static const size_t pc_piix_compat_defaults_len =
    G_N_ELEMENTS(pc_piix_compat_defaults);

/*
 * Return the global irq number corresponding to a given device irq
 * pin. We could also use the bus number to have a more precise mapping.
 */
static int pc_pci_slot_get_pirq(PCIDevice *pci_dev, int pci_intx)
{
    int slot_addend;
    slot_addend = PCI_SLOT(pci_dev->devfn) - 1;
    return (pci_intx + slot_addend) & 3;
}

static void piix_intx_routing_notifier_xen(PCIDevice *dev)
{
    int i;

    /* Scan for updates to PCI link routes. */
    for (i = 0; i < PIIX_NUM_PIRQS; i++) {
        const PCIINTxRoute route = pci_device_route_intx_to_irq(dev, i);
        const uint8_t v = route.mode == PCI_INTX_ENABLED ? route.irq : 0;
        xen_set_pci_link_route(i, v);
    }
}

/* PC hardware initialisation */
/*
 * A board's fixed PCI devices (bridges, embedded controllers, its own NIC),
 * made before the default VGA and pc_nic_init() take the first free slots
 * and before the remaining -nic/-net nic configurations become add-in
 * cards.  Returns the bus for the default VGA, or NULL for the root bus.
 * pc_ap500_init sets it.
 */
static PCIBus *(*pc_board_pci_init)(PCIBus *bus);

static void pc_init1(MachineState *machine, const char *pci_type,
                     int south_bridge_devfn,
                     const uint8_t *spd, int spd_size)
{
    PCMachineState *pcms = PC_MACHINE(machine);
    PCMachineClass *pcmc = PC_MACHINE_GET_CLASS(pcms);
    X86MachineState *x86ms = X86_MACHINE(machine);
    MemoryRegion *system_memory = get_system_memory();
    MemoryRegion *system_io = get_system_io();
    Object *phb;
    ISABus *isa_bus;
    Object *piix4_pm = NULL;
    qemu_irq smi_irq;
    GSIState *gsi_state;
    MemoryRegion *ram_memory;
    MemoryRegion *pci_memory = NULL;
    ram_addr_t lowmem;
    uint64_t hole64_size = 0;
    PCIDevice *pci_dev;
    DeviceState *dev;
    size_t i;

    assert(pcmc->pci_enabled);

    /*
     * Calculate ram split, for memory below and above 4G.  It's a bit
     * complicated for backward compatibility reasons ...
     *
     *  - Traditional split is 3.5G (lowmem = 0xe0000000).  This is the
     *    default value for max_ram_below_4g now.
     *
     *  - Then, to gigabyte align the memory, we move the split to 3G
     *    (lowmem = 0xc0000000).  But only in case we have to split in
     *    the first place, i.e. ram_size is larger than (traditional)
     *    lowmem.  And for new machine types (gigabyte_align = true)
     *    only, for live migration compatibility reasons.
     *
     *  - Next the max-ram-below-4g option was added, which allowed to
     *    reduce lowmem to a smaller value, to allow a larger PCI I/O
     *    window below 4G.  qemu doesn't enforce gigabyte alignment here,
     *    but prints a warning.
     *
     *  - Finally max-ram-below-4g got updated to also allow raising lowmem,
     *    so legacy non-PAE guests can get as much memory as possible in
     *    the 32bit address space below 4G.
     *
     *  - Note that Xen has its own ram setup code in xen_ram_init(),
     *    called via xen_hvm_init_pc().
     *
     * Examples:
     *    qemu -M pc-1.7 -m 4G    (old default)    -> 3584M low,  512M high
     *    qemu -M pc -m 4G        (new default)    -> 3072M low, 1024M high
     *    qemu -M pc,max-ram-below-4g=2G -m 4G     -> 2048M low, 2048M high
     *    qemu -M pc,max-ram-below-4g=4G -m 3968M  -> 3968M low (=4G-128M)
     */
    if (xen_enabled()) {
        xen_hvm_init_pc(pcms, &ram_memory);
    } else {
        ram_memory = machine->ram;
        if (!pcms->max_ram_below_4g) {
            pcms->max_ram_below_4g = 0xe0000000; /* default: 3.5G */
        }
        lowmem = pcms->max_ram_below_4g;
        if (machine->ram_size >= pcms->max_ram_below_4g) {
            if (pcmc->gigabyte_align) {
                if (lowmem > 0xc0000000) {
                    lowmem = 0xc0000000;
                }
                if (lowmem & (1 * GiB - 1)) {
                    warn_report("Large machine and max_ram_below_4g "
                                "(%" PRIu64 ") not a multiple of 1G; "
                                "possible bad performance.",
                                pcms->max_ram_below_4g);
                }
            }
        }

        if (machine->ram_size >= lowmem) {
            x86ms->above_4g_mem_size = machine->ram_size - lowmem;
            x86ms->below_4g_mem_size = lowmem;
        } else {
            x86ms->above_4g_mem_size = 0;
            x86ms->below_4g_mem_size = machine->ram_size;
        }
    }

    pc_machine_init_sgx_epc(pcms);
    x86_cpus_init(x86ms, pcmc->default_cpu_version);

    if (kvm_enabled()) {
        kvmclock_create(pcmc->kvmclock_create_always);
    }

    pci_memory = g_new(MemoryRegion, 1);
    memory_region_init(pci_memory, NULL, "pci", UINT64_MAX);

    phb = OBJECT(qdev_new(TYPE_I440FX_PCI_HOST_BRIDGE));
    object_property_add_child(OBJECT(machine), "i440fx", phb);
    object_property_set_link(phb, PCI_HOST_PROP_RAM_MEM,
                             OBJECT(ram_memory), &error_fatal);
    object_property_set_link(phb, PCI_HOST_PROP_PCI_MEM,
                             OBJECT(pci_memory), &error_fatal);
    object_property_set_link(phb, PCI_HOST_PROP_SYSTEM_MEM,
                             OBJECT(system_memory), &error_fatal);
    object_property_set_link(phb, PCI_HOST_PROP_IO_MEM,
                             OBJECT(system_io), &error_fatal);
    object_property_set_uint(phb, PCI_HOST_BELOW_4G_MEM_SIZE,
                             x86ms->below_4g_mem_size, &error_fatal);
    object_property_set_uint(phb, PCI_HOST_ABOVE_4G_MEM_SIZE,
                             x86ms->above_4g_mem_size, &error_fatal);
    object_property_set_str(phb, I440FX_HOST_PROP_PCI_TYPE, pci_type,
                            &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(phb), &error_fatal);

    pcms->pcibus = PCI_BUS(qdev_get_child_bus(DEVICE(phb), "pci.0"));
    pci_bus_map_irqs(pcms->pcibus,
                     xen_enabled() ? xen_pci_slot_get_pirq
                                   : pc_pci_slot_get_pirq);

    hole64_size = object_property_get_uint(phb,
                                           PCI_HOST_PROP_PCI_HOLE64_SIZE,
                                           &error_abort);

    /* allocate ram and load rom/bios */
    if (!xen_enabled()) {
        pc_memory_init(pcms, system_memory, pci_memory, hole64_size);
    } else {
        assert(machine->ram_size == x86ms->below_4g_mem_size +
                                    x86ms->above_4g_mem_size);

        pc_system_flash_cleanup_unused(pcms);
        if (machine->kernel_filename != NULL) {
            /* For xen HVM direct kernel boot, load linux here */
            xen_load_linux(pcms);
        }
    }

    gsi_state = pc_gsi_create(&x86ms->gsi, true);

    pci_dev = pci_new_multifunction(south_bridge_devfn, pcms->south_bridge);
    object_property_set_bool(OBJECT(pci_dev), "has-usb",
                             machine_usb(machine), &error_abort);
    object_property_set_bool(OBJECT(pci_dev), "has-acpi",
                             x86_machine_is_acpi_enabled(x86ms),
                             &error_abort);
    object_property_set_bool(OBJECT(pci_dev), "has-pic", false,
                             &error_abort);
    object_property_set_bool(OBJECT(pci_dev), "has-pit", false,
                             &error_abort);
    qdev_prop_set_uint32(DEVICE(pci_dev), "smb_io_base", 0xb100);
    object_property_set_bool(OBJECT(pci_dev), "smm-enabled",
                             x86_machine_is_smm_enabled(x86ms),
                             &error_abort);
    dev = DEVICE(pci_dev);
    for (i = 0; i < ISA_NUM_IRQS; i++) {
        qdev_connect_gpio_out_named(dev, "isa-irqs", i, x86ms->gsi[i]);
    }
    pci_realize_and_unref(pci_dev, pcms->pcibus, &error_fatal);

    if (xen_enabled()) {
        pci_device_set_intx_routing_notifier(
                    pci_dev, piix_intx_routing_notifier_xen);

        /*
         * Xen supports additional interrupt routes from the PCI devices to
         * the IOAPIC: the four pins of each PCI device on the bus are also
         * connected to the IOAPIC directly.
         * These additional routes can be discovered through ACPI.
         */
        pci_bus_irqs(pcms->pcibus, xen_intx_set_irq, pci_dev,
                     XEN_IOAPIC_NUM_PIRQS);
    }

    isa_bus = ISA_BUS(qdev_get_child_bus(DEVICE(pci_dev), "isa.0"));
    x86ms->rtc = ISA_DEVICE(object_resolve_path_component(OBJECT(pci_dev),
                                                          "rtc"));
    piix4_pm = object_resolve_path_component(OBJECT(pci_dev), "pm");
    dev = DEVICE(object_resolve_path_component(OBJECT(pci_dev), "ide"));
    pci_ide_create_devs(PCI_DEVICE(dev));
    pcms->idebus[0] = qdev_get_child_bus(dev, "ide.0");
    pcms->idebus[1] = qdev_get_child_bus(dev, "ide.1");


    if (x86ms->pic == ON_OFF_AUTO_ON || x86ms->pic == ON_OFF_AUTO_AUTO) {
        pc_i8259_create(isa_bus, gsi_state->i8259_irq);
    }

    ioapic_init_gsi(gsi_state, phb);

    if (tcg_enabled() || kvm_enabled()) {   /* kvm: x-kvm-ferr-poll */
        x86_register_ferr_irq(x86ms->gsi[13]);
    }

    {
        PCIBus *vga_bus = pcms->pcibus;

        if (pc_board_pci_init && pcms->pcibus) {
            PCIBus *b = pc_board_pci_init(pcms->pcibus);

            if (b) {
                vga_bus = b;
            }
        }
        pc_vga_init(isa_bus, vga_bus);
    }

    /* init basic PC hardware */
    pc_basic_device_init(pcms, isa_bus, x86ms->gsi, x86ms->rtc,
                         !MACHINE_CLASS(pcmc)->no_floppy, 0x4);

    pc_nic_init(pcmc, isa_bus, pcms->pcibus);

    if (piix4_pm) {
        smi_irq = qemu_allocate_irq(pc_acpi_smi_interrupt, first_cpu, 0);

        qdev_connect_gpio_out_named(DEVICE(piix4_pm), "smi-irq", 0, smi_irq);
        pcms->smbus = I2C_BUS(qdev_get_child_bus(DEVICE(piix4_pm), "i2c"));
        /* TODO: Populate SPD eeprom data (done for the ap500 machine).  */
        smbus_eeprom_init(pcms->smbus, 8, spd, spd_size);

        object_property_set_link(OBJECT(machine), PC_MACHINE_ACPI_DEVICE_PROP,
                                 piix4_pm, &error_abort);
    }

    if (machine->nvdimms_state->is_enabled) {
        nvdimm_init_acpi_state(machine->nvdimms_state, system_io,
                               x86_nvdimm_acpi_dsmio,
                               x86ms->fw_cfg, OBJECT(pcms));
    }
}

typedef enum PCSouthBridgeOption {
    PC_SOUTH_BRIDGE_OPTION_PIIX3,
    PC_SOUTH_BRIDGE_OPTION_PIIX4,
    PC_SOUTH_BRIDGE_OPTION_MAX,
} PCSouthBridgeOption;

static const QEnumLookup PCSouthBridgeOption_lookup = {
    .array = (const char *const[]) {
        [PC_SOUTH_BRIDGE_OPTION_PIIX3] = TYPE_PIIX3_DEVICE,
        [PC_SOUTH_BRIDGE_OPTION_PIIX4] = TYPE_PIIX4_PCI_DEVICE,
    },
    .size = PC_SOUTH_BRIDGE_OPTION_MAX
};

static int pc_get_south_bridge(Object *obj, Error **errp)
{
    PCMachineState *pcms = PC_MACHINE(obj);
    int i;

    for (i = 0; i < PCSouthBridgeOption_lookup.size; i++) {
        if (g_strcmp0(PCSouthBridgeOption_lookup.array[i],
                      pcms->south_bridge) == 0) {
            return i;
        }
    }

    error_setg(errp, "Invalid south bridge value set");
    return 0;
}

static void pc_set_south_bridge(Object *obj, int value, Error **errp)
{
    PCMachineState *pcms = PC_MACHINE(obj);

    if (value < 0) {
        error_setg(errp, "Value can't be negative");
        return;
    }

    if (value >= PCSouthBridgeOption_lookup.size) {
        error_setg(errp, "Value too big");
        return;
    }

    pcms->south_bridge = PCSouthBridgeOption_lookup.array[value];
}

#ifdef CONFIG_XEN
static void pc_xen_hvm_init(MachineState *machine)
{
    PCMachineState *pcms = PC_MACHINE(machine);

    if (!xen_enabled()) {
        error_report("xenfv machine requires the xen accelerator");
        exit(1);
    }

    pc_init1(machine, xen_igd_gfx_pt_enabled()
                      ? TYPE_IGD_PASSTHROUGH_I440FX_PCI_DEVICE
                      : TYPE_I440FX_PCI_DEVICE, -1, NULL, 0);

    xen_igd_reserve_slot(pcms->pcibus);
    pci_create_simple(pcms->pcibus, -1, "xen-platform");
}
#endif

static void pc_i440fx_init(MachineState *machine)
{
    pc_init1(machine, TYPE_I440FX_PCI_DEVICE, -1, NULL, 0);
}

/*
 * Compaq Professional Workstation AP500 ("LAREDO"): the board the Hollywood
 * unit runs on, for booting its own System ROM instead of SeaBIOS.
 * The ROM addresses the PIIX4 at device 20 (00:14.0-.3), as on the real board.
 * Board-specific hardware (440BX, Super I/O, SPD, IRQ wiring) is added here
 * step by step; see PrevueWork hollywood_work/ref/ap500.md.
 */
#define AP500_SOUTH_BRIDGE_DEVFN PCI_DEVFN(20, 0)

/*
 * INTx wiring from the System ROM's own $PIR table (image 0x51690 and
 * 0x6de20, identical): PIRQ link per INTA..INTD, 0..3 = PIRQA..PIRQD.
 * Devices not listed fall back to QEMU's usual swizzle.
 */
static const struct {
    uint8_t slot;
    uint8_t link[4];
} ap500_pirq_table[] = {
    { 1,  { 2, 0, 2, 0 } },   /* AGP bridge (QEMU: the VGA) */
    { 11, { 0, 0, 0, 0 } },   /* embedded Symbios SCSI */
    { 12, { 1, 1, 1, 1 } },   /* embedded NIC */
    { 13, { 1, 2, 3, 0 } },   /* PCI slot 3 */
    { 14, { 3, 0, 1, 2 } },   /* PCI slot 2 */
    { 15, { 2, 3, 0, 1 } },   /* PCI slot 1 */
    { 16, { 0, 1, 2, 3 } },   /* PCI slot 5 */
    { 20, { 0, 1, 2, 3 } },   /* PIIX4 */
};

/*
 * PCI interrupt lines on the -M ap500 bus. 0..3 are the PIRQA..D links;
 * on the real board they also reach I/O APIC pins 16..19. The embedded
 * devices have a dedicated I/O APIC pin as well as a PIRQ link (the ROM's
 * MP table: NIC pin 20, SCSI pin 21, AGP INTA/INTB pins 22/23), so each
 * gets its own line here that drives both.
 */
enum {
    AP500_LINE_SCSI = 4,    /* 00:0b INTx -> PIRQA + I/O APIC 21 */
    AP500_LINE_NIC,         /* 00:0c INTx -> PIRQB + I/O APIC 20 */
    AP500_LINE_AGP_A,       /* 00:01 INTA/C -> PIRQC + I/O APIC 22 */
    AP500_LINE_AGP_B,       /* 00:01 INTB/D -> PIRQA + I/O APIC 23 */
    AP500_NUM_LINES,
};

static const struct {
    uint8_t pirq;
    uint8_t gsi;
} ap500_direct_lines[AP500_NUM_LINES - 4] = {
    [AP500_LINE_SCSI - 4]  = { 0, 21 },
    [AP500_LINE_NIC - 4]   = { 1, 20 },
    [AP500_LINE_AGP_A - 4] = { 2, 22 },
    [AP500_LINE_AGP_B - 4] = { 0, 23 },
};

typedef struct AP500IrqState {
    PCIBus *bus;
    pci_set_irq_fn piix_set_irq;    /* the PIIX's PIRQ handler */
    void *piix_opaque;
    qemu_irq *gsi;
} AP500IrqState;

static AP500IrqState ap500_irq;

static void ap500_set_pci_irq(void *opaque, int line, int level)
{
    AP500IrqState *st = opaque;
    int pirq, i, pirq_level, slot_level;

    if (line >= 4) {
        qemu_set_irq(st->gsi[ap500_direct_lines[line - 4].gsi], level);
        pirq = ap500_direct_lines[line - 4].pirq;
    } else {
        pirq = line;
    }
    /* I/O APIC 16..19: devices wired to the PIRQ link itself */
    slot_level = pci_bus_get_irq_level(st->bus, pirq);
    qemu_set_irq(st->gsi[16 + pirq], slot_level);
    /* PIC path through the PIIX router: everything on that link */
    pirq_level = slot_level;
    for (i = 4; i < AP500_NUM_LINES; i++) {
        if (ap500_direct_lines[i - 4].pirq == pirq) {
            pirq_level |= pci_bus_get_irq_level(st->bus, i);
        }
    }
    st->piix_set_irq(st->piix_opaque, pirq, pirq_level);
}

/*
 * Revision and class codes of the original box (lspci of a real AP500 with
 * its Tulsa card, ref/ap500.md), applied once every device exists so that
 * the models stay as they are for other machines. Class matters to the
 * ROM: it gives no resources to extra VGA-class devices, which is what
 * QEMU's V2200s claimed to be.
 */
static const struct {
    uint16_t vendor, device;
    uint8_t revision;
    uint16_t class_id;          /* 0 = keep */
    uint16_t sub_vendor, sub_id;    /* sub_vendor 0 = keep, FFFFh = zero */
} ap500_pci_ids[] = {
    /*
     * Intel 82443BX/PIIX4 have no subsystem ID registers: they read 0, not
     * QEMU's default 1AF4:1100.
     */
    { 0x8086, 0x7190, 0x03, 0, 0xffff },        /* 440BX host bridge */
    { 0x8086, 0x7110, 0x02, 0, 0xffff },        /* PIIX4 ISA */
    { 0x8086, 0x7111, 0x01, 0, 0xffff },        /* PIIX4 IDE */
    { 0x8086, 0x7112, 0x01, 0, 0xffff },        /* PIIX4 USB */
    { 0x8086, 0x7113, 0x02, 0, 0xffff },        /* PIIX4 ACPI */
    { 0x1000, 0x000f, 0x04, 0 },        /* Symbios 53C875 */
    /*
     * 82558 = Compaq NC3161 embedded. Compaq's N100NT.SYS accepts only
     * subsystem vendor 0E11h, 8086h or 0 (else NDIS C0001391h, "does not
     * support the configuration"). The subsystem IDs come from the
     * device's x-ssvid/x-ssid (the real chip loads them from its EEPROM):
     * NC3161 embedded 0E11:B0C6, NC3121 add-in 0E11:B0D7 (pci.ids).
     */
    { 0x8086, 0x1229, 0x05, 0 },
    /*
     * RIVA TNT on AGP.  nv4-vga loads the subsystem ID from the VBIOS as
     * the chip does (offset 54h; every STB 1.01/1.10 image: 10B4:274D, the
     * "STB SYSTEMS" Computer Setup lists for Bus 1 Dev 0), so another
     * board's VBIOS brings its own.
     */
    { 0x10de, 0x0020, 0x04, 0 },
    { 0x10b4, 0x0100, 0x05, 0 },        /* STB Tulsa bridge */
    { 0x10b4, 0x0101, 0x05, 0x0400 },   /* STB Tulsa ATU: multimedia video */
    { 0x1131, 0x7146, 0x01, 0x0480 },   /* SAA7146: multimedia, other */
    { 0x1163, 0x2000, 0x06, 0x0480 },   /* V2200: multimedia, other */
};

static void ap500_fix_ids_dev(PCIBus *bus, PCIDevice *d, void *opaque)
{
    uint16_t ven = pci_get_word(d->config + PCI_VENDOR_ID);
    uint16_t dev = pci_get_word(d->config + PCI_DEVICE_ID);
    size_t i;

    for (i = 0; i < ARRAY_SIZE(ap500_pci_ids); i++) {
        if (ap500_pci_ids[i].vendor == ven && ap500_pci_ids[i].device == dev) {
            d->config[PCI_REVISION_ID] = ap500_pci_ids[i].revision;
            if (ap500_pci_ids[i].sub_vendor == 0xffff) {
                pci_set_word(d->config + PCI_SUBSYSTEM_VENDOR_ID, 0);
                pci_set_word(d->config + PCI_SUBSYSTEM_ID, 0);
            } else if (ap500_pci_ids[i].sub_vendor) {
                pci_set_word(d->config + PCI_SUBSYSTEM_VENDOR_ID,
                             ap500_pci_ids[i].sub_vendor);
                pci_set_word(d->config + PCI_SUBSYSTEM_ID,
                             ap500_pci_ids[i].sub_id);
            }
            if (ap500_pci_ids[i].class_id) {
                pci_config_set_class(d->config, ap500_pci_ids[i].class_id);
                d->config[PCI_CLASS_PROG] = 0;
            }
        }
    }
}

static void ap500_fix_ids_bus(PCIBus *bus, void *opaque)
{
    pci_for_each_device_under_bus(bus, ap500_fix_ids_dev, NULL);
}

static void ap500_machine_done(Notifier *n, void *opaque)
{
    pci_for_each_bus(ap500_irq.bus, ap500_fix_ids_bus, NULL);
}

static Notifier ap500_machine_done_notifier = {
    .notify = ap500_machine_done,
};

static int ap500_pci_slot_get_pirq(PCIDevice *pci_dev, int pci_intx)
{
    int slot = PCI_SLOT(pci_dev->devfn);
    size_t i;

    switch (slot) {
    case 11:
        return AP500_LINE_SCSI;
    case 12:
        return AP500_LINE_NIC;
    case 1:
        return (pci_intx & 1) ? AP500_LINE_AGP_B : AP500_LINE_AGP_A;
    }
    for (i = 0; i < ARRAY_SIZE(ap500_pirq_table); i++) {
        if (ap500_pirq_table[i].slot == slot) {
            return ap500_pirq_table[i].link[pci_intx & 3];
        }
    }
    return pc_pci_slot_get_pirq(pci_dev, pci_intx);
}
#define AP500_SPD_SIZE 256 /* SMBUS_EEPROM_SIZE, private to smbus_eeprom.c */

/*
 * SPD for the DIMM slots (SMBus 0x50-0x53; the ROM reads byte 5 of each).
 * The AP500 takes 100 MHz registered ECC SDRAM DIMMs of 64/128/256 MB
 * (QuickSpecs 1999). This is a synthesised JEDEC SDR SPD for such a module,
 * not a dump of a Compaq part: x8 SDRAMs, 4 internal banks, 4096 rows,
 * 128 MB per module row (512 cols = 64 MB), 72-bit wide, PC100 timings.
 */
/* -M ap500,dimms=...,dimm-type=... (one machine instance per process) */
static char *ap500_dimms;
static char *ap500_dimm_type;
/* -M ap500,eeprom=,cmos=: drive ids or block nodes for the board's NVRAM */
static char *ap500_eeprom;
static char *ap500_cmos;
/* -M ap500,eeprom-file=,cmos-file=: the same, as raw image files */
static char *ap500_eeprom_file;
static char *ap500_cmos_file;
/* -M ap500-tvguide: the board as a TV Guide unit (pc_ap500_tvguide_init) */
static bool ap500_tvguide;

enum { AP500_DIMM_REG_ECC, AP500_DIMM_ECC, AP500_DIMM_UNBUF };

static void ap500_spd_fill(uint8_t *spd, unsigned module_mb, int type)
{
    unsigned cols = module_mb == 64 ? 9 : 10;
    unsigned rows = module_mb == 256 ? 2 : 1;
    unsigned row_mb = module_mb / rows;
    int i;
    uint8_t sum = 0;

    memset(spd, 0, AP500_SPD_SIZE);
    spd[0] = 128;           /* bytes written by the module maker */
    spd[1] = 8;             /* log2 EEPROM size: 256 */
    spd[2] = SDR;           /* memory type: SDRAM */
    spd[3] = 12;            /* row address bits */
    spd[4] = cols;          /* column address bits */
    spd[5] = rows;          /* module rows (physical banks) */
    spd[6] = type == AP500_DIMM_UNBUF ? 64 : 72;    /* data width */
    spd[7] = 0;
    spd[8] = 0x01;          /* interface: LVTTL */
    spd[9] = 0xa0;          /* tCK at max CL: 10 ns */
    spd[10] = 0x60;         /* tAC: 6 ns */
    spd[11] = type == AP500_DIMM_UNBUF ? 0x00 : 0x02;   /* ECC or none */
    spd[12] = 0x80;         /* refresh: 15.625 us, self refresh */
    spd[13] = 8;            /* primary SDRAM width */
    spd[14] = type == AP500_DIMM_UNBUF ? 0 : 8;     /* ECC SDRAM width */
    spd[15] = 0x01;         /* tCCD: 1 clock */
    spd[16] = 0x8f;         /* burst lengths 1,2,4,8,page */
    spd[17] = 4;            /* internal banks */
    spd[18] = 0x06;         /* CAS latencies 2,3 */
    spd[19] = 0x01;         /* CS latency 0 */
    spd[20] = 0x01;         /* WE latency 0 */
    spd[21] = type == AP500_DIMM_REG_ECC ? 0x1f : 0x00; /* registered + PLL */
    spd[22] = 0x0e;         /* device attributes */
    spd[23] = 0xa0;         /* tCK at CL-1 */
    spd[24] = 0x60;         /* tAC at CL-1 */
    spd[27] = 20;           /* tRP ns */
    spd[28] = 15;           /* tRRD ns */
    spd[29] = 20;           /* tRCD ns */
    spd[30] = 50;           /* tRAS ns */
    spd[31] = row_mb / 4;   /* density per row: bit n = 4 MB << n */
    spd[32] = 0x20;         /* address/command setup */
    spd[33] = 0x10;         /* address/command hold */
    spd[34] = 0x20;         /* data setup */
    spd[35] = 0x10;         /* data hold */
    spd[62] = 0x12;         /* SPD revision 1.2 */
    for (i = 0; i < 63; i++) {
        sum += spd[i];
    }
    spd[63] = sum;
    spd[126] = 0x64;        /* Intel spec frequency: 100 MHz */
    spd[127] = 0x85;        /* Intel spec: CL2/CL3, clock 0-3, ... */
}

/*
 * PCI master abort: on the real board a memory read nobody claims (above the
 * top of DRAM, say) returns all ones. QEMU's PCI memory space reads 0 there.
 * The AP500 ROM's memory test reads just past the top of DRAM and reported
 * "10000000 01 201-Memory Error" with -m 256 (TULSA.md 212).
 */
static uint64_t ap500_master_abort_read(void *opaque, hwaddr addr,
                                        unsigned size)
{
    return ~0ULL;
}

static void ap500_master_abort_write(void *opaque, hwaddr addr, uint64_t val,
                                     unsigned size)
{
}

static const MemoryRegionOps ap500_master_abort_ops = {
    .read = ap500_master_abort_read,
    .write = ap500_master_abort_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
};

/*
 * The embedded Compaq NC3161 Fast Ethernet: an Intel 82558 (rev 05, set at
 * machine-done) at 00:0c, wired to I/O APIC pin 20, with no option ROM of
 * its own.  Its EEPROM gives subsystem 0E11:B0C6, which Compaq's N100NT.SYS
 * needs (ap500_pci_ids).  It takes the first -nic/-net nic with no model=
 * (QEMU's default NIC included), or one given model=i82558b or
 * model=nc3161; any others become add-in cards in the free slots.  With
 * -nodefaults and no such -nic the slot is left for an explicit -device.
 */
static void ap500_nic_new(PCIBus *bus, int devfn, NICInfo *nd,
                          uint32_t ssid, uint8_t unit_mac)
{
    /* QEMU's own 52:54:00:12:34:xx, given to a -nic with no mac= */
    static const uint8_t qemu_auto[5] = { 0x52, 0x54, 0x00, 0x12, 0x34 };
    PCIDevice *nic;

    /*
     * A TV Guide unit's NICs carry the unit's Compaq addresses
     * (00:08:C7:8F:08:64 embedded, :65 the NC3121, from the unit the
     * Hollywood image came from); a mac= of one's own still wins.
     */
    if (ap500_tvguide &&
        !memcmp(nd->macaddr.a, qemu_auto, sizeof(qemu_auto))) {
        const uint8_t mac[6] = { 0x00, 0x08, 0xc7, 0x8f, 0x08, unit_mac };

        memcpy(nd->macaddr.a, mac, sizeof(mac));
    }
    nic = pci_new(devfn, "i82558b");
    qdev_set_nic_properties(DEVICE(nic), nd);
    qdev_prop_set_uint32(DEVICE(nic), "x-ssvid", 0x0e11);
    qdev_prop_set_uint32(DEVICE(nic), "x-ssid", ssid);
    qdev_prop_set_string(DEVICE(nic), "romfile", "");
    pci_realize_and_unref(nic, bus, &error_fatal);
}

static void ap500_nic_init(PCIBus *bus)
{
    NICInfo *nd = qemu_find_nic_info("i82558b", true, "nc3161");

    if (nd) {
        ap500_nic_new(bus, PCI_DEVFN(12, 0), nd, 0xb0c6, 0x64);
    }
}

/*
 * What a TV Guide unit added to the board (ref/ap500.md, lspci of a field
 * unit): a Compaq NC3121 (82558, subsystem 0E11:B0D7) in slot 2 at 00:0e,
 * fed by the second -nic, ahead of QEMU's own NICs ...
 */
static void ap500_tvguide_pci_init(PCIBus *bus)
{
    NICInfo *nd = qemu_find_nic_info("i82558b", true, "nc3121");

    if (nd) {
        ap500_nic_new(bus, PCI_DEVFN(14, 0), nd, 0xb0d7, 0x65);
    }
}

/*
 * ... and the STB Tulsa in slot 1 at 00:0f, made with QEMU's defaults on
 * builds that have it (the tulsa branches); video-file= / video-listen=
 * come from -global stb-tulsa.  It goes in after the board is up: its two
 * Verites are graphic consoles, and made before the NV4 they would take
 * consoles 0 and 1 from it.
 */
static void ap500_tvguide_tulsa_init(PCIBus *bus)
{
    if (defaults_enabled() && module_object_class_by_name("stb-tulsa")) {
        /* multifunction: its ATU is 00:0f.1 (pci_new would clear the bit) */
        PCIDevice *tulsa = pci_new_multifunction(PCI_DEVFN(15, 0),
                                                 "stb-tulsa");

        qdev_set_id(DEVICE(tulsa), g_strdup("tulsa"), &error_fatal);
        pci_realize_and_unref(tulsa, bus, &error_fatal);
    }
}

/*
 * The device numbers the board has (the ROM's $PIR table, ap500_pirq_table):
 * host bridge, AGP bridge, embedded SCSI and NIC, the four PCI slots and the
 * PIIX4.  The rest are reserved, so a device with no addr= goes in a real
 * slot (13 = slot 3, 14 = slot 2, 15 = slot 1, 16 = slot 5, in that order)
 * where the ROM routes its interrupts, not at 00:02 with none.
 */
#define AP500_PCI_SLOTS ((1u << 0) | (1u << 1) | (1u << 11) | (1u << 12) | \
                         (1u << 13) | (1u << 14) | (1u << 15) | (1u << 16) | \
                         (1u << 20))

/*
 * The board's own PCI devices, ahead of the default VGA and NICs.  The
 * default VGA goes on the AGP bus, as the units' STB Velocity 4400 did.
 */
static PCIBus *ap500_board_pci_init(PCIBus *bus)
{
    /* 82443BX AGP bridge at 00:01; its bus is "agp" for -device ...,bus=agp */
    PCIDevice *agp = pci_new(PCI_DEVFN(1, 0), TYPE_I440BX_AGP_BRIDGE);
    PCIBus *agp_bus;

    pci_bus_set_slot_reserved_mask(bus, ~AP500_PCI_SLOTS);
    qdev_set_id(DEVICE(agp), g_strdup("agp"), &error_fatal);
    pci_realize_and_unref(agp, bus, &error_fatal);
    agp_bus = pci_bridge_get_sec_bus(PCI_BRIDGE(agp));
    pci_bus_set_slot_reserved_mask(agp_bus, ~1u);   /* one AGP card */

    /*
     * The embedded Wide-Ultra SCSI controller every AP500 has (QuickSpecs:
     * "integrated Wide-Ultra SCSI and integrated EIDE on all models"):
     * a Symbios 53C875 at 00:0b, whose option ROM is in the System ROM.
     * It is the machine's if=scsi bus.  Made with QEMU's defaults, or
     * when there are if=scsi drives; with -nodefaults and no such
     * drive the slot is left for an explicit -device (the hollywood
     * profiles add it themselves as scsi0 at addr=0x0b).
     */
    if (defaults_enabled() || drive_get_max_bus(IF_SCSI) >= 0) {
        PCIDevice *scsi = pci_new(PCI_DEVFN(11, 0), "lsi53c875");
        qdev_set_id(DEVICE(scsi), g_strdup("scsi0"), &error_fatal);
        pci_realize_and_unref(scsi, bus, &error_fatal);
        lsi53c8xx_handle_legacy_cmdline(DEVICE(scsi));
    }
    ap500_nic_init(bus);
    if (ap500_tvguide) {
        ap500_tvguide_pci_init(bus);
    }
    return agp_bus;
}

/*
 * The board's two serial ports and its parallel port (QuickSpecs: serial 2,
 * parallel 1), which the ROM enables in the PC87307 and its PnP BIOS reports
 * (COM1 3F8h/IRQ4, COM2 2F8h/IRQ3, LPT1 378h/IRQ7 as ECP). The ones no
 * -serial / -parallel gave a backend for are made with a null one, so the
 * guest finds the hardware the ROM tells it about; with -nodefaults they
 * stay as given, as the embedded SCSI and NIC do.
 */
static void ap500_board_ports(void)
{
    ISABus *isa = ISA_BUS(object_resolve_path_type("", TYPE_ISA_BUS, NULL));

    if (!defaults_enabled()) {
        return;
    }
    for (int i = 0; i < 2; i++) {
        if (!serial_hd(i)) {
            ISADevice *d = isa_new(TYPE_ISA_SERIAL);
            g_autofree char *id = g_strdup_printf("ap500-com%d", i + 1);

            qdev_prop_set_uint32(DEVICE(d), "index", i);
            qdev_prop_set_chr(DEVICE(d), "chardev",
                              qemu_chr_new(id, "null", NULL));
            isa_realize_and_unref(d, isa, &error_fatal);
        }
    }
    if (!parallel_hds[0]) {
        ISADevice *d = isa_new(TYPE_ISA_PARALLEL);

        qdev_prop_set_uint32(DEVICE(d), "index", 0);
        qdev_prop_set_chr(DEVICE(d), "chardev",
                          qemu_chr_new("ap500-lpt1", "null", NULL));
        isa_realize_and_unref(d, isa, &error_fatal);
    }
    /* integrated ESS ES1869 PnP AudioDrive, found by POST's isolation */
    if (!object_resolve_path_type("", "es1869", NULL)) {
        isa_create_simple(isa, "es1869");
    }
    /* a TV Guide unit's Sealevel 3096 digital I/O card, at 300h */
    if (ap500_tvguide && module_object_class_by_name("sealevel-3096")) {
        ISADevice *d = isa_new("sealevel-3096");

        qdev_set_id(DEVICE(d), g_strdup("dio"), &error_fatal);
        qdev_prop_set_uint32(DEVICE(d), "iobase", 0x300);
        isa_realize_and_unref(d, isa, &error_fatal);
    }
}

/*
 * eeprom-file= / cmos-file=: open the image as a raw drive named after the
 * device, for the eeprom= / cmos= path to find.
 */
static char *ap500_nvram_drive(const char *what, const char *file,
                               const char *given)
{
    g_autofree char *id = g_strdup_printf("ap500-%s", what);
    QemuOpts *opts;

    if (given) {
        error_report("ap500: give %s= or %s-file=, not both", what, what);
        exit(1);
    }
    opts = drive_add(IF_NONE, -1, file, "format=raw");
    qemu_opts_set_id(opts, g_strdup(id));
    drive_new(opts, IF_NONE, &error_fatal);
    return g_steal_pointer(&id);
}

static void pc_ap500_init(MachineState *machine)
{
    uint8_t spd[4 * AP500_SPD_SIZE];
    unsigned mb = machine->ram_size / MiB;
    unsigned module_mb, nmod, i;

    unsigned slot_mb[4] = { 0 };
    unsigned total = 0;
    int type = AP500_DIMM_REG_ECC;

    if (machine->ram_size % MiB) {
        error_report("ap500: -m must be a whole number of MB");
        exit(1);
    }
    if (ap500_dimm_type) {
        if (!strcmp(ap500_dimm_type, "registered-ecc")) {
            type = AP500_DIMM_REG_ECC;
        } else if (!strcmp(ap500_dimm_type, "ecc")) {
            type = AP500_DIMM_ECC;
        } else if (!strcmp(ap500_dimm_type, "unbuffered")) {
            type = AP500_DIMM_UNBUF;
        } else {
            error_report("ap500: dimm-type must be registered-ecc, ecc or "
                         "unbuffered");
            exit(1);
        }
    }
    if (ap500_dimms && *ap500_dimms) {
        /*
         * dimms=128:128[:0:0] (or 128/128; "," works too but must be doubled
         * inside -M): module size per slot (DIMM 1-4), 0 = empty
         */
        gchar **v = g_strsplit_set(ap500_dimms, ",:/", -1);

        nmod = g_strv_length(v);
        if (nmod > 4) {
            error_report("ap500: dimms= takes at most 4 slots");
            exit(1);
        }
        for (i = 0; i < nmod; i++) {
            slot_mb[i] = strtoul(v[i], NULL, 0);
            if (slot_mb[i] && slot_mb[i] != 64 && slot_mb[i] != 128 &&
                slot_mb[i] != 256) {
                error_report("ap500: DIMM %u: %u MB (64, 128, 256 or 0)",
                             i + 1, slot_mb[i]);
                exit(1);
            }
            total += slot_mb[i];
        }
        g_strfreev(v);
        if (total != mb) {
            error_report("ap500: dimms= adds up to %u MB but -m is %u MB",
                         total, mb);
            exit(1);
        }
        nmod = 4;
    } else {
        if (mb == 64 || mb == 128) {
            module_mb = mb;
            nmod = 1;
        } else if (mb % 256 == 0 && mb >= 256 && mb <= 1024) {
            module_mb = 256;
            nmod = mb / 256;
        } else {
            error_report("ap500: -m must be 64, 128 or 256..1024 in 256 MB "
                         "steps, or give the slots with dimms=");
            exit(1);
        }
        for (i = 0; i < nmod; i++) {
            slot_mb[i] = module_mb;
        }
    }
    memset(spd, 0, sizeof(spd));
    for (i = 0; i < nmod; i++) {
        if (slot_mb[i]) {
            ap500_spd_fill(spd + i * AP500_SPD_SIZE, slot_mb[i], type);
        }
    }
    /*
     * The board's NVRAM: the ASIC's I2C EEPROM and the RTC's battery-backed
     * CMOS (0Eh-7Fh, plus the PIIX4's upper bank in a 256-byte file).  The
     * devices are made later, deep in the south bridge for the RTC, so
     * this goes the way -global would.
     */
    if (ap500_eeprom_file) {
        ap500_eeprom = ap500_nvram_drive("eeprom", ap500_eeprom_file,
                                         ap500_eeprom);
    }
    if (ap500_cmos_file) {
        ap500_cmos = ap500_nvram_drive("cmos", ap500_cmos_file, ap500_cmos);
    }
    if (ap500_eeprom) {
        object_register_sugar_prop("ap500-asic", "eeprom", ap500_eeprom,
                                   false);
    }
    if (ap500_cmos) {
        object_register_sugar_prop("mc146818rtc", "x-nvram", ap500_cmos,
                                   false);
    }
    /*
     * The PIIX4E's USB function (00:14.2, two ports on the rear panel,
     * QuickSpecs) is on the board; usb=off still leaves it out.
     */
    if (!machine->usb_disabled) {
        machine->usb = true;
    }
    /* the PC87307's parallel port is ECP-capable (BIOS PnP: *PNP0401) */
    object_register_sugar_prop(TYPE_ISA_PARALLEL, "x-ecp", "on", false);
    pc_board_pci_init = ap500_board_pci_init;
    pc_init1(machine, TYPE_I440BX_PCI_DEVICE, AP500_SOUTH_BRIDGE_DEVFN,
             spd, nmod * AP500_SPD_SIZE);
    ap500_board_ports();
    {
        PCIBus *bus = PC_MACHINE(machine)->pcibus;

        ap500_irq.bus = bus;
        ap500_irq.piix_set_irq = bus->set_irq;
        ap500_irq.piix_opaque = bus->irq_opaque;
        ap500_irq.gsi = X86_MACHINE(machine)->gsi;
        pci_bus_irqs(bus, ap500_set_pci_irq, &ap500_irq, AP500_NUM_LINES);
        pci_bus_map_irqs(bus, ap500_pci_slot_get_pirq);

        qemu_add_machine_init_done_notifier(&ap500_machine_done_notifier);
    }

    isa_create_simple(ISA_BUS(object_resolve_path_type("", TYPE_ISA_BUS,
                                                       NULL)),
                      "ap500-sio");
    {
        /* power switch: ASIC event register -> PIIX4 EXTSMI# */
        ISADevice *asic = isa_create_simple(
            ISA_BUS(object_resolve_path_type("", TYPE_ISA_BUS, NULL)),
            "ap500-asic");
        Object *pm = object_resolve_path_type("", TYPE_PIIX4_PM, NULL);

        if (pm) {
            qdev_connect_gpio_out_named(DEVICE(asic), "extsmi", 0,
                qdev_get_gpio_in_named(DEVICE(pm), "extsmi", 0));
        }
    }
    {
        Object *phb = object_resolve_path("/machine/i440fx", NULL);
        MemoryRegion *pci_mem = MEMORY_REGION(
            object_property_get_link(phb, PCI_HOST_PROP_PCI_MEM,
                                     &error_abort));
        MemoryRegion *abort_mr = g_new(MemoryRegion, 1);

        memory_region_init_io(abort_mr, OBJECT(machine),
                              &ap500_master_abort_ops, NULL,
                              "ap500-pci-master-abort", 4 * GiB);
        memory_region_add_subregion_overlap(pci_mem, 0, abort_mr, -1000);

        /*
         * QEMU's "pc.rom" (C0000-DFFFF, zero-filled, priority 1) hides the
         * unclaimed expansion-ROM space. The AP500 ROM looks for a run of
         * FFh there before placing an option ROM (its embedded SCSI ROM
         * included) and deletes the device's entry when it finds none.
         * Disable it so that space falls through to the master abort.
         */
        MemoryRegion *sub;
        QTAILQ_FOREACH(sub, &pci_mem->subregions, subregions_link) {
            if (!strcmp(memory_region_name(sub), "pc.rom")) {
                memory_region_set_enabled(sub, false);
                break;
            }
        }
    }
}

#define DEFINE_I440FX_MACHINE(major, minor) \
    DEFINE_PC_VER_MACHINE(pc_i440fx, "pc-i440fx", pc_i440fx_init, false, NULL, major, minor);

#define DEFINE_I440FX_MACHINE_AS_LATEST(major, minor) \
    DEFINE_PC_VER_MACHINE(pc_i440fx, "pc-i440fx", pc_i440fx_init, true, "pc", major, minor);

static void pc_i440fx_machine_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);
    ObjectClass *oc = OBJECT_CLASS(m);
    pcmc->default_south_bridge = TYPE_PIIX3_DEVICE;
    pcmc->pci_root_uid = 0;
    pcmc->default_cpu_version = 1;

    m->family = "pc_piix";
    m->desc = "Standard PC (i440FX + PIIX, 1996)";
    m->default_machine_opts = "firmware=bios-256k.bin";
    m->default_display = "std";
    m->default_nic = "e1000";
    m->no_floppy = !module_object_class_by_name(TYPE_ISA_FDC);
    m->no_parallel = !module_object_class_by_name(TYPE_ISA_PARALLEL);
    machine_class_allow_dynamic_sysbus_dev(m, TYPE_RAMFB_DEVICE);
    machine_class_allow_dynamic_sysbus_dev(m, TYPE_VMBUS_BRIDGE);
    machine_class_allow_dynamic_sysbus_dev(m, TYPE_UEFI_VARS_X64);

    object_class_property_add_enum(oc, "x-south-bridge", "PCSouthBridgeOption",
                                   &PCSouthBridgeOption_lookup,
                                   pc_get_south_bridge,
                                   pc_set_south_bridge);
    object_class_property_set_description(oc, "x-south-bridge",
                                     "Use a different south bridge than PIIX3");
    compat_props_add(m->compat_props,
                     pc_piix_compat_defaults, pc_piix_compat_defaults_len);
}

static void pc_i440fx_machine_11_2_options(MachineClass *m)
{
    pc_i440fx_machine_options(m);
}

DEFINE_I440FX_MACHINE_AS_LATEST(11, 2);

static void pc_i440fx_machine_11_1_options(MachineClass *m)
{
    pc_i440fx_machine_11_2_options(m);
    compat_props_add(m->compat_props, hw_compat_11_1, hw_compat_11_1_len);
    compat_props_add(m->compat_props, pc_compat_11_1, pc_compat_11_1_len);
}

DEFINE_I440FX_MACHINE(11, 1);

static void pc_i440fx_machine_11_0_options(MachineClass *m)
{
    pc_i440fx_machine_11_1_options(m);
    compat_props_add(m->compat_props, hw_compat_11_0, hw_compat_11_0_len);
    compat_props_add(m->compat_props, pc_compat_11_0, pc_compat_11_0_len);
}

DEFINE_I440FX_MACHINE(11, 0);

static void pc_i440fx_machine_10_2_options(MachineClass *m)
{
    pc_i440fx_machine_11_0_options(m);
    compat_props_add(m->compat_props, hw_compat_10_2, hw_compat_10_2_len);
    compat_props_add(m->compat_props, pc_compat_10_2, pc_compat_10_2_len);
}

DEFINE_I440FX_MACHINE(10, 2);

static void pc_i440fx_machine_10_1_options(MachineClass *m)
{
    pc_i440fx_machine_10_2_options(m);
    m->smbios_memory_device_size = 2047 * TiB;
    compat_props_add(m->compat_props, hw_compat_10_1, hw_compat_10_1_len);
    compat_props_add(m->compat_props, pc_compat_10_1, pc_compat_10_1_len);
}

DEFINE_I440FX_MACHINE(10, 1);

static void pc_i440fx_machine_10_0_options(MachineClass *m)
{
    pc_i440fx_machine_10_1_options(m);
    compat_props_add(m->compat_props, hw_compat_10_0, hw_compat_10_0_len);
    compat_props_add(m->compat_props, pc_compat_10_0, pc_compat_10_0_len);
}

DEFINE_I440FX_MACHINE(10, 0);

static void pc_i440fx_machine_9_2_options(MachineClass *m)
{
    pc_i440fx_machine_10_0_options(m);
    compat_props_add(m->compat_props, hw_compat_9_2, hw_compat_9_2_len);
    compat_props_add(m->compat_props, pc_compat_9_2, pc_compat_9_2_len);
}

DEFINE_I440FX_MACHINE(9, 2);

static void pc_i440fx_machine_9_1_options(MachineClass *m)
{
    pc_i440fx_machine_9_2_options(m);
    compat_props_add(m->compat_props, hw_compat_9_1, hw_compat_9_1_len);
    compat_props_add(m->compat_props, pc_compat_9_1, pc_compat_9_1_len);
}

DEFINE_I440FX_MACHINE(9, 1);

static void pc_i440fx_machine_9_0_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);

    pc_i440fx_machine_9_1_options(m);
    m->smbios_memory_device_size = 16 * GiB;

    compat_props_add(m->compat_props, hw_compat_9_0, hw_compat_9_0_len);
    compat_props_add(m->compat_props, pc_compat_9_0, pc_compat_9_0_len);
    pcmc->isa_bios_alias = false;
}

DEFINE_I440FX_MACHINE(9, 0);

static void pc_i440fx_machine_8_2_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);

    pc_i440fx_machine_9_0_options(m);

    compat_props_add(m->compat_props, hw_compat_8_2, hw_compat_8_2_len);
    compat_props_add(m->compat_props, pc_compat_8_2, pc_compat_8_2_len);
    /* For pc-i44fx-8.2 and 8.1, use SMBIOS 3.X by default */
    pcmc->default_smbios_ep_type = SMBIOS_ENTRY_POINT_TYPE_64;
}

DEFINE_I440FX_MACHINE(8, 2);

static void pc_i440fx_machine_8_1_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);

    pc_i440fx_machine_8_2_options(m);
    pcmc->broken_32bit_mem_addr_check = true;

    compat_props_add(m->compat_props, hw_compat_8_1, hw_compat_8_1_len);
    compat_props_add(m->compat_props, pc_compat_8_1, pc_compat_8_1_len);
}

DEFINE_I440FX_MACHINE(8, 1);

static void pc_i440fx_machine_8_0_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);

    pc_i440fx_machine_8_1_options(m);
    compat_props_add(m->compat_props, hw_compat_8_0, hw_compat_8_0_len);
    compat_props_add(m->compat_props, pc_compat_8_0, pc_compat_8_0_len);

    /* For pc-i44fx-8.0 and older, use SMBIOS 2.8 by default */
    pcmc->default_smbios_ep_type = SMBIOS_ENTRY_POINT_TYPE_32;
}

DEFINE_I440FX_MACHINE(8, 0);

static void pc_i440fx_machine_7_2_options(MachineClass *m)
{
    pc_i440fx_machine_8_0_options(m);
    compat_props_add(m->compat_props, hw_compat_7_2, hw_compat_7_2_len);
    compat_props_add(m->compat_props, pc_compat_7_2, pc_compat_7_2_len);
}

DEFINE_I440FX_MACHINE(7, 2)

static void pc_i440fx_machine_7_1_options(MachineClass *m)
{
    pc_i440fx_machine_7_2_options(m);
    compat_props_add(m->compat_props, hw_compat_7_1, hw_compat_7_1_len);
    compat_props_add(m->compat_props, pc_compat_7_1, pc_compat_7_1_len);
}

DEFINE_I440FX_MACHINE(7, 1);

static void pc_i440fx_machine_7_0_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);
    pc_i440fx_machine_7_1_options(m);
    pcmc->enforce_amd_1tb_hole = false;
    compat_props_add(m->compat_props, hw_compat_7_0, hw_compat_7_0_len);
    compat_props_add(m->compat_props, pc_compat_7_0, pc_compat_7_0_len);
}

DEFINE_I440FX_MACHINE(7, 0);

static void pc_i440fx_machine_6_2_options(MachineClass *m)
{
    pc_i440fx_machine_7_0_options(m);
    compat_props_add(m->compat_props, hw_compat_6_2, hw_compat_6_2_len);
    compat_props_add(m->compat_props, pc_compat_6_2, pc_compat_6_2_len);
}

DEFINE_I440FX_MACHINE(6, 2);

static void pc_i440fx_machine_6_1_options(MachineClass *m)
{
    pc_i440fx_machine_6_2_options(m);
    compat_props_add(m->compat_props, hw_compat_6_1, hw_compat_6_1_len);
    compat_props_add(m->compat_props, pc_compat_6_1, pc_compat_6_1_len);
    m->smp_props.prefer_sockets = true;
}

DEFINE_I440FX_MACHINE(6, 1);

static void pc_i440fx_machine_6_0_options(MachineClass *m)
{
    pc_i440fx_machine_6_1_options(m);
    compat_props_add(m->compat_props, hw_compat_6_0, hw_compat_6_0_len);
    compat_props_add(m->compat_props, pc_compat_6_0, pc_compat_6_0_len);
}

DEFINE_I440FX_MACHINE(6, 0);

static void pc_i440fx_machine_5_2_options(MachineClass *m)
{
    pc_i440fx_machine_6_0_options(m);
    compat_props_add(m->compat_props, hw_compat_5_2, hw_compat_5_2_len);
    compat_props_add(m->compat_props, pc_compat_5_2, pc_compat_5_2_len);
}

DEFINE_I440FX_MACHINE(5, 2);

static void pc_i440fx_machine_5_1_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);

    pc_i440fx_machine_5_2_options(m);
    compat_props_add(m->compat_props, hw_compat_5_1, hw_compat_5_1_len);
    compat_props_add(m->compat_props, pc_compat_5_1, pc_compat_5_1_len);
    pcmc->kvmclock_create_always = false;
    pcmc->pci_root_uid = 1;
}

DEFINE_I440FX_MACHINE(5, 1);

static void pc_i440fx_machine_5_0_options(MachineClass *m)
{
    pc_i440fx_machine_5_1_options(m);
    m->numa_mem_supported = true;
    compat_props_add(m->compat_props, hw_compat_5_0, hw_compat_5_0_len);
    compat_props_add(m->compat_props, pc_compat_5_0, pc_compat_5_0_len);
    m->auto_enable_numa_with_memdev = false;
}

DEFINE_I440FX_MACHINE(5, 0);

static void pc_i440fx_machine_4_2_options(MachineClass *m)
{
    pc_i440fx_machine_5_0_options(m);
    compat_props_add(m->compat_props, hw_compat_4_2, hw_compat_4_2_len);
    compat_props_add(m->compat_props, pc_compat_4_2, pc_compat_4_2_len);
}

DEFINE_I440FX_MACHINE(4, 2);

static void pc_i440fx_machine_4_1_options(MachineClass *m)
{
    pc_i440fx_machine_4_2_options(m);
    compat_props_add(m->compat_props, hw_compat_4_1, hw_compat_4_1_len);
    compat_props_add(m->compat_props, pc_compat_4_1, pc_compat_4_1_len);
}

DEFINE_I440FX_MACHINE(4, 1);

static char *ap500_get_dimms(Object *obj, Error **errp)
{
    return g_strdup(ap500_dimms ? ap500_dimms : "");
}

static void ap500_set_dimms(Object *obj, const char *val, Error **errp)
{
    g_free(ap500_dimms);
    ap500_dimms = g_strdup(val);
}

static char *ap500_get_dimm_type(Object *obj, Error **errp)
{
    return g_strdup(ap500_dimm_type ? ap500_dimm_type : "registered-ecc");
}

static void ap500_set_dimm_type(Object *obj, const char *val, Error **errp)
{
    g_free(ap500_dimm_type);
    ap500_dimm_type = g_strdup(val);
}

static char *ap500_get_eeprom(Object *obj, Error **errp)
{
    return g_strdup(ap500_eeprom ? ap500_eeprom : "");
}

static void ap500_set_eeprom(Object *obj, const char *val, Error **errp)
{
    g_free(ap500_eeprom);
    ap500_eeprom = *val ? g_strdup(val) : NULL;
}

static char *ap500_get_cmos(Object *obj, Error **errp)
{
    return g_strdup(ap500_cmos ? ap500_cmos : "");
}

static void ap500_set_cmos(Object *obj, const char *val, Error **errp)
{
    g_free(ap500_cmos);
    ap500_cmos = *val ? g_strdup(val) : NULL;
}

static char *ap500_get_eeprom_file(Object *obj, Error **errp)
{
    return g_strdup(ap500_eeprom_file ? ap500_eeprom_file : "");
}

static void ap500_set_eeprom_file(Object *obj, const char *val, Error **errp)
{
    g_free(ap500_eeprom_file);
    ap500_eeprom_file = *val ? g_strdup(val) : NULL;
}

static char *ap500_get_cmos_file(Object *obj, Error **errp)
{
    return g_strdup(ap500_cmos_file ? ap500_cmos_file : "");
}

static void ap500_set_cmos_file(Object *obj, const char *val, Error **errp)
{
    g_free(ap500_cmos_file);
    ap500_cmos_file = *val ? g_strdup(val) : NULL;
}

static void pc_ap500_machine_options(MachineClass *m)
{
    PCMachineClass *pcmc = PC_MACHINE_CLASS(m);

    static GlobalProperty ap500_props[] = {
        { TYPE_PIIX4_PM, "x-glb-regs", "on" },
        { TYPE_ISA_FDC, "x-cmd01", "on" },
        /* an empty drive times out ("not ready"), it does not fail */
        { TYPE_ISA_FDC, "x-no-index", "on" },
        /* POST codes go to 84h (F000:4A13 out 84h,B0h, first after reset);
         * 80h only takes I/O delay writes carrying whatever is in AL */
        { "post-card", "iobase", "0x84" },
        /*
         * The drives of the TV Guide units (ref/ap500.md, Setup/INSPECT of
         * a field unit): one 3.5" 1.44 MB diskette as A: with B: not
         * installed, and an IDE COMPAQ CRD-8322B CD-ROM.  The defaults
         * (floppy0, ide1-cd0) take these; a model= of one's own still wins.
         * An empty drive takes the controller's fallback type, 2.88 MB unless
         * set: 1.44 MB here, as on the unit.
         * SCSI hard disks (the embedded controller, pc_ap500_init) identify
         * as a field unit's drive, photographed 2026-12-19: the 9.1 GB
         * 10,000 rpm Compaq BD00975CC6, firmware HPB8 (an HP spare fitted
         * in service).  Per-drive vendor=/product=/ver= still win.
         */
        { TYPE_ISA_FDC, "fallback", "144" },
        { TYPE_ISA_FDC, "fdtypeB", "none" },
        { "ide-cd", "model", "COMPAQ CRD-8322B" },
        { "scsi-hd", "vendor", "COMPAQ" },
        { "scsi-hd", "product", "BD00975CC6" },
        { "scsi-hd", "ver", "HPB8" },
        { "piix4-ide", "x-legacy-decode", "on" },
        { "ide-hd", "x-abort-dsc", "on" },
        { "lsi53c895a", "x-disc-priv", "on" },
        { "i82558b", "x-rx-flow", "on" },
        { "i8042", "x-ram-cmds", "on" },
        { "isa-i8259", "x-edge-drop", "on" },
        /* Compaq "Embedded Ultra Wide SCSI Controller" (pci.ids) */
        { "lsi53c875", "x-ssvid", "0x0e11" },
        { "lsi53c875", "x-ssid", "0x7004" },
        { "i8257", "x-page-latch", "on" },
        { "mc146818rtc", "x-dow-counter", "on" },
        { "mc146818rtc", "x-upper128", "on" },
        { "mc146818rtc", "x-ds-banks", "on" },
        { "isa-pit", "x-gate-hold", "on" },
        /*
         * Strap/sensor pages behind GPIREG (ROM E000:7CD3): page 2 = 2Fh
         * (bits 7:3 = CPU speed: 28h 400, A8h 450, 68h 500, E8h 550, 18h
         * 600 MHz - the TV Guide units are Pentium II 400s; fan OK bit 1,
         * temperature OK bits 0+2), page 3 = 10h
         * (AP500, CPU socket 1 empty/terminator: no 212 with -smp 1),
         * page 5 = 0 (terminator present). Otherwise POST shows 0 MHz,
         * 1610, 1611, 212 and stops for F1.
         */
        { TYPE_PIIX4_PM, "x-gpi-pages", "0x102f0000" },
        /*
         * NT 4.0 switches CR3 a few thousand times a second under
         * Hollywood; each switch emptied the TB jump cache and ~47 % of
         * the busy-regime vCPU went to TB lookup (TULSA.md 224).  Keep
         * the cache and re-validate entries lazily instead.
         */
        { TYPE_X86_CPU, "x-tcg-jmp-cache-flush", "off" },
    };

    pc_i440fx_machine_options(m);
    compat_props_add(m->compat_props, ap500_props, G_N_ELEMENTS(ap500_props));
    pcmc->default_south_bridge = TYPE_PIIX4_PCI_DEVICE;
    m->family = "pc_ap500";
    m->desc = "Compaq Professional Workstation AP500 (440BX + PIIX4, 1998)";
    /*
     * The System ROM (ROMPaq 686W5, 07/10/99, the units' last) and the
     * STB Velocity 4400 on the AGP bus, both found in the firmware folders
     * (-L); -bios and -vga/-device ...,romfile= still win.
     */
    m->default_machine_opts = "firmware=AP500_686W5_071099.bin";
    m->default_display = "nv4";
    m->default_cpu_type = X86_CPU_TYPE_NAME("pentium2");
    /* the embedded NC3161 (ap500_nic_init); further NICs are 82558s too */
    m->default_nic = "i82558b";

    object_class_property_add_str(OBJECT_CLASS(m), "dimms",
                                  ap500_get_dimms, ap500_set_dimms);
    object_class_property_set_description(OBJECT_CLASS(m), "dimms",
        "DIMM sizes in MB per slot 1-4, e.g. 128:128 (0 = empty; 64/128/256; "
        "must add up to -m). Default: derived from -m");
    object_class_property_add_str(OBJECT_CLASS(m), "dimm-type",
                                  ap500_get_dimm_type, ap500_set_dimm_type);
    object_class_property_set_description(OBJECT_CLASS(m), "dimm-type",
        "SPD module type: registered-ecc (default), ecc or unbuffered");
    object_class_property_add_str(OBJECT_CLASS(m), "eeprom",
                                  ap500_get_eeprom, ap500_set_eeprom);
    object_class_property_set_description(OBJECT_CLASS(m), "eeprom",
        "drive id or block node holding the 8 KiB system EEPROM (serial "
        "number, configuration); none = blank each run");
    object_class_property_add_str(OBJECT_CLASS(m), "cmos",
                                  ap500_get_cmos, ap500_set_cmos);
    object_class_property_set_description(OBJECT_CLASS(m), "cmos",
        "drive id or block node holding the battery-backed CMOS (128 "
        "bytes, or 256 with the PIIX4's upper bank); none = defaults each "
        "run");
    object_class_property_add_str(OBJECT_CLASS(m), "eeprom-file",
                                  ap500_get_eeprom_file,
                                  ap500_set_eeprom_file);
    object_class_property_set_description(OBJECT_CLASS(m), "eeprom-file",
        "raw image file of the system EEPROM, opened read-write (in place "
        "of a -drive and eeprom=)");
    object_class_property_add_str(OBJECT_CLASS(m), "cmos-file",
                                  ap500_get_cmos_file, ap500_set_cmos_file);
    object_class_property_set_description(OBJECT_CLASS(m), "cmos-file",
        "raw image file of the CMOS, opened read-write (in place of a "
        "-drive and cmos=)");
}

DEFINE_PC_MACHINE(ap500, "ap500", pc_ap500_init, pc_ap500_machine_options);

/*
 * -M ap500-tvguide (alias hollywood): the AP500 as TV Guide fitted it for
 * the Hollywood headend software (ref/ap500.md), so a
 * launch line only needs what differs between installs: disks
 * (-drive if=scsi,index=0/1 = SCSI IDs 0 and 1), the two -nic, the Tulsa's
 * video source (-global stb-tulsa.video-file= / video-listen=), the four
 * -serial, -rtc and the NVRAM (eeprom-file= / cmos-file=).
 *
 * On top of the ap500's own hardware, with QEMU's defaults:
 *  - 256 MB as two 128 MB DIMMs, the Pentium II 400 (Deschutes, 512 KB
 *    L2: CPUID leaf 2 03020101/0C040843), no HPET
 *  - the CD-ROM on the primary IDE master, where the unit has it
 *  - NC3121 at 00:0e, STB Tulsa at 00:0f, Sealevel 3096 at 300h
 *  - a USB tablet, so the pointer follows the host's
 * The SCSI disks identify as the unit's SEAGATE ST336807LW 0C01.
 * With -nodefaults only the NICs and those identities remain, so a full
 * -nodefaults command line of explicit devices still works unchanged.
 */
static void pc_ap500_tvguide_init(MachineState *machine)
{
    DriveInfo *cd = drive_get_by_index(IF_IDE, 2);

    ap500_tvguide = true;
    if (!ap500_dimms && machine->ram_size == 256 * MiB) {
        ap500_dimms = g_strdup("128:128");
    }
    /*
     * QEMU's default or -cdrom drive is ide1-cd0; the unit's is ide0-cd0,
     * and is called that (HMP: change ide0-cd0 <iso>).
     */
    if (cd && cd->media_cd && !drive_get(IF_IDE, 0, 0)) {
        BlockBackend *blk = blk_by_legacy_dinfo(cd);

        cd->bus = 0;
        cd->unit = 0;
        if (!strcmp(blk_name(blk), "ide1-cd0")) {
            monitor_remove_blk(blk);
            monitor_add_blk(blk, "ide0-cd0", &error_fatal);
        }
    }

    pc_ap500_init(machine);
    ap500_tvguide_tulsa_init(PC_MACHINE(machine)->pcibus);

    if (defaults_enabled() && machine->usb &&
        module_object_class_by_name("usb-tablet")) {
        Object *usb = object_resolve_path_type("", TYPE_USB_BUS, NULL);

        if (usb) {
            DeviceState *tablet = qdev_new("usb-tablet");

            qdev_set_id(tablet, g_strdup("aptablet"), &error_fatal);
            usb_realize_and_unref(USB_DEVICE(tablet), USB_BUS(usb),
                                  &error_fatal);
        }
    }
}

static void pc_ap500_tvguide_machine_options(MachineClass *m)
{
    static GlobalProperty tvguide_props[] = {
        { X86_CPU_TYPE_NAME("pentium2"), "x-cpuid2-eax", "0x03020101" },
        { X86_CPU_TYPE_NAME("pentium2"), "x-cpuid2-edx", "0x0c040843" },
        { "scsi-hd", "vendor", "SEAGATE" },
        { "scsi-hd", "product", "ST336807LW" },
        { "scsi-hd", "ver", "0C01" },
    };

    pc_ap500_machine_options(m);
    compat_props_add(m->compat_props, tvguide_props,
                     G_N_ELEMENTS(tvguide_props));
    m->desc = "Compaq AP500 as a TV Guide Channel Hollywood unit";
    m->alias = "hollywood";
    m->default_machine_opts = "firmware=AP500_686W5_071099.bin,hpet=off";
    m->default_ram_size = 256 * MiB;
}

DEFINE_PC_MACHINE(ap500_tvguide, "ap500-tvguide", pc_ap500_tvguide_init,
                  pc_ap500_tvguide_machine_options);

#ifdef CONFIG_XEN
static void xenfv_machine_4_2_options(MachineClass *m)
{
    pc_i440fx_machine_4_2_options(m);
    m->desc = "Xen Fully-virtualized PC";
    m->alias = "xenfv";
    m->max_cpus = HVM_MAX_VCPUS;
    m->default_machine_opts = "accel=xen,suppress-vmdesc=on";
}

DEFINE_PC_MACHINE(xenfv_4_2, "xenfv-4.2", pc_xen_hvm_init,
                  xenfv_machine_4_2_options);
#endif
