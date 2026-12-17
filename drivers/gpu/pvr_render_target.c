/* SPDX-License-Identifier: MIT
 * Copyright (c) 2023 Imagination Technologies Ltd.
 * Firmware layout follows pvr_hwrt.c; see LICENSE.pvr.
 * Geometry sizing follows Mesa pvr_arch_job_render.c:
 * Copyright © 2022 Imagination Technologies Ltd.
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#include "pvr_render_target.h"
#include "pvr_internal.h"
#include <string.h>
static uint32_t align(uint32_t n, uint32_t a) { return (n + a - 1) & ~(a - 1); }
#define put32 pvr_put32
#define put64 pvr_put64
int pvr_render_target_sizes(uint32_t width, uint32_t height, uint64_t pages, struct pvr_render_requirements *out)
{
    /* The BXM PM has 16 GiB of parameter address space (rogue_hw_defs.h:67). */
    if (!out || !width || !height || width > 8192 || height > 8192 || !pages || pages > (UINT64_C(1) << 22))
        return 0;
    struct pvr_render_requirements r = {0};
    uint32_t x = (width + 15) / 16, y = (height + 15) / 16;
    r.macro_x = ((x + 7) / 8) * 2; r.macro_y = ((y + 7) / 8) * 2;
    r.tile_max_x = align(x, 2) - 1; r.tile_max_y = align(y, 2) - 1;
    r.region_headers = r.macro_x * r.macro_y * 4;
    uint32_t side = 1, maximum = 4 * (r.macro_x > r.macro_y ? r.macro_x : r.macro_y);
    while (side < maximum) side *= 2;
    r.bytes[PVR_RENDER_VHEAP] = 384 * 4;
    r.bytes[PVR_RENDER_TPC] = side * side * 2;
    uint32_t pt = ((uint32_t)pages + 511) / 512;
    uint32_t pd = (pt + 511) / 512, pc = (pd + 1023) / 1024;
    r.bytes[PVR_RENDER_MLIST0] = r.bytes[PVR_RENDER_MLIST1] = align((pt + pd + pc) * 8, 4096);
    r.bytes[PVR_RENDER_REGION0] = r.bytes[PVR_RENDER_REGION1] = align(r.region_headers * 6, 64);
    for (unsigned i = 0; i < PVR_RENDER_REGIONS; ++i) {
        r.allocation[i] = align(r.bytes[i], 4096); r.payload_bytes += r.allocation[i];
    }
    *out = r; return 1;
}
