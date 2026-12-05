/*
 * Copyright © 2024 Vitaliy Triang3l Kuzmin
 *
 * Based in part on radv_physical_device.c which is:
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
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

#include "terakan_physical_device.h"

#include "terakan_descriptor.h"
#include "terakan_entrypoints.h"
#include "terakan_hw_state.h"
#include "terakan_image.h"
#include "terakan_instance.h"
#include "terakan_limits.h"
#include "terakan_push_constants.h"
#include "terakan_vertex_input.h"
#include "terakan_wsi.h"

#include "compiler/shader_enums.h"
#include "gallium/drivers/r600/r600_isa.h"
#include "gallium/drivers/r600/sfn/sfn_nir.h"
#include "util/build_id.h"
#include "util/macros.h"
#include "util/mesa-blake3.h"
#include "util/u_math.h"
#include "vk_alloc.h"
#include "vk_device.h"
#include "vk_extensions.h"
#include "vk_log.h"
#include "vk_util.h"
#include "wsi_common.h"

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum radeon_family
terakan_physical_device_get_chip_family(uint32_t const pci_device_id)
{
   /* CHIP_UNKNOWN is not an error, as this function is used in filtering out unsupported physical
    * devices.
    */
   enum radeon_family chip_family = CHIP_UNKNOWN;
   switch (pci_device_id) {
#define CHIPSET(chipset_pci_id, chipset_name, chipset_family)                                      \
   case chipset_pci_id:                                                                            \
      chip_family = CHIP_##chipset_family;                                                         \
      break;
#include "pci_ids/r600_pci_ids.h"
#undef CHIPSET
   }
   return chip_family;
}

char const *
terakan_physical_device_chip_family_name(enum radeon_family const chip_family)
{
   switch (chip_family) {
   case CHIP_CEDAR:
      return "Cedar";
   case CHIP_REDWOOD:
      return "Redwood";
   case CHIP_JUNIPER:
      return "Juniper";
   case CHIP_CYPRESS:
      return "Cypress";
   case CHIP_HEMLOCK:
      return "Hemlock";
   case CHIP_PALM:
      return "Palm";
   /* sumo_id.h DEVICE_ID_SUMO_SUPER_* correspond to CHIP_SUMO, non-SUPER are CHIP_SUMO2.
    * SUMO also has more SIMDs, render backends and contexts.
    */
   case CHIP_SUMO:
      return "SuperSumo";
   case CHIP_SUMO2:
      return "Sumo";
   case CHIP_BARTS:
      return "Barts";
   case CHIP_TURKS:
      return "Turks";
   case CHIP_CAICOS:
      return "Caicos";
   case CHIP_CAYMAN:
      return "Cayman";
   case CHIP_ARUBA:
      return "Aruba";
   default:
      assert(!"Unsupported GFX chip family");
      return "Evergreen/Northern Islands";
   }
}

void
terakan_physical_device_chip_family_info_init(
   enum radeon_family const chip_family,
   struct terakan_physical_device_chip_family_info * const chip_family_info_out)
{
   assert(terakan_physical_device_is_chip_family_supported(chip_family));

   chip_family_info_out->chip_family = chip_family;
   bool const is_r9xx = chip_family >= CHIP_CAYMAN;
   chip_family_info_out->is_r9xx = is_r9xx;

   switch (chip_family) {
   case CHIP_PALM:
   case CHIP_SUMO:
   case CHIP_SUMO2:
   case CHIP_ARUBA:
      chip_family_info_out->has_dedicated_vram = false;
      break;
   default:
      chip_family_info_out->has_dedicated_vram = true;
   }

   switch (chip_family) {
   case CHIP_CEDAR:
   case CHIP_PALM:
   case CHIP_SUMO:
   case CHIP_SUMO2:
   case CHIP_CAICOS:
      chip_family_info_out->has_vertex_cache = false;
      break;
   default:
      /* R9xx vertex fetch always goes through the texture cache, but DRM Radeon 2.50.0 and the
       * Gallium R600 driver set SQ_CONFIG.VC_ENABLE to 1 on it.
       */
      chip_family_info_out->has_vertex_cache = true;
   }

   if (is_r9xx) {
      chip_family_info_out->sq_max_threads = 256;
      chip_family_info_out->sq_ps_threads_r8xx = 0;
   } else {
      switch (chip_family) {
      case CHIP_CEDAR:
      case CHIP_PALM:
      case CHIP_CAICOS:
         chip_family_info_out->sq_max_threads = 192;
         break;
      default:
         chip_family_info_out->sq_max_threads = 248;
      }

      switch (chip_family) {
      case CHIP_CEDAR:
      case CHIP_PALM:
      case CHIP_SUMO:
      case CHIP_SUMO2:
         chip_family_info_out->sq_ps_threads_r8xx = 96;
         break;
      default:
         chip_family_info_out->sq_ps_threads_r8xx = 128;
      }
   }

   switch (chip_family) {
   case CHIP_CEDAR:
   case CHIP_REDWOOD:
   case CHIP_PALM:
   case CHIP_SUMO:
   case CHIP_TURKS:
   case CHIP_CAICOS:
      chip_family_info_out->sq_max_stack_entries = 256;
      break;
   default:
      chip_family_info_out->sq_max_stack_entries = 512;
   }
}

/* Winsys-specific extensions are not handled, they should be configured by the
 * get_winsys_extensions winsys callback.
 * deviceUUID is not set as well, expected to be configured by the winsys.
 */
static void
terakan_physical_device_get_capabilities(
   struct terakan_instance const * const instance, uint32_t const pci_device_id,
   struct terakan_physical_device_chip_family_info const * const chip_family_info,
   unsigned const tile_pipe_interleave_bytes_log2, VkDeviceSize const min_memory_map_alignment,
   uint32_t const clock_crystal_frequency_hz, VkDeviceSize const max_memory_allocation_size,
   struct vk_device_extension_table * const extensions_out, struct vk_features * const features_out,
   struct vk_properties * const properties_out)
{
   memset(extensions_out, 0, sizeof(*extensions_out));
   memset(features_out, 0, sizeof(*features_out));
   memset(properties_out, 0, sizeof(*properties_out));

   /* Vulkan 1.0. */

   features_out->robustBufferAccess = true;
   features_out->fullDrawIndexUint32 = true;
   features_out->imageCubeArray = true;
   features_out->independentBlend = true;
   /* geometryShader / tessellationShader: optional in Vulkan 1.0 (spec Table 32). R600 / Evergreen
    * hardware supports both GS and tess stages, but SFN compiler support and the vk_runtime
    * pipeline plumbing are large self-contained workstreams. Deferred past the v1.0 end-state
    * marker; left false until those workstreams land.
    */
   /* sampleRateShading: optional in Vulkan 1.0 (spec Table 32). Enabling per-sample FS execution on
    * Evergreen requires wiring the SPI_PS_INPUT_CNTL/PERSAMPLE bits, SPI_INPUT_Z/POS_W per-sample
    * sources and PA_SC_AA_CONFIG::MSAA_NUM_SAMPLES into dynamic hw_state_draw, plus an SFN key path
    * that pins Interp sources to sample rate. Deferred past the v1.0 end-state marker.
    */
   features_out->dualSrcBlend = true;
   features_out->logicOp = true;
   features_out->multiDrawIndirect = true;
   /* drawIndirectFirstInstance: on R600 / Evergreen the CP writes SQ_VTX_START_INST_LOC directly
    * from VkDrawIndirectCommand::firstInstance when it processes DRAW_[INDEX_]INDIRECT (see the
    * comment above terakan_invalidate_vertex_instance_offsets_after_indirect in terakan_draw.c).
    * The fetch shader reads SQ_VTX_START_INST_LOC the same way for direct and indirect draws, so
    * no shim buffer is required.
    */
   features_out->drawIndirectFirstInstance = true;
   features_out->depthClamp = true;
   features_out->depthBiasClamp = true;
   features_out->fillModeNonSolid = true;
   /* wideLines: optional in Vulkan 1.0 (spec Table 32). Enabling it requires a CmdSetLineWidth
    * entrypoint feeding PA_SU_LINE_CNTL::WIDTH (currently emitted once as the hardcoded 1-pixel
    * value in terakan_command_buffer.c) through hw_state_draw as dynamic state, plus a
    * lineWidthRange expansion in Table 32 reporting. Deferred past the v1.0 end-state marker; the
    * pointSizeRange / lineWidthRange = [1.0, 1.0] values already reported satisfy the spec in the
    * false case.
    */
   /* largePoints: optional in Vulkan 1.0. Would need the VS point-size export plumbed through
    * PA_CL_VS_OUT_CNTL::USE_VTX_POINT_SIZE and the per-draw PA_SU_POINT_SIZE register (currently
    * hardcoded to the 1-pixel 8.3-fixed-point value in terakan_command_buffer.c). Deferred along
    * with wideLines; same spec-conformant [1.0, 1.0] pointSizeRange.
    */
   /* alphaToOne: optional in Vulkan 1.0. Would need an SFN shader key that rewrites the
    * fragment-shader W export to the constant-1 selector when the pipeline's
    * VkPipelineMultisampleStateCreateInfo::alphaToOneEnable is true (mirrors r600_state.c:361-362
    * and the FS W-export fixup in sfn_fill_bytecode.cpp:149 in the gallium driver). Deferred past
    * the v1.0 end-state marker.
    */
   features_out->multiViewport = true;
   features_out->samplerAnisotropy = true;
   features_out->textureCompressionBC = true;
   /* ZPASS_DONE on Evergreen produces an exact per-sample count regardless of the hint, so the
    * baseline OCCLUSION path (terakan_CmdBeginQuery / terakan_CmdEndQuery emitting ZPASS_DONE
    * PKT3_EVENT_WRITE pairs) already satisfies the precise-sample contract.
    */
   features_out->occlusionQueryPrecise = true;
   /* pipelineStatisticsQuery: optional in Vulkan 1.0 (spec Table 32 does not require it). Left
    * false unconditionally; the baseline queries workstream only targets occlusion + timestamp.
    */
   /* fragmentStoresAndAtomics: optional in Vulkan 1.0. Would require routing image stores and
    * atomics through the pixel shader stage (currently only compute-style stages use UAV write
    * paths). Deferred past the v1.0 end-state marker.
    */
   /* shaderTessellationAndGeometryPointSize: can only matter once geometryShader /
    * tessellationShader are advertised. Tracks their status; stays false while those are false.
    */
   /* shaderImageGatherExtended: OpImageGather is already supported with a non-constant Offset on
    * R600 / Evergreen via the gather4_o / gather4_c_o FETCH opcodes
    * (TexInstr::Inputs::get_opcode in src/gallium/drivers/r600/sfn/sfn_instr_tex.cpp:875-879
    * selects them when nir_tex_src_offset is not a const value), and nir_lower_tex is already
    * configured with lower_tg4_offsets = true, so OpImageGather with ConstOffsets (4 explicit
    * per-tap offsets) is lowered to four plain OpImageGathers with constant offsets ahead of
    * backend emission.
    */
   features_out->shaderImageGatherExtended = true;
   /* shaderStorageImageExtendedFormats: optional in Vulkan 1.0 (spec Table 32). Requires the
    * extended format list (spec Table 69, ~40 formats beyond the mandatory 15) to carry
    * VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT. terakan_format.c already sets STORAGE_IMAGE_BIT for
    * every format that satisfies the CB UAV + SQ texture/vertex-fetch triangle, but a full audit
    * against Table 69 has not been done; flip to true once the audit lands.
    */
   /* shaderStorageImageMultisample: optional in Vulkan 1.0. Permanently incompatible with the
    * current storageImageSampleCounts = VK_SAMPLE_COUNT_1_BIT reporting; MSAA storage images would
    * additionally require UAV MSAA plumbing in SFN and the color buffer path. Deferred.
    */
   /* shaderStorageImageReadWithoutFormat / shaderStorageImageWriteWithoutFormat: optional in
    * Vulkan 1.0. terakan_format.c already sets VK_FORMAT_FEATURE_2_STORAGE_{READ,WRITE}_WITHOUT_
    * FORMAT_BIT unconditionally whenever STORAGE_IMAGE_BIT / STORAGE_TEXEL_BUFFER_BIT is granted,
    * so the per-format side is complete. The device-level flags stay false because no shader
    * stage can actually exercise storage images today (fragmentStoresAndAtomics is false and
    * vkCreateComputePipelines returns VK_ERROR_FEATURE_NOT_PRESENT); flip to true alongside the
    * compute pipeline workstream once SFN image_load / image_store paths are verified against a
    * compute shader using OpImageRead / OpImageWrite without a Format decoration.
    */
   /* shaderUniformBufferArrayDynamicIndexing, shaderSampledImageArrayDynamicIndexing:
    * terakan_nir_lower_bindings_instr lowers load_ubo (and the UBO-side of
    * STORAGE_BUFFER_DYNAMIC) through terakan_nir_load_raw_resource_buffer, which carries the
    * non-constant array_index SSA into nir_load_buffer_resource_r600; SFN then picks it up in
    * Shader::emit_load_buffer_resource (sfn_shader.cpp:1739-1754) and emits a GPR-sourced
    * resource register when nir_src_as_const_value(instr->src[0]) is null. Sampled images
    * follow the same shape via nir_tex_src_texture_offset / nir_tex_src_sampler_offset, which
    * TexInstr::Inputs::get_opcode uses to pick GATHER4_O / GATHER4_C_O and SET_TEXTURE_OFFSETS
    * paths. Dynamic indexing of storage buffers (writes/atomics) and storage images stays
    * false pending backend-side intrinsic plumbing - terakan_nir_lower_bindings_instr does
    * not yet lower nir_intrinsic_store_ssbo / nir_intrinsic_image_* through a
    * dynamically-indexed resource chain.
    */
   features_out->shaderUniformBufferArrayDynamicIndexing = true;
   features_out->shaderSampledImageArrayDynamicIndexing = true;
   features_out->shaderClipDistance = true;
   features_out->shaderCullDistance = true;
   /* shaderFloat64: Evergreen has no fp64 ALU path. Permanent false. */
   /* shaderResourceMinLod: optional in Vulkan 1.0. SPIR-V OpImageSample*Lod with MinLod would need
    * TC MinLod support investigation on Evergreen (per-sample-op clamp interaction with the
    * sampler's MinLod). Not blocking v1.0; deferred.
    */
   /* variableMultisampleRate: optional in Vulkan 1.0. Would depend on sample-rate shading being
    * meaningfully supported (so that per-subpass sample-rate variation has an observable effect).
    * Deferred along with sampleRateShading.
    */
   /* The ZPASS_DONE counter is GPU-side state latched by Begin at the primary command buffer, so
    * draws executed by nested secondary command buffers are counted automatically between the
    * primary's Begin and End EVENT_WRITE pairs — no driver bookkeeping needed.
    */
   features_out->inheritedQueries = true;

   properties_out->apiVersion = TERAKAN_API_VERSION;
   properties_out->driverVersion = vk_get_driver_version();
   properties_out->vendorID = TERAKAN_PHYSICAL_DEVICE_VENDOR_ID_ATI;
   properties_out->deviceID = pci_device_id;
   properties_out->deviceType = chip_family_info->has_dedicated_vram
                                   ? VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                                   : VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
   snprintf(properties_out->deviceName, sizeof(properties_out->deviceName),
            "AMD R%cxx %s (Terakan)", chip_family_info->is_r9xx ? '9' : '8',
            terakan_physical_device_chip_family_name(chip_family_info->chip_family));

   /* pipelineCacheUUID: derive from the driver's build-id and the GPU identity so cached
    * pipelines are invalidated when either the driver is rebuilt or the device changes.
    */
   {
      blake3_hasher cache_hasher;
      _mesa_blake3_init(&cache_hasher);
#if HAVE_BUILD_ID
      struct build_id_note const * const note =
         build_id_find_nhdr_for_addr((void const *)terakan_physical_device_get_capabilities);
      if (note != NULL) {
         unsigned const id_len = build_id_length(note);
         _mesa_blake3_update(&cache_hasher, build_id_data(note), id_len);
      }
#endif
      uint32_t const chip = (uint32_t)chip_family_info->chip_family;
      _mesa_blake3_update(&cache_hasher, &chip, sizeof(chip));
      _mesa_blake3_update(&cache_hasher, &pci_device_id, sizeof(pci_device_id));
      blake3_hash cache_hash;
      _mesa_blake3_final(&cache_hasher, cache_hash);
      STATIC_ASSERT(VK_UUID_SIZE <= sizeof(cache_hash));
      memcpy(properties_out->pipelineCacheUUID, cache_hash, VK_UUID_SIZE);
   }

   properties_out->maxImageDimension1D = TERAKAN_IMAGE_MAX_WIDTH_HEIGHT;
   properties_out->maxImageDimension2D = TERAKAN_IMAGE_MAX_WIDTH_HEIGHT;
   properties_out->maxImageDimension3D = TERAKAN_IMAGE_MAX_TARGET_SLICES;
   properties_out->maxImageDimensionCube = TERAKAN_IMAGE_MAX_WIDTH_HEIGHT;
   properties_out->maxImageArrayLayers = TERAKAN_IMAGE_MAX_TARGET_SLICES;

   /* Buffer UAVs have LINEAR_ALIGNED array mode, and thus alignment equal to the pipe interleave,
    * with the offset (in element units) applied in shaders. Adding the offset may result in
    * out-of-bounds index values near UINT32_MAX wrapping and becoming valid indices near 0. Instead
    * of comparing the index to the buffer size in shaders to implement robustness with the offset,
    * the index value can be clamped to this maximum range as unsigned so that adding any alignment
    * offset after the clamping won't cause wraparound.
    */
   uint32_t const max_uav_range_bytes = ~(((uint32_t)1 << tile_pipe_interleave_bytes_log2) - 1);

   /* Vertex fetch constants have 32-bit size minus one in bytes, so the theoretical maximum element
    * count depends on the element size. But instead of exposing the worst case value, letting
    * maxMemoryAllocationSize impose that limitation instead, which as of this writing never exceeds
    * UINT32_MAX (also rounded down to the pipe interleave so the maximum valid size still makes it
    * possible to provide the padding for UAV alignment base offsetting).
    */
   properties_out->maxTexelBufferElements = max_uav_range_bytes;

   properties_out->maxUniformBufferRange = TERAKAN_KCACHE_HW_MAX_BUFFER_SIZE_BYTES;

   properties_out->maxStorageBufferRange = max_uav_range_bytes;

   properties_out->maxPushConstantsSize = TERAKAN_PUSH_CONSTANTS_APP_SIZE_BYTES;

   properties_out->maxMemoryAllocationCount = UINT32_MAX;

   properties_out->maxSamplerAllocationCount = UINT32_MAX;

   properties_out->bufferImageGranularity = 1;

   properties_out->maxPerStageDescriptorSamplers = TERAKAN_SAMPLER_HW_COUNT_PER_STAGE;
   properties_out->maxPerStageDescriptorUniformBuffers = instance->max_per_stage_uniform_buffers;
   properties_out->maxPerStageDescriptorStorageBuffers = instance->max_per_stage_storage_buffers;
   properties_out->maxPerStageDescriptorSampledImages = instance->max_per_stage_sampled_images;
   properties_out->maxPerStageDescriptorStorageImages =
      TERAKAN_COLOR_HW_RTV_AND_UAV_COUNT - instance->max_per_stage_storage_buffers;
   properties_out->maxPerStageDescriptorInputAttachments =
      instance->max_per_stage_input_attachments;
   properties_out->maxColorAttachments = TERAKAN_COLOR_HW_RTV_COUNT;

   properties_out->maxPerStageResources = properties_out->maxPerStageDescriptorUniformBuffers +
                                          properties_out->maxPerStageDescriptorStorageBuffers +
                                          properties_out->maxPerStageDescriptorSampledImages +
                                          properties_out->maxPerStageDescriptorStorageImages +
                                          properties_out->maxPerStageDescriptorInputAttachments +
                                          properties_out->maxColorAttachments;

   properties_out->maxDescriptorSetSamplers =
      properties_out->maxPerStageDescriptorSamplers * MESA_SHADER_STAGES;
   properties_out->maxDescriptorSetUniformBuffers =
      properties_out->maxPerStageDescriptorUniformBuffers * MESA_SHADER_STAGES;
   properties_out->maxDescriptorSetUniformBuffersDynamic =
      properties_out->maxDescriptorSetUniformBuffers;
   properties_out->maxDescriptorSetStorageBuffers =
      properties_out->maxPerStageDescriptorStorageBuffers * MESA_SHADER_STAGES;
   properties_out->maxDescriptorSetStorageBuffersDynamic =
      properties_out->maxDescriptorSetStorageBuffers;
   properties_out->maxDescriptorSetSampledImages =
      properties_out->maxPerStageDescriptorSampledImages * MESA_SHADER_STAGES;
   properties_out->maxDescriptorSetStorageImages =
      properties_out->maxPerStageDescriptorStorageImages * MESA_SHADER_STAGES;
   properties_out->maxDescriptorSetInputAttachments =
      properties_out->maxPerStageDescriptorInputAttachments;

   /* There are no descriptor sets in the hardware, and technically there's no limit because sets
    * can be empty, but other drivers generally provide small numbers of bound sets, so expose a
    * finite amount assuming that every binding can be in its own set.
    */
   uint32_t const max_per_set_descriptors = properties_out->maxDescriptorSetSamplers +
                                            properties_out->maxDescriptorSetUniformBuffers +
                                            properties_out->maxDescriptorSetStorageBuffers +
                                            properties_out->maxDescriptorSetSampledImages +
                                            properties_out->maxDescriptorSetStorageImages +
                                            properties_out->maxDescriptorSetInputAttachments;
   properties_out->maxBoundDescriptorSets = max_per_set_descriptors;

   properties_out->maxVertexInputAttributes = TERAKAN_VERTEX_INPUT_MAX_ATTRIBUTES;
   properties_out->maxVertexInputBindings = TERAKAN_RESOURCE_HW_COUNT_FETCH;
   properties_out->maxVertexInputAttributeOffset = UINT16_MAX;
   /* R8xx has 11 bits for the stride in bytes (max 2047), R9xx has 12 bits (max 4095). Vulkan
    * 1.0 requires >= 2048. The fetch-shader #2048StrideAs1024 workaround
    * (`bindings_with_2048_stride_workaround` in terakan_vertex_input.c) programs the fetch
    * constant with stride=1024 and doubles the index in the shader, so an effective stride of
    * 2048 is representable on R8xx. The per-vertex path is complete (R0.X=vertex_id is populated
    * by SFN).
    *
    * The per-instance path additionally expects R0.Z to carry the base-instance value: the
    * fetch-shader synthesises the fetch index as `instance_id * 2 + R0.Z` for divisor 1,
    * `(instance_id / divisor) * 2 + R0.Z` for divisor > 1, and just `R0.Z` for divisor 0.
    * SFN does not currently emit a `MOV R0.Z, base_instance` preamble — base_instance reaches
    * shaders through the draw-parameters CB (`sfn/sfn_shader_vs.cpp:530-533`), not pinned into
    * R0.Z. Neither upstream gallium nor the alt-tree reference does this either.
    *
    * Current carve-out (option (b)): advertise 2048 on R8xx and reject at pipeline-create time
    * any static-stride-2048 binding that carries a per-instance attribute (see
    * `terakan_pipeline_graphics_vertex_input_init`). This keeps the common per-vertex max-stride
    * path working while preventing silent miscompile for the per-instance case. Dynamic-stride
    * (`VK_EXT_extended_dynamic_state` / `VK_EXT_vertex_input_dynamic_state`) at stride 2048 with
    * a per-instance binding is a known hole — the stride isn't known at pipeline-create time and
    * CmdBindVertexBuffers2 has no VkResult to return — if an app hits it, fetches will be
    * wrong. Cleaning this up requires option (a): an SFN change that, when the pipeline flags
    * the fetch shader needs the workaround for any instance binding, emits `MOV R0.Z,
    * base_instance` as a VS preamble (gated on a new shader key bit because SFN is shared with
    * gallium, and must reject at pipeline compile time on collision with primitive_id R0.Z
    * pinning at `sfn_shader_vs.cpp:521-524`). Preferred fix: (a), tracked as a post-1.0 item.
    *
    * R9xx reports the hardware max (4095), satisfying the 2048 minimum directly without any
    * workaround.
    */
   properties_out->maxVertexInputBindingStride = chip_family_info->is_r9xx ? 4095 : 2048;

   properties_out->maxVertexOutputComponents = 4 * TERAKAN_LIMITS_HW_PARAMETER_CACHE_VECTOR_COUNT;

   /* Tessellation / geometry shader limits (max*TessellationGenerationLevel,
    * maxTessellationPatchSize, maxTessellationControlPerVertex*, maxTessellationControlPerPatch*,
    * maxTessellationEvaluation*, maxGeometryShaderInvocations, maxGeometryInput*,
    * maxGeometryOutput*): Vulkan 1.0 Table 32 allows these to stay zero when the corresponding
    * tessellationShader / geometryShader features are not advertised, which they are not here
    * (see features block above). The zero-fill from vk_physical_device_properties already covers
    * these fields; they will be filled in alongside the SFN tess/GS workstreams past the v1.0
    * end-state marker.
    */

   properties_out->maxFragmentInputComponents = 4 * TERAKAN_LIMITS_HW_PARAMETER_CACHE_VECTOR_COUNT;

   properties_out->maxFragmentOutputAttachments = TERAKAN_COLOR_HW_RTV_COUNT;
   properties_out->maxFragmentDualSrcAttachments = 1;
   properties_out->maxFragmentCombinedOutputResources = TERAKAN_COLOR_UAV_COUNT_PIXEL;

   properties_out->maxComputeSharedMemorySize =
      sizeof(uint32_t) * TERAKAN_LIMITS_HW_LDS_SIMD_DWORD_COUNT;

   properties_out->maxComputeWorkGroupCount[0] = TERAKAN_LIMITS_HW_COMPUTE_GROUPS_PER_DIMENSION;
   properties_out->maxComputeWorkGroupCount[1] = TERAKAN_LIMITS_HW_COMPUTE_GROUPS_PER_DIMENSION;
   properties_out->maxComputeWorkGroupCount[2] = TERAKAN_LIMITS_HW_COMPUTE_GROUPS_PER_DIMENSION;
   properties_out->maxComputeWorkGroupInvocations = TERAKAN_LIMITS_HW_COMPUTE_GROUP_SIZE;
   properties_out->maxComputeWorkGroupSize[0] = TERAKAN_LIMITS_HW_COMPUTE_GROUP_SIZE;
   properties_out->maxComputeWorkGroupSize[1] = TERAKAN_LIMITS_HW_COMPUTE_GROUP_SIZE;
   properties_out->maxComputeWorkGroupSize[2] = TERAKAN_LIMITS_HW_COMPUTE_GROUP_SIZE;

   properties_out->subPixelPrecisionBits = 8;
   properties_out->subTexelPrecisionBits = 8;
   properties_out->mipmapPrecisionBits = 8;

   properties_out->maxDrawIndexedIndexValue = UINT32_MAX;

   /* Vulkan 1.0 Table 32 requires maxDrawIndirectCount >= 1. With multiDrawIndirect advertised,
    * the loop in terakan_emit_draw_indirect expands drawCount DRAW_[INDEX_]INDIRECT packets into
    * one command stream, so the practical limit is bounded only by command-buffer growth. Report
    * UINT32_MAX, matching other mesa drivers.
    */
   properties_out->maxDrawIndirectCount = UINT32_MAX;

   properties_out->maxSamplerLodBias = 0x1.0p5f - 0x1.0p-8f;
   properties_out->maxSamplerAnisotropy = 0x1.0p4f;

   properties_out->maxViewports = TERAKAN_HW_STATE_DRAW_MAX_VIEWPORTS;
   properties_out->maxViewportDimensions[0] = TERAKAN_IMAGE_MAX_WIDTH_HEIGHT;
   properties_out->maxViewportDimensions[1] = TERAKAN_IMAGE_MAX_WIDTH_HEIGHT;
   properties_out->viewportBoundsRange[0] = (float)INT16_MIN;
   properties_out->viewportBoundsRange[1] = (float)INT16_MAX;
   properties_out->viewportSubPixelBits = 8;

   properties_out->minMemoryMapAlignment = min_memory_map_alignment;

   /* The largest is for R32G32B32A32 random access targets. */
   properties_out->minTexelBufferOffsetAlignment = sizeof(uint32_t) * 4;

   properties_out->minUniformBufferOffsetAlignment = TERAKAN_KCACHE_HW_LINE_BYTES;

   properties_out->minStorageBufferOffsetAlignment = sizeof(uint32_t);

   properties_out->minTexelOffset = -8;
   properties_out->maxTexelOffset = 8;

   /* Vulkan 1.0 Table 32 requires minTexelGatherOffset <= -8 and maxTexelGatherOffset >= 7.
    * shaderImageGatherExtended is advertised. R600 / Evergreen encodes GATHER4_O offsets through
    * the same 5-bit signed per-component fields as regular texel offsets (OFFSET_X/Y/Z, mask 0x1F
    * in r700_sq.h / eg_sq.h), both when the offset is a constant in the fetch word and when it is
    * sourced from a GPR via the SET_TEXTURE_OFFSETS instruction, so the range does not widen with
    * variable offsets and the same [-8, 8] range applies.
    */
   properties_out->minTexelGatherOffset = -8;
   properties_out->maxTexelGatherOffset = 8;

   /* Vulkan 1.0 Table 32 requires minInterpolationOffset <= -0.5, maxInterpolationOffset
    * >= 0.4375, and subPixelInterpolationOffsetBits >= 4 regardless of feature state. R600 /
    * Evergreen lowers InterpolateAtOffset via NIR (lower_interpolate_at = true) rather than
    * executing it natively, so the Vulkan spec minima are both achievable and tight for this HW.
    * If sample-rate shading ever lands and native EVAL_SAMPLE / EVAL_CENTROID pathing is used,
    * these values may need to widen to match the per-sample interpolation grid; tracks the
    * sampleRateShading feature deferral above.
    */
   properties_out->minInterpolationOffset = -0.5f;
   properties_out->maxInterpolationOffset = 0.4375f;
   properties_out->subPixelInterpolationOffsetBits = 4;

   properties_out->maxFramebufferWidth = TERAKAN_IMAGE_MAX_WIDTH_HEIGHT;
   properties_out->maxFramebufferHeight = TERAKAN_IMAGE_MAX_WIDTH_HEIGHT;
   properties_out->maxFramebufferLayers = TERAKAN_IMAGE_MAX_TARGET_SLICES;

   VkSampleCountFlags const sample_counts =
      VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT;

   properties_out->framebufferColorSampleCounts = sample_counts;
   properties_out->framebufferDepthSampleCounts = sample_counts;
   properties_out->framebufferStencilSampleCounts = sample_counts;
   properties_out->framebufferNoAttachmentsSampleCounts = sample_counts;
   if (chip_family_info->is_r9xx) {
      properties_out->framebufferNoAttachmentsSampleCounts |= VK_SAMPLE_COUNT_16_BIT;
   }

   properties_out->sampledImageColorSampleCounts = sample_counts;
   properties_out->sampledImageIntegerSampleCounts = sample_counts;
   properties_out->sampledImageDepthSampleCounts = sample_counts;
   properties_out->sampledImageStencilSampleCounts = sample_counts;

   properties_out->storageImageSampleCounts = VK_SAMPLE_COUNT_1_BIT;

   properties_out->maxSampleMaskWords = 1;

   if (clock_crystal_frequency_hz != 0) {
      properties_out->timestampComputeAndGraphics = VK_TRUE;
      properties_out->timestampPeriod = (float)(1e9 / (double)clock_crystal_frequency_hz);
   }

   /* R600 / Evergreen expose two PA_CL_VS_OUT_CNTL CCDIST vec4 slots (eight scalar outputs),
    * matched to the terakan_shader_sfn.cpp programming of CLIP_DIST_ENA / CULL_DIST_ENA.
    */
   properties_out->maxClipDistances = 8;
   properties_out->maxCullDistances = 8;
   properties_out->maxCombinedClipAndCullDistances = 8;

   properties_out->discreteQueuePriorities = 2;

   /* Vulkan 1.0 Table 32 requires pointSizeRange / lineWidthRange to be filled even when the
    * largePoints / wideLines features are not advertised. The required values in that case are
    * [1.0, 1.0] with granularity 0.0 (indicating that only a single size/width is supported).
    * Expansion to the full HW range is linked to the largePoints / wideLines feature deferral in
    * the features block above; this field tracks their status and stays [1.0, 1.0] while those
    * features are false.
    */
   properties_out->pointSizeRange[0] = 1.0f;
   properties_out->pointSizeRange[1] = 1.0f;
   properties_out->pointSizeGranularity = 0.0f;
   properties_out->lineWidthRange[0] = 1.0f;
   properties_out->lineWidthRange[1] = 1.0f;
   properties_out->lineWidthGranularity = 0.0f;

   /* R600 / Evergreen line rasterization does not follow the "parallelogram" strict-lines rules
    * (Vulkan 1.0 spec, "Basic Line Segment Rasterization"); it uses a diamond-exit style
    * implementation. radv reports strictLines = false for all AMD HW for the same reason.
    */
   properties_out->strictLines = VK_FALSE;

   properties_out->standardSampleLocations = VK_TRUE;

   properties_out->optimalBufferCopyOffsetAlignment = 1;
   properties_out->optimalBufferCopyRowPitchAlignment = 1;

   /* No non-coherent host-visible memory types.
    * Otherwise sysconf(_SC_LEVEL1_DCACHE_LINESIZE) on Linux.
    */
   properties_out->nonCoherentAtomSize = 1;

   /* VK_KHR_sampler_mirror_clamp_to_edge (#15, Vulkan 1.2). */
   extensions_out->KHR_sampler_mirror_clamp_to_edge = true;
   features_out->samplerMirrorClampToEdge = true;

   /* VK_KHR_dynamic_rendering (#45, Vulkan 1.3). */
   extensions_out->KHR_dynamic_rendering = true;
   features_out->dynamicRendering = true;

   /* VK_KHR_external_memory_capabilities (#72, Vulkan 1.1, instance). */
   char const driver_uuid[] = "AMD-MESA-DRV";
   static_assert(sizeof(driver_uuid) <= sizeof(properties_out->driverUUID),
                 "Driver UUID must fit into the Vulkan UUID field.");
   memcpy(properties_out->driverUUID, driver_uuid, sizeof(driver_uuid));

   /* VK_KHR_external_memory (#73, Vulkan 1.1). */
   extensions_out->KHR_external_memory = true;

   /* VK_EXT_depth_clip_enable (#103). */
   extensions_out->EXT_depth_clip_enable = true;
   features_out->depthClipEnable = true;

   /* VK_KHR_dedicated_allocation (#128, Vulkan 1.1). */
   extensions_out->KHR_dedicated_allocation = true;

   /* VK_KHR_bind_memory2 (#158, Vulkan 1.1). */
   extensions_out->KHR_bind_memory2 = true;

   /* VK_KHR_maintenance3 (#169, Vulkan 1.1). Reuses the same maxBoundDescriptorSets-feeding
    * `max_per_set_descriptors` running total for maxPerSetDescriptors; maxMemoryAllocationSize
    * comes from the winsys (bounded by 32-bit within-allocation addressing as noted at the
    * VK_KHR_maintenance4 TODO below).
    */
   extensions_out->KHR_maintenance3 = true;
   properties_out->maxPerSetDescriptors = max_per_set_descriptors;
   properties_out->maxMemoryAllocationSize = max_memory_allocation_size;

   /* VK_KHR_storage_buffer_storage_class (#132, Vulkan 1.1). API-less extension; promotes SPIR-V
    * StorageBuffer storage class as an alternative to Uniform for SSBOs. terakan_nir_lower_bindings
    * already lowers SSBO loads/stores through the same nir_load_buffer_resource_r600 path whether
    * they came from SPIR-V's Uniform-with-BufferBlock or StorageBuffer, so advertising is free.
    */
   extensions_out->KHR_storage_buffer_storage_class = true;

   /* VK_KHR_relaxed_block_layout (#145, Vulkan 1.1). API-less extension; relaxes the SPIR-V
    * ArrayStride / MatrixStride rules for scalar-sized members. SFN consumes nir load_ubo /
    * load_ssbo intrinsics with arbitrary byte offsets, so the relaxed layout flows through
    * naturally.
    */
   extensions_out->KHR_relaxed_block_layout = true;

   /* VK_KHR_shader_draw_parameters (#64, Vulkan 1.1). Exposes gl_BaseVertex / gl_BaseInstance /
    * gl_DrawID. SFN routes all three through the draw-parameters CB
    * (`sfn/sfn_shader_vs.cpp:530-540`), so advertising the feature is sufficient — the SPIR-V
    * capability is auto-derived by vk_physical_device_get_spirv_capabilities from the feature
    * bit.
    */
   extensions_out->KHR_shader_draw_parameters = true;
   features_out->shaderDrawParameters = true;

   /* VK_KHR_descriptor_update_template (#86, Vulkan 1.1). Create/Destroy are provided by vk_runtime
    * (`vk_common_CreateDescriptorUpdateTemplate` / `vk_common_DestroyDescriptorUpdateTemplate` in
    * `src/vulkan/runtime/vk_descriptor_update_template.c`); the driver supplies
    * `terakan_UpdateDescriptorSetWithTemplate`, which walks the stored template entries and
    * replays each as a VkWriteDescriptorSet through the existing `terakan_UpdateDescriptorSets`
    * dispatch. When the template's packing stride matches the natural info-struct size, the whole
    * array goes in a single write; otherwise one write per array element.
    */
   extensions_out->KHR_descriptor_update_template = true;

   /* VK_KHR_maintenance1 (#71, Vulkan 1.1). Grab bag of small API additions: negative-viewport
    * height (vk_runtime translates), `vkTrimCommandPool` (no-op — the command-buffer pool allocator
    * does not retain blocks across resets in this driver, see `terakan_command_pool.c`),
    * `VK_FORMAT_FEATURE_TRANSFER_SRC_BIT` / `TRANSFER_DST_BIT` in format-features (already
    * reported), and `VK_ERROR_OUT_OF_POOL_MEMORY` as an allocation return (already used in
    * `terakan_AllocateDescriptorSets`). No feature struct; just advertise.
    */
   extensions_out->KHR_maintenance1 = true;

   /* VK_KHR_maintenance2 (#118, Vulkan 1.1). Grab bag: `VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE`
    * (vk_runtime image view synth handles the aliasing), `VK_IMAGE_CREATE_EXTENDED_USAGE_BIT`
    * (vk_image_view consults it), stencil-only blit (meta blit shader family already handles the
    * stencil aspect), tessellation domain-origin control (SFN tessellation path honours the NIR
    * `tess_ccw` flag), and image-view usage override via VkImageViewUsageCreateInfo (consumed by
    * vk_image_view). No feature struct for this extension at the core-1.1 fold-in level.
    */
   extensions_out->KHR_maintenance2 = true;

   /* VK_KHR_variable_pointers (#121, Vulkan 1.1). Exposes variablePointersStorageBuffer and the
    * stronger variablePointers feature, both derived from NIR deref lowering which already handles
    * non-constant resource indices for SSBO ops (same plumbing as the
    * shaderStorageBufferArrayDynamicIndexing path). SPIR-V capabilities (VariablePointers,
    * VariablePointersStorageBuffer) are auto-derived from the feature bits by
    * vk_physical_device_get_spirv_capabilities.
    */
   extensions_out->KHR_variable_pointers = true;
   features_out->variablePointersStorageBuffer = true;
   features_out->variablePointers = true;

   /* VK_KHR_multiview (#54, Vulkan 1.1). Multiview is wired through the dynamic-rendering viewMask
    * on the draw-side (`terakan_CmdBeginRendering` captures `VkRenderingInfo::viewMask` into
    * `terakan_state_draw::view_mask`, and `terakan_CmdDraw` / `terakan_CmdDrawIndexed` multiply
    * `instanceCount` by `popcount(view_mask)`) and on the shader side by `terakan_nir_lower_multiview`
    * (modelled on `anv_nir_lower_multiview.c`), which runs in `terakan_shader_spirv_to_nir` with the
    * `viewMask` read from `VkPipelineRenderingCreateInfo` at pipeline-create time. The VS rewrites
    * `load_instance_id` to `raw_instance_id / popcount` and emits a `view_index` value that is
    * stored to `VARYING_SLOT_LAYER` (for layered rendering) and `VARYING_SLOT_VIEW_INDEX` (as a
    * flat interstage for FS `gl_ViewIndex`); the FS lowers `load_view_index` to `load_layer_id`.
    *
    * maxMultiviewViewCount = 6 is the Vulkan 1.1 spec minimum, more than enough for stereo (2) and
    * cube-array single-pass (6). `maxMultiviewInstanceIndex` is the maximum raw instance index
    * (user `instanceCount * popcount(view_mask) + firstInstance - 1`); we cap it at UINT32_MAX / 6
    * so the multiply in terakan_CmdDraw can't overflow for a view_mask with all 6 views enabled.
    *
    * `multiviewGeometryShader` / `multiviewTessellationShader` stay `false` because neither
    * `geometryShader` nor `tessellationShader` is advertised, and the dependent-feature table in
    * the Vulkan spec requires those to be `false` whenever the parent stage is `false`.
    */
   extensions_out->KHR_multiview = true;
   features_out->multiview = true;
   features_out->multiviewGeometryShader = false;
   features_out->multiviewTessellationShader = false;
   properties_out->maxMultiviewViewCount = 6;
   properties_out->maxMultiviewInstanceIndex = UINT32_MAX / 6;

   /* VkPhysicalDeviceSubgroupProperties (Vulkan 1.1 core). Evergreen pixel wavefront is 64 lanes;
    * subgroupSize mirrors `.group_non_uniform_subgroup_size` set in terakan_shader.c. Expose the
    * minimum required operation class — BASIC — for 1.1 conformance; that covers
    * OpGroupNonUniformElect (lowered by SFN's nir_lower_subgroups via
    * `.lower_elect = true` → ballot + find_lsb, and SFN already handles ballot codegen for
    * GL_KHR_shader_subgroup on Evergreen), subgroup barrier / memory barrier (plain NIR barriers),
    * and the SubgroupSize / SubgroupLocalInvocationId built-ins. Supported stages are compute and
    * fragment (the two SFN stages with per-lane wave-qualified execution masks); quad operations
    * across non-fragment stages are not supported. Expanding to VOTE / BALLOT / ARITHMETIC / etc.
    * is a follow-up (tasks #26-#27 of active-vulkan-1.1.md).
    */
   properties_out->subgroupSize = 64;
   properties_out->subgroupSupportedStages = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
   properties_out->subgroupSupportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT;
   properties_out->subgroupQuadOperationsInAllStages = VK_FALSE;
   /* VK_SUBGROUP_FEATURE_VOTE_BIT, BALLOT_BIT, ARITHMETIC_BIT, SHUFFLE_BIT, SHUFFLE_RELATIVE_BIT,
    * CLUSTERED_BIT, QUAD_BIT: deliberately deferred. All optional in Vulkan 1.1; exposing them
    * requires confirming SFN's R600 backend emits the corresponding hardware instructions on
    * non-trivial predicates. The r600 gallium driver advertises GL_KHR_shader_subgroup via the
    * same nir_lower_subgroups pass (see `sfn_nir.cpp:725-735`) but Terakan hasn't exercised
    * ballot / vote codegen through the Vulkan SPIR-V pipeline yet. Follow-up: tasks #26 and #27
    * of active-vulkan-1.1.md.
    */

   /* VK_KHR_16bit_storage (#84, Vulkan 1.1). Deliberately deferred. All four feature bits are
    * optional in 1.1, and Evergreen has no native 16-bit ALU — enabling any would require
    * `nir_lower_mediump_io` + `nir_lower_bit_size` to pack/unpack to 32-bit around loads/stores,
    * and extra pack/unpack hooks in the VS→PS interstage for `storageInputOutput16`. Not required
    * for 1.1 conformance. Follow-up: task #30 of active-vulkan-1.1.md.
    */
   features_out->storageBuffer16BitAccess = false;
   features_out->uniformAndStorageBuffer16BitAccess = false;
   features_out->storagePushConstant16 = false;
   features_out->storageInputOutput16 = false;

   /* VK_KHR_external_semaphore (#78, Vulkan 1.1) and VK_KHR_external_fence (#114, Vulkan 1.1).
    * Core-promoted pairs that let callers chain VkExportSemaphoreCreateInfo /
    * VkExportFenceCreateInfo without being refused — the capabilities query (also core 1.1,
    * handled by vk_common_GetPhysicalDeviceExternalSemaphore/FenceProperties) reports an empty
    * set of exportable handle types since the legacy radeon KMS driver's sync primitives do not
    * expose sync-file (see `winsys/drm_radeon/terakan_physical_device_drm_radeon.c:320-328`), so
    * the _fd handle type is not advertised. Reporting empty handle types is spec-compliant.
    * Tasks #34 / #35 (external_semaphore_fd / external_fence_fd) are therefore deferred — the
    * legacy radeon kernel driver, unlike amdgpu, has no DRM_RADEON_GEM_WAIT_IDLE_WITH_SYNC_FILE
    * or equivalent ioctl to produce a sync_file FD from a GPU command submission.
    */
   extensions_out->KHR_external_semaphore = true;
   extensions_out->KHR_external_fence = true;

   /* VK_KHR_device_group (#61, Vulkan 1.1). Reports a trivial single-device group: all queries
    * about peer-device access, physical-device masks, and multi-device rendering resolve to the
    * one-element case. The vk_runtime per-device entrypoints
    * (`vkGetDeviceGroupPeerMemoryFeatures`, etc.) handle this natively given the physical-device
    * enumeration from the instance side returns a single device per group. No multi-GPU plumbing
    * — Evergreen Vulkan is strictly single-adapter.
    */
   extensions_out->KHR_device_group = true;

   /* VK_KHR_sampler_ycbcr_conversion (#157, Vulkan 1.1). Deferred: multi-planar image layout,
    * Y/U/V plane view synthesis, and the YCbCr→RGB sampler conversion matrix would each add a
    * nontrivial amount of code (meta blit for plane fill-in, sampler-state YCbCr matrix, planar
    * image view creation). The feature is advertised as unsupported — `samplerYcbcrConversion =
    * false` is spec-compliant for a 1.1 driver, since the KHR extension having been promoted to
    * core does not require it be reported supported. Revisit if a CTS 1.1 subtest demands it.
    */
   features_out->samplerYcbcrConversion = false;

   /* `protectedMemory` (Vulkan 1.1 core feature, not a KHR extension). Deferred: Evergreen has no
    * DRM-protected buffer path (no equivalent of the SI+ `TMZ`/`SECURE` encrypted memory flag);
    * the kernel radeon KMS driver does not expose any protected-content marker on BOs either. The
    * Vulkan 1.1 spec explicitly permits `protectedMemory = false` on conformant 1.1
    * implementations; only the Memory Protection feature bit is mandatory-to-report, not
    * mandatory-to-support.
    */
   features_out->protectedMemory = false;

   /* VK_KHR_timeline_semaphore (#208, Vulkan 1.2). */
   extensions_out->KHR_timeline_semaphore = true;
   features_out->timelineSemaphore = true;
   properties_out->maxTimelineSemaphoreValueDifference = UINT64_MAX;

   /* VK_EXT_provoking_vertex (#255). */
   extensions_out->EXT_provoking_vertex = true;
   features_out->provokingVertexLast = true;
   features_out->transformFeedbackPreservesProvokingVertex = true;
   properties_out->provokingVertexModePerPipeline = VK_TRUE;
   properties_out->transformFeedbackPreservesTriangleFanProvokingVertex = VK_TRUE;

   /* VK_EXT_extended_dynamic_state (#268, Vulkan 1.3). */
   extensions_out->EXT_extended_dynamic_state = true;
   features_out->extendedDynamicState = true;

   /* VK_KHR_map_memory2 (#272). */
   extensions_out->KHR_map_memory2 = true;

   /* VK_EXT_pipeline_creation_cache_control (#298, Vulkan 1.3). Terakan has no pipeline cache, so
    * every pipeline create entails a fresh compile. The one observable hook required by the
    * extension is `VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT`: when set, the
    * create-pipeline entrypoints short-circuit with `VK_PIPELINE_COMPILE_REQUIRED` since we would
    * always need to compile. The feature bit itself is informational — applications gate on it
    * before passing the flag.
    */
   extensions_out->EXT_pipeline_creation_cache_control = true;
   features_out->pipelineCreationCacheControl = true;

   /* VK_EXT_texel_buffer_alignment (#282, Vulkan 1.3). */
   extensions_out->EXT_texel_buffer_alignment = true;
   features_out->texelBufferAlignment = true;
   /* Random access target element of the largest format. */
   properties_out->storageTexelBufferOffsetAlignmentBytes = sizeof(uint32_t) * 4;
   properties_out->storageTexelBufferOffsetSingleTexelAlignment = VK_TRUE;
   /* Vertex fetch. */
   properties_out->uniformTexelBufferOffsetAlignmentBytes = sizeof(uint32_t);
   properties_out->uniformTexelBufferOffsetSingleTexelAlignment = VK_TRUE;

   /* VK_EXT_depth_bias_control (#284). */
   extensions_out->EXT_depth_bias_control = true;
   features_out->depthBiasControl = true;
   features_out->leastRepresentableValueForceUnormRepresentation = true;
   features_out->floatRepresentation = true;
   features_out->depthBiasExact = true;

   /* VK_EXT_custom_border_color (#288) and VK_EXT_border_color_swizzle (#412) stay un-advertised
    * for the v1.0 end state. R600 / Evergreen samplers encode border color only as the fixed
    * VK_BORDER_COLOR_{FLOAT,INT}_{TRANSPARENT_BLACK,OPAQUE_BLACK,OPAQUE_WHITE} palette via
    * BORDER_COLOR_TYPE in SQ_TEX_SAMPLER_WORD0_0; arbitrary colors require programming through the
    * SQ_TEX_BORDER_COLOR_* registers whose per-sampler indexing + swizzle semantics still need to
    * be audited against the EXT spec. Deferred past the v1.0 end-state marker.
    */

   /* VK_EXT_4444_formats (#341, Vulkan 1.3). */
   extensions_out->EXT_4444_formats = true;
   features_out->formatA4R4G4B4 = true;
   features_out->formatA4B4G4R4 = true;

   /* VK_EXT_vertex_input_dynamic_state (#353). */
   extensions_out->EXT_vertex_input_dynamic_state = true;
   features_out->vertexInputDynamicState = true;

   /* VK_EXT_depth_clip_control (#356). */
   extensions_out->EXT_depth_clip_control = true;
   features_out->depthClipControl = true;

   /* VK_KHR_format_feature_flags2 (#361, Vulkan 1.3). */
   extensions_out->KHR_format_feature_flags2 = true;

   /* VK_EXT_extended_dynamic_state2 (#378, Vulkan 1.3) stays un-advertised for the v1.0 end state.
    * Advertising the full extension requires CmdSet* implementations for PatchControlPoints,
    * RasterizerDiscardEnable, DepthBiasEnable, LogicOp, and PrimitiveRestartEnable with the
    * matching state objects plumbed through the dynamic-state tracker. The pieces we do support
    * are already exposed individually via VK_EXT_extended_dynamic_state3 and
    * VK_EXT_vertex_input_dynamic_state above; the aggregate extension is deferred until the
    * remaining CmdSet entrypoints and their state slots exist.
    */

   /* VK_EXT_color_write_enable (#382). */
   extensions_out->EXT_color_write_enable = true;
   features_out->colorWriteEnable = true;

   /* VK_KHR_maintenance4 (#414, Vulkan 1.3) stays un-advertised for the v1.0 end state. When it is
    * advertised, maxBufferSize must be reported as UINT32_MAX (per the comment below on 32-bit
    * buffer addressing) and the three `vkGetDeviceBufferMemoryRequirementsKHR`,
    * `vkGetDeviceImageMemoryRequirementsKHR`, and `vkGetDeviceImageSparseMemoryRequirementsKHR`
    * entrypoints need stubs that forward to the regular Get*MemoryRequirements paths with a
    * temporary buffer / image. Deferred past the v1.0 end-state marker.
    *
    * Addresses within buffers are limited to 32 bits in several places:
    * - Index buffer binding via INDEX_BASE.
    * - Wraparound in copying (most importantly image copying) not handled.
    * The DRM Radeon driver, however, limits addresses within device memory to 32 bits in various
    * areas as of 2.50.0, so there's no sufficient justification for making workarounds to support
    * more.
    */

   /* VK_EXT_non_seamless_cube_map (#423). */
   extensions_out->EXT_non_seamless_cube_map = true;
   features_out->nonSeamlessCubeMap = true;

   /* VK_EXT_extended_dynamic_state3 (#456). All 10 features below have matching CmdSet*EXT
    * entrypoints: DepthClampEnable, PolygonMode, SampleMask, LogicOpEnable, ColorBlendEnable,
    * ColorBlendEquation, ColorWriteMask, ProvokingVertexMode, DepthClipEnable, and
    * DepthClipNegativeOneToOne. Other sub-features in this extension are intentionally not
    * advertised: they would require state plumbing we do not yet have (e.g. line raster mode,
    * alpha-to-coverage, sample locations, conservative rasterization).
    */
   extensions_out->EXT_extended_dynamic_state3 = true;
   features_out->extendedDynamicState3DepthClampEnable = true;
   features_out->extendedDynamicState3PolygonMode = true;
   features_out->extendedDynamicState3SampleMask = true;
   features_out->extendedDynamicState3LogicOpEnable = true;
   features_out->extendedDynamicState3ColorBlendEnable = true;
   features_out->extendedDynamicState3ColorBlendEquation = true;
   features_out->extendedDynamicState3ColorWriteMask = true;
   features_out->extendedDynamicState3ProvokingVertexMode = true;
   features_out->extendedDynamicState3DepthClipEnable = true;
   features_out->extendedDynamicState3DepthClipNegativeOneToOne = true;
   properties_out->dynamicPrimitiveTopologyUnrestricted = VK_TRUE;

   /* VK_KHR_vertex_attribute_divisor (#526). */
   extensions_out->EXT_vertex_attribute_divisor = true;
   extensions_out->KHR_vertex_attribute_divisor = true;
   features_out->vertexAttributeInstanceRateDivisor = true;
   features_out->vertexAttributeInstanceRateZeroDivisor = true;
   properties_out->maxVertexAttribDivisor = UINT32_MAX;
   properties_out->supportsNonZeroFirstInstance = VK_TRUE;

   /* Mesa WSI. */
#ifdef TERAKAN_USE_WSI_PLATFORM
   extensions_out->KHR_swapchain = true;
   extensions_out->KHR_swapchain_mutable_format = true;
#endif
}

VkExternalMemoryHandleTypeFlags
terakan_physical_device_supported_external_memory_types(
   struct terakan_physical_device const * const device)
{
   return (device->vk.supported_extensions.KHR_external_memory_fd
              ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
              : 0) |
          (device->vk.supported_extensions.EXT_external_memory_dma_buf
              ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
              : 0);
}

static void
terakan_physical_device_init_memory_properties(
   bool const has_dedicated_vram, VkDeviceSize const gtt_allocation_granularity,
   VkDeviceSize const gtt_size, VkDeviceSize const vram_size, VkDeviceSize const vram_visible,
   VkPhysicalDeviceMemoryProperties * const memory_properties_out)
{
   /* Based on radv_physical_device_init_mem_types. */

   /* An `override_vram_size` DRI option (like radv's) would let users clamp the reported VRAM to
    * work around games whose minimum VRAM check rejects small heaps. Not v1.0-blocking: the DRI
    * option plumbing (vk_physical_device_properties_init via vk_physical_device_dispatch_table)
    * can land independently. Deferred past the v1.0 end-state marker.
    */

   VkDeviceSize gtt_heap_size = gtt_size;
   VkDeviceSize vram_visible_size = MIN2(vram_size, vram_visible);
   VkDeviceSize vram_not_visible_size = vram_size - vram_visible_size;

   if (!has_dedicated_vram) {
      VkDeviceSize const total_size = gtt_size + vram_visible_size;
      /* An `enable_unified_heap_on_apu` DRI option (like radv's) could, when set, report a single
       * unified heap on APUs instead of the 2/3 VRAM + 1/3 GTT split below. Not v1.0-blocking:
       * the current split is already Vulkan-conformant. Deferred past the v1.0 end-state marker.
       */
      /* On APUs, the carveout is usually too small for games that request a minimum VRAM size
       * greater than it. To workaround this, we compute the total available memory size (GTT +
       * visible VRAM size) and report 2/3 as VRAM and 1/3 as GTT (so games don't assume that the
       * entire system memory is VRAM and occupy it like it doesn't affect memory available to the
       * CPU).
       */
      vram_visible_size = ALIGN_POT((total_size * 2) / 3, gtt_allocation_granularity);
      gtt_heap_size = total_size - vram_visible_size;
      vram_not_visible_size = 0;
   }

   memory_properties_out->memoryHeapCount = 0;
   /* Only get a VRAM heap if it is significant, not if it is a 16 MiB remainder above visible
    * VRAM.
    */
   uint32_t heap_index_vram_not_visible = UINT32_MAX;
   if (vram_not_visible_size > 0 && vram_not_visible_size * 9 >= vram_visible_size) {
      heap_index_vram_not_visible = memory_properties_out->memoryHeapCount++;
      VkMemoryHeap * const heap_vram_not_visible =
         &memory_properties_out->memoryHeaps[heap_index_vram_not_visible];
      heap_vram_not_visible->size = vram_not_visible_size;
      heap_vram_not_visible->flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
   }
   uint32_t heap_index_gtt = UINT32_MAX;
   if (gtt_heap_size > 0) {
      heap_index_gtt = memory_properties_out->memoryHeapCount++;
      VkMemoryHeap * const heap_gtt = &memory_properties_out->memoryHeaps[heap_index_gtt];
      heap_gtt->size = gtt_heap_size;
      heap_gtt->flags = 0;
   }
   uint32_t heap_index_vram_visible = UINT32_MAX;
   if (vram_visible_size > 0) {
      heap_index_vram_visible = memory_properties_out->memoryHeapCount++;
      VkMemoryHeap * const heap_vram_visible =
         &memory_properties_out->memoryHeaps[heap_index_vram_visible];
      heap_vram_visible->size = vram_visible_size;
      heap_vram_visible->flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
   }

   memory_properties_out->memoryTypeCount = 0;
   if (heap_index_vram_not_visible != UINT32_MAX || heap_index_vram_visible != UINT32_MAX) {
      VkMemoryType * const type_vram =
         &memory_properties_out->memoryTypes[memory_properties_out->memoryTypeCount++];
      type_vram->propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
      type_vram->heapIndex = heap_index_vram_not_visible != UINT32_MAX ? heap_index_vram_not_visible
                                                                       : heap_index_vram_visible;
   }
   if (heap_index_gtt != UINT32_MAX) {
      VkMemoryType * const type_gtt_wc =
         &memory_properties_out->memoryTypes[memory_properties_out->memoryTypeCount++];
      type_gtt_wc->propertyFlags =
         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      type_gtt_wc->heapIndex = heap_index_gtt;
   }
   if (heap_index_vram_visible != UINT32_MAX) {
      VkMemoryType * const type_vram_visible =
         &memory_properties_out->memoryTypes[memory_properties_out->memoryTypeCount++];
      type_vram_visible->propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      type_vram_visible->heapIndex = heap_index_vram_visible;
   }
   if (heap_index_gtt != UINT32_MAX) {
      VkMemoryType * const type_gtt_cached =
         &memory_properties_out->memoryTypes[memory_properties_out->memoryTypeCount++];
      type_gtt_cached->propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
      type_gtt_cached->heapIndex = heap_index_gtt;
   }
}

VKAPI_ATTR void VKAPI_CALL
terakan_GetPhysicalDeviceMemoryProperties2(
   VkPhysicalDevice const physicalDevice,
   VkPhysicalDeviceMemoryProperties2 * const pMemoryProperties)
{
   struct terakan_physical_device const * const device =
      terakan_physical_device_from_handle(physicalDevice);

   pMemoryProperties->memoryProperties = device->memory_properties;
}

static void
terakan_physical_device_get_queue_family_properties(
   struct terakan_physical_device const * const device, uint32_t * const count,
   VkQueueFamilyProperties * const * const properties_out)
{
   uint32_t const queue_family_count = 1;

   if (properties_out == NULL) {
      *count = queue_family_count;
      return;
   }

   if (*count == 0) {
      return;
   }

   uint32_t const timestamp_valid_bits = device->vk.properties.timestampComputeAndGraphics ? 64 : 0;

   uint32_t next_index = 0;

   if (*count > next_index) {
      assert(next_index < queue_family_count);
      VkQueueFamilyProperties * const queue_family_graphics = properties_out[next_index++];
      queue_family_graphics->queueFlags =
         VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
      queue_family_graphics->queueCount = 1;
      queue_family_graphics->timestampValidBits = timestamp_valid_bits;
      queue_family_graphics->minImageTransferGranularity.width = 1;
      queue_family_graphics->minImageTransferGranularity.height = 1;
      queue_family_graphics->minImageTransferGranularity.depth = 1;
   }

   *count = next_index;
}

VKAPI_ATTR void VKAPI_CALL
terakan_GetPhysicalDeviceQueueFamilyProperties2(
   VkPhysicalDevice const physicalDevice, uint32_t * const pQueueFamilyPropertyCount,
   VkQueueFamilyProperties2 * const pQueueFamilyProperties)
{
   struct terakan_physical_device const * const device =
      terakan_physical_device_from_handle(physicalDevice);

   if (pQueueFamilyProperties == NULL) {
      terakan_physical_device_get_queue_family_properties(device, pQueueFamilyPropertyCount, NULL);
      return;
   }

   VkQueueFamilyProperties * const properties[] = {
      &pQueueFamilyProperties[0].queueFamilyProperties,
   };
   terakan_physical_device_get_queue_family_properties(device, pQueueFamilyPropertyCount,
                                                       properties);
   assert(*pQueueFamilyPropertyCount <= ARRAY_SIZE(properties));
}

/* Terakan does not expose any sparse features (sparseBinding / sparseResidency* default to
 * VK_FALSE), so no (format, type, samples, usage, tiling) tuple is sparse-capable. Per the Vulkan
 * spec, these queries must then return zero properties — but the loader still dispatches the
 * entrypoints, so stubs are required even when the feature is off.
 */
VKAPI_ATTR void VKAPI_CALL
terakan_GetPhysicalDeviceSparseImageFormatProperties(
   UNUSED VkPhysicalDevice const physicalDevice, UNUSED VkFormat const format,
   UNUSED VkImageType const type, UNUSED VkSampleCountFlagBits const samples,
   UNUSED VkImageUsageFlags const usage, UNUSED VkImageTiling const tiling,
   uint32_t * const pPropertyCount, UNUSED VkSparseImageFormatProperties * const pProperties)
{
   *pPropertyCount = 0;
}

VKAPI_ATTR void VKAPI_CALL
terakan_GetPhysicalDeviceSparseImageFormatProperties2(
   UNUSED VkPhysicalDevice const physicalDevice,
   UNUSED VkPhysicalDeviceSparseImageFormatInfo2 const * const pFormatInfo,
   uint32_t * const pPropertyCount, UNUSED VkSparseImageFormatProperties2 * const pProperties)
{
   *pPropertyCount = 0;
}

void
terakan_physical_device_finish(struct terakan_physical_device * const device)
{
   terakan_wsi_finish(device);

   vk_physical_device_finish(&device->vk);
}

void
terakan_physical_device_destroy(struct vk_physical_device * const device_base)
{
   struct terakan_physical_device * const device =
      container_of(device_base, struct terakan_physical_device, vk);

   r600_isa_destroy(device->isa);

   device->winsys_fn->destroy(device);
}

VkResult
terakan_physical_device_init(
   struct terakan_physical_device * const device, struct terakan_instance * const instance,
   struct terakan_physical_device_winsys_fn const * const winsys_fn_static,
   uint32_t const pci_device_id, VkDeviceSize const gtt_allocation_granularity,
   VkDeviceSize const gtt_size, VkDeviceSize const vram_size, VkDeviceSize const vram_visible,
   VkDeviceSize const max_memory_allocation_size, VkDeviceSize const min_memory_map_alignment,
   struct terakan_physical_device_tiling_info const * const tiling_info,
   uint32_t const max_render_backends, uint32_t const max_pipes,
   struct terakan_physical_device_submission_info_gfx const * const submission_info_gfx,
   uint32_t const clock_crystal_frequency_hz,
   struct vk_sync_type const * const * const supported_sync_types_static)
{
   VkResult result;

   /* See NON-CONFORMANT: comments throughout the code for technical reasons. */
   vk_warn_non_conformant_implementation("terakan");

   device->winsys_fn = winsys_fn_static;

   device->pci_device_id = pci_device_id;

   terakan_physical_device_chip_family_info_init(
      terakan_physical_device_get_chip_family(device->pci_device_id), &device->chip_family_info);

   device->max_memory_allocation_size = max_memory_allocation_size;

   device->tiling_info = *tiling_info;
   /* HwlComputeMaxBaseAlignments from the R800 AddrLib for images.
    * Maximum 8x8 micro-tile size is 8-sample and 16 byte-per-pixel.
    * With the largest tile size, the bank width and height can be treated as 1.
    *
    * For buffers, the same alignment is needed as for images with the LINEAR_ALIGNED array mode
    * because it's required for UAVs (equal to the pipe interleave in tiling), so it's included in
    * the image alignment. It's normally 256 bytes, but potentially can be 512 bytes, depending on
    * device. It's also not smaller than the kcache buffer alignment (256 bytes).
    */
   device->buffer_image_bo_alignment =
      (VkDeviceSize)1 << (MIN2(device->tiling_info.row_bytes_log2, 3 + 3 + 3 + 4) +
                          device->tiling_info.banks_log2 + device->tiling_info.pipes_log2);

   device->max_render_backends = max_render_backends;
   device->max_pipes = max_pipes;

   device->submission_info_gfx = *submission_info_gfx;

   device->nir_options_non_fs = (nir_shader_compiler_options){
      .lower_fdiv = true,

      .float_mul_add16 = nir_float_muladd_support_has_ffma,
      .float_mul_add32 = nir_float_muladd_support_has_ffma,
      .float_mul_add64 = nir_float_muladd_support_has_ffma,

      .lower_flrp16 = true,
      .lower_flrp32 = true,
      .lower_flrp64 = true,

      .lower_fpow = true,

      .lower_fmod = true,

      .lower_bitfield_extract = true,
      .lower_bitfield_insert = true,

      .lower_ifind_msb = true,
      .lower_ufind_msb = true,

      .lower_uadd_carry = true,
      .lower_usub_borrow = true,

      .lower_fisnormal = true,

      .lower_isign = true,
      .lower_fsign = true,
      .lower_iabs = true,
      .lower_ineg = true,

      .lower_pack_unorm_2x16 = true,
      .lower_pack_snorm_2x16 = true,
      .lower_pack_unorm_4x8 = true,
      .lower_pack_snorm_4x8 = true,
      .lower_pack_64_4x16 = true,
      .lower_pack_32_2x16 = true,
      .lower_pack_32_2x16_split = true,
      .lower_unpack_unorm_2x16 = true,
      .lower_unpack_snorm_2x16 = true,
      .lower_unpack_unorm_4x8 = true,
      .lower_unpack_snorm_4x8 = true,
      .lower_unpack_32_2x16_split = true,

      .lower_pack_split = true,

      .lower_extract_byte = true,
      .lower_extract_word = true,
      .lower_insert_byte = true,
      .lower_insert_word = true,

      .lower_cs_local_index_to_id = true,

      .lower_device_index_to_zero = true,

      .lower_hadd = true,

      .lower_uadd_sat = true,
      .lower_usub_sat = true,
      .lower_iadd_sat = true,

      .lower_mul_32x16 = true,

      .vectorize_tess_levels = true,

      .lower_to_scalar = true,
      .lower_to_scalar_filter = r600_lower_to_scalar_instr_filter,

      .lower_interpolate_at = true,

      .lower_mul_2x32_64 = true,

      .has_umul24 = true,
      .has_umad24 = true,

      .has_fused_comp_and_csel = true,

      .has_fsub = true,
      .has_isub = true,

      .has_fmulz = true,

      .has_find_msb_rev = true,

      .has_bfe = true,
      .has_bfm = true,
      /* bfi is not yet lowered in SFN; `has_bitfield_select = true` lets NIR fall back to the
       * decomposed sequence of bfm + bitfield_select, which is correct but suboptimal. Promoting
       * to `has_bfi = true` with native SFN emission is a code-quality win, not v1.0-conformance,
       * and no 1.0-mandatory NIR intrinsic requires a direct bfi. Deferred past the v1.0 end-state
       * marker.
       */
      .has_bitfield_select = true,

      /* Arbitrary (from RADV - in RadeonSI both are 128), was 255 due to a bug with the old
       * (pre-SFN) compiler from 2014:
       * https://bugs.freedesktop.org/show_bug.cgi?id=86720
       * Raising to 128 to match the current RadeonSI / radv value is a code-quality / shader-perf
       * decision tied to confirming the referenced bug is fixed on R600 SFN; not v1.0-blocking.
       * Deferred past the v1.0 end-state marker.
       */
      .max_unroll_iterations = 32,
      .max_unroll_iterations_aggressive = 128,

      .lower_int64_options = ~(nir_lower_int64_options)0,

      .lower_doubles_options = device->chip_family_info.is_r9xx
                                  ? nir_lower_ddiv | nir_lower_dfloor | nir_lower_dceil |
                                       nir_lower_dmod | nir_lower_dsub | nir_lower_dtrunc
                                  : nir_lower_fp64_full_software,

      .lower_image_offset_to_range_base = true,

      /* lower_atomic_offset_to_range_base (needed on R8xx) is not applicable to Vulkan. */

      .lower_fquantize2f16 = true,
   };

   /* Non-FS stages support indirect i/o; FS implicitly gets all-io-to-temps by
    * not advertising support. Previously driven by lower_all_io_to_temps=true on FS. */
   device->nir_options_non_fs.support_indirect_inputs =
      BITFIELD_BIT(MESA_SHADER_VERTEX) | BITFIELD_BIT(MESA_SHADER_TESS_CTRL) |
      BITFIELD_BIT(MESA_SHADER_TESS_EVAL) | BITFIELD_BIT(MESA_SHADER_GEOMETRY) |
      BITFIELD_BIT(MESA_SHADER_COMPUTE);
   device->nir_options_non_fs.support_indirect_outputs =
      device->nir_options_non_fs.support_indirect_inputs;
   device->nir_options_fs = device->nir_options_non_fs;
   device->nir_options_fs.support_indirect_inputs = 0;
   device->nir_options_fs.support_indirect_outputs = 0;

   /* Must be allocated using calloc because r600_isa_destroy frees it, and r600_isa_destroy also
    * must be called even if r600_isa_init fails.
    */
   device->isa = calloc(1, sizeof(struct r600_isa));
   if (device->isa == NULL) {
      return vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   if (r600_isa_init(device->chip_family_info.is_r9xx ? CAYMAN : EVERGREEN, device->isa) != 0) {
      result = vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);
      goto fail_isa;
   }

   struct vk_device_extension_table extensions;
   struct vk_features features;
   struct vk_properties properties;
   terakan_physical_device_get_capabilities(
      instance, device->pci_device_id, &device->chip_family_info,
      device->tiling_info.pipe_interleave_bytes_log2, min_memory_map_alignment,
      clock_crystal_frequency_hz, max_memory_allocation_size, &extensions, &features, &properties);
   device->winsys_fn->get_winsys_extensions(device, &extensions, &features, &properties);

   struct vk_physical_device_dispatch_table dispatch_table;
   vk_physical_device_dispatch_table_from_entrypoints(&dispatch_table,
                                                      &terakan_physical_device_entrypoints, true);
   vk_physical_device_dispatch_table_from_entrypoints(&dispatch_table,
                                                      &wsi_physical_device_entrypoints, false);

   result = vk_physical_device_init(&device->vk, &instance->vk, &extensions, &features, &properties,
                                    &dispatch_table);
   if (result != VK_SUCCESS) {
      goto fail_isa;
   }

   device->vk.supported_sync_types = supported_sync_types_static;

   terakan_physical_device_init_memory_properties(device->chip_family_info.has_dedicated_vram,
                                                  gtt_allocation_granularity, gtt_size, vram_size,
                                                  vram_visible, &device->memory_properties);

   /* Initialize WSI after everything else as it's a layer on top of the Vulkan physical device. */
   result = terakan_wsi_init(device);
   if (result != VK_SUCCESS) {
      goto fail_device;
   }

   return VK_SUCCESS;

fail_device:
   vk_physical_device_finish(&device->vk);
fail_isa:
   r600_isa_destroy(device->isa);
   return result;
}
