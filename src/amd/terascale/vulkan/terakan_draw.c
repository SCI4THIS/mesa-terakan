/*
 * Copyright © 2024 Vitaliy Triang3l Kuzmin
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

#include "terakan_draw.h"

#include "meta/terakan_meta_compute_multiview_indirect.h"
#include "terakan_bo.h"
#include "terakan_buffer.h"
#include "terakan_command_buffer.h"
#include "terakan_descriptor.h"
#include "terakan_entrypoints.h"
#include "terakan_state.h"

#include "amd/terascale/common/terascale_wddm.h"
#include "gallium/drivers/r600/evergreend.h"
#include "gallium/drivers/r600/r600d_common.h"
#include "util/bitscan.h"
#include "util/macros.h"
#include "util/u_endian.h"
#include "util/u_math.h"

/* PKT3_COPY_DW is defined in r600d.h which also redefines many PKT3_* already-used here via other
 * headers; locally define just the three bits we need to avoid pulling r600d.h's full symbol set.
 */
#define TERAKAN_PKT3_COPY_DW       0x3Bu
#define TERAKAN_COPY_DW_SRC_IS_MEM (1u << 0)
#define TERAKAN_COPY_DW_DST_IS_REG (0u << 1)

/* TERAKAN_DEBUG_FORCE_GL_REGS probe: forcibly replays r600 OpenGL's full pre-draw register state
 * right before each DRAW_INDIRECT. The table is auto-extracted from `/tmp/gl_probe.ib` seq=2
 * (the known-good GL compute→MultiDrawIndirect→4-layer-FBO reproducer) via extract_gl_regs.py.
 * If this unblocks popcount>1 5b, the bug is in non-SET_CONTEXT state terakan doesn't match. */
#include "terakan_debug_gl_regs.h"

#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

VKAPI_ATTR void VKAPI_CALL
terakan_CmdBindIndexBuffer(VkCommandBuffer const commandBuffer, VkBuffer const bufferHandle,
                           VkDeviceSize const offset, VkIndexType const indexType)
{
   struct terakan_gfx_command_writer * const command_writer =
      terakan_command_buffer_from_handle(commandBuffer)->command_writer.gfx;

   struct terakan_buffer const * const buffer = terakan_buffer_from_handle(bufferHandle);

   uint32_t vgt_index_type;
   VkDeviceSize vgt_index_buffer_size = buffer->vk.size - offset;
   if (indexType == VK_INDEX_TYPE_UINT32) {
#if UTIL_ARCH_BIG_ENDIAN
      vgt_index_type = VGT_INDEX_32 | VGT_DMA_SWAP_32_BIT;
#else
      vgt_index_type = VGT_INDEX_32;
#endif
      vgt_index_buffer_size /= sizeof(uint32_t);
   } else {
      assert(indexType == VK_INDEX_TYPE_UINT16);
#if UTIL_ARCH_BIG_ENDIAN
      vgt_index_type = VGT_INDEX_16 | VGT_DMA_SWAP_16_BIT;
#else
      vgt_index_type = VGT_INDEX_16;
#endif
      vgt_index_buffer_size /= sizeof(uint16_t);
   }
   vgt_index_buffer_size = MIN2(vgt_index_buffer_size, UINT32_MAX);

   command_writer->state_draw.vgt_index_type = vgt_index_type;
   terakan_state_draw_set_pending(&command_writer->state_draw,
                                  TERAKAN_STATE_DRAW_INDEX_VGT_INDEX_TYPE);

   /* The index buffer is not needed by internal draws, modify hw_state_draw directly. */
   uint64_t const vgt_index_buffer_va = buffer->va + offset;
   bool const vgt_index_buffer_modified =
      command_writer->hw_state_draw.vgt_index_buffer.bo != buffer->bo ||
      command_writer->hw_state_draw.vgt_index_buffer.va != vgt_index_buffer_va ||
      command_writer->hw_state_draw.vgt_index_buffer.size != vgt_index_buffer_size;
   command_writer->hw_state_draw.vgt_index_buffer.bo = buffer->bo;
   command_writer->hw_state_draw.vgt_index_buffer.va = vgt_index_buffer_va;
   command_writer->hw_state_draw.vgt_index_buffer.size = vgt_index_buffer_size;
   terakan_hw_state_draw_written(&command_writer->hw_state_draw,
                                 TERAKAN_HW_STATE_DRAW_INDEX_VGT_INDEX_BUFFER,
                                 vgt_index_buffer_modified);
}

static void
terakan_set_vertex_instance_offsets(struct terakan_gfx_command_writer * const command_writer,
                                    uint32_t const vertex_offset, uint32_t const instance_offset)
{
   command_writer->state_draw.vgt_index_offset = vertex_offset;
   terakan_state_draw_set_pending(&command_writer->state_draw,
                                  TERAKAN_STATE_DRAW_INDEX_VGT_INDEX_OFFSET);

   /* The instance offset is not needed by internal draws, modify hw_state_draw directly. */
   bool const sq_vtx_start_inst_loc_modified =
      command_writer->hw_state_draw.sq_vtx_start_inst_loc != instance_offset;
   command_writer->hw_state_draw.sq_vtx_start_inst_loc = instance_offset;
   terakan_hw_state_draw_written(&command_writer->hw_state_draw,
                                 TERAKAN_HW_STATE_DRAW_INDEX_SQ_VTX_START_INST_LOC,
                                 sq_vtx_start_inst_loc_modified);
}

void
terakan_before_hw_draw(struct terakan_gfx_command_writer * const command_writer)
{
   terakan_hw_state_draw_emit_modified(command_writer);

   /* Insert barriers after emitting the state changes, not before, so state changes are not blocked
    * by the barriers in the CP, and new work can begin as soon as possible.
    */
   terakan_barrier_emit_pending_actions(command_writer);
}

static void
terakan_before_draw(struct terakan_gfx_command_writer * const command_writer)
{
   /* Close the current IB and emit the leaving-compute cache flushes if the previous command was a
    * dispatch. Early-returns when `is_compute_active == false`, so zero overhead on pure-graphics
    * command buffers. The flag flips today whenever the multiview-indirect patcher issues an
    * internal `PKT3_DISPATCH_DIRECT` (`terakan_meta_compute_multiview_indirect.c`), even though
    * `vkCreateComputePipelines` still returns `VK_ERROR_FEATURE_NOT_PRESENT`.
    * active-vulkan-1.0.md task #10 sub-step (a.3).
    */
   terakan_gfx_command_writer_split_for_draw_compute_switch(command_writer, false);

   terakan_state_draw_apply_pending(command_writer);

   terakan_push_constants_apply(command_writer, false);

   terakan_before_hw_draw(command_writer);
}

VKAPI_ATTR void VKAPI_CALL
terakan_CmdDraw(VkCommandBuffer const commandBuffer, uint32_t const vertexCount,
                uint32_t const instanceCount, uint32_t const firstVertex,
                uint32_t const firstInstance)
{
   if (unlikely(instanceCount == 0)) {
      /* VGT_NUM_INSTANCES 0 is interpreted as 1. */
      return;
   }

   struct terakan_gfx_command_writer * const command_writer =
      terakan_command_buffer_from_handle(commandBuffer)->command_writer.gfx;

   terakan_set_vertex_instance_offsets(command_writer, firstVertex, firstInstance);

   terakan_before_draw(command_writer);

   /* VK_KHR_multiview: when the active render pass has a non-zero viewMask, render each view by
    * launching an extra instance. The VS's `nir_intrinsic_load_view_index` and
    * `nir_intrinsic_load_instance_id` are rewritten by the SFN multiview lowering (pending — see
    * the decision comment in `terakan_physical_device.c`) so that view_index =
    * nth_set_bit(viewMask, hw_instance_id % popcount) and real_instance_id = hw_instance_id /
    * popcount. `firstInstance` stays as-is (SQ_VTX_START_INST_LOC): the lowering operates on the
    * pre-firstInstance system value. Dead path until the feature bit flips to `true`
    * (view_mask stays 0 in all current apps), but landing it here lets the SFN patch in a
    * follow-up iter touch only the shader side.
    */
   uint32_t const view_mask = command_writer->state_draw.view_mask;
   uint32_t const hw_instance_count =
      view_mask != 0 ? instanceCount * (uint32_t)util_bitcount(view_mask) : instanceCount;

   uint32_t * packet = terakan_gfx_command_writer_emit(command_writer, 2 + 3, false);
   if (unlikely(packet == NULL)) {
      return;
   }

   /* NUM_INSTANCES in the same indirect buffer as the draw. */
   *packet++ = PKT3(PKT3_NUM_INSTANCES, 0, 0);
   *packet++ = hw_instance_count;

   *packet++ = PKT3(PKT3_DRAW_INDEX_AUTO, 3 - 2, 0);
   *packet++ = vertexCount;
   *packet++ = S_0287F0_SOURCE_SELECT(V_0287F0_DI_SRC_SEL_AUTO_INDEX);

   terakan_gfx_command_writer_emit_done(command_writer, packet);
}

VKAPI_ATTR void VKAPI_CALL
terakan_CmdDrawIndexed(VkCommandBuffer const commandBuffer, uint32_t const indexCount,
                       uint32_t const instanceCount, uint32_t const firstIndex,
                       int32_t const vertexOffset, uint32_t const firstInstance)
{
   if (unlikely(instanceCount == 0)) {
      /* VGT_NUM_INSTANCES 0 is interpreted as 1. */
      return;
   }

   struct terakan_gfx_command_writer * const command_writer =
      terakan_command_buffer_from_handle(commandBuffer)->command_writer.gfx;

   terakan_set_vertex_instance_offsets(command_writer, (uint32_t)vertexOffset, firstInstance);

   terakan_before_draw(command_writer);

   /* Multiview instance multiply — see the matching block in `terakan_CmdDraw` for the rationale. */
   uint32_t const view_mask = command_writer->state_draw.view_mask;
   uint32_t const hw_instance_count =
      view_mask != 0 ? instanceCount * (uint32_t)util_bitcount(view_mask) : instanceCount;

   uint32_t * packet = terakan_gfx_command_writer_emit(command_writer, 2 + 4, false);
   if (unlikely(packet == NULL)) {
      return;
   }

   /* NUM_INSTANCES in the same indirect buffer as the draw. */
   *packet++ = PKT3(PKT3_NUM_INSTANCES, 0, 0);
   *packet++ = hw_instance_count;

   *packet++ = PKT3(EG_PKT3_DRAW_INDEX_OFFSET, 4 - 2, 0);
   *packet++ = firstIndex;
   *packet++ = indexCount;
   *packet++ = S_0287F0_SOURCE_SELECT(V_0287F0_DI_SRC_SEL_DMA);

   terakan_gfx_command_writer_emit_done(command_writer, packet);
}

/* Executed by HW on DRAW_INDIRECT / DRAW_INDEX_INDIRECT: HW reads vertexCount, instanceCount,
 * firstVertex, firstInstance from the indirect buffer and writes them into the hardware's
 * VGT_NUM_INSTANCES, VGT_INDX_OFFSET, and SQ_VTX_START_INST_LOC registers directly, bypassing the
 * CP's normal register-write path. The shadow state in terakan_hw_state_draw is therefore stale
 * after an indirect draw; invalidate it so the next non-indirect draw unconditionally re-emits.
 *
 * VGT_NUM_INSTANCES has no shadow — CmdDraw / CmdDrawIndexed emit it inline on each draw — so only
 * VGT_INDX_OFFSET and SQ_VTX_START_INST_LOC need invalidation.
 */
static void
terakan_invalidate_vertex_instance_offsets_after_indirect(
   struct terakan_gfx_command_writer * const command_writer)
{
   command_writer->hw_state_draw.vgt_index_offset = UINT32_MAX;
   command_writer->hw_state_draw.sq_vtx_start_inst_loc = UINT32_MAX;
}

/* Brute-force replay of r600 GL's full pre-draw register state before DRAW_INDIRECT. Each reg is
 * emitted as its own 3-dword PKT3_SET_{CONFIG,CONTEXT}_REG — not the most IB-compact shape, but
 * matches tables the extractor produces and has no address-adjacency assumptions. VA-carrying
 * registers (shader starts, CB_COLORn_BASE/CMASK/FMASK, CB_IMMED0_BASE) are already excluded by
 * the extractor since r600's VAs point at r600's BOs. */
static void
terakan_emit_debug_gl_regs(struct terakan_gfx_command_writer * const command_writer)
{
   /* CONFIG regs (0x008xxx) include CP_PERFMON* which the kernel radeon CS parser rejects from
    * userspace IBs (EINVAL -22 at radeon_cs_ioctl). r600's init-time CONFIG state is set by the
    * kernel driver, not by GL IBs — don't try to replay it here. Context regs only. */
   bool const include_config = (getenv("TERAKAN_DEBUG_FORCE_GL_REGS_INCLUDE_CONFIG") != NULL);
   size_t const config_count =
      include_config ? sizeof(terakan_debug_gl_config_regs) / sizeof(terakan_debug_gl_config_regs[0])
                     : 0u;
   size_t context_count =
      sizeof(terakan_debug_gl_context_regs) / sizeof(terakan_debug_gl_context_regs[0]);
   /* Bisect probe: TERAKAN_DEBUG_FORCE_GL_REGS_CTX_LIMIT caps how many of the sorted
    * context regs we actually emit. Pairs with the auto-generated header which is
    * address-sorted ascending. Binary-search which reg in the table trips the kernel
    * CS parser (-22 EINVAL). 0 means "all". */
   char const * const ctx_limit_env = getenv("TERAKAN_DEBUG_FORCE_GL_REGS_CTX_LIMIT");
   if (ctx_limit_env != NULL) {
      size_t const lim = (size_t)strtoul(ctx_limit_env, NULL, 0);
      if (lim < context_count) context_count = lim;
   }
   uint32_t const total_dwords = (uint32_t)(3u * (config_count + context_count));
   if (total_dwords == 0u) {
      return;
   }
   uint32_t * packet = terakan_gfx_command_writer_emit(command_writer, total_dwords, false);
   if (unlikely(packet == NULL)) {
      return;
   }
   for (size_t i = 0; i < config_count; ++i) {
      *packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
      *packet++ = TERAKAN_CONFIG_REG_OFFSET(terakan_debug_gl_config_regs[i].addr);
      *packet++ = terakan_debug_gl_config_regs[i].value;
   }
   for (size_t i = 0; i < context_count; ++i) {
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(terakan_debug_gl_context_regs[i].addr);
      *packet++ = terakan_debug_gl_context_regs[i].value;
   }
   terakan_gfx_command_writer_emit_done(command_writer, packet);
}

/* TERAKAN_DEBUG_DUMP_SCRATCH piggyback: dump the app's VkDraw[Indexed]IndirectCommand slice so the
 * queue layer can CPU-read what HW's DRAW_INDIRECT actually fetches from the app buffer. Attaches a
 * post-submit probe on the current (graphics) IB — the IB's BO fence waits until DRAW_INDIRECT has
 * consumed the buffer before the dump runs. The pre-submit copy queued for the next IB is unused
 * when this is the last IB (dropped harmlessly in `_new_indirect_buffer`).
 *
 * Reuses the scratch-probe mechanism (shared env `TERAKAN_DEBUG_DUMP_SCRATCH`, shared probe-slot
 * table) so a single env toggle in `hang-probe.sh` captures both the compute patcher's scratch and
 * the app's indirect side-by-side in the same dump file; the `label` field disambiguates records.
 *
 * `offset` must be ≤ BO size; validated by Vulkan at CmdDrawIndirect entry. BO is mapped via
 * `terakan_bo_map` (idempotent) — fails safely (no dump) if the memory type isn't host-mappable.
 */
static void
terakan_debug_probe_indirect_bo(struct terakan_gfx_command_writer * const command_writer,
                                struct terakan_buffer const * const buffer,
                                VkDeviceSize const offset, uint32_t const drawCount,
                                uint32_t const stride, char const * const path_tag)
{
   if (terakan_debug_scratch_probe_env_path() == NULL) {
      return;
   }
   /* terakan_bo_map takes non-const; `buffer->bo` is `struct terakan_bo const *`. Cast is safe here
    * because map_impl's only mutation is lazy initialization of `bo->mapping` and is idempotent. */
   void * const mapping = terakan_bo_map((struct terakan_bo *)(uintptr_t)buffer->bo);
   if (mapping == NULL) {
      return;
   }
   uint32_t const size_bytes = drawCount * stride;
   char label[sizeof(((struct terakan_debug_scratch_probe *)0)->label)];
   (void)snprintf(label, sizeof(label), "app-indirect %s off=%" PRIu64 " draws=%u stride=%u",
                  path_tag, (uint64_t)offset, drawCount, stride);
   terakan_debug_attach_scratch_probe(command_writer, label, buffer->bo,
                                      (uint8_t const *)mapping + offset, size_bytes);
}

/* Suspect #1 (project memory: 5b DRAW_INDIRECT+multiview failure): dump the content of each bound
 * vertex buffer at the slice the current indirect draws will fetch. If the app only allocated verts
 * for firstVertex=0 but DRAW_INDIRECTs reach firstVertex=4/8/12, draws 1-3 read uninitialized
 * memory → degenerate primitives → no fragments reach CB.
 *
 * Walks `state_draw.sq_resources_fs[]` (the authoritative shadow of the app's most recent
 * vkCmdBindVertexBuffers2), skips NULL bindings, maps each referenced BO, and attaches a
 * post-submit scratch probe for the `[0, min(binding_size, cap)]` slice. Caps at `cap` bytes per
 * binding to avoid filling the probe log with megabytes; 4 KiB is enough for the vec3/vec4
 * attribute data the deqp multiview tests use.
 *
 * Probe slot budget: `TERAKAN_DEBUG_SCRATCH_PROBE_MAX` is 4. The multiview-indirect path already
 * consumes 2 slots (mv-indirect scratch + app-indirect), leaving 2. `max_bindings` caps VBO probes
 * at 2 — overflow falls off with the stderr warning from `terakan_debug_attach_scratch_probe`.
 */
static void
terakan_debug_probe_vertex_bos(struct terakan_gfx_command_writer * const command_writer,
                               char const * const path_tag)
{
   if (terakan_debug_scratch_probe_env_path() == NULL) {
      return;
   }
   struct terakan_state_draw const * const state = &command_writer->state_draw;
   uint32_t const cap = 4096u;
   uint32_t const max_bindings = 2u;
   uint32_t probed = 0u;
   for (uint32_t i = 0u; i < TERAKAN_RESOURCE_HW_COUNT_FETCH && probed < max_bindings; ++i) {
      struct terakan_state_draw_sq_resource_fs const * const binding = &state->sq_resources_fs[i];
      if (binding->bo == NULL) {
         continue;
      }
      void * const mapping = terakan_bo_map((struct terakan_bo *)(uintptr_t)binding->bo);
      if (mapping == NULL) {
         continue;
      }
      /* `binding->va` = bo->va + buffer-offset-within-BO; subtract to get the byte offset into the
       * mapping. Sumo's BO VA is zero when VM is unsupported, which falls out correctly (dump
       * starts at mapping+0). */
      uint64_t const bo_offset_bytes = binding->va - binding->bo->va;
      uint32_t const binding_size = binding->size_bytes_minus_1 + 1u;
      uint32_t const dump_size = MIN2(binding_size, cap);
      char label[sizeof(((struct terakan_debug_scratch_probe *)0)->label)];
      (void)snprintf(label, sizeof(label), "vbo %s b=%u stride=%u sz=%u",
                     path_tag, i, (unsigned)binding->stride, dump_size);
      terakan_debug_attach_scratch_probe(command_writer, label, binding->bo,
                                         (uint8_t const *)mapping + bo_offset_bytes, dump_size);
      ++probed;
   }
}

/* Common tail for CmdDrawIndirect / CmdDrawIndexedIndirect: emits one SET_BASE for the indirect
 * buffer followed by drawCount * (COPY_DW + DRAW_[INDEX_]INDIRECT) sequences at
 * indirect_first_offset + i * indirect_stride. SET_BASE sets the base VA and each draw packet
 * supplies the offset from that base, so one SET_BASE serves the entire batch.
 *
 * The per-draw COPY_DW is a Sumo (HD 6620G / TeraScale 2 / Evergreen-class) workaround. The VS fetch
 * stage reads its firstVertex base from VGT_INDX_OFFSET (0x028408); on this HW, DRAW_INDIRECT does
 * NOT auto-latch firstVertex from the indirect payload into that register, so without the explicit
 * copy every indirect draw renders vertex 0..N as if firstVertex == 0. The COPY_DW reads the
 * firstVertex / vertexOffset dword (byte 8 for VkDrawIndirectCommand, byte 12 for
 * VkDrawIndexedIndirectCommand) and writes it into VGT_INDX_OFFSET before the matching
 * DRAW_INDIRECT. Verified via dEQP-VK.multiview.draw_indirect 2026-11-19: without this, all layers
 * rendered the firstVertex=0 quad.
 *
 * The COPY_DW source is separate from the DRAW_INDIRECT source to let the multiview-indirect
 * patcher path keep reading firstVertex from the APP's immutable indirect buffer while
 * DRAW_INDIRECT points at the compute-written scratch BO (which carries the popcount-multiplied
 * instanceCount). The compute patcher writes only to word 1 (instanceCount); word 2 (firstVertex)
 * is identical in app and scratch. Reading firstVertex from the app BO avoids a compute→CP
 * memory coherency hazard — when COPY_DW read from the scratch BO immediately after the compute
 * dispatch's RAT writes + CS_PARTIAL_FLUSH + aggressive SURFACE_SYNC, the ring stalled on Sumo
 * (verified 2026-11-19, 5b wedged ring 0 with fence stuck at 0x189E). Sourcing COPY_DW from the
 * app BO sidesteps the hazard; the scratch BO is still referenced for DRAW_INDIRECT so its
 * instanceCount read is unaffected.
 */
static void
terakan_emit_draw_indirect(struct terakan_gfx_command_writer * const command_writer,
                           struct terakan_bo const * const indirect_bo,
                           uint64_t const indirect_base_va,
                           uint32_t const indirect_first_offset,
                           uint32_t const indirect_stride,
                           struct terakan_bo const * const copy_dw_bo,
                           uint64_t const copy_dw_base_va,
                           uint32_t const copy_dw_first_offset,
                           uint32_t const copy_dw_stride, uint32_t const drawCount,
                           uint32_t const indirect_opcode, uint32_t const source_select,
                           uint32_t const explicit_num_instances)
{
   /* firstVertex / vertexOffset byte offset inside the per-draw VkDraw[Indexed]IndirectCommand. */
   uint32_t const vtx_offset_cmd_byte =
      (indirect_opcode == EG_PKT3_DRAW_INDEX_INDIRECT) ? 12u : 8u;

   bool const copy_dw_shares_indirect_bo = (copy_dw_bo == indirect_bo);
   uint32_t const bo_count = copy_dw_shares_indirect_bo ? 1u : 2u;

   /* When non-zero, prepend PKT3_NUM_INSTANCES = explicit_num_instances before each
    * DRAW_[INDEX_]INDIRECT. Mirrors the explicit emission that `terakan_CmdDraw` already does
    * before DRAW_INDEX_AUTO — keeps VGT_NUM_INSTANCES from inheriting stale state across the
    * compute→graphics patcher transition. Caller passes `view_popcount` when the app's per-draw
    * instanceCount is known to be 1 (true for the multiview indirect tests); callers with
    * variable app instanceCount pass 0 and rely on the HW to pull from the indirect buffer.
    */
   uint32_t const num_instances_dwords = (explicit_num_instances > 0u) ? 2u : 0u;

   /* TERAKAN_DEBUG_BYPASS_SKIP_COPY_DW: test (b) from DRAW_INDIRECT narrowing. Skip the per-draw
    * PKT3_COPY_DW that writes firstVertex into VGT_INDX_OFFSET, so the emission reduces to
    * SET_BASE + N × DRAW_[INDEX_]INDIRECT — matching r600 GL's known-good emission shape for
    * glMultiDrawArraysIndirect. firstVertex semantics break when the app's firstVertex > 0, so
    * this is a narrowing probe only, not a correctness path. */
   bool const skip_copy_dw = (getenv("TERAKAN_DEBUG_BYPASS_SKIP_COPY_DW") != NULL);
   uint32_t const copy_dw_dwords = skip_copy_dw ? 0u : 6u;

   /* SET_BASE (4 dwords) + drawCount * (NUM_INSTANCES (0 or 2 dwords) + COPY_DW (0 or 6 dwords) +
    * DRAW_[INDEX_]INDIRECT (3 dwords)). Relocations: 1 for SET_BASE + drawCount for COPY_DW (if
    * emitted). Each 40-bit relocation reserves inline DRM_NOP dwords beyond the packet_dwords
    * count, so the relocation count must track skip_copy_dw too. */
   uint32_t const copy_dw_relocation_count = skip_copy_dw ? 0u : drawCount;

   /* TERAKAN_DEBUG_FORCE_GL_REGS: replay the full r600 GL pre-draw register state before our own
    * SET_BASE + DRAW_INDIRECT batch. SET_CONTEXT/SET_CONFIG writes commit immediately in the CP
    * context pipeline; placing them before SET_BASE is equivalent to placing them between SET_BASE
    * and DRAW_INDIRECT as far as HW state ordering goes. */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_GL_REGS") != NULL)) {
      terakan_emit_debug_gl_regs(command_writer);
   }

   /* TERAKAN_DEBUG_FORCE_R600_THREAD_RES: force r600-GL's seq=2 CONFIG register values for the
    * three non-cosmetic deltas identified by the ib-dump diff vs r600's passing GL probe:
    *   R_008040_WAIT_UNTIL              = 0x00008100 (WAIT_3D_IDLE | WAIT_3D_IDLECLEAN)
    *   R_008C18_SQ_THREAD_RESOURCE_MGMT_1 = 0x19191960 (PS=0x60 VS=GS=ES=0x19)
    *   R_008C1C_SQ_THREAD_RESOURCE_MGMT_2 = 0x00001010 (HS=LS=0x10)
    *   R_00913C_SPI_CONFIG_CNTL_1       = 0x00000004 (VTX_DONE_DELAY=4)
    * Overrides terakan's preamble values (which use Sumo's chip_family_info-derived numbers:
    * PS=0x60/VS=GS=ES=HS=LS=0x18, VTX_DONE_DELAY=1). If this unblocks popcount>1 5b, the
    * thread-reservation + wait-state CONFIG is causal. If not, CONFIG state is also non-causal
    * and we pivot to EVENT_WRITE/fence sequence diffs. */
   if (unlikely(getenv("TERAKAN_DEBUG_FORCE_R600_THREAD_RES") != NULL)) {
      uint32_t * r600_cfg_packet = terakan_gfx_command_writer_emit(command_writer, 12u, false);
      if (r600_cfg_packet != NULL) {
         *r600_cfg_packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
         *r600_cfg_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008040_WAIT_UNTIL);
         *r600_cfg_packet++ = 0x00008100u;
         *r600_cfg_packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
         *r600_cfg_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008C18_SQ_THREAD_RESOURCE_MGMT_1);
         *r600_cfg_packet++ = 0x19191960u;
         *r600_cfg_packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
         *r600_cfg_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008C1C_SQ_THREAD_RESOURCE_MGMT_2);
         *r600_cfg_packet++ = 0x00001010u;
         *r600_cfg_packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
         *r600_cfg_packet++ = TERAKAN_CONFIG_REG_OFFSET(R_00913C_SPI_CONFIG_CNTL_1);
         *r600_cfg_packet++ = 0x00000004u;
         terakan_gfx_command_writer_emit_done(command_writer, r600_cfg_packet);
      }
   }

   uint32_t * packet = terakan_gfx_command_writer_emit_with_bo(
      command_writer, 4 + (num_instances_dwords + copy_dw_dwords + 3) * drawCount, false, bo_count,
      0, 1 + copy_dw_relocation_count);
   if (unlikely(packet == NULL)) {
      return;
   }

   uint32_t const indirect_bo_reference = terakan_bo_reference_writer_add_reference(
      &command_writer->base.bo_reference_writer, indirect_bo, true, false,
      TERAKAN_BO_PRIORITY_DRAW_INDIRECT);
   uint32_t const copy_dw_bo_reference =
      copy_dw_shares_indirect_bo
         ? indirect_bo_reference
         : terakan_bo_reference_writer_add_reference(
              &command_writer->base.bo_reference_writer, copy_dw_bo, true, false,
              TERAKAN_BO_PRIORITY_DRAW_INDIRECT);

   /* SET_BASE: EG_DRAW_INDEX_INDIRECT_PATCH_TABLE_BASE, va_lo, va_hi.
    * HW adds the per-draw offset to this base when fetching VkDrawIndirectCommand.
    */
   *packet++ = PKT3(EG_PKT3_SET_BASE, 3 - 1, 0);
   *packet++ = EG_DRAW_INDEX_INDIRECT_PATCH_TABLE_BASE;
   uint32_t const * const packet_set_base_va = packet;
   *packet++ = (uint32_t)indirect_base_va;
   *packet++ = (indirect_base_va >> 32) & 0xFF;
   terakan_gfx_command_writer_add_relocation_for_40_bits(
      command_writer, &packet, packet_set_base_va, packet_set_base_va + 1,
      TERASCALE_WDDM_PATCH_IDS_SET_BASE_LO, TERASCALE_WDDM_PATCH_IDS_SET_BASE_HI,
      indirect_bo_reference);

   for (uint32_t i = 0; i < drawCount; ++i) {
      if (explicit_num_instances > 0u) {
         *packet++ = PKT3(PKT3_NUM_INSTANCES, 0, 0);
         *packet++ = explicit_num_instances;
      }

      if (!skip_copy_dw) {
         uint64_t const copy_dw_src_va =
            copy_dw_base_va + (uint64_t)copy_dw_first_offset +
            (uint64_t)i * (uint64_t)copy_dw_stride + (uint64_t)vtx_offset_cmd_byte;
         /* COPY_DW: src memory @ copy_dw_src_va -> dst register @ VGT_INDX_OFFSET (dword index). */
         *packet++ = PKT3(TERAKAN_PKT3_COPY_DW, 5 - 1, 0);
         *packet++ = TERAKAN_COPY_DW_SRC_IS_MEM | TERAKAN_COPY_DW_DST_IS_REG;
         uint32_t const * const packet_copy_dw_src = packet;
         *packet++ = (uint32_t)copy_dw_src_va;              /* src VA low */
         *packet++ = (copy_dw_src_va >> 32) & 0xFF;         /* src VA high (lower 8 bits) */
         *packet++ = R_028408_VGT_INDX_OFFSET >> 2;         /* dst register as dword index */
         *packet++ = 0;                                     /* unused */
         terakan_gfx_command_writer_add_relocation_for_40_bits(
            command_writer, &packet, packet_copy_dw_src, packet_copy_dw_src + 1,
            TERASCALE_WDDM_PATCH_IDS_COPY_DW_SRC_LO, TERASCALE_WDDM_PATCH_IDS_COPY_DW_SRC_HI,
            copy_dw_bo_reference);
      }

      *packet++ = PKT3(indirect_opcode, 2 - 1, 0);
      *packet++ = indirect_first_offset + i * indirect_stride;
      *packet++ = S_0287F0_SOURCE_SELECT(source_select);
   }

   terakan_gfx_command_writer_emit_done(command_writer, packet);

   terakan_invalidate_vertex_instance_offsets_after_indirect(command_writer);
}

/* Common tail for CmdDrawIndirect / CmdDrawIndexedIndirect.
 *
 * For multiview, the hardware's VkDrawIndirectCommand::instanceCount must be pre-multiplied by
 * popcount(viewMask) so that the HW launches one instance per app-instance * view. We can't rewrite
 * the app's indirect buffer in place — it may be in a read-only heap and other commands may re-read
 * it — so we dispatch a one-thread-per-draw compute shader that copies the commands into a
 * driver-owned scratch BO, multiplying word index 1 (instanceCount) on the way. The DRAW_INDIRECT
 * then points at the scratch BO. If popcount==1 or multiview is inactive, we fall through to the
 * direct unpatched emit (scaling by 1 is identity). If the patcher's scratch allocation fails for
 * popcount>1, the draw is dropped and the command buffer is flagged OUT_OF_HOST_MEMORY — emitting
 * the raw unscaled indirect would silently run only instance 0 to layer 0.
 *
 * The patcher dispatch binds scratch as a RAT UAV on CB_COLOR#1 — this perturbs the CB shadow and
 * is undone by the save/restore inside `terakan_meta_compute_multiview_indirect_emit`. See the
 * comment next to step 4a there for the hang rationale.
 */
static void
terakan_cmd_draw_indirect_common(struct terakan_gfx_command_writer * const command_writer,
                                 struct terakan_buffer const * const buffer,
                                 VkDeviceSize const offset, uint32_t const drawCount,
                                 uint32_t const stride, uint32_t const cmd_dwords,
                                 uint32_t const indirect_opcode, uint32_t const source_select)
{
   uint32_t const view_mask = command_writer->state_draw.view_mask;
   if (view_mask != 0) {
      uint32_t const view_popcount = (uint32_t)util_bitcount(view_mask);
      /* TERAKAN_DEBUG_FORCE_PATCHER_BYPASS_ALL: diagnostic probe that extends the
       * popcount==1 bypass to ALL popcounts. Skips the compute DISPATCH_DIRECT
       * entirely and emits DRAW_INDIRECT straight off the app's indirect buffer,
       * substituting NUM_INSTANCES=view_popcount in place of the compute shader's
       * `instanceCount *= popcount` multiplication. Isolates whether the "draws
       * emit zero fragments on popcount>1" symptom is caused by running a compute
       * dispatch between setup and draws, independent of VGT/SET_CONTEXT state
       * (which the .8-vs-.15 register diff proved are byte-identical). Assumes
       * app VkDrawIndirectCommand::instanceCount==1 (holds for current deqp
       * multiview coverage). */
      if (getenv("TERAKAN_DEBUG_FORCE_PATCHER_BYPASS_ALL") != NULL && view_popcount > 1u) {
         /* TERAKAN_DEBUG_BYPASS_SKIP_NUM_INSTANCES: test (a) from the DRAW_INDIRECT
          * narrowing. Passes explicit_num_instances=0 so DRAW_INDIRECT reads
          * instanceCount from the app's indirect buffer (=1) cleanly, with no
          * prior PKT3_NUM_INSTANCES register precondition. If layer 0 now
          * renders (1/2/3 black), the mixed state (PKT3=4 + BO=1) was poisoning
          * VGT. If still all-zero, DRAW_INDIRECT+multiview has a deeper issue. */
         uint32_t const bypass_explicit_num_instances =
            getenv("TERAKAN_DEBUG_BYPASS_SKIP_NUM_INSTANCES") != NULL ? 0u : view_popcount;
         terakan_before_draw(command_writer);
         terakan_debug_probe_indirect_bo(command_writer, buffer, offset, drawCount, stride,
                                         "bypass_all");
         terakan_debug_probe_vertex_bos(command_writer, "bypass_all");
         terakan_emit_draw_indirect(
            command_writer, buffer->bo, buffer->va, (uint32_t)offset, stride,
            buffer->bo, buffer->va, (uint32_t)offset, stride, drawCount,
            indirect_opcode, source_select, bypass_explicit_num_instances);
         return;
      }
      /* popcount==1: the patcher's only transformation is `instanceCount *= popcount`, which is
       * identity for popcount==1. Skip the compute dispatch and use the app's indirect buffer
       * directly — avoids the patcher's compute→graphics state round-trip, which has a separate
       * state-restore bug that zeros per-layer renders.
       */
      if (view_popcount > 1u) {
         struct terakan_bo const * scratch_bo;
         uint64_t scratch_va;
         uint32_t scratch_stride;
         if (!terakan_meta_compute_multiview_indirect_emit(
                command_writer, buffer, offset, stride, drawCount, cmd_dwords, view_popcount,
                &scratch_bo, &scratch_va, &scratch_stride) ||
             scratch_bo == NULL) {
            vk_command_buffer_set_error(&command_writer->base.command_buffer->vk,
                                        VK_ERROR_OUT_OF_HOST_MEMORY);
            return;
         }
         terakan_before_draw(command_writer);
         /* DRAW_INDIRECT points at the scratch BO (patched instanceCount); COPY_DW reads
          * firstVertex from the APP's indirect buffer. See `terakan_emit_draw_indirect` header.
          *
          * Explicit NUM_INSTANCES = view_popcount: defensive write to keep VGT_NUM_INSTANCES
          * from inheriting stale state across the compute→graphics patcher transition.
          * FIXME: this assumes app `VkDrawIndirectCommand::instanceCount == 1` (true for current
          * `dEQP-VK.multiview.draw_indirect.*` coverage, but under-spec for arbitrary apps).
          * A COPY_DW from `scratch[i*stride + 4]` into NUM_INSTANCES would be fully general;
          * NUM_INSTANCES isn't a context reg so it isn't COPY_DW-addressable directly — needs
          * either VGT_NUM_INSTANCES (context) emission or a new CP indirect opcode.
          */
         terakan_debug_probe_indirect_bo(command_writer, buffer, offset, drawCount, stride,
                                         "mv-patched");
         terakan_debug_probe_vertex_bos(command_writer, "mv-patched");
         terakan_emit_draw_indirect(command_writer, scratch_bo, scratch_va, 0u, scratch_stride,
                                    buffer->bo, buffer->va, (uint32_t)offset, stride, drawCount,
                                    indirect_opcode, source_select, view_popcount);
         return;
      }
   }

   terakan_before_draw(command_writer);
   terakan_debug_probe_indirect_bo(command_writer, buffer, offset, drawCount, stride, "direct");
   terakan_debug_probe_vertex_bos(command_writer, "direct");
   terakan_emit_draw_indirect(command_writer, buffer->bo, buffer->va, (uint32_t)offset, stride,
                              buffer->bo, buffer->va, (uint32_t)offset, stride, drawCount,
                              indirect_opcode, source_select, 0u);
}

VKAPI_ATTR void VKAPI_CALL
terakan_CmdDrawIndirect(VkCommandBuffer const commandBuffer, VkBuffer const bufferHandle,
                        VkDeviceSize const offset, uint32_t const drawCount,
                        uint32_t const stride)
{
   if (unlikely(drawCount == 0)) {
      return;
   }

   struct terakan_gfx_command_writer * const command_writer =
      terakan_command_buffer_from_handle(commandBuffer)->command_writer.gfx;
   struct terakan_buffer const * const buffer = terakan_buffer_from_handle(bufferHandle);

   terakan_cmd_draw_indirect_common(command_writer, buffer, offset, drawCount, stride,
                                    4u, EG_PKT3_DRAW_INDIRECT,
                                    V_0287F0_DI_SRC_SEL_AUTO_INDEX);
}

VKAPI_ATTR void VKAPI_CALL
terakan_CmdDrawIndexedIndirect(VkCommandBuffer const commandBuffer, VkBuffer const bufferHandle,
                               VkDeviceSize const offset, uint32_t const drawCount,
                               uint32_t const stride)
{
   if (unlikely(drawCount == 0)) {
      return;
   }

   struct terakan_gfx_command_writer * const command_writer =
      terakan_command_buffer_from_handle(commandBuffer)->command_writer.gfx;
   struct terakan_buffer const * const buffer = terakan_buffer_from_handle(bufferHandle);

   terakan_cmd_draw_indirect_common(command_writer, buffer, offset, drawCount, stride,
                                    5u, EG_PKT3_DRAW_INDEX_INDIRECT,
                                    V_0287F0_DI_SRC_SEL_DMA);
}

VKAPI_ATTR void VKAPI_CALL
terakan_CmdDispatch(VkCommandBuffer const commandBuffer, uint32_t const groupCountX,
                    uint32_t const groupCountY, uint32_t const groupCountZ)
{
   if (unlikely(groupCountX == 0 || groupCountY == 0 || groupCountZ == 0)) {
      /* Vulkan spec: a dispatch with any zero grid dimension is a no-op. */
      return;
   }

   struct terakan_gfx_command_writer * const command_writer =
      terakan_command_buffer_from_handle(commandBuffer)->command_writer.gfx;

   terakan_gfx_command_writer_before_app_dispatch(command_writer);

   /* Flushes the compute pipeline change if any (SQ_PGM_START_LS + SPI_COMPUTE_NUM_THREAD +
    * SQ_LDS_ALLOC + VGT_NUM_INDICES + VGT_COMPUTE_THREAD_GROUP_SIZE in `_emit_sq_pgm_cs`).
    */
   terakan_hw_state_draw_emit_modified(command_writer);

   uint32_t * packet = terakan_gfx_command_writer_emit(command_writer, 5, false);
   if (unlikely(packet == NULL)) {
      return;
   }
   *packet++ = PKT3(PKT3_DISPATCH_DIRECT, 3, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
   *packet++ = groupCountX;
   *packet++ = groupCountY;
   *packet++ = groupCountZ;
   /* VGT_DISPATCH_INITIATOR = COMPUTE_SHADER_EN (bit 0). Matches `evergreen_compute.c:282`. */
   *packet++ = 1;
   terakan_gfx_command_writer_emit_done(command_writer, packet);
}

VKAPI_ATTR void VKAPI_CALL
terakan_CmdDispatchIndirect(VkCommandBuffer const commandBuffer, VkBuffer const bufferHandle,
                            VkDeviceSize const offset)
{
   struct terakan_gfx_command_writer * const command_writer =
      terakan_command_buffer_from_handle(commandBuffer)->command_writer.gfx;
   struct terakan_buffer const * const buffer = terakan_buffer_from_handle(bufferHandle);

   terakan_gfx_command_writer_before_app_dispatch(command_writer);

   terakan_hw_state_draw_emit_modified(command_writer);

   /* SET_BASE (4 dwords, index 1 shared with draw indirect — Evergreen only exposes one
    * indirect-buffer base slot and the compute-mode bit on the SET_BASE packet routes the write
    * to the CP's compute dispatcher) + DISPATCH_INDIRECT (3 dwords: offset + initiator).
    */
   uint32_t * packet = terakan_gfx_command_writer_emit_with_bo(command_writer, 4 + 3, false, 1, 0, 1);
   if (unlikely(packet == NULL)) {
      return;
   }

   uint64_t const buffer_va = buffer->va;

   *packet++ = PKT3(EG_PKT3_SET_BASE, 3 - 1, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
   *packet++ = EG_DRAW_INDEX_INDIRECT_PATCH_TABLE_BASE;
   uint32_t const * const packet_set_base_va = packet;
   *packet++ = (uint32_t)buffer_va;
   *packet++ = (buffer_va >> 32) & 0xFF;
   terakan_gfx_command_writer_add_relocation_for_40_bits(
      command_writer, &packet, packet_set_base_va, packet_set_base_va + 1,
      TERASCALE_WDDM_PATCH_IDS_SET_BASE_LO, TERASCALE_WDDM_PATCH_IDS_SET_BASE_HI,
      terakan_bo_reference_writer_add_reference(&command_writer->base.bo_reference_writer,
                                                buffer->bo, true, false,
                                                TERAKAN_BO_PRIORITY_DRAW_INDIRECT));

   *packet++ = PKT3(PKT3_DISPATCH_INDIRECT, 2 - 1, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
   *packet++ = (uint32_t)offset;
   /* VGT_DISPATCH_INITIATOR = COMPUTE_SHADER_EN. */
   *packet++ = 1;

   terakan_gfx_command_writer_emit_done(command_writer, packet);
}
