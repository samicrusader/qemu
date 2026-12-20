/*
 * QEMU Dear ImGui frontend: macOS window glue
 *
 * Child windows stand in for two things the Windows build gets from
 * Win32: owned windows (panels, menus and tooltips stay above the main
 * window) and moving snapped tool windows from the main window's own move
 * messages.  On macOS the window server moves a window, not the app, so
 * anything the app moves after it trails by a frame; a child window is
 * moved with its parent, in the same step.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#import <AppKit/AppKit.h>

#include "macos.h"

#if __has_feature(objc_arc)
#error "written for manual retain/release, like ui/cocoa.m"
#endif

static void (*g_keep_frame)(void);

void qimgui_mac_keep_drawing(void (*frame)(void))
{
    static NSTimer *timer;

    if (timer || !frame) {
        return;
    }
    g_keep_frame = frame;
    /* a timer in this mode only fires while AppKit is tracking: an open
     * menu, a live resize, a control being dragged; the UI's own loop
     * draws the rest of the time */
    timer = [[NSTimer timerWithTimeInterval:0.016 repeats:YES
                                      block:^(NSTimer *t) {
        g_keep_frame();
    }] retain];
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSEventTrackingRunLoopMode];
}

static NSWindow *as_window(void *p)
{
    id o = (id)p;
    return [o isKindOfClass:[NSWindow class]] ? (NSWindow *)o : nil;
}

/* SDL's y: down from the top of the primary screen */
static CGFloat screen_top(void)
{
    NSArray *s = [NSScreen screens];
    return s.count ? ((NSScreen *)s[0]).frame.size.height : 0;
}

float qimgui_mac_title_height(void *window)
{
    NSWindow *w = as_window(window);

    if (!w) {
        return 0;
    }
    NSRect f = w.frame;
    return (float)(NSMaxY(f) - NSMaxY([w contentRectForFrameRect:f]));
}

bool qimgui_mac_content_origin(void *window, float *x, float *y)
{
    NSWindow *w = as_window(window);

    if (!w) {
        return false;
    }
    NSRect c = [w contentRectForFrameRect:w.frame];
    *x = (float)c.origin.x;
    *y = (float)(screen_top() - NSMaxY(c));
    return true;
}

void qimgui_mac_set_child(void *parent, void *child, bool attach)
{
    NSWindow *p = as_window(parent), *c = as_window(child);

    if (!p || !c || p == c) {
        return;
    }
    if (!attach) {
        if (c.parentWindow == p) {
            [p removeChildWindow:c];
        }
        return;
    }
    /* adding a child orders it in, so not one that is hidden */
    if (c.parentWindow == p || !c.visible || !p.visible) {
        return;
    }
    if (c.parentWindow) {
        [c.parentWindow removeChildWindow:c];
    }
    [p addChildWindow:c ordered:NSWindowAbove];
}

bool qimgui_mac_child_offset(void *parent, void *child, float *dx, float *dy)
{
    NSWindow *p = as_window(parent), *c = as_window(child);

    if (!p || !c || c.parentWindow != p) {
        return false;
    }
    NSRect pc = [p contentRectForFrameRect:p.frame];
    NSRect cc = [c contentRectForFrameRect:c.frame];
    *dx = (float)(cc.origin.x - pc.origin.x);
    *dy = (float)(NSMaxY(pc) - NSMaxY(cc));
    return true;
}
