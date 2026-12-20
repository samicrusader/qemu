/*
 * POST card: a passive snoop on a PC's POST code port
 *
 * Like the ISA/PCI diagnostic cards with a two-digit display, it watches
 * one I/O port (80h by default; Compaq's ROMs use 84h) and claims nothing
 * there: writes and reads still reach whatever the board has at that port
 * (QEMU's port 80h sink, a chipset's POST register, a DMA page-register
 * latch, an isa-debugcon...).  What it saw goes to the frontends' POST
 * indicator (system/ui-activity.h) and, with chardev=, a log with one line
 * per change of code, timed in guest time since the last reset.
 *
 * Add one with -device post-card[,iobase=...][,chardev=...]; a display
 * with a POST indicator may add one itself.  A machine whose ROM uses
 * another port sets post-card.iobase in its compat properties (the ap500:
 * 84h).  A second card at the same port sits over the first.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "chardev/char-fe.h"
#include "hw/isa/isa.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "system/system.h"
#include "system/ui-activity.h"
#include "hw/misc/post-card.h"
#include "qom/object.h"

OBJECT_DECLARE_SIMPLE_TYPE(PostCardState, POST_CARD)

struct PostCardState {
    ISADevice parent_obj;

    uint32_t iobase;
    CharFrontend chr;

    MemoryRegion io;
    MemoryRegion *below;        /* what the board has at iobase, or NULL */
    hwaddr below_off;
    bool mapped;
    Notifier machine_done;

    int64_t reset_ns;           /* QEMU_CLOCK_VIRTUAL at the last reset */
    int last;                   /* last code logged, -1 = none since reset */
};

static void post_card_log(PostCardState *s, uint8_t code)
{
    int64_t t;

    if (!qemu_chr_fe_backend_connected(&s->chr) || code == s->last) {
        return;
    }
    s->last = code;
    t = (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->reset_ns) / 1000;
    qemu_chr_fe_printf(&s->chr, "[%5" PRId64 ".%06" PRId64 "] %Xh %02X\n",
                       t / 1000000, t % 1000000, s->iobase, code);
}

static void post_card_write(void *opaque, hwaddr addr, uint64_t val,
                            unsigned size)
{
    PostCardState *s = opaque;

    qemu_ui_post_code(s->iobase, val);
    post_card_log(s, val);
    if (s->below) {
        memory_region_dispatch_write(s->below, s->below_off, val, MO_8,
                                     MEMTXATTRS_UNSPECIFIED);
    }
}

static uint64_t post_card_read(void *opaque, hwaddr addr, unsigned size)
{
    PostCardState *s = opaque;
    uint64_t val = 0xff;        /* nothing drives the bus */

    if (s->below) {
        memory_region_dispatch_read(s->below, s->below_off, &val, MO_8,
                                    MEMTXATTRS_UNSPECIFIED);
    }
    return val;
}

static const MemoryRegionOps post_card_ops = {
    .read = post_card_read,
    .write = post_card_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 1,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/*
 * Sit over what is at the port once the board is complete, so devices made
 * after the card (and -device ones) are found too.  A second card at the
 * same port sits over the first and passes on to it.
 */
static void post_card_map(PostCardState *s)
{
    MemoryRegion *io = isa_address_space_io(ISA_DEVICE(s));
    MemoryRegionSection sec;

    if (s->mapped) {
        return;
    }
    sec = memory_region_find(io, s->iobase, 1);
    s->below = sec.mr;          /* referenced by memory_region_find */
    s->below_off = sec.offset_within_region;
    memory_region_add_subregion_overlap(io, s->iobase, &s->io, 100);
    s->mapped = true;
}

static void post_card_machine_done(Notifier *n, void *opaque)
{
    post_card_map(container_of(n, PostCardState, machine_done));
}

static void post_card_reset(DeviceState *dev)
{
    PostCardState *s = POST_CARD(dev);

    s->reset_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->last = -1;
    qemu_ui_post_reset();
}

static void post_card_realize(DeviceState *dev, Error **errp)
{
    PostCardState *s = POST_CARD(dev);

    if (s->iobase > 0xffff) {
        error_setg(errp, "post-card: iobase 0x%x is not an I/O port",
                   s->iobase);
        return;
    }
    if (qemu_chr_fe_backend_connected(&s->chr)) {
        qemu_chr_fe_set_handlers(&s->chr, NULL, NULL, NULL, NULL, s, NULL,
                                 true);
    }
    s->last = -1;
    memory_region_init_io(&s->io, OBJECT(dev), &post_card_ops, s,
                          TYPE_POST_CARD, 1);
    if (phase_check(PHASE_MACHINE_READY)) {
        post_card_map(s);
    } else {
        s->machine_done.notify = post_card_machine_done;
        qemu_add_machine_init_done_notifier(&s->machine_done);
    }
}

static void post_card_unrealize(DeviceState *dev)
{
    PostCardState *s = POST_CARD(dev);

    if (s->mapped) {
        memory_region_del_subregion(isa_address_space_io(ISA_DEVICE(s)),
                                    &s->io);
        s->mapped = false;
    } else {
        qemu_remove_machine_init_done_notifier(&s->machine_done);
    }
    if (s->below) {
        memory_region_unref(s->below);
        s->below = NULL;
    }
}

static const Property post_card_properties[] = {
    DEFINE_PROP_UINT32("iobase", PostCardState, iobase, 0x80),
    DEFINE_PROP_CHR("chardev", PostCardState, chr),
};

static void post_card_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = post_card_realize;
    dc->unrealize = post_card_unrealize;
    dc->desc = "POST card: shows the codes written to a POST port";
    device_class_set_legacy_reset(dc, post_card_reset);
    device_class_set_props(dc, post_card_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo post_card_info = {
    .name          = TYPE_POST_CARD,
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(PostCardState),
    .class_init    = post_card_class_init,
};

static void post_card_register_types(void)
{
    type_register_static(&post_card_info);
}

type_init(post_card_register_types)
