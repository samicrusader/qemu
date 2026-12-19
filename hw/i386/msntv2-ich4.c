/*
 * MSN TV 2: Intel 82801DB (ICH4) LPC bridge (00:1f.0, 8086:24c0) and SMBus
 * controller (00:1f.3, 8086:24c3).
 *
 * LPC bridge, D31:F0 configuration registers used here (ICH4 datasheet,
 * 290744, section 9.1):
 *
 *   40h PMBASE, 44h ACPI_CNTL (bit 4 ACPI_EN): the 128-byte PM I/O block
 *       (PM1_STS/EN/CNT, the 3.579545 MHz PM1_TMR at +08h, GPE0, SMI_EN/STS
 *       at +30h/+34h, TCO at +60h). Stored, apart from the timer and the
 *       write-1-to-clear status registers.
 *   4Eh BIOS_CNTL, 54h TCO_CNTL
 *   58h GPIOBASE, 5Ch GPIO_CNTL (bit 4 GPIO_EN): the 64-byte GPIO block
 *   60h-63h PIRQA-D_ROUT, 68h-6Bh PIRQE-H_ROUT: bit 7 IRQEN# (1 = off),
 *       3:0 the ISA IRQ the PIRQ is steered to
 *   D8h RTC_CONF (bit 2: upper 128 bytes of CMOS at 72h/73h)
 *   E0h-F2h LPC decode / FWH select (stored)
 *
 * It also owns the ISA bus with the RTC (128 bytes in the MC146818 model,
 * the upper bank here), the 8237 DMA, port 80h (POST codes, traced) and the
 * reset control register at CF9h.
 *
 * Port EBh is an I/O delay port: nothing claims it, so a write goes out as
 * an LPC I/O cycle and its time is the point. The BIOS's POST checks it
 * (error 140: 2097 writes to EBh must take 1 to 10 ticks of its 1 ms PIT
 * tick, so 0.5 to 4.8 us each), so accesses are held "io-delay-ns" apart
 * (default 2000, the middle of that window with room for host timer
 * jitter; 0 turns it off). Under TCG the rest of that is spun. Under
 * WHPX / KVM an access is a VM exit and takes longer than that; within a
 * burst the excess is taken off the virtual clock (cpu_clock_stall), so
 * the guest's PIT sees LPC timing. Port 80h is not slowed: the BIOS's idle
 * loop writes POST codes there millions of times. Both are handled without
 * the BQL. Under -icount virtual time does not move while the host spins,
 * so there the delay is skipped.
 *
 * The SMBus host (D31:F3) is QEMU's PM SMBus behind BAR 4 (20h), enabled by
 * HOSTC (40h) bit 0, as on ICH9. The BIOS's DRAM init points it at 2000h
 * and reads the SPD there.
 *
 * Which INTx line each ICH4 function uses and which PIRQ it lands on is the
 * ICH4's fixed internal routing; see msntv2_ich4_map_irq().
 *
 * See docs/msntv2/MSNTV2.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/range.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bus.h"
#include "hw/isa/isa.h"
#include "hw/dma/i8257.h"
#include "hw/rtc/mc146818rtc.h"
#include "hw/i2c/pm_smbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "exec/icount.h"
#include "system/cpu-timers.h"
#include "qom/object.h"
#include "msntv2.h"
#include "trace.h"

#define ICH4_PMBASE         0x40
#define ICH4_ACPI_CNTL      0x44
#define ICH4_ACPI_EN        0x10
#define ICH4_GPIOBASE       0x58
#define ICH4_GPIO_CNTL      0x5c
#define ICH4_GPIO_EN        0x10
#define ICH4_PIRQA_ROUT     0x60
#define ICH4_PIRQE_ROUT     0x68
#define ICH4_PIRQ_DISABLE   0x80
#define ICH4_PIRQ_IRQ_MASK  0x0f
#define ICH4_RTC_CONF       0xd8
#define ICH4_RTC_U128E      0x04

#define ICH4_PM_SIZE        0x80
#define ICH4_GPIO_SIZE      0x40
#define ICH4_PM_TMR_FREQ    3579545

#define ICH4_NB_PIRQS       8

OBJECT_DECLARE_SIMPLE_TYPE(ICH4LPCState, ICH4_LPC)
OBJECT_DECLARE_SIMPLE_TYPE(ICH4SMBState, ICH4_SMBUS)

struct ICH4LPCState {
    PCIDevice parent_obj;

    ISABus *isa_bus;
    qemu_irq *gsi;
    MC146818RtcState rtc;

    MemoryRegion pm_io;
    MemoryRegion gpio_io;
    MemoryRegion rtc_hi_io;
    MemoryRegion post_io;
    MemoryRegion delay_io;
    MemoryRegion rst_io;

    uint8_t pm[ICH4_PM_SIZE];
    uint8_t gpio[ICH4_GPIO_SIZE];
    uint8_t cmos_hi[128];
    uint8_t cmos_hi_index;
    uint8_t rst_cnt;
    uint8_t post;
    int pirq_level[ICH4_NB_PIRQS];
    uint8_t revision;
    uint32_t io_delay_ns;
    int64_t io_delay_last;
};

struct ICH4SMBState {
    PCIDevice parent_obj;

    PMSMBus smb;
};

/* ---- PIRQ steering ------------------------------------------------------ */

static int ich4_pirq_rout_reg(int pirq)
{
    return pirq < 4 ? ICH4_PIRQA_ROUT + pirq : ICH4_PIRQE_ROUT + pirq - 4;
}

static void ich4_update_irqs(ICH4LPCState *s)
{
    PCIDevice *d = PCI_DEVICE(s);
    int level[ISA_NUM_IRQS] = { 0 };
    bool used[ISA_NUM_IRQS] = { false };
    int i;

    for (i = 0; i < ICH4_NB_PIRQS; i++) {
        uint8_t rout = d->config[ich4_pirq_rout_reg(i)];
        int irq = rout & ICH4_PIRQ_IRQ_MASK;

        if (rout & ICH4_PIRQ_DISABLE) {
            continue;
        }
        /* IRQ 0, 1, 2, 8 and 13 are reserved */
        if (irq < 3 || irq == 8 || irq == 13) {
            continue;
        }
        used[irq] = true;
        level[irq] |= s->pirq_level[i];
    }
    for (i = 0; i < ISA_NUM_IRQS; i++) {
        if (used[i]) {
            qemu_set_irq(s->gsi[i], level[i]);
        }
    }
}

static void ich4_set_pirq(void *opaque, int pirq, int level)
{
    ICH4LPCState *s = opaque;

    if (s->pirq_level[pirq] != level) {
        trace_msntv2_ich4_pirq(pirq, level);
    }
    s->pirq_level[pirq] = level;
    ich4_update_irqs(s);
}

/*
 * Fixed INTx -> PIRQ routing of the ICH4 (datasheet section 5.9.2): the IGD
 * (00:02.0) INTA on PIRQA, UHCI #1-#3 INTA/B/C on PIRQA/D/C, EHCI INTD on
 * PIRQH, IDE native mode on PIRQC, SMBus / AC'97 / MC'97 INTB on PIRQB, the
 * integrated LAN on PIRQE. Bus 1 comes through the hub bridge (00:1e.0),
 * whose secondary bus swizzle puts 01:08.0 INTA on bridge pin A: the LAN.
 */
static int msntv2_ich4_map_irq(PCIDevice *pci_dev, int intx)
{
    int slot = PCI_SLOT(pci_dev->devfn);
    int func = PCI_FUNC(pci_dev->devfn);

    switch (slot) {
    case 2:
        return 0;
    case 0x1d:
        switch (func) {
        case 0: return 0;
        case 1: return 3;
        case 2: return 2;
        default: return 7;
        }
    case 0x1e:
        return 4 + (intx & 3);
    case 0x1f:
        return func == 1 ? 2 : 1;
    }
    return intx & 3;
}

static PCIINTxRoute ich4_route_intx(void *opaque, int pirq)
{
    ICH4LPCState *s = opaque;
    PCIDevice *d = PCI_DEVICE(s);
    uint8_t rout = d->config[ich4_pirq_rout_reg(pirq)];
    PCIINTxRoute route;

    if (rout & ICH4_PIRQ_DISABLE) {
        route.mode = PCI_INTX_DISABLED;
        route.irq = -1;
    } else {
        route.mode = PCI_INTX_ENABLED;
        route.irq = rout & ICH4_PIRQ_IRQ_MASK;
    }
    return route;
}

/* ---- PM I/O (PMBASE) ---------------------------------------------------- */

static uint32_t ich4_pm_timer(void)
{
    return muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), ICH4_PM_TMR_FREQ,
                    NANOSECONDS_PER_SECOND) & 0xffffff;
}

static bool ich4_pm_w1c(hwaddr addr)
{
    return addr < 0x02 ||                       /* PM1_STS */
           (addr >= 0x28 && addr < 0x2c) ||     /* GPE0_STS */
           (addr >= 0x34 && addr < 0x38) ||     /* SMI_STS */
           (addr >= 0x64 && addr < 0x68);       /* TCO1/2_STS */
}

static uint64_t ich4_pm_read(void *opaque, hwaddr addr, unsigned size)
{
    ICH4LPCState *s = opaque;
    uint64_t val = 0;
    unsigned i;

    if (addr >= 0x08 && addr < 0x0c) {
        val = ich4_pm_timer() >> ((addr - 0x08) * 8);
    } else {
        for (i = 0; i < size && addr + i < ICH4_PM_SIZE; i++) {
            val |= (uint64_t)s->pm[addr + i] << (i * 8);
        }
    }
    trace_msntv2_ich4_pm_read(addr, val, size);
    return val;
}

static void ich4_pm_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    ICH4LPCState *s = opaque;
    unsigned i;

    trace_msntv2_ich4_pm_write(addr, val, size);
    for (i = 0; i < size && addr + i < ICH4_PM_SIZE; i++) {
        uint8_t b = val >> (i * 8);
        hwaddr a = addr + i;

        if (a >= 0x08 && a < 0x0c) {
            continue;                           /* PM1_TMR */
        }
        if (ich4_pm_w1c(a)) {
            s->pm[a] &= ~b;
        } else {
            s->pm[a] = b;
        }
    }
    /* PM1_CNT SLP_EN with SLP_TYP 7 (S5): soft off */
    if (addr <= 0x05 && addr + size > 0x05 && (s->pm[0x05] & 0x20)) {
        s->pm[0x05] &= ~0x20;
        if (((s->pm[0x05] >> 2) & 7) == 7) {
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        }
    }
}

static const MemoryRegionOps ich4_pm_ops = {
    .read = ich4_pm_read,
    .write = ich4_pm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- GPIO (GPIOBASE) ---------------------------------------------------- */

static uint64_t ich4_gpio_read(void *opaque, hwaddr addr, unsigned size)
{
    ICH4LPCState *s = opaque;
    uint64_t val = 0;
    unsigned i;

    for (i = 0; i < size && addr + i < ICH4_GPIO_SIZE; i++) {
        val |= (uint64_t)s->gpio[addr + i] << (i * 8);
    }
    trace_msntv2_ich4_gpio_read(addr, val, size);
    return val;
}

static void ich4_gpio_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    ICH4LPCState *s = opaque;
    unsigned i;

    trace_msntv2_ich4_gpio_write(addr, val, size);
    for (i = 0; i < size && addr + i < ICH4_GPIO_SIZE; i++) {
        s->gpio[addr + i] = val >> (i * 8);
    }
}

static const MemoryRegionOps ich4_gpio_ops = {
    .read = ich4_gpio_read,
    .write = ich4_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- the upper 128 bytes of CMOS (72h/73h, aliased at 74h-77h) ---------- */

static uint64_t ich4_rtc_hi_read(void *opaque, hwaddr addr, unsigned size)
{
    ICH4LPCState *s = opaque;

    if (!(PCI_DEVICE(s)->config[ICH4_RTC_CONF] & ICH4_RTC_U128E)) {
        return 0xff;
    }
    if (addr & 1) {
        return s->cmos_hi[s->cmos_hi_index & 0x7f];
    }
    return s->cmos_hi_index;
}

static void ich4_rtc_hi_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    ICH4LPCState *s = opaque;

    if (!(PCI_DEVICE(s)->config[ICH4_RTC_CONF] & ICH4_RTC_U128E)) {
        return;
    }
    if (addr & 1) {
        s->cmos_hi[s->cmos_hi_index & 0x7f] = val;
    } else {
        s->cmos_hi_index = val;
    }
}

static const MemoryRegionOps ich4_rtc_hi_ops = {
    .read = ich4_rtc_hi_read,
    .write = ich4_rtc_hi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

/* ---- ports 80h (POST codes) and EBh (I/O delay), CF9h (reset control) -- */

/*
 * Make back-to-back accesses io_delay_ns apart as the guest's clock sees
 * them. Faster than that (TCG): spin for the rest. Slower, but still in a
 * burst (a VM exit per access under WHPX / KVM: several us), the extra is
 * the accelerator's, not the LPC bus's: hold the virtual clock back by it.
 */
#define ICH4_IO_DELAY_BURST_NS  20000

static void ich4_io_delay(ICH4LPCState *s)
{
    int64_t now, gap;

    if (!s->io_delay_ns || icount_enabled()) {
        return;
    }
    now = get_clock();
    gap = now - qatomic_read(&s->io_delay_last);
    if (gap < s->io_delay_ns) {
        int64_t end = now - gap + s->io_delay_ns;

        while (now < end) {
            now = get_clock();
        }
    } else if (gap < ICH4_IO_DELAY_BURST_NS) {
        cpu_clock_stall(gap - s->io_delay_ns);
    }
    qatomic_set(&s->io_delay_last, now);
}

static uint64_t ich4_post_read(void *opaque, hwaddr addr, unsigned size)
{
    return qatomic_read(&ICH4_LPC(opaque)->post);
}

static void ich4_post_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    ICH4LPCState *s = opaque;

    qatomic_set(&s->post, val);
    trace_msntv2_post(val);
}

static uint64_t ich4_delay_read(void *opaque, hwaddr addr, unsigned size)
{
    ich4_io_delay(opaque);
    return 0xff;
}

static void ich4_delay_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    trace_msntv2_ich4_io_delay(val);
    ich4_io_delay(opaque);
}

static const MemoryRegionOps ich4_delay_ops = {
    .read = ich4_delay_read,
    .write = ich4_delay_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

static const MemoryRegionOps ich4_post_ops = {
    .read = ich4_post_read,
    .write = ich4_post_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

static uint64_t ich4_rst_read(void *opaque, hwaddr addr, unsigned size)
{
    return ICH4_LPC(opaque)->rst_cnt;
}

static void ich4_rst_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned size)
{
    ICH4LPCState *s = opaque;

    trace_msntv2_ich4_reset(val);
    if (val & 0x04) {               /* RST_CPU */
        s->rst_cnt = 0;
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    s->rst_cnt = val & 0x02;        /* SYS_RST: full reset next time */
}

static const MemoryRegionOps ich4_rst_ops = {
    .read = ich4_rst_read,
    .write = ich4_rst_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

/* ---- configuration space ------------------------------------------------ */

static void ich4_update_io(ICH4LPCState *s)
{
    PCIDevice *d = PCI_DEVICE(s);
    uint16_t pmbase = pci_get_word(d->config + ICH4_PMBASE) & 0xff80;
    uint16_t gpiobase = pci_get_word(d->config + ICH4_GPIOBASE) & 0xffc0;

    memory_region_transaction_begin();
    memory_region_set_address(&s->pm_io, pmbase);
    memory_region_set_enabled(&s->pm_io,
        pmbase && (d->config[ICH4_ACPI_CNTL] & ICH4_ACPI_EN));
    memory_region_set_address(&s->gpio_io, gpiobase);
    memory_region_set_enabled(&s->gpio_io,
        gpiobase && (d->config[ICH4_GPIO_CNTL] & ICH4_GPIO_EN));
    memory_region_transaction_commit();
}

static void ich4_lpc_write_config(PCIDevice *d, uint32_t addr, uint32_t val,
                                  int len)
{
    ICH4LPCState *s = ICH4_LPC(d);

    trace_msntv2_ich4_lpc_write(addr, val, len);
    pci_default_write_config(d, addr, val, len);
    if (ranges_overlap(addr, len, ICH4_PMBASE, 8) ||
        ranges_overlap(addr, len, ICH4_GPIOBASE, 8)) {
        ich4_update_io(s);
    }
    if (ranges_overlap(addr, len, ICH4_PIRQA_ROUT, 4) ||
        ranges_overlap(addr, len, ICH4_PIRQE_ROUT, 4)) {
        pci_bus_fire_intx_routing_notifier(pci_get_bus(d));
        ich4_update_irqs(s);
    }
}

static void ich4_lpc_reset(DeviceState *dev)
{
    ICH4LPCState *s = ICH4_LPC(dev);
    PCIDevice *d = PCI_DEVICE(dev);
    int i;

    memset(d->config + PCI_CONFIG_HEADER_SIZE, 0,
           PCI_CONFIG_SPACE_SIZE - PCI_CONFIG_HEADER_SIZE);
    pci_set_long(d->config + ICH4_PMBASE, 0x00000001);
    pci_set_long(d->config + ICH4_GPIOBASE, 0x00000001);
    for (i = 0; i < 4; i++) {
        d->config[ICH4_PIRQA_ROUT + i] = ICH4_PIRQ_DISABLE;
        d->config[ICH4_PIRQE_ROUT + i] = ICH4_PIRQ_DISABLE;
    }
    d->config[0x64] = 0x10;                     /* SERIRQ_CNTL */
    d->config[0xe3] = 0xff;                     /* FB_DEC_EN1 */
    d->config[0xe8] = 0x00; d->config[0xe9] = 0x11;
    d->config[0xea] = 0x22; d->config[0xeb] = 0x33; /* FWH_SEL1 */
    d->config[0xee] = 0x67; d->config[0xef] = 0x45; /* FWH_SEL2 */
    d->config[0xf0] = 0x0f;                     /* FWH_DEC_EN1 */

    memset(s->pm, 0, sizeof(s->pm));
    memset(s->gpio, 0, sizeof(s->gpio));
    pci_set_long(s->gpio + 0x00, 0x1a003180);   /* GPIO_USE_SEL */
    pci_set_long(s->gpio + 0x04, 0x0000ffff);   /* GP_IO_SEL */
    pci_set_long(s->gpio + 0x0c, 0x1b3f0000);   /* GP_LVL */
    pci_set_long(s->gpio + 0x30, 0x00000300);   /* GPIO_USE_SEL2 */
    pci_set_long(s->gpio + 0x34, 0x00000300);   /* GP_IO_SEL2 */
    s->rst_cnt = 0;
    memset(s->pirq_level, 0, sizeof(s->pirq_level));
    ich4_update_io(s);
}

static void ich4_lpc_realize(PCIDevice *d, Error **errp)
{
    ICH4LPCState *s = ICH4_LPC(d);
    PCIBus *pci_bus = pci_get_bus(d);
    Object *obj = OBJECT(d);

    d->config[PCI_REVISION_ID] = s->revision;
    d->config[PCI_HEADER_TYPE] |= PCI_HEADER_TYPE_MULTI_FUNCTION;

    s->isa_bus = isa_bus_new(DEVICE(d), get_system_memory(),
                             pci_address_space_io(d), errp);
    if (!s->isa_bus) {
        return;
    }

    /* everything from 40h up is the BIOS's to program */
    memset(d->wmask + PCI_CONFIG_HEADER_SIZE, 0xff,
           PCI_CONFIG_SPACE_SIZE - PCI_CONFIG_HEADER_SIZE);
    pci_set_word(d->wmask + ICH4_PMBASE, 0xff80);
    pci_set_word(d->wmask + ICH4_GPIOBASE, 0xffc0);

    memory_region_init_io(&s->pm_io, obj, &ich4_pm_ops, s, "ich4-pm",
                          ICH4_PM_SIZE);
    memory_region_set_enabled(&s->pm_io, false);
    memory_region_add_subregion(pci_address_space_io(d), 0, &s->pm_io);

    memory_region_init_io(&s->gpio_io, obj, &ich4_gpio_ops, s, "ich4-gpio",
                          ICH4_GPIO_SIZE);
    memory_region_set_enabled(&s->gpio_io, false);
    memory_region_add_subregion(pci_address_space_io(d), 0, &s->gpio_io);

    memory_region_init_io(&s->rtc_hi_io, obj, &ich4_rtc_hi_ops, s,
                          "ich4-rtc-upper", 6);
    memory_region_add_subregion(pci_address_space_io(d), 0x72, &s->rtc_hi_io);

    memory_region_init_io(&s->post_io, obj, &ich4_post_ops, s, "ich4-post", 1);
    memory_region_add_subregion(pci_address_space_io(d), 0x80, &s->post_io);

    memory_region_init_io(&s->delay_io, obj, &ich4_delay_ops, s,
                          "ich4-io-delay", 1);
    memory_region_add_subregion(pci_address_space_io(d), 0xeb, &s->delay_io);
    /*
     * The delay must not hold the BQL: a run of back-to-back delay writes
     * would starve the main loop of it and the PIT tick being measured
     * against would stop.
     */
    memory_region_enable_lockless_io(&s->post_io);
    memory_region_enable_lockless_io(&s->delay_io);

    memory_region_init_io(&s->rst_io, obj, &ich4_rst_ops, s, "ich4-rst-cnt",
                          1);
    memory_region_add_subregion_overlap(pci_address_space_io(d), 0xcf9,
                                        &s->rst_io, 1);

    i8257_dma_init(obj, s->isa_bus, 0);

    pci_bus_irqs(pci_bus, ich4_set_pirq, s, ICH4_NB_PIRQS);
    pci_bus_map_irqs(pci_bus, msntv2_ich4_map_irq);
    pci_bus_set_route_irq_fn(pci_bus, ich4_route_intx);
}

/* called by the machine once the GSIs exist (they need the CPU's PIC) */
ISABus *msntv2_ich4_lpc_attach(PCIDevice *lpc, qemu_irq *gsi)
{
    ICH4LPCState *s = ICH4_LPC(lpc);
    uint32_t irq;

    s->gsi = gsi;
    isa_bus_register_input_irqs(s->isa_bus, gsi);

    qdev_prop_set_int32(DEVICE(&s->rtc), "base_year", 2000);
    qdev_realize(DEVICE(&s->rtc), BUS(s->isa_bus), &error_fatal);
    irq = object_property_get_uint(OBJECT(&s->rtc), "irq", &error_fatal);
    isa_connect_gpio_out(ISA_DEVICE(&s->rtc), 0, irq);
    return s->isa_bus;
}

ISADevice *msntv2_ich4_lpc_rtc(PCIDevice *lpc)
{
    return ISA_DEVICE(&ICH4_LPC(lpc)->rtc);
}

static void ich4_lpc_initfn(Object *obj)
{
    ICH4LPCState *s = ICH4_LPC(obj);

    object_initialize_child(obj, "rtc", &s->rtc, TYPE_MC146818_RTC);
}

static int ich4_lpc_post_load(void *opaque, int version_id)
{
    ICH4LPCState *s = opaque;

    ich4_update_io(s);
    ich4_update_irqs(s);
    return 0;
}

static const VMStateDescription vmstate_ich4_lpc = {
    .name = "msntv2-ich4-lpc",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ich4_lpc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ICH4LPCState),
        VMSTATE_UINT8_ARRAY(pm, ICH4LPCState, ICH4_PM_SIZE),
        VMSTATE_UINT8_ARRAY(gpio, ICH4LPCState, ICH4_GPIO_SIZE),
        VMSTATE_UINT8_ARRAY(cmos_hi, ICH4LPCState, 128),
        VMSTATE_UINT8(cmos_hi_index, ICH4LPCState),
        VMSTATE_UINT8(rst_cnt, ICH4LPCState),
        VMSTATE_INT32_ARRAY(pirq_level, ICH4LPCState, ICH4_NB_PIRQS),
        VMSTATE_END_OF_LIST()
    }
};

static const Property ich4_lpc_props[] = {
    DEFINE_PROP_UINT8("revision", ICH4LPCState, revision, 0x02),
    DEFINE_PROP_UINT32("io-delay-ns", ICH4LPCState, io_delay_ns, 2000),
};

static void ich4_lpc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = ich4_lpc_realize;
    k->config_write = ich4_lpc_write_config;
    k->vendor_id = PCI_VENDOR_ID_INTEL;
    k->device_id = 0x24c0;
    k->class_id = PCI_CLASS_BRIDGE_ISA;
    dc->desc = "Intel 82801DB (ICH4) LPC bridge (MSN TV 2)";
    dc->vmsd = &vmstate_ich4_lpc;
    device_class_set_legacy_reset(dc, ich4_lpc_reset);
    device_class_set_props(dc, ich4_lpc_props);
    dc->user_creatable = false;
    dc->hotpluggable = false;
}

static const TypeInfo ich4_lpc_info = {
    .name          = TYPE_ICH4_LPC,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ICH4LPCState),
    .instance_init = ich4_lpc_initfn,
    .class_init    = ich4_lpc_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

/* ---- SMBus (D31:F3) ----------------------------------------------------- */

#define ICH4_SMB_HOSTC      0x40
#define ICH4_SMB_HST_EN     0x01
#define ICH4_SMB_I2C_EN     0x04

static void ich4_smbus_write_config(PCIDevice *d, uint32_t addr, uint32_t val,
                                    int len)
{
    ICH4SMBState *s = ICH4_SMBUS(d);

    pci_default_write_config(d, addr, val, len);
    if (range_covers_byte(addr, len, ICH4_SMB_HOSTC)) {
        uint8_t hostc = d->config[ICH4_SMB_HOSTC];

        memory_region_set_enabled(&s->smb.io, hostc & ICH4_SMB_HST_EN);
        s->smb.i2c_enable = (hostc & ICH4_SMB_I2C_EN) != 0;
    }
}

static void ich4_smb_set_irq(PMSMBus *pmsmb, bool enabled)
{
    ICH4SMBState *s = pmsmb->opaque;

    trace_msntv2_ich4_smb_irq(enabled);
    pci_set_irq(PCI_DEVICE(s), enabled);
}

static void ich4_smbus_realize(PCIDevice *d, Error **errp)
{
    ICH4SMBState *s = ICH4_SMBUS(d);

    pci_config_set_interrupt_pin(d->config, 0x02);      /* INTB */
    d->wmask[ICH4_SMB_HOSTC] = 0x07;
    pm_smbus_init(DEVICE(d), &s->smb, false);
    memory_region_set_enabled(&s->smb.io, false);
    pci_register_bar(d, 4, PCI_BASE_ADDRESS_SPACE_IO, &s->smb.io);
    s->smb.set_irq = ich4_smb_set_irq;
    s->smb.opaque = s;
}

I2CBus *msntv2_ich4_smbus(PCIDevice *smb)
{
    return ICH4_SMBUS(smb)->smb.smbus;
}

static const VMStateDescription vmstate_ich4_smbus = {
    .name = "msntv2-ich4-smbus",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ICH4SMBState),
        VMSTATE_STRUCT(smb, ICH4SMBState, 1, pmsmb_vmstate, PMSMBus),
        VMSTATE_END_OF_LIST()
    }
};

static void ich4_smbus_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = ich4_smbus_realize;
    k->config_write = ich4_smbus_write_config;
    k->vendor_id = PCI_VENDOR_ID_INTEL;
    k->device_id = 0x24c3;
    k->revision = 0x02;
    k->class_id = PCI_CLASS_SERIAL_SMBUS;
    k->subsystem_vendor_id = PCI_VENDOR_ID_INTEL;
    k->subsystem_id = 0x24c0;
    dc->desc = "Intel 82801DB (ICH4) SMBus controller (MSN TV 2)";
    dc->vmsd = &vmstate_ich4_smbus;
    dc->user_creatable = false;
}

static const TypeInfo ich4_smbus_info = {
    .name          = TYPE_ICH4_SMBUS,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ICH4SMBState),
    .class_init    = ich4_smbus_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void ich4_register_types(void)
{
    type_register_static(&ich4_lpc_info);
    type_register_static(&ich4_smbus_info);
}

type_init(ich4_register_types)
