/*
 * QEMU Dear ImGui frontend: NSOpenPanel and NSSavePanel for filedialog.cc
 *
 * The panel is a sheet on the main window: modal to the window, not to
 * the process.  The UI has the main thread and keeps drawing behind it,
 * and QEMU's main loop has a thread of its own, so the machine runs on
 * while it is up.  Everything here is on the main thread.
 *
 * The filters become a format pop-up, since the panels have no list of
 * their own, and an open panel gets a "Read-only" box beside it, as the
 * Windows dialog does.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "filedialog-mac.h"

#if __has_feature(objc_arc)
#error "written for manual retain/release, like ui/cocoa.m"
#endif

/* "*.iso;*.img" -> its types; an empty array is any file ("*", "*.*") */
static NSArray *types_for(NSString *patterns, NSString **first_ext)
{
    NSMutableArray *t = [NSMutableArray array];

    *first_ext = nil;
    for (NSString *g in [patterns componentsSeparatedByString:@";"]) {
        g = [g stringByTrimmingCharactersInSet:
                   [NSCharacterSet whitespaceCharacterSet]];
        if ([g isEqualToString:@"*"] || [g isEqualToString:@"*.*"]) {
            return @[];
        }
        if ([g hasPrefix:@"*."]) {
            g = [g substringFromIndex:2];
        }
        if (g.length == 0) {
            continue;
        }
        if (!*first_ext) {
            *first_ext = g;
        }
        UTType *u = [UTType typeWithFilenameExtension:g];
        if (u && ![t containsObject:u]) {
            [t addObject:u];
        }
    }
    return t;
}

/* "Floppy disk images (*.img;*.ima)" -> "Floppy disk images" */
static NSString *filter_label(NSString *s)
{
    NSRange r = [s rangeOfString:@" (*"];

    if (r.location != NSNotFound && [s hasSuffix:@")"]) {
        return [s substringToIndex:r.location];
    }
    return s;
}

@interface QImguiPanel : NSObject
{
@public
    NSSavePanel *panel;         /* an NSOpenPanel for open             */
    NSArray *types;             /* per filter: NSArray of UTType        */
    NSArray *exts;              /* per filter: its first extension, or @"" */
    NSPopUpButton *popup;       /* owned by the accessory view         */
    NSButton *read_only;        /* likewise; open panels only          */
    BOOL save;
    QImguiMacDone done;
    void *opaque;
}
- (void)filterChanged:(id)sender;
- (void)applyFilter:(NSInteger)i;
@end

@implementation QImguiPanel

- (void)dealloc
{
    [panel release];
    [types release];
    [exts release];
    [super dealloc];
}

- (void)filterChanged:(id)sender
{
    [self applyFilter:[popup indexOfSelectedItem]];
}

- (void)applyFilter:(NSInteger)i
{
    if (i < 0 || i >= (NSInteger)types.count) {
        return;
    }
    panel.allowedContentTypes = types[i];
    if (save && [exts[i] length]) {
        /* the name follows the format, as the Windows dialog's does */
        NSString *n = panel.nameFieldStringValue;
        panel.nameFieldStringValue =
            [[n stringByDeletingPathExtension]
                stringByAppendingPathExtension:exts[i]];
    }
}

- (NSView *)accessoryWithNames:(NSArray *)names readOnly:(BOOL)ro
{
    NSMutableArray *views = [NSMutableArray array];

    if (names.count > 1) {
        NSTextField *label = [NSTextField labelWithString:@"Format:"];
        popup = [[[NSPopUpButton alloc] initWithFrame:NSZeroRect
                                            pullsDown:NO] autorelease];
        [popup addItemsWithTitles:names];
        popup.target = self;
        popup.action = @selector(filterChanged:);
        [views addObject:label];
        [views addObject:popup];
    }
    if (!save) {
        read_only = [NSButton checkboxWithTitle:@"Read-only"
                                         target:nil action:nil];
        read_only.state = ro ? NSControlStateValueOn : NSControlStateValueOff;
        [views addObject:read_only];
    }
    if (!views.count) {
        return nil;
    }

    NSStackView *row = [NSStackView stackViewWithViews:views];
    row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    row.spacing = 8;
    row.edgeInsets = NSEdgeInsetsMake(8, 12, 8, 12);
    if (popup && read_only) {
        [row setCustomSpacing:20 afterView:popup];
    }
    [row setFrameSize:row.fittingSize];
    return row;
}

@end

bool qimgui_mac_file_panel(const QImguiMacPanel *p, QImguiMacDone done,
                           void *opaque)
{
    if (![NSThread isMainThread]) {
        return false;
    }

    @autoreleasepool {
        QImguiPanel *h = [[QImguiPanel alloc] init];   /* the handler frees it */
        NSMutableArray *names = [NSMutableArray array];
        NSMutableArray *types = [NSMutableArray array];
        NSMutableArray *exts = [NSMutableArray array];

        h->save = p->name != NULL;
        h->done = done;
        h->opaque = opaque;

        for (int i = 0; i < p->nfilters; i++) {
            NSString *ext = nil;
            NSString *pat = [NSString stringWithUTF8String:p->patterns[i]];
            [types addObject:types_for(pat ? pat : @"*", &ext)];
            [exts addObject:ext ? ext : @""];
            [names addObject:filter_label(
                [NSString stringWithUTF8String:p->names[i]] ?: @"")];
        }
        h->types = [types retain];
        h->exts = [exts retain];

        if (h->save) {
            NSSavePanel *s = [NSSavePanel savePanel];
            s.nameFieldStringValue = [NSString stringWithUTF8String:p->name] ?: @"";
            s.canCreateDirectories = YES;
            s.extensionHidden = NO;
            s.canSelectHiddenExtension = NO;
            s.allowsOtherFileTypes = NO;
            h->panel = [s retain];
        } else {
            NSOpenPanel *o = [NSOpenPanel openPanel];
            o.canChooseFiles = YES;
            o.canChooseDirectories = NO;
            o.allowsMultipleSelection = NO;
            o.resolvesAliases = YES;
            o.prompt = @"Insert";
            h->panel = [o retain];
        }

        NSString *title = p->title ? [NSString stringWithUTF8String:p->title] : nil;
        if (title) {
            /* a sheet shows the message, not the title */
            h->panel.title = title;
            h->panel.message = title;
        }
        if (p->dir && *p->dir) {
            h->panel.directoryURL =
                [NSURL fileURLWithPath:[NSString stringWithUTF8String:p->dir]
                           isDirectory:YES];
        }

        NSView *acc = [h accessoryWithNames:names readOnly:p->read_only];
        if (acc) {
            h->panel.accessoryView = acc;
            if (!h->save) {
                ((NSOpenPanel *)h->panel).accessoryViewDisclosed = YES;
            }
        }
        [h applyFilter:0];

        void (^handler)(NSModalResponse) = ^(NSModalResponse r) {
            NSURL *url = h->save ? h->panel.URL
                                 : ((NSOpenPanel *)h->panel).URLs.firstObject;
            bool ok = r == NSModalResponseOK && url.fileURL;
            bool ro = h->read_only &&
                      h->read_only.state == NSControlStateValueOn;
            int filter = h->popup ? (int)[h->popup indexOfSelectedItem] : 0;

            h->done(h->opaque, ok ? QIMGUI_MAC_OK : QIMGUI_MAC_CANCELLED,
                    ok ? url.fileSystemRepresentation : "", ro,
                    filter < 0 ? 0 : filter);
            [h release];
        };

        NSWindow *w = (NSWindow *)p->window;
        if (w && [w isKindOfClass:[NSWindow class]] && !w.attachedSheet &&
            w.visible) {
            [h->panel beginSheetModalForWindow:w completionHandler:handler];
        } else {
            [h->panel beginWithCompletionHandler:handler];
        }
    }
    return true;
}
