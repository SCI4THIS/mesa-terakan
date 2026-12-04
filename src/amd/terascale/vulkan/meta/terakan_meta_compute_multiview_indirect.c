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

#include "terakan_meta_compute_multiview_indirect.h"

#include "terakan_meta.h"
#include "terakan_barrier.h"
#include "terakan_buffer.h"
#include "terakan_command_buffer.h"
#include "terakan_descriptor.h"
#include "terakan_device.h"
#include "terakan_hw_state.h"
#include "terakan_image.h"
#include "terakan_physical_device.h"
#include "terakan_push_constants.h"
#include "terakan_shader.h"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir_builder.h"
#include "gallium/drivers/r600/evergreend.h"
#include "gallium/drivers/r600/r600_pipe.h"
#include "gallium/drivers/r600/r600_shader_common.h"
#include "gallium/drivers/r600/r600d_common.h"
#include "amd/terascale/common/terascale_wddm.h"
#include "util/bitset.h"
#include "util/macros.h"
#include "util/ralloc.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Compute-mode routing bit on the PKT3 header — mirrors TERAKAN_PKT3_COMPUTE_MODE
 * in terakan_draw.c. See terakan_meta_compute_query_copy.c for the full rationale.
 */
#define TERAKAN_META_MULTIVIEW_INDIRECT_PKT3_COMPUTE_MODE 0x00000002u

static nir_def *
load_push_u32(nir_builder * const b, nir_variable * const push, unsigned const field)
{
   nir_deref_instr * const deref =
      nir_build_deref_struct(b, nir_build_deref_var(b, push), field);
   return nir_load_deref(b, deref);
}

static void
emit_per_draw_patch(nir_builder * const b, nir_variable * const push)
{
   nir_def * const tid = nir_channel(b, nir_load_global_invocation_id(b, 32), 0);

   nir_def * const src_byte_offset  = load_push_u32(b, push, 0);
   nir_def * const src_stride_bytes = load_push_u32(b, push, 1);
   nir_def * const cmd_dwords       = load_push_u32(b, push, 2);
   nir_def * const view_popcount    = load_push_u32(b, push, 3);
   nir_def * const draw_count       = load_push_u32(b, push, 4);

   /* TERAKAN_DEBUG_DUMP_SCRATCH: thread-0 unconditional marker at scratch[0], emitted
    * BEFORE the draw_count guard. Reading the env at shader build time (device init)
    * compiles two shader variants without a runtime branch. If the post-compute dump
    * shows 0xCAFEBABE at scratch[0], at least one wave reached the shader body —
    * isolates "guard rejected all threads" (marker present, rest sentinel) from
    * "shader never ran" (all sentinel). Clobbers draw[0].vertexCount in the dump,
    * which is acceptable since the probe-enabled path is diagnostic-only.
    *
    * TERAKAN_DEBUG_MARKER_ALL_LANES: when set, drop the `tid == 0` guard so all 64
    * lanes of the workgroup race-write 0xCAFEBABE to dst[0] (same address, same value
    * — the race is intentional and the result is deterministic). This isolates
    * "MEM_RAT clauses with only lane 0 active get dropped by the CB IP on TeraScale 2
    * Evergreen" from "MEM_RAT writes reach the CB IP regardless of active-lane count".
    * Fits the 4-draw-works / 1-draw-fails observation: in 1-draw, the main loop only
    * fires lane 0; in 4-draw, it fires lanes 0-3. If scratch[0] = CAFEBABE under
    * draws=1 with this probe on, the hypothesis is confirmed and the permanent fix is
    * to force a full-wavefront write even for small draw counts.
    */
   if (terakan_debug_scratch_probe_env_path() != NULL) {
      nir_def * const marker_dst_idx =
         nir_imm_int(b, TERAKAN_META_MULTIVIEW_INDIRECT_SSBO_BINDING_DST);
      bool const marker_all_lanes = getenv("TERAKAN_DEBUG_MARKER_ALL_LANES") != NULL;
      if (!marker_all_lanes) {
         nir_push_if(b, nir_ieq_imm(b, tid, 0));
      }
      nir_store_ssbo(b, nir_imm_int(b, (int)0xCAFEBABEu), marker_dst_idx,
                     nir_imm_int(b, 0), .write_mask = 0x1,
                     .access = ACCESS_NON_READABLE, .align_mul = 4, .align_offset = 0);
      if (!marker_all_lanes) {
         nir_pop_if(b, NULL);
      }
   }

   /* Grid is rounded up to the workgroup size; the dead tail must bail. SFN
    * rejects mid-shader return, so wrap the body in `if (tid < draw_count)`.
    */
   nir_push_if(b, nir_ult(b, tid, draw_count));
   {

   nir_def * const src_off =
      nir_iadd(b, src_byte_offset, nir_imul(b, tid, src_stride_bytes));
   /* Destination packs commands tightly: dst_stride == cmd_dwords * 4. */
   nir_def * const dst_off =
      nir_imul(b, tid, nir_imul_imm(b, cmd_dwords, 4));

   nir_def * const src_idx =
      nir_imm_int(b, TERAKAN_META_MULTIVIEW_INDIRECT_SSBO_BINDING_SRC);
   nir_def * const dst_idx =
      nir_imm_int(b, TERAKAN_META_MULTIVIEW_INDIRECT_SSBO_BINDING_DST);

   /* Loop i in [0, cmd_dwords): copy src[i] → dst[i], multiplying i == 1
    * (instanceCount, at dword index 1 in both VkDrawIndirectCommand and
    * VkDrawIndexedIndirectCommand) by view_popcount.
    */
   nir_variable * const i_var =
      nir_local_variable_create(b->impl, glsl_uint_type(), "i");
   nir_store_var(b, i_var, nir_imm_int(b, 0), 0x1);

   nir_push_loop(b);
   {
      nir_def * const i = nir_load_var(b, i_var);
      nir_push_if(b, nir_uge(b, i, cmd_dwords));
      {
         nir_jump(b, nir_jump_break);
      }
      nir_pop_if(b, NULL);

      nir_def * const word_off = nir_imul_imm(b, i, 4);
      nir_def * const src_word_off = nir_iadd(b, src_off, word_off);
      nir_def * const dst_word_off = nir_iadd(b, dst_off, word_off);

      nir_def * const word = nir_load_ssbo(b, 1, 32, src_idx, src_word_off);
      nir_def * const multiplied = nir_imul(b, word, view_popcount);
      nir_def * const is_instance_count = nir_ieq_imm(b, i, 1);
      nir_def * const stored_word =
         nir_bcsel(b, is_instance_count, multiplied, word);

      nir_store_ssbo(b, stored_word, dst_idx, dst_word_off, .write_mask = 0x1,
                     .access = ACCESS_NON_READABLE, .align_mul = 4, .align_offset = 0);

      nir_store_var(b, i_var, nir_iadd_imm(b, i, 1), 0x1);
   }
   nir_pop_loop(b, NULL);

   } /* if (tid < draw_count) */
   nir_pop_if(b, NULL);
}

nir_shader *
terakan_meta_build_multiview_indirect_nir(
   struct nir_shader_compiler_options const * const options)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE, options, "terakan-meta-multiview-indirect");
   b.shader->info.workgroup_size[0] = TERAKAN_META_MULTIVIEW_INDIRECT_WORKGROUP_SIZE;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;
   b.shader->info.num_ssbos = 2;

   struct glsl_struct_field const push_fields[] = {
      { .type = glsl_uint_type(), .name = "src_byte_offset",  .offset = 0  },
      { .type = glsl_uint_type(), .name = "src_stride_bytes", .offset = 4  },
      { .type = glsl_uint_type(), .name = "cmd_dwords",       .offset = 8  },
      { .type = glsl_uint_type(), .name = "view_popcount",    .offset = 12 },
      { .type = glsl_uint_type(), .name = "draw_count",       .offset = 16 },
      { .type = glsl_uint_type(), .name = "_pad0",            .offset = 20 },
      { .type = glsl_uint_type(), .name = "_pad1",            .offset = 24 },
      { .type = glsl_uint_type(), .name = "_pad2",            .offset = 28 },
   };
   struct glsl_type const * const push_iface_type =
      glsl_interface_type(push_fields, ARRAY_SIZE(push_fields),
                          GLSL_INTERFACE_PACKING_STD140,
                          false /* row_major */, "push");

   nir_variable * const push =
      nir_variable_create(b.shader, nir_var_mem_push_const, push_iface_type, "push");

   emit_per_draw_patch(&b, push);

   return b.shader;
}

VkResult
terakan_device_multiview_indirect_shader_init(struct terakan_device * const device)
{
   struct terakan_physical_device const * const physical_device =
      terakan_device_physical_device(device);
   nir_shader * const nir = terakan_meta_build_multiview_indirect_nir(
      &physical_device->nir_options_non_fs);
   if (nir == NULL) {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   NIR_PASS(_, nir, nir_lower_system_values);
   struct nir_lower_compute_system_values_options const cs_sysval_opts = {
      .has_base_workgroup_id = false,
      .has_base_global_invocation_id = false,
      .has_global_size = false,
   };
   NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_sysval_opts);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);

   struct terakan_shader_impl * const shader = &device->multiview_indirect_shader;
   memset(shader, 0, sizeof(*shader));

   shader->push_constants_usage.app_extent_bytes =
      sizeof(struct terakan_meta_multiview_indirect_push);

   terakan_shader_lower_and_optimize_post_link(
      nir, NULL, shader->resources_needed, &shader->samplers_needed,
      &shader->push_constants_usage.driver_constants, NULL);

   union r600_shader_key const shader_key = {0};
   VkResult const result =
      terakan_shader_impl_compile(shader, device, &shader_key, nir, NULL);
   ralloc_free(nir);
   if (result != VK_SUCCESS) {
      memset(shader, 0, sizeof(*shader));
      return result;
   }
   return VK_SUCCESS;
}

void
terakan_device_multiview_indirect_shader_finish(struct terakan_device * const device)
{
   if (device->multiview_indirect_shader.static_state.program_bo == NULL) {
      return;
   }
   terakan_shader_impl_finish(&device->multiview_indirect_shader, NULL);
}

bool
terakan_meta_compute_multiview_indirect_emit(
   struct terakan_gfx_command_writer * const command_writer,
   struct terakan_buffer const * const src_buffer, VkDeviceSize const src_offset,
   uint32_t const src_stride, uint32_t const drawCount, uint32_t const cmd_dwords,
   uint32_t const view_popcount, struct terakan_bo const ** const scratch_bo_out,
   uint64_t * const scratch_va_out, uint32_t * const scratch_stride_out)
{
   assert(src_buffer != NULL && src_buffer->bo != NULL);
   assert(drawCount > 0);
   assert(cmd_dwords == 4u || cmd_dwords == 5u);
   assert(view_popcount >= 1u);

   *scratch_bo_out = NULL;
   *scratch_va_out = 0;
   *scratch_stride_out = 0;

   struct terakan_command_buffer * const command_buffer = command_writer->base.command_buffer;
   struct terakan_device * const device =
      (struct terakan_device *)command_buffer->vk.base.device;
   struct terakan_hw_state_draw * const state = &command_writer->hw_state_draw;

   /* --- 1. Allocate scratch BO for the patched indirect commands. --------- */

   uint32_t const scratch_stride_bytes = cmd_dwords * 4u;
   uint64_t const scratch_size = (uint64_t)drawCount * scratch_stride_bytes;
   if (scratch_size > UINT32_MAX) {
      return false;
   }
   struct terakan_bo const * scratch_bo;
   uint64_t scratch_va;
   /* When the TERAKAN_DEBUG_DUMP_SCRATCH probe is active, over-allocate by 8 bytes so a
    * CP-side EVENT_WRITE_EOP can plant a sentinel just past the shader's write span. The
    * dst UAV descriptor still spans only [0..scratch_size) so the shader writes stay in
    * bounds; the sentinel at [scratch_size..scratch_size+3] is CP-only and 8-byte aligned
    * (scratch_size is a multiple of 8 because scratch_stride_bytes is 16 or 20 and drawCount >= 1
    * keeps the total at >= 16 — in practice we only need 4-byte alignment for VALUE_32BIT,
    * but EVENT_WRITE_EOP requires the DST VA itself to be 8-byte-aligned).
    *
    * 256-byte alignment aligns the CB_COLOR#1 RAT base to a kcache/pipe-interleave boundary —
    * matches push_buffer's own alignment and avoids stale RAT reads on sub-cacheline VAs.
    * The HW indirect-buffer base is word-aligned which this trivially satisfies.
    */
   bool const scratch_probe_enabled = terakan_debug_scratch_probe_env_path() != NULL;
   uint32_t dump_size =
      (uint32_t)scratch_size + (scratch_probe_enabled ? 8u : 0u);
   /* TERAKAN_DEBUG_FORCE_SCRATCH_BO_LARGE: over-allocate the scratch BO to 256 bytes
    * minimum while leaving dst UAV descriptor (CB_COLOR1_DIM, scratch_size) unchanged.
    * Isolates "small BO on HOST_VISIBLE heap causes CB to drop writes" from "small
    * dst UAV DIM gates writes" — the DIM_WIDE probe falsified the latter. If this
    * probe lets shader writes land for 1-draw dispatch, root cause is BO-allocation-
    * size / page-alignment, not UAV descriptor fields. */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_SCRATCH_BO_LARGE") != NULL) &&
       dump_size < 256u) {
      dump_size = 256u;
   }
   /* TERAKAN_DEBUG_FORCE_SCRATCH_PAGE_ALIGN: force the scratch sub-allocation VA to a
    * 4096-byte page boundary so SET_BASE VA_lo matches r600's low-12-bits-zero property.
    *
    * Hypothesis: Sumo has a DRAW_INDIRECT erratum where the CP's indirect-buffer fetch
    * misreads instanceCount for the first draw when the base VA is not page-aligned
    * AND HW-emulated multiview (instanceCount>1) is active. r600 passes with VA_lo=0
    * (its indirect BO happens to land at a 4GB-aligned VA because of GL's VM allocator);
    * terakan fails with VA_lo=0x200 (push-buffer sub-offset). SET_CONTEXT, CONFIG, and
    * sync-shape have all been proven non-causal for 5b, leaving BO placement as the
    * remaining untested delta.
    *
    * Method: do a dummy push_buffer_allocate to see the current cursor VA, pad up to
    * the next page boundary with another dummy, then the real allocation lands on the
    * page. terakan_push_buffer_allocate caps alignment at 256 so we can't request 4096
    * directly. This only works if push_buffer BO itself is page-aligned, which radeon
    * KMS GEM_CREATE enforces at PAGE_SIZE granularity in practice. If the resulting
    * SET_BASE VA_lo still has non-zero low 12 bits, the BO base is not page-aligned —
    * revisit then.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_SCRATCH_PAGE_ALIGN") != NULL)) {
      /* Probe-alloc 1 byte to see what VA the current cursor+256-alignment yields. The
       * 1-byte alloc itself consumes a 256-byte slot in the push buffer (alignment=256).
       * The NEXT alloc at alignment=256 lands at probe_va+256 (the slot immediately
       * after). We want the alloc AFTER our pad (i.e., the real scratch) to be
       * page-aligned, so size the pad to make scratch_va land on the next 4096 boundary. */
      struct terakan_bo const * probe_bo;
      uint64_t probe_va;
      (void)terakan_push_buffer_allocate(command_buffer, 1u, TERAKAN_KCACHE_HW_LINE_BYTES,
                                         &probe_bo, &probe_va);
      uint64_t const next_before_pad_va = probe_va + 256u;
      uint64_t const target_va = (next_before_pad_va + 4095u) & ~(uint64_t)4095u;
      uint32_t const pad_bytes = (uint32_t)(target_va - next_before_pad_va);
      if (pad_bytes > 0u) {
         struct terakan_bo const * dummy_bo;
         uint64_t dummy_va;
         (void)terakan_push_buffer_allocate(command_buffer, pad_bytes,
                                            TERAKAN_KCACHE_HW_LINE_BYTES, &dummy_bo, &dummy_va);
      }
   }
   void * const scratch_mapping = terakan_push_buffer_allocate(
      command_buffer, dump_size, TERAKAN_KCACHE_HW_LINE_BYTES, &scratch_bo, &scratch_va);
   if (unlikely(scratch_mapping == NULL)) {
      return false;
   }

   /* TERAKAN_DEBUG_DUMP_SCRATCH: pre-fill the full dump region (shader output span +
    * CP-sentinel tail) with 0xDEADBEEF. If the post-compute-ib dump shows:
    *   - DEADBEEF in [0..scratch_size)  → shader didn't fire / UAV misbound
    *   - DEADBEEF at [scratch_size..]   → CP sentinel write didn't land (BO coherence /
    *                                      EVENT_WRITE_EOP path broken)
    *   - both regions overwritten       → shader + CP both ran; earlier observation was flaky
    * scratch_bo is HOST_VISIBLE | HOST_COHERENT so the CPU seed is visible to the GPU.
    * No-op in production builds.
    */
   if (scratch_probe_enabled) {
      uint32_t * const sentinel_words = (uint32_t *)scratch_mapping;
      uint32_t const sentinel_count = dump_size / (uint32_t)sizeof(uint32_t);
      for (uint32_t i = 0; i < sentinel_count; ++i) {
         sentinel_words[i] = 0xDEADBEEFu;
      }
   }

   /* --- 2. Build and stage push-constant block. --------------------------- */

   struct terakan_meta_multiview_indirect_push const push_struct = {
      .src_byte_offset = (uint32_t)src_offset,
      .src_stride_bytes = src_stride,
      .cmd_dwords = cmd_dwords,
      .view_popcount = view_popcount,
      .draw_count = drawCount,
      ._pad0 = 0,
      ._pad1 = 0,
      ._pad2 = 0,
   };

   uint32_t const push_bytes =
      TERAKAN_PUSH_CONSTANTS_APP_BASE_BYTES + (uint32_t)sizeof(push_struct);
   uint32_t const push_lines = DIV_ROUND_UP(push_bytes, TERAKAN_KCACHE_HW_LINE_BYTES);

   struct terakan_bo const * pc_bo;
   uint32_t pc_va_kcache_lines;
   void * const pc_mapping = terakan_push_buffer_allocate_kcache(
      command_buffer, TERAKAN_KCACHE_HW_LINE_BYTES * push_lines, &pc_bo,
      &pc_va_kcache_lines);
   if (unlikely(pc_mapping == NULL)) {
      return false;
   }
   memset(pc_mapping, 0, TERAKAN_PUSH_CONSTANTS_APP_BASE_BYTES);
   memcpy((char *)pc_mapping + TERAKAN_PUSH_CONSTANTS_APP_BASE_BYTES, &push_struct,
          sizeof(push_struct));

   uint32_t pc_resource[8];
   uint64_t const pc_va = (uint64_t)pc_va_kcache_lines << TERAKAN_KCACHE_HW_LINE_BYTES_LOG2;
   if (unlikely(!terakan_descriptor_create_for_uniform_buffer(
          pc_bo, pc_va, TERAKAN_KCACHE_HW_LINE_BYTES * (VkDeviceSize)push_lines,
          pc_resource))) {
      return false;
   }

   /* --- 3. Build src read SSBO descriptor (VTX_FETCH). -------------------- */

   unsigned const tile_pipe_interleave_bytes_log2 =
      terakan_gfx_command_writer_physical_device(command_writer)
         ->tiling_info.pipe_interleave_bytes_log2;

   uint32_t src_resource[8];
   struct terakan_color_descriptor src_color_unused;
   if (unlikely(!terakan_descriptor_create_for_storage_buffer(
          src_buffer->bo, src_buffer->va, src_buffer->vk.size,
          tile_pipe_interleave_bytes_log2, src_resource, &src_color_unused))) {
      return false;
   }

   /* --- 4. Build dst write UAV color descriptor (RAT 1). ------------------ */

   uint32_t dst_resource_unused[8];
   struct terakan_color_descriptor dst_uav;
   if (unlikely(!terakan_descriptor_create_for_storage_buffer(
          scratch_bo, scratch_va, (VkDeviceSize)scratch_size,
          tile_pipe_interleave_bytes_log2, dst_resource_unused, &dst_uav))) {
      return false;
   }

   /* --- 4a. Snapshot CB slot 1 state so it can be restored post-dispatch.
    *
    * The patcher dispatch binds scratch to CB_COLOR#1 as a RAT UAV (DST SSBO at binding
    * 1 → RAT 1 via SFN's `rat_id = ssbo_binding` mapping). That write overwrites
    * `state->cb_color.{bo,color,meta}[1]` and sets bit 1 in `.ever_written`.
    * `terakan_hw_state_draw_restore_cb_state_after_compute` only widens `.modified` to
    * `.ever_written` for re-emission — it does NOT roll back the per-slot data. Without
    * this save/restore, the next graphics draw would re-emit stale CB_COLOR#1 pointing
    * at the retired scratch buffer instead of the app's second render target (if any).
    */
   bool const saved_slot1_ever_written = (state->cb_color.ever_written & (uint16_t)(1u << 1)) != 0;
   struct terakan_bo const * const saved_slot1_bo = state->cb_color.bo[1];
   struct terakan_color_descriptor saved_slot1_color;
   struct terakan_color_meta_descriptor saved_slot1_meta;
   if (saved_slot1_ever_written) {
      saved_slot1_color = state->cb_color.color[1];
      saved_slot1_meta = state->cb_color.meta[1];
   }

   /* --- 5. Enter compute-dispatch state. ---------------------------------- */

   terakan_gfx_command_writer_before_app_dispatch(command_writer);

   /* --- 6. Bind shader program. ------------------------------------------- */

   struct terakan_shader_static const * const cs_static =
      &device->multiview_indirect_shader.static_state;
   /* Force re-emission every dispatch: the per-IB clean-state init zeros
    * SQ_LDS_ALLOC on every new compute IB, and emit_all_state is skipped on
    * compute IB open (CB hazard), so a shader-change-only gate here leaves
    * SQ_LDS_ALLOC=0 on 2nd+ dispatches and SPI can't launch waves. */
   state->sq_pgm_cs = cs_static;
   BITSET_SET(state->state_modified, TERAKAN_HW_STATE_DRAW_INDEX_SQ_PGM_CS);
   BITSET_SET(state->state_ever_written, TERAKAN_HW_STATE_DRAW_INDEX_SQ_PGM_CS);

   /* --- 7. Bind push constants (kcache + VTX_FETCH resource slot). -------- */

   terakan_hw_state_draw_set_sq_kcache_cs(state, TERAKAN_KCACHE_BUFFER_PUSH_CONSTANTS,
                                          push_lines, pc_bo, pc_va_kcache_lines);
   terakan_hw_state_draw_set_sq_resource_cs(state, TERAKAN_RESOURCE_RANGE_PUSH_CONSTANTS,
                                            pc_bo, pc_resource);

   /* --- 8. Bind src SSBO (read) at VTX_FETCH slot 168 (binding 0). -------- *
    * SFN emits SSBO-load VTX_FETCH with
    *   res_id = R600_IMAGE_REAL_RESOURCE_OFFSET + ssbo_binding + shader.ssbo_image_offset()
    * This shader has num_images=0 so ssbo_image_offset()=0; src is SSBO binding 0 → slot 168.
    */
   terakan_hw_state_draw_set_sq_resource_cs(state, R600_IMAGE_REAL_RESOURCE_OFFSET + 0,
                                            src_buffer->bo, src_resource);

   /* --- 9. Bind dst as RAT 1 → CB_COLOR#1. ------------------------------- */

   terakan_hw_state_draw_set_cb_color(state, 1u, scratch_bo, &dst_uav, NULL, true);

   /* --- 10. Set CB meta state: enable RGBA writes to slot 1 only. --------- */

   terakan_meta_begin_cb(command_writer, V_028808_CB_NORMAL, (uint32_t)0xF0u,
                         (uint8_t)(1u << 1));

   /* --- 11. Mark constants needed by CS. ---------------------------------- */

   BITSET_DECLARE(resources_needed, TERAKAN_RESOURCE_HW_COUNT_PIXEL_COMPUTE);
   BITSET_ZERO(resources_needed);
   BITSET_SET(resources_needed, TERAKAN_RESOURCE_RANGE_PUSH_CONSTANTS);
   BITSET_SET(resources_needed, R600_IMAGE_REAL_RESOURCE_OFFSET + 0);
   terakan_hw_state_draw_set_sq_constants_needed_by_cs(
      state, (uint16_t)1u << TERAKAN_KCACHE_BUFFER_PUSH_CONSTANTS, resources_needed, 0u);

   /* --- 12. Invalidate app push-constant binding tracking. ---------------- */

   command_writer->push_constants_state.up_to_date_push_constants_bound_to_stages &=
      ~(VkShaderStageFlags)VK_SHADER_STAGE_COMPUTE_BIT;

   /* --- 13. Flush pending state, emit dispatch. --------------------------- */

   terakan_hw_state_draw_emit_modified(command_writer);

   /* TERAKAN_DEBUG_FORCE_CB_SHADER_MASK_SLOT1: diagnostic probe. Shader writes to
    * RAT 1 → CB_COLOR#1 but CB_SHADER_MASK comes from the app's PS pipeline (1
    * color attachment → 0x0F, slot 0 only). Hypothesis: CB_SHADER_MASK gates RAT
    * writes by slot, so slot-1 writes are silently dropped by the CB IP. Force
    * 0xFF (slots 0+1 RGBA) during this dispatch and mark SQ_PGM_PS dirty so the
    * next graphics draw re-emits the app's cb_shader_mask when it re-emits the
    * PS program bundle.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_CB_SHADER_MASK_SLOT1") != NULL)) {
      uint32_t * cb_shader_mask_packet = terakan_gfx_command_writer_emit(command_writer, 3, false);
      if (cb_shader_mask_packet != NULL) {
         *cb_shader_mask_packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
         *cb_shader_mask_packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_02823C_CB_SHADER_MASK);
         *cb_shader_mask_packet++ = 0xFFu;
         terakan_gfx_command_writer_emit_done(command_writer, cb_shader_mask_packet);
      }
      BITSET_SET(state->state_modified, TERAKAN_HW_STATE_DRAW_INDEX_SQ_PGM_PS);
   }

   /* TERAKAN_DEBUG_FORCE_CB_BLEND_RESET: diagnostic probe. IB-dump diff of IB1
    * (dispatch 1, scratch write lands) vs IB3 (dispatch 2, scratch write dropped)
    * shows IB1 emits CB_BLEND_RED/GREEN/BLUE/ALPHA and CB_BLEND0/1_CONTROL while
    * IB3 doesn't — the modified-tracker skips them because the shadow values are
    * unchanged since the previous graphics IB wrote them. Hypothesis: the CB
    * block has an internal latch (blend FSM / tile accumulator) that the previous
    * graphics draw-to-slot-0 leaves in a state that gates slot-1 RAT writes, even
    * though the register values themselves are identical. Force-emit all six
    * CB_BLEND registers to 0 unconditionally before DISPATCH_DIRECT; mark the
    * shadows modified so the next graphics draw re-emits the app's values.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_CB_BLEND_RESET") != NULL)) {
      uint32_t * blend_rgba_packet = terakan_gfx_command_writer_emit(command_writer, 2 + 4, false);
      if (blend_rgba_packet != NULL) {
         *blend_rgba_packet++ = PKT3(PKT3_SET_CONTEXT_REG, 4, 0);
         *blend_rgba_packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028414_CB_BLEND_RED);
         *blend_rgba_packet++ = 0u;
         *blend_rgba_packet++ = 0u;
         *blend_rgba_packet++ = 0u;
         *blend_rgba_packet++ = 0u;
         terakan_gfx_command_writer_emit_done(command_writer, blend_rgba_packet);
      }
      uint32_t * blend_ctrl_packet = terakan_gfx_command_writer_emit(command_writer, 2 + 2, false);
      if (blend_ctrl_packet != NULL) {
         *blend_ctrl_packet++ = PKT3(PKT3_SET_CONTEXT_REG, 2, 0);
         *blend_ctrl_packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028780_CB_BLEND0_CONTROL);
         *blend_ctrl_packet++ = 0u;
         *blend_ctrl_packet++ = 0u;
         terakan_gfx_command_writer_emit_done(command_writer, blend_ctrl_packet);
      }
      BITSET_SET(state->state_modified, TERAKAN_HW_STATE_DRAW_INDEX_CB_BLEND_RGBA);
      BITSET_SET(state->state_modified, TERAKAN_HW_STATE_DRAW_INDEX_CB_BLEND_CONTROL);
      state->cb_blend_control.modified = state->cb_blend_control.ever_written;
   }

   /* TERAKAN_DEBUG_FORCE_DB_SHADER_CONTROL_PS_MEMORY_EXPORT: diagnostic probe. On
    * TeraScale, compute is implemented on the PS pipeline. The DB block decides
    * whether to execute the "fragment shader" based on DB_SHADER_CONTROL bits —
    * specifically Z_ORDER, EXEC_ON_HIER_FAIL, and EXEC_ON_NOOP. A real PS that
    * exports color/Z/stencil reaches the DB block through those export paths; a
    * compute "PS" that only does RAT (UAV) writes exports nothing the DB block
    * sees, so by default the DB unit treats the invocation as a no-op and
    * discards the fake-pixels. EXEC_ON_NOOP=1 tells the DB to run the shader
    * anyway on no-color-export (so RAT scatter proceeds); LATE_Z disables the
    * HiZ early-reject path (which would otherwise kill pixels against the
    * DB_Z_INFO=INVALID surface); EXEC_ON_HIER_FAIL=1 keeps the shader running
    * even if the hierarchical-Z test would have failed. Mirrors the meta-blit
    * TERAKAN_META_DB_SHADER_CONTROL_PS_MEMORY_EXPORT state used for real
    * PS-side storage-buffer writes.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_DB_SHADER_CONTROL_PS_MEMORY_EXPORT") != NULL)) {
      uint32_t * db_sc_packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
      if (db_sc_packet != NULL) {
         *db_sc_packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
         *db_sc_packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_02880C_DB_SHADER_CONTROL);
         *db_sc_packet++ = TERAKAN_META_DB_SHADER_CONTROL_PS_MEMORY_EXPORT;
         terakan_gfx_command_writer_emit_done(command_writer, db_sc_packet);
      }
      BITSET_SET(state->state_modified, TERAKAN_HW_STATE_DRAW_INDEX_DB_SHADER_CONTROL);
   }

   /* TERAKAN_DEBUG_FORCE_COMPUTE_SQ_LDS_ALLOC_RESEAT: re-emit the compute-preamble
    * context/config registers (SPI_COMPUTE_NUM_THREAD_X/Y/Z, SQ_LDS_ALLOC,
    * VGT_NUM_INDICES, VGT_COMPUTE_THREAD_GROUP_SIZE) immediately before every
    * DISPATCH_DIRECT in this patcher. Mirrors the values terakan_hw_state.c's
    * terakan_hw_state_draw_emit_sq_pgm_cs would write but at per-dispatch cadence.
    *
    * Rationale: terakan_command_buffer.c:841-847 writes SQ_LDS_ALLOC = 0 at the
    * top of every IB (per-IB clean-state init). _emit_sq_pgm_cs only runs on
    * pipeline-change, so when a test reuses the same compute pipeline across
    * multiple IBs or dispatches, subsequent DISPATCH_DIRECTs fire with
    * SQ_LDS_ALLOC = 0 and the other compute geometry regs stale → no LDS
    * budget → no wave launch → scratch stays DEADBEEF.
    *
    * Evidence (hang-probe 5a, drawCount=1 views=1):
    *   seq=1 (first compute IB) HAS the full preamble at [216-228]: works
    *     (scratch patched to 00000004 00000001 00000000 00000000).
    *   seq=3/5/7 (subsequent compute IBs) only carry the generic prologue's
    *     SQ_LDS_ALLOC=0 and no re-emit: all fail (scratch stays DEADBEEF).
    *
    * If scratch is patched on seq=2+ with this probe on, the "SQ_LDS_ALLOC
    * zeroed per-IB but only restored on pipeline-change" bug chain is
    * confirmed, and the permanent fix is to move these emissions out of the
    * pipeline-change path into the per-dispatch path.
    *
    * ORDERING: this block MUST be emitted BEFORE the DYN_GPR_RESEAT block.
    * Writing SQ_LDS_ALLOC / SPI_COMPUTE_NUM_THREAD (context regs) after the
    * DYN_GPR seat triggers a context-roll that invalidates the just-seated
    * GPR allocation — SPI falls back to zeroed static NUM_GPRS → no wave
    * launches at all. Mirrors r600's per-dispatch order in
    * evergreen_compute.c: state regs first, then PS_PARTIAL_FLUSH + DYN_GPR.
    *
    * This probe is scoped to the multiview-indirect patcher's workgroup geometry
    * (TERAKAN_META_MULTIVIEW_INDIRECT_WORKGROUP_SIZE = 64, Y=Z=1). Does not help
    * app-level compute dispatches.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_COMPUTE_SQ_LDS_ALLOC_RESEAT") != NULL)) {
      struct terakan_physical_device const * const physical_device =
         terakan_gfx_command_writer_physical_device(command_writer);
      uint32_t const block_threads = (uint32_t)TERAKAN_META_MULTIVIEW_INDIRECT_WORKGROUP_SIZE;
      uint32_t const num_waves = DIV_ROUND_UP(block_threads, 16u * physical_device->max_pipes);
      uint32_t const sq_lds_alloc = (num_waves << 14);

      uint32_t * lds_packet = terakan_gfx_command_writer_emit(
         command_writer, 2 + 3 + 2 + 1 + 2 + 1 + 2 + 1, false);
      if (lds_packet != NULL) {
         *lds_packet++ = PKT3(PKT3_SET_CONTEXT_REG, 3, 0);
         *lds_packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_0286EC_SPI_COMPUTE_NUM_THREAD_X);
         *lds_packet++ = block_threads;
         *lds_packet++ = 1u;
         *lds_packet++ = 1u;

         *lds_packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
         *lds_packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_0288E8_SQ_LDS_ALLOC);
         *lds_packet++ = sq_lds_alloc;

         *lds_packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
         *lds_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008970_VGT_NUM_INDICES);
         *lds_packet++ = block_threads;

         *lds_packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
         *lds_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_0089AC_VGT_COMPUTE_THREAD_GROUP_SIZE);
         *lds_packet++ = block_threads;

         terakan_gfx_command_writer_emit_done(command_writer, lds_packet);
      }
   }

   /* TERAKAN_DEBUG_FORCE_COMPUTE_WAIT_3D_IDLE: emit SET_CONFIG_REG(WAIT_UNTIL,
    * WAIT_3D_IDLE | WAIT_3D_IDLECLEAN) immediately before every DISPATCH_DIRECT.
    *
    * r600's r600_flush_emit (r600_hw_context.c:88-121) uses WAIT_UNTIL on pre-Cayman
    * (Evergreen family including Sumo) instead of PS_PARTIAL_FLUSH. Terakan's compute
    * preamble (terakan_command_buffer.c:1048-1064) emits PS_PARTIAL_FLUSH only — and
    * the comment at line 1051 explicitly acknowledges WAIT_UNTIL is what D3D11
    * submissions do on R8xx but claims PS_PARTIAL_FLUSH "seems sufficient".
    *
    * Hypothesis: PS_PARTIAL_FLUSH drains the PS pipeline but does NOT wait for
    * LS-stage waves (where compute dispatches land on Evergreen) from a prior
    * compute IB that may have leaked past the EOP TS due to kernel-scheduler
    * reordering. If LS has outstanding waves when the new dispatch fires, SPI
    * refuses to launch non-deterministically. WAIT_3D_IDLE waits for the entire
    * 3D engine (including LS) to drain.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_COMPUTE_WAIT_3D_IDLE") != NULL)) {
      uint32_t * wait_packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
      if (wait_packet != NULL) {
         *wait_packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
         *wait_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008040_WAIT_UNTIL);
         *wait_packet++ = S_008040_WAIT_3D_IDLE(1) | S_008040_WAIT_3D_IDLECLEAN(1);
         terakan_gfx_command_writer_emit_done(command_writer, wait_packet);
      }
   }

   /* TERAKAN_DEBUG_FORCE_COMPUTE_DYN_GPR_RESEAT: re-emit SQ_GPR_RESOURCE_MGMT_1
    * (NUM_CLAUSE_TEMP_GPRS=4) and SQ_DYN_GPR_CNTL_PS_FLUSH_REQ (DYN_GPR_ENABLE=1)
    * immediately before every DISPATCH_DIRECT in this patcher, preceded by a
    * PS_PARTIAL_FLUSH. Matches r600's per-dispatch cadence in
    * evergreen_compute.c:361-368 (EVERGREEN branch). Terakan currently writes
    * these once at IB open in terakan_command_buffer.c (lines ~1069 and ~1098),
    * before the compute-mode switch. Hypothesis: the compute-mode switch
    * (VGT_SHADER_STAGES_EN=CS_ON) or back-to-back dispatches in the same IB
    * reset or invalidate DYN_GPR state so the SPI falls back to static NUM_GPRS
    * (= 0 when FORCE_COMPUTE_RESOURCE_MGMT zeros LS's static thread budget) →
    * no wave can launch → scratch stays DEADBEEF. Reasserting per-dispatch is
    * what r600 does and should cover both "first dispatch after compute-mode
    * switch" and "subsequent dispatches in same IB" cases. The PS_PARTIAL_FLUSH
    * before the DYN_GPR write matches r600's convention
    * (terakan_command_buffer.c:1096 comment).
    *
    * ORDERING: this block MUST come AFTER SQ_LDS_ALLOC_RESEAT — see the note
    * on that probe for why.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_COMPUTE_DYN_GPR_RESEAT") != NULL)) {
      uint32_t * reseat_packet = terakan_gfx_command_writer_emit(command_writer, 2 + 2 + 3 + 2 + 1, false);
      if (reseat_packet != NULL) {
         *reseat_packet++ = PKT3(PKT3_EVENT_WRITE, 0, 0);
         *reseat_packet++ = EVENT_TYPE(EVENT_TYPE_PS_PARTIAL_FLUSH) | EVENT_INDEX(4);
         *reseat_packet++ = PKT3(PKT3_SET_CONFIG_REG, 3, 0);
         *reseat_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008C04_SQ_GPR_RESOURCE_MGMT_1);
         *reseat_packet++ = S_008C04_NUM_CLAUSE_TEMP_GPRS(4);
         *reseat_packet++ = 0;
         *reseat_packet++ = 0;
         *reseat_packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
         *reseat_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008D8C_SQ_DYN_GPR_CNTL_PS_FLUSH_REQ);
         *reseat_packet++ = S_008D8C_DYN_GPR_ENABLE(1);
         terakan_gfx_command_writer_emit_done(command_writer, reseat_packet);
      }
   }

   /* TERAKAN_DEBUG_FORCE_CB_COLOR0_VIEW_FLAT: force CB_COLOR0_VIEW = 0 (SLICE_START=0,
    * SLICE_MAX=0) immediately before DISPATCH_DIRECT. The multiview test binds the app's
    * color attachment to CB_COLOR#0 as a 4-slice layered RTV (CB0_VIEW = 0x6000 means
    * SLICE_MAX=3), and the compute dispatch inherits this state because the patcher
    * writes the scratch RAT to slot 1 and never touches slot 0. Hypothesis: the CB IP's
    * output routing treats "fake pixels" from a compute dispatch as going to all 4
    * layers of slot 0, and this cross-slot interaction gates slot-1 RAT writes — i.e.
    * if slot 0 is layered, slot 1 RAT writes are silently dropped by the CB block.
    * Forcing slot 0 to non-layered (single-slice) for the duration of the dispatch
    * removes the layered output path; the state tracker's post-dispatch
    * `_restore_cb_state_after_compute` widens `cb_color.modified` to `.ever_written`,
    * so the next graphics draw re-emits the app's 0x6000 before DRAW_INDIRECT consumes
    * the (hopefully now-patched) scratch. The multi-draw non-multiview test (works)
    * does NOT bind a layered RTV, which is why it isn't affected.
    *
    * If scratch now shows patched data on all 4 dispatches, this is the root cause.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_CB_COLOR0_VIEW_FLAT") != NULL)) {
      uint32_t * view_packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
      if (view_packet != NULL) {
         *view_packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
         *view_packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028C6C_CB_COLOR0_VIEW);
         *view_packet++ = 0u;
         terakan_gfx_command_writer_emit_done(command_writer, view_packet);
      }
   }

   /* TERAKAN_DEBUG_FORCE_VPORT_SCISSOR_FLAT: force PA_SC_VPORT_SCISSOR_0 to full-screen
    * immediately before DISPATCH_DIRECT. Rationale: emit_preamble (terakan_command_buffer.c
    * ~line 895-937) resets SCREEN/WINDOW/GENERIC scissors to max on every new IB, but it
    * does NOT touch PA_SC_VPORT_SCISSOR_0 — that register is only written by
    * terakan_hw_state_draw_emit_vport_scissor, which is a graphics-only state. The deqp
    * multiview test binds a tiny render area (e.g. 4x4), the preceding graphics IB
    * (setup / vkCmdBeginRenderPass) latches PA_SC_VPORT_SCISSOR_0 to that tiny region,
    * and compute IBs inherit it. On TeraScale, DISPATCH_DIRECT generates fake point-
    * primitives that go through PA's scissor pass; if PA_SC_VPORT_SCISSOR_0 clips all
    * the fake pixels, no PS (= compute) waves launch, so MEM_RAT writes never happen —
    * which exactly matches the scratch-dump pattern (CP EOP lands, shader never writes).
    * Forcing VPORT_SCISSOR_0 to full-screen here removes the clip for the duration of
    * the dispatch. Mark state_modified[VIEWPORT] so the next graphics draw re-emits the
    * app's small scissor before DRAW_INDIRECT consumes the (hopefully patched) scratch.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_VPORT_SCISSOR_FLAT") != NULL)) {
      uint32_t * vport_packet = terakan_gfx_command_writer_emit(command_writer, 2 + 2, false);
      if (vport_packet != NULL) {
         *vport_packet++ = PKT3(PKT3_SET_CONTEXT_REG, 2, 0);
         *vport_packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028250_PA_SC_VPORT_SCISSOR_0_TL);
         *vport_packet++ = 0u;
         *vport_packet++ = S_028254_BR_X(TERAKAN_IMAGE_MAX_WIDTH_HEIGHT) |
                            S_028254_BR_Y(TERAKAN_IMAGE_MAX_WIDTH_HEIGHT);
         terakan_gfx_command_writer_emit_done(command_writer, vport_packet);
      }
      state->viewport_counts.scissor_emitted = 0u;
      BITSET_SET(state->state_modified, TERAKAN_HW_STATE_DRAW_INDEX_VIEWPORT);
   }

   /* TERAKAN_DEBUG_FORCE_CB_COLOR1_DIM_WIDE: override CB_COLOR#1_DIM to 0xFF immediately
    * before DISPATCH_DIRECT. IB-dump diff of baseline-6a (multi-draw, 4 draws, scratch=72B,
    * writes WORK) vs baseline-5a (multiview, 1 draw, scratch=24B, writes FAIL) shows the
    * ONLY register that differs between the two compute IBs is CB_COLOR#1_DIM: 0xF in 6a
    * vs 0x7 in 5a. Hypothesis: on this Sumo APU the CB block requires WIDTH_MAX strictly
    * greater than PITCH_TILE_MAX (not just >=) for MEM_RAT writes to retire — the existing
    * clamp in terakan_descriptor.c line 79 only enforces MAX2(WIDTH_MAX, PITCH_TILE_MAX),
    * which lets WIDTH_MAX==PITCH_TILE_MAX through. Force DIM to 0xFF here to test. If
    * writes now land, we can either widen the clamp to MAX2(width, pitch+1) or just set
    * DIM to a generous constant. Also mark CB state_modified so next graphics draw
    * re-emits app CB_COLOR#1 (or its retired state via restore_cb_state_after_compute).
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_CB_COLOR1_DIM_WIDE") != NULL)) {
      uint32_t * dim_packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
      if (dim_packet != NULL) {
         *dim_packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
         *dim_packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028CB4_CB_COLOR1_DIM);
         *dim_packet++ = S_028C78_WIDTH_MAX(0xFFu);
         terakan_gfx_command_writer_emit_done(command_writer, dim_packet);
      }
   }

   /* TERAKAN_DEBUG_FORCE_CB_COLOR0_LINEAR_ALIGNED: override slot 0's CB_COLOR0_INFO
    * ARRAY_MODE from the app's 2D_TILED_THIN1 (ARRAY_MODE=4) to LINEAR_ALIGNED
    * (ARRAY_MODE=1) immediately before DISPATCH_DIRECT. Slot 0 inherits the app's
    * layered render-target config (2D tiled, 4 layers, VIEW=0x6000, SLICE_MAX=3);
    * slot 1 is our LINEAR_ALIGNED RAT buffer. Hypothesis: CB IP applies a shared
    * tile-walker across all slots with ARRAY_MODE=TILED enabled, which treats slot 1
    * writes as tiled too and discards them when they miss the tile pattern. HIDE_CB0
    * (invalidate slot 0 entirely) failed because slot 0 must be live; CB_COLOR0_VIEW_FLAT
    * (collapse 4 layers to 1) also failed — layering was not the gate. This probe
    * keeps slot 0 live and layered but matches its ARRAY_MODE to slot 1. Mark CB
    * state_modified so the next graphics draw restores app's tiled config.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_CB_COLOR0_LINEAR_ALIGNED") != NULL)) {
      uint32_t const current_info = state->cb_color.color[0].info;
      uint32_t const override_info =
         (current_info & C_028C70_ARRAY_MODE) | S_028C70_ARRAY_MODE(V_028C70_ARRAY_LINEAR_ALIGNED);
      uint32_t * info_packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
      if (info_packet != NULL) {
         *info_packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
         *info_packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028C70_CB_COLOR0_INFO);
         *info_packet++ = override_info;
         terakan_gfx_command_writer_emit_done(command_writer, info_packet);
      }
      BITSET_SET(state->state_modified, TERAKAN_HW_STATE_DRAW_INDEX_CB_COLOR);
   }

   /* TERAKAN_DEBUG_FORCE_STATIC_LS_GPRS: disable DYN_GPR and emit explicit NUM_LS_GPRS
    * matching the shader's ngpr.
    *
    * Hypothesis: for drawCount=1, only 1 of 64 lanes is active (tid==0 lane), and SPI's
    * dynamic GPR allocator refuses to launch a wave when the active-lane count is too
    * low — the allocator may need some minimum population estimate to reserve GPRs, and
    * 1 active lane out of 64 falls under threshold. Static GPR allocation (classic mode)
    * reserves GPRs per-stage up-front at IB open; SPI launches waves regardless of active-
    * lane count because the allocation is unconditional.
    *
    * Mirrors r600's non-compute path (evergreen_state.c:5241-5249) but inverts
    * evergreen_compute.c:362-367 which uses DYN_GPR=1 + zeroed mgmt regs for dispatches.
    * r600 relies on DYN_GPR for compute because its dispatches are always wide; we hit a
    * narrow case r600 never does (1-lane effective dispatch from a CPU-unknown drawCount).
    *
    * Requires PS_PARTIAL_FLUSH before changing GPR mode (SQ programming rule). Writes:
    *   SQ_DYN_GPR_CNTL_PS_FLUSH_REQ: DYN_GPR_ENABLE=0 (classic mode)
    *   SQ_GPR_RESOURCE_MGMT_1: NUM_PS_GPRS=0, NUM_VS_GPRS=0, NUM_CLAUSE_TEMP_GPRS=4
    *   SQ_GPR_RESOURCE_MGMT_2: NUM_GS_GPRS=0, NUM_ES_GPRS=0
    *   SQ_GPR_RESOURCE_MGMT_3: NUM_HS_GPRS=0, NUM_LS_GPRS=16 (shader ngpr=9 rounded up)
    *
    * Overrides any prior per-IB DYN_GPR writes from the preamble or the DYN_GPR_RESEAT
    * probe. If the test now writes to scratch under drawCount=1, hypothesis confirmed
    * and the fix is to promote this into the permanent compute preamble (matching the
    * NUM_LS_THREADS / NUM_LS_STACK_ENTRIES override already in terakan_command_buffer.c).
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_STATIC_LS_GPRS") != NULL)) {
      uint32_t * static_gpr_packet =
         terakan_gfx_command_writer_emit(command_writer, 2 + 3 + 5, false);
      if (static_gpr_packet != NULL) {
         *static_gpr_packet++ = PKT3(PKT3_EVENT_WRITE, 0, 0);
         *static_gpr_packet++ = EVENT_TYPE(EVENT_TYPE_PS_PARTIAL_FLUSH) | EVENT_INDEX(4);

         *static_gpr_packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
         *static_gpr_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008D8C_SQ_DYN_GPR_CNTL_PS_FLUSH_REQ);
         *static_gpr_packet++ = S_008D8C_DYN_GPR_ENABLE(0);

         *static_gpr_packet++ = PKT3(PKT3_SET_CONFIG_REG, 3, 0);
         *static_gpr_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008C04_SQ_GPR_RESOURCE_MGMT_1);
         *static_gpr_packet++ = S_008C04_NUM_CLAUSE_TEMP_GPRS(4);
         *static_gpr_packet++ = 0u;
         *static_gpr_packet++ = S_008C0C_NUM_LS_GPRS(16);

         terakan_gfx_command_writer_emit_done(command_writer, static_gpr_packet);
      }
   }

   uint32_t const group_count_x =
      DIV_ROUND_UP(drawCount, (uint32_t)TERAKAN_META_MULTIVIEW_INDIRECT_WORKGROUP_SIZE);
   uint32_t * packet = terakan_gfx_command_writer_emit(command_writer, 5, false);
   bool const dispatch_emitted = packet != NULL;
   if (dispatch_emitted) {
      *packet++ = PKT3(PKT3_DISPATCH_DIRECT, 3, 0) |
                  TERAKAN_META_MULTIVIEW_INDIRECT_PKT3_COMPUTE_MODE;
      *packet++ = group_count_x;
      *packet++ = 1u;
      *packet++ = 1u;
      *packet++ = 1u; /* VGT_DISPATCH_INITIATOR = COMPUTE_SHADER_EN */
      terakan_gfx_command_writer_emit_done(command_writer, packet);

      /* TERAKAN_DEBUG_FORCE_CB_FLUSH_BEFORE_EOP: emit CACHE_FLUSH_AND_INV_EVENT +
       * SURFACE_SYNC(CB1_DEST_BASE_ENA | CB_ACTION_ENA | SMX_ACTION_ENA) between
       * DISPATCH_DIRECT and the EVENT_WRITE_EOP sentinel below.
       *
       * Hypothesis: BOTTOM_OF_PIPE_TS on Evergreen fires when the dispatch's
       * wavefronts retire but does NOT flush the CB IP tile/ROP cache. The shader's
       * MEM_RAT STORE_TYPED writes route through CB; the EOP's 0x5A5A5A5A write
       * routes through CP and lands directly in memory. Without an explicit CB
       * drain between the two, the EOP sentinel can land — satisfying GEM_WAIT_IDLE —
       * while the shader's writes are still held in the CB tile cache, leaving the
       * dump showing DEADBEEF+5A5A5A5A even though the dispatch fired and wrote. The
       * normal compute→graphics barrier (terakan_barrier.c) emits this flush, but
       * at the START of the next graphics IB — AFTER the post-compute-ib probe
       * runs. Emitting the drain inside the compute IB forces CB to flush before
       * GEM_WAIT_IDLE returns, so the dump reflects the post-drain state of
       * memory. If patched data appears on all 4 dispatches, confirms the shader
       * has been writing all along and the DEADBEEF was a stale-cache diagnostic
       * artifact — the fix is then either to promote this flush into the compute
       * IB permanently or confirm the barrier at the top of the next graphics IB
       * handles it before the DRAW_INDIRECT PFP fetch.
       *
       * Surface-sync mask mirrors the compute-case signal path in terakan_queue.c:
       * CB_ACTION_ENA globally flushes CB; CB1_DEST_BASE_ENA binds the flush to
       * the slot we wrote (RAT1 = scratch UAV); SMX_ACTION_ENA covers any pending
       * shader memory exports in the SMX unit. Engine bit 31 = ME (microengine).
       *
       * Costs 7 dwords per DISPATCH_DIRECT; no BO reference needed (SURFACE_SYNC
       * CP_COHER_BASE=0 + SIZE=UINT32_MAX drains the whole address space).
       */
      if (unlikely(getenv("TERAKAN_DEBUG_FORCE_CB_FLUSH_BEFORE_EOP") != NULL)) {
         uint32_t * flush_packet = terakan_gfx_command_writer_emit(command_writer, 2 + 5, false);
         if (flush_packet != NULL) {
            *flush_packet++ = PKT3(PKT3_EVENT_WRITE, 1 - 1, 0);
            *flush_packet++ = EVENT_TYPE(EVENT_TYPE_CACHE_FLUSH_AND_INV_EVENT) | EVENT_INDEX(0);
            *flush_packet++ = PKT3(PKT3_SURFACE_SYNC, 4 - 1, 0);
            *flush_packet++ = S_0085F0_CB1_DEST_BASE_ENA(1) | S_0085F0_CB_ACTION_ENA(1) |
                              S_0085F0_SMX_ACTION_ENA(1) | ((uint32_t)1 << 31);
            *flush_packet++ = UINT32_MAX; /* CP_COHER_SIZE */
            *flush_packet++ = 0u;         /* CP_COHER_BASE */
            *flush_packet++ = 0xAu;       /* POLL_INTERVAL */
            terakan_gfx_command_writer_emit_done(command_writer, flush_packet);
         }
      }

      /* TERAKAN_DEBUG_FORCE_R600_COMPUTE_DONE_SEQ: emit r600-GL's exact post-DISPATCH
       * sync sequence byte-for-byte, as captured by the LD_PRELOAD cs-dump of the
       * passing gl_multiview_probe (seq=0 preamble IB, local-idx 422-436):
       *   [422] SURFACE_SYNC    CP_COHER_CNTL=0x08800000  (TC_ACTION_ENA | SH_ACTION_ENA)
       *   [427] SET_CONFIG_REG  WAIT_UNTIL   = 0x00008100  (WAIT_3D_IDLE | WAIT_3D_IDLECLEAN)
       *   [430] EVENT_WRITE    FLUSH_AND_INV_CB_META (0x2E)
       *   [432] EVENT_WRITE    FLUSH_AND_INV_DB_META (0x2C)
       *   [434] EVENT_WRITE    CACHE_FLUSH_AND_INV_EVENT (0x16)
       *   [436] SURFACE_SYNC    CP_COHER_CNTL=0x1697FFC0  (CB0..CB11+DB dest bases
       *                                                    + TC/CB/DB/SMX_ACTION_ENA
       *                                                    + bits 20-22 engine opaque)
       *
       * Terakan's existing post-DISPATCH sequence uses BOTTOM_OF_PIPE_TS EOP fences
       * and a single terminal SURFACE_SYNC(0x9B87BFC0). Both should produce a
       * compute-retired + L2-invalidated HW state, but the specific sync-primitive
       * shape differs. This probe replaces nothing — it just appends r600's exact
       * sequence after the DISPATCH_DIRECT so HW sees r600's compute-done wave on
       * top of terakan's normal barrier. If `.15` begins rendering, the primitive
       * shape is causal; if not, sync-shape is non-causal and the bug is in
       * something else at the DRAW_INDIRECT consumption step. 19 dwords. Uses raw
       * hex for CP_COHER_CNTL because r600's 0x1697FFC0 sets bits 20-22 which have
       * no named field in evergreend.h and we want a verbatim match.
       */
      if (unlikely(getenv("TERAKAN_DEBUG_FORCE_R600_COMPUTE_DONE_SEQ") != NULL)) {
         uint32_t * r600_seq = terakan_gfx_command_writer_emit(command_writer, 19, false);
         if (r600_seq != NULL) {
            *r600_seq++ = PKT3(PKT3_SURFACE_SYNC, 4 - 1, 0);
            *r600_seq++ = 0x08800000u;    /* TC_ACTION_ENA | SH_ACTION_ENA */
            *r600_seq++ = UINT32_MAX;     /* CP_COHER_SIZE */
            *r600_seq++ = 0u;             /* CP_COHER_BASE */
            *r600_seq++ = 0xAu;           /* POLL_INTERVAL */
            *r600_seq++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
            *r600_seq++ = TERAKAN_CONFIG_REG_OFFSET(R_008040_WAIT_UNTIL);
            *r600_seq++ = 0x00008100u;
            *r600_seq++ = PKT3(PKT3_EVENT_WRITE, 1 - 1, 0);
            *r600_seq++ = EVENT_TYPE(EVENT_TYPE_FLUSH_AND_INV_CB_META) | EVENT_INDEX(0);
            *r600_seq++ = PKT3(PKT3_EVENT_WRITE, 1 - 1, 0);
            *r600_seq++ = EVENT_TYPE(EVENT_TYPE_FLUSH_AND_INV_DB_META) | EVENT_INDEX(0);
            *r600_seq++ = PKT3(PKT3_EVENT_WRITE, 1 - 1, 0);
            *r600_seq++ = EVENT_TYPE(EVENT_TYPE_CACHE_FLUSH_AND_INV_EVENT) | EVENT_INDEX(0);
            *r600_seq++ = PKT3(PKT3_SURFACE_SYNC, 4 - 1, 0);
            *r600_seq++ = 0x1697FFC0u;    /* CB0..CB11+DB dest bases + TC/CB/DB/SMX */
            *r600_seq++ = UINT32_MAX;     /* CP_COHER_SIZE */
            *r600_seq++ = 0u;             /* CP_COHER_BASE */
            *r600_seq++ = 0xAu;           /* POLL_INTERVAL */
            terakan_gfx_command_writer_emit_done(command_writer, r600_seq);
         }
      }

      /* TERAKAN_DEBUG_DUMP_SCRATCH: emit a CP-side sentinel just past the shader's write
       * span. BOTTOM_OF_PIPE_TS waits for the dispatch to drain, so the EOP write lands
       * strictly after any shader stores. Three discriminating outcomes in the dump:
       *   sentinel=0x5A5A5A5A, [0..scratch_size)≠DEADBEEF → shader + CP both ran.
       *   sentinel=0x5A5A5A5A, [0..scratch_size)=DEADBEEF → shader didn't fire / RAT misbound.
       *   sentinel=DEADBEEF                              → CP write didn't land (BO-coherence
       *                                                     or EOP path broken, dump is stale).
       * Gated on the probe env; adds a single relocated 7-dword PKT3 (6 dwords payload).
       */
      if (scratch_probe_enabled) {
         uint64_t const sentinel_va = scratch_va + scratch_size;
         uint32_t * eop_packet =
            terakan_gfx_command_writer_emit_with_bo(command_writer, 6, false, 1, 0, 1);
         if (eop_packet != NULL) {
            *eop_packet++ = PKT3(PKT3_EVENT_WRITE_EOP, 5 - 1, 0);
            *eop_packet++ = EVENT_TYPE(EVENT_TYPE_BOTTOM_OF_PIPE_TS) | EVENT_INDEX(5);
            uint32_t const * const eop_packet_address = eop_packet;
            *eop_packet++ = (uint32_t)sentinel_va;
            *eop_packet++ =
               ((sentinel_va >> 32) & 0xFFu) | EOP_DATA_SEL(EOP_DATA_SEL_VALUE_32BIT);
            *eop_packet++ = 0x5A5A5A5Au;
            *eop_packet++ = 0u;
            terakan_gfx_command_writer_add_relocation_for_40_bits(
               command_writer, &eop_packet, eop_packet_address, eop_packet_address + 1,
               TERASCALE_WDDM_PATCH_IDS_EVENT_WRITE_EOP_LO,
               TERASCALE_WDDM_PATCH_IDS_EVENT_WRITE_EOP_HI,
               terakan_bo_reference_writer_add_reference(
                  &command_writer->base.bo_reference_writer, scratch_bo, false, true,
                  TERAKAN_BO_PRIORITY_SHADER_RW_BUFFER));
            terakan_gfx_command_writer_emit_done(command_writer, eop_packet);
         }
      }

      /* TERAKAN_DEBUG_DUMP_SCRATCH: capture the scratch BO so the queue layer can dump its
       * CPU-visible contents after the compute IB completes (to verify the patcher wrote
       * valid VkDrawIndirectCommand data) and again just before the graphics IB submits
       * (CPU-side mutation cross-check). `dump_size` covers both the shader's write span
       * [0..scratch_size) and the CP sentinel tail at [scratch_size..scratch_size+3].
       * No-op when the env var is unset.
       */
      char label[sizeof(((struct terakan_debug_scratch_probe *)0)->label)];
      (void)snprintf(label, sizeof(label), "mv-indirect draws=%u views=%u", drawCount,
                     view_popcount);
      terakan_debug_attach_scratch_probe(command_writer, label, scratch_bo, scratch_mapping,
                                         dump_size);
   }

   /* --- 14. Restore graphics CB state; mark post-dispatch barriers. ------- */

   /* Roll back the per-slot CB_COLOR#1 data that was overwritten in step 9. If the slot
    * had been bound by the application before the dispatch, restore its bo/color/meta
    * directly; if it had never been bound, drop the slot's bit in `ever_written` so the
    * subsequent widen-and-emit in `_restore_cb_state_after_compute` doesn't re-emit our
    * stale scratch descriptor. See step 4a for the rationale. Also runs on the
    * dispatch-emit failure path so the caller's fallback graphics draw doesn't inherit
    * a corrupted CB slot 1 shadow.
    */
   if (saved_slot1_ever_written) {
      state->cb_color.bo[1] = saved_slot1_bo;
      state->cb_color.color[1] = saved_slot1_color;
      state->cb_color.meta[1] = saved_slot1_meta;
   } else {
      state->cb_color.ever_written &= (uint16_t)~(uint16_t)(1u << 1);
      state->cb_color.bo[1] = NULL;
   }

   terakan_hw_state_draw_restore_cb_state_after_compute(state);

   if (!dispatch_emitted) {
      return false;
   }

   /* The scratch UAV is consumed by the CP's indirect-command fetch, not by
    * another shader. split_for_draw_compute_switch(false) on the next graphics
    * draw already emits FLUSH_INV_CB_UAV | PARTIAL_FLUSH_CS | INV_TC/VC/SH; the
    * only extra action needed is SYNC_PFP_TO_ME so the PFP doesn't fetch
    * VkDrawIndirectCommand bytes before the ME has observed the RAT flush.
    */
   command_writer->pending_barrier_actions |= TERAKAN_BARRIER_ACTION_SYNC_PFP_TO_ME;

   *scratch_bo_out = scratch_bo;
   *scratch_va_out = scratch_va;
   *scratch_stride_out = scratch_stride_bytes;
   return true;
}
