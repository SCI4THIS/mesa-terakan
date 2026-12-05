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

#include "terakan_command_buffer.h"

#include "terakan_barrier.h"
#include "terakan_cp_dma.h"
#include "terakan_descriptor.h"
#include "terakan_device.h"
#include "terakan_entrypoints.h"
#include "terakan_image.h"
#include "terakan_limits.h"
#include "terakan_physical_device.h"
#include "terakan_queue.h"
#include "terakan_shader.h"
#include "terakan_vertex_input.h"

#include "amd/terascale/common/terascale_wddm.h"
#include "gallium/drivers/r600/evergreend.h"
#include "gallium/drivers/r600/r600d_common.h"
#include "util/bitscan.h"
#include "util/macros.h"
#include "util/u_debug.h"
#include "vk_alloc.h"
#include "vk_log.h"

#include <assert.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

void
terakan_bo_reference_writer_reset(struct terakan_bo_reference_writer * const writer,
                                  void * const bo_references, uint32_t const max_bo_reference_count)
{
   writer->references = bo_references;
   assert(max_bo_reference_count <= TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT);
   writer->max_reference_count = max_bo_reference_count;

   writer->reference_count = 0;

   BITSET_ZERO(writer->map_entries_used);
}

/* --- TERAKAN_DEBUG_DUMP_SCRATCH probe --------------------------------------
 *
 * Multiview-indirect scratch is CPU-mapped (HOST_VISIBLE | HOST_COHERENT). To
 * answer "is PFP fetching correct patched VkDrawIndirectCommand data?", the
 * queue layer waits for the compute IB's BO fence and then CPU-reads the
 * mapping. The probe mechanism carries the (bo, mapping, size, label) tuple
 * from the dispatch site (`terakan_meta_compute_multiview_indirect.c`) to the
 * submission loop (`terakan_queue.c`) via per-IB probe slots.
 *
 * Two probes bracket the compute→graphics IB boundary:
 *   - post_submit (on the compute IB): wait on BO fence, then dump
 *   - pre_submit  (on the graphics IB): dump immediately (the prior wait
 *     already brought the memory into a defined state)
 * Both dumps read the same bytes; differing output would indicate CPU-side
 * mutation between the two sites — a sanity check, not the primary signal.
 */

char const *
terakan_debug_scratch_probe_env_path(void)
{
   static char const * cached_path = NULL;
   static _Atomic bool initialized = false;
   if (!atomic_load_explicit(&initialized, memory_order_acquire)) {
      /* `debug_get_option` is itself cached internally; the double-init here is harmless. */
      char const * const path = debug_get_option("TERAKAN_DEBUG_DUMP_SCRATCH", NULL);
      cached_path = (path != NULL && path[0] != '\0') ? path : NULL;
      atomic_store_explicit(&initialized, true, memory_order_release);
   }
   return cached_path;
}

void
terakan_debug_attach_scratch_probe(struct terakan_gfx_command_writer * const command_writer,
                                   char const * const label, struct terakan_bo const * const bo,
                                   void const * const mapping, uint32_t const size_bytes)
{
   if (terakan_debug_scratch_probe_env_path() == NULL) {
      return;
   }
   if (command_writer->indirect_buffer == NULL) {
      /* No IB open — nothing to attach to; the next new_indirect_buffer will miss it too
       * since pending_pre_submit_scratch_probe_count is only grown while the dispatch IB
       * is live.
       */
      return;
   }

   struct terakan_command_buffer_indirect_buffer * const ib = command_writer->indirect_buffer;
   if (ib->post_submit_scratch_probe_count >= TERAKAN_DEBUG_SCRATCH_PROBE_MAX ||
       command_writer->pending_pre_submit_scratch_probe_count
          >= TERAKAN_DEBUG_SCRATCH_PROBE_MAX) {
      /* Dropping is strictly better than clobbering a prior probe — a clobber turns the
       * dump into a lie (first probe's data disappears). Bump TERAKAN_DEBUG_SCRATCH_PROBE_MAX
       * if a dispatch legitimately needs more probes than headroom allows.
       */
      fprintf(stderr,
              "terakan: scratch probe '%s' dropped — exceeded TERAKAN_DEBUG_SCRATCH_PROBE_MAX (%u)\n",
              label, (unsigned)TERAKAN_DEBUG_SCRATCH_PROBE_MAX);
      return;
   }

   struct terakan_debug_scratch_probe probe = {
      .bo         = bo,
      .mapping    = mapping,
      .size_bytes = size_bytes,
   };
   size_t const label_max = sizeof(probe.label) - 1u;
   size_t const label_len = strnlen(label, label_max);
   memcpy(probe.label, label, label_len);
   probe.label[label_len] = '\0';

   ib->post_submit_scratch_probes[ib->post_submit_scratch_probe_count++] = probe;

   /* Queue up the same probe as pre-submit on the next IB — picked up by
    * `terakan_gfx_command_writer_new_indirect_buffer`.
    */
   command_writer->pending_pre_submit_scratch_probes
      [command_writer->pending_pre_submit_scratch_probe_count++] = probe;
}

void
terakan_debug_dump_scratch_probe(struct terakan_debug_scratch_probe const * const probe,
                                 char const * const phase)
{
   char const * const path = terakan_debug_scratch_probe_env_path();
   if (path == NULL) {
      return;
   }

   static _Atomic uint64_t next_seq = 0;
   uint64_t const seq = atomic_fetch_add(&next_seq, 1);

   FILE * const f = fopen(path, "a");
   if (f == NULL) {
      return;
   }

   fprintf(f, "=== SCRATCH seq=%" PRIu64 " phase=%s label=%s size=%" PRIu32 " ===\n",
           seq, phase, probe->label, probe->size_bytes);

   uint32_t const * const words = (uint32_t const *)probe->mapping;
   uint32_t const dword_count   = probe->size_bytes / (uint32_t)sizeof(uint32_t);
   for (uint32_t i = 0; i < dword_count; i += 4u) {
      uint32_t const line_end = MIN2(i + 4u, dword_count);
      fprintf(f, "  [%4" PRIu32 "]", i);
      for (uint32_t j = i; j < line_end; ++j) {
         fprintf(f, " %08" PRIX32, words[j]);
      }
      fputc('\n', f);
   }

   fflush(f);
   fsync(fileno(f));
   fclose(f);
}

uint32_t
terakan_bo_reference_writer_add_reference(struct terakan_bo_reference_writer * const writer,
                                          struct terakan_bo const * const bo, bool const is_reading,
                                          bool const is_writing,
                                          enum terakan_bo_priority const priority)
{
   /* Provide two slots per hash value for quick handling of collisions by effectively doing
    * separate chaining if there are only 2 BOs per hash in this open addressing scheme (though this
    * separate-chaining-like behavior is not guaranteed if BOs with another hash value have stomped
    * on the two entries for this hash value if there were many collisions for other hash values).
    */
   uint32_t const hash = (bo->creation_number << 1) & TERAKAN_BO_REFERENCE_HASH_MASK;

   /* Search for the hash map entry.
    * Expect that more recently created BOs are more likely to be used than older ones (in a
    * scenario of an application preferring dedicated allocations - in applications with
    * suballocation from large allocations, collisions are less likely overall as the total number
    * of allocations ever created is likely to be smaller). Thus, because the hash is the lower bits
    * of the BO creation number, by going forward from the most recently created BO, collision
    * resolution will immediately end up at a hash value for a very old BO.
    */
   uint32_t reference_index = UINT32_MAX;
   uint32_t collisions;
   for (collisions = 0; collisions <= TERAKAN_BO_REFERENCE_HASH_MASK; ++collisions) {
      uint32_t const check_hash = (hash + collisions) & TERAKAN_BO_REFERENCE_HASH_MASK;
      if (!BITSET_TEST(writer->map_entries_used, check_hash)) {
         /* Didn't find an existing BO. */
         break;
      }
      uint32_t const check_reference_index = writer->map[check_hash];
      if (writer->reference_bos[check_reference_index] == bo) {
         /* Found an existing BO. */
         reference_index = check_reference_index;
         break;
      }
   }
   if (unlikely(collisions > TERAKAN_BO_REFERENCE_HASH_MASK)) {
      /* No free space in the hash map.
       * External code may assume that this will never happen if there's space for BO references
       * themselves, so normally this should happen only if the capacity of the hash map matches the
       * total maximum number of BO references, and there's already no free space in the BO
       * reference array.
       * A hash map smaller than the maximum BO reference count is pointless anyway because it would
       * effectively clamp the maximum BO reference count.
       */
      assert(writer->reference_count >= writer->max_reference_count);
      return UINT32_MAX;
   }

   /* Create the new or update the existing reference. */
   size_t const reference_size = bo->device->bo_reference_size;
   if (reference_index != UINT32_MAX) {
      bo->device->winsys_fn->queue->update_bo_reference(
         (char *)writer->references + reference_size * reference_index, bo, is_reading, is_writing,
         priority);
   } else {
      if (unlikely(writer->reference_count >= writer->max_reference_count)) {
         return UINT32_MAX;
      }
      reference_index = writer->reference_count++;
      writer->reference_bos[reference_index] = bo;
      bo->device->winsys_fn->queue->create_bo_reference(
         (char *)writer->references + reference_size * reference_index, bo, is_reading, is_writing,
         priority);
   }

   /* Insert the BO reference in the beginning of the collision chain for this hash, moving the
    * collisions forward by one (so they're ordered from the most recently used to the least
    * recently used), so when this BO is referenced again in the near future, it will be found
    * quickly.
    */
   for (uint32_t collision_index = 0; collision_index < collisions; ++collision_index) {
      writer->map[(hash + (collisions - collision_index)) & TERAKAN_BO_REFERENCE_HASH_MASK] =
         writer->map[(hash + (collisions - collision_index - 1)) & TERAKAN_BO_REFERENCE_HASH_MASK];
   }
   BITSET_SET(writer->map_entries_used, (hash + collisions) & TERAKAN_BO_REFERENCE_HASH_MASK);
   writer->map[hash] = reference_index;

   return reference_index;
}

struct terakan_queue_submission_size
terakan_command_buffer_optimal_submission_size_gfx(
   struct terakan_physical_device_submission_info const * const submission_info_gfx)
{
   /* Subtract the reserved amount from the optimal size of the application's indirect buffers
    * because it's preferable to keep the amount round, as the winsys may internally allocate its
    * submission memory with a large alignment (for instance, according to the addresses, it seems
    * that in the WDDM Radeon Software driver, memory for submissions is allocated with VirtualAlloc
    * granularity), and adding a few BO references or relocations beyond some power-of-two amount
    * may result in a lot of padding.
    */
   return terakan_queue_submission_size_subtract_saturating(
      (struct terakan_queue_submission_size){
         .bo_references = TERAKAN_BO_REFERENCE_WRITER_REFERENCE_COUNT,
         .indirect_buffer_dwords = TERAKAN_GFX_OPTIMAL_INDIRECT_BUFFER_SIZE_DWORDS,
         .relocations =
            submission_info_gfx->relocation_type == TERAKAN_QUEUE_RELOCATION_TYPE_WDDM_PATCH
               ? TERAKAN_GFX_OPTIMAL_WDDM_RELOCATION_COUNT
               : 0,
      },
      submission_info_gfx->submission_outer_reserved_amount);
}

#define TERAKAN_PUSH_BUFFER_SIZE_BYTES                                                             \
   ALIGN_POT(MAX2((uint32_t)1 << 16, sizeof(uint32_t) * 2 * TERAKAN_VERTEX_INPUT_FS_MAX_QWORDS),   \
             TERAKAN_KCACHE_HW_LINE_BYTES)
#define TERAKAN_PUSH_BUFFER_ALIGNMENT ((uint32_t)1 << 8)
static_assert(TERAKAN_PUSH_BUFFER_SIZE_BYTES >= TERAKAN_KCACHE_HW_MAX_BUFFER_SIZE_BYTES &&
                 TERAKAN_PUSH_BUFFER_ALIGNMENT >= TERAKAN_KCACHE_HW_LINE_BYTES,
              "Push buffers must be usable for kcache buffers.");
static_assert(TERAKAN_PUSH_BUFFER_SIZE_BYTES >= ((uint32_t)1 << 16) &&
                 TERAKAN_PUSH_BUFFER_ALIGNMENT >= TERAKAN_CP_DMA_COPY_OPTIMAL_ALIGNMENT,
              "Push buffers must be usable for vkCmdUpdateBuffer done via CP DMA.");
static_assert(TERAKAN_PUSH_BUFFER_SIZE_BYTES >=
                    sizeof(uint32_t) * 2 * TERAKAN_VERTEX_INPUT_FS_MAX_QWORDS &&
                 TERAKAN_PUSH_BUFFER_ALIGNMENT >= TERAKAN_SHADER_PROGRAM_ALIGNMENT,
              "Push buffers must be usable for dynamic vertex fetch shaders.");
static_assert(TERAKAN_PUSH_BUFFER_SIZE_BYTES >= sizeof(uint32_t) * 3 &&
                 TERAKAN_PUSH_BUFFER_ALIGNMENT >= sizeof(uint32_t),
              "Push buffers must be usable for direct draw and dispatch parameters.");
static_assert(
   TERAKAN_PUSH_BUFFER_SIZE_BYTES >= sizeof(uint32_t) * 4 &&
      TERAKAN_PUSH_BUFFER_ALIGNMENT >= sizeof(uint32_t),
   "Push buffers must be usable for at least one rectangle with 16.16 coordinates packed in vertex "
   "indices.");

void *
terakan_push_buffer_allocate(struct terakan_command_buffer * const command_buffer,
                             uint32_t const size_bytes, uint32_t const alignment_bytes,
                             struct terakan_bo const ** const bo_out, uint64_t * const va_out)
{
   assert(util_is_power_of_two_nonzero(alignment_bytes));
   assert(alignment_bytes <= TERAKAN_PUSH_BUFFER_ALIGNMENT);

   assert(size_bytes <= TERAKAN_PUSH_BUFFER_SIZE_BYTES);
   if (unlikely(size_bytes > TERAKAN_PUSH_BUFFER_SIZE_BYTES)) {
      vk_command_buffer_set_error(&command_buffer->vk, VK_ERROR_UNKNOWN);
      return NULL;
   }

   if (!list_is_empty(&command_buffer->push_buffers)) {
      uint32_t const existing_buffer_offset_bytes =
         ALIGN_POT(command_buffer->current_push_buffer_used_bytes, alignment_bytes);
      uint32_t const existing_buffer_new_used_bytes = existing_buffer_offset_bytes + size_bytes;
      if (existing_buffer_new_used_bytes <= TERAKAN_PUSH_BUFFER_SIZE_BYTES) {
         command_buffer->current_push_buffer_used_bytes = existing_buffer_new_used_bytes;
         struct terakan_push_buffer * const existing_buffer =
            list_first_entry(&command_buffer->push_buffers, struct terakan_push_buffer, link);
         *bo_out = existing_buffer->bo;
         *va_out = existing_buffer->bo->va + existing_buffer_offset_bytes;
         return (char *)existing_buffer->bo->mapping + existing_buffer_offset_bytes;
      }
   }

   struct terakan_push_buffer * new_buffer;

   struct terakan_command_pool * const command_pool =
      container_of(command_buffer->vk.pool, struct terakan_command_pool, vk);
   if (!list_is_empty(&command_pool->push_buffers_free)) {
      new_buffer =
         list_first_entry(&command_pool->push_buffers_free, struct terakan_push_buffer, link);
      list_del(&new_buffer->link);
   } else {
      new_buffer = vk_alloc(&command_pool->vk.alloc, sizeof(struct terakan_push_buffer),
                            alignof(struct terakan_push_buffer), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (new_buffer == NULL) {
         vk_command_buffer_set_error(&command_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         return NULL;
      }

      struct terakan_device * const device = terakan_command_buffer_device(command_buffer);

      VkResult const bo_allocate_result = device->winsys_fn->bo->allocate_device_memory(
         device, TERAKAN_PUSH_BUFFER_SIZE_BYTES, TERAKAN_PUSH_BUFFER_ALIGNMENT,
         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
         0, &command_pool->vk.alloc, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, &new_buffer->bo);
      if (bo_allocate_result != VK_SUCCESS) {
         vk_command_buffer_set_error(&command_buffer->vk, bo_allocate_result);
         vk_free(&command_pool->vk.alloc, new_buffer);
         return NULL;
      }

      if (terakan_bo_map(new_buffer->bo) == NULL) {
         vk_command_buffer_set_error(&command_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         terakan_bo_free(new_buffer->bo, &command_pool->vk.alloc);
         vk_free(&command_pool->vk.alloc, new_buffer);
         return NULL;
      }
   }

   list_add(&new_buffer->link, &command_buffer->push_buffers);
   command_buffer->current_push_buffer_used_bytes = size_bytes;
   *bo_out = new_buffer->bo;
   *va_out = new_buffer->bo->va;
   return new_buffer->bo->mapping;
}

static struct terakan_command_buffer_indirect_buffer *
terakan_command_buffer_new_indirect_buffer(struct terakan_command_buffer * const command_buffer)
{
   if (vk_command_buffer_has_error(&command_buffer->vk)) {
      return NULL;
   }

   struct terakan_command_pool * const command_pool =
      container_of(command_buffer->vk.pool, struct terakan_command_pool, vk);

   struct terakan_command_buffer_indirect_buffer * indirect_buffer;
   if (!list_is_empty(&command_pool->indirect_buffers_free)) {
      indirect_buffer = list_first_entry(&command_pool->indirect_buffers_free,
                                         struct terakan_command_buffer_indirect_buffer, link);
      list_del(&indirect_buffer->link);
   } else {
      indirect_buffer = vk_alloc(
         &command_pool->vk.alloc, sizeof(struct terakan_command_buffer_indirect_buffer),
         alignof(struct terakan_command_buffer_indirect_buffer), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (indirect_buffer == NULL) {
         vk_command_buffer_set_error(&command_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         return NULL;
      }

      struct terakan_device const * const device = terakan_command_buffer_device(command_buffer);

      indirect_buffer->bo_references = vk_alloc(
         &command_pool->vk.alloc,
         device->bo_reference_size * device->command_buffer_submission_size_gfx.bo_references,
         device->bo_reference_alignment, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (indirect_buffer->bo_references == NULL) {
         vk_command_buffer_set_error(&command_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         vk_free(&command_pool->vk.alloc, indirect_buffer);
         return NULL;
      }

      indirect_buffer->indirect_buffer = vk_alloc(
         &command_pool->vk.alloc,
         sizeof(uint32_t) * device->command_buffer_submission_size_gfx.indirect_buffer_dwords,
         alignof(uint32_t), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (indirect_buffer->indirect_buffer == NULL) {
         vk_command_buffer_set_error(&command_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         vk_free(&command_pool->vk.alloc, indirect_buffer->bo_references);
         vk_free(&command_pool->vk.alloc, indirect_buffer);
         return NULL;
      }

      indirect_buffer->relocations = NULL;
      if (device->command_buffer_submission_size_gfx.relocations != 0) {
         indirect_buffer->relocations = vk_alloc(
            &command_pool->vk.alloc,
            sizeof(struct terakan_queue_relocation_wddm_patch) *
               device->command_buffer_submission_size_gfx.relocations,
            alignof(struct terakan_queue_relocation_wddm_patch), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
         if (indirect_buffer->relocations == NULL) {
            vk_command_buffer_set_error(&command_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
            vk_free(&command_pool->vk.alloc, indirect_buffer->indirect_buffer);
            vk_free(&command_pool->vk.alloc, indirect_buffer->bo_references);
            vk_free(&command_pool->vk.alloc, indirect_buffer);
            return NULL;
         }
      }
   }

   indirect_buffer->bo_reference_count = 0;
   indirect_buffer->indirect_buffer_size_dwords = 0;
   indirect_buffer->relocation_count = 0;

   indirect_buffer->pre_submit_scratch_probe_count  = 0;
   indirect_buffer->post_submit_scratch_probe_count = 0;

   list_addtail(&indirect_buffer->link, &command_buffer->indirect_buffers);

   return indirect_buffer;
}

static void
terakan_command_buffer_release_resources(struct terakan_command_buffer * const command_buffer)
{
   struct terakan_command_pool * const command_pool =
      container_of(command_buffer->vk.pool, struct terakan_command_pool, vk);

   if (command_buffer->command_writer.gfx != NULL) {
      list_add(&command_buffer->command_writer.gfx->base.free_link,
               &command_pool->command_writers_free);
      command_buffer->command_writer.gfx = NULL;
   }

   list_for_each_entry_safe (struct terakan_command_buffer_indirect_buffer, indirect_buffer,
                             &command_buffer->indirect_buffers, link) {
      list_move_to(&indirect_buffer->link, &command_pool->indirect_buffers_free);
   }

   list_splice(&command_buffer->push_buffers, &command_pool->push_buffers_free);
   list_inithead(&command_buffer->push_buffers);

   command_buffer->pending_event_op_count = 0;
}

VkResult
terakan_command_buffer_record_event_op(struct terakan_command_buffer * const command_buffer,
                                       struct terakan_event * const event, bool const set)
{
   if (command_buffer->pending_event_op_count == command_buffer->pending_event_op_capacity) {
      uint32_t const new_capacity =
         command_buffer->pending_event_op_capacity ? command_buffer->pending_event_op_capacity * 2u
                                                   : 4u;
      struct terakan_pending_event_op * const new_ops = vk_realloc(
         &command_buffer->vk.pool->alloc, command_buffer->pending_event_ops,
         sizeof(struct terakan_pending_event_op) * new_capacity,
         alignof(struct terakan_pending_event_op), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (new_ops == NULL) {
         return vk_command_buffer_set_error(&command_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
      command_buffer->pending_event_ops = new_ops;
      command_buffer->pending_event_op_capacity = new_capacity;
   }
   command_buffer->pending_event_ops[command_buffer->pending_event_op_count++] =
      (struct terakan_pending_event_op){.event = event, .set = set};
   return VK_SUCCESS;
}

static void
terakan_command_buffer_reset(struct vk_command_buffer * const command_buffer_base,
                             UNUSED VkCommandBufferResetFlags const flags)
{
   struct terakan_command_buffer * command_buffer =
      container_of(command_buffer_base, struct terakan_command_buffer, vk);

   vk_command_buffer_reset(&command_buffer->vk);

   terakan_command_buffer_release_resources(command_buffer);
}

static void
terakan_command_buffer_destroy(struct vk_command_buffer * const command_buffer_base)
{
   struct terakan_command_buffer * command_buffer =
      container_of(command_buffer_base, struct terakan_command_buffer, vk);

   terakan_command_buffer_release_resources(command_buffer);

   vk_free(&command_buffer->vk.pool->alloc, command_buffer->pending_event_ops);

   vk_command_buffer_finish(&command_buffer->vk);

   vk_free(&command_buffer->vk.pool->alloc, command_buffer);
}

static VkResult
terakan_command_buffer_create(struct vk_command_pool * const command_pool,
                              UNUSED VkCommandBufferLevel level,
                              struct vk_command_buffer ** const command_buffer_out)
{
   VkResult result;

   struct terakan_command_buffer * command_buffer =
      vk_alloc(&command_pool->alloc, sizeof(struct terakan_command_buffer),
               alignof(struct terakan_command_buffer), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (command_buffer == NULL) {
      return vk_error(command_pool->base.device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   /* Enable the vk_cmd_queue (linear allocator + per-command enqueue records) so that the generic
    * vk_cmd_enqueue_* trampolines can record Cmd* calls on secondary command buffers and the
    * default vk_common_CmdExecuteCommands can replay them against the primary. Without this,
    * vk_cmd_enqueue_unless_primary_* on a secondary dereferences an uninitialised
    * cmd_queue.ctx linear allocator and segfaults (crash reproducer:
    * dEQP-VK.api.command_buffers.inherited_occlusion_query_without_primary_query_imprecise).
    */
   result = vk_command_buffer_init_with_params(
      &command_buffer->vk,
      &(struct vk_command_buffer_init_params){
         .pool = command_pool,
         .ops = &terakan_command_buffer_ops,
         .needs_cmd_queue = true,
      });
   if (result != VK_SUCCESS) {
      vk_free(&command_pool->alloc, command_buffer);
      return result;
   }

   list_inithead(&command_buffer->push_buffers);
   command_buffer->current_push_buffer_used_bytes = TERAKAN_PUSH_BUFFER_SIZE_BYTES;

   list_inithead(&command_buffer->indirect_buffers);

   command_buffer->command_writer.gfx = NULL;

   command_buffer->pending_event_ops = NULL;
   command_buffer->pending_event_op_count = 0;
   command_buffer->pending_event_op_capacity = 0;

   *command_buffer_out = &command_buffer->vk;
   return VK_SUCCESS;
}

struct vk_command_buffer_ops const terakan_command_buffer_ops = {
   .create = terakan_command_buffer_create,
   .reset = terakan_command_buffer_reset,
   .destroy = terakan_command_buffer_destroy,
};

static void
terakan_gfx_command_writer_end_indirect_buffer(
   struct terakan_gfx_command_writer * const command_writer)
{
#ifndef NDEBUG
   assert(!command_writer->is_emitting &&
          "terakan_gfx_command_writer_emit_done must be called with the final append pointer after "
          "every command emission");
#endif

   if (command_writer->indirect_buffer == NULL) {
      return;
   }

   command_writer->indirect_buffer->bo_reference_count =
      command_writer->base.bo_reference_writer.reference_count;

   while (command_writer->indirect_buffer->indirect_buffer_size_dwords &
          (TERAKAN_QUEUE_INDIRECT_BUFFER_SIZE_ALIGNMENT_DWORDS_GFX - 1)) {
      command_writer->indirect_buffer
         ->indirect_buffer[command_writer->indirect_buffer->indirect_buffer_size_dwords++] =
         PKT_TYPE_S(2);
   }

   command_writer->indirect_buffer = NULL;
}

void
terakan_gfx_command_writer_split_for_draw_compute_switch(
   struct terakan_gfx_command_writer * const command_writer, bool const entering_compute)
{
   /* Evergreen cannot safely switch between the graphics and compute bind points inside a single
    * hardware indirect buffer. The Gallium R600 driver submits a new command stream when entering
    * compute; here we keep the Vulkan command buffer intact but split its internal IBs on every
    * mode transition — the queue submits the resulting IBs in list order, so the next IB's preamble
    * re-establishes the destination mode's register state.
    *
    * `vkCreateComputePipelines` still returns `VK_ERROR_FEATURE_NOT_PRESENT`
    * (`terakan_pipeline.c:122-138`), but the multiview-indirect patcher issues
    * `PKT3_DISPATCH_DIRECT` internally via `terakan_gfx_command_writer_before_app_dispatch`, so
    * mode flips do happen inside a command buffer today. active-vulkan-1.0.md task #10 sub-step
    * (a.2).
    */
   if (command_writer->indirect_buffer == NULL ||
       command_writer->is_compute_active == entering_compute) {
      return;
   }

   /* Flush writes in the old mode before closing its IB. Carrying a pending CS_PARTIAL_FLUSH or
    * CB/RAT flush into the new IB would let its preamble invalidate caches and change shared state
    * before the previous mode's writes have become visible.
    *
    * Destination-side actions — read-cache invalidations (TC/VC/SH) and the PFP→ME sync — must
    * execute after the new IB preamble has established the destination context. Save them aside,
    * let the barrier emitter drain everything into the old IB, then re-queue them so they land in
    * the next IB before its first draw/dispatch. The PFP→ME sync in particular is load-bearing
    * for the multiview-indirect patcher: without it, the PFP of the graphics IB could prefetch
    * the patched VkDrawIndirectCommand bytes before the ME has completed the compute dispatch
    * that wrote them, giving the CP garbage draw parameters and hanging the ring.
    */
   if (!entering_compute) {
      /* A dispatch may be followed by graphics without an intervening compute dispatch — finish and
       * publish its RAT writes while the compute IB is still active.
       *
       * SYNC_PFP_TO_ME is deferred to the destination IB by the extract/restore dance below —
       * the multiview-indirect patcher's dispatch writes `VkDrawIndirectCommand` data that the
       * next graphics IB's `PKT3_DRAW_INDEX_INDIRECT` reads through PFP. Without this flag, PFP
       * never re-fetches past its pre-dispatch prefetch, reads stale args, and stalls ring 0 on
       * `dEQP-VK.multiview.draw_indirect.no_queries.8`.
       */
      command_writer->pending_barrier_actions |=
         TERAKAN_BARRIER_ACTION_PARTIAL_FLUSH_CS | TERAKAN_BARRIER_ACTION_FLUSH_INV_CB_UAV |
         TERAKAN_BARRIER_ACTION_CACHE_FLUSH_AND_INV | TERAKAN_BARRIER_ACTION_INV_TC |
         TERAKAN_BARRIER_ACTION_INV_VC | TERAKAN_BARRIER_ACTION_INV_SH |
         TERAKAN_BARRIER_ACTION_SYNC_PFP_TO_ME;
   }
   enum terakan_barrier_action_flags const deferred_destination_actions =
      command_writer->pending_barrier_actions &
      (TERAKAN_BARRIER_ACTION_INV_TC | TERAKAN_BARRIER_ACTION_INV_VC |
       TERAKAN_BARRIER_ACTION_INV_SH | TERAKAN_BARRIER_ACTION_SYNC_PFP_TO_ME);
   /* SYNC_PFP_TO_ME is meaningless in the closing IB (nothing in it reads indirect state after
    * it's emitted) and we need it to actually fire in the destination IB before the next
    * draw-indirect. Mask it out of the drain so `emit_pending_actions` doesn't absorb and discard
    * it; the TC/VC/SH invalidations are left double-emitted (benign) for backwards compatibility.
    */
   command_writer->pending_barrier_actions &= ~TERAKAN_BARRIER_ACTION_SYNC_PFP_TO_ME;
   terakan_barrier_emit_pending_actions(command_writer);
   terakan_gfx_command_writer_end_indirect_buffer(command_writer);
   command_writer->pending_barrier_actions |= deferred_destination_actions;

   /* Flip the mode flag so the next IB's preamble (`terakan_gfx_command_writer_emit_preamble`)
    * programs the destination mode's registers. Without this the flag stays `true` after
    * `before_app_dispatch`, causing the next graphics IB to receive the compute-mode preamble
    * and the CP to execute `PKT3_DRAW_*` against a compute-configured pipeline — a ring hang.
    */
   command_writer->is_compute_active = entering_compute;
}

void
terakan_gfx_command_writer_before_app_dispatch(
   struct terakan_gfx_command_writer * const command_writer)
{
   /* Compute-side counterpart of `terakan_before_draw`. Splits the current IB if the previous
    * command was a graphics draw, then drains all pending barriers (the previous dispatch must
    * finish before its compute state and RAT descriptors are replaced, and cache visibility
    * between dispatches is already tracked in `pending_barrier_actions` from Vulkan barriers),
    * then marks compute active so the next graphics draw's split helper closes the IB and
    * reinvalidates read caches.
    *
    * Unused today: no caller — `vkCmdDispatch{,Base,Indirect}` is not yet wired (sub-step (e)).
    * active-vulkan-1.0.md task #10 sub-step (a.4).
    */
   terakan_gfx_command_writer_split_for_draw_compute_switch(command_writer, true);

   /* Flushing the entire CB/RAT cache here unconditionally makes long independent compute chains
    * fully synchronous — but correctness-first until the dispatch path is reachable.
    */
   command_writer->pending_barrier_actions |= TERAKAN_BARRIER_ACTION_PARTIAL_FLUSH_CS;

   /* TERAKAN_DEBUG_FULL_INVALIDATE_BEFORE_DISPATCH: diagnostic probe for the "first
    * dispatch works, subsequent drop writes" pattern in the multiview-indirect patcher.
    * Hypothesis: CB internal RAT write-combine / tile caches hold stale per-slot state
    * across dispatches, so the second dispatch's new VA writes get silently dropped.
    * Force a full CB UAV flush + TC/VC/SH read-cache invalidate before every dispatch.
    * If writes now land on every dispatch, confirmed cache-invalidate issue; we then
    * narrow down to the minimal mask needed.
    */
   if (unlikely(getenv("TERAKAN_DEBUG_FULL_INVALIDATE_BEFORE_DISPATCH") != NULL)) {
      command_writer->pending_barrier_actions |=
         TERAKAN_BARRIER_ACTION_FLUSH_INV_CB_UAV |
         TERAKAN_BARRIER_ACTION_INV_TC |
         TERAKAN_BARRIER_ACTION_INV_VC |
         TERAKAN_BARRIER_ACTION_INV_SH;
   }

   terakan_barrier_emit_pending_actions(command_writer);

   command_writer->is_compute_active = true;
}

static void
terakan_gfx_command_writer_emit_preamble(struct terakan_gfx_command_writer * const command_writer)
{
   /* According the Gallium R600 driver, the order of register setting matters, and sometimes the
    * wrong order may cause incorrect behavior or GPU hangs.
    *
    * Useful references:
    * - Gallium R600 driver
    * - xf86-video-ati
    * - Radeon DRM kernel driver
    * - fglrx indirect buffers
    */

   struct terakan_physical_device const * const physical_device =
      terakan_gfx_command_writer_physical_device(command_writer);
   struct terakan_physical_device_chip_family_info const * const chip_family_info =
      &physical_device->chip_family_info;
   bool const is_r9xx = chip_family_info->is_r9xx;
   struct terakan_physical_device_submission_info_gfx const * const submission_info_gfx =
      &physical_device->submission_info_gfx;

   uint32_t * packet;

   /* Disable register shadowing before setting any registers. */
   packet = terakan_gfx_command_writer_emit(command_writer, 3, false);
   if (unlikely(packet == NULL)) {
      return;
   }
   *packet++ = PKT3(PKT3_CONTEXT_CONTROL, 1, 0);
   *packet++ = (uint32_t)1 << 31; /* CC0_UPDATE_LOAD_ENABLES(1) */
   *packet++ = (uint32_t)1 << 31; /* CC1_UPDATE_SHADOW_ENABLES(1) */
   terakan_gfx_command_writer_emit_done(command_writer, packet);

   if (submission_info_gfx->need_sq_alu_const_mode_control) {
      /* Switch to the Direct3D 10 mode for ALU constants (provided via kcache buffers).
       * DRM Radeon 2.50.0 does this MODE_CONTROL before every indirect buffer execution and doesn't
       * allow it in submissions without virtual memory, but WDDM Radeon Software as of
       * 15.301.1901 does it in submissions after CONTEXT_CONTROL.
       */
      packet = terakan_gfx_command_writer_emit(command_writer, 2, false);
      if (unlikely(packet == NULL)) {
         return;
      }
      *packet++ = PKT3(PKT3_MODE_CONTROL, 0, 0);
      *packet++ = 1;
      terakan_gfx_command_writer_emit_done(command_writer, packet);
   }

   /*
    * Setup graphics context registers outside terakan_hw_state_draw.
    */

   if (!is_r9xx) {
      /* Workaround for hardware issues with dynamic GPRs - must set all limits to 240 (in units of
       * 8 registers) instead of 0. */
      packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
      if (unlikely(packet == NULL)) {
         return;
      }
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028838_SQ_DYN_GPR_RESOURCE_LIMIT_1);
      /* Workaround for hardware issues with dynamic GPRs - must set all limits to 240 (in units of
       * 8 registers) instead of 0.
       */
      *packet++ = S_028838_PS_GPRS(0x1E) | S_028838_VS_GPRS(0x1E) | S_028838_GS_GPRS(0x1E) |
                  S_028838_ES_GPRS(0x1E) | S_028838_HS_GPRS(0x1E) | S_028838_LS_GPRS(0x1E);
      terakan_gfx_command_writer_emit_done(command_writer, packet);
   }

   /* Context registers below are written once per command buffer initialization to establish a
    * known-safe baseline (all unused grouper/tessellator/strmout/sequencer features disabled).
    * Migrating individual registers out of this baseline into `hw_state_draw` dirty tracking is a
    * code-organization refactor with no v1.0 correctness impact — the registers are already
    * programmed correctly on first submit, and the values below are the "feature off" defaults
    * for register fields the current ICD does not expose through Vulkan. Revisit as each feature
    * (streamout, geometry shader, tessellation, dynamic primitive restart) lands.
    */
   uint32_t const draw_context_regs[] = {
      /*
       * Vertex grouper and tessellator.
       */

      PKT3(PKT3_SET_CONTEXT_REG,
           (R_028404_VGT_MIN_VTX_INDX - R_028400_VGT_MAX_VTX_INDX) / sizeof(uint32_t) + 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028400_VGT_MAX_VTX_INDX),
      /* R_028400_VGT_MAX_VTX_INDX */
      UINT32_MAX,
      /* R_028404_VGT_MIN_VTX_INDX */
      0,

      PKT3(PKT3_SET_CONTEXT_REG,
           (R_028A3C_VGT_GROUP_VECT_1_FMT_CNTL - R_028A10_VGT_OUTPUT_PATH_CNTL) / sizeof(uint32_t) +
              1,
           0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028A10_VGT_OUTPUT_PATH_CNTL),
      /* R_028A10_VGT_OUTPUT_PATH_CNTL */
      0,
      /* R_028A14_VGT_HOS_CNTL */
      0,
      /* R_028A18_VGT_HOS_MAX_TESS_LEVEL */
      (uint32_t)(6 + 127) << 23, /* 64.0f */
      /* R_028A1C_VGT_HOS_MIN_TESS_LEVEL */
      0,
      /* R_028A20_VGT_HOS_REUSE_DEPTH */
      16,
      /* R_028A24_VGT_GROUP_PRIM_TYPE */
      0,
      /* R_028A28_VGT_GROUP_FIRST_DECR */
      0,
      /* R_028A2C_VGT_GROUP_DECR */
      0,
      /* R_028A30_VGT_GROUP_VECT_0_CNTL */
      0,
      /* R_028A34_VGT_GROUP_VECT_1_CNTL */
      0,
      /* R_028A38_VGT_GROUP_VECT_0_FMT_CNTL */
      0,
      /* R_028A3C_VGT_GROUP_VECT_1_FMT_CNTL */
      0,

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028A40_VGT_GS_MODE),
      0,

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028A84_VGT_PRIMITIVEID_EN),
      0,

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028A94_VGT_MULTI_PRIM_IB_RESET_EN),
      0,

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028AB4_VGT_REUSE_OFF),
      0,

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028AB8_VGT_VTX_CNT_EN),
      0,

      /* VGT_SHADER_STAGES_EN=0 and VGT_LS_HS_CONFIG=0 are written together as a 2-reg seq
       * in the graphics-IB-only block below (matches r600's `evergreen_state.c:3309-3311`).
       * They are not emitted on compute IBs — r600's compute preamble (`evergreen_compute.c`)
       * writes VGT_SHADER_STAGES_EN=CS_ON with pred=2 and never touches VGT_LS_HS_CONFIG.
       */

      PKT3(
         PKT3_SET_CONTEXT_REG,
         (R_028B98_VGT_STRMOUT_BUFFER_CONFIG - R_028B94_VGT_STRMOUT_CONFIG) / sizeof(uint32_t) + 1,
         0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028B94_VGT_STRMOUT_CONFIG),
      /* R_028B94_VGT_STRMOUT_CONFIG */
      0,
      /* R_028B98_VGT_STRMOUT_BUFFER_CONFIG */
      0,

      /*
       * Sequencer.
       */

      PKT3(PKT3_SET_CONTEXT_REG,
           (R_0288EC_SQ_LDS_ALLOC_PS - R_0288E8_SQ_LDS_ALLOC) / sizeof(uint32_t) + 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_0288E8_SQ_LDS_ALLOC),
      /* R_0288E8_SQ_LDS_ALLOC */
      0,
      /* R_0288EC_SQ_LDS_ALLOC_PS */
      0,

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_0288F0_SQ_VTX_SEMANTIC_CLEAR),
      UINT32_MAX,

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028350_SX_MISC),
      0,

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028410_SX_ALPHA_TEST_CONTROL),
      0,

      /*
       * Shader interpolator.
       */

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_0286C8_SPI_THREAD_GROUPING),
      /* TODO(Triang3l): Gallium R600 has 0 for SPI_THREAD_GROUPING, but DRM Radeon 2.50.0 has 1 in
       * cleanstate_evergreen/cayman.h. Research which is more correct.
       */
      0,

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_0286D4_SPI_INTERP_CONTROL_0),
      S_0286D4_FLAT_SHADE_ENA(1) | S_0286D4_PNT_SPRITE_ENA(1) |
         S_0286D4_PNT_SPRITE_OVRD_X(V_0286D4_SPI_PNT_SPRITE_SEL_S) |
         S_0286D4_PNT_SPRITE_OVRD_Y(V_0286D4_SPI_PNT_SPRITE_SEL_T) |
         S_0286D4_PNT_SPRITE_OVRD_Z(V_0286D4_SPI_PNT_SPRITE_SEL_0) |
         S_0286D4_PNT_SPRITE_OVRD_W(V_0286D4_SPI_PNT_SPRITE_SEL_1),

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_0286DC_SPI_FOG_CNTL),
      0,

      /* SPI_PS_IN_CONTROL_2=0 and SPI_COMPUTE_INPUT_CNTL=0 are written together as a 2-reg seq
       * in the graphics-IB-only block below (matches r600's `evergreen_state.c:3305-3307`).
       * They are not emitted on compute IBs — r600's compute preamble writes
       * SPI_COMPUTE_INPUT_CNTL(TID|TGID|...) with pred=2 and leaves SPI_PS_IN_CONTROL_2 alone.
       */

      /*
       * Primitive assembly.
       */

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028A00_PA_SU_POINT_SIZE),
      S_028A00_HEIGHT((uint32_t)1 << 3) | S_028A00_WIDTH((uint32_t)1 << 3),

      PKT3(PKT3_SET_CONTEXT_REG, 2, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028030_PA_SC_SCREEN_SCISSOR_TL),
      /* R_028030_PA_SC_SCREEN_SCISSOR_TL */
      0,
      /* R_028034_PA_SC_SCREEN_SCISSOR_BR */
      S_028034_BR_X(TERAKAN_IMAGE_MAX_WIDTH_HEIGHT) | S_028034_BR_Y(TERAKAN_IMAGE_MAX_WIDTH_HEIGHT),

      PKT3(PKT3_SET_CONTEXT_REG, 2, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028204_PA_SC_WINDOW_SCISSOR_TL),
      /* R_028204_PA_SC_WINDOW_SCISSOR_TL */
      0,
      /* R_028208_PA_SC_WINDOW_SCISSOR_BR */
      S_028208_BR_X(TERAKAN_IMAGE_MAX_WIDTH_HEIGHT) | S_028208_BR_Y(TERAKAN_IMAGE_MAX_WIDTH_HEIGHT),

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_02820C_PA_SC_CLIPRECT_RULE),
      0xFFFF,

      PKT3(PKT3_SET_CONTEXT_REG,
           (R_028234_PA_SU_HARDWARE_SCREEN_OFFSET - R_028230_PA_SC_EDGERULE) / sizeof(uint32_t) + 1,
           0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028230_PA_SC_EDGERULE),
      /* R_028230_PA_SC_EDGERULE
       * Direct3D top-left rule, also compatible with Direct3D line rasterization diamond test.
       */
      S_028230_ER_TRI(0b1010) | S_028230_ER_POINT(0b1010) | S_028230_ER_RECT(0b1010) |
         S_028230_ER_LINE_LR(0b011010) | S_028230_ER_LINE_RL(0b100110) |
         S_028230_ER_LINE_TB(0b1010) | S_028230_ER_LINE_BT(0b1010),
      /* R_028234_PA_SU_HARDWARE_SCREEN_OFFSET */
      0,

      PKT3(PKT3_SET_CONTEXT_REG, 2, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028240_PA_SC_GENERIC_SCISSOR_TL),
      /* R_028240_PA_SC_GENERIC_SCISSOR_TL */
      0,
      /* R_028244_PA_SC_GENERIC_SCISSOR_BR */
      S_028244_BR_X(TERAKAN_IMAGE_MAX_WIDTH_HEIGHT) | S_028244_BR_Y(TERAKAN_IMAGE_MAX_WIDTH_HEIGHT),

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028820_PA_CL_NANINF_CNTL),
      0,

      PKT3(PKT3_SET_CONTEXT_REG,
           (R_028A08_PA_SU_LINE_CNTL - R_028A04_PA_SU_POINT_MINMAX) / sizeof(uint32_t) + 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028A04_PA_SU_POINT_MINMAX),
      /* R_028A04_PA_SU_POINT_MINMAX */
      S_028A04_MAX_SIZE(UINT16_MAX),
      /* R_028A08_PA_SU_LINE_CNTL */
      S_028A08_WIDTH((uint32_t)1 << 3),

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028A4C_PA_SC_MODE_CNTL_1),
      EG_S_028A4C_FORCE_EOV_CNTDWN_ENABLE(1) | EG_S_028A4C_FORCE_EOV_REZ_ENABLE(1),

      /*
       * Depth buffer.
       */

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028000_DB_RENDER_CONTROL),
      0,

      /* R_028010_DB_RENDER_OVERRIDE2 ships as 0 here. DECOMPRESS_Z_ON_FLUSH is required on R9xx
       * with 4x+ AA; it will be set from hw_state_draw when 4x+ AA is actually in use (R9xx
       * bring-up concern — mesa-terakan targets R8xx today).
       */
      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028010_DB_RENDER_OVERRIDE2),
      0,

      PKT3(PKT3_SET_CONTEXT_REG, 1, 0),
      TERAKAN_CONTEXT_REG_OFFSET(R_028B70_DB_ALPHA_TO_MASK),
      0,
   };

   packet = terakan_gfx_command_writer_emit(command_writer, ARRAY_SIZE(draw_context_regs), false);
   if (unlikely(packet == NULL)) {
      return;
   }
   memcpy(packet, draw_context_regs, sizeof(draw_context_regs));
   packet += ARRAY_SIZE(draw_context_regs);
   terakan_gfx_command_writer_emit_done(command_writer, packet);

   /* Graphics-IB-only preamble writes. Mirrors r600's graphics start_cs (`evergreen_state.c`
    * `evergreen_init_atom_start_cs`, lines 3305-3312) exactly for the registers involved:
    *   SPI_PS_IN_CONTROL_2=0 + SPI_COMPUTE_INPUT_CNTL=0 as a 2-reg seq at R_0286E4.
    *   VGT_SHADER_STAGES_EN=0 + VGT_LS_HS_CONFIG=0 as a 2-reg seq at R_028B54.
    *   VGT_TF_PARAM=0 as a standalone write at R_028B6C.
    *
    * These do NOT fire on compute IBs. r600 has a separate `evergreen_init_atom_start_compute_cs`
    * for compute that writes VGT_SHADER_STAGES_EN=CS_ON and SPI_COMPUTE_INPUT_CNTL(TID|TGID|...)
    * with pred=2 and never touches VGT_LS_HS_CONFIG / VGT_TF_PARAM / SPI_PS_IN_CONTROL_2 — our
    * compute preamble block below matches that. An earlier revision of this block zeroed the 4
    * intermediate tess regs (VGT_LS_SIZE..VGT_HS_PATCH_CONST) and SPI_VS_OUT_ID_1..9, neither of
    * which r600 writes; that divergence caused a 5b ring-0 stall on 2026-11-17.
    */
   if (!command_writer->is_compute_active) {
      /* 4 dw SPI_PS_IN_CONTROL_2/SPI_COMPUTE_INPUT_CNTL + 4 dw VGT_SHADER_STAGES_EN/LS_HS_CONFIG
       * + 3 dw VGT_TF_PARAM + 3 dw VGT_NUM_INDICES
       * + 3 dw SQ_PGM_RESOURCES_LS + 5 dw SPI_COMPUTE_NUM_THREAD_X/Y/Z
       * + 3 dw VGT_COMPUTE_THREAD_GROUP_SIZE
       * (compute→graphics context/config-reg leak scrub) = 25 dw.
       *
       * NOTE: SQ_PGM_START_LS (R_0288D0) is deliberately NOT reset here. The kernel's radeon
       * CS parser treats it as a shader-address register that must be followed by a PKT3_NOP
       * relocation; writing `=0` bare gets the whole IB rejected with
       * `bad SET_CONTEXT_REG 0x288D0 / Invalid command stream !` (observed 2026-12-01 20:39).
       * Leaving the stale compute program VA is harmless with VGT_SHADER_STAGES_EN=0 — the LS
       * stage won't launch waves.
       */
      packet = terakan_gfx_command_writer_emit(command_writer, 25, false);
      if (unlikely(packet == NULL)) {
         return;
      }
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 2, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_0286E4_SPI_PS_IN_CONTROL_2);
      *packet++ = 0; /* SPI_PS_IN_CONTROL_2 */
      *packet++ = 0; /* SPI_COMPUTE_INPUT_CNTL */

      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 2, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028B54_VGT_SHADER_STAGES_EN);
      *packet++ = 0; /* VGT_SHADER_STAGES_EN */
      *packet++ = 0; /* VGT_LS_HS_CONFIG */

      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028B6C_VGT_TF_PARAM);
      *packet++ = 0;

      /* VGT_NUM_INDICES is a CONFIG register (persists across IB boundaries). The compute
       * dispatch path (`terakan_hw_state_draw_emit_sq_pgm_cs`) writes it to block_threads
       * (e.g. 64 for the multiview-indirect patcher). If the next IB is graphics, nothing
       * resets it — DRAW_INDIRECT's VGT fetch then interacts with a non-zero stop-count
       * seeded by compute rather than by the indirect payload. 5a (popcount=1 bypass) never
       * runs a compute IB so VGT_NUM_INDICES stays at reset-0 and DRAW_INDIRECT works; 5b
       * (compute patcher ON) leaks 64 into the graphics IB and all layers render pure zero.
       */
      *packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
      *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008970_VGT_NUM_INDICES);
      *packet++ = 0;

      /* Full compute-LS-pipeline scrub. `terakan_hw_state_draw_emit_sq_pgm_cs` writes these
       * five CONTEXT/CONFIG registers from the compute patcher (see
       * `terakan_hw_state.c:324`), and seq=1 ib-dump on 5b viewMask=15 shows the leaked
       * values: SQ_PGM_START_LS=<compute shader VA>, SQ_PGM_RESOURCES_LS=0x00200209
       * (NUM_GPRS=9, STACK_SIZE=32), SPI_COMPUTE_NUM_THREAD_X/Y/Z=64/1/1,
       * VGT_COMPUTE_THREAD_GROUP_SIZE=64. Even with VGT_SHADER_STAGES_EN=0 and
       * SQ_LDS_ALLOC/SQ_PGM_RESOURCES_2_LS already zeroed above/below, the LS stage still
       * claims GPR/stack from the global SPI pool and the CS-side workgroup-geometry regs
       * still hold compute values. Resetting SQ_PGM_RESOURCES_LS alone did not unblock 5b
       * (ring 0 stall, fence gap 0x73F/0x744, 2026-12-01 20:23:41). Scrub as a cluster since
       * one-at-a-time elimination risks a kernel reset per iteration.
       */
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_0288D4_SQ_PGM_RESOURCES_LS);
      *packet++ = 0;

      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 3, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_0286EC_SPI_COMPUTE_NUM_THREAD_X);
      *packet++ = 0; /* SPI_COMPUTE_NUM_THREAD_X */
      *packet++ = 0; /* SPI_COMPUTE_NUM_THREAD_Y */
      *packet++ = 0; /* SPI_COMPUTE_NUM_THREAD_Z */

      *packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
      *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_0089AC_VGT_COMPUTE_THREAD_GROUP_SIZE);
      *packet++ = 0;
      terakan_gfx_command_writer_emit_done(command_writer, packet);
   }

   /* TERAKAN_DEBUG_FORCE_SQ_PGM_RESOURCES_2_RESET: zero the unused-stage SQ_PGM_RESOURCES_2
    * context regs (GS/ES/HS/LS) + SQ_PGM_RESOURCES_FS at the top of every graphics IB. Mirrors
    * r600 `evergreen_init_atom_start_cs` (`evergreen_state.c:3270-3275`).
    *
    * Compute patcher runs in LS and writes R_0288D8_SQ_PGM_RESOURCES_2_LS with compute-weighted
    * dynamic-GPR/thread/LDS splits via `terakan_hw_state_draw_emit_sq_pgm_cs`
    * (`terakan_hw_state.c:327`). That's a CONTEXT reg — it survives the compute→graphics IB
    * boundary. Graphics IB flips VGT_SHADER_STAGES_EN=0 but leaves LS claiming the full LDS
    * budget; VGT/SPI then refuses to launch VS waves for `DRAW_INDIRECT` and ring 0 stalls.
    * 5a (popcount=1 bypass, no compute IB) passes; 5b (popcount=4, patcher-ON) stalls here.
    * See `project_5b_multiview_graphics_bug.md` / `project_5b_register_diff_findings.md`.
    */
   if (!command_writer->is_compute_active &&
       unlikely(getenv("TERAKAN_DEBUG_FORCE_SQ_PGM_RESOURCES_2_RESET") != NULL)) {
      /* 5 × (2 dw header + 1 dw value) = 15 dw. Addresses are non-contiguous so each gets its
       * own SET_CONTEXT_REG packet, matching r600's five separate `r600_store_context_reg`
       * calls.
       */
      packet = terakan_gfx_command_writer_emit(command_writer, 5 * 3, false);
      if (unlikely(packet == NULL)) {
         return;
      }
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_02887C_SQ_PGM_RESOURCES_2_GS);
      *packet++ = 0;
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028894_SQ_PGM_RESOURCES_2_ES);
      *packet++ = 0;
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_0288A8_SQ_PGM_RESOURCES_FS);
      *packet++ = 0;
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_0288C0_SQ_PGM_RESOURCES_2_HS);
      *packet++ = 0;
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_0288D8_SQ_PGM_RESOURCES_2_LS);
      *packet++ = 0;
      terakan_gfx_command_writer_emit_done(command_writer, packet);
   }

   if (is_r9xx) {
      /* R9xx-only one-time context registers — same write-once-at-init pattern as the
       * `draw_context_regs[]` banner above: migrating to hw_state_draw dirty tracking is a code-
       * organization refactor, not a v1.0 correctness gap. These values are the R9xx safe
       * defaults for IA/MULTI_VGT and the SPI LDS management state.
       */
      packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
      if (unlikely(packet == NULL)) {
         return;
      }
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(CM_R_028AA8_IA_MULTI_VGT_PARAM);
      *packet++ = S_028AA8_PRIMGROUP_SIZE(128 - 1);
      terakan_gfx_command_writer_emit_done(command_writer, packet);

      packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
      if (unlikely(packet == NULL)) {
         return;
      }
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(CM_R_0286FC_SPI_LDS_MGMT);
      *packet++ = 0;
      terakan_gfx_command_writer_emit_done(command_writer, packet);

      packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
      if (unlikely(packet == NULL)) {
         return;
      }
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(CM_R_028804_DB_EQAA);
      *packet++ = S_028804_HIGH_QUALITY_INTERSECTIONS(1) | S_028804_INCOHERENT_EQAA_READS(1) |
                  S_028804_STATIC_ANCHOR_ASSOCIATIONS(1);
      terakan_gfx_command_writer_emit_done(command_writer, packet);
   }

   packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
   if (unlikely(packet == NULL)) {
      return;
   }
   *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0);
   *packet++ =
      TERAKAN_CONTEXT_REG_OFFSET(is_r9xx ? CM_R_028BE4_PA_SU_VTX_CNTL : R_028C08_PA_SU_VTX_CNTL);
   *packet++ = S_028C08_PIX_CENTER_HALF(1) | S_028C08_ROUND_MODE(V_028C08_X_ROUND_TO_EVEN) |
               S_028C08_QUANT_MODE(V_028C08_X_1_256TH);
   terakan_gfx_command_writer_emit_done(command_writer, packet);

   /*
    * Setup configuration registers common between graphics and compute.
    */

   uint32_t sq_config =
      S_008C00_VC_ENABLE(chip_family_info->has_vertex_cache) | S_008C00_EXPORT_SRC_C(1);
   /* Not raising CS2 priority in SQ_CONFIG on R9xx unlike in DRM Radeon 2.50.0 because it doesn't
    * expose the compute rings at all.
    */
   if (!is_r9xx) {
      sq_config |= S_008C00_LS_PRIO(3) | S_008C00_HS_PRIO(3) | S_008C00_ES_PRIO(3) |
                   S_008C00_GS_PRIO(2) | S_008C00_VS_PRIO(1) | S_008C00_PS_PRIO(0) |
                   S_008C00_CS_PRIO(0);
   }
   packet = terakan_gfx_command_writer_emit(command_writer, 2 + 2 + 2 + 2 + 2, false);
   if (unlikely(packet == NULL)) {
      return;
   }
   /* PS_PARTIAL_FLUSH is necessary before setting SQ_CONFIG (as well as
    * SQ_DYN_GPR_CNTL_PS_FLUSH_REQ later), otherwise on WDDM Radeon Software (tested on Barts on
    * 15.301.1901), the GPU hangs randomly likely because other work is still being done by the SQ.
    * In Direct3D 11 submissions on R8xx, WAIT_UNTIL for WAIT_3D_IDLE is done instead even, but
    * PS_PARTIAL_FLUSH seems sufficient.
    */
   /* CS_PARTIAL_FLUSH is not emitted here. Gallium's cayman_init_atom_start_cs
    * (evergreen_state.c:3173) and the R8xx counterpart only use PS_PARTIAL_FLUSH before
    * writing SQ_CONFIG; CS_PARTIAL_FLUSH is reserved for the compute dispatch path
    * (evergreen_compute.c:376 and :417-418, between atomic-buffer setup and dispatches,
    * plus the cayman post-dispatch DEALLOC_STATE sequence). At context start compute is
    * idle by construction, so there is nothing for CS_PARTIAL_FLUSH to drain. Revisit
    * only if the compute pipelines workstream later lets a prior compute workload leak
    * past queue reset into the config-register programming window.
    */
   *packet++ = PKT3(PKT3_EVENT_WRITE, 0, 0);
   *packet++ = EVENT_TYPE(EVENT_TYPE_PS_PARTIAL_FLUSH) | EVENT_INDEX(4);
   *packet++ = PKT3(PKT3_SET_CONFIG_REG, is_r9xx ? 2 : 6, 0);
   *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008C00_SQ_CONFIG);
   /* R_008C00_SQ_CONFIG */
   *packet++ = sq_config;
   /* R_008C04_SQ_GPR_RESOURCE_MGMT_1 */
   *packet++ = S_008C04_NUM_CLAUSE_TEMP_GPRS(4);
   if (is_r9xx) {
      *packet++ = PKT3(PKT3_SET_CONFIG_REG, 2, 0);
      *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008C10_SQ_GLOBAL_GPR_RESOURCE_MGMT_1);
   } else {
      /* R_008C08_SQ_GPR_RESOURCE_MGMT_2 */
      *packet++ = 0;
      /* R_008C0C_SQ_GPR_RESOURCE_MGMT_3 */
      *packet++ = 0;
   }
   /* R_008C10_SQ_GLOBAL_GPR_RESOURCE_MGMT_1 */
   *packet++ = 0;
   /* R_008C14_SQ_GLOBAL_GPR_RESOURCE_MGMT_2 */
   *packet++ = 0;
   terakan_gfx_command_writer_emit_done(command_writer, packet);

   /* The code below writes DYN_GPR_ENABLE(1) unconditionally, matching the R9xx "always on"
    * behaviour. The R8xx tuning in evergreen_emit_config_state and the tessellation disable in
    * evergreen_adjust_gprs are perf-only refinements: tessellationShader is permanently false in
    * this ICD's v1.0 feature set, so the "disable for tessellation" branch is unreachable, and
    * R8xx dynamic-GPR tuning is a future perf item.
    */
   packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
   if (unlikely(packet == NULL)) {
      return;
   }
   *packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
   /* PS_PARTIAL_FLUSH required for this was done earlier. */
   *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008D8C_SQ_DYN_GPR_CNTL_PS_FLUSH_REQ);
   *packet++ = S_008D8C_DYN_GPR_ENABLE(1);
   terakan_gfx_command_writer_emit_done(command_writer, packet);

   uint32_t const config_regs[] = {
      /* Remove LS and HS from one SIMD for a hardware bug workaround according to the Gallium R600
       * driver.
       */
      PKT3(PKT3_SET_CONFIG_REG, 3, 0),
      TERAKAN_CONFIG_REG_OFFSET(R_008E20_SQ_STATIC_THREAD_MGMT1),
      /* R_008E20_SQ_STATIC_THREAD_MGMT1 */
      ~(uint32_t)0,
      /* R_008E24_SQ_STATIC_THREAD_MGMT2 */
      ~(uint32_t)0,
      /* R_008E28_SQ_STATIC_THREAD_MGMT3 */
      ~(uint32_t)1,

      PKT3(PKT3_SET_CONFIG_REG, 1, 0),
      TERAKAN_CONFIG_REG_OFFSET(R_009100_SPI_CONFIG_CNTL),
      0,

      PKT3(PKT3_SET_CONFIG_REG, 1, 0),
      TERAKAN_CONFIG_REG_OFFSET(R_00913C_SPI_CONFIG_CNTL_1),
      S_00913C_VTX_DONE_DELAY(1),

      PKT3(PKT3_SET_CONFIG_REG, 1, 0),
      TERAKAN_CONFIG_REG_OFFSET(R_008A14_PA_CL_ENHANCE),
      S_008A14_CLIP_VTX_REORDER_ENA(1) | S_008A14_NUM_CLIP_SEQ(3),
   };

   packet = terakan_gfx_command_writer_emit(command_writer, ARRAY_SIZE(config_regs), false);
   if (unlikely(packet == NULL)) {
      return;
   }
   memcpy(packet, config_regs, sizeof(config_regs));
   packet += ARRAY_SIZE(config_regs);
   terakan_gfx_command_writer_emit_done(command_writer, packet);

   /*
    * Setup configuration registers for graphics.
    */

   /* Graphics-only thread/stack/sampler-pool programming today. The compute workstream
    * (active-vulkan-1.0.md step 5 / task #10) will need to re-emit SQ_THREAD_RESOURCE_MGMT and
    * SQ_STACK_RESOURCE_MGMT with compute-weighted splits when switching between graphics and
    * compute on R8xx. Gallium's evergreen_compute.c:376/417-418 CS_PARTIAL_FLUSH points mark
    * the switch boundary; the register snapshot here is fine for the current graphics-only
    * command stream.
    */

   if (!is_r9xx) {
      /* The thread counts should be a multiple of 8 as space is allocated in blocks of 8 according
       * to the register reference.
       * DRM Radeon 2.50.0 spreads the non-pixel-shader threads evenly between 6 stages, but aside
       * from the pixel shader there are 5 stages - allocate more.
       */
      uint32_t const sq_vertex_threads =
         (chip_family_info->sq_max_threads - chip_family_info->sq_ps_threads_r8xx) / 5 / 8 * 8;

      uint32_t const sq_stage_stack_entries = chip_family_info->sq_max_stack_entries / 6;

      uint32_t const sq_thread_stack_register_count =
         (R_008C28_SQ_STACK_RESOURCE_MGMT_3 - R_008C18_SQ_THREAD_RESOURCE_MGMT_1) /
            sizeof(uint32_t) +
         1;
      packet = terakan_gfx_command_writer_emit(command_writer,
                                               2 + sq_thread_stack_register_count + 2 + 1, false);
      if (unlikely(packet == NULL)) {
         return;
      }
      *packet++ = PKT3(PKT3_SET_CONFIG_REG, sq_thread_stack_register_count, 0);
      *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008C18_SQ_THREAD_RESOURCE_MGMT_1);
      /* R_008C18_SQ_THREAD_RESOURCE_MGMT_1 */
      *packet++ = S_008C18_NUM_PS_THREADS(chip_family_info->sq_ps_threads_r8xx) |
                  S_008C18_NUM_VS_THREADS(sq_vertex_threads) |
                  S_008C18_NUM_GS_THREADS(sq_vertex_threads) |
                  S_008C18_NUM_ES_THREADS(sq_vertex_threads);
      /* R_008C1C_SQ_THREAD_RESOURCE_MGMT_2 */
      *packet++ =
         S_008C1C_NUM_HS_THREADS(sq_vertex_threads) | S_008C1C_NUM_LS_THREADS(sq_vertex_threads);
      /* R_008C20_SQ_STACK_RESOURCE_MGMT_1 */
      *packet++ = S_008C20_NUM_PS_STACK_ENTRIES(sq_stage_stack_entries) |
                  S_008C20_NUM_VS_STACK_ENTRIES(sq_stage_stack_entries);
      /* R_008C24_SQ_STACK_RESOURCE_MGMT_2 */
      *packet++ = S_008C24_NUM_GS_STACK_ENTRIES(sq_stage_stack_entries) |
                  S_008C24_NUM_ES_STACK_ENTRIES(sq_stage_stack_entries);
      /* R_008C28_SQ_STACK_RESOURCE_MGMT_3 */
      *packet++ = S_008C28_NUM_HS_STACK_ENTRIES(sq_stage_stack_entries) |
                  S_008C28_NUM_LS_STACK_ENTRIES(sq_stage_stack_entries);
      *packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0);
      *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008E2C_SQ_LDS_RESOURCE_MGMT);
      *packet++ = S_008E2C_NUM_PS_LDS(TERAKAN_LIMITS_HW_LDS_SIMD_DWORD_COUNT / 2) |
                  S_008E2C_NUM_LS_LDS(TERAKAN_LIMITS_HW_LDS_SIMD_DWORD_COUNT / 2);
      terakan_gfx_command_writer_emit_done(command_writer, packet);
   }

   /* Compute-mode overrides. Each IB is either all-graphics or all-compute (enforced by
    * `_split_for_draw_compute_switch`), so the preamble checks `is_compute_active` after the split
    * has been honored and the next emit triggers this new-IB path. These registers override the
    * graphics defaults established above with values required for `PKT3_DISPATCH_DIRECT` to run.
    * Mirrors `evergreen_compute.c:688-696` (VGT_GS_MODE, VGT_SHADER_STAGES_EN,
    * SPI_COMPUTE_INPUT_CNTL) and `evergreen_compute.c:245-248` (VGT_COMPUTE_START_X/Y/Z zeroed —
    * VK 1.0 has no `vkCmdDispatchBase` to drive non-zero base-workgroup offsets).
    *
    * Also invalidate DB_Z_INFO / DB_STENCIL_INFO here. The DRM Radeon CS parser
    * (`evergreen_cs_track_init`) resets its per-submission tracker to 0xFFFFFFFF defaults — which
    * decode to a bound stencil surface (`FORMAT = STENCIL_8`) with `ARRAY_MODE = 15` — and runs
    * `evergreen_cs_track_check` at every `PKT3_DISPATCH_DIRECT`. Compute IBs don't touch DB state,
    * and `new_indirect_buffer` skips `emit_all_state` for compute (would otherwise pollute the IB
    * with graphics PA/CB/DB register writes and hang the ring), so the tracker never observes a
    * real DB_Z_INFO/DB_STENCIL_INFO write and rejects the dispatch with
    * `evergreen_surface_value_conv_check:336 stencil invalid array mode 15`. Emitting
    * `FORMAT = INVALID` for both registers short-circuits the kernel's DB validation gate
    * (`G_028044_FORMAT(track->db_s_info) != V_028044_STENCIL_INVALID && ...`).
    */
   if (command_writer->is_compute_active) {
      packet = terakan_gfx_command_writer_emit(
         command_writer, 2 + 1 + 2 + 1 + 2 + 1 + 2 + 3 + 2 + 2 + 2 + 1 + 2 + 1, false);
      if (unlikely(packet == NULL)) {
         return;
      }
      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028A40_VGT_GS_MODE);
      *packet++ = S_028A40_COMPUTE_MODE(1) | S_028A40_PARTIAL_THD_AT_EOI(1);

      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028B54_VGT_SHADER_STAGES_EN);
      *packet++ = 2 /* CS_ON */;

      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 1, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_0286E8_SPI_COMPUTE_INPUT_CNTL);
      *packet++ = S_0286E8_TID_IN_GROUP_ENA(1) | S_0286E8_TGID_ENA(1) |
                  S_0286E8_DISABLE_INDEX_PACK(1);

      *packet++ = PKT3(PKT3_SET_CONFIG_REG, 3, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
      *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_00899C_VGT_COMPUTE_START_X);
      *packet++ = 0;
      *packet++ = 0;
      *packet++ = 0;

      *packet++ = PKT3(PKT3_SET_CONTEXT_REG, 2, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
      *packet++ = TERAKAN_CONTEXT_REG_OFFSET(R_028040_DB_Z_INFO);
      *packet++ = S_028040_FORMAT(V_028040_Z_INVALID);
      *packet++ = S_028044_FORMAT(V_028044_STENCIL_INVALID);

      /* Force VGT_PRIMITIVE_TYPE = POINTLIST for compute. Per r600's
       * `evergreen_init_atom_start_compute_cs` (`evergreen_compute.c:610-611`):
       * "The primitive type always needs to be POINTLIST for compute." When the
       * multiview-indirect patcher fires inside an active render pass, the graphics
       * pipeline has already programmed VGT_PRIMITIVE_TYPE to TRIANGLE_LIST (or
       * whatever the app's bound pipeline uses). `PKT3_DISPATCH_DIRECT` still goes
       * through the VGT frontend on Evergreen, and in a non-POINTLIST state the VGT
       * stalls the ring waiting for additional vertices per primitive that the
       * dispatch never supplies. This is a config register, so the write persists
       * across the IB boundary into the following graphics IB; `emit_all_state`
       * re-emits the graphics-side VGT_PRIMITIVE_TYPE on return to graphics (it is
       * in `state_ever_written` whenever the pipeline bound an input assembly).
       */
      *packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
      *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008958_VGT_PRIMITIVE_TYPE);
      *packet++ = S_008958_PRIM_TYPE(V_008958_DI_PT_POINTLIST);

      /* Initialize SQ_LOOP_CONST_0 slot 160 (the compute-reserved loop-const slot).
       * Mirrors `evergreen_compute.c:712`. The HW LOOP_* control-flow instructions emitted
       * by the SFN backend for `nir_push_loop` (see `terakan_meta_compute_multiview_indirect.c`)
       * consult this register every iteration to decide when to force-exit; its value packs
       * {init=0, increment=1, max=0xFFF}. Leaving it uninitialized is a load-bearing bug on
       * this path: garbage max → HW never exits the loop → ring 0 stall; max=0 → HW exits
       * before the shader's first break check → the patcher writes nothing to scratch and
       * the subsequent DRAW_INDIRECT reads zero draws. Matches r600's rationale at
       * `evergreen_compute.c:698-711`.
       */
      *packet++ = PKT3(PKT3_SET_LOOP_CONST, 1, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
      *packet++ = TERAKAN_LOOP_CONST_OFFSET(R_03A200_SQ_LOOP_CONST_0 + (160 * 4));
      *packet++ = 0x1000FFF;

      terakan_gfx_command_writer_emit_done(command_writer, packet);

      /* Override the graphics-weighted SQ_THREAD/STACK/LDS_RESOURCE_MGMT registers written above
       * with r600-style compute-weighted splits. For compute on Evergreen/Sumo, compute runs on
       * the LS stage; the graphics preamble allocates only ~24 LS threads for an R8xx Sumo —
       * insufficient for a 64-thread workgroup. r600's evergreen_init_atom_start_compute_cs picks
       * NUM_LS_THREADS=128 and NUM_LS_STACK_ENTRIES=256 for Sumo and routes all LDS to LS.
       * Without this override SPI cannot launch the 64-wide workgroup → zero waves run → scratch
       * stays DEADBEEF → subsequent DRAW_INDIRECT reads stale args.
       */
      packet = terakan_gfx_command_writer_emit(command_writer, 2 + 5 + 2 + 1, false);
      if (unlikely(packet == NULL)) {
         return;
      }
      *packet++ = PKT3(PKT3_SET_CONFIG_REG, 5, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
      *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008C18_SQ_THREAD_RESOURCE_MGMT_1);
      *packet++ = 0;
      *packet++ = S_008C1C_NUM_LS_THREADS(128);
      *packet++ = 0;
      *packet++ = 0;
      *packet++ = S_008C28_NUM_LS_STACK_ENTRIES(256);
      *packet++ = PKT3(PKT3_SET_CONFIG_REG, 1, 0) | TERAKAN_PKT3_SHADER_TYPE_CS;
      *packet++ = TERAKAN_CONFIG_REG_OFFSET(R_008E2C_SQ_LDS_RESOURCE_MGMT);
      *packet++ = S_008E2C_NUM_PS_LDS(0) |
                  S_008E2C_NUM_LS_LDS(TERAKAN_LIMITS_HW_LDS_SIMD_DWORD_COUNT);
      terakan_gfx_command_writer_emit_done(command_writer, packet);
   }
}

static bool
terakan_gfx_command_writer_new_indirect_buffer(
   struct terakan_gfx_command_writer * const command_writer, bool * const all_state_emitted_out)
{
   terakan_gfx_command_writer_end_indirect_buffer(command_writer);

   command_writer->indirect_buffer =
      terakan_command_buffer_new_indirect_buffer(command_writer->base.command_buffer);
   if (command_writer->indirect_buffer == NULL) {
      return false;
   }

   terakan_bo_reference_writer_reset(&command_writer->base.bo_reference_writer,
                                     command_writer->indirect_buffer->bo_references,
                                     terakan_gfx_command_writer_device(command_writer)
                                        ->command_buffer_submission_size_gfx.bo_references);

   /* Move a queued pre-submit scratch probe onto the freshly opened IB. The probe was queued
    * by `terakan_debug_attach_scratch_probe` during a prior dispatch (on the IB that just
    * closed); attaching it here is how the graphics-side pre-submit dump gets registered.
    */
   if (command_writer->pending_pre_submit_scratch_probe_count > 0u) {
      uint8_t const pending_count = command_writer->pending_pre_submit_scratch_probe_count;
      for (uint8_t probe_i = 0; probe_i < pending_count; ++probe_i) {
         command_writer->indirect_buffer->pre_submit_scratch_probes[probe_i] =
            command_writer->pending_pre_submit_scratch_probes[probe_i];
      }
      command_writer->indirect_buffer->pre_submit_scratch_probe_count = pending_count;
      command_writer->pending_pre_submit_scratch_probe_count = 0u;
   }

   command_writer->is_beginning_indirect_buffer = true;

   terakan_gfx_command_writer_emit_preamble(command_writer);

   /* Clear all resources in the hardware. */
   uint32_t * packet = terakan_gfx_command_writer_emit(command_writer, 2 + 1, false);
   if (unlikely(packet == NULL)) {
      return false;
   }
   *packet++ = PKT3(PKT3_SET_CTL_CONST, 1, 0);
   *packet++ = TERAKAN_CTL_CONST_OFFSET(R_03CFF4_SQ_VTX_START_INST_LOC);
   *packet++ = UINT32_MAX;
   terakan_gfx_command_writer_emit_done(command_writer, packet);

   terakan_hw_state_draw_indirect_buffer_begun_and_sq_resources_cleared(
      &command_writer->hw_state_draw);

   /* Skip emit_all when opening a compute IB. state_ever_written tracks a superset
    * dominated by graphics items (PA_*, DB_*, CB_TARGET_MASK, CB_COLOR#0 graphics-RT
    * descriptor, SQ_PGM_VS/PS, vertex buffers, viewport/scissor); re-emitting those
    * between the compute preamble's `VGT_SHADER_STAGES_EN = CS_ON` write and the
    * caller's `PKT3_DISPATCH_DIRECT` hangs the ring on this Sumo APU — the same CB /
    * display-controller hazard the multiview-indirect patcher already warns about
    * for stale CB_COLOR#1 descriptors (`terakan_meta_compute_multiview_indirect.c`
    * step 4a). Every compute entry point re-binds its own SQ_PGM_CS / kcache /
    * resources / CB_COLOR#1 via `state_modified`, which the caller's
    * `emit_modified` drains next, so skipping `emit_all` loses nothing here.
    */
   bool const emit_all_state =
      command_writer->indirect_buffer_ever_begun && !command_writer->is_compute_active;
   if (emit_all_state) {
      /* Re-emit the state from the previous indirect buffer. */
      terakan_hw_state_draw_emit_all(command_writer);
   }
   command_writer->indirect_buffer_ever_begun = true;

   command_writer->is_beginning_indirect_buffer = false;

   if (vk_command_buffer_has_error(&command_writer->base.command_buffer->vk)) {
      return false;
   }

   *all_state_emitted_out = emit_all_state;

   return true;
}

uint32_t *
terakan_gfx_command_writer_emit_with_bo(struct terakan_gfx_command_writer * const command_writer,
                                        uint32_t const packet_dwords,
                                        bool const abort_if_all_state_emitted,
                                        uint32_t const bo_count,
                                        uint32_t const relocation_for_32_bits_count,
                                        uint32_t const relocation_for_40_bits_count)
{
#ifndef NDEBUG
   assert(!command_writer->is_emitting &&
          "terakan_gfx_command_writer_emit_done must be called with the final append pointer after "
          "every command emission");
#endif

   /* Empty indirect buffer submissions may not be supported by the queue, make sure indirect
    * buffers can't be allocated only to end up being empty.
    */
   assert(packet_dwords != 0);

   if (unlikely(vk_command_buffer_has_error(&command_writer->base.command_buffer->vk))) {
      return NULL;
   }

   struct terakan_device const * const device = terakan_gfx_command_writer_device(command_writer);

   enum terakan_queue_relocation_type const relocation_type =
      terakan_device_physical_device(device)->submission_info_gfx.base.relocation_type;
   uint32_t relocation_count;
   bool relocation_array_used = false;
   uint32_t total_packet_dwords = packet_dwords;
   switch (relocation_type) {
   case TERAKAN_QUEUE_RELOCATION_TYPE_DRM_NOP:
      /* One relocation for the whole address. */
      relocation_count = relocation_for_32_bits_count + relocation_for_40_bits_count;
      total_packet_dwords += 2 * relocation_count;
      break;
   case TERAKAN_QUEUE_RELOCATION_TYPE_WDDM_PATCH:
      /* One relocation per address dword (two for 40-bit addresses). */
      relocation_count = relocation_for_32_bits_count + 2 * relocation_for_40_bits_count;
      relocation_array_used = true;
      break;
   default:
      assert(relocation_type == TERAKAN_QUEUE_RELOCATION_TYPE_NONE);
      relocation_count = 0;
   }

   if (command_writer->indirect_buffer == NULL ||
       (device->command_buffer_submission_size_gfx.indirect_buffer_dwords -
        command_writer->indirect_buffer->indirect_buffer_size_dwords) < total_packet_dwords ||
       (device->command_buffer_submission_size_gfx.bo_references -
        command_writer->base.bo_reference_writer.reference_count) < bo_count ||
       (relocation_array_used &&
        (device->command_buffer_submission_size_gfx.relocations -
         command_writer->indirect_buffer->relocation_count) < relocation_count)) {
      assert(!command_writer->is_beginning_indirect_buffer);
      if (unlikely(command_writer->is_beginning_indirect_buffer)) {
         /* Possibly a recursive overflow while moving to the new indirect buffer, if this happens,
          * it's a Terakan bug.
          */
         vk_command_buffer_set_error(&command_writer->base.command_buffer->vk,
                                     VK_ERROR_OUT_OF_HOST_MEMORY);
         return NULL;
      }
      bool all_state_emitted;
      if (!terakan_gfx_command_writer_new_indirect_buffer(command_writer, &all_state_emitted)) {
         return NULL;
      }
      if (abort_if_all_state_emitted && all_state_emitted) {
         return NULL;
      }
   }

   if (unlikely((device->command_buffer_submission_size_gfx.indirect_buffer_dwords -
                 command_writer->indirect_buffer->indirect_buffer_size_dwords) <
                   total_packet_dwords ||
                (device->command_buffer_submission_size_gfx.bo_references -
                 command_writer->base.bo_reference_writer.reference_count) < bo_count) ||
       (relocation_array_used &&
        (device->command_buffer_submission_size_gfx.relocations -
         command_writer->indirect_buffer->relocation_count) < relocation_count)) {
      assert(
         !"A single command emission is too large, no space even after moving to the new indirect "
          "buffer");
      vk_command_buffer_set_error(&command_writer->base.command_buffer->vk,
                                  VK_ERROR_OUT_OF_HOST_MEMORY);
      return NULL;
   }

#ifndef NDEBUG
   command_writer->is_emitting = true;
   command_writer->current_emission_relocations_remaining = relocation_count;
#endif

   uint32_t * const indirect_buffer_allocation =
      command_writer->indirect_buffer->indirect_buffer +
      command_writer->indirect_buffer->indirect_buffer_size_dwords;
   command_writer->indirect_buffer->indirect_buffer_size_dwords += total_packet_dwords;
   return indirect_buffer_allocation;
}

void
terakan_gfx_command_writer_add_relocation(struct terakan_gfx_command_writer * const command_writer,
                                          uint32_t ** const indirect_buffer_append_ptr,
                                          uint32_t const * const address_in_packet,
                                          uint32_t const wddm_allocation_offset,
                                          uint64_t const wddm_patch_ids,
                                          uint32_t const bo_reference)
{
   enum terakan_queue_relocation_type const relocation_type =
      terakan_gfx_command_writer_physical_device(command_writer)
         ->submission_info_gfx.base.relocation_type;

   if (relocation_type == TERAKAN_QUEUE_RELOCATION_TYPE_NONE) {
      return;
   }

#ifndef NDEBUG
   assert(command_writer->is_emitting);
   assert(command_writer->current_emission_relocations_remaining != 0);
   --command_writer->current_emission_relocations_remaining;
#endif

   switch (relocation_type) {
   case TERAKAN_QUEUE_RELOCATION_TYPE_DRM_NOP:
      *((*indirect_buffer_append_ptr)++) = PKT3(PKT3_NOP, 0, 0);
      /* DRM Radeon accepts BO reference offsets in dwords, so multiplying by
       * `sizeof(struct drm_radeon_cs_reloc) / sizeof(__u32)`.
       */
      *((*indirect_buffer_append_ptr)++) = 4 * bo_reference;
      break;

   case TERAKAN_QUEUE_RELOCATION_TYPE_WDDM_PATCH: {
      struct terakan_queue_relocation_wddm_patch * const patch =
         &((struct terakan_queue_relocation_wddm_patch *)command_writer->indirect_buffer
              ->relocations)[command_writer->indirect_buffer->relocation_count++];
      /* + 1 because a hAllocation = 0 allocation list entry is prepended when submitting. */
      patch->allocation_index = 1 + bo_reference;
      patch->slot_id = (uint32_t)wddm_patch_ids;
      patch->driver_id = (uint32_t)(wddm_patch_ids >> 32);
      patch->allocation_offset = wddm_allocation_offset;
      patch->patch_offset =
         sizeof(uint32_t) *
         (uint32_t)(address_in_packet - command_writer->indirect_buffer->indirect_buffer);
      patch->split_offset = 0;
   } break;

   default:
      assert(!"Unsupported relocation type");
   }
}

void
terakan_gfx_command_writer_emit_event_write_eop_discarding_data(
   struct terakan_gfx_command_writer * const command_writer, uint32_t const event)
{
   uint32_t * packet = terakan_gfx_command_writer_emit_with_bo(command_writer, 6, false, 1, 0, 1);
   if (unlikely(packet == NULL)) {
      return;
   }
   struct terakan_bo const * const gfx_discard_bo =
      terakan_gfx_command_writer_device(command_writer)->gfx_discard_bo;
   *packet++ = PKT3(PKT3_EVENT_WRITE_EOP, 5 - 1, 0);
   *packet++ = event;
   uint32_t const * const packet_address = packet;
   *packet++ = (uint32_t)gfx_discard_bo->va;      /* ADDRESS_LO */
   *packet++ = (gfx_discard_bo->va >> 32) & 0xFF; /* ADDRESS_HI, INT_SEL, DATA_SEL */
   *packet++ = 0;                                 /* DATA_LO */
   *packet++ = 0;                                 /* DATA_HI */
   terakan_gfx_command_writer_add_relocation_for_40_bits(
      command_writer, &packet, packet_address, packet_address + 1,
      TERASCALE_WDDM_PATCH_IDS_EVENT_WRITE_EOP_LO, TERASCALE_WDDM_PATCH_IDS_EVENT_WRITE_EOP_HI,
      terakan_bo_reference_writer_add_reference(&command_writer->base.bo_reference_writer,
                                                gfx_discard_bo, false, true,
                                                TERAKAN_BO_PRIORITY_SYNC));
   terakan_gfx_command_writer_emit_done(command_writer, packet);
}

VKAPI_ATTR VkResult VKAPI_CALL
terakan_EndCommandBuffer(VkCommandBuffer const commandBuffer)
{
   struct terakan_command_buffer * const command_buffer =
      terakan_command_buffer_from_handle(commandBuffer);

   struct terakan_gfx_command_writer * const gfx_command_writer =
      command_buffer->command_writer.gfx;

   /* Insert a barrier for outstanding transfer writes because command buffers track the needed
    * barriers for this purpose locally, and subsequently submitted command buffers won't be aware
    * of how transfers were actually done in the current command buffer.
    */
   gfx_command_writer->pending_barrier_actions |=
      gfx_command_writer->post_buffer_copy_write_barrier_actions |
      gfx_command_writer->post_color_image_copy_write_barrier_actions |
      gfx_command_writer->post_depth_stencil_image_copy_write_barrier_actions;

   /* As barriers are deferred rather than emitted immediately in vkCmdPipelineBarrier, flush them.
    */
   terakan_barrier_emit_pending_actions(gfx_command_writer);

   terakan_gfx_command_writer_end_indirect_buffer(gfx_command_writer);

   return vk_command_buffer_end(&command_buffer->vk);
}

VKAPI_ATTR VkResult VKAPI_CALL
terakan_BeginCommandBuffer(VkCommandBuffer const commandBuffer,
                           VkCommandBufferBeginInfo const * const pBeginInfo)
{
   struct terakan_command_buffer * const command_buffer =
      terakan_command_buffer_from_handle(commandBuffer);

   vk_command_buffer_begin(&command_buffer->vk, pBeginInfo);

   struct terakan_command_pool * const command_pool =
      container_of(command_buffer->vk.pool, struct terakan_command_pool, vk);

   assert(command_buffer->command_writer.gfx == NULL);
   struct terakan_gfx_command_writer * gfx_command_writer;
   if (!list_is_empty(&command_pool->command_writers_free)) {
      gfx_command_writer = list_first_entry(&command_pool->command_writers_free,
                                            struct terakan_gfx_command_writer, base.free_link);
      list_del(&gfx_command_writer->base.free_link);
   } else {
      gfx_command_writer =
         vk_alloc(&command_pool->vk.alloc, sizeof(struct terakan_gfx_command_writer),
                  alignof(struct terakan_gfx_command_writer), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (gfx_command_writer == NULL) {
         return vk_command_buffer_set_error(&command_buffer->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
   }
   command_buffer->command_writer.gfx = gfx_command_writer;

   gfx_command_writer->base.command_buffer = command_buffer;

   /* The first emission will request the first indirect buffer. */
   gfx_command_writer->indirect_buffer = NULL;

   gfx_command_writer->indirect_buffer_ever_begun = false;

   gfx_command_writer->is_beginning_indirect_buffer = false;

   gfx_command_writer->is_compute_active = false;

#ifndef NDEBUG
   gfx_command_writer->is_emitting = false;
   gfx_command_writer->current_emission_relocations_remaining = 0;
#endif

   gfx_command_writer->pending_barrier_actions = 0;

   gfx_command_writer->pending_pre_submit_scratch_probe_count = 0u;

   gfx_command_writer->post_buffer_copy_write_barrier_actions = 0;
   gfx_command_writer->post_color_image_copy_write_barrier_actions = 0;
   gfx_command_writer->post_depth_stencil_image_copy_write_barrier_actions = 0;

   terakan_hw_state_draw_reset(&gfx_command_writer->hw_state_draw);

   terakan_push_constants_state_reset(&gfx_command_writer->push_constants_state);

   struct terakan_device const * const device = terakan_command_buffer_device(command_buffer);

   terakan_state_draw_reset(&gfx_command_writer->state_draw, device);

   /* Section Appendix B: Memory Model "Availability, Visibility, and Domain Operations" of the
    * Vulkan 1.3.277 specification says:
    *
    *     "vkQueueSubmit performs a memory domain operation from host to device, and a visibility
    *     operation with source scope of the device domain and destination scope of all agents and
    *     references on the device."
    *
    * Make device memory visible to all agents on the device by invalidating all caches.
    * That's done via the command writer's emission logic, after setting up the initial state
    * registers, so the setup is not blocked by the waits involved.
    * This is only necessary for the first command buffer in a submission, but doing that here for
    * simplicity of submitting.
    */
   uint32_t const invalidate_caches_packets[] = {
      PKT3(PKT3_EVENT_WRITE, 1 - 1, 0),
      EVENT_TYPE(EVENT_TYPE_CACHE_FLUSH_AND_INV_EVENT) | EVENT_INDEX(0),

      PKT3(PKT3_SURFACE_SYNC, 4 - 1, 0),
      /* CP_COHER_CNTL and engine (ME). */
      S_0085F0_CB0_DEST_BASE_ENA(1) | S_0085F0_CB1_DEST_BASE_ENA(1) |
         S_0085F0_CB2_DEST_BASE_ENA(1) | S_0085F0_CB3_DEST_BASE_ENA(1) |
         S_0085F0_CB4_DEST_BASE_ENA(1) | S_0085F0_CB5_DEST_BASE_ENA(1) |
         S_0085F0_CB6_DEST_BASE_ENA(1) | S_0085F0_CB7_DEST_BASE_ENA(1) |
         S_0085F0_CB8_DEST_BASE_ENA(1) | S_0085F0_CB9_DEST_BASE_ENA(1) |
         S_0085F0_CB10_DEST_BASE_ENA(1) | S_0085F0_CB11_DEST_BASE_ENA(1) |
         S_0085F0_DB_DEST_BASE_ENA(1) | S_0085F0_TC_ACTION_ENA(1) |
         S_0085F0_VC_ACTION_ENA(
            terakan_device_physical_device(device)->chip_family_info.has_vertex_cache) |
         S_0085F0_CB_ACTION_ENA(1) | S_0085F0_DB_ACTION_ENA(1) | S_0085F0_SH_ACTION_ENA(1) |
         S_0085F0_SMX_ACTION_ENA(1) | ((uint32_t)1 << 31),
      /* CP_COHER_SIZE */
      UINT32_MAX,
      /* CP_COHER_BASE */
      0,
      /* POLL_INTERVAL */
      10,

      /* Make all prior writes made available by various packets in ME visible to PFP (indirect
       * arguments, index buffers).
       */
      PKT3(PKT3_PFP_SYNC_ME, 0, 0),
      0,
   };
   {
      uint32_t * invalidate_cache_packets_ptr = terakan_gfx_command_writer_emit(
         gfx_command_writer, ARRAY_SIZE(invalidate_caches_packets), false);
      if (likely(invalidate_cache_packets_ptr != NULL)) {
         memcpy(invalidate_cache_packets_ptr, invalidate_caches_packets,
                sizeof(invalidate_caches_packets));
         invalidate_cache_packets_ptr += ARRAY_SIZE(invalidate_caches_packets);
         terakan_gfx_command_writer_emit_done(gfx_command_writer, invalidate_cache_packets_ptr);
      }
   }

   return vk_command_buffer_get_record_result(&command_buffer->vk);
}

static void
terakan_command_pool_trim_resources(struct terakan_command_pool * const command_pool)
{
   list_for_each_entry_safe (struct terakan_gfx_command_writer, command_writer,
                             &command_pool->command_writers_free, base.free_link) {
      vk_free(&command_pool->vk.alloc, command_writer);
   }
   list_inithead(&command_pool->command_writers_free);

   list_for_each_entry_safe (struct terakan_command_buffer_indirect_buffer, indirect_buffer,
                             &command_pool->indirect_buffers_free, link) {
      vk_free(&command_pool->vk.alloc, indirect_buffer->relocations);
      vk_free(&command_pool->vk.alloc, indirect_buffer->indirect_buffer);
      vk_free(&command_pool->vk.alloc, indirect_buffer->bo_references);
      vk_free(&command_pool->vk.alloc, indirect_buffer);
   }
   list_inithead(&command_pool->indirect_buffers_free);

   list_for_each_entry_safe (struct terakan_push_buffer, push_buffer,
                             &command_pool->push_buffers_free, link) {
      terakan_bo_free(push_buffer->bo, &command_pool->vk.alloc);
      vk_free(&command_pool->vk.alloc, push_buffer);
   }
   list_inithead(&command_pool->push_buffers_free);
}

VKAPI_ATTR void VKAPI_CALL
terakan_TrimCommandPool(VkDevice const deviceHandle, VkCommandPool const commandPool,
                        UNUSED VkCommandPoolTrimFlags const flags)
{
   struct terakan_command_pool * const command_pool = terakan_command_pool_from_handle(commandPool);

   vk_command_pool_trim(&command_pool->vk, flags);

   terakan_command_pool_trim_resources(command_pool);
}

VKAPI_ATTR void VKAPI_CALL
terakan_DestroyCommandPool(VkDevice const deviceHandle, VkCommandPool const commandPool,
                           VkAllocationCallbacks const * const pAllocator)
{
   struct terakan_command_pool * const command_pool = terakan_command_pool_from_handle(commandPool);

   if (command_pool == NULL) {
      return;
   }

   /* Finish the command pool base before destroying their dependencies, as finishing the base
    * destroys all allocated command buffers, and resetting command buffers sends their dependencies
    * back to the free lists.
    */
   vk_command_pool_finish(&command_pool->vk);

   struct terakan_device const * const device = terakan_device_from_handle(deviceHandle);

   terakan_command_pool_trim_resources(command_pool);

   vk_free2(&device->vk.alloc, pAllocator, command_pool);
}

VKAPI_ATTR VkResult VKAPI_CALL
terakan_CreateCommandPool(VkDevice const deviceHandle,
                          VkCommandPoolCreateInfo const * const pCreateInfo,
                          VkAllocationCallbacks const * const pAllocator,
                          VkCommandPool * const pCommandPool)
{
   VkResult result;

   struct terakan_device * const device = terakan_device_from_handle(deviceHandle);

   struct terakan_command_pool * const command_pool =
      vk_alloc2(&device->vk.alloc, pAllocator, sizeof(struct terakan_command_pool),
                alignof(struct terakan_command_pool), VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (command_pool == NULL) {
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   list_inithead(&command_pool->push_buffers_free);

   list_inithead(&command_pool->indirect_buffers_free);

   list_inithead(&command_pool->command_writers_free);

   result = vk_command_pool_init(&device->vk, &command_pool->vk, pCreateInfo, pAllocator);
   if (result != VK_SUCCESS) {
      vk_free2(&device->vk.alloc, pAllocator, command_pool);
      return result;
   }

   *pCommandPool = terakan_command_pool_to_handle(command_pool);
   return VK_SUCCESS;
}
