/*
 * QEMU Dear ImGui display: the Metal renderer (macOS)
 *
 * On macOS the frontend draws with Metal when the machine has a Metal
 * device and macOS 14 or later, and with OpenGL otherwise (or with
 * QEMU_IMGUI_RENDERER=gl).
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

/* macOS 14+, a Metal device exists, and QEMU_IMGUI_RENDERER doesn't say gl */
bool qimgui_metal_wanted(void);
/* the main window's Metal view and layer; before ImGui's context */
bool qimgui_metal_create(SDL_Window *win);
/* the device's name, for the settings panel */
const char *qimgui_metal_device_name(void);
/* ImGui's Metal backend; after ImGui_ImplSDL2_InitForMetal */
bool qimgui_metal_imgui_init(void);
/* before ImGui::NewFrame (with the BQL): set ImGui's backend up for the
 * main window, which this frame draws unless draw_main is false (minimised);
 * this never waits */
void qimgui_metal_new_frame(bool draw_main);
/* after ImGui::Render, without the BQL: take the main window's next drawable
 * (which can wait), draw draw_data into it and present it */
void qimgui_metal_render(ImDrawData *draw_data);

/*
 * Frame pacing from the display.  Waiting for a drawable after each frame
 * kept the main thread in -nextDrawable for most of every refresh, where
 * its run loop doesn't turn: the window server, Accessibility and Apple
 * Events were answered one message a frame.  With a display link the frame
 * is drawn just after the display refreshes, when a drawable is free, and
 * the wait for the next refresh is spent in SDL's event wait instead.
 * qimgui_metal_pace() starts it (false with QEMU_IMGUI_PACE=0, which keeps
 * the plain timer loop for comparison); wake() is called on the main thread
 * once a refresh, and qimgui_metal_tick() says (once) whether one has come.
 */
bool qimgui_metal_pace(void (*wake)(void));
bool qimgui_metal_tick(void);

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
