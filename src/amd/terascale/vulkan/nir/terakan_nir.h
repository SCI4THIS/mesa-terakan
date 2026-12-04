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

#ifndef TERAKAN_NIR_H
#define TERAKAN_NIR_H

#include "terakan_pipeline_layout.h"

#include "util/bitset.h"
#include "nir.h"
#include "nir_builder.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Generates buffer resource load intrinsics for a buffer resource with a stride of 1 producing a
 * NIR vector.
 * byte_address_alignment == 0 is treated as component size alignment.
 */
nir_def * terakan_nir_load_raw_resource_buffer(nir_builder * b, unsigned num_components,
                                               unsigned bit_size, enum gl_access_qualifier access,
                                               unsigned resource_index_base,
                                               nir_def * resource_index, unsigned byte_address_base,
                                               nir_def * byte_address,
                                               unsigned byte_address_alignment);

/* Compact fragment shader data output locations, so all RTVs precede all UAVs as required and to be
 * able to allocate arrays of UAVs without fragmentation, and so there are no holes in
 * CB_SHADER_MASK, which, according to RadeonSI (but apparently applicable to earlier generations),
 * may cause hangs.
 * The mask of which pre-compaction fragment data outputs are used is written to
 * uncompacted_locations_out.
 */
bool terakan_nir_compact_fragment_data_locations(nir_shader * shader,
                                                 uint8_t * uncompacted_locations_out);

/* Translate Vulkan set and binding indices and push constant loads into hardware constant indices,
 * and lower various instructions involving bindings into TeraScale-specific intrinsics and logic.
 *
 * Works with instructions generated from nir_lower_explicit_io.
 *
 * It's recommended to run nir_opt_load_store_vectorize before the pass, as this transforms certain
 * loads and stores into hardware-specific intrinsics.
 */
bool terakan_nir_lower_bindings(nir_shader * shader, struct terakan_pipeline_layout const * layout,
                                BITSET_WORD * resources_needed, uint32_t * samplers_needed);

/* Lower VK_KHR_multiview: for view_mask != 0 in a VS, rewrite load_instance_id to the
 * Vulkan-visible instance ID, replace load_view_index with the decoded view, and emit
 * stores to VARYING_SLOT_LAYER (so layered rendering targets the right framebuffer layer)
 * and VARYING_SLOT_VIEW_INDEX (so fragment stage can read gl_ViewIndex). FS lowers
 * load_view_index to load_layer_id. Compute is a no-op. For view_mask == 0, all stages
 * just scrub any stray load_view_index to zero so SFN never sees the intrinsic.
 * Modelled on anv_nir_lower_multiview.c.
 */
bool terakan_nir_lower_multiview(nir_shader * shader, uint32_t view_mask);

/* Divide the sample coordinates by `textureSize(tex, 0)` for `txl` / `txd` operations that may
 * observe a sampler created with `unnormalizedCoordinates`, predicated on the per-stage mask in
 * `terakan_push_constants_driver::sampler_unnormalized`. R8xx has no `FORCE_UNNORMALIZED` in the
 * sampler constant (Cayman-only), so this stands in for that register bit. Must run after
 * terakan_nir_lower_bindings, because it emits an additional load_buffer_resource_r600 reaching
 * into the push-constant buffer whose resource slot that pass assigns.
 */
bool terakan_nir_lower_unnormalized_coordinates(nir_shader * shader,
                                                BITSET_WORD * resources_needed,
                                                uint32_t * driver_constants_needed);

#ifdef __cplusplus
}
#endif

#endif /* TERAKAN_NIR_H */
