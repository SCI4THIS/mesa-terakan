/*
 * Copyright © 2026 Terakan Contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#ifndef TERAKAN_META_COMPUTE_MULTIVIEW_INDIRECT_H
#define TERAKAN_META_COMPUTE_MULTIVIEW_INDIRECT_H

#include "nir.h"
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>

#ifdef __cplusplus
extern "C" {
#endif

struct terakan_bo;
struct terakan_buffer;
struct terakan_device;
struct terakan_gfx_command_writer;

/* Push-constant block consumed by the multiview-indirect patcher shader.
 * Field order must match the glsl_interface_type in the NIR builder.
 */
struct terakan_meta_multiview_indirect_push {
   uint32_t src_byte_offset;   /* byte offset into src SSBO of command 0 */
   uint32_t src_stride_bytes;  /* app-provided per-command stride */
   uint32_t cmd_dwords;        /* 4 for direct, 5 for indexed */
   uint32_t view_popcount;     /* popcount(viewMask); multiplied into instanceCount */
   uint32_t draw_count;        /* number of commands to patch */
   uint32_t _pad0;
   uint32_t _pad1;
   uint32_t _pad2;
};

/* DST maps to RAT 1 → CB_COLOR#1 (via `rat_id = ssbo_binding` in SFN's emit_ssbo_store).
 * Keeping the app's render target live in CB_COLOR#0 is required: HIDE_CB0_FROM_COMPUTE
 * probe (CB_COLOR0_INFO = FORMAT_INVALID during compute) proved TeraScale's CB IP drops
 * RAT writes when no non-RAT COLOR slot is live, so the scratch RAT must occupy slot 1.
 */
#define TERAKAN_META_MULTIVIEW_INDIRECT_SSBO_BINDING_SRC 0u
#define TERAKAN_META_MULTIVIEW_INDIRECT_SSBO_BINDING_DST 1u

#define TERAKAN_META_MULTIVIEW_INDIRECT_WORKGROUP_SIZE 64u

/* Builds the multiview indirect-buffer patcher compute shader as a nir_shader.
 * One thread per draw copies `cmd_dwords` u32 words from the src indirect
 * buffer to the dst scratch buffer, multiplying word index 1 (instanceCount)
 * by view_popcount.
 */
struct nir_shader * terakan_meta_build_multiview_indirect_nir(
   struct nir_shader_compiler_options const * options);

VkResult terakan_device_multiview_indirect_shader_init(struct terakan_device * device);
void terakan_device_multiview_indirect_shader_finish(struct terakan_device * device);

/* Dispatches the patcher: reads `drawCount` draw commands (each `cmd_dwords`
 * u32s) from `src_buffer + src_offset`, multiplies dword[1] of each by
 * popcount(viewMask), writes them tightly packed into a push-buffer scratch
 * region. On success returns true and fills `scratch_bo_out`, `scratch_va_out`,
 * and `scratch_stride_out` (= cmd_dwords * 4). Out-params are also written on
 * early-return (bo=NULL) if allocation fails so the caller can skip the draw.
 *
 * Preconditions:
 * - `device->multiview_indirect_shader.static_state.program_bo != NULL`
 * - `src_buffer->bo != NULL`, `drawCount > 0`, `view_popcount >= 1`
 * - `cmd_dwords` is 4 (VkDrawIndirectCommand) or 5 (VkDrawIndexedIndirectCommand)
 *
 * Side effects: identical to terakan_meta_compute_query_copy_emit — pollutes
 * CS kcache slot, CB_COLOR#1, pending post-dispatch barriers.
 */
bool terakan_meta_compute_multiview_indirect_emit(
   struct terakan_gfx_command_writer * command_writer,
   struct terakan_buffer const * src_buffer, VkDeviceSize src_offset,
   uint32_t src_stride, uint32_t drawCount, uint32_t cmd_dwords,
   uint32_t view_popcount, struct terakan_bo const ** scratch_bo_out,
   uint64_t * scratch_va_out, uint32_t * scratch_stride_out);

#ifdef __cplusplus
}
#endif

#endif /* TERAKAN_META_COMPUTE_MULTIVIEW_INDIRECT_H */
