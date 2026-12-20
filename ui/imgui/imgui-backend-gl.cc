/*
 * QEMU Dear ImGui display: ImGui's OpenGL 3 renderer backend
 *
 * Compiled from the ImGui subproject's own source, pointed at epoxy
 * (QEMU's GL loader) instead of the loader ImGui bundles, so there is
 * one set of GL entry points in the process.  The subproject's include
 * paths are system paths, so QEMU's warning flags skip this code.
 *
 * SPDX-License-Identifier: MIT
 */

#include <epoxy/gl.h>

#define IMGUI_IMPL_OPENGL_LOADER_CUSTOM
#include "imgui_impl_opengl3.cpp"
