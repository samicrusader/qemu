/*
 * QEMU Dear ImGui display: the Metal renderer (macOS)
 *
 * On macOS the frontend draws with Metal when the machine has a Metal
 * device, and with OpenGL otherwise (or with QEMU_IMGUI_RENDERER=gl).
 * Apple froze OpenGL at 4.1 and runs it on top of Metal; this skips that
 * layer.  The calls below are what frontend.cc needs beyond ImGui's own
 * Metal backend: the main window's layer and drawable, and the console
 * textures.  Textures are id<MTLTexture>, retained, passed around as
 * uintptr_t so that they fit the same View fields as GL texture names
 * (and an ImTextureID).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef QIMGUI_RENDER_METAL_H
#define QIMGUI_RENDER_METAL_H

#include <stdint.h>

struct SDL_Window;
struct ImDrawData;

/* a Metal device exists (and QEMU_IMGUI_RENDERER doesn't say gl) */
bool qimgui_metal_wanted(void);
/* the main window's Metal view and layer; before ImGui's context */
bool qimgui_metal_create(SDL_Window *win);
/* the device's name, for the settings panel */
const char *qimgui_metal_device_name(void);
/* ImGui's Metal backend; after ImGui_ImplSDL2_InitForMetal */
bool qimgui_metal_imgui_init(void);
/* before ImGui::NewFrame: the next drawable of the main window, unless
 * it isn't drawn this frame (minimised) */
void qimgui_metal_new_frame(bool draw_main);
/* the main window's draw data, presented; after ImGui::Render */
void qimgui_metal_render(ImDrawData *draw_data);

/*
 * A w x h texture of BGRA or RGBA pixels, replacing (and releasing) old.
 * opaque: read alpha as 1 - guests leave junk in a framebuffer's X byte,
 * which the GL renderer handles by drawing with blending off.
 */
uintptr_t qimgui_metal_texture(uintptr_t old, int w, int h, bool bgra,
                               bool opaque);
/* copy the x,y,w,h rectangle of an image with this stride into tex */
void qimgui_metal_texture_update(uintptr_t tex, int x, int y, int w, int h,
                                 const void *pixels, int stride);

#endif
