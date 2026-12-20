/*
 * display-crop: a graphic console that mirrors a rectangle of another one
 *
 * Some boards drive several physical heads from one framebuffer: the
 * Trilithic EASyCAP's X server lays its 640x480 front-panel LCD at +0+0
 * and its NTSC "CG VIDEO" TV-out at +640+0 of a single screen.  When that
 * screen is emulated as one surface, display-crop gives each head back its
 * own console - its own UI tab/window, screendump target and VNC display
 * (-vnc ...,display=<id>) - by copying the rectangle x,y,width,height out of
 * the source console on every refresh.
 *
 * Optionally the output is gated by a chardev: lines "on"/"1" show the
 * rectangle, "off"/"0" show black (what a video switch passes with nothing
 * on its program input).  Without a chardev the output is always on; with
 * one it starts off, as a bypass relay does at power-up.
 *
 *   -device display-crop,id=panel,display=<src-id>,width=320,height=240
 *   -device display-crop,id=cg,display=<src-id>,x=640,width=640,height=480,
 *           chardev=<gate>
 *
 * Copyright (c) 2026
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "ui/console.h"
#include "ui/qemu-pixman.h"
#include "qom/object.h"

#define TYPE_DISPLAY_CROP "display-crop"
OBJECT_DECLARE_SIMPLE_TYPE(DisplayCropState, DISPLAY_CROP)

struct DisplayCropState {
    DeviceState parent_obj;

    char *display;          /* id of the source display device */
    uint32_t head;
    uint32_t x, y, width, height;
    CharFrontend chr;

    QemuConsole *con;
    QemuConsole *src;
    bool on;
    char line[32];
    size_t linelen;
};

static bool display_crop_update(void *opaque)
{
    DisplayCropState *s = opaque;
    DisplaySurface *ds = qemu_console_surface(s->con);
    DisplaySurface *ss;

    if (!ds || surface_width(ds) != s->width ||
        surface_height(ds) != s->height) {
        ds = qemu_create_displaysurface(s->width, s->height);
        qemu_console_set_surface(s->con, ds);
    }

    if (!s->src) {
        s->src = qemu_console_lookup_by_device_name(s->display, s->head, NULL);
    }
    ss = NULL;
    if (s->src && s->on) {
        qemu_console_hw_update(s->src);
        ss = qemu_console_surface(s->src);
    }

    if (ss) {
        /* out-of-range source pixels come out transparent, i.e. black */
        pixman_image_composite(PIXMAN_OP_SRC, ss->image, NULL, ds->image,
                               s->x, s->y, 0, 0, 0, 0, s->width, s->height);
    } else {
        memset(surface_data(ds), 0, surface_stride(ds) * s->height);
    }
    qemu_console_update_full(s->con);
    return true;
}

static const GraphicHwOps display_crop_ops = {
    .gfx_update = display_crop_update,
};

static int display_crop_can_receive(void *opaque)
{
    return sizeof(((DisplayCropState *)opaque)->line);
}

static void display_crop_receive(void *opaque, const uint8_t *buf, int size)
{
    DisplayCropState *s = opaque;
    int i;

    for (i = 0; i < size; i++) {
        char c = buf[i];

        if (c != '\n' && c != '\r') {
            if (s->linelen < sizeof(s->line) - 1) {
                s->line[s->linelen++] = c;
            }
            continue;
        }
        s->line[s->linelen] = '\0';
        if (!strcmp(s->line, "on") || !strcmp(s->line, "1")) {
            s->on = true;
        } else if (!strcmp(s->line, "off") || !strcmp(s->line, "0")) {
            s->on = false;
        }
        s->linelen = 0;
    }
}

static void display_crop_realize(DeviceState *dev, Error **errp)
{
    DisplayCropState *s = DISPLAY_CROP(dev);

    if (!s->display) {
        error_setg(errp, "display-crop: 'display' (source device id) is "
                   "required");
        return;
    }
    if (!s->width || !s->height || s->width > 8192 || s->height > 8192) {
        error_setg(errp, "display-crop: bad size %ux%u", s->width, s->height);
        return;
    }

    s->on = true;
    if (qemu_chr_fe_backend_connected(&s->chr)) {
        s->on = false;
        qemu_chr_fe_set_handlers(&s->chr, display_crop_can_receive,
                                 display_crop_receive, NULL, NULL, s, NULL,
                                 true);
    }
    s->con = qemu_graphic_console_create(dev, 0, &display_crop_ops, s);
    qemu_console_set_surface(s->con,
                             qemu_create_displaysurface(s->width, s->height));
}

static void display_crop_unrealize(DeviceState *dev)
{
    DisplayCropState *s = DISPLAY_CROP(dev);

    qemu_chr_fe_deinit(&s->chr, false);
    if (s->con) {
        qemu_graphic_console_close(s->con);
        s->con = NULL;
    }
}

static const Property display_crop_properties[] = {
    DEFINE_PROP_STRING("display", DisplayCropState, display),
    DEFINE_PROP_UINT32("head", DisplayCropState, head, 0),
    DEFINE_PROP_UINT32("x", DisplayCropState, x, 0),
    DEFINE_PROP_UINT32("y", DisplayCropState, y, 0),
    DEFINE_PROP_UINT32("width", DisplayCropState, width, 640),
    DEFINE_PROP_UINT32("height", DisplayCropState, height, 480),
    DEFINE_PROP_CHR("chardev", DisplayCropState, chr),
};

static void display_crop_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Console mirroring a rectangle of another display "
               "(split one framebuffer into physical heads)";
    dc->realize = display_crop_realize;
    dc->unrealize = display_crop_unrealize;
    dc->user_creatable = true;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    device_class_set_props(dc, display_crop_properties);
}

static const TypeInfo display_crop_info = {
    .name          = TYPE_DISPLAY_CROP,
    .parent        = TYPE_DEVICE,
    .instance_size = sizeof(DisplayCropState),
    .class_init    = display_crop_class_init,
};

static void display_crop_register_types(void)
{
    type_register_static(&display_crop_info);
}

type_init(display_crop_register_types)
