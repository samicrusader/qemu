/*
 * QEMU Dear ImGui display: the plain-C boundary between QEMU and the UI
 *
 * The C++ half of the frontend (frontend.cc, panels.cc, ...) never
 * includes a QEMU header: QEMU's headers are not C++-clean.  Everything
 * it needs from QEMU goes through the functions declared here, which
 * qemu-bridge.c implements.  Everything QEMU needs from the UI goes
 * through the qimgui_ui_*() functions at the bottom, which the C++ side
 * implements.
 *
 * The UI runs on the process's main thread, in a loop of its own
 * (qimgui_ui_run); QEMU's main loop runs on a thread of its own, as it
 * does for the Cocoa display.  So a window being dragged or sized, which
 * holds the UI thread in the OS's own loop, never holds up the guest.
 * Every qimgui_* call into QEMU below must be made with the BQL held:
 * qimgui_lock() / qimgui_unlock().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef UI_IMGUI_QIMGUI_H
#define UI_IMGUI_QIMGUI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Options (from -display imgui,...)                                  */

enum {
    QIMGUI_GRAB_LCTRL_LALT,
    QIMGUI_GRAB_LSHIFT_LCTRL_LALT,
    QIMGUI_GRAB_RCTRL,
};

typedef struct QImguiOptions {
    const char *font_dir;       /* NULL: search the usual places      */
    double scale;               /* 0: from the window's DPI           */
    int grab_mod;               /* QIMGUI_GRAB_*                       */
    bool full_screen;
    bool show_menubar;
    bool show_cursor;
    const char *exe_dir;        /* directory of the running executable */
    const char *config_dir;     /* where settings are kept             */
    const char *icon_bmp;       /* window icon (BMP), may be NULL      */
} QImguiOptions;

void qimgui_free(void *p);

/* ------------------------------------------------------------------ */
/* Consoles                                                           */

typedef struct QImguiFrame {
    int width, height;          /* 0 x 0 when there is no surface      */
    int stride;                 /* bytes per row                       */
    const void *pixels;
    bool bgra;                  /* byte order B,G,R,X; else R,G,B,X    */
    uint32_t generation;        /* changes whenever the surface does   */
    /* region changed since the last take; dirty_w == 0: nothing       */
    int dirty_x, dirty_y, dirty_w, dirty_h;
} QImguiFrame;

typedef struct QImguiCursor {
    const uint32_t *pixels;     /* ARGB32, width * height; NULL: none  */
    int width, height, hot_x, hot_y;
    uint32_t generation;
    bool visible;               /* the guest has the pointer switched on */
    int x, y;                   /* the guest's pointer position          */
} QImguiCursor;

int qimgui_console_count(void);
char *qimgui_console_label(int idx);            /* free with qimgui_free */
bool qimgui_console_is_graphic(int idx);
bool qimgui_console_take_frame(int idx, QImguiFrame *f);
bool qimgui_console_cursor(int idx, QImguiCursor *c);
/* Shown consoles get qemu_console_hw_update() on every refresh.       */
void qimgui_console_set_shown(int idx, bool shown);
/* Tell the guest how big its window is (virtio-gpu and friends).     */
void qimgui_console_set_ui_size(int idx, int width, int height);
uint64_t qimgui_console_updates(int idx);       /* dpy_gfx_update calls */
/* What a console shows now, as packed 8-bit R,G,B rows (qimgui_free);
 * NULL when it shows nothing. */
uint8_t *qimgui_console_snapshot(int idx, int *width, int *height);
/* Refresh interval of the listener that drives the UI.               */
void qimgui_set_refresh_ms(int ms);

/* ------------------------------------------------------------------ */
/* Input                                                              */

enum {
    QIMGUI_BTN_LEFT,
    QIMGUI_BTN_MIDDLE,
    QIMGUI_BTN_RIGHT,
    QIMGUI_BTN_SIDE,
    QIMGUI_BTN_EXTRA,
    QIMGUI_BTN_WHEEL_UP,
    QIMGUI_BTN_WHEEL_DOWN,
    QIMGUI_BTN_WHEEL_LEFT,
    QIMGUI_BTN_WHEEL_RIGHT,
};

void qimgui_key(int idx, int sdl_scancode, bool down);
void qimgui_text(int idx, const char *utf8);
void qimgui_release_keys(int idx);
bool qimgui_mouse_absolute(int idx);
void qimgui_mouse_abs(int idx, int x, int y);   /* surface pixels     */
void qimgui_mouse_rel(int idx, int dx, int dy);
void qimgui_mouse_button(int idx, int btn, bool down);
void qimgui_mouse_sync(void);

/* ------------------------------------------------------------------ */
/* The machine                                                        */

typedef struct QImguiMachine {
    const char *vm_name;        /* -name, or NULL                     */
    const char *machine;        /* machine type name                  */
    const char *machine_desc;
    const char *accel;          /* "tcg", "whpx", "kvm", ...          */
    const char *qemu_version;
    int cpus;
    uint64_t ram_bytes;
} QImguiMachine;

void qimgui_machine_info(QImguiMachine *m);
bool qimgui_vm_running(void);
const char *qimgui_vm_state(void);              /* RunState as a word */
void qimgui_vm_set_paused(bool paused);
void qimgui_vm_reset(void);
void qimgui_vm_powerdown(void);
bool qimgui_window_close_allowed(void);
/* whether this thread holds the BQL, as it does in a frame */
bool qimgui_have_lock(void);
void qimgui_vm_quit(void);
/* Total read and write requests across every block backend.          */
void qimgui_block_ops(uint64_t *rd, uint64_t *wr);

/* ------------------------------------------------------------------ */
/* Removable media                                                    */

typedef struct QImguiMedia {
    char *label;                /* BlockBackend name or qdev id        */
    char *device;               /* target for change/eject, may be NULL */
    char *id;                   /* qdev id when there is no device name */
    char *file;                 /* inserted image, or NULL             */
    char *model;                /* the drive's type: floppy, ide-cd... */
    bool inserted;
    bool locked;
    bool tray_open;
    bool read_only;
} QImguiMedia;

int qimgui_media_list(QImguiMedia **out);
void qimgui_media_free(QImguiMedia *list, int n);
/* These return NULL on success, else an error message (qimgui_free). */
char *qimgui_media_change(const char *device, const char *id,
                          const char *path, bool read_only);
char *qimgui_media_eject(const char *device, const char *id);

/* Hotplug: drives that come and go with a device_add, on whatever USB and
 * SCSI buses the machine was started with.  Controllers are not hotplugged:
 * they belong in the machine's configuration. */
enum { QIMGUI_BUS_USB, QIMGUI_BUS_SCSI };
enum { QIMGUI_PLUG_USB_STORAGE, QIMGUI_PLUG_SCSI_HD, QIMGUI_PLUG_SCSI_CD };

typedef struct QImguiBus {
    int kind;
    char *name;                 /* the bus= to give device_add          */
    char *owner;                /* the controller's type name           */
} QImguiBus;

typedef struct QImguiPlugged {
    char *path;                 /* QOM path, for device_del             */
    char *label;                /* its id, or the last part of the path */
    char *model;                /* usb-storage, scsi-hd, scsi-cd        */
    char *file;                 /* the image, or NULL                   */
} QImguiPlugged;

int qimgui_buses(QImguiBus **out);
void qimgui_buses_free(QImguiBus *list, int n);
int qimgui_plugged(QImguiPlugged **out);
void qimgui_plugged_free(QImguiPlugged *list, int n);
/* These return NULL on success, else an error message (qimgui_free).
 * path may be NULL for an empty SCSI CD drive. */
char *qimgui_hotplug(int what, const char *bus, const char *path,
                     bool read_only, char **id_out);
char *qimgui_unplug(const char *path);

/* ------------------------------------------------------------------ */
/* Devices for the status bar                                         */

enum {
    QIMGUI_DEV_DISK,            /* a fixed disk                       */
    QIMGUI_DEV_REMOVABLE,       /* floppy, USB stick, SD card         */
    QIMGUI_DEV_DISC,            /* CD/DVD                             */
    QIMGUI_DEV_NET,
    QIMGUI_DEV_SOUND,
};

typedef struct QImguiDevice {
    int kind;
    char *label;                /* ide1-cd0, floppy0, net0, AC97, ... */
    char *model;                /* ide-cd, e1000, user (backend), ... */
    char *device, *id;          /* block: the change/eject target     */
    char *file;                 /* block: the image; net: its backend */
    bool present;               /* a medium is in; the link is up     */
    bool locked, read_only;
    uint64_t act_a, act_b;      /* reads and writes; packets in, out  */
    uint64_t bytes_a, bytes_b;  /* block: bytes read and written      */
} QImguiDevice;

int qimgui_devices(QImguiDevice **out);
void qimgui_devices_free(QImguiDevice *list, int n);
char *qimgui_net_set_link(const char *name, bool up);

/* Typing text into the guest, a key at a time, delay_ms apart (US key
 * layout).  Returns how many characters have no key and are left out. */
int qimgui_type_text(const char *utf8, int delay_ms);
void qimgui_type_stop(void);
int qimgui_type_pending(void);                  /* characters still to go */

/* Snapshots of the whole machine, kept on its fixed writable disks;
 * removable drives are left out of them.  *why_not says why there can be
 * none (qimgui_free), else it is NULL. */
typedef struct QImguiSnapshot {
    char *name;
    int64_t date_sec;
    uint64_t vm_size;
} QImguiSnapshot;
int qimgui_snapshots(QImguiSnapshot **out, char **why_not);
void qimgui_snapshots_free(QImguiSnapshot *list, int n);
/* NULL on success, else an error message (qimgui_free) */
/* *skipped: the removable drives with something writable in them that
 * the snapshot leaves out (qimgui_free), or NULL */
char *qimgui_snapshot_save(const char *name, char **skipped);
/* the removable drives with something writable in them, which a snapshot
 * would leave out ("floppy0, usb0"); NULL when there are none */
char *qimgui_snapshot_left_out(void);
char *qimgui_snapshot_load(const char *name);
char *qimgui_snapshot_delete(const char *name);

/* the board's NVRAM drives (EEPROM, CMOS, flash), one "device: file" a line;
 * NULL when there are none (qimgui_free) */
char *qimgui_nvram_files(void);

/*
 * The display's own POST card on the machine's ISA bus (on with the
 * setting); returns whether it is in.  present: any post-card at all,
 * the display's or the user's.
 */
bool qimgui_post_card_set(bool on);
bool qimgui_post_card_present(void);

/* the last POST code a post-card saw; false before the first */
bool qimgui_post_code(uint8_t *code);

/* the POST codes seen lately (a run of one code is one entry), and resets */
typedef struct QImguiPost {
    int64_t when_ns;        /* QEMU_CLOCK_VIRTUAL at the first write */
    int64_t last_ns;        /* ... and the last of a run of repeats */
    int64_t base_ns;        /* the reset before it (0 = QEMU's start) */
    uint32_t count;         /* writes in a row */
    uint16_t port;
    uint8_t code;
    bool reset;             /* a machine reset, not a code */
} QImguiPost;
/* up to max entries, newest first; returns how many */
size_t qimgui_post_history(QImguiPost *out, size_t max);

enum { QIMGUI_LED_SCROLL = 1, QIMGUI_LED_NUM = 2, QIMGUI_LED_CAPS = 4 };
uint32_t qimgui_kbd_leds(void);
void qimgui_send_ctrl_alt_del(void);
/* press and release a chord named in sendkey's syntax, e.g. "ctrl-alt-f2";
 * false if a key name is unknown (nothing is sent then) */
bool qimgui_send_combo(const char *combo);
/* the guest's virtual clock and the host's real-time clock, in ns */
/*
 * Wall-clock ns the vCPUs have spent idle (summed), the host clock it is
 * measured against, and the vCPU count.
 */
void qimgui_cpu_idle(int64_t *idle_ns, int64_t *real_ns, int *ncpus);

/* ------------------------------------------------------------------ */
/* The human monitor                                                  */

/* Runs an HMP command line; returns its output (or the error).       */
char *qimgui_hmp(const char *cmdline);

/* ------------------------------------------------------------------ */
/* Implemented by the C++ side                                        */

bool qimgui_ui_init(const QImguiOptions *opts);
void qimgui_ui_run(void);       /* the UI's loop; never returns */
void qimgui_ui_cleanup(void);   /* at exit, on QEMU's thread */

/* the BQL, for the UI thread */
void qimgui_lock(void);
void qimgui_unlock(void);

#ifdef __cplusplus
}
#endif

#endif /* UI_IMGUI_QIMGUI_H */
