/*
 * MSN TV 2: SMSC LPC47M192 Super I/O, configuration and runtime registers.
 *
 * Configuration: index/data at the port in CR26/CR27 (2Eh/2Fh at power on),
 * entered by writing 55h to the index port and left with AAh. CR07 selects
 * the logical device; CR20 (device ID) is 60h for the LPC47M192, CR21 the
 * revision. The MSN TV 2 BIOS (sub_82C3C8) reads CR26/27, moves the port to
 * 4Eh by writing them, reads there and moves it back, so the relocation is
 * real here. "device-id" 51h is the strap-less variant the BIOS and NXT also
 * accept (NXT then reports board version 0x80).
 *
 * Logical device 0Ah's base (60h/61h) places the 128-byte runtime register
 * block. Its GPIO data registers carry the board version straps (NXT
 * Box2Identity.c, BIOS 0x82e684): runtime+4Ch bit 5 -> 4, bit 2 -> 2,
 * runtime+4Eh bit 3 -> 1; set from "board-version".
 *
 * The UARTs, the 8042 and the parallel port are QEMU's own fixed-address
 * devices, which the machine creates; this device only keeps the registers
 * that configure them.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/isa/isa.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "msntv2.h"
#include "trace.h"

#define SIO_NLDN            16
#define SIO_GLOBALS         0x30
#define SIO_LDN_REG         0x07
#define SIO_ID_REG          0x20
#define SIO_REV_REG         0x21
#define SIO_PORT_LO         0x26
#define SIO_PORT_HI         0x27
#define SIO_ENTER           0x55
#define SIO_EXIT            0xaa
#define SIO_RUNTIME_LDN     0x0a
#define SIO_RUNTIME_SIZE    0x80

OBJECT_DECLARE_SIMPLE_TYPE(LPC47M192State, LPC47M192)

struct LPC47M192State {
    ISADevice parent_obj;

    MemoryRegion cfg_io;
    MemoryRegion rt_io;
    bool config_mode;
    uint8_t index;
    uint8_t global[SIO_GLOBALS];
    uint8_t ldn[SIO_NLDN][256 - SIO_GLOBALS];
    uint8_t runtime[SIO_RUNTIME_SIZE];

    uint8_t device_id;
    uint8_t revision;
    uint8_t board_version;
};

static uint16_t sio_cfg_port(LPC47M192State *s)
{
    return s->global[SIO_PORT_LO] | (s->global[SIO_PORT_HI] << 8);
}

static uint16_t sio_runtime_base(LPC47M192State *s)
{
    uint8_t *rt = s->ldn[SIO_RUNTIME_LDN];

    return (rt[0x60 - SIO_GLOBALS] << 8) | rt[0x61 - SIO_GLOBALS];
}

static void sio_update_map(LPC47M192State *s)
{
    uint16_t rt = sio_runtime_base(s) & ~(SIO_RUNTIME_SIZE - 1);

    memory_region_transaction_begin();
    memory_region_set_address(&s->cfg_io, sio_cfg_port(s));
    memory_region_set_address(&s->rt_io, rt);
    memory_region_set_enabled(&s->rt_io, rt != 0);
    memory_region_transaction_commit();
}

static uint8_t *sio_reg(LPC47M192State *s)
{
    if (s->index < SIO_GLOBALS) {
        return &s->global[s->index];
    }
    return &s->ldn[s->global[SIO_LDN_REG] % SIO_NLDN][s->index - SIO_GLOBALS];
}

static uint64_t sio_cfg_read(void *opaque, hwaddr addr, unsigned size)
{
    LPC47M192State *s = opaque;
    uint8_t val;

    if (!s->config_mode) {
        return 0xff;
    }
    if (addr == 0) {
        return s->index;
    }
    val = *sio_reg(s);
    trace_msntv2_sio_read(s->global[SIO_LDN_REG], s->index, val);
    return val;
}

static void sio_cfg_write(void *opaque, hwaddr addr, uint64_t val,
                          unsigned size)
{
    LPC47M192State *s = opaque;

    if (addr == 0) {
        if (val == SIO_ENTER) {
            s->config_mode = true;
        } else if (val == SIO_EXIT) {
            s->config_mode = false;
        } else if (s->config_mode) {
            s->index = val;
        }
        return;
    }
    if (!s->config_mode) {
        return;
    }
    trace_msntv2_sio_write(s->global[SIO_LDN_REG], s->index, val);
    if (s->index == SIO_ID_REG || s->index == SIO_REV_REG) {
        return;
    }
    *sio_reg(s) = val;
    if (s->index == SIO_PORT_LO || s->index == SIO_PORT_HI ||
        (s->global[SIO_LDN_REG] == SIO_RUNTIME_LDN &&
         (s->index == 0x60 || s->index == 0x61))) {
        sio_update_map(s);
    }
}

static const MemoryRegionOps sio_cfg_ops = {
    .read = sio_cfg_read,
    .write = sio_cfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

static uint8_t sio_board_straps(LPC47M192State *s, hwaddr addr)
{
    uint8_t v = s->board_version;

    switch (addr) {
    case 0x4c:
        return ((v & 4) ? 0x20 : 0) | ((v & 2) ? 0x04 : 0);
    case 0x4e:
        return (v & 1) ? 0x08 : 0;
    }
    return 0;
}

static uint64_t sio_rt_read(void *opaque, hwaddr addr, unsigned size)
{
    LPC47M192State *s = opaque;
    uint8_t val = s->runtime[addr];

    if (addr == 0x4c || addr == 0x4e) {
        val = (val & ~(addr == 0x4c ? 0x24 : 0x08)) | sio_board_straps(s, addr);
    }
    trace_msntv2_sio_rt_read(addr, val);
    return val;
}

static void sio_rt_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    LPC47M192State *s = opaque;

    trace_msntv2_sio_rt_write(addr, val);
    s->runtime[addr] = val;
}

static const MemoryRegionOps sio_rt_ops = {
    .read = sio_rt_read,
    .write = sio_rt_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
};

static void sio_reset(DeviceState *dev)
{
    LPC47M192State *s = LPC47M192(dev);

    s->config_mode = false;
    s->index = 0;
    memset(s->global, 0, sizeof(s->global));
    memset(s->ldn, 0, sizeof(s->ldn));
    memset(s->runtime, 0, sizeof(s->runtime));
    s->global[SIO_ID_REG] = s->device_id;
    s->global[SIO_REV_REG] = s->revision;
    s->global[0x24] = 0x04;         /* OSC: PLL on */
    s->global[SIO_PORT_LO] = 0x2e;
    s->global[SIO_PORT_HI] = 0x00;
    sio_update_map(s);
}

static void sio_realize(DeviceState *dev, Error **errp)
{
    LPC47M192State *s = LPC47M192(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    MemoryRegion *io = isa_address_space_io(isa);

    memory_region_init_io(&s->cfg_io, OBJECT(dev), &sio_cfg_ops, s,
                          "lpc47m192-config", 2);
    memory_region_add_subregion(io, 0x2e, &s->cfg_io);
    memory_region_init_io(&s->rt_io, OBJECT(dev), &sio_rt_ops, s,
                          "lpc47m192-runtime", SIO_RUNTIME_SIZE);
    memory_region_set_enabled(&s->rt_io, false);
    memory_region_add_subregion(io, 0, &s->rt_io);
}

static int sio_post_load(void *opaque, int version_id)
{
    sio_update_map(opaque);
    return 0;
}

static const VMStateDescription vmstate_sio = {
    .name = "msntv2-lpc47m192",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = sio_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(config_mode, LPC47M192State),
        VMSTATE_UINT8(index, LPC47M192State),
        VMSTATE_UINT8_ARRAY(global, LPC47M192State, SIO_GLOBALS),
        VMSTATE_UINT8_2DARRAY(ldn, LPC47M192State, SIO_NLDN,
                              256 - SIO_GLOBALS),
        VMSTATE_UINT8_ARRAY(runtime, LPC47M192State, SIO_RUNTIME_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static const Property sio_props[] = {
    DEFINE_PROP_UINT8("device-id", LPC47M192State, device_id, 0x60),
    DEFINE_PROP_UINT8("revision", LPC47M192State, revision, 0x01),
    DEFINE_PROP_UINT8("board-version", LPC47M192State, board_version, 4),
};

static void sio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sio_realize;
    dc->vmsd = &vmstate_sio;
    dc->desc = "SMSC LPC47M192 Super I/O registers (MSN TV 2)";
    device_class_set_legacy_reset(dc, sio_reset);
    device_class_set_props(dc, sio_props);
}

static const TypeInfo sio_info = {
    .name          = TYPE_LPC47M192,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(LPC47M192State),
    .class_init    = sio_class_init,
};

static void sio_register_types(void)
{
    type_register_static(&sio_info);
}

type_init(sio_register_types)
