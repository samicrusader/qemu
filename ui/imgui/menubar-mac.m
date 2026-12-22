/*
 * QEMU Dear ImGui frontend: the menus in the macOS menu bar
 *
 * The top-level menus go in after the application menu SDL makes, and
 * each is filled in afresh as it opens (menuNeedsUpdate:), from the same
 * code that draws the ImGui menu bar (menubar.cc reads it).  A pick goes
 * back through activate and is acted on in the next frame.
 *
 * Shortcuts are shown but never taken as key equivalents: the frontend
 * has its own hotkeys, and AppKit eating the key of a ctrl+alt chord
 * would leave it a bare ctrl+alt, which lets the mouse go.
 *
 * The application menu's About and Settings... open the frontend's own
 * panels while ours are in (SDL's would show the system's About panel for
 * a bare executable, a folder icon, and nothing at all).
 *
 * SDL's Window menu is titled "window" while ours are in, to match, and
 * goes just before help, where a Mac app has it; it is still the
 * application's Windows menu, so macOS fills it in as before.
 *
 * Everything here runs on the main thread, the UI's.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#import <AppKit/AppKit.h>

#include "menubar-mac.h"

#if __has_feature(objc_arc)
#error "written for manual retain/release, like ui/cocoa.m"
#endif

@interface QImguiMenuBridge : NSObject <NSMenuDelegate>
{
@public
    QImguiMacMenuOps ops;
    void *opaque;
    NSMutableArray *tops;       /* our NSMenuItems in the main menu    */
    NSMenuItem *sdl_view;       /* SDL's "View" menu, while ours is in */
    NSInteger sdl_view_at;
    NSMenuItem *window_item;    /* SDL's Window menu, retitled         */
    NSString *window_title;     /* what it was                         */
    NSInteger window_at;        /* and where                           */
    NSMenuItem *about_item;     /* SDL's application menu items, and  */
    NSMenuItem *settings_item;  /* what they did before                */
    id about_target, settings_target;
    SEL about_action, settings_action;
}
- (void)picked:(NSMenuItem *)item;
- (void)appAbout:(id)sender;
- (void)appSettings:(id)sender;
@end

static QImguiMenuBridge *g_bridge;

@implementation QImguiMenuBridge

- (void)dealloc
{
    [about_item release];
    [settings_item release];
    [tops release];
    [sdl_view release];
    [window_item release];
    [window_title release];
    [super dealloc];
}

- (void)menuNeedsUpdate:(NSMenu *)menu
{
    NSUInteger i = 0;

    for (NSMenuItem *t in tops) {
        if (t.submenu == menu) {
            [menu removeAllItems];
            ops.populate(opaque, (int)i, menu);
            return;
        }
        i++;
    }
    /* a submenu: it was filled in with its top-level menu */
}

- (BOOL)menuHasKeyEquivalent:(NSMenu *)menu forEvent:(NSEvent *)event
                      target:(id *)target action:(SEL *)action
{
    return NO;
}

- (void)picked:(NSMenuItem *)item
{
    ops.activate(opaque, (int)item.tag);
}

- (void)appAbout:(id)sender
{
    if (ops.about) {
        ops.about(opaque);
    }
}

- (void)appSettings:(id)sender
{
    if (ops.settings) {
        ops.settings(opaque);
    }
}

@end

static NSString *str(const char *s)
{
    NSString *r = s ? [NSString stringWithUTF8String:s] : nil;
    return r ? r : @"";
}

static NSMenu *new_menu(NSString *title)
{
    NSMenu *m = [[[NSMenu alloc] initWithTitle:title] autorelease];

    m.autoenablesItems = NO;
    m.delegate = g_bridge;      /* for menuHasKeyEquivalent: too */
    return m;
}

/* the application's Windows menu: SDL makes one and names it so */
static NSMenuItem *find_window_menu(NSMenu *main)
{
    for (NSInteger i = 0; i < main.numberOfItems; i++) {
        NSMenuItem *it = [main itemAtIndex:i];
        if (it.submenu && it.submenu == NSApp.windowsMenu) {
            return it;
        }
    }
    return nil;
}

static void retitle(NSMenuItem *it, NSString *title)
{
    it.title = title;
    it.submenu.title = title;   /* what the menu bar shows */
}

/* SDL's View menu holds only Toggle Full Screen, which goes round the
 * frontend's own full screen; ours has that */
static NSInteger find_sdl_view(NSMenu *main)
{
    for (NSInteger i = 0; i < main.numberOfItems; i++) {
        NSMenu *sub = [main itemAtIndex:i].submenu;
        if (!sub || sub.numberOfItems != 1) {
            continue;
        }
        if ([sub itemAtIndex:0].action == @selector(toggleFullScreen:)) {
            return i;
        }
    }
    return -1;
}

bool qimgui_mac_menubar_install(const char *const *titles, int n,
                                int help_index, const QImguiMacMenuOps *ops,
                                void *opaque)
{
    if (![NSThread isMainThread]) {
        return false;
    }
    @autoreleasepool {
        NSMenu *main = NSApp.mainMenu;
        if (!main) {
            return false;
        }
        qimgui_mac_menubar_remove();

        g_bridge = [[QImguiMenuBridge alloc] init];
        g_bridge->ops = *ops;
        g_bridge->opaque = opaque;
        g_bridge->tops = [[NSMutableArray alloc] init];
        g_bridge->sdl_view_at = find_sdl_view(main);
        if (g_bridge->sdl_view_at >= 0) {
            g_bridge->sdl_view = [[main itemAtIndex:g_bridge->sdl_view_at] retain];
            [main removeItem:g_bridge->sdl_view];
        }

        NSMenuItem *win = find_window_menu(main);
        if (win) {
            g_bridge->window_item = [win retain];
            g_bridge->window_title = [win.submenu.title copy];
            g_bridge->window_at = [main indexOfItem:win];
            retitle(win, @"window");
        }

        /* after the application menu, before SDL's Window menu */
        NSInteger at = main.numberOfItems > 0 ? 1 : 0;
        for (int i = 0; i < n; i++) {
            NSString *t = str(titles[i]);
            NSMenuItem *it = [[[NSMenuItem alloc] initWithTitle:t action:NULL
                                                  keyEquivalent:@""] autorelease];
            NSMenu *m = new_menu(t);
            it.submenu = m;
            [main insertItem:it atIndex:at + i];
            [g_bridge->tops addObject:it];
            if (i == help_index) {
                NSApp.helpMenu = m;     /* it gets the search field */
            }
        }
        if (win && help_index >= 0 && help_index < n) {
            [main removeItem:win];
            [main insertItem:win
                     atIndex:[main indexOfItem:g_bridge->tops[help_index]]];
        }

        /* the application menu: About, and Settings... (SDL's has no
         * action, so it is greyed out; ⌘, is the Mac's own for it) */
        NSMenu *app = main.numberOfItems ? [main itemAtIndex:0].submenu : nil;
        for (NSMenuItem *it in app.itemArray) {
            if (!g_bridge->about_item &&
                it.action == @selector(orderFrontStandardAboutPanel:)) {
                g_bridge->about_item = [it retain];
                g_bridge->about_target = it.target;
                g_bridge->about_action = it.action;
                it.target = g_bridge;
                it.action = @selector(appAbout:);
            } else if (!g_bridge->settings_item &&
                       [it.keyEquivalent isEqualToString:@","]) {
                g_bridge->settings_item = [it retain];
                g_bridge->settings_target = it.target;
                g_bridge->settings_action = it.action;
                it.target = g_bridge;
                it.action = @selector(appSettings:);
                it.enabled = YES;
            }
        }
    }
    return true;
}

void qimgui_mac_menubar_remove(void)
{
    if (!g_bridge) {
        return;
    }
    @autoreleasepool {
        NSMenu *main = NSApp.mainMenu;
        for (NSMenuItem *it in g_bridge->tops) {
            if (NSApp.helpMenu == it.submenu) {
                NSApp.helpMenu = nil;
            }
            it.submenu.delegate = nil;
            if ([main indexOfItem:it] >= 0) {
                [main removeItem:it];
            }
        }
        /* SDL's menus back where they were, in the order they were in */
        NSMenuItem *win = g_bridge->window_item;
        if (win && [main indexOfItem:win] >= 0) {
            [main removeItem:win];
        }
        NSMenuItem *back[2] = { g_bridge->sdl_view, win };
        NSInteger at[2] = { g_bridge->sdl_view_at, g_bridge->window_at };
        if (back[0] && back[1] && at[1] < at[0]) {
            NSMenuItem *t = back[0]; back[0] = back[1]; back[1] = t;
            NSInteger ti = at[0]; at[0] = at[1]; at[1] = ti;
        }
        for (int k = 0; k < 2; k++) {
            if (back[k]) {
                [main insertItem:back[k]
                         atIndex:MAX(0, MIN(at[k], main.numberOfItems))];
            }
        }
        if (win && g_bridge->window_title) {
            retitle(win, g_bridge->window_title);
        }
        if (g_bridge->about_item) {
            g_bridge->about_item.target = g_bridge->about_target;
            g_bridge->about_item.action = g_bridge->about_action;
        }
        if (g_bridge->settings_item) {
            g_bridge->settings_item.target = g_bridge->settings_target;
            g_bridge->settings_item.action = g_bridge->settings_action;
        }
        [g_bridge release];
        g_bridge = nil;
    }
}

void *qimgui_mac_menu_submenu(void *menu, const char *title, bool enabled,
                              const char *tip)
{
    NSString *t = str(title);
    NSMenuItem *it = [[[NSMenuItem alloc] initWithTitle:t action:NULL
                                          keyEquivalent:@""] autorelease];
    NSMenu *sub = new_menu(t);

    it.submenu = sub;
    it.enabled = enabled;
    if (tip && *tip) {
        it.toolTip = str(tip);
    }
    [(NSMenu *)menu addItem:it];
    return sub;
}

void qimgui_mac_menu_item(void *menu, const char *title, const char *key,
                          unsigned mods, bool checked, bool enabled,
                          const char *tip, int action)
{
    NSMenuItem *it = [[[NSMenuItem alloc]
                          initWithTitle:str(title)
                                 action:action >= 0 ? @selector(picked:) : NULL
                          keyEquivalent:@""] autorelease];

    if (action >= 0) {
        it.target = g_bridge;
        it.tag = action;
    }
    if (key && *key) {
        NSEventModifierFlags m = 0;
        if (mods & QIMGUI_MAC_MOD_CTRL) {
            m |= NSEventModifierFlagControl;
        }
        if (mods & QIMGUI_MAC_MOD_ALT) {
            m |= NSEventModifierFlagOption;
        }
        if (mods & QIMGUI_MAC_MOD_SHIFT) {
            m |= NSEventModifierFlagShift;
        }
        if (mods & QIMGUI_MAC_MOD_CMD) {
            m |= NSEventModifierFlagCommand;
        }
        it.keyEquivalent = [str(key) lowercaseString];
        it.keyEquivalentModifierMask = m;
    }
    it.state = checked ? NSControlStateValueOn : NSControlStateValueOff;
    it.enabled = enabled;
    if (tip && *tip) {
        it.toolTip = str(tip);
    }
    [(NSMenu *)menu addItem:it];
}

void qimgui_mac_menu_separator(void *menu)
{
    [(NSMenu *)menu addItem:[NSMenuItem separatorItem]];
}
