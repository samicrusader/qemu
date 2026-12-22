/*
 * QEMU Dear ImGui display: the QEMU side
 *
 * This is the display backend proper (-display imgui).  It keeps one
 * DisplayChangeListener per console, holds on to their surfaces and
 * cursors for the UI to upload, and turns the UI's requests (input,
 * machine control, removable media, the monitor) into QEMU calls.  The
 * UI itself is C++ (frontend.cc and friends); qimgui.h is the boundary.
 *
 * The UI has the process's main thread (qemu_main) and QEMU's main loop
 * a thread of its own, so the OS holding the UI in a window move or size
 * never stops the machine.  The listeners only keep the shown consoles
 * updated; the UI takes the BQL when it reads them or calls into QEMU.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "qapi/qapi-commands-block.h"
#include "qapi/qapi-commands-block-core.h"
#include "qapi/qapi-commands-misc.h"
#include "qapi/qapi-commands-net.h"
#include "qapi/qapi-commands-ui.h"
#include "qapi/util.h"
#include "hw/core/qdev.h"
#include "net/net.h"
#include "system/ui-activity.h"
#include "qemu/accel.h"
#include "hw/core/boards.h"
#include "block/accounting.h"
#include "system/block-backend-global-state.h"
#include "system/block-backend-io.h"
#include "system/runstate.h"
#include "system/runstate-action.h"
#include "system/system.h"
#include "standard-headers/linux/input-event-codes.h"
#include "ui/console.h"
#include "ui/input.h"
#include "ui/kbd-state.h"
#include "qemu-main.h"
#include "qimgui.h"
#include "system/cpus.h"
#include "hw/core/cpu.h"
#include "monitor/qdev.h"
#include "qapi/qapi-commands-qdev.h"
#include "qobject/qdict.h"
#include "qemu/option.h"
#include "qemu/config-file.h"
#include "system/blockdev.h"
#include "block/block_int.h"
#include "hw/usb/usb.h"
#include "hw/scsi/scsi.h"
#include "migration/snapshot.h"
#include "block/snapshot.h"
#include "hw/isa/isa.h"
#include "hw/misc/post-card.h"

#define QIMGUI_REFRESH_MS 16

typedef struct QImguiCon {
    DisplayChangeListener dcl;
    int idx;
    bool shown;
    QKbdState *kbd;

    DisplaySurface *surface;
    pixman_image_t *conv;       /* when the surface format is not ours */
    uint32_t generation;
    int dx0, dy0, dx1, dy1;     /* dirty box, dx1 <= dx0: clean       */
    uint64_t updates;

    uint32_t *cursor;           /* copy of the guest's sprite         */
    int cur_w, cur_h, cur_hx, cur_hy;
    uint32_t cur_gen;
    bool cur_on;
    int cur_x, cur_y;

    uint32_t buttons;           /* for qemu_input_update_buttons      */
} QImguiCon;

static QImguiCon *cons;
static int ncons;
static DisplayOptions *dopts;

void qimgui_free(void *p)
{
    g_free(p);
}

static QImguiCon *con_at(int idx)
{
    if (!cons || idx < 0 || idx >= ncons) {
        return NULL;
    }
    return &cons[idx];
}

static char *take_error(Error *err)
{
    char *msg;

    if (!err) {
        return NULL;
    }
    msg = g_strdup(error_get_pretty(err));
    error_free(err);
    return msg;
}

/* ------------------------------------------------------------------ */
/* DisplayChangeListener                                              */

static bool fmt_native(pixman_format_code_t f)
{
    return f == PIXMAN_x8r8g8b8 || f == PIXMAN_a8r8g8b8 ||
           f == PIXMAN_x8b8g8r8 || f == PIXMAN_a8b8g8r8;
}

static void mark_dirty(QImguiCon *c, int x, int y, int w, int h)
{
    if (c->dx1 <= c->dx0) {
        c->dx0 = x;
        c->dy0 = y;
        c->dx1 = x + w;
        c->dy1 = y + h;
    } else {
        c->dx0 = MIN(c->dx0, x);
        c->dy0 = MIN(c->dy0, y);
        c->dx1 = MAX(c->dx1, x + w);
        c->dy1 = MAX(c->dy1, y + h);
    }
}

static void qimgui_gfx_update(DisplayChangeListener *dcl,
                              int x, int y, int w, int h)
{
    QImguiCon *c = container_of(dcl, QImguiCon, dcl);

    if (!c->surface) {
        return;
    }
    if (c->conv) {
        pixman_image_composite(PIXMAN_OP_SRC, c->surface->image, NULL,
                               c->conv, x, y, 0, 0, x, y, w, h);
    }
    mark_dirty(c, x, y, w, h);
    c->updates++;
}

static void qimgui_gfx_switch(DisplayChangeListener *dcl,
                              DisplaySurface *surface)
{
    QImguiCon *c = container_of(dcl, QImguiCon, dcl);

    c->surface = surface;
    g_clear_pointer(&c->conv, qemu_pixman_image_unref);
    c->generation++;
    c->dx0 = c->dx1 = 0;
    if (!surface) {
        return;
    }
    if (!fmt_native(surface_format(surface))) {
        c->conv = pixman_image_create_bits(PIXMAN_x8r8g8b8,
                                           surface_width(surface),
                                           surface_height(surface),
                                           NULL, 0);
    }
    qimgui_gfx_update(dcl, 0, 0, surface_width(surface),
                      surface_height(surface));
}

static bool qimgui_check_format(DisplayChangeListener *dcl,
                                pixman_format_code_t format)
{
    return fmt_native(format);
}

static void qimgui_refresh(DisplayChangeListener *dcl)
{
    QImguiCon *c = container_of(dcl, QImguiCon, dcl);

    if (c->shown) {
        qemu_console_hw_update(dcl->con);
    }
}

static void qimgui_mouse_set(DisplayChangeListener *dcl,
                             int x, int y, bool on)
{
    QImguiCon *c = container_of(dcl, QImguiCon, dcl);

    c->cur_x = x;
    c->cur_y = y;
    c->cur_on = on;
}

static void qimgui_cursor_define(DisplayChangeListener *dcl,
                                 QEMUCursor *cursor)
{
    QImguiCon *c = container_of(dcl, QImguiCon, dcl);
    size_t n = (size_t)cursor->width * cursor->height;

    g_free(c->cursor);
    c->cursor = g_memdup2(cursor->data, n * sizeof(uint32_t));
    c->cur_w = cursor->width;
    c->cur_h = cursor->height;
    c->cur_hx = cursor->hot_x;
    c->cur_hy = cursor->hot_y;
    c->cur_gen++;
}

static const DisplayChangeListenerOps qimgui_dcl_ops = {
    .dpy_name             = "imgui",
    .dpy_gfx_update       = qimgui_gfx_update,
    .dpy_gfx_switch       = qimgui_gfx_switch,
    .dpy_gfx_check_format = qimgui_check_format,
    .dpy_refresh          = qimgui_refresh,
    .dpy_mouse_set        = qimgui_mouse_set,
    .dpy_cursor_define    = qimgui_cursor_define,
};

/* ------------------------------------------------------------------ */
/* Consoles                                                           */

int qimgui_console_count(void)
{
    return ncons;
}

char *qimgui_console_label(int idx)
{
    QImguiCon *c = con_at(idx);

    return c ? qemu_console_get_label(c->dcl.con) : g_strdup("?");
}

bool qimgui_console_is_graphic(int idx)
{
    QImguiCon *c = con_at(idx);

    return c && qemu_console_is_graphic(c->dcl.con);
}

bool qimgui_console_take_frame(int idx, QImguiFrame *f)
{
    QImguiCon *c = con_at(idx);
    pixman_image_t *img;
    pixman_format_code_t fmt;

    memset(f, 0, sizeof(*f));
    if (!c || !c->surface) {
        return false;
    }
    img = c->conv ? c->conv : c->surface->image;
    fmt = pixman_image_get_format(img);
    f->width = pixman_image_get_width(img);
    f->height = pixman_image_get_height(img);
    f->stride = pixman_image_get_stride(img);
    f->pixels = pixman_image_get_data(img);
    f->bgra = fmt == PIXMAN_x8r8g8b8 || fmt == PIXMAN_a8r8g8b8;
    f->generation = c->generation;
    if (c->dx1 > c->dx0 && c->dy1 > c->dy0) {
        f->dirty_x = MAX(c->dx0, 0);
        f->dirty_y = MAX(c->dy0, 0);
        f->dirty_w = MIN(c->dx1, f->width) - f->dirty_x;
        f->dirty_h = MIN(c->dy1, f->height) - f->dirty_y;
        if (f->dirty_w < 0 || f->dirty_h < 0) {
            f->dirty_w = f->dirty_h = 0;
        }
    }
    c->dx0 = c->dx1 = 0;
    return true;
}

uint8_t *qimgui_console_snapshot(int idx, int *width, int *height)
{
    QImguiCon *c = con_at(idx);
    pixman_image_t *src, *tmp;
    uint8_t *out;
    int w, h;

    if (!c || !c->surface) {
        return NULL;
    }
    src = c->surface->image;
    w = pixman_image_get_width(src);
    h = pixman_image_get_height(src);
    if (w <= 0 || h <= 0) {
        return NULL;
    }
    /* whatever the guest's format, through x8r8g8b8 to packed RGB */
    tmp = pixman_image_create_bits(PIXMAN_x8r8g8b8, w, h, NULL, w * 4);
    pixman_image_composite(PIXMAN_OP_SRC, src, NULL, tmp, 0, 0, 0, 0, 0, 0, w, h);
    out = g_malloc((size_t)w * h * 3);
    for (int y = 0; y < h; y++) {
        const uint32_t *row = (const uint32_t *)
            ((uint8_t *)pixman_image_get_data(tmp) + (size_t)y * pixman_image_get_stride(tmp));
        uint8_t *o = out + (size_t)y * w * 3;
        for (int x = 0; x < w; x++) {
            uint32_t p = row[x];
            o[x * 3] = p >> 16;
            o[x * 3 + 1] = p >> 8;
            o[x * 3 + 2] = p;
        }
    }
    pixman_image_unref(tmp);
    *width = w;
    *height = h;
    return out;
}

bool qimgui_console_cursor(int idx, QImguiCursor *cur)
{
    QImguiCon *c = con_at(idx);

    memset(cur, 0, sizeof(*cur));
    if (!c) {
        return false;
    }
    cur->pixels = c->cursor;
    cur->width = c->cur_w;
    cur->height = c->cur_h;
    cur->hot_x = c->cur_hx;
    cur->hot_y = c->cur_hy;
    cur->generation = c->cur_gen;
    cur->visible = c->cur_on;
    cur->x = c->cur_x;
    cur->y = c->cur_y;
    return c->cursor != NULL;
}

void qimgui_console_set_shown(int idx, bool shown)
{
    QImguiCon *c = con_at(idx);

    if (c) {
        c->shown = shown;
    }
}

void qimgui_console_set_ui_size(int idx, int width, int height)
{
    QImguiCon *c = con_at(idx);
    QemuUIInfo info = { .width = width, .height = height };

    if (c && width > 0 && height > 0) {
        qemu_console_set_ui_info(c->dcl.con, &info, true);
    }
}

uint64_t qimgui_console_updates(int idx)
{
    QImguiCon *c = con_at(idx);

    return c ? c->updates : 0;
}

void qimgui_set_refresh_ms(int ms)
{
    for (int i = 0; i < ncons; i++) {
        qemu_console_listener_set_refresh(&cons[i].dcl, ms);
    }
}

void qimgui_lock(void)
{
    bql_lock();
}

void qimgui_unlock(void)
{
    bql_unlock();
}

static int qimgui_main(void)
{
    qimgui_ui_run();
    return 0;
}

/* ------------------------------------------------------------------ */
/* Input                                                              */

void qimgui_key(int idx, int sdl_scancode, bool down)
{
    QImguiCon *c = con_at(idx);
    QemuConsole *con;
    unsigned int lnx;

    if (!c || sdl_scancode < 0 ||
        sdl_scancode >= qemu_input_map_usb_to_linux_len) {
        return;
    }
    con = c->dcl.con;
    lnx = qemu_input_map_usb_to_linux[sdl_scancode];
    qkbd_state_key_event(c->kbd, lnx, down);

    /* the same handling as ui/sdl2-input.c gives a text console */
    if (down && QEMU_IS_TEXT_CONSOLE(con)) {
        QemuTextConsole *s = QEMU_TEXT_CONSOLE(con);
        bool ctrl = qkbd_state_modifier_get(c->kbd, QKBD_MOD_CTRL);

        if (lnx == KEY_ENTER) {
            qemu_text_console_put_keysym(s, '\n');
        } else {
            qemu_text_console_put_linux(s, lnx, ctrl);
        }
    }
}

void qimgui_text(int idx, const char *utf8)
{
    QImguiCon *c = con_at(idx);

    if (c && QEMU_IS_TEXT_CONSOLE(c->dcl.con)) {
        qemu_text_console_put_string(QEMU_TEXT_CONSOLE(c->dcl.con),
                                     utf8, strlen(utf8));
    }
}

void qimgui_release_keys(int idx)
{
    QImguiCon *c = con_at(idx);

    if (c) {
        qkbd_state_lift_all_keys(c->kbd);
    }
}

bool qimgui_mouse_absolute(int idx)
{
    QImguiCon *c = con_at(idx);

    return c && qemu_input_is_absolute(c->dcl.con);
}

void qimgui_mouse_abs(int idx, int x, int y)
{
    QImguiCon *c = con_at(idx);

    if (!c || !c->surface) {
        return;
    }
    qemu_input_queue_abs(c->dcl.con, INPUT_AXIS_X, x,
                         0, surface_width(c->surface));
    qemu_input_queue_abs(c->dcl.con, INPUT_AXIS_Y, y,
                         0, surface_height(c->surface));
}

void qimgui_mouse_rel(int idx, int dx, int dy)
{
    QImguiCon *c = con_at(idx);

    if (!c) {
        return;
    }
    qemu_input_queue_rel(c->dcl.con, INPUT_AXIS_X, dx);
    qemu_input_queue_rel(c->dcl.con, INPUT_AXIS_Y, dy);
}

void qimgui_mouse_button(int idx, int btn, bool down)
{
    static const InputButton map[] = {
        [QIMGUI_BTN_LEFT]        = INPUT_BUTTON_LEFT,
        [QIMGUI_BTN_MIDDLE]      = INPUT_BUTTON_MIDDLE,
        [QIMGUI_BTN_RIGHT]       = INPUT_BUTTON_RIGHT,
        [QIMGUI_BTN_SIDE]        = INPUT_BUTTON_SIDE,
        [QIMGUI_BTN_EXTRA]       = INPUT_BUTTON_EXTRA,
        [QIMGUI_BTN_WHEEL_UP]    = INPUT_BUTTON_WHEEL_UP,
        [QIMGUI_BTN_WHEEL_DOWN]  = INPUT_BUTTON_WHEEL_DOWN,
        [QIMGUI_BTN_WHEEL_LEFT]  = INPUT_BUTTON_WHEEL_LEFT,
        [QIMGUI_BTN_WHEEL_RIGHT] = INPUT_BUTTON_WHEEL_RIGHT,
    };
    QImguiCon *c = con_at(idx);

    if (!c || btn < 0 || btn >= (int)ARRAY_SIZE(map)) {
        return;
    }
    qemu_input_queue_btn(c->dcl.con, map[btn], down);
}

void qimgui_mouse_sync(void)
{
    qemu_input_event_sync();
}

/* ------------------------------------------------------------------ */
/* The machine                                                        */

void qimgui_machine_info(QImguiMachine *m)
{
    MachineClass *mc = current_machine ? MACHINE_GET_CLASS(current_machine)
                                       : NULL;

    memset(m, 0, sizeof(*m));
    m->vm_name = qemu_get_vm_name();
    m->machine = mc ? mc->name : "none";
    m->machine_desc = mc && mc->desc ? mc->desc : "";
    m->accel = current_accel_name();
    m->qemu_version = QEMU_VERSION;
    if (current_machine) {
        m->cpus = current_machine->smp.cpus;
        m->ram_bytes = current_machine->ram_size;
    }
}

bool qimgui_vm_running(void)
{
    return runstate_is_running();
}

const char *qimgui_vm_state(void)
{
    return RunState_str(runstate_get());
}

void qimgui_vm_set_paused(bool paused)
{
    if (paused && runstate_is_running()) {
        vm_stop(RUN_STATE_PAUSED);
    } else if (!paused && !runstate_is_running()) {
        vm_start();
    }
}

void qimgui_vm_reset(void)
{
    qemu_system_reset_request(SHUTDOWN_CAUSE_HOST_UI);
}

void qimgui_vm_powerdown(void)
{
    qemu_system_powerdown_request();
}

bool qimgui_have_lock(void)
{
    return bql_locked();
}

bool qimgui_window_close_allowed(void)
{
    return !(dopts && dopts->has_window_close && !dopts->window_close);
}

void qimgui_vm_quit(void)
{
    shutdown_action = SHUTDOWN_ACTION_POWEROFF;
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
}

void qimgui_block_ops(uint64_t *rd, uint64_t *wr)
{
    BlockBackend *blk;

    *rd = *wr = 0;
    for (blk = blk_all_next(NULL); blk; blk = blk_all_next(blk)) {
        BlockAcctStats *st = blk_get_stats(blk);

        *rd += st->nr_ops[BLOCK_ACCT_READ];
        *wr += st->nr_ops[BLOCK_ACCT_WRITE];
    }
}

/* ------------------------------------------------------------------ */
/* Removable media (the same calls as the GTK Media menu)             */

static bool inside_usb_storage(BusState *bus);

/* the device a drive belongs to, as the guest sees it: a USB stick rather
 * than the SCSI disk inside it */
static DeviceState *drive_owner(BlockBackend *blk)
{
    DeviceState *dev = blk ? blk_get_attached_dev(blk) : NULL;

    if (dev && inside_usb_storage(dev->parent_bus)) {
        dev = dev->parent_bus->parent;
    }
    return dev;
}

/* the device a query-block entry's drive is attached to, or NULL */
static BlockBackend *info_blk(BlockInfo *info)
{
    if (info->device && info->device[0]) {
        return blk_by_name(info->device);
    } else if (info->qdev) {
        return blk_by_qdev_id(info->qdev, NULL);
    }
    return NULL;
}

/*
 * The file to name for a drive: its top node's filename, unless QEMU can
 * only write that as json:{...} (a -blockdev chain with its backing files
 * given by hand has no plain filename, and cutting it at the last '/' left
 * the tail of the JSON), then the first node down its file links that has
 * a plain one: the image itself.
 */
static char *shown_file(BlockBackend *blk, const char *fallback)
{
    BlockDriverState *bs = blk ? blk_bs(blk) : NULL;

    while (bs && g_str_has_prefix(bs->filename, "json:") && bs->file) {
        bs = bs->file->bs;
    }
    if (bs && bs->filename[0] && !g_str_has_prefix(bs->filename, "json:")) {
        return g_strdup(bs->filename);
    }
    return g_strdup(fallback);
}

static DeviceState *info_owner(BlockInfo *info)
{
    return drive_owner(info_blk(info));
}

/*
 * A drive that is a board's non-volatile memory rather than a disk: flash
 * (firmware, UEFI variables) or a device that isn't storage at all, such as
 * an I2C EEPROM or the RTC's battery-backed CMOS.  These stay off the
 * status bar and out of snapshots' disk lists; their contents go into the
 * snapshot with their device's state instead.
 */
static bool is_nvram(DeviceState *dev, BlockBackend *blk)
{
    DeviceClass *dc = dev ? DEVICE_GET_CLASS(dev) : NULL;
    char *nv;
    bool on_nvram;

    if (!dc) {
        return false;
    }
    if (object_dynamic_cast(OBJECT(dev), "cfi.pflash01") ||
        object_dynamic_cast(OBJECT(dev), "cfi.pflash02") ||
        !test_bit(DEVICE_CATEGORY_STORAGE, dc->categories)) {
        return true;
    }
    /*
     * A storage controller's own serial EEPROM, such as a Symbios HBA's
     * SDMS settings (lsi53c875 nvram=): the drive is plugged into the
     * controller's "nvram" property, where a disk would hang off a
     * scsi-hd on its bus instead.
     */
    if (!blk || !object_property_find(OBJECT(dev), "nvram")) {
        return false;
    }
    nv = object_property_get_str(OBJECT(dev), "nvram", NULL);
    on_nvram = nv && nv[0] && !strcmp(nv, blk_name(blk));
    g_free(nv);
    return on_nvram;
}

char *qimgui_nvram_files(void)
{
    BlockInfoList *head, *p;
    GString *out = g_string_new(NULL);

    head = qmp_query_block(false, false, NULL);
    for (p = head; p; p = p->next) {
        BlockInfo *info = p->value;
        DeviceState *dev = info_owner(info);

        if (!is_nvram(dev, info_blk(info)) || !info->inserted) {
            continue;
        }
        g_autofree char *file = shown_file(info_blk(info), info->inserted->file);
        g_string_append_printf(out, "%s%s: %s", out->len ? "\n" : "",
                               object_get_typename(OBJECT(dev)), file);
    }
    qapi_free_BlockInfoList(head);
    return out->len ? g_string_free(out, FALSE) : (g_string_free(out, TRUE), NULL);
}

/* a drive's name: its device's id when it has one, else the drive's */
static void name_drive(char **label, DeviceState *dev)
{
    if (dev && dev->id && dev->id[0]) {
        g_free(*label);
        *label = g_strdup(dev->id);
    }
}

int qimgui_media_list(QImguiMedia **out)
{
    BlockInfoList *head, *p;
    Error *err = NULL;
    GArray *arr = g_array_new(FALSE, TRUE, sizeof(QImguiMedia));
    int n;

    head = qmp_query_block(false, false, &err);
    if (err) {
        error_free(err);
        head = NULL;
    }
    for (p = head; p; p = p->next) {
        BlockInfo *info = p->value;
        QImguiMedia m = { 0 };

        if (!info->removable) {
            continue;
        }
        /* qmp_get_blk() wants exactly one of device and id */
        if (info->device && info->device[0]) {
            m.device = g_strdup(info->device);
            m.label = g_strdup(info->device);
        } else {
            m.id = info->qdev ? g_strdup(info->qdev) : NULL;
            m.label = g_strdup(info->qdev ? info->qdev : "(unnamed)");
        }
        {
            BlockBackend *blk = NULL;
            DeviceState *dev;
            if (info->device && info->device[0]) {
                blk = blk_by_name(info->device);
            } else if (info->qdev) {
                blk = blk_by_qdev_id(info->qdev, NULL);
            }
            dev = drive_owner(blk);
            m.model = dev ? g_strdup(object_get_typename(OBJECT(dev))) : NULL;
            name_drive(&m.label, dev);
        }
        m.inserted = info->inserted != NULL;
        if (info->inserted) {
            m.file = shown_file(info_blk(info), info->inserted->file);
            m.read_only = info->inserted->ro;
        }
        m.locked = info->locked;
        m.tray_open = info->has_tray_open && info->tray_open;
        g_array_append_val(arr, m);
    }
    qapi_free_BlockInfoList(head);

    n = arr->len;
    *out = (QImguiMedia *)g_array_free(arr, FALSE);
    return n;
}

void qimgui_media_free(QImguiMedia *list, int n)
{
    for (int i = 0; i < n; i++) {
        g_free(list[i].label);
        g_free(list[i].device);
        g_free(list[i].id);
        g_free(list[i].file);
        g_free(list[i].model);
    }
    g_free(list);
}

char *qimgui_media_change(const char *device, const char *id,
                          const char *path, bool read_only)
{
    Error *err = NULL;

    /* format NULL lets the block layer probe; force the tray open so a
     * guest that has locked it still obeys, as the GTK menu does */
    qmp_blockdev_change_medium(device, id, path, NULL, true, true,
                               read_only,
                               read_only ? BLOCKDEV_CHANGE_READ_ONLY_MODE_READ_ONLY
                                         : BLOCKDEV_CHANGE_READ_ONLY_MODE_RETAIN,
                               &err);
    return take_error(err);
}

char *qimgui_media_eject(const char *device, const char *id)
{
    Error *err = NULL;

    qmp_eject(device, id, true, true, &err);
    return take_error(err);
}

/* ------------------------------------------------------------------ */
/* Devices for the status bar                                         */

static int block_kind(const char *type, bool removable)
{
    if (strstr(type, "-cd") || strstr(type, "cdrom")) {
        return QIMGUI_DEV_DISC;
    }
    if (removable || strstr(type, "floppy") || strstr(type, "usb-storage") ||
        strstr(type, "sd-card") || strstr(type, "usb-bot")) {
        return QIMGUI_DEV_REMOVABLE;
    }
    return QIMGUI_DEV_DISK;
}

static void add_block_devices(GArray *arr)
{
    BlockInfoList *head, *p;
    Error *err = NULL;

    head = qmp_query_block(false, false, &err);
    if (err) {
        error_free(err);
        return;
    }
    for (p = head; p; p = p->next) {
        BlockInfo *info = p->value;
        BlockBackend *blk = NULL;
        DeviceState *dev;
        QImguiDevice d = { 0 };

        if (info->device && info->device[0]) {
            blk = blk_by_name(info->device);
        } else if (info->qdev) {
            blk = blk_by_qdev_id(info->qdev, NULL);
        }
        /* -drive if=none and friends: not attached to anything the guest has */
        dev = drive_owner(blk);
        if (!dev || is_nvram(dev, blk)) {
            continue;
        }
        d.model = g_strdup(object_get_typename(OBJECT(dev)));
        d.kind = block_kind(d.model, info->removable);
        if (info->device && info->device[0]) {
            d.device = g_strdup(info->device);
            d.label = g_strdup(info->device);
        } else {
            d.id = g_strdup(info->qdev);
            d.label = g_strdup(info->qdev);
        }
        name_drive(&d.label, dev);
        d.present = d.kind == QIMGUI_DEV_DISK || info->inserted != NULL;
        if (info->inserted) {
            d.file = shown_file(blk, info->inserted->file);
            d.read_only = info->inserted->ro;
        }
        d.locked = info->locked;
        d.act_a = blk_get_stats(blk)->nr_ops[BLOCK_ACCT_READ];
        d.act_b = blk_get_stats(blk)->nr_ops[BLOCK_ACCT_WRITE];
        d.bytes_a = blk_get_stats(blk)->nr_bytes[BLOCK_ACCT_READ];
        d.bytes_b = blk_get_stats(blk)->nr_bytes[BLOCK_ACCT_WRITE];
        g_array_append_val(arr, d);
    }
    qapi_free_BlockInfoList(head);
}

static void add_nic(NICState *nic, void *opaque)
{
    GArray *arr = opaque;
    NetClientState *nc = qemu_get_queue(nic);
    QImguiDevice d = { 0 };

    d.kind = QIMGUI_DEV_NET;
    d.label = g_strdup(nc->name);
    d.model = g_strdup(nc->model);
    d.file = nc->peer ? g_strdup(nc->peer->model) : NULL;
    d.present = !nc->link_down && nc->peer;
    d.act_a = qatomic_read(&nc->ui_packets);
    d.act_b = nc->peer ? qatomic_read(&nc->peer->ui_packets) : 0;
    g_array_append_val(arr, d);
}

static int find_sound(Object *obj, void *opaque)
{
    DeviceState **found = opaque;
    DeviceClass *dc;

    if (!object_dynamic_cast(obj, TYPE_DEVICE)) {
        return 0;
    }
    dc = DEVICE_GET_CLASS(obj);
    if (test_bit(DEVICE_CATEGORY_SOUND, dc->categories)) {
        *found = DEVICE(obj);
        return 1;
    }
    return 0;
}

int qimgui_devices(QImguiDevice **out)
{
    GArray *arr = g_array_new(FALSE, TRUE, sizeof(QImguiDevice));
    DeviceState *snd = NULL;
    int n;

    add_block_devices(arr);
    qemu_foreach_nic(add_nic, arr);
    object_child_foreach_recursive(object_get_root(), find_sound, &snd);
    if (snd) {
        QImguiDevice d = { 0 };
        d.kind = QIMGUI_DEV_SOUND;
        d.model = g_strdup(object_get_typename(OBJECT(snd)));
        d.label = g_strdup(snd->id ? snd->id : d.model);
        d.present = true;
        d.act_a = qemu_ui_audio_audible();
        g_array_append_val(arr, d);
    }
    n = arr->len;
    *out = (QImguiDevice *)g_array_free(arr, FALSE);
    return n;
}

void qimgui_devices_free(QImguiDevice *list, int n)
{
    for (int i = 0; i < n; i++) {
        g_free(list[i].label);
        g_free(list[i].model);
        g_free(list[i].device);
        g_free(list[i].id);
        g_free(list[i].file);
    }
    g_free(list);
}

char *qimgui_net_set_link(const char *name, bool up)
{
    Error *err = NULL;

    qmp_set_link(name, up, &err);
    return take_error(err);
}

void qimgui_cpu_idle(int64_t *idle_ns, int64_t *real_ns, int *ncpus)
{
    CPUState *cpu;
    int n = 0;

    CPU_FOREACH(cpu) {
        n++;
    }
    *idle_ns = cpus_idle_ns();
    *real_ns = get_clock();
    *ncpus = n ? n : 1;
}

bool qimgui_post_code(uint8_t *code)
{
    return qemu_ui_get_post_code(code);
}

/*
 * The display's own POST card: one more ISA card in the machine, in a slot
 * the guest has no way to find (ISA has no enumeration, and the card claims
 * no port: it sits over whatever is at the POST port and passes everything
 * on).  Cards from -device post-card are the user's and stay put.
 */
static DeviceState *ui_post_card;

static int find_isa_bus(Object *obj, void *opaque)
{
    if (object_dynamic_cast(obj, TYPE_ISA_BUS)) {
        *(Object **)opaque = obj;
        return 1;
    }
    return 0;
}

static bool post_card_lookup(void)
{
    bool ambiguous = false;

    return object_resolve_path_type("", TYPE_POST_CARD, &ambiguous) ||
           ambiguous;
}

/* a search of the whole QOM tree, which the menu bar's indicator asks for
 * every frame: once a second is plenty for a card that only comes or goes
 * with device_add/device_del (or the UI's own, below, which resets this) */
static int64_t post_card_checked = INT64_MIN;

bool qimgui_post_card_set(bool on)
{
    Error *err = NULL;

    if (!on) {
        if (ui_post_card) {
            object_unparent(OBJECT(ui_post_card));
            ui_post_card = NULL;
            post_card_checked = INT64_MIN;
        }
        return false;
    }
    if (!ui_post_card) {
        Object *bus = NULL;
        DeviceState *dev;

        if (!module_object_class_by_name(TYPE_POST_CARD)) {
            return false;
        }
        if (post_card_lookup()) {
            return true;        /* the user's own card feeds the indicator */
        }
        object_child_foreach_recursive(object_get_root(), find_isa_bus, &bus);
        if (!bus) {
            return false;       /* no ISA bus: nowhere a POST card goes */
        }
        dev = qdev_new(TYPE_POST_CARD);
        if (!qdev_realize_and_unref(dev, BUS(bus), &err)) {
            warn_report_err(err);
            return false;
        }
        ui_post_card = dev;
        post_card_checked = INT64_MIN;
    }
    return true;
}

bool qimgui_post_card_present(void)
{
    static bool present;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

    /* INT64_MIN means "look now": now - INT64_MIN wraps (QEMU builds with
     * -fwrapv) to a negative number, which never reached the second */
    if (post_card_checked == INT64_MIN || now - post_card_checked >= 1000) {
        present = post_card_lookup();
        post_card_checked = now;
    }
    return present;
}

size_t qimgui_post_history(QImguiPost *out, size_t max)
{
    QemuUiPostEntry e[256];
    size_t n = qemu_ui_post_history(e, MIN(max, ARRAY_SIZE(e))), i;

    for (i = 0; i < n; i++) {
        out[i] = (QImguiPost) {
            .when_ns = e[i].when_ns, .last_ns = e[i].last_ns,
            .base_ns = e[i].base_ns,
            .count = e[i].count, .port = e[i].port, .code = e[i].code,
            .reset = e[i].reset,
        };
    }
    return n;
}

uint32_t qimgui_kbd_leds(void)
{
    uint32_t m = qemu_input_get_leds_mask(NULL);

    return ((m & QEMU_SCROLL_LOCK_LED) ? QIMGUI_LED_SCROLL : 0) |
           ((m & QEMU_NUM_LOCK_LED) ? QIMGUI_LED_NUM : 0) |
           ((m & QEMU_CAPS_LOCK_LED) ? QIMGUI_LED_CAPS : 0);
}

bool qimgui_send_combo(const char *combo)
{
    g_auto(GStrv) names = g_strsplit(combo, "-", 0);
    KeyValueList *list = NULL, **tail = &list;
    Error *err = NULL;
    int n = 0;

    /* resolve every key before sending any, so a bad name can't leave a
     * modifier held down in the guest */
    for (int i = 0; names[i]; i++) {
        int q = qapi_enum_parse(&QKeyCode_lookup, names[i], -1, NULL);
        KeyValue *kv;

        if (q < 0) {
            qapi_free_KeyValueList(list);
            return false;
        }
        kv = g_new0(KeyValue, 1);
        kv->type = KEY_VALUE_KIND_QCODE;
        kv->u.qcode.data = q;
        QAPI_LIST_APPEND(tail, kv);
        n++;
    }
    if (!n) {
        return false;
    }
    /* the same path as the monitor's sendkey: pressed in order, held,
     * then let go in reverse */
    qmp_send_key(list, false, 0, &err);
    qapi_free_KeyValueList(list);
    if (err) {
        error_free(err);
        return false;
    }
    return true;
}

void qimgui_send_ctrl_alt_del(void)
{
    qimgui_send_combo("ctrl-alt-delete");
}

/* ------------------------------------------------------------------ */
/* Typing text in                                                     */

typedef struct TypeKey {
    unsigned int lnx;           /* a Linux key code, as input.c takes */
    bool shift;
} TypeKey;

static GArray *type_queue;      /* of TypeKey */
static guint type_pos;
static int type_delay;
static QEMUTimer *type_timer;

/* a character on a US keyboard: which key, and whether with shift */
static bool type_key(gunichar ch, TypeKey *k)
{
    static const struct { char c; const char *key; bool shift; } map[] = {
        { ' ', "spc" }, { '\n', "ret" }, { '\t', "tab" },
        { '-', "minus" }, { '_', "minus", true }, { '=', "equal" },
        { '+', "equal", true }, { '[', "bracket_left" },
        { '{', "bracket_left", true }, { ']', "bracket_right" },
        { '}', "bracket_right", true }, { '\\', "backslash" },
        { '|', "backslash", true }, { ';', "semicolon" },
        { ':', "semicolon", true }, { '\'', "apostrophe" },
        { '"', "apostrophe", true }, { '`', "grave_accent" },
        { '~', "grave_accent", true }, { ',', "comma" },
        { '<', "comma", true }, { '.', "dot" }, { '>', "dot", true },
        { '/', "slash" }, { '?', "slash", true },
        { '!', "1", true }, { '@', "2", true }, { '#', "3", true },
        { '$', "4", true }, { '%', "5", true }, { '^', "6", true },
        { '&', "7", true }, { '*', "8", true }, { '(', "9", true },
        { ')', "0", true },
    };
    char name[2] = { 0, 0 };
    const char *key = NULL;
    bool shift = false;

    if (ch >= 'a' && ch <= 'z') {
        name[0] = (char)ch;
        key = name;
    } else if (ch >= 'A' && ch <= 'Z') {
        name[0] = (char)g_ascii_tolower((char)ch);
        key = name;
        shift = true;
    } else if (ch >= '0' && ch <= '9') {
        name[0] = (char)ch;
        key = name;
    } else {
        for (size_t i = 0; i < ARRAY_SIZE(map); i++) {
            if ((gunichar)(unsigned char)map[i].c == ch) {
                key = map[i].key;
                shift = map[i].shift;
                break;
            }
        }
    }
    if (!key) {
        return false;
    }
    int q = qapi_enum_parse(&QKeyCode_lookup, key, -1, NULL);
    if (q < 0 || q >= qemu_input_map_qcode_to_linux_len) {
        return false;
    }
    k->lnx = qemu_input_map_qcode_to_linux[q];
    k->shift = shift;
    return k->lnx != 0;
}

static void type_tick(void *opaque)
{
    TypeKey *k;
    int hold;

    if (!type_queue || type_pos >= type_queue->len) {
        qimgui_type_stop();
        return;
    }
    k = &g_array_index(type_queue, TypeKey, type_pos++);
    /* held for part of the gap, never long enough to repeat */
    hold = MAX(1, MIN(type_delay / 2, 30));
    if (k->shift) {
        qemu_input_event_send_key_linux(NULL, KEY_LEFTSHIFT, true);
        qemu_input_event_send_key_delay(1);
    }
    qemu_input_event_send_key_linux(NULL, k->lnx, true);
    qemu_input_event_send_key_delay(hold);
    qemu_input_event_send_key_linux(NULL, k->lnx, false);
    if (k->shift) {
        qemu_input_event_send_key_delay(1);
        qemu_input_event_send_key_linux(NULL, KEY_LEFTSHIFT, false);
    }
    timer_mod(type_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + type_delay);
}

int qimgui_type_text(const char *utf8, int delay_ms)
{
    int skipped = 0;

    qimgui_type_stop();
    type_queue = g_array_new(FALSE, FALSE, sizeof(TypeKey));
    type_pos = 0;
    type_delay = MAX(delay_ms, 1);
    for (const char *p = utf8; p && *p; p = g_utf8_next_char(p)) {
        gunichar ch = g_utf8_get_char_validated(p, -1);
        TypeKey k;
        if (ch == '\r') {
            continue;           /* \r\n is one enter */
        }
        if (ch != (gunichar)-1 && ch != (gunichar)-2 && type_key(ch, &k)) {
            g_array_append_val(type_queue, k);
        } else {
            skipped++;
        }
    }
    if (!type_timer) {
        type_timer = timer_new_ms(QEMU_CLOCK_REALTIME, type_tick, NULL);
    }
    timer_mod(type_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME));
    return skipped;
}

void qimgui_type_stop(void)
{
    if (type_timer) {
        timer_del(type_timer);
    }
    if (type_queue) {
        g_array_free(type_queue, TRUE);
        type_queue = NULL;
    }
    type_pos = 0;
}

int qimgui_type_pending(void)
{
    return type_queue ? (int)(type_queue->len - type_pos) : 0;
}

/* ------------------------------------------------------------------ */
/* Snapshots                                                          */

/*
 * The disks a snapshot is kept on: the writable ones that are part of the
 * machine.  Removable drives (floppies, CDs, USB sticks, SCSI CDs) are left
 * out, so a raw floppy image in its drive does not stop a snapshot; they
 * keep whatever is in them when one is gone back to.
 */
static strList *snapshot_disks(char **why_not, char **skipped)
{
    BlockInfoList *head, *p;
    Error *err = NULL;
    strList *list = NULL, **tail = &list;
    GString *skip = g_string_new(NULL);

    *why_not = NULL;
    head = qmp_query_block(false, false, &err);
    if (err) {
        *why_not = take_error(err);
    }
    for (p = head; p; p = p->next) {
        BlockInfo *info = p->value;
        BlockDeviceInfo *in = info->inserted;
        const char *name = info->device && info->device[0] ? info->device : info->qdev;
        if (!in || in->ro || is_nvram(info_owner(info), info_blk(info))) {
            continue;
        }
        if (info->removable) {
            g_string_append_printf(skip, "%s%s", skip->len ? ", " : "", name ? name : "?");
            continue;
        }
        if (strcmp(in->drv, "qcow2") && !*why_not) {
            *why_not = g_strdup_printf("%s is %s, which cannot hold snapshots",
                                       name ? name : "a disk", in->drv);
        }
        if (in->node_name) {
            QAPI_LIST_APPEND(tail, g_strdup(in->node_name));
        }
    }
    qapi_free_BlockInfoList(head);
    if (!list && !*why_not) {
        *why_not = g_strdup("there is no fixed writable disk to keep one on");
    }
    if (skipped) {
        *skipped = skip->len ? g_string_free(skip, FALSE) : (g_string_free(skip, TRUE), NULL);
    } else {
        g_string_free(skip, TRUE);
    }
    return list;
}

int qimgui_snapshots(QImguiSnapshot **out, char **why_not)
{
    GArray *arr = g_array_new(FALSE, TRUE, sizeof(QImguiSnapshot));
    strList *disks = snapshot_disks(why_not, NULL);
    int n;

    if (disks) {
        /* the list from the disk the machine state goes on: the first */
        BlockDriverState *bs = bdrv_find_node(disks->value);
        QEMUSnapshotInfo *sn = NULL;
        int count = bs ? bdrv_snapshot_list(bs, &sn) : 0;
        for (int i = 0; i < count; i++) {
            QImguiSnapshot snap = {
                .name = g_strdup(sn[i].name),
                .date_sec = sn[i].date_sec,
                .vm_size = sn[i].vm_state_size,
            };
            g_array_append_val(arr, snap);
        }
        g_free(sn);
    }
    qapi_free_strList(disks);
    n = arr->len;
    *out = (QImguiSnapshot *)g_array_free(arr, FALSE);
    return n;
}

void qimgui_snapshots_free(QImguiSnapshot *list, int n)
{
    for (int i = 0; i < n; i++) {
        g_free(list[i].name);
    }
    g_free(list);
}

char *qimgui_snapshot_left_out(void)
{
    char *why = NULL, *skipped = NULL;
    strList *disks = snapshot_disks(&why, &skipped);

    qapi_free_strList(disks);
    g_free(why);
    return skipped;
}

char *qimgui_snapshot_save(const char *name, char **skipped)
{
    char *why = NULL;
    strList *disks = snapshot_disks(&why, skipped);
    Error *err = NULL;

    if (why) {
        qapi_free_strList(disks);
        return why;
    }
    save_snapshot(name, true, NULL, true, disks, &err);
    qapi_free_strList(disks);
    return take_error(err);
}

char *qimgui_snapshot_load(const char *name)
{
    char *why = NULL;
    strList *disks = snapshot_disks(&why, NULL);
    RunState was = runstate_get();
    Error *err = NULL;

    if (why) {
        qapi_free_strList(disks);
        return why;
    }
    vm_stop(RUN_STATE_RESTORE_VM);
    if (load_snapshot(name, NULL, true, disks, &err)) {
        load_snapshot_resume(was);
    }
    qapi_free_strList(disks);
    return take_error(err);
}

char *qimgui_snapshot_delete(const char *name)
{
    char *why = NULL;
    strList *disks = snapshot_disks(&why, NULL);
    Error *err = NULL;

    if (why) {
        qapi_free_strList(disks);
        return why;
    }
    delete_snapshot(name, true, disks, &err);
    qapi_free_strList(disks);
    return take_error(err);
}

/* ------------------------------------------------------------------ */
/* Hotplug                                                            */

static int bus_kind(BusState *bus)
{
    if (object_dynamic_cast(OBJECT(bus), TYPE_USB_BUS)) {
        return QIMGUI_BUS_USB;
    }
    if (object_dynamic_cast(OBJECT(bus), TYPE_SCSI_BUS)) {
        return QIMGUI_BUS_SCSI;
    }
    return -1;
}

/* a USB stick in its classic mode is a SCSI disk on a SCSI bus of its own;
 * that bus and disk are the stick's insides, not something to plug into
 * or pull out separately */
static bool inside_usb_storage(BusState *bus)
{
    return bus && bus->parent &&
           !strcmp(object_get_typename(OBJECT(bus->parent)), "usb-storage");
}

static int collect_bus(BusState *bus, void *opaque)
{
    GArray *arr = opaque;
    int kind = bus_kind(bus);

    if (kind >= 0 && bus->name && !inside_usb_storage(bus)) {
        QImguiBus b = {
            .kind = kind,
            .name = g_strdup(bus->name),
            .owner = g_strdup(bus->parent ?
                              object_get_typename(OBJECT(bus->parent)) : "?"),
        };
        g_array_append_val(arr, b);
    }
    return 0;
}

int qimgui_buses(QImguiBus **out)
{
    GArray *arr = g_array_new(FALSE, TRUE, sizeof(QImguiBus));
    int n;

    qbus_walk_children(sysbus_get_default(), NULL, collect_bus, NULL, NULL, arr);
    n = arr->len;
    *out = (QImguiBus *)g_array_free(arr, FALSE);
    return n;
}

void qimgui_buses_free(QImguiBus *list, int n)
{
    for (int i = 0; i < n; i++) {
        g_free(list[i].name);
        g_free(list[i].owner);
    }
    g_free(list);
}

static bool pluggable_model(const char *t)
{
    return !strcmp(t, "usb-storage") || !strcmp(t, "scsi-hd") ||
           !strcmp(t, "scsi-cd");
}

static int collect_plugged(DeviceState *dev, void *opaque)
{
    GArray *arr = opaque;
    const char *t = object_get_typename(OBJECT(dev));
    BlockBackend *blk;
    QImguiPlugged p = { 0 };
    char *path;

    if (!pluggable_model(t) || !dev->realized ||
        inside_usb_storage(dev->parent_bus)) {
        return 0;
    }
    path = object_get_canonical_path(OBJECT(dev));
    if (!path) {
        return 0;
    }
    p.path = path;
    p.model = g_strdup(t);
    blk = blk_by_dev(dev);
    if (dev->id) {
        p.label = g_strdup(dev->id);
    } else if (blk && blk_name(blk)[0]) {
        p.label = g_strdup(blk_name(blk));          /* -drive id=      */
    } else if (blk && blk_bs(blk) && bdrv_get_node_name(blk_bs(blk))[0]) {
        /* -blockdev node-name=: the name given for it, not device[2] */
        p.label = g_strdup(bdrv_get_node_name(blk_bs(blk)));
    } else {
        const char *slash = strrchr(path, '/');
        p.label = g_strdup(slash ? slash + 1 : path);
    }
    if (blk && blk_bs(blk)) {
        p.file = shown_file(blk, blk_bs(blk)->filename);
    }
    g_array_append_val(arr, p);
    return 0;
}

int qimgui_plugged(QImguiPlugged **out)
{
    GArray *arr = g_array_new(FALSE, TRUE, sizeof(QImguiPlugged));
    int n;

    qbus_walk_children(sysbus_get_default(), collect_plugged, NULL, NULL, NULL, arr);
    n = arr->len;
    *out = (QImguiPlugged *)g_array_free(arr, FALSE);
    return n;
}

void qimgui_plugged_free(QImguiPlugged *list, int n)
{
    for (int i = 0; i < n; i++) {
        g_free(list[i].path);
        g_free(list[i].label);
        g_free(list[i].model);
        g_free(list[i].file);
    }
    g_free(list);
}

/* an id nothing else has yet: imgui-usb0, imgui-usb1, ... */
static char *fresh_id(const char *stem)
{
    for (int i = 0;; i++) {
        char *id = g_strdup_printf("imgui-%s%d", stem, i);
        if (!object_resolve_path_component(machine_get_container("peripheral"), id) &&
            !blk_by_name(id)) {
            return id;
        }
        g_free(id);
    }
}

/* QemuOpts values double their commas */
static void opt_append(GString *s, const char *key, const char *val)
{
    g_string_append_printf(s, ",%s=", key);
    for (const char *p = val; *p; p++) {
        if (*p == ',') {
            g_string_append_c(s, ',');
        }
        g_string_append_c(s, *p);
    }
}

static char *device_add(const char *driver, const char *id, const char *bus,
                        const char *drive, bool removable)
{
    QDict *qd = qdict_new();
    QObject *ret = NULL;
    Error *err = NULL;

    qdict_put_str(qd, "driver", driver);
    qdict_put_str(qd, "id", id);
    if (bus) {
        qdict_put_str(qd, "bus", bus);
    }
    if (drive) {
        qdict_put_str(qd, "drive", drive);
    }
    if (removable) {
        qdict_put_bool(qd, "removable", true);
    }
    qmp_device_add(qd, &ret, &err);
    qobject_unref(qd);
    qobject_unref(ret);
    return take_error(err);
}

char *qimgui_hotplug(int what, const char *bus, const char *path,
                     bool read_only, char **id_out)
{
    const char *driver = what == QIMGUI_PLUG_USB_STORAGE ? "usb-storage" :
                         what == QIMGUI_PLUG_SCSI_CD ? "scsi-cd" : "scsi-hd";
    bool cd = what == QIMGUI_PLUG_SCSI_CD;
    g_autofree char *id = fresh_id(what == QIMGUI_PLUG_USB_STORAGE ? "usb" :
                                   cd ? "cd" : "sd");
    g_autofree char *drv_id = g_strdup_printf("%s-drive", id);
    GString *o = g_string_new("if=none");
    QemuOpts *opts;
    DriveInfo *dinfo;
    Error *err = NULL;
    char *msg;

    if (!path && !cd) {
        g_string_free(o, TRUE);
        return g_strdup("no image to plug in");
    }
    opt_append(o, "id", drv_id);
    if (path) {
        opt_append(o, "file", path);
    }
    if (cd) {
        g_string_append(o, ",media=cdrom");
    }
    if (read_only || cd) {
        g_string_append(o, ",readonly=on");
    }
    opts = qemu_opts_parse(qemu_find_opts("drive"), o->str, false, &err);
    g_string_free(o, TRUE);
    if (!opts) {
        return take_error(err);
    }
    dinfo = drive_new(opts, IF_NONE, &err);
    if (!dinfo) {
        qemu_opts_del(opts);
        return err ? take_error(err) : g_strdup("the drive could not be made");
    }
    msg = device_add(driver, id, bus, drv_id,
                     what == QIMGUI_PLUG_USB_STORAGE);
    if (msg) {
        /* the drive is no use without its device */
        g_autofree char *cmd = g_strdup_printf("drive_del %s", drv_id);
        g_free(qimgui_hmp(cmd));
        return msg;
    }
    if (id_out) {
        *id_out = g_strdup(id);
    }
    return NULL;
}

char *qimgui_unplug(const char *path)
{
    Error *err = NULL;

    /* the guest is asked to let go; the drive goes with the device */
    qmp_device_del(path, &err);
    return take_error(err);
}

/* ------------------------------------------------------------------ */
/* The human monitor                                                  */

char *qimgui_hmp(const char *cmdline)
{
    Error *err = NULL;
    char *out = qmp_human_monitor_command(cmdline, false, 0, &err);

    if (err) {
        g_free(out);
        return take_error(err);
    }
    return out;
}

/* ------------------------------------------------------------------ */
/* QemuDisplay                                                        */

static void qimgui_early_init(DisplayOptions *o)
{
    assert(o->type == DISPLAY_TYPE_IMGUI);
    if (o->has_gl && o->gl != DISPLAY_GL_MODE_OFF) {
        warn_report("-display imgui: gl= is not supported yet, ignoring it");
    }
}

static void qimgui_display_init(DisplayState *ds, DisplayOptions *o)
{
    QImguiOptions uo = { 0 };
    DisplayImGui *io = &o->u.imgui;
    g_autofree char *cfg = NULL;
    g_autofree char *icon = NULL;
    int i;

    assert(o->type == DISPLAY_TYPE_IMGUI);
    dopts = o;

    uo.font_dir = io->font_dir;
    uo.scale = io->has_scale ? io->scale : 0;
    uo.grab_mod = QIMGUI_GRAB_LCTRL_LALT;
    if (io->has_grab_mod) {
        if (io->grab_mod == HOT_KEY_MOD_LSHIFT_LCTRL_LALT) {
            uo.grab_mod = QIMGUI_GRAB_LSHIFT_LCTRL_LALT;
        } else if (io->grab_mod == HOT_KEY_MOD_RCTRL) {
            uo.grab_mod = QIMGUI_GRAB_RCTRL;
        }
    }
    uo.show_menubar = !io->has_show_menubar || io->show_menubar;
    uo.full_screen = o->has_full_screen && o->full_screen;
    uo.show_cursor = o->has_show_cursor && o->show_cursor;
    cfg = g_build_filename(g_get_user_config_dir(), "qemu", NULL);
    uo.config_dir = cfg;
    icon = get_relocated_path(CONFIG_QEMU_ICONDIR "/hicolor/32x32/apps/qemu.bmp");
    uo.icon_bmp = icon;

    for (i = 0; qemu_console_lookup_by_index(i); i++) {
        /* count them */
    }
    ncons = i;
    if (ncons == 0) {
        return;
    }

    if (!qimgui_ui_init(&uo)) {
        error_report("-display imgui: could not open the window");
        exit(1);
    }

    cons = g_new0(QImguiCon, ncons);
    for (i = 0; i < ncons; i++) {
        QemuConsole *con = qemu_console_lookup_by_index(i);

        cons[i].idx = i;
        cons[i].shown = (i == 0);
        cons[i].kbd = qkbd_state_init(con);
        cons[i].dcl.update_interval = QIMGUI_REFRESH_MS;
        qemu_console_register_listener(con, &cons[i].dcl, &qimgui_dcl_ops);
    }

    /* the main thread is the UI's; QEMU's main loop gets a thread */
    qemu_main = qimgui_main;
}

static void qimgui_cleanup(void)
{
    /* QEMU is on its way out (exit() follows on this thread), and the UI
     * thread may be in a frame: keep the listeners and consoles it reads,
     * only save the settings */
    if (cons) {
        qimgui_ui_cleanup();
    }
}

static QemuDisplay qemu_display_imgui = {
    .type       = DISPLAY_TYPE_IMGUI,
    .early_init = qimgui_early_init,
    .init       = qimgui_display_init,
    .cleanup    = qimgui_cleanup,
};

static void register_imgui(void)
{
    qemu_display_register(&qemu_display_imgui);
}

type_init(register_imgui);
