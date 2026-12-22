/*
 * QEMU Dear ImGui display: the Metal renderer (macOS)
 *
 * See render-metal.h.  Built with ARC.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/QuartzCore.h>         /* CADisplayLink */

#include <SDL.h>
#include <SDL_metal.h>
#include <SDL_syswm.h>
#include <stdlib.h>
#include <string.h>

#include "imgui.h"
#include "imgui_impl_metal.h"
#include "render-metal.h"

static SDL_Window *g_win;
static NSWindow *g_nswin;
static id<MTLDevice> g_device;
static id<MTLCommandQueue> g_queue;
static SDL_MetalView g_view;
static CAMetalLayer *g_layer;
static MTLRenderPassDescriptor *g_pass;
static id<MTLTexture> g_offscreen;      /* the pass's target between frames */
static bool g_draw_main;                /* this frame draws the main window */

/* the display link (see render-metal.h): on the main run loop, default mode */
static void (*g_wake)(void);
static bool g_tick;

API_AVAILABLE(macos(14.0))
@interface QImguiPacer : NSObject
- (void)refreshed:(CADisplayLink *)link;
@end

@implementation QImguiPacer
- (void)refreshed:(CADisplayLink *)link
{
    if (!g_tick) {
        g_tick = true;
        g_wake();
    }
}
@end

static id g_pacer, g_link;

bool qimgui_metal_wanted(void)
{
    const char *r = getenv("QEMU_IMGUI_RENDERER");

    if (r && !strcmp(r, "gl")) {
        return false;
    }
    /* Metal is paced by a view's display link (qimgui_metal_pace), which is
     * macOS 14's; anything older draws with OpenGL instead */
    if (@available(macOS 14.0, *)) {
        @autoreleasepool {
            return MTLCreateSystemDefaultDevice() != nil;
        }
    }
    return false;
}

bool qimgui_metal_create(SDL_Window *win)
{
    @autoreleasepool {
        g_device = MTLCreateSystemDefaultDevice();
        if (!g_device) {
            return false;
        }
        g_view = SDL_Metal_CreateView(win);
        if (!g_view) {
            g_device = nil;
            return false;
        }
        g_win = win;
        SDL_SysWMinfo info;
        SDL_VERSION(&info.version);
        if (SDL_GetWindowWMInfo(win, &info) &&
            info.subsystem == SDL_SYSWM_COCOA) {
            g_nswin = info.info.cocoa.window;
        }
        g_layer = (__bridge CAMetalLayer *)SDL_Metal_GetLayer(g_view);
        g_layer.device = g_device;
        g_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        g_layer.framebufferOnly = YES;
        /* display sync stays on (the default): in a window the compositor
         * hands drawables back at the display's pace, and with it off they
         * came back so late that -nextDrawable waited most of each frame */
        g_queue = [g_device newCommandQueue];

        g_pass = [MTLRenderPassDescriptor new];
        g_pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        g_pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        g_pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                         width:1 height:1 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        g_offscreen = [g_device newTextureWithDescriptor:td];
        return g_queue && g_offscreen;
    }
}

const char *qimgui_metal_device_name(void)
{
    return g_device ? g_device.name.UTF8String : "";
}

/*
 * A panel or console in its own window: ImGui's Metal backend sizes the
 * drawable of a window that changes size by viewport->DpiScale, which the
 * SDL2 backend leaves at 1 on Apple (it scales by FramebufferScale there).
 * A window that resized after its first frame (the about panel, sizing
 * itself to its contents) so got a drawable at half its backing size, drew
 * at the full one into it, and showed its top-left quarter, magnified.
 */
static void set_window_size(ImGuiViewport *vp, ImVec2 size)
{
    void *h = vp->PlatformHandleRaw ? vp->PlatformHandleRaw : vp->PlatformHandle;
    NSWindow *win = (__bridge NSWindow *)h;
    CALayer *layer = win.contentView.layer;

    if ([layer isKindOfClass:[CAMetalLayer class]]) {
        CGFloat scale = win.backingScaleFactor;
        ((CAMetalLayer *)layer).drawableSize =
            CGSizeMake(size.x * scale, size.y * scale);
    }
}

bool qimgui_metal_imgui_init(void)
{
    if (!ImGui_ImplMetal_Init(g_device)) {
        return false;
    }
    ImGui::GetPlatformIO().Renderer_SetWindowSize = set_window_size;
    return true;
}

void qimgui_metal_new_frame(bool draw_main)
{
    /*
     * No drawable yet: this runs with the BQL held, while the interface is
     * built, and -nextDrawable can wait (for the compositor, or a second
     * for a window out of sight); waiting here stopped QEMU and every menu
     * with it. ImGui's backend only reads the target's pixel format now:
     * the offscreen texture has the drawable's. The drawable is taken in
     * qimgui_metal_render, after the BQL is let go.
     */
    g_draw_main = draw_main;
    @autoreleasepool {
        g_pass.colorAttachments[0].texture = g_offscreen;
        ImGui_ImplMetal_NewFrame(g_pass);
    }
}

void qimgui_metal_render(ImDrawData *draw_data)
{
    @autoreleasepool {
        int w = 0, h = 0;

        /* a window out of sight (behind others, on another Space) is not
         * drawn: -nextDrawable would wait a second for it, as ImGui's Metal
         * backend notes for the other windows */
        if (!g_draw_main || (g_nswin && g_nswin.visible &&
                             !(g_nswin.occlusionState & NSWindowOcclusionStateVisible))) {
            return;
        }
        SDL_Metal_GetDrawableSize(g_win, &w, &h);
        if (w <= 0 || h <= 0) {
            return;
        }
        /* only on a change: setting it can throw away the layer's drawables */
        if (g_layer.drawableSize.width != w || g_layer.drawableSize.height != h) {
            g_layer.drawableSize = CGSizeMake(w, h);
        }
        id<CAMetalDrawable> drawable = [g_layer nextDrawable];
        if (!drawable) {
            return;
        }
        g_pass.colorAttachments[0].texture = drawable.texture;
        id<MTLCommandBuffer> cmd = [g_queue commandBuffer];
        id<MTLRenderCommandEncoder> enc =
            [cmd renderCommandEncoderWithDescriptor:g_pass];

        ImGui_ImplMetal_RenderDrawData(draw_data, cmd, enc);
        [enc endEncoding];
        [cmd presentDrawable:drawable];
        [cmd commit];
        /* let go of the drawable's texture now, not when the next frame
         * replaces it: a held drawable is one the layer can't hand out */
        g_pass.colorAttachments[0].texture = g_offscreen;
    }
}

bool qimgui_metal_pace(void (*wake)(void))
{
    const char *e = getenv("QEMU_IMGUI_PACE");

    if (!wake || !g_view || (e && !strcmp(e, "0"))) {
        return false;
    }
    /* always true here (qimgui_metal_wanted), but the compiler wants it */
    if (@available(macOS 14.0, *)) {
        @autoreleasepool {
            NSView *view = (__bridge NSView *)g_view;
            QImguiPacer *pacer = [QImguiPacer new];
            /* a view's link follows its window from display to display */
            CADisplayLink *link = [view displayLinkWithTarget:pacer
                                                     selector:@selector(refreshed:)];
            if (!link) {
                return false;
            }
            g_wake = wake;
            [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSDefaultRunLoopMode];
            g_pacer = pacer;
            g_link = link;
            return true;
        }
    }
    return false;
}

bool qimgui_metal_tick(void)
{
    bool t = g_tick;

    g_tick = false;
    return t;
}

uintptr_t qimgui_metal_texture(uintptr_t old, int w, int h, bool bgra,
                               bool opaque)
{
    @autoreleasepool {
        if (old) {
            CFRelease((CFTypeRef)(void *)old);
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:(bgra ? MTLPixelFormatBGRA8Unorm
                                                     : MTLPixelFormatRGBA8Unorm)
                                         width:w height:h mipmapped:NO];
        /* the default storage (managed), which -replaceRegion: writes */
        td.usage = MTLTextureUsageShaderRead;
        if (opaque) {
            if (@available(macOS 10.15, *)) {
                td.swizzle = MTLTextureSwizzleChannelsMake(
                    MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                    MTLTextureSwizzleBlue, MTLTextureSwizzleOne);
            }
        }
        id<MTLTexture> t = [g_device newTextureWithDescriptor:td];
        return t ? (uintptr_t)CFBridgingRetain(t) : 0;
    }
}

void qimgui_metal_texture_update(uintptr_t tex, int x, int y, int w, int h,
                                 const void *pixels, int stride)
{
    id<MTLTexture> t = (__bridge id<MTLTexture>)(void *)tex;

    if (!t || w <= 0 || h <= 0) {
        return;
    }
    [t replaceRegion:MTLRegionMake2D(x, y, w, h)
         mipmapLevel:0
           withBytes:(const uint8_t *)pixels + (size_t)y * stride + (size_t)x * 4
         bytesPerRow:stride];
}
