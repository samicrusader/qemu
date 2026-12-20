/*
 * ISA Plug and Play (ISA PnP 1.0a) configuration bus.
 *
 * The protocol, after the Plug and Play ISA Specification 1.0a:
 * - Every card powers up in Wait for Key. The 32-byte initiation key, an
 *   LFSR sequence starting at 6Ah, written to ADDRESS (279h) moves every
 *   card to Sleep. Two writes of 00h reset the host's LFSR; here any byte
 *   that does not continue the sequence restarts the match.
 * - Wake[0] (register 03h) moves cards without a CSN from Sleep to
 *   Isolation. Each read of Serial Isolation (01h) through READ_DATA shifts
 *   out one bit of the 72-bit serial identifier, LSB first, as a pair of
 *   reads: a card with a 1 drives 55h then AAh; a card with a 0 that sees
 *   another card drive the bus drops back to Sleep. With nobody driving the
 *   bus floats (FFh). Writing a CSN (06h) moves the surviving card to
 *   Configuration.
 * - Wake[CSN] selects one card for Configuration and resets its resource
 *   data pointer; the others go to Sleep. Resource Data (04h) returns the
 *   9-byte serial identifier, then the card's resource data; Status (05h)
 *   bit 0 is always ready.
 * - Config Control (02h): bit 0 RESET, bit 1 WAIT_FOR_KEY, bit 2 RESET_CSN.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/isa/isapnp.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qom/object.h"
#include "system/memory.h"

#define ISAPNP_ADDRESS      0x279
#define ISAPNP_WRITE_DATA   0xa79
#define ISAPNP_KEY_LEN      32

OBJECT_DECLARE_SIMPLE_TYPE(ISAPnPState, ISAPNP)

struct ISAPnPState {
    ISADevice parent_obj;

    MemoryRegion addr_io;
    MemoryRegion wdata_io;
    MemoryRegion rdata_io;

    uint8_t addr;               /* register selected through ADDRESS */
    uint8_t key_pos;            /* initiation key bytes matched so far */
    uint8_t key_lfsr;           /* next expected key byte */
    uint16_t rd_port;           /* 0 = not set */
    uint8_t iso_bit;            /* 0..71 */
    bool iso_second;            /* next read is the AAh half */
    bool iso_driven;            /* some card drove 55h for this bit */

    QTAILQ_HEAD(, ISAPnPCard) cards;
};

static uint8_t isapnp_lfsr_next(uint8_t v)
{
    return (v >> 1) | (((v ^ (v >> 1)) & 1) << 7);
}

void isapnp_id_checksum(uint8_t id[9])
{
    uint8_t sum = 0x6a;
    int i, b;

    for (i = 0; i < 8; i++) {
        for (b = 0; b < 8; b++) {
            uint8_t bit = (id[i] >> b) & 1;
            sum = ((((sum ^ (sum >> 1)) & 1) ^ bit) << 7) | (sum >> 1);
        }
    }
    id[8] = sum;
}

static ISAPnPState *isapnp_find(void)
{
    return ISAPNP(object_resolve_path_type("", TYPE_ISAPNP, NULL));
}

static int isapnp_id_bit(ISAPnPCard *c, int bit)
{
    return (c->id[bit >> 3] >> (bit & 7)) & 1;
}

static void isapnp_card_reset_regs(ISAPnPCard *c)
{
    memset(c->regs, 0, sizeof(c->regs));
    if (c->ops && c->ops->reset) {
        c->ops->reset(c);
    }
}

static void isapnp_card_changed(ISAPnPCard *c, int ldn)
{
    if (c->ops && c->ops->changed) {
        c->ops->changed(c, ldn);
    }
}

static void isapnp_card_changed_all(ISAPnPCard *c)
{
    int i;

    for (i = 0; i < c->nldn; i++) {
        isapnp_card_changed(c, i);
    }
}

/* Resource-affecting LDN registers: activate and the I/O, memory, IRQ, DMA
 * configuration ranges (40h-75h, 76h-A8h). */
static bool isapnp_reg_is_resource(uint8_t reg)
{
    return reg == 0x30 || (reg >= 0x40 && reg <= 0xa8);
}

uint8_t isapnp_card_read(ISAPnPCard *c, uint8_t reg)
{
    uint8_t val = 0;

    switch (reg) {
    case 0x06:
        return c->csn;
    case 0x07:
        return c->ldn;
    case 0x05:
        return 0x01;
    }
    if (c->ops && c->ops->read && c->ops->read(c, reg, &val)) {
        return val;
    }
    if (reg >= 0x30 && c->ldn < c->nldn) {
        return c->regs[c->ldn][reg - 0x30];
    }
    return 0x00;
}

void isapnp_card_write(ISAPnPCard *c, uint8_t reg, uint8_t val)
{
    switch (reg) {
    case 0x06:
        c->csn = val;
        return;
    case 0x07:
        c->ldn = val;
        return;
    }
    if (c->ops && c->ops->write && c->ops->write(c, reg, val)) {
        if (reg >= 0x30 && isapnp_reg_is_resource(reg) && c->ldn < c->nldn) {
            isapnp_card_changed(c, c->ldn);
        }
        return;
    }
    if (reg >= 0x30 && c->ldn < c->nldn) {
        c->regs[c->ldn][reg - 0x30] = val;
        if (isapnp_reg_is_resource(reg)) {
            isapnp_card_changed(c, c->ldn);
        }
    }
}

static void isapnp_set_rd_port(ISAPnPState *s, uint8_t val)
{
    uint16_t port = (val << 2) | 3;

    if (s->rd_port) {
        memory_region_del_subregion(isa_address_space_io(ISA_DEVICE(s)),
                                    &s->rdata_io);
        s->rd_port = 0;
    }
    if (port >= 0x203 && port <= 0x3ff) {
        s->rd_port = port;
        memory_region_add_subregion_overlap(
            isa_address_space_io(ISA_DEVICE(s)), port, &s->rdata_io, 1);
    }
}

static void isapnp_address_write(void *opaque, hwaddr a, uint64_t v,
                                 unsigned size)
{
    ISAPnPState *s = opaque;
    ISAPnPCard *c;
    uint8_t val = v;

    s->addr = val;
    QTAILQ_FOREACH(c, &s->cards, next) {
        if (c->ops && c->ops->address_write) {
            c->ops->address_write(c, val);
        }
    }

    /* initiation key: only cards in Wait for Key care */
    if (val == s->key_lfsr) {
        s->key_lfsr = isapnp_lfsr_next(s->key_lfsr);
        if (++s->key_pos == ISAPNP_KEY_LEN) {
            QTAILQ_FOREACH(c, &s->cards, next) {
                if (c->state == ISAPNP_WAIT_FOR_KEY) {
                    c->state = ISAPNP_SLEEP;
                }
            }
            s->key_pos = 0;
            s->key_lfsr = 0x6a;
        }
    } else {
        s->key_pos = 0;
        s->key_lfsr = 0x6a;
        if (val == 0x6a) {
            s->key_pos = 1;
            s->key_lfsr = isapnp_lfsr_next(0x6a);
        }
    }
}

static void isapnp_wake(ISAPnPState *s, uint8_t csn)
{
    ISAPnPCard *c;

    QTAILQ_FOREACH(c, &s->cards, next) {
        if (c->state == ISAPNP_WAIT_FOR_KEY) {
            continue;
        }
        if (c->csn == csn) {
            if (c->state == ISAPNP_SLEEP) {
                c->state = csn ? ISAPNP_CONFIG : ISAPNP_ISOLATION;
            }
            c->res_pos = 0;
        } else if (c->state == ISAPNP_CONFIG ||
                   c->state == ISAPNP_ISOLATION) {
            c->state = ISAPNP_SLEEP;
        }
    }
    s->iso_bit = 0;
    s->iso_second = false;
    s->iso_driven = false;
}

static void isapnp_wdata_write(void *opaque, hwaddr a, uint64_t v,
                               unsigned size)
{
    ISAPnPState *s = opaque;
    ISAPnPCard *c;
    uint8_t val = v;

    switch (s->addr) {
    case 0x00:              /* Set RD_DATA port */
        QTAILQ_FOREACH(c, &s->cards, next) {
            if (c->state == ISAPNP_ISOLATION || c->state == ISAPNP_CONFIG) {
                isapnp_set_rd_port(s, val);
                break;
            }
        }
        return;
    case 0x02:              /* Config Control: broadcast */
        QTAILQ_FOREACH(c, &s->cards, next) {
            if (c->state == ISAPNP_WAIT_FOR_KEY) {
                continue;
            }
            if (val & 0x01) {
                isapnp_card_reset_regs(c);
                isapnp_card_changed_all(c);
            }
            if (val & 0x04) {
                c->csn = 0;
            }
            if (val & 0x02) {
                c->state = ISAPNP_WAIT_FOR_KEY;
            }
        }
        return;
    case 0x03:              /* Wake[CSN] */
        isapnp_wake(s, val);
        return;
    case 0x06:              /* CSN: the card that survived isolation */
        QTAILQ_FOREACH(c, &s->cards, next) {
            if (c->state == ISAPNP_ISOLATION) {
                c->csn = val;
                c->state = ISAPNP_CONFIG;
                break;
            }
        }
        s->iso_bit = 0;
        s->iso_second = false;
        return;
    }
    QTAILQ_FOREACH(c, &s->cards, next) {
        if (c->state == ISAPNP_CONFIG) {
            isapnp_card_write(c, s->addr, val);
        }
    }
}

static uint8_t isapnp_isolation_read(ISAPnPState *s)
{
    ISAPnPCard *c;
    bool any = false;

    if (!s->iso_second) {
        QTAILQ_FOREACH(c, &s->cards, next) {
            if (c->state == ISAPNP_ISOLATION && isapnp_id_bit(c, s->iso_bit)) {
                any = true;
            }
        }
        s->iso_driven = any;
        s->iso_second = true;
        return any ? 0x55 : 0xff;
    }
    /* second half: cards with a 0 that saw the bus driven drop out */
    QTAILQ_FOREACH(c, &s->cards, next) {
        if (c->state == ISAPNP_ISOLATION && s->iso_driven &&
            !isapnp_id_bit(c, s->iso_bit)) {
            c->state = ISAPNP_SLEEP;
        }
    }
    any = s->iso_driven;
    s->iso_second = false;
    if (s->iso_bit < 71) {
        s->iso_bit++;
    }
    return any ? 0xaa : 0xff;
}

static uint64_t isapnp_rdata_read(void *opaque, hwaddr a, unsigned size)
{
    ISAPnPState *s = opaque;
    ISAPnPCard *c;

    if (s->addr == 0x01) {
        return isapnp_isolation_read(s);
    }
    QTAILQ_FOREACH(c, &s->cards, next) {
        if (c->state != ISAPNP_CONFIG) {
            continue;
        }
        switch (s->addr) {
        case 0x00:
            return s->rd_port >> 2;
        case 0x04: {
            uint8_t b;

            if (c->res_pos < 9) {
                b = c->id[c->res_pos];
            } else if (c->res_pos - 9 < c->res_len) {
                b = c->res[c->res_pos - 9];
            } else {
                b = 0x00;
            }
            c->res_pos++;
            return b;
        }
        default:
            return isapnp_card_read(c, s->addr);
        }
    }
    return 0xff;
}

static uint64_t isapnp_wo_read(void *opaque, hwaddr a, unsigned size)
{
    return 0xff;
}

static void isapnp_ro_write(void *opaque, hwaddr a, uint64_t v,
                            unsigned size)
{
}

static const MemoryRegionOps isapnp_address_ops = {
    .read = isapnp_wo_read,
    .write = isapnp_address_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static const MemoryRegionOps isapnp_wdata_ops = {
    .read = isapnp_wo_read,
    .write = isapnp_wdata_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static const MemoryRegionOps isapnp_rdata_ops = {
    .read = isapnp_rdata_read,
    .write = isapnp_ro_write,
    .impl = { .min_access_size = 1, .max_access_size = 1 },
    .endianness = DEVICE_LITTLE_ENDIAN,
};

void isapnp_register_card(ISABus *bus, ISAPnPCard *card)
{
    ISAPnPState *s = isapnp_find();

    if (!s) {
        s = ISAPNP(isa_create_simple(bus, TYPE_ISAPNP));
    }
    if (!card->id[8]) {
        isapnp_id_checksum(card->id);
    }
    card->state = ISAPNP_WAIT_FOR_KEY;
    card->csn = 0;
    card->ldn = 0;
    card->res_pos = 0;
    isapnp_card_reset_regs(card);
    QTAILQ_INSERT_TAIL(&s->cards, card, next);
}

static void isapnp_reset_hold(Object *obj, ResetType type)
{
    ISAPnPState *s = ISAPNP(obj);
    ISAPnPCard *c;

    s->addr = 0;
    s->key_pos = 0;
    s->key_lfsr = 0x6a;
    s->iso_bit = 0;
    s->iso_second = false;
    s->iso_driven = false;
    isapnp_set_rd_port(s, 0);
    QTAILQ_FOREACH(c, &s->cards, next) {
        c->state = ISAPNP_WAIT_FOR_KEY;
        c->csn = 0;
        c->ldn = 0;
        c->res_pos = 0;
        isapnp_card_reset_regs(c);
        isapnp_card_changed_all(c);
    }
}

static int isapnp_post_load(void *opaque, int version_id)
{
    ISAPnPState *s = opaque;
    uint16_t port = s->rd_port;

    s->rd_port = 0;
    if (port) {
        isapnp_set_rd_port(s, port >> 2);
    }
    return 0;
}

static void isapnp_realize(DeviceState *dev, Error **errp)
{
    ISAPnPState *s = ISAPNP(dev);
    ISADevice *isa = ISA_DEVICE(dev);

    QTAILQ_INIT(&s->cards);
    memory_region_init_io(&s->addr_io, OBJECT(s), &isapnp_address_ops, s,
                          "isapnp-address", 1);
    memory_region_init_io(&s->wdata_io, OBJECT(s), &isapnp_wdata_ops, s,
                          "isapnp-write-data", 1);
    memory_region_init_io(&s->rdata_io, OBJECT(s), &isapnp_rdata_ops, s,
                          "isapnp-read-data", 1);
    /* 279h is also the status port of a parallel port at 278h: PnP only
     * takes writes there, so let it sit above whatever else decodes it. */
    memory_region_add_subregion_overlap(isa_address_space_io(isa),
                                        ISAPNP_ADDRESS, &s->addr_io, 1);
    memory_region_add_subregion_overlap(isa_address_space_io(isa),
                                        ISAPNP_WRITE_DATA, &s->wdata_io, 1);
    s->key_lfsr = 0x6a;
}

const VMStateDescription vmstate_isapnp_card = {
    .name = "isapnp-card",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(state, ISAPnPCard),
        VMSTATE_UINT8(csn, ISAPnPCard),
        VMSTATE_UINT8(ldn, ISAPnPCard),
        VMSTATE_UINT32(res_pos, ISAPnPCard),
        VMSTATE_UINT8_2DARRAY(regs, ISAPnPCard, ISAPNP_MAX_LDN,
                              ISAPNP_LDN_REGS),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_isapnp = {
    .name = "isapnp",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = isapnp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(addr, ISAPnPState),
        VMSTATE_UINT8(key_pos, ISAPnPState),
        VMSTATE_UINT8(key_lfsr, ISAPnPState),
        VMSTATE_UINT16(rd_port, ISAPnPState),
        VMSTATE_UINT8(iso_bit, ISAPnPState),
        VMSTATE_BOOL(iso_second, ISAPnPState),
        VMSTATE_BOOL(iso_driven, ISAPnPState),
        VMSTATE_END_OF_LIST()
    }
};

static void isapnp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = isapnp_realize;
    dc->vmsd = &vmstate_isapnp;
    dc->desc = "ISA Plug and Play configuration ports";
    dc->user_creatable = false;
    rc->phases.hold = isapnp_reset_hold;
}

static const TypeInfo isapnp_info = {
    .name          = TYPE_ISAPNP,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(ISAPnPState),
    .class_init    = isapnp_class_init,
};

static void isapnp_register_types(void)
{
    type_register_static(&isapnp_info);
}

type_init(isapnp_register_types)
