/*
 * Compaq Professional Workstation AP500: the I/O controller at 0x2E/0x2F.
 *
 * The AP500 System ROM (686W5) drives a configuration index/data pair at
 * 0x2E/0x2F with no entry key, uses index 07h as a logical-device select and
 * 30h/60h-61h-style per-device registers, and keeps its own state flags in
 * global register 21h: bit 7 and bit 6 are set by the ROM (E000:C474,
 * E000:C484) and tested on reset (F000:4A1C) and before every protected-mode
 * entry (E000:C459) to choose between the ROM copy at E0000 and the flash
 * alias at FFFE0000.
 *
 * The part is a National Semiconductor PC87307 (board photo of a 1999
 * system board 149872-001/402124-001: U-"SIO" marked PC87307-IBY/VUL), whose
 * logical devices match what the ROM programs (0 KBC, 1 mouse, 2 RTC, 3 FDC,
 * 4 parallel, 5 UART2, 6 UART1, 7 GPIO, 8 power management). Modelled as a
 * register file: global registers 00h-2Fh, per-logical-device registers
 * 30h-FFh, reading back what was written and 00h after power-on, except the
 * read-only SID register (20h) = C0h, the PC87307's ID; hard-reset values
 * are the datasheet's (standard PC-AT addresses, UARTs/parallel inactive),
 * and SIOC1 (21h) keeps its lockable scratch bits 7,6 - which the ROM uses
 * as its ROM-shadow state flags. No device behind it is modelled
 * (QEMU's fixed-address serial/parallel/floppy are separate; x-decode
 * makes them follow the logical devices' activate and base registers).
 * See PrevueWork hollywood_work/ref/ap500.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/isa/isa.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "trace.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/nvram/eeprom_at24c.h"
#include "hw/i2c/i2c.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "system/block-backend.h"
#include "qapi/error.h"
#include "system/runstate.h"
#include "hw/core/irq.h"
#include "hw/block/fdc.h"
#include "hw/char/serial-isa.h"
#include "hw/char/parallel-isa.h"

#define TYPE_AP500_SIO "ap500-sio"
OBJECT_DECLARE_SIMPLE_TYPE(AP500SioState, AP500_SIO)

#define AP500_SIO_BASE      0x2e
#define AP500_SIO_GLOBALS   0x30
#define AP500_SIO_LDN_REG   0x07
#define AP500_SIO_SID_REG   0x20
#define AP500_SIO_SID       0xc0    /* PC87307 (PC97307 = CFh) */
#define AP500_SIO_NLDN      16
#define AP500_SIO_SIOC1     0x21
#define AP500_SIO_SIOC1_LOCK    0x20    /* locks scratch bits 7,6 */
#define AP500_SIO_SIOC1_SCRATCH 0xc0
#define AP500_SIO_SIOC1_RO      0x10    /* XDB select: CFG1 strap */
#define AP500_SIO_SIOC2     0x22

/*
 * Hard-reset values from the PC87307/PC97307 datasheet (March 1998),
 * Tables 2-12 to 2-20. Straps assumed for this board: BADDR1,0 = 11
 * (index/data at 2Eh/2Fh, Config state at reset), CFG0 = 1 (KBC, RTC and FDC
 * wake up active), CFG1 = 0 (no X-Bus data buffer), SELCS = 0.
 */
static const struct { uint8_t ldn, reg, val; } ap500_sio_defaults[] = {
    { 0, 0x30, 0x01 }, { 0, 0x61, 0x60 }, { 0, 0x63, 0x64 },   /* KBC */
    { 0, 0x70, 0x01 }, { 0, 0x71, 0x02 }, { 0, 0x74, 0x04 }, { 0, 0x75, 0x04 },
    { 1, 0x70, 0x0c }, { 1, 0x71, 0x02 }, { 1, 0x74, 0x04 }, { 1, 0x75, 0x04 },
    { 2, 0x30, 0x01 }, { 2, 0x61, 0x70 }, { 2, 0x70, 0x08 },   /* RTC/APC */
    { 2, 0x74, 0x04 }, { 2, 0x75, 0x04 },
    { 3, 0x30, 0x01 }, { 3, 0x60, 0x03 }, { 3, 0x61, 0xf2 },   /* FDC */
    { 3, 0x70, 0x06 }, { 3, 0x71, 0x03 }, { 3, 0x74, 0x02 }, { 3, 0x75, 0x04 },
    { 4, 0x60, 0x02 }, { 4, 0x61, 0x78 }, { 4, 0x70, 0x07 },   /* parallel */
    { 4, 0x74, 0x04 }, { 4, 0x75, 0x04 },
    { 5, 0x60, 0x02 }, { 5, 0x61, 0xf8 }, { 5, 0x70, 0x03 },   /* UART2/IR */
    { 5, 0x71, 0x03 }, { 5, 0x74, 0x04 }, { 5, 0x75, 0x04 },
    { 6, 0x60, 0x03 }, { 6, 0x61, 0xf8 }, { 6, 0x70, 0x04 },   /* UART1 */
    { 6, 0x71, 0x03 }, { 6, 0x74, 0x04 }, { 6, 0x75, 0x04 },
    { 7, 0x74, 0x04 }, { 7, 0x75, 0x04 },                      /* GPIO */
    { 8, 0x74, 0x04 }, { 8, 0x75, 0x04 },                      /* PM */
};

/* "Report no DMA assignment" registers: read-only 04h. */
static bool ap500_sio_ro(uint8_t ldn, uint8_t reg)
{
    switch (reg) {
    case 0x74:
        return ldn != 3 && ldn != 4 && ldn != 5;
    case 0x75:
        return ldn != 5;
    }
    return false;
}

struct AP500SioState {
    ISADevice parent_obj;

    MemoryRegion io;
    uint8_t index;
    uint8_t global[AP500_SIO_GLOBALS];
    uint8_t ldn[AP500_SIO_NLDN][256 - AP500_SIO_GLOBALS];
    bool decode;                /* x-decode: devices follow 30h/60h/61h */
};

/*
 * x-decode: QEMU's fixed-address FDC, parallel port and UARTs decode where
 * the PC87307 puts them, and only while their logical device is activated
 * (30h bit 0), as on the real chip: LDN 3 FDC (base 60h/61h, register block
 * at base & ~7), 4 parallel, 5 UART2 (QEMU serial index 1), 6 UART1
 * (index 0). POST deactivates them all before its security setup probes
 * 3F0h/3F8h/2F8h for an empty bus (F000:8D9A), and activates what the
 * stored configuration enables; the PnP BIOS's Set Device Node does it for
 * a PnP OS. On by default, together with the ASIC's x-sec-latch=off: with
 * the latch set POST skips that setup and nothing would activate them. Off
 * leaves them always decoding, the old behaviour.
 */
static ISADevice *ap500_sio_dev(const char *type, int index)
{
    Object *isa = object_resolve_path_type("", TYPE_ISA_BUS, NULL);
    BusChild *kid;

    if (!isa) {
        return NULL;
    }
    QTAILQ_FOREACH(kid, &BUS(isa)->children, sibling) {
        Object *o = OBJECT(kid->child);

        if (object_dynamic_cast(o, type) &&
            (index < 0 ||
             object_property_get_uint(o, "index", NULL) == (uint64_t)index)) {
            return ISA_DEVICE(o);
        }
    }
    return NULL;
}

static void ap500_sio_apply(AP500SioState *s, int ldn)
{
    const uint8_t *r = s->ldn[ldn];
    bool on = r[0x30 - AP500_SIO_GLOBALS] & 1;
    uint16_t base = r[0x60 - AP500_SIO_GLOBALS] << 8 |
                    r[0x61 - AP500_SIO_GLOBALS];
    ISADevice *d;

    switch (ldn) {
    case 3:
        if ((d = ap500_sio_dev(TYPE_ISA_FDC, -1))) {
            if (on && base) {
                isa_fdc_set_iobase(d, base & ~7);
            }
            isa_fdc_set_enabled(d, on && base);
        }
        break;
    case 4:
        if ((d = ap500_sio_dev(TYPE_ISA_PARALLEL, 0))) {
            if (on && base) {
                isa_parallel_set_iobase(d, base);
            }
            isa_parallel_set_enabled(d, on && base);
        }
        break;
    case 5:
    case 6:
        if ((d = ap500_sio_dev(TYPE_ISA_SERIAL, ldn == 6 ? 0 : 1))) {
            if (on && base) {
                isa_serial_set_iobase(d, base);
            }
            isa_serial_set_enabled(d, on && base);
        }
        break;
    }
}

static void ap500_sio_apply_all(AP500SioState *s)
{
    if (s->decode) {
        for (int ldn = 3; ldn <= 6; ldn++) {
            ap500_sio_apply(s, ldn);
        }
    }
}

static uint8_t *ap500_sio_reg(AP500SioState *s)
{
    if (s->index < AP500_SIO_GLOBALS) {
        return &s->global[s->index];
    }
    return &s->ldn[s->global[AP500_SIO_LDN_REG] % AP500_SIO_NLDN]
                  [s->index - AP500_SIO_GLOBALS];
}

static uint64_t ap500_sio_read(void *opaque, hwaddr addr, unsigned size)
{
    AP500SioState *s = opaque;
    uint8_t val;

    if (addr == 0) {
        return s->index;
    }
    val = *ap500_sio_reg(s);
    trace_ap500_sio_read(s->global[AP500_SIO_LDN_REG], s->index, val);
    return val;
}

static void ap500_sio_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    AP500SioState *s = opaque;

    if (addr == 0) {
        s->index = val;
        return;
    }
    trace_ap500_sio_write(s->global[AP500_SIO_LDN_REG], s->index, val);
    if (s->index == AP500_SIO_SID_REG) {
        return;                         /* SID is read-only */
    }
    if (s->index == AP500_SIO_SIOC1) {
        uint8_t old = s->global[AP500_SIO_SIOC1];
        uint8_t keep = AP500_SIO_SIOC1_RO;

        if (old & AP500_SIO_SIOC1_LOCK) {
            keep |= AP500_SIO_SIOC1_SCRATCH;
        }
        /* the lock bit is cleared only by a hardware reset */
        s->global[AP500_SIO_SIOC1] = (old & keep) | (val & ~keep) |
                                     (old & AP500_SIO_SIOC1_LOCK);
        return;
    }
    if (s->index >= AP500_SIO_GLOBALS &&
        ap500_sio_ro(s->global[AP500_SIO_LDN_REG], s->index)) {
        return;
    }
    *ap500_sio_reg(s) = val;
    if (s->decode && s->index >= AP500_SIO_GLOBALS &&
        (s->index == 0x30 || s->index == 0x60 || s->index == 0x61)) {
        uint8_t ldn = s->global[AP500_SIO_LDN_REG];

        if (ldn >= 3 && ldn <= 6) {
            ap500_sio_apply(s, ldn);
        }
    }
}

static const MemoryRegionOps ap500_sio_ops = {
    .read = ap500_sio_read,
    .write = ap500_sio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void ap500_sio_reset(DeviceState *d)
{
    AP500SioState *s = AP500_SIO(d);

    s->index = 0;
    memset(s->global, 0, sizeof(s->global));
    memset(s->ldn, 0, sizeof(s->ldn));
    s->global[AP500_SIO_SID_REG] = AP500_SIO_SID;
    s->global[AP500_SIO_SIOC1] = 0x04;  /* PC-AT drive mode; SELCS = CFG1 = 0 */
    s->global[AP500_SIO_SIOC2] = 0x03;  /* BADDR1,0 = 11: 2Eh/2Fh */
    for (size_t i = 0; i < ARRAY_SIZE(ap500_sio_defaults); i++) {
        s->ldn[ap500_sio_defaults[i].ldn]
              [ap500_sio_defaults[i].reg - AP500_SIO_GLOBALS] =
            ap500_sio_defaults[i].val;
    }
    ap500_sio_apply_all(s);
}

static void ap500_sio_realize(DeviceState *dev, Error **errp)
{
    AP500SioState *s = AP500_SIO(dev);

    memory_region_init_io(&s->io, OBJECT(s), &ap500_sio_ops, s,
                          "ap500-sio", 2);
    isa_register_ioport(ISA_DEVICE(dev), &s->io, AP500_SIO_BASE);
}

static int ap500_sio_post_load(void *opaque, int version_id)
{
    ap500_sio_apply_all(opaque);
    return 0;
}

static const Property ap500_sio_properties[] = {
    DEFINE_PROP_BOOL("x-decode", AP500SioState, decode, true),
};

static const VMStateDescription vmstate_ap500_sio = {
    .name = TYPE_AP500_SIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ap500_sio_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(index, AP500SioState),
        VMSTATE_UINT8_ARRAY(global, AP500SioState, AP500_SIO_GLOBALS),
        VMSTATE_UINT8_2DARRAY(ldn, AP500SioState, AP500_SIO_NLDN,
                              256 - AP500_SIO_GLOBALS),
        VMSTATE_END_OF_LIST()
    },
};

static void ap500_sio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ap500_sio_realize;
    dc->vmsd = &vmstate_ap500_sio;
    dc->desc = "Compaq AP500 I/O controller configuration (0x2E)";
    device_class_set_legacy_reset(dc, ap500_sio_reset);
    device_class_set_props(dc, ap500_sio_properties);
}

static const TypeInfo ap500_sio_info = {
    .name          = TYPE_AP500_SIO,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(AP500SioState),
    .class_init    = ap500_sio_class_init,
};

/*
 * ap500-asic: the Compaq system ASIC index/data pair at 0xC50/0xC51.
 * Register 12h is a bit-banged I2C port (ROM E000:E453 mask table, E000:E4D4..
 * E000:E66F routines): bit 7 SCL out, bit 6 SDA out, bit 5 SCL in, bit 4 SDA
 * in. On it the ROM addresses a 24C-style EEPROM at A0h with two address
 * bytes and checks addresses against 2000h, i.e. 8 KiB; that is modelled as
 * an at24c-eeprom (blank, not persisted yet). Every other index is plain
 * storage that powers on as FFh, what an unbacked port read returned before
 * this model existed.
 *
 * Register 20h bit 7 is the power-supply off control: the ROM's SMM soft-off
 * path (APM 5307 "off" -> image 0x3AB8E) sets register 05h[2:0] = 4, then
 * sets 20h bit 7 and spins (`jmp $`) waiting for the power to drop. A rising
 * write of that bit is taken as a guest power-off (TULSA 229).
 */
#define AP500_ASIC_PWRCTL   0x20
#define AP500_ASIC_PWROFF   0x80
/*
 * Registers 21h-23h are the ASIC's event block, read by the SMM handler at
 * image 0x3ACE4: pending = 21h & ~22h & ~23h. 21h is the event latch: a
 * written 0 clears a bit and a written 1 leaves it alone (POST acks with
 * 21h &= F8h etc.; the handler writes 21h ^ (~22h & ~23h), which only
 * zeroes the enabled bits). 22h and 23h are masks (1 = masked). Bit 0
 * is the front-panel power switch: the handler clears 20h bit 1 and, unless
 * CMOS 94h bit 2 or 36h bit 4 is set, takes the soft-off path (image
 * 0x3AB8E); otherwise it acks and does nothing. Any unmasked
 * pending bit drives the "extsmi" output, wired to the PIIX4's EXTSMI#.
 * A QEMU powerdown request (QMP system_powerdown) latches bit 0.
 *
 * Power-on values: 21h = 00h (nothing pending) and 23h = 00h. POST (image
 * 0x5CEBA) programs 19h=00, 20h=48, 22h=FF, 23h=00 only when 23h bit 7
 * reads 0, so 23h powers on with bit 7 clear; with the old FFh default it
 * wrote 23h = 7Fh, masking every event, and 21h = FFh made bit 2 pend at
 * each SMI.
 */
#define AP500_ASIC_EVSTS    0x21
#define AP500_ASIC_EVMASK   0x22
#define AP500_ASIC_EVMASK2  0x23
#define AP500_ASIC_EV_PWRSW 0x01
#define AP500_ASIC_EV_ALL   0x3f
/*
 * Register C0h bit 0 is a latch the ROM sets once its power-on security
 * setup has run (image 0x6EB23, after the 0C06h/0C07h password device).
 * POST runs that setup (4000:10F0, from 0x60EA8) only while the bit is
 * clear, and a diskette boot asks for the Setup password whenever it is
 * set (F000:9D73 from D000:6A08). The bit is only ever set at F000:EAF4,
 * from the Setup-password check (F000:EBF3), so it means "a Setup password
 * was entered and Setup is locked". It is kept across warm resets; its
 * power-on value is the property x-sec-latch: off (the default) is the real
 * power-on state - POST runs the setup, whose port probes (F000:8D9A: 3F0h,
 * 3F8h, 2F8h must read FFh) need the Super I/O's x-decode, and then
 * activates the UARTs, parallel port and FDC through the PC87307. It also
 * lets the PnP BIOS's Set Device Node work (F000:AF34 refuses with 85h
 * while the bit is set), which Windows 9x needs to start BIOS devnodes.
 * On (the old FFh) skips the setup: with x-decode=on nothing then
 * activates the UARTs/FDC (TULSA 229 saw LDN 5/6/3 read 0 that way), and a
 * diskette boot asks for the Setup password.
 */
#define AP500_ASIC_SECLATCH 0xc0
#define AP500_ASIC_SECDONE  0x01
#define TYPE_AP500_ASIC "ap500-asic"
OBJECT_DECLARE_SIMPLE_TYPE(AP500AsicState, AP500_ASIC)

#define AP500_ASIC_BASE     0xc50
#define AP500_ASIC_I2C      0x12
#define AP500_ASIC_SCL_OUT  0x80
#define AP500_ASIC_SDA_OUT  0x40
#define AP500_ASIC_SCL_IN   0x20
#define AP500_ASIC_SDA_IN   0x10
#define AP500_EEPROM_ADDR   0x50
#define AP500_EEPROM_SIZE   8192

struct AP500AsicState {
    ISADevice parent_obj;

    MemoryRegion io;
    uint8_t index;
    uint8_t reg[256];
    I2CBus *bus;
    bitbang_i2c_interface bitbang;
    int sda_in;
    DeviceState *eeprom;    /* the at24c, made at instance_init */
    char *eeprom_drive;     /* legacy: -drive id backing the EEPROM */
    bool powered;           /* false until the first reset (power-on) */
    bool sec_latch_on;      /* x-sec-latch: C0h bit 0 at power-on */
    qemu_irq extsmi;        /* to PIIX4 EXTSMI# */
    Notifier powerdown;
};

static void ap500_asic_update_extsmi(AP500AsicState *s)
{
    uint8_t ev = s->reg[AP500_ASIC_EVSTS] & ~s->reg[AP500_ASIC_EVMASK] &
                 ~s->reg[AP500_ASIC_EVMASK2] & AP500_ASIC_EV_ALL;

    qemu_set_irq(s->extsmi, ev != 0);
}

static void ap500_asic_powerdown(Notifier *n, void *opaque)
{
    AP500AsicState *s = container_of(n, AP500AsicState, powerdown);

    s->reg[AP500_ASIC_EVSTS] |= AP500_ASIC_EV_PWRSW;
    trace_ap500_asic_write(AP500_ASIC_EVSTS, s->reg[AP500_ASIC_EVSTS]);
    ap500_asic_update_extsmi(s);
}

static uint64_t ap500_asic_read(void *opaque, hwaddr addr, unsigned size)
{
    AP500AsicState *s = opaque;
    uint8_t val;

    if (addr == 0) {
        return s->index;
    }
    val = s->reg[s->index];
    if (s->index == AP500_ASIC_I2C) {
        val &= ~(AP500_ASIC_SCL_IN | AP500_ASIC_SDA_IN);
        if (val & AP500_ASIC_SCL_OUT) {
            val |= AP500_ASIC_SCL_IN;
        }
        if ((val & AP500_ASIC_SDA_OUT) && s->sda_in) {
            val |= AP500_ASIC_SDA_IN;
        }
    } else {
        trace_ap500_asic_read(s->index, val);
    }
    return val;
}

static void ap500_asic_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    AP500AsicState *s = opaque;

    if (addr == 0) {
        s->index = val;
        return;
    }
    if (s->index == AP500_ASIC_PWRCTL &&
        (val & AP500_ASIC_PWROFF) && !(s->reg[s->index] & AP500_ASIC_PWROFF)) {
        trace_ap500_asic_write(s->index, val);
        s->reg[s->index] = val;
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        return;
    }
    if (s->index == AP500_ASIC_EVSTS) {
        val &= s->reg[s->index];        /* event latch: write 0 to clear */
    }
    s->reg[s->index] = val;
    if (s->index == AP500_ASIC_I2C) {
        bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SCL,
                        !!(val & AP500_ASIC_SCL_OUT));
        s->sda_in = bitbang_i2c_set(&s->bitbang, BITBANG_I2C_SDA,
                                    !!(val & AP500_ASIC_SDA_OUT));
    } else {
        trace_ap500_asic_write(s->index, val);
    }
    if (s->index >= AP500_ASIC_EVSTS && s->index <= AP500_ASIC_EVMASK2) {
        ap500_asic_update_extsmi(s);
    }
}

static const MemoryRegionOps ap500_asic_ops = {
    .read = ap500_asic_read,
    .write = ap500_asic_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

static void ap500_asic_reset(DeviceState *d)
{
    AP500AsicState *s = AP500_ASIC(d);

    uint8_t latch = s->powered ? s->reg[AP500_ASIC_SECLATCH] :
                    s->sec_latch_on ? 0xff : 0xfe;

    s->index = 0;
    memset(s->reg, 0xff, sizeof(s->reg));
    s->reg[AP500_ASIC_PWRCTL] &= ~AP500_ASIC_PWROFF;   /* powered on */
    s->reg[AP500_ASIC_SECLATCH] = latch;   /* survives warm resets */
    s->reg[AP500_ASIC_EVSTS] = 0;
    s->reg[AP500_ASIC_EVMASK2] = 0;
    ap500_asic_update_extsmi(s);
    s->powered = true;
    s->sda_in = 1;
}

static void ap500_asic_realize(DeviceState *dev, Error **errp)
{
    AP500AsicState *s = AP500_ASIC(dev);

    memory_region_init_io(&s->io, OBJECT(s), &ap500_asic_ops, s,
                          "ap500-asic", 2);
    isa_register_ioport(ISA_DEVICE(dev), &s->io, AP500_ASIC_BASE);
    s->bus = i2c_init_bus(dev, "i2c");
    qdev_init_gpio_out_named(dev, &s->extsmi, "extsmi", 1);
    s->powerdown.notify = ap500_asic_powerdown;
    qemu_register_powerdown_notifier(&s->powerdown);
    bitbang_i2c_init(&s->bitbang, s->bus);
    if (s->eeprom_drive) {
        BlockBackend *blk = blk_by_name(s->eeprom_drive);

        if (!blk) {
            error_setg(errp, "ap500-asic: no drive '%s' for eeprom-drive",
                       s->eeprom_drive);
            return;
        }
        if (!qdev_prop_set_drive_err(s->eeprom, "drive", blk, errp)) {
            return;
        }
    }
    qdev_realize(s->eeprom, BUS(s->bus), errp);
}

/*
 * The 8 KiB EEPROM is made now so that "eeprom" can alias its drive: a
 * -drive id or -blockdev node keeps the serial number and configuration
 * between runs (-M ap500,eeprom=... sets it, like pc's pflash0=).
 */
static void ap500_asic_init(Object *obj)
{
    AP500AsicState *s = AP500_ASIC(obj);
    Object *ee = object_new("at24c-eeprom");

    s->eeprom = DEVICE(ee);
    qdev_prop_set_uint8(s->eeprom, "address", AP500_EEPROM_ADDR);
    qdev_prop_set_uint32(s->eeprom, "rom-size", AP500_EEPROM_SIZE);
    object_property_add_child(obj, "eeprom-chip", ee);
    object_unref(ee);
    object_property_add_alias(obj, "eeprom", ee, "drive");
    object_property_set_description(obj, "eeprom",
        "drive or block node holding the 8 KiB EEPROM (serial number, "
        "configuration); none = blank each run");
}

static const Property ap500_asic_properties[] = {
    /* legacy spelling of eeprom= for a -drive id */
    DEFINE_PROP_STRING("eeprom-drive", AP500AsicState, eeprom_drive),
    DEFINE_PROP_BOOL("x-sec-latch", AP500AsicState, sec_latch_on, false),
};

static void ap500_asic_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ap500_asic_realize;
    device_class_set_props(dc, ap500_asic_properties);
    dc->desc = "Compaq AP500 system ASIC (0xC50) with I2C EEPROM";
    device_class_set_legacy_reset(dc, ap500_asic_reset);
}

static const TypeInfo ap500_asic_info = {
    .name          = TYPE_AP500_ASIC,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(AP500AsicState),
    .instance_init = ap500_asic_init,
    .class_init    = ap500_asic_class_init,
};

/*
 * ap500-ioprobe: a debugging instrument, not hardware. Covers the whole ISA
 * I/O space at a priority below every real device, so it sees exactly the
 * accesses that would otherwise go unassigned; it traces them and behaves
 * like unassigned I/O (reads all-ones, writes dropped).
 *   -device ap500-ioprobe -trace enable=ap500_ioprobe_*
 */
#define TYPE_AP500_IOPROBE "ap500-ioprobe"
OBJECT_DECLARE_SIMPLE_TYPE(AP500IoProbeState, AP500_IOPROBE)

struct AP500IoProbeState {
    ISADevice parent_obj;
    MemoryRegion io;
};

static uint64_t ap500_ioprobe_read(void *opaque, hwaddr addr, unsigned size)
{
    trace_ap500_ioprobe_read(addr, size);
    return ~0ULL;
}

static void ap500_ioprobe_write(void *opaque, hwaddr addr, uint64_t val,
                                unsigned size)
{
    trace_ap500_ioprobe_write(addr, size, val);
}

static const MemoryRegionOps ap500_ioprobe_ops = {
    .read = ap500_ioprobe_read,
    .write = ap500_ioprobe_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

static void ap500_ioprobe_realize(DeviceState *dev, Error **errp)
{
    AP500IoProbeState *s = AP500_IOPROBE(dev);

    memory_region_init_io(&s->io, OBJECT(s), &ap500_ioprobe_ops, s,
                          "ap500-ioprobe", 0x10000);
    memory_region_add_subregion_overlap(isa_address_space_io(ISA_DEVICE(dev)),
                                        0, &s->io, -1000);
}

static void ap500_ioprobe_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ap500_ioprobe_realize;
    dc->desc = "Trace otherwise-unassigned ISA I/O accesses (debug)";
}

static const TypeInfo ap500_ioprobe_info = {
    .name          = TYPE_AP500_IOPROBE,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(AP500IoProbeState),
    .class_init    = ap500_ioprobe_class_init,
};

static void ap500_sio_register_types(void)
{
    type_register_static(&ap500_sio_info);
    type_register_static(&ap500_ioprobe_info);
    type_register_static(&ap500_asic_info);
}

type_init(ap500_sio_register_types)
