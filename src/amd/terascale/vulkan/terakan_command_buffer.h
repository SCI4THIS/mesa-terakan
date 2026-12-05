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

#ifndef TERAKAN_COMMAND_BUFFER_H
#define TERAKAN_COMMAND_BUFFER_H

#include "terakan_barrier.h"
#include "terakan_bo.h"
#include "terakan_descriptor.h"
#include "terakan_device.h"
#include "terakan_hw_state.h"
#include "terakan_physical_device.h"
#include "terakan_push_constants.h"
#include "terakan_queue.h"
#include "terakan_state.h"

#include "gallium/drivers/r600/evergreend.h"
#include "gallium/drivers/r600/r600d_common.h"
#include "util/bitset.h"
#include "util/list.h"
#include "util/macros.h"
#include "vk_command_buffer.h"
#include "vk_command_pool.h"

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TERAKAN_CONFIG_REG_OFFSET(address)  (((address)-EVERGREEN_CONFIG_REG_OFFSET) >> 2)
#define TERAKAN_CONTEXT_REG_OFFSET(address) (((address)-EVERGREEN_CONTEXT_REG_OFFSET) >> 2)
#define TERAKAN_CTL_CONST_OFFSET(address)   (((address)-EVERGREEN_CTL_CONST_OFFSET) >> 2)
#define TERAKAN_LOOP_CONST_OFFSET(address)  (((address)-EVERGREEN_LOOP_CONST_OFFSET) >> 2)

/* PKT3 shader_type bit (bit 1 of the header). On Evergreen the CP routes register/resource
 * writes to either the graphics or compute context shadow based on this bit. Compute-pipeline
 * state writes and DISPATCH_DIRECT must set it so they share the same context on the HW side.
 * Mirrors `PKT3C(...)` in `evergreen_compute.c`. */
#define TERAKAN_PKT3_SHADER_TYPE_CS 0x00000002u

/* Given that Terakan exposes more sampled image bindings than the Gallium R600 driver due to
 * separate images and samplers, the number of bindings may be much bigger, and thus, also taking
 * into account that each binding is set one by one, the sizes are larger than in the Gallium R600
 * driver.
 */

/* Must be large enough to hold all the necessary setup, including up to 1024 resources (up to 14
 * dwords per resource - 2 for the SET_RESOURCE header, 8 for the constant, and 4 dwords for 2
 * relocations for textures), for at least one draw / dispatch command.
 * Command buffers using virtual memory on the DRM Radeon kernel driver must not be larger than
 * RADEON_INFO_IB_VM_MAX_SIZE dwords reported by the kernel driver, however.
 * Twice the size in the Gallium R600 driver as of May 2023.
 */
#define TERAKAN_GFX_OPTIMAL_INDIRECT_BUFFER_SIZE_DWORDS ((uint32_t)1 << 15)

/* Must be large enough to hold all bindings for a single command even if they all point to
 * different BOs.
 * Assuming that new references may be needed every 8 dwords on average (resource constants are
 * 2 SET_RESOURCE dwords plus 10-12 dwords, DRAW_INDEX_2 is 6 dwords plus 2 dwords for the
 * relocation).
 */
#define TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT_LOG2 12
#define TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT                                                \
   ((uint32_t)1 << TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT_LOG2)

/* With the current rationale behind the optimal indirect buffer size and BO reference count (around
 * 1 address per 8 dwords), 1 address per reference is optimal, but 40-bit addresses require 2
 * relocations, and also texture resources have separate base and mip addresses, and RTVs may have
 * metadata, so expecting around 2 relocations per 8 dwords.
 */
#define TERAKAN_GFX_OPTIMAL_WDDM_RELOCATION_COUNT (2 * TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT)

/* Double as large as the reference count to reduce the likelihood of hash collisions, and also to
 * provide one additional entry per hash value for quick collision resolution.
 * Twice the size of the Gallium R600 driver relocation hash table as of May 2023.
 */
#define TERAKAN_BO_REFERENCE_HASH_BITS (TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT_LOG2 + 1)
#define TERAKAN_BO_REFERENCE_HASH_MASK (((uint32_t)1 << TERAKAN_BO_REFERENCE_HASH_BITS) - 1)
static_assert(
   TERAKAN_BO_REFERENCE_HASH_MASK + 1 >= TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT,
   "There need to be enough BO reference hash map entries for each BO reference with the default "
   "BO reference count, so it can be assumed externally that allocation can fail only due to an "
   "overflow of the total BO reference count and not because of the hash map.");

struct terakan_bo_reference_writer {
   struct terakan_device const * device;
   void * references;
   uint32_t max_reference_count;

   uint32_t reference_count;

   struct terakan_bo const * reference_bos[TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT];

   /* Which elements of the map are used, faster to clear than the array itself. */
   BITSET_DECLARE(map_entries_used, TERAKAN_BO_REFERENCE_HASH_MASK + 1);
   uint32_t map[TERAKAN_BO_REFERENCE_HASH_MASK + 1];
};

/* bo_references must point to `terakan_device::bo_reference_size *
 * TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT` references that will be passed to the winsys during
 * submission.
 */
void terakan_bo_reference_writer_reset(struct terakan_bo_reference_writer * writer,
                                       void * bo_references, uint32_t max_bo_reference_count);

/* Returns the reference index, or UINT32_MAX if too many references. */
uint32_t terakan_bo_reference_writer_add_reference(struct terakan_bo_reference_writer * writer,
                                                   struct terakan_bo const * bo, bool is_reading,
                                                   bool is_writing,
                                                   enum terakan_bo_priority priority);

struct terakan_push_buffer {
   struct terakan_bo * bo;

   struct list_head link;
};

/* Debug probe attached to an IB when TERAKAN_DEBUG_DUMP_SCRATCH is set.
 * Captures a CPU mapping / size of a scratch BO whose GPU-written contents
 * we want to inspect mid-submission. `bo` is referenced only as an opaque
 * handle (used by the winsys to wait on the BO fence); `mapping` and
 * `size_bytes` are read directly from the CPU after the wait.
 */
struct terakan_debug_scratch_probe {
   char label[48];
   struct terakan_bo const * bo;
   void const * mapping;
   uint32_t size_bytes;
};

/* Upper bound on probes attached to a single dispatch / IB. Two slots are consumed
 * by the compute-multiview-indirect emit path (primary scratch on CB_COLOR#1 and
 * a CB_COLOR#0 wrong-RAT probe); the rest are headroom. Overflow is silently
 * dropped with a stderr warning — see terakan_debug_attach_scratch_probe().
 */
#define TERAKAN_DEBUG_SCRATCH_PROBE_MAX 4u

struct terakan_command_buffer_indirect_buffer {
   /* If owned, within terakan_command_buffer::indirect_buffers.
    * If free, within terakan_command_pool::indirect_buffers_free.
    */
   struct list_head link;

   uint32_t bo_reference_count;
   void * bo_references;

   uint32_t indirect_buffer_size_dwords;
   uint32_t * indirect_buffer;

   uint32_t relocation_count;
   /* If the queue doesn't use relocations of a type that's represented by an array of relocations,
    * the pointer to the array of relocations is NULL.
    */
   void * relocations;

   /* TERAKAN_DEBUG_DUMP_SCRATCH probes. Each slot occupied in `post_submit_scratch_probes`
    * requests a BO-idle wait followed by a hex dump after this IB is submitted; each slot
    * in `pre_submit_scratch_probes` requests a dump (no wait — the prior IB already waited)
    * just before this IB is submitted. Pre/post arrays are populated in lockstep by
    * `terakan_debug_attach_scratch_probe` so the dump files can be diffed as a CPU-side
    * mutation cross-check. Multiple probes allow one dispatch to observe several BOs
    * simultaneously (e.g. primary scratch + secondary wrong-RAT probe).
    */
   uint8_t pre_submit_scratch_probe_count;
   uint8_t post_submit_scratch_probe_count;
   struct terakan_debug_scratch_probe pre_submit_scratch_probes[TERAKAN_DEBUG_SCRATCH_PROBE_MAX];
   struct terakan_debug_scratch_probe post_submit_scratch_probes[TERAKAN_DEBUG_SCRATCH_PROBE_MAX];
};

struct terakan_gfx_command_writer;

/* Pending host-side VkEvent state transition recorded by vkCmdSetEvent2 /
 * vkCmdResetEvent2. Applied in order by terakan_queue_submit() after each
 * command buffer's indirect buffers have been issued to the winsys — terakan's
 * queue has no cross-queue semantics, so transitioning the event bits at that
 * point is sufficient for any subsequent host observer (vkGetEventStatus) to
 * see the correct value after vkQueueWaitIdle / a fence wait. The CmdSetEvent2
 * stage mask is intentionally ignored: terakan serialises the whole submission
 * on one queue and events are not observable mid-submission.
 */
struct terakan_pending_event_op {
   struct terakan_event * event;
   bool set;
};

struct terakan_command_buffer {
   struct vk_command_buffer vk;

   struct list_head push_buffers;
   // Bytes currently used in the head of push_buffers.
   uint32_t current_push_buffer_used_bytes;

   struct list_head indirect_buffers;

   union {
      struct terakan_gfx_command_writer * gfx;
   } command_writer;

   struct terakan_pending_event_op * pending_event_ops;
   uint32_t pending_event_op_count;
   uint32_t pending_event_op_capacity;
};

VkResult terakan_command_buffer_record_event_op(struct terakan_command_buffer * command_buffer,
                                                struct terakan_event * event, bool set);

void terakan_event_apply_status(struct terakan_event * event, bool set);

VK_DEFINE_HANDLE_CASTS(terakan_command_buffer, vk.base, VkCommandBuffer,
                       VK_OBJECT_TYPE_COMMAND_BUFFER)

TERAKAN_DEVICE_DEFINE_OBJECT_SHORTCUTS(command_buffer, container_of(command_buffer->vk.base.device,
                                                                    struct terakan_device, vk))

/* Note that `bo_references` in any optimal size must not exceed
 * `TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT` as `terakan_bo_reference_writer` has static limits
 * related to it.
 */
struct terakan_queue_submission_size terakan_command_buffer_optimal_submission_size_gfx(
   struct terakan_physical_device_submission_info const * submission_info_gfx);

/* Usable for:
 * - Push constants.
 * - vkCmdUpdateBuffer.
 * - Dynamic vertex fetch shaders.
 * - Shader direct draw parameters.
 * - Other things within those bounds, such as small index buffers.
 *
 * Returns the mapping, or NULL if failed.
 */
void * terakan_push_buffer_allocate(struct terakan_command_buffer * command_buffer,
                                    uint32_t size_bytes, uint32_t alignment_bytes,
                                    struct terakan_bo const ** bo_out, uint64_t * va_out);

static inline void *
terakan_push_buffer_allocate_kcache(struct terakan_command_buffer * const command_buffer,
                                    uint32_t const size_bytes,
                                    struct terakan_bo const ** const bo_out,
                                    uint32_t * const va_kcache_lines_out)
{
   uint64_t va;
   void * const mapping = terakan_push_buffer_allocate(command_buffer, size_bytes,
                                                       TERAKAN_KCACHE_HW_LINE_BYTES, bo_out, &va);
   if (likely(mapping != NULL)) {
      *va_kcache_lines_out = (uint32_t)(va >> TERAKAN_KCACHE_HW_LINE_BYTES_LOG2);
   }
   return mapping;
}

extern struct vk_command_buffer_ops const terakan_command_buffer_ops;

struct terakan_command_writer {
   /* Within terakan_command_pool::command_writers_free. */
   struct list_head free_link;

   struct terakan_command_buffer * command_buffer;

   struct terakan_bo_reference_writer bo_reference_writer;
};

TERAKAN_DEVICE_DEFINE_OBJECT_SHORTCUTS(
   command_writer, terakan_command_buffer_device(command_writer->command_buffer))

struct terakan_gfx_command_writer {
   struct terakan_command_writer base;

   struct terakan_command_buffer_indirect_buffer * indirect_buffer;

   bool indirect_buffer_ever_begun;

   bool is_beginning_indirect_buffer;

   /* Tracks the hardware's active bind point (graphics vs. compute). Set `true` by
    * `vkCmdDispatch{,Base,Indirect}` after the dispatch sequence; cleared by graphics-side
    * entrypoints through `_split_for_draw_compute_switch`. Evergreen's graphics and compute state
    * cannot be safely switched mid-IB — on mode flip the current IB must be closed with a cache
    * flush so the kernel-submitted next IB re-establishes the destination mode's register state.
    * `vkCreateComputePipelines` still returns `VK_ERROR_FEATURE_NOT_PRESENT`
    * (`terakan_pipeline.c:122-138`), but the multiview-indirect patcher
    * (`terakan_meta_compute_multiview_indirect.c`) emits an internal `PKT3_DISPATCH_DIRECT` and
    * flips the flag — so the split/clear paths must be correct today.
    * active-vulkan-1.0.md task #10 sub-step (a.1).
    */
   bool is_compute_active;

#ifndef NDEBUG
   bool is_emitting;
   uint32_t current_emission_relocations_remaining;
#endif

   enum terakan_barrier_action_flags pending_barrier_actions;

   /* Actions the next barrier with srcAccessMask & TRANSFER_WRITE, srcStageMask & COPY should
    * perform, depending on how these transfers were actually performed.
    */
   enum terakan_barrier_action_flags post_buffer_copy_write_barrier_actions;
   enum terakan_barrier_action_flags post_color_image_copy_write_barrier_actions;
   enum terakan_barrier_action_flags post_depth_stencil_image_copy_write_barrier_actions;

   struct terakan_hw_state_draw hw_state_draw;

   /* Modifies hw_state_draw. */
   struct terakan_push_constants_state push_constants_state;

   /* Modifies hw_state_draw and push_constants_state. */
   struct terakan_state_draw state_draw;

   /* Queued pre-submit scratch probes. Populated by `terakan_debug_attach_scratch_probe` and
    * consumed by the next `terakan_gfx_command_writer_new_indirect_buffer` call, which copies
    * them into the newly opened IB's `pre_submit_scratch_probes` array. Allows the
    * compute-side dispatch to also request dumps of the same memory from the next (graphics)
    * IB's pre-submit site, mirroring the post-submit array.
    */
   uint8_t pending_pre_submit_scratch_probe_count;
   struct terakan_debug_scratch_probe
      pending_pre_submit_scratch_probes[TERAKAN_DEBUG_SCRATCH_PROBE_MAX];
};

TERAKAN_DEVICE_DEFINE_OBJECT_SHORTCUTS(gfx_command_writer,
                                       terakan_command_writer_device(&gfx_command_writer->base))

static inline void
terakan_gfx_command_writer_emit_done(ASSERTED struct terakan_gfx_command_writer * command_writer,
                                     ASSERTED uint32_t const * const final_append_ptr)
{
#ifndef NDEBUG
   assert(command_writer->is_emitting);
   assert(final_append_ptr == command_writer->indirect_buffer->indirect_buffer +
                                 command_writer->indirect_buffer->indirect_buffer_size_dwords);
   assert(command_writer->current_emission_relocations_remaining == 0);
   command_writer->is_emitting = false;
#endif
}

/* Entry point for emitting packets.
 *
 * Allocates space for `packet_dwords` and `relocation_count` relocations, and assumes that the
 * application will write them all.
 * `packet_dwords` must not be 0.
 *
 * Also ensures that `bo_count` calls to `terakan_bo_reference_writer_add_reference` for
 * `terakan_gfx_command_writer::bo_reference_writer` will succeed (regardless of which BOs are
 * specified).
 *
 * Switches to the next indirect buffer and reapplies the state if needed.
 *
 * Returns a pointer to the packet dwords, or NULL if failed to allocate (the result must be
 * checked).
 *
 * The returned BO reference allocation is valid within the current command buffer recording until
 * the next `terakan_gfx_command_writer_emit_with_bo` call for it.
 *
 * After writing, terakan_gfx_command_writer_emit_done must be called with the actual append pointer
 * for the end of the emission to verify that packet_dwords have been written via it.
 */
uint32_t *
terakan_gfx_command_writer_emit_with_bo(struct terakan_gfx_command_writer * command_writer,
                                        uint32_t packet_dwords, bool abort_if_all_state_emitted,
                                        uint32_t bo_count, uint32_t relocation_for_32_bits_count,
                                        uint32_t relocation_for_40_bits_count);

static inline uint32_t *
terakan_gfx_command_writer_emit(struct terakan_gfx_command_writer * const command_writer,
                                uint32_t const packet_dwords, bool const abort_if_all_state_emitted)
{
   return terakan_gfx_command_writer_emit_with_bo(command_writer, packet_dwords,
                                                  abort_if_all_state_emitted, 0, 0, 0);
}

/* DRM Radeon relocation NOP packets are inserted after the packet containing the relative address,
 * so `indirect_buffer_append_ptr` must be after the corresponding packet (and previous relocations
 * for it if present) at the time of the call, and it will be updated to point after the newly
 * written relocation.
 *
 * `address_in_packet` must point to the location inside the packet where the relative address
 * itself is placed, for Radeon Software WDDM relocations. The meaning of `wddm_allocation_offset`
 * depends on the slot, but in most cases it equals to the entire 32 bits at `*address_in_packet`,
 * including everything stored in the register or packet argument dword other than the address bits
 * themselves.
 *
 * `wddm_patch_ids` is the WDDM patch location slot ID in the lower 32 bits, driver ID in the upper
 * 32 bits.
 */
void terakan_gfx_command_writer_add_relocation(struct terakan_gfx_command_writer * command_writer,
                                               uint32_t ** indirect_buffer_append_ptr,
                                               uint32_t const * address_in_packet,
                                               uint32_t wddm_allocation_offset,
                                               uint64_t wddm_patch_ids, uint32_t bo_reference);

static inline void
terakan_gfx_command_writer_add_relocation_for_40_bits(
   struct terakan_gfx_command_writer * const command_writer,
   uint32_t ** const indirect_buffer_append_ptr, uint32_t const * const address_in_packet_lo,
   uint32_t const * const address_in_packet_hi, uint64_t const wddm_patch_ids_lo,
   uint64_t const wddm_patch_ids_hi, uint32_t const bo_reference)
{
   /* DRM Radeon uses one relocation for all 40 bits, WDDM Radeon Software uses separate ones for
    * each dword.
    */
   terakan_gfx_command_writer_add_relocation(command_writer, indirect_buffer_append_ptr,
                                             address_in_packet_lo, *address_in_packet_lo,
                                             wddm_patch_ids_lo, bo_reference);
   if (terakan_gfx_command_writer_physical_device(command_writer)
          ->submission_info_gfx.base.relocation_type == TERAKAN_QUEUE_RELOCATION_TYPE_WDDM_PATCH) {
      terakan_gfx_command_writer_add_relocation(command_writer, indirect_buffer_append_ptr,
                                                address_in_packet_hi, *address_in_packet_hi,
                                                wddm_patch_ids_hi, bo_reference);
   }
}

void terakan_gfx_command_writer_emit_event_write_eop_discarding_data(
   struct terakan_gfx_command_writer * command_writer, uint32_t event);

/* Splits the current hardware indirect buffer at a graphics↔compute bind-point transition.
 * Evergreen's graphics and compute state cannot be safely switched mid-IB, so when
 * `is_compute_active` disagrees with `entering_compute` and the IB has content, this flushes the
 * old mode's writes, closes the IB, assigns `is_compute_active = entering_compute`, and lets the
 * next IB's preamble re-establish the destination context.
 * active-vulkan-1.0.md task #10 sub-step (a.2).
 */
void terakan_gfx_command_writer_split_for_draw_compute_switch(
   struct terakan_gfx_command_writer * command_writer, bool entering_compute);

/* Compute-side counterpart of `terakan_before_draw`. Splits the IB on a graphics→compute
 * transition, drains all pending barrier actions (so inter-dispatch and inherited graphics-side
 * barriers both resolve against the compute IB's preamble), then marks compute active so the next
 * graphics draw's split helper closes this IB in turn. Unused today — no `vkCmdDispatch*` path.
 * active-vulkan-1.0.md task #10 sub-step (a.4).
 */
void terakan_gfx_command_writer_before_app_dispatch(
   struct terakan_gfx_command_writer * command_writer);

/* Returns the TERAKAN_DEBUG_DUMP_SCRATCH output path, or NULL when the probe is disabled.
 * Cached — safe to call per-dispatch. Callers should early-out on NULL to avoid the probe
 * overhead (BO wait + file write) in non-debug builds / runs.
 */
char const * terakan_debug_scratch_probe_env_path(void);

/* Attaches a scratch-dump probe to the current graphics IB (the one that will contain the
 * caller's DISPATCH_DIRECT) as "post-submit, wait + dump", and queues the same probe to be
 * attached to the next IB as "pre-submit, dump only". The two dumps bracket the IB boundary
 * on the CPU side — identical bytes confirm no CPU-side mutation, differing bytes are a
 * smoking gun for driver-internal corruption. No-op when TERAKAN_DEBUG_DUMP_SCRATCH is unset.
 * `label` is copied; must fit `terakan_debug_scratch_probe::label` (truncated otherwise).
 */
void terakan_debug_attach_scratch_probe(struct terakan_gfx_command_writer * command_writer,
                                        char const * label, struct terakan_bo const * bo,
                                        void const * mapping, uint32_t size_bytes);

/* Dumps a scratch probe's current CPU-mapped bytes to the TERAKAN_DEBUG_DUMP_SCRATCH file.
 * No-op when the env var is unset. `phase` tags the dump record (e.g. "post-compute-ib",
 * "pre-draw-ib"). Thread-safe via file-append + fsync; serializes with other dumps via a
 * monotonic sequence number.
 */
void terakan_debug_dump_scratch_probe(struct terakan_debug_scratch_probe const * probe,
                                      char const * phase);

struct terakan_command_pool {
   struct vk_command_pool vk;

   struct list_head push_buffers_free;

   struct list_head indirect_buffers_free;

   struct list_head command_writers_free;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(terakan_command_pool, vk.base, VkCommandPool,
                               VK_OBJECT_TYPE_COMMAND_POOL)

#ifdef __cplusplus
}
#endif

#endif /* TERAKAN_COMMAND_BUFFER_H */
