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
static id<CAMetalDrawable> g_drawable;  /* this frame's, or nil       */
static id<MTLTexture> g_offscreen;      /* NewFrame's target without one */

bool qimgui_metal_wanted(void)
{
    const char *r = getenv("QEMU_IMGUI_RENDERER");

    if (r && !strcmp(r, "gl")) {
        return false;
    }
    @autoreleasepool {
        return MTLCreateSystemDefaultDevice() != nil;
    }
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
        /* the UI paces its own frames, as with a GL swap interval of 0 */
        if (@available(macOS 10.13, *)) {
            g_layer.displaySyncEnabled = NO;
        }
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

bool qimgui_metal_imgui_init(void)
{
    return ImGui_ImplMetal_Init(g_device);
}

void qimgui_metal_new_frame(bool draw_main)
{
    @autoreleasepool {
        g_drawable = nil;
        /* -nextDrawable waits a second for a window that is out of sight
         * (behind others, on another Space); as ImGui's Metal backend
         * does for the other windows, skip those */
        if (draw_main && g_nswin &&
            !(g_nswin.occlusionState & NSWindowOcclusionStateVisible) &&
            g_nswin.visible) {
            draw_main = false;
        }
        if (draw_main) {
            int w = 0, h = 0;

            SDL_Metal_GetDrawableSize(g_win, &w, &h);
            if (w > 0 && h > 0) {
                g_layer.drawableSize = CGSizeMake(w, h);
                g_drawable = [g_layer nextDrawable];
            }
        }
        /* the backend only reads the target's pixel format here */
        g_pass.colorAttachments[0].texture =
            g_drawable ? g_drawable.texture : g_offscreen;
        ImGui_ImplMetal_NewFrame(g_pass);
    }
}

void qimgui_metal_render(ImDrawData *draw_data)
{
    @autoreleasepool {
        if (!g_drawable) {
            return;
        }
        id<MTLCommandBuffer> cmd = [g_queue commandBuffer];
        id<MTLRenderCommandEncoder> enc =
            [cmd renderCommandEncoderWithDescriptor:g_pass];

        ImGui_ImplMetal_RenderDrawData(draw_data, cmd, enc);
        [enc endEncoding];
        [cmd presentDrawable:g_drawable];
        [cmd commit];
        g_drawable = nil;
    }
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
