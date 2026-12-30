/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The PowerVR2's renders drawn on the GPU, with Arqulators' gfx (Vulkan, or GL and GLES 3.0), at a whole
// number of times the console's resolution. The machine gives each render as a scene (holly.h's struct
// HollyScene: every tile's polygons once, set up as the CPU's renderer sets them up), and gpu.c draws
// it: the background, the opaque and punch-through lists with their depth compares, the opaque modifier
// volumes in the stencil (each volume's insides counted against the depth, then area 1 drawn again with
// the second parameters or the shadow's intensity), and the translucent list, as it came or sorted: the
// pixels that let nothing through by the depth buffer, the others a polygon at a time from the back.
// The shaders shade a pixel as core.inc does. A render into the frame buffer is kept on the GPU, and
// shown when the video output reads that frame buffer; a render to a texture (FB_W_SOF1 by the 64-bit
// path) is drawn at the console's resolution and read back into video RAM, where the textures it makes
// are read from. Textures are made from video RAM as it stores them and kept until the video RAM they
// came from is written.
//
// Left for later (docs/PLAN.md): the translucent modifier volumes, see-through pixels sorted one by one
// (here it's by polygon), the secondary accumulation buffer, region arrays that draw a tile in
// more than one pass, and the shown frame buffer written back to video RAM for the CPU to read.

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "dc.h"
#include "gfx.h"
#include "gfx-host.h"

struct Gpu;

// The renderer on a device, drawing at scale times the console's resolution (1 to 8), or NULL with the
// reason in error.
struct Gpu* gpuCreate(GfxDevice* device, int scale, char* error, size_t errorSize);
// The same, drawing on a thread of its own beside the emulation: host makes the device there, a GL one that
// shares its objects with show's context (gfx-egl.h), and takes it back there. show is the device the
// frontend's picture is drawn with, on the thread that calls gpuShow(). The pictures are the same.
struct Gpu* gpuCreateThreaded(const struct GfxHost* host, GfxDevice* show, int scale, char* error, size_t errorSize);
// With a drawing thread: another that builds the GPU's programs, on a device of host's like the drawing's
// and with the same cache folder, through which the drawing gets them (so only with such a folder). After
// gpuSetFastShading().
void gpuBuildBeside(struct Gpu* gpu, const struct GfxHost* host);
// (on show's thread, with its context current)
void gpuDestroy(struct Gpu* gpu);
// Fast filtering: bilinear texels inside the texture blended by the GPU's own filter, with its own
// rounding (a step off now and then) instead of the console's exact arithmetic. Off at first.
void gpuSetFastFiltering(struct Gpu* gpu, bool fast);
// Fast shading: the polygons shaded in floats, with the GPU's own bilinear filter (Fast filtering's) and
// without the TSP's sampling offset; a shade different now and then, and lighter on handheld GPUs
void gpuSetFastShading(struct Gpu* gpu, bool fast);
// dcSetRenderer()'s draw, with the struct Gpu: the render in dc->scene.
bool gpuRender(void* gpu, struct DC* dc);
// dcSetRendererFetch()'s fetch: the frames the console's own accesses to video RAM need there.
void gpuFetch(void* gpu, struct DC* dc);
// The picture the video output shows, scale times its size (dcFramebuffer()'s), drawn into target from
// the GPU's render of the frame buffer it reads where there is one, else from video RAM. False when the
// output is off.
bool gpuShow(struct Gpu* gpu, struct DC* dc, GfxTexture* target);
// With a drawing thread: gpuShow() shows the picture before the one the output has come to, so that the
// emulation goes on while that one is drawn. Off at first; the console runs the same either way.
void gpuSetShowLater(struct Gpu* gpu, bool later);
// Pixels of the CPU's (0x00RRGGBB, width by height, rows pitch pixels apart) drawn into target's
// rectangle to (x, y, width, height), each pixel as a block.
bool gpuPixels(struct Gpu* gpu, GfxTexture* target, const uint32_t* pixels, unsigned width, unsigned height, size_t pitch, const int to[4]);
// Pixels of the CPU's drawn over target's rectangle to in the same way, letting it show through: 0xAARRGGBB,
// the colours already times the alpha. The program for it is made the first time.
bool gpuOver(struct Gpu* gpu, GfxTexture* target, const uint32_t* pixels, unsigned width, unsigned height, const int to[4]);
