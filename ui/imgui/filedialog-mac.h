/*
 * QEMU Dear ImGui frontend: the macOS file panels (filedialog-mac.m)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QIMGUI_FILEDIALOG_MAC_H
#define QIMGUI_FILEDIALOG_MAC_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QImguiMacPanel {
    void *window;               /* the NSWindow to hang the sheet on, or NULL */
    const char *title;
    const char *const *names;   /* filter names ...                      */
    const char *const *patterns;/* ... and their globs, "*.iso;*.img"     */
    int nfilters;
    const char *dir;            /* where it opens; NULL or "" for the last */
    const char *name;           /* NULL: an open panel; else save, as this */
    bool read_only;             /* open: the "Read-only" box starts ticked */
} QImguiMacPanel;

enum { QIMGUI_MAC_OK, QIMGUI_MAC_CANCELLED };

/* on the main thread, once the panel goes away; filter is the one picked */
typedef void (*QImguiMacDone)(void *opaque, int result, const char *path,
                              bool read_only, int filter);

/*
 * Puts the panel up and returns at once; false when it could not (not on
 * the main thread), and done is then never called.
 */
bool qimgui_mac_file_panel(const QImguiMacPanel *p, QImguiMacDone done,
                           void *opaque);

#ifdef __cplusplus
}
#endif

#endif
