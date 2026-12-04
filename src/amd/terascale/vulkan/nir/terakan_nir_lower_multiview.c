/*
 * Copyright © 2024 Vitaliy Triang3l Kuzmin
 * Copyright © 2016 Intel Corporation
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

/* VK_KHR_multiview NIR lowering. Modelled on anv_nir_lower_multiview.c (Intel ANV).
 *
 * Multiview is implemented with instanced rendering: the draw-side code in
 * `terakan_CmdDraw` / `terakan_CmdDrawIndexed` multiplies `instanceCount` by
 * `popcount(view_mask)`. This pass then:
 *
 *   - rewrites `nir_intrinsic_load_view_index` to an expression that decodes the view bit
 *     from the raw system-value instance ID (nth_set_bit(view_mask, hw_instance_id %
 *     popcount));
 *   - rewrites `nir_intrinsic_load_instance_id` to `hw_instance_id / popcount(view_mask)` so
 *     the shader sees the Vulkan-visible instance ID;
 *   - writes `view_index` to `VARYING_SLOT_LAYER` so the rasterizer picks the per-view
 *     framebuffer layer;
 *   - writes `view_index` to `VARYING_SLOT_VIEW_INDEX` so fragment shaders that use
 *     `gl_ViewIndex` can read it as a flat interstage. (The fragment shader branch reads
 *     `gl_Layer` instead when `view_index` is not available as a VARYING_SLOT_VIEW_INDEX
 *     input — matches what ANV does.)
 *
 * `view_mask` is captured at pipeline creation from `VkPipelineRenderingCreateInfo::viewMask`
 * (or `VkRenderPassCreateInfo2`'s subpass viewMask in the legacy render-pass path, if it is
 * ever advertised); a value of 0 means multiview is not active for the compiled pipeline, in
 * which case the pass only replaces any stray `load_view_index` with zero.
 *
 * Tess and geometry shaders are not supported (both corresponding features are `false` in
 * `terakan_physical_device.c`), so this pass only handles VERTEX / FRAGMENT / COMPUTE stages.
 * Compute never has multiview.
 */

#include "terakan_nir.h"

#include "util/bitscan.h"
#include "util/macros.h"
#include "util/u_math.h"

#include "nir.h"
#include "nir_builder.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static bool
is_load_view_index(nir_instr const * const instr, UNUSED void const * const data)
{
   return instr->type == nir_instr_type_intrinsic &&
          nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_view_index;
}

static nir_def *
replace_load_view_index_with_zero(nir_builder * const b, UNUSED nir_instr * const instr,
                                  UNUSED void * const data)
{
   return nir_imm_zero(b, 1, 32);
}

static nir_def *
replace_load_view_index_with_layer_id(nir_builder * const b, UNUSED nir_instr * const instr,
                                      UNUSED void * const data)
{
   return nir_load_layer_id(b);
}

/* For a non-power-of-two viewMask the compacted-index-to-view-index mapping is stored as a
 * packed table of 4-bit nibbles (max 16 views, spec-minimum maxMultiviewViewCount), then
 * extracted by an `ushr` of the table by `compacted * 4`.
 */
static nir_def *
build_view_index(nir_builder * const b, uint32_t const view_mask,
                 nir_def * const instance_id_with_views)
{
   assert(view_mask != 0);
   if (util_bitcount(view_mask) == 1) {
      return nir_imm_int(b, ffs(view_mask) - 1);
   }

   /* Spec permits maxMultiviewViewCount up to 32, but 16-view max keeps the remap table in a
    * single 64-bit value. The driver advertises maxMultiviewViewCount = 6 when the feature
    * flips on (spec minimum); the extra headroom is cheap and defensive.
    */
   assert((view_mask & 0xffff0000) == 0);

   nir_def * const compacted =
      nir_umod_imm(b, instance_id_with_views, util_bitcount(view_mask));

   if (util_is_power_of_two_or_zero(view_mask + 1)) {
      return compacted;
   }

   uint64_t remap = 0;
   uint32_t compacted_pos = 0;
   u_foreach_bit(bit, view_mask) {
      assert(bit < 16);
      remap |= (uint64_t)bit << (compacted_pos++ * 4);
   }

   nir_def * const shift = nir_imul_imm(b, compacted, 4);
   nir_def * shifted;
   if (remap <= UINT32_MAX) {
      shifted = nir_ushr(b, nir_imm_int(b, (uint32_t)remap), shift);
   } else {
      nir_def * const shifted_low = nir_ushr(b, nir_imm_int(b, (uint32_t)remap), shift);
      nir_def * const shifted_high =
         nir_ushr(b, nir_imm_int(b, (uint32_t)(remap >> 32)), nir_iadd_imm(b, shift, -32));
      shifted = nir_bcsel(b, nir_ilt_imm(b, shift, 32), shifted_low, shifted_high);
   }
   return nir_iand_imm(b, shifted, 0xf);
}

bool
terakan_nir_lower_multiview(nir_shader * const shader, uint32_t const view_mask)
{
   /* Compute never has a view index. */
   if (shader->info.stage == MESA_SHADER_COMPUTE) {
      return false;
   }

   /* No multiview active: scrub any `load_view_index` so the SFN backend doesn't see an
    * intrinsic it doesn't handle. (Pipelines compiled against a non-multiview render pass
    * still may contain `gl_ViewIndex` references.)
    */
   if (view_mask == 0) {
      return nir_shader_lower_instructions(shader, is_load_view_index,
                                           replace_load_view_index_with_zero, NULL);
   }

   if (shader->info.stage == MESA_SHADER_FRAGMENT) {
      /* The VS writes `view_index` to `VARYING_SLOT_LAYER`, and the HW's layer system value
       * reads back as `gl_Layer` on the FS side — so `gl_ViewIndex` in fragment == `gl_Layer`.
       */
      return nir_shader_lower_instructions(shader, is_load_view_index,
                                           replace_load_view_index_with_layer_id, NULL);
   }

   /* Only the vertex stage remains (tess/geometry both gated to `false`). */
   assert(shader->info.stage == MESA_SHADER_VERTEX);

   nir_function_impl * const entrypoint = nir_shader_get_entrypoint(shader);
   nir_builder b = nir_builder_at(nir_before_impl(entrypoint));

   /* This is the raw HW instance ID — it counts views too, so it's `real_instance_id *
    * popcount + view_ordinal`. All further rewriting is relative to it.
    */
   nir_def * const instance_id_with_views = nir_load_instance_id(&b);

   nir_def * const view_index = build_view_index(&b, view_mask, instance_id_with_views);

   b.cursor = nir_after_def(view_index);

   /* Write `view_index` to `VARYING_SLOT_LAYER` so the rasterizer picks the per-view
    * framebuffer layer AND so the FS can read the view index back as `gl_Layer` (the FS path of
    * this pass rewrites `load_view_index` to `load_layer_id`). SFN on R8xx has no dedicated
    * `VARYING_SLOT_VIEW_INDEX` export — the layer slot stands in for both roles.
    *
    * `nir_create_variable_with_location` (vs. raw `nir_variable_create`) increments
    * `shader->num_outputs` and seeds `driver_location`; the `outputs_written` bit tells any
    * NIR pass between here and `nir_shader_gather_info` (dead-var removal, link-time varying
    * compaction, FS input matching) that this slot is live.
    */
   nir_variable * const layer_id_out =
      nir_create_variable_with_location(shader, nir_var_shader_out, VARYING_SLOT_LAYER,
                                        glsl_uint_type());
   /* Diagnostic: if TERAKAN_DEBUG_FORCE_LAYER is set, replace the per-instance view_index
    * exported to VARYING_SLOT_LAYER with a hard-coded constant. Isolates "does LAYER routing
    * work on popcount>1 at all" from "is instance_id auto-load correct". */
   char const * const force_layer_env = getenv("TERAKAN_DEBUG_FORCE_LAYER");
   nir_def * const layer_value =
      force_layer_env != NULL ? nir_imm_int(&b, atoi(force_layer_env)) : view_index;
   nir_store_var(&b, layer_id_out, layer_value, 0x1);
   shader->info.outputs_written |= BITFIELD64_BIT(VARYING_SLOT_LAYER);

   /* TERAKAN_INSTR: confirm the VS multiview path actually fires and installs the LAYER store.
    * Cross-check with the matching SFN probe in sfn_shader_vs.cpp VARYING_SLOT_LAYER case. */
   fprintf(stderr, "TERAKAN_INSTR[multiview]: stage=VS view_mask=0x%08x layer_store=installed "
                   "(driver_location=%d outputs_written_now=0x%016llx)\n",
           view_mask, layer_id_out->data.driver_location,
           (unsigned long long)shader->info.outputs_written);

   /* The Vulkan-visible instance ID is `raw / popcount`. */
   nir_def * const real_instance_id =
      nir_udiv_imm(&b, instance_id_with_views, util_bitcount(view_mask));

   nir_foreach_block (block, entrypoint) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic) {
            continue;
         }
         nir_intrinsic_instr * const intr = nir_instr_as_intrinsic(instr);
         switch (intr->intrinsic) {
         case nir_intrinsic_load_instance_id:
            if (&intr->def != instance_id_with_views) {
               nir_def_replace(&intr->def, real_instance_id);
            }
            break;
         case nir_intrinsic_load_view_index:
            nir_def_replace(&intr->def, view_index);
            break;
         default:
            break;
         }
      }
   }

   return nir_progress(true, entrypoint, nir_metadata_control_flow);
}
