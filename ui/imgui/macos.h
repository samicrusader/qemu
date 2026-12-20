/*
 * QEMU Dear ImGui frontend: macOS window glue (macos.m)
 *
 * Positions are in SDL's coordinates: points, from the top left of the
 * primary screen, y down.  Windows are NSWindow pointers, as ImGui's SDL
 * backend keeps them in PlatformHandleRaw.  Main thread only.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QIMGUI_MACOS_H
#define QIMGUI_MACOS_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * While AppKit holds the main thread in a tracking loop of its own (a
 * menu that is open, a window being sized), call frame every 16 ms, as
 * the Windows build does from WM_TIMER in its move/size loop.  Once.
 */
void qimgui_mac_keep_drawing(void (*frame)(void));

/* the height of a window's title bar: SDL has no border sizes on macOS */
float qimgui_mac_title_height(void *window);

/* where a window's content is, as AppKit has it right now */
bool qimgui_mac_content_origin(void *window, float *x, float *y);

/*
 * Makes child a child window of parent, or stops it being one.  A child
 * stays above its parent and the window server moves it with the parent,
 * in the same step: what owned windows and snapped tool windows are on
 * Windows.  A hidden window is left alone until it is shown.
 */
void qimgui_mac_set_child(void *parent, void *child, bool attach);

/* a child's content origin from its parent's, if it is one of parent's */
bool qimgui_mac_child_offset(void *parent, void *child, float *dx, float *dy);

#ifdef __cplusplus
}
#endif

#endif
