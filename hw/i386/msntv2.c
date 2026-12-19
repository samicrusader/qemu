/*
 * MSN TV 2 (RCA RM4100, "Box2"): the x86 WebTV successor.
 *
 * Celeron 733 on an Intel 82830M GMCH (i830 graphics) and an 82801DB ICH4,
 * an SMSC LPC47M192 Super I/O, 128 MB SDRAM, a 1 MB FWH flash for the
 * BIOS and a CompactFlash card on the primary IDE channel. The BIOS is
 * Microsoft's own (not a PC BIOS): it initialises the chipset and DRAM
 * itself, runs a self test that checks the PCI IDs, and boots NK.BIN from the
 * card. This machine runs that BIOS: -bios BIOS.BIN (or -drive if=pflash).
 *
 *   00:00.0 82830M host bridge        msntv2-i830m
 *   00:1f.0 ICH4 LPC bridge           msntv2-ich4-lpc (RTC, DMA, PIRQs, PM)
 *   00:02.0 i830 graphics             msntv2-i830 (+ CX25873 on GPIOB)
 *   00:1d.0-2 ICH4 UHCI #1-#3, 1d.7 EHCI (ich9-usb-* models, ICH4 IDs)
 *   00:1e.0 ICH4 hub interface to PCI bridge (i82801b11-bridge)
 *   00:1f.1 ICH4 IDE                  piix4-ide; -drive if=ide,index=0 is the
 *                                     CompactFlash card (ide-cf)
 *   00:1f.3 ICH4 SMBus                msntv2-ich4-smbus
 *   00:1f.5 ICH4 AC'97                AC97
 *   01:08.0 ICH4 LAN                  i82801 (eepro100), -nic
 *   ISA     LPC47M192 registers, COM1 (debug serial), COM2 (the CX81801
 *           modem: msntv2-modem unless a second -serial is given), LPT at
 *           378h (front panel; -parallel), 8042, port 92h, PIT, speaker
 *   FWH     ST M50FW080 at FFF00000h (CFI 01 command set), its top
 *           128 KB also at E0000h-FFFFFh below the PAM shadows
 *
 * See docs/msntv2/MSNTV2.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/datadir.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/intc/ioapic.h"
#include "hw/pci/pci_device.h"
#include "hw/i386/x86.h"
#include "hw/i386/pc.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_host.h"
#include "hw/pci/pci_bridge.h"
#include "hw/usb/hcd-uhci.h"
#include "hw/isa/isa.h"
#include "hw/intc/i8259.h"
#include "hw/timer/i8254.h"
#include "hw/audio/pcspk.h"
#include "hw/input/i8042.h"
#include "hw/char/serial-isa.h"
#include "hw/char/parallel-isa.h"
#include "chardev/char.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/block/flash.h"
#include "hw/i2c/smbus_eeprom.h"
#include "hw/ide/pci.h"
#include "hw/ide/piix.h"
#include "../ide/ide-internal.h"
#include "system/whpx.h"
#include "system/address-spaces.h"
#include "qemu/main-loop.h"
#include "system/hw_accel.h"
#include "net/net.h"
#include "hw/core/hotplug.h"
#include "system/system.h"
#include "net/net.h"
#include "qobject/qlist.h"
#include <zlib.h>
#include "system/blockdev.h"
#include "system/reset.h"
#include "target/i386/cpu.h"
#include "msntv2.h"

#define TYPE_MSNTV2_MACHINE MACHINE_TYPE_NAME("msntv2")
OBJECT_DECLARE_SIMPLE_TYPE(MSNTV2MachineState, MSNTV2_MACHINE)

#define MSNTV2_FWH_BASE     0xfff00000
#define MSNTV2_FWH_SIZE     (1 * MiB)
#define MSNTV2_FWH_SECTOR   (64 * KiB)
#define MSNTV2_FWH_LOW      0xe0000
#define MSNTV2_FWH_LOW_SIZE (128 * KiB)

struct MSNTV2MachineState {
    X86MachineState parent_obj;

    PCIBus *bus;
    PCIDevice *lpc;
    PCIDevice *smbus;
    PFlashCFI01 *fwh;
    uint8_t board_version;
};

/*
 * The box's 128 MB is soldered down, and its SPD is in the BIOS (file
 * 0xf3240: one row of 128 MB, 13/9 address bits, PC133). The DRAM init's
 * board table (file 0xf3350) names three sockets: 0 = SMBus 50h, 1 = that
 * ROM SPD, 2 = SMBus 52h; on the box 50h and 52h are empty. -m 256 adds a
 * second 128 MB in socket 0 through an SPD EEPROM at 50h, matching the
 * BIOS's geometry table (file 0xf00f2, entry 4) and PC133 timing table
 * (file 0xf0210).
 */
static uint8_t *msntv2_spd(ram_addr_t ram_size)
{
    uint8_t *spd = g_malloc0(256);
    unsigned mb = ram_size / MiB;
    int i;

    spd[0] = 0x80;              /* bytes used */
    spd[1] = 0x08;              /* 256-byte EEPROM */
    spd[2] = 0x04;              /* SDRAM */
    spd[3] = 13;                /* row address bits */
    spd[4] = 9;                 /* column address bits */
    spd[5] = 1;                 /* rows */
    spd[6] = 0x40;              /* 64-bit */
    spd[8] = 0x01;              /* LVTTL */
    spd[9] = 0x75;              /* tCK 7.5 ns at CL3 */
    spd[10] = 0x54;             /* tAC 5.4 ns */
    spd[12] = 0x80;             /* refresh 15.6 us, self refresh */
    spd[13] = 0x10;             /* x16 parts */
    spd[15] = 0x01;
    spd[16] = 0x8f;             /* bursts 1, 2, 4, 8, page */
    spd[17] = 0x04;             /* 4 banks */
    spd[18] = 0x06;             /* CL 2, 3 */
    spd[19] = 0x01;
    spd[20] = 0x01;
    spd[21] = 0x00;             /* unbuffered, no PLL */
    spd[22] = 0x0e;
    spd[23] = 0xa0;             /* tCK 10 ns at CL2 */
    spd[24] = 0x60;             /* tAC 6 ns at CL2 */
    spd[27] = 0x0f;             /* tRP 15 ns */
    spd[28] = 0x0f;             /* tRRD 15 ns */
    spd[29] = 0x0f;             /* tRCD 15 ns */
    spd[30] = 0x2d;             /* tRAS 45 ns */
    spd[31] = mb / 4;           /* row size: bit n = 4 MB << n */
    spd[32] = 0x15;
    spd[33] = 0x08;
    spd[34] = 0x15;
    spd[35] = 0x08;
    spd[62] = 0x12;             /* SPD revision 1.2 */
    for (i = 0; i < 63; i++) {
        spd[63] += spd[i];
    }
    return spd;
}

/*
 * QEMU's ICH9 / PIIX4 / 82801AA models stand in for the ICH4 functions;
 * the BIOS's self test (sub_82C030, sub_82CDD4) wants the ICH4's own IDs,
 * and subsystem 8086:24c0 on (at least) the UHCIs.
 */
static void msntv2_set_ids(PCIDevice *d, uint16_t device_id, uint8_t rev,
                           uint16_t ssid)
{
    pci_config_set_device_id(d->config, device_id);
    pci_config_set_revision(d->config, rev);
    if (ssid) {
        pci_set_word(d->config + PCI_SUBSYSTEM_VENDOR_ID, PCI_VENDOR_ID_INTEL);
        pci_set_word(d->config + PCI_SUBSYSTEM_ID, ssid);
    }
}

/*
 * The LAN's 93C46 holds, besides the 8255x words, 8 bytes of per-box
 * "hardware entropy" in words 16-19 and their CRC-32 in words 20-21 (low
 * word first). CE's OAL hands them out as IOCTL_HAL_GET_HWENTROPY and the
 * stock shell calls a box whose CRC does not match an "Ethernet Adapter
 * Failure". The bytes here are derived from the MAC, so -nic ...,mac=
 * gives a box its own stable identity.
 */
static void msntv2_lan_eeprom(DeviceState *lan)
{
    g_autofree char *str = object_property_get_str(OBJECT(lan), "mac",
                                                   &error_abort);
    g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
    static const char tag[] = "MSN TV 2 LAN EEPROM hardware entropy";
    QList *words = qlist_new();
    uint8_t digest[32];
    gsize len = sizeof(digest);
    MACAddr mac = { };
    uint32_t crc;
    int i;

    if (sscanf(str, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx", &mac.a[0], &mac.a[1],
               &mac.a[2], &mac.a[3], &mac.a[4], &mac.a[5]) != 6) {
        memset(&mac, 0, sizeof(mac));
    }
    /* pick the MAC now (as realize would) so the entropy can follow it */
    qemu_macaddr_default_if_unset(&mac);
    qdev_prop_set_macaddr(lan, "mac", mac.a);

    g_checksum_update(sum, (const guchar *)tag, sizeof(tag) - 1);
    g_checksum_update(sum, mac.a, sizeof(mac.a));
    g_checksum_get_digest(sum, digest, &len);
    /* the OAL's CRC-32 starts from 0 rather than ~0 */
    crc = crc32(0xffffffff, digest, 8);
    for (i = 0; i < 4; i++) {
        qlist_append_int(words, ((16 + i) << 16) | digest[2 * i] |
                                (digest[2 * i + 1] << 8));
    }
    qlist_append_int(words, (20 << 16) | (crc & 0xffff));
    qlist_append_int(words, (21 << 16) | (crc >> 16));
    qdev_prop_set_array(lan, "x-eeprom-words", words);
}

static void msntv2_usb_init(MSNTV2MachineState *ms)
{
    static const struct {
        const char *type;
        uint16_t device_id;
    } uhci[] = {
        { TYPE_ICH9_USB_UHCI(1), 0x24c2 },
        { TYPE_ICH9_USB_UHCI(2), 0x24c4 },
        { TYPE_ICH9_USB_UHCI(3), 0x24c7 },
    };
    PCIDevice *ehci, *d;
    BusState *usbbus;
    int i;

    ehci = pci_new_multifunction(PCI_DEVFN(0x1d, 7), "ich9-usb-ehci1");
    pci_realize_and_unref(ehci, ms->bus, &error_fatal);
    msntv2_set_ids(ehci, 0x24cd, 0x02, 0x24c0);
    usbbus = QLIST_FIRST(&DEVICE(ehci)->child_bus);

    for (i = 0; i < ARRAY_SIZE(uhci); i++) {
        d = pci_new_multifunction(PCI_DEVFN(0x1d, i), uhci[i].type);
        qdev_prop_set_string(DEVICE(d), "masterbus", usbbus->name);
        qdev_prop_set_uint32(DEVICE(d), "firstport", i * 2);
        pci_realize_and_unref(d, ms->bus, &error_fatal);
        msntv2_set_ids(d, uhci[i].device_id, 0x02, 0x24c0);
    }
}

#ifdef CONFIG_WHPX
/*
 * The BIOS reads the CompactFlash card a word at a time, paging off:
 *
 *     in   ax, dx          66 ed       (dx = 1f0h)
 *     mov  [edi], ax       66 89 07
 *     add  edi, 2          83 c7 02
 *     add  ecx, 2          83 c1 02
 *     cmp  ecx, ebx        39 d9
 *     jb   in              72 ef
 *
 * Under WHPX each IN is a VM exit (several us), so loading a stock NK.BIN
 * (27 MB) took minutes. At the first IN of that loop, read the rest of the
 * run here: store all but the last word, step EDI and ECX past them, and
 * hand the last word to the IN; the guest then stores it and leaves the
 * loop as it would have. Its bytes are checked first, without touching the
 * CPU state, so other INs from 1f0h cost one 15-byte read.
 */
#define MSNTV2_PIO_FAST_MAX     (64 * 1024)  /* words per exit */

static IDEBus *msntv2_cf_bus;

static uint64_t msntv2_pio_in_hook(CPUState *cs, uint16_t port, int size,
                                   uint64_t val, uint64_t pc)
{
    static const uint8_t loop[] = {
        0x66, 0xed, 0x66, 0x89, 0x07, 0x83, 0xc7, 0x02,
        0x83, 0xc1, 0x02, 0x39, 0xd9, 0x72, 0xef,
    };
    uint8_t code[sizeof(loop)];
    g_autofree uint16_t *words = NULL;
    CPUX86State *env;
    uint32_t ds, edi, ecx, ebx, n, i;

    if (port != 0x1f0 || size != 2 || !msntv2_cf_bus) {
        return val;
    }
    if (address_space_read(&address_space_memory, pc, MEMTXATTRS_UNSPECIFIED,
                           code, sizeof(code)) != MEMTX_OK ||
        memcmp(code, loop, sizeof(loop))) {
        return val;
    }
    cpu_synchronize_state(cs);
    env = cpu_env(cs);
    if ((env->cr[0] & CR0_PG_MASK) ||
        env->segs[R_CS].base + env->eip != pc) {
        return val;
    }
    ds = env->segs[R_DS].base;
    edi = env->regs[R_EDI];
    ecx = env->regs[R_ECX];
    ebx = env->regs[R_EBX];
    if (ebx <= ecx || ((ebx - ecx) & 1)) {
        return val;
    }
    n = MIN((ebx - ecx) / 2, MSNTV2_PIO_FAST_MAX);
    if (n < 2) {
        return val;
    }
    words = g_new(uint16_t, n);
    words[0] = cpu_to_le16(val);
    {
        BQL_LOCK_GUARD();

        for (i = 1; i < n; i++) {
            words[i] = cpu_to_le16(ide_data_readw(msntv2_cf_bus, 0x1f0));
        }
    }
    address_space_write(&address_space_memory, ds + edi,
                        MEMTXATTRS_UNSPECIFIED, words, (n - 1) * 2);
    env->regs[R_EDI] = edi + (n - 1) * 2;
    env->regs[R_ECX] = ecx + (n - 1) * 2;
    return le16_to_cpu(words[n - 1]);
}
#endif

/* the CompactFlash card is the primary master; anything else is ide-hd/cd */
static void msntv2_ide_init(MSNTV2MachineState *ms)
{
    PCIDevice *ide = pci_new_multifunction(PCI_DEVFN(0x1f, 1), TYPE_PIIX4_IDE);
    DriveInfo *cf = drive_get(IF_IDE, 0, 0);
    int i;

    pci_realize_and_unref(ide, ms->bus, &error_fatal);
    msntv2_set_ids(ide, 0x24cb, 0x02, 0x24c0);
#ifdef CONFIG_WHPX
    if (whpx_enabled()) {
        msntv2_cf_bus = &PCI_IDE(ide)->bus[0];
        whpx_set_pio_in_hook(msntv2_pio_in_hook);
    }
#endif
    ide->config[PCI_CLASS_PROG] = 0x8a;
    /* IDE_TIM, SIDETIM, SDMA_CNT, SDMA_TIM, IDE_CONFIG: the BIOS's */
    for (i = 0x40; i < 0x58; i++) {
        ide->wmask[i] = 0xff;
    }

    if (cf) {
        DeviceState *dev = qdev_new("ide-cf");
        BusState *bus = qdev_get_child_bus(DEVICE(ide), "ide.0");

        qdev_prop_set_uint32(dev, "unit", 0);
        qdev_prop_set_drive_err(dev, "drive", blk_by_legacy_dinfo(cf),
                                &error_fatal);
        qdev_realize_and_unref(dev, bus, &error_fatal);
    }
    for (i = 1; i < 4; i++) {
        DriveInfo *hd = drive_get(IF_IDE, i / 2, i % 2);

        if (hd) {
            DeviceState *dev = qdev_new(hd->media_cd ? "ide-cd" : "ide-hd");
            BusState *bus = qdev_get_child_bus(DEVICE(ide),
                                               i / 2 ? "ide.1" : "ide.0");

            qdev_prop_set_uint32(dev, "unit", i % 2);
            qdev_prop_set_drive_err(dev, "drive", blk_by_legacy_dinfo(hd),
                                    &error_fatal);
            qdev_realize_and_unref(dev, bus, &error_fatal);
        }
    }
}

/*
 * The rest of the box's SMBus (BIOS sub_82EEA0, POST error 152 when it
 * fails): before each attempt a byte-data write of 09h to register 40h at
 * 2Dh - the LPC47M192 hardware monitor's address and configuration
 * register (start monitoring) - then an ICH4 byte-by-byte block write of
 * seven bytes, command 00h, to the clock generator at 69h, read back with a
 * block read and compared. A 256-byte SMBus RAM behaves as both parts do
 * here: the block write's count lands at offset 0, the block read returns
 * it as the count and then the data. Register 3Eh of the monitor is SMSC's
 * company ID.
 */
static void msntv2_smbus_board_init(I2CBus *smbus)
{
    uint8_t *clock = g_malloc0(256);
    uint8_t *hwm = g_malloc0(256);

    clock[0] = 7;
    smbus_eeprom_init_one(smbus, 0x69, clock);
    hwm[0x3e] = 0x55;               /* company ID: SMSC */
    hwm[0x3f] = 0x20;               /* stepping */
    smbus_eeprom_init_one(smbus, 0x2d, hwm);
}

static void msntv2_a20(void *opaque, int irq, int level)
{
    x86_cpu_set_a20(X86_CPU(opaque), level);
}

/* the BIOS flash: -drive if=pflash (kept) or -bios FILE (in RAM) */
static void msntv2_fwh_init(MSNTV2MachineState *ms, MemoryRegion *pci_memory)
{
    MachineState *machine = MACHINE(ms);
    DriveInfo *dinfo = drive_get(IF_PFLASH, 0, 0);
    DeviceState *dev = qdev_new(TYPE_PFLASH_CFI01);
    MemoryRegion *mr, *low;

    if (dinfo) {
        qdev_prop_set_drive(dev, "drive", blk_by_legacy_dinfo(dinfo));
    }
    qdev_prop_set_uint32(dev, "num-blocks",
                         MSNTV2_FWH_SIZE / MSNTV2_FWH_SECTOR);
    qdev_prop_set_uint64(dev, "sector-length", MSNTV2_FWH_SECTOR);
    qdev_prop_set_uint8(dev, "width", 1);
    qdev_prop_set_uint16(dev, "id0", 0x20);    /* ST */
    qdev_prop_set_uint16(dev, "id1", 0x2d);    /* M50FW080 */
    qdev_prop_set_string(dev, "name", "msntv2.fwh");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    ms->fwh = PFLASH_CFI01(dev);
    mr = pflash_cfi01_get_memory(ms->fwh);
    memory_region_add_subregion(pci_memory, MSNTV2_FWH_BASE, mr);

    if (!dinfo) {
        const char *name = machine->firmware;
        char *path;
        int size;

        if (!name) {
            error_report("msntv2: needs the box's BIOS: -bios FILE "
                         "or -drive if=pflash,format=raw,file=FILE");
            exit(1);
        }
        path = qemu_find_file(QEMU_FILE_TYPE_BIOS, name);
        if (!path) {
            error_report("msntv2: could not find BIOS '%s'", name);
            exit(1);
        }
        size = get_image_size(path, NULL);
        if (size != MSNTV2_FWH_SIZE) {
            error_report("msntv2: BIOS '%s' is %d bytes, not 1 MB", path,
                         size);
            exit(1);
        }
        if (load_image_size(path, memory_region_get_ram_ptr(mr),
                            MSNTV2_FWH_SIZE) != MSNTV2_FWH_SIZE) {
            error_report("msntv2: could not read BIOS '%s'", path);
            exit(1);
        }
        g_free(path);
    }

    /* the legacy E/F segments, under the PAM shadows */
    low = g_new(MemoryRegion, 1);
    memory_region_init_alias(low, OBJECT(dev), "msntv2.fwh-low", mr,
                             MSNTV2_FWH_SIZE - MSNTV2_FWH_LOW_SIZE,
                             MSNTV2_FWH_LOW_SIZE);
    memory_region_add_subregion(pci_memory, MSNTV2_FWH_LOW, low);
}

static void msntv2_init(MachineState *machine)
{
    MSNTV2MachineState *ms = MSNTV2_MACHINE(machine);
    X86MachineState *x86ms = X86_MACHINE(machine);
    MemoryRegion *system_memory = get_system_memory();
    MemoryRegion *system_io = get_system_io();
    MemoryRegion *pci_memory, *ram_low;
    DeviceState *phb;
    PCIDevice *hub, *lan, *ac97, *gfx;
    GSIState *gsi_state;
    ISABus *isa_bus;
    ISADevice *pit, *pcspk, *i8042, *port92, *sio, *lpt;
    qemu_irq *i8259, *a20;
    int i;

    if (machine->ram_size != 128 * MiB && machine->ram_size != 256 * MiB) {
        error_report("msntv2: RAM must be 128 MB (the box) or 256 MB");
        exit(1);
    }
    x86ms->below_4g_mem_size = machine->ram_size;
    x86ms->above_4g_mem_size = 0;

    ram_low = g_new(MemoryRegion, 1);
    memory_region_init_alias(ram_low, NULL, "ram-below-4g", machine->ram, 0,
                             machine->ram_size);
    memory_region_add_subregion(system_memory, 0, ram_low);

    pci_memory = g_new(MemoryRegion, 1);
    memory_region_init(pci_memory, NULL, "pci", UINT64_MAX);

    x86_cpus_init(x86ms, CPU_VERSION_LATEST);

    gsi_state = g_new0(GSIState, 1);
    x86ms->gsi = qemu_allocate_irqs(gsi_handler, gsi_state, IOAPIC_NUM_PINS);

    /* 82830M */
    phb = qdev_new(TYPE_I830M_PCI_HOST);
    object_property_add_child(OBJECT(machine), "i830m", OBJECT(phb));
    object_property_set_link(OBJECT(phb), PCI_HOST_PROP_RAM_MEM,
                             OBJECT(machine->ram), &error_fatal);
    object_property_set_link(OBJECT(phb), PCI_HOST_PROP_PCI_MEM,
                             OBJECT(pci_memory), &error_fatal);
    object_property_set_link(OBJECT(phb), PCI_HOST_PROP_SYSTEM_MEM,
                             OBJECT(system_memory), &error_fatal);
    object_property_set_link(OBJECT(phb), PCI_HOST_PROP_IO_MEM,
                             OBJECT(system_io), &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(phb), &error_fatal);
    ms->bus = PCI_HOST_BRIDGE(phb)->bus;

    msntv2_fwh_init(ms, pci_memory);

    gfx = pci_new(PCI_DEVFN(2, 0), TYPE_MSNTV2_I830);
    object_property_set_link(OBJECT(gfx), "ram", OBJECT(machine->ram),
                             &error_fatal);
    pci_realize_and_unref(gfx, ms->bus, &error_fatal);

    /* ICH4 */
    ms->lpc = pci_new_multifunction(PCI_DEVFN(0x1f, 0), TYPE_ICH4_LPC);
    pci_realize_and_unref(ms->lpc, ms->bus, &error_fatal);
    isa_bus = msntv2_ich4_lpc_attach(ms->lpc, x86ms->gsi);

    i8259 = i8259_init(isa_bus, x86_allocate_cpu_irq());
    for (i = 0; i < ISA_NUM_IRQS; i++) {
        gsi_state->i8259_irq[i] = i8259[i];
    }
    g_free(i8259);

    pit = i8254_pit_init(isa_bus, 0x40, 0, NULL);
    pcspk = isa_new(TYPE_PC_SPEAKER);
    object_property_set_link(OBJECT(pcspk), "pit", OBJECT(pit), &error_fatal);
    isa_realize_and_unref(pcspk, isa_bus, &error_fatal);

    msntv2_usb_init(ms);

    hub = pci_new(PCI_DEVFN(0x1e, 0), "i82801b11-bridge");
    pci_realize_and_unref(hub, ms->bus, &error_fatal);
    msntv2_set_ids(hub, 0x244e, 0x82, 0);
    lan = pci_new(PCI_DEVFN(8, 0), "i82801");
    qemu_configure_nic_device(DEVICE(lan), true, NULL);
    msntv2_lan_eeprom(DEVICE(lan));
    pci_realize_and_unref(lan, pci_bridge_get_sec_bus(PCI_BRIDGE(hub)),
                          &error_fatal);
    msntv2_set_ids(lan, 0x103a, 0x82, 0);

    msntv2_ide_init(ms);

    ms->smbus = pci_new(PCI_DEVFN(0x1f, 3), TYPE_ICH4_SMBUS);
    pci_realize_and_unref(ms->smbus, ms->bus, &error_fatal);
    if (machine->ram_size > 128 * MiB) {
        smbus_eeprom_init_one(msntv2_ich4_smbus(ms->smbus), 0x50,
                              msntv2_spd(machine->ram_size - 128 * MiB));
    }
    msntv2_smbus_board_init(msntv2_ich4_smbus(ms->smbus));

    ac97 = pci_new(PCI_DEVFN(0x1f, 5), "AC97");
    pci_realize_and_unref(ac97, ms->bus, &error_fatal);
    msntv2_set_ids(ac97, 0x24c5, 0x02, 0x24c0);
    /*
     * ICH4 audio is INTB (PIRQB), not the AC97 model's INTA: the BIOS sets
     * the interrupt line from this pin, and CE's audio driver hooks that
     * line, so a wrong pin leaves the real one (IRQ 9) unclaimed and CE
     * nests on it until its kernel stack runs into the IDT
     */
    pci_config_set_interrupt_pin(ac97->config, 2);

    /* LPC47M192 */
    sio = isa_new(TYPE_LPC47M192);
    qdev_prop_set_uint8(DEVICE(sio), "board-version", ms->board_version);
    isa_realize_and_unref(sio, isa_bus, &error_fatal);
    /* both UARTs are always there: the BIOS tests their scratch registers */
    for (i = 0; i < 2; i++) {
        ISADevice *uart = isa_new(TYPE_ISA_SERIAL);

        Chardev *chr = serial_hd(i);

        qdev_prop_set_uint32(DEVICE(uart), "index", i);
        if (!chr && i == 1) {
            chr = msntv2_modem_new(&error_fatal);   /* the CX81801 */
        }
        if (chr) {
            qdev_prop_set_chr(DEVICE(uart), "chardev", chr);
        }
        isa_realize_and_unref(uart, isa_bus, &error_fatal);
    }
    /*
     * the SPP port at 378h (LDN 3): front-panel LEDs on data bits 0-2 and
     * the front-panel PIC; the BIOS's POST checks the data latch reads back
     */
    lpt = isa_new(TYPE_ISA_PARALLEL);
    qdev_prop_set_uint32(DEVICE(lpt), "index", 0);
    qdev_prop_set_chr(DEVICE(lpt), "chardev",
                      parallel_hds[0] ? parallel_hds[0] :
                      qemu_chr_new("msntv2-lpt", "null", NULL));
    isa_realize_and_unref(lpt, isa_bus, &error_fatal);

    i8042 = isa_create_simple(isa_bus, TYPE_I8042);
    port92 = isa_create_simple(isa_bus, TYPE_PORT92);
    a20 = qemu_allocate_irqs(msntv2_a20, first_cpu, 2);
    qdev_connect_gpio_out_named(DEVICE(i8042), I8042_A20_LINE, 0, a20[0]);
    qdev_connect_gpio_out_named(DEVICE(port92), PORT92_A20_LINE, 0, a20[1]);
    g_free(a20);
}

static void msntv2_machine_reset(MachineState *machine, ResetType type)
{
    CPUState *cs;

    qemu_devices_reset(type);
    CPU_FOREACH(cs) {
        x86_cpu_after_reset(X86_CPU(cs));
    }
}

static void msntv2_pre_plug(const HotplugHandler *hotplug_dev,
                            DeviceState *dev, Error **errp)
{
    x86_cpu_pre_plug(hotplug_dev, dev, errp);
}

static void msntv2_plug(const HotplugHandler *hotplug_dev, DeviceState *dev,
                        Error **errp)
{
    x86_cpu_plug(hotplug_dev, dev, errp);
}

static void msntv2_unplug_request(const HotplugHandler *hotplug_dev,
                                  DeviceState *dev, Error **errp)
{
    error_setg(errp, "msntv2: unplug is not supported");
}

static const HotplugHandler *msntv2_get_hotplug_handler(MachineState *machine,
                                                        DeviceState *dev)
{
    if (object_dynamic_cast(OBJECT(dev), TYPE_X86_CPU)) {
        return HOTPLUG_HANDLER(machine);
    }
    return NULL;
}

static void msntv2_get_board_version(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    visit_type_uint8(v, name, &MSNTV2_MACHINE(obj)->board_version, errp);
}

static void msntv2_set_board_version(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    visit_type_uint8(v, name, &MSNTV2_MACHINE(obj)->board_version, errp);
}

static void msntv2_instance_init(Object *obj)
{
    MSNTV2_MACHINE(obj)->board_version = 4;
}

static void msntv2_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(oc);

    mc->desc = "MSN TV 2 (RCA RM4100: 82830M + ICH4)";
    mc->family = "msntv2";
    mc->init = msntv2_init;
    mc->reset = msntv2_machine_reset;
    mc->max_cpus = 1;
    mc->default_cpu_type = X86_CPU_TYPE_NAME("pentium3");
    mc->default_ram_size = 128 * MiB;
    mc->default_ram_id = "msntv2.ram";
    mc->no_floppy = 1;
    mc->no_cdrom = 1;
    mc->no_parallel = 1;
    mc->block_default_type = IF_IDE;

    mc->get_hotplug_handler = msntv2_get_hotplug_handler;
    hc->pre_plug = msntv2_pre_plug;
    hc->plug = msntv2_plug;
    hc->unplug_request = msntv2_unplug_request;

    object_class_property_add(oc, "board-version", "uint8",
                              msntv2_get_board_version,
                              msntv2_set_board_version, NULL, NULL);
    object_class_property_set_description(oc, "board-version",
        "Board version straps on the Super I/O GPIOs (0-7)");
}

static const TypeInfo msntv2_machine_info = {
    .name          = TYPE_MSNTV2_MACHINE,
    .parent        = TYPE_X86_MACHINE,
    .instance_size = sizeof(MSNTV2MachineState),
    .instance_init = msntv2_instance_init,
    .class_init    = msntv2_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_HOTPLUG_HANDLER },
        { }
    },
};

static void msntv2_register_types(void)
{
    type_register_static(&msntv2_machine_info);
}

type_init(msntv2_register_types)
