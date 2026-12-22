/*
 * QEMU Dear ImGui frontend: the menus in the macOS menu bar (menubar-mac.m)
 *
 * The menus themselves are written once, in panels.cc; menubar.cc reads
 * them and fills the NSMenus in through these calls.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QIMGUI_MENUBAR_MAC_H
#define QIMGUI_MENUBAR_MAC_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    QIMGUI_MAC_MOD_CTRL  = 1,
    QIMGUI_MAC_MOD_ALT   = 2,       /* Option */
    QIMGUI_MAC_MOD_SHIFT = 4,
    QIMGUI_MAC_MOD_CMD   = 8,
};

typedef struct QImguiMacMenuOps {
    /* a top-level menu is about to open: fill it (it is empty) */
    void (*populate)(void *opaque, int top, void *menu);
    /* an item with an action was picked, after the menu has closed */
    void (*activate)(void *opaque, int action);
    /* the application menu's About and Settings... (SDL's, which would
     * show the system's About panel and nothing at all) */
    void (*about)(void *opaque);
    void (*settings)(void *opaque);
} QImguiMacMenuOps;

/*
 * Puts the top-level menus in after the application menu; help_index is
 * the one that gets the system's search field, or -1.  Main thread only.
 */
bool qimgui_mac_menubar_install(const char *const *titles, int n,
                                int help_index, const QImguiMacMenuOps *ops,
                                void *opaque);
void qimgui_mac_menubar_remove(void);

/* Inside populate: build into menu, or into a submenu one returns */
void *qimgui_mac_menu_submenu(void *menu, const char *title, bool enabled,
                              const char *tip);
/* action < 0: no action (an inert line); key is one character or NULL,
 * shown beside the item and never taken as a key equivalent */
void qimgui_mac_menu_item(void *menu, const char *title, const char *key,
                          unsigned mods, bool checked, bool enabled,
                          const char *tip, int action);
void qimgui_mac_menu_separator(void *menu);

#ifdef __cplusplus
}
#endif

#endif
