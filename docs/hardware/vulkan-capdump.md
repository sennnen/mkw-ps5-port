- Device: **PlayStation 5 GPU (RADV NAVI21)**, Vulkan 1.4.354, driver radv (Mesa 26.2.0), conformance version 0.0.0.0
- Vendor 0x1002, device id 0x0
- Largest plain-mmap PROT_NONE reservation inside a title process: none of 1 GiB or more

### Memory
- heap 0: 4096 MiB, flags 0 (host), budget 4077 MiB
- heap 1: 8192 MiB, flags 1 (DEVICE_LOCAL), budget 8154 MiB
- type 0: heap 1, DEVICE_LOCAL
- type 1: heap 1, DEVICE_LOCAL
- type 2: heap 0, HOST_VISIBLE|HOST_COHERENT
- type 3: heap 1, DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT
- type 4: heap 1, DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT
- type 5: heap 0, HOST_VISIBLE|HOST_COHERENT|HOST_CACHED
- type 6: heap 0, HOST_VISIBLE|HOST_COHERENT|HOST_CACHED
- type 7: heap 1, DEVICE_LOCAL|DEVICE_COHERENT_AMD|DEVICE_UNCACHED_AMD
- type 8: heap 0, HOST_VISIBLE|HOST_COHERENT|DEVICE_COHERENT_AMD|DEVICE_UNCACHED_AMD
- type 9: heap 1, DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT|DEVICE_COHERENT_AMD|DEVICE_UNCACHED_AMD
- type 10: heap 0, HOST_VISIBLE|HOST_COHERENT|HOST_CACHED|DEVICE_COHERENT_AMD|DEVICE_UNCACHED_AMD

### Queues
- family 0: 1 queue(s), GRAPHICS|COMPUTE|TRANSFER|SPARSE, timestamp bits 64
- family 1: 4 queue(s), COMPUTE|TRANSFER|SPARSE, timestamp bits 64

### Shader float behaviour, subgroups
- denormBehaviorIndependence 0, roundingModeIndependence 0, shaderSignedZeroInfNanPreserveFloat16 1, shaderSignedZeroInfNanPreserveFloat32 1, shaderDenormPreserveFloat16 1, shaderDenormPreserveFloat32 1, shaderDenormFlushToZeroFloat16 1, shaderDenormFlushToZeroFloat32 1, shaderRoundingModeRTEFloat32 1, shaderRoundingModeRTZFloat32 1, shaderRoundingModeRTZFloat16 1
- subgroup: size 64, stages 16383, ops 1791, quadAllStages 1, minSize 32, maxSize 64

### Limits
| limit | value |
|---|---|
| maxImageDimension1D | 16384 |
| maxImageDimension2D | 16384 |
| maxImageDimension3D | 8192 |
| maxImageDimensionCube | 16384 |
| maxImageArrayLayers | 8192 |
| maxTexelBufferElements | 536870912 |
| maxUniformBufferRange | 4294967295 |
| maxStorageBufferRange | 4294967295 |
| maxPushConstantsSize | 256 |
| maxMemoryAllocationCount | 4294967295 |
| maxSamplerAllocationCount | 65536 |
| bufferImageGranularity | 1 |
| sparseAddressSpaceSize | 274877906944 |
| maxBoundDescriptorSets | 32 |
| maxPerStageDescriptorSamplers | 8388606 |
| maxPerStageDescriptorUniformBuffers | 8388606 |
| maxPerStageDescriptorStorageBuffers | 8388606 |
| maxPerStageDescriptorSampledImages | 8388606 |
| maxPerStageDescriptorStorageImages | 8388606 |
| maxPerStageResources | 8388606 |
| maxDescriptorSetUniformBuffersDynamic | 16 |
| maxVertexInputAttributes | 32 |
| maxVertexInputBindings | 32 |
| maxVertexInputAttributeOffset | 4294967295 |
| maxVertexInputBindingStride | 2048 |
| maxVertexOutputComponents | 128 |
| maxTessellationGenerationLevel | 64 |
| maxGeometryOutputVertices | 256 |
| maxFragmentInputComponents | 128 |
| maxFragmentOutputAttachments | 8 |
| maxFragmentDualSrcAttachments | 1 |
| maxComputeSharedMemorySize | 65536 |
| maxComputeWorkGroupInvocations | 1024 |
| maxComputeWorkGroupCount | [4294970000.0, 65535, 65535] |
| maxComputeWorkGroupSize | [1024, 1024, 1024] |
| subPixelPrecisionBits | 8 |
| subTexelPrecisionBits | 8 |
| mipmapPrecisionBits | 8 |
| maxDrawIndexedIndexValue | 4294967295 |
| maxDrawIndirectCount | 4294967295 |
| maxSamplerLodBias | 16 |
| maxSamplerAnisotropy | 16 |
| maxViewports | 16 |
| maxViewportDimensions | [16384, 16384] |
| viewportBoundsRange | [-32768, 32767] |
| viewportSubPixelBits | 8 |
| minMemoryMapAlignment | 4096 |
| minTexelBufferOffsetAlignment | 4 |
| minUniformBufferOffsetAlignment | 4 |
| minStorageBufferOffsetAlignment | 4 |
| maxTexelGatherOffset | 31 |
| subPixelInterpolationOffsetBits | 8 |
| maxFramebufferWidth | 16384 |
| maxFramebufferHeight | 16384 |
| maxFramebufferLayers | 1024 |
| framebufferColorSampleCounts | 15 |
| framebufferDepthSampleCounts | 15 |
| maxColorAttachments | 8 |
| sampledImageColorSampleCounts | 15 |
| storageImageSampleCounts | 15 |
| maxSampleMaskWords | 1 |
| timestampComputeAndGraphics | 1 |
| timestampPeriod | 10 |
| maxClipDistances | 8 |
| maxCullDistances | 8 |
| discreteQueuePriorities | 2 |
| pointSizeRange | [0, 8191.88] |
| lineWidthRange | [0, 8] |
| strictLines | 0 |
| standardSampleLocations | 1 |
| optimalBufferCopyOffsetAlignment | 1 |
| optimalBufferCopyRowPitchAlignment | 1 |
| nonCoherentAtomSize | 64 |
| maxMemoryAllocationSize | 4294967292 |
| maxPerSetDescriptors | 22369621 |
| maxBufferSize | 4294967292 |
| storageTexelBufferOffsetAlignmentBytes | 4 |
| uniformTexelBufferOffsetAlignmentBytes | 4 |
| maxPushDescriptors | 32 |
| maxVertexAttribDivisor | 4294967295 |

### Features not supported
Every feature struct below was queried; listed are the fields reported as 0 (unlisted fields are supported).

- **VkPhysicalDeviceFeatures**: 48/55 supported; not: textureCompressionETC2, textureCompressionASTC_LDR, shaderResourceResidency, sparseResidency2Samples, sparseResidency4Samples, sparseResidency8Samples, sparseResidency16Samples
- **VkPhysicalDeviceVulkan11Features**: 11/12 supported; not: protectedMemory
- **VkPhysicalDeviceVulkan12Features**: 45/47 supported; not: bufferDeviceAddressMultiDevice, vulkanMemoryModelAvailabilityVisibilityChains
- **VkPhysicalDeviceVulkan13Features**: 14/15 supported; not: textureCompressionASTC_HDR
- **VkPhysicalDeviceVulkan14Features**: 18/21 supported; not: stippledRectangularLines, stippledSmoothLines, pipelineProtectedAccess
- **VkPhysicalDeviceExtendedDynamicStateFeaturesEXT**: 1/1 supported
- **VkPhysicalDeviceExtendedDynamicState2FeaturesEXT**: 3/3 supported
- **VkPhysicalDeviceExtendedDynamicState3FeaturesEXT**: 18/31 supported; not: extendedDynamicState3RasterizationStream, extendedDynamicState3ExtraPrimitiveOverestimationSize, extendedDynamicState3ColorBlendAdvanced, extendedDynamicState3ViewportWScalingEnable, extendedDynamicState3ViewportSwizzle, extendedDynamicState3CoverageToColorEnable, extendedDynamicState3CoverageToColorLocation, extendedDynamicState3CoverageModulationMode, extendedDynamicState3CoverageModulationTableEnable, extendedDynamicState3CoverageModulationTable, extendedDynamicState3CoverageReductionMode, extendedDynamicState3RepresentativeFragmentTestEnable, extendedDynamicState3ShadingRateImageEnable
- **VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT**: 1/1 supported
- **VkPhysicalDeviceCustomBorderColorFeaturesEXT**: 2/2 supported
- **VkPhysicalDeviceTransformFeedbackFeaturesEXT**: 2/2 supported
- VkPhysicalDeviceRobustness2FeaturesEXT: 3/4 supported (field names unavailable: header mismatch)
- **VkPhysicalDeviceProvokingVertexFeaturesEXT**: 2/2 supported
- **VkPhysicalDeviceDepthClipEnableFeaturesEXT**: 1/1 supported
- **VkPhysicalDeviceDepthClipControlFeaturesEXT**: 1/1 supported
- **VkPhysicalDeviceConditionalRenderingFeaturesEXT**: 1/2 supported; not: inheritedConditionalRendering
- **VkPhysicalDeviceMeshShaderFeaturesEXT**: 3/5 supported; not: primitiveFragmentShadingRateMeshShader, meshShaderQueries
- **VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT**: 1/2 supported; not: primitiveTopologyPatchListRestart
- **VkPhysicalDeviceColorWriteEnableFeaturesEXT**: 1/1 supported
- **VkPhysicalDeviceShaderAtomicFloatFeaturesEXT**: 7/12 supported; not: shaderBufferFloat32AtomicAdd, shaderBufferFloat64AtomicAdd, shaderSharedFloat64AtomicAdd, shaderImageFloat32AtomicAdd, sparseImageFloat32AtomicAdd
- **VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT**: 2/3 supported; not: fragmentShaderShadingRateInterlock
- **VkPhysicalDeviceImage2DViewOf3DFeaturesEXT**: 1/2 supported; not: sampler2DViewOf3D
- **VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT**: 2/2 supported
- **VkPhysicalDeviceDescriptorBufferFeaturesEXT**: 4/4 supported
- **VkPhysicalDeviceMultiDrawFeaturesEXT**: 1/1 supported
- **VkPhysicalDeviceShaderObjectFeaturesEXT**: 1/1 supported
- **VkPhysicalDeviceLegacyVertexAttributesFeaturesEXT**: 1/1 supported
- VkPhysicalDeviceShaderFloatControls2FeaturesKHR: 1/2 supported (field names unavailable: header mismatch)
- **VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR**: 1/1 supported

### Device extensions (219)
VK_AMD_buffer_marker, VK_AMD_device_coherent_memory, VK_AMD_draw_indirect_count, VK_AMD_gcn_shader, VK_AMD_gpu_shader_half_float, VK_AMD_gpu_shader_int16, VK_AMD_memory_overallocation_behavior, VK_AMD_mixed_attachment_samples, VK_AMD_shader_ballot, VK_AMD_shader_core_properties, VK_AMD_shader_core_properties2, VK_AMD_shader_early_and_late_fragment_tests, VK_AMD_shader_explicit_vertex_parameter, VK_AMD_shader_fragment_mask, VK_AMD_shader_image_load_store_lod, VK_AMD_shader_trinary_minmax, VK_AMD_texture_gather_bias_lod, VK_EXT_4444_formats, VK_EXT_attachment_feedback_loop_dynamic_state, VK_EXT_attachment_feedback_loop_layout, VK_EXT_border_color_swizzle, VK_EXT_buffer_device_address, VK_EXT_calibrated_timestamps, VK_EXT_color_write_enable, VK_EXT_conditional_rendering, VK_EXT_conservative_rasterization, VK_EXT_custom_border_color, VK_EXT_custom_resolve, VK_EXT_depth_bias_control, VK_EXT_depth_clamp_control, VK_EXT_depth_clamp_zero_one, VK_EXT_depth_clip_control, VK_EXT_depth_clip_enable, VK_EXT_depth_range_unrestricted, VK_EXT_descriptor_buffer, VK_EXT_descriptor_heap, VK_EXT_descriptor_indexing, VK_EXT_device_address_binding_report, VK_EXT_device_fault, VK_EXT_device_memory_report, VK_EXT_discard_rectangles, VK_EXT_dynamic_rendering_unused_attachments, VK_EXT_extended_dynamic_state, VK_EXT_extended_dynamic_state2, VK_EXT_extended_dynamic_state3, VK_EXT_external_memory_acquire_unmodified, VK_EXT_external_memory_host, VK_EXT_fragment_shader_interlock, VK_EXT_global_priority, VK_EXT_global_priority_query, VK_EXT_graphics_pipeline_library, VK_EXT_hdr_metadata, VK_EXT_host_image_copy, VK_EXT_host_query_reset, VK_EXT_image_2d_view_of_3d, VK_EXT_image_compression_control, VK_EXT_image_compression_control_swapchain, VK_EXT_image_robustness, VK_EXT_image_sliced_view_of_3d, VK_EXT_image_view_min_lod, VK_EXT_index_type_uint8, VK_EXT_inline_uniform_block, VK_EXT_legacy_vertex_attributes, VK_EXT_line_rasterization, VK_EXT_load_store_op_none, VK_EXT_map_memory_placed, VK_EXT_memory_budget, VK_EXT_memory_priority, VK_EXT_mesh_shader, VK_EXT_multi_draw, VK_EXT_mutable_descriptor_type, VK_EXT_nested_command_buffer, VK_EXT_non_seamless_cube_map, VK_EXT_pci_bus_info, VK_EXT_pipeline_creation_cache_control, VK_EXT_pipeline_creation_feedback, VK_EXT_pipeline_library_group_handles, VK_EXT_pipeline_robustness, VK_EXT_post_depth_coverage, VK_EXT_present_timing, VK_EXT_primitive_restart_index, VK_EXT_primitive_topology_list_restart, VK_EXT_primitives_generated_query, VK_EXT_private_data, VK_EXT_provoking_vertex, VK_EXT_queue_family_foreign, VK_EXT_robustness2, VK_EXT_sample_locations, VK_EXT_sampler_filter_minmax, VK_EXT_scalar_block_layout, VK_EXT_separate_stencil_usage, VK_EXT_shader_atomic_float, VK_EXT_shader_atomic_float2, VK_EXT_shader_demote_to_helper_invocation, VK_EXT_shader_image_atomic_int64, VK_EXT_shader_module_identifier, VK_EXT_shader_object, VK_EXT_shader_replicated_composites, VK_EXT_shader_stencil_export, VK_EXT_shader_subgroup_ballot, VK_EXT_shader_subgroup_vote, VK_EXT_shader_uniform_buffer_unsized_array, VK_EXT_shader_viewport_index_layer, VK_EXT_subgroup_size_control, VK_EXT_swapchain_maintenance1, VK_EXT_texel_buffer_alignment, VK_EXT_tooling_info, VK_EXT_transform_feedback, VK_EXT_vertex_attribute_divisor, VK_EXT_vertex_input_dynamic_state, VK_EXT_ycbcr_2plane_444_formats, VK_EXT_ycbcr_image_arrays, VK_EXT_zero_initialize_device_memory, VK_GOOGLE_decorate_string, VK_GOOGLE_hlsl_functionality1, VK_GOOGLE_user_type, VK_INTEL_shader_integer_functions2, VK_KHR_16bit_storage, VK_KHR_8bit_storage, VK_KHR_acceleration_structure, VK_KHR_bind_memory2, VK_KHR_buffer_device_address, VK_KHR_calibrated_timestamps, VK_KHR_compute_shader_derivatives, VK_KHR_copy_commands2, VK_KHR_copy_memory_indirect, VK_KHR_create_renderpass2, VK_KHR_dedicated_allocation, VK_KHR_deferred_host_operations, VK_KHR_depth_clamp_zero_one, VK_KHR_depth_stencil_resolve, VK_KHR_descriptor_update_template, VK_KHR_device_address_commands, VK_KHR_device_fault, VK_KHR_device_group, VK_KHR_draw_indirect_count, VK_KHR_driver_properties, VK_KHR_dynamic_rendering, VK_KHR_dynamic_rendering_local_read, VK_KHR_extended_flags, VK_KHR_external_fence, VK_KHR_external_memory, VK_KHR_external_semaphore, VK_KHR_format_feature_flags2, VK_KHR_get_memory_requirements2, VK_KHR_global_priority, VK_KHR_image_format_list, VK_KHR_imageless_framebuffer, VK_KHR_incremental_present, VK_KHR_index_type_uint8, VK_KHR_internally_synchronized_queues, VK_KHR_line_rasterization, VK_KHR_load_store_op_none, VK_KHR_maintenance1, VK_KHR_maintenance10, VK_KHR_maintenance11, VK_KHR_maintenance2, VK_KHR_maintenance3, VK_KHR_maintenance4, VK_KHR_maintenance5, VK_KHR_maintenance6, VK_KHR_maintenance7, VK_KHR_maintenance8, VK_KHR_maintenance9, VK_KHR_map_memory2, VK_KHR_multiview, VK_KHR_pipeline_binary, VK_KHR_pipeline_executable_properties, VK_KHR_pipeline_library, VK_KHR_present_id, VK_KHR_present_id2, VK_KHR_present_wait, VK_KHR_present_wait2, VK_KHR_push_descriptor, VK_KHR_ray_query, VK_KHR_ray_tracing_maintenance1, VK_KHR_ray_tracing_pipeline, VK_KHR_ray_tracing_position_fetch, VK_KHR_relaxed_block_layout, VK_KHR_robustness2, VK_KHR_sampler_mirror_clamp_to_edge, VK_KHR_sampler_ycbcr_conversion, VK_KHR_separate_depth_stencil_layouts, VK_KHR_shader_abort, VK_KHR_shader_atomic_int64, VK_KHR_shader_clock, VK_KHR_shader_constant_data, VK_KHR_shader_draw_parameters, VK_KHR_shader_expect_assume, VK_KHR_shader_float16_int8, VK_KHR_shader_float_controls, VK_KHR_shader_float_controls2, VK_KHR_shader_fma, VK_KHR_shader_integer_dot_product, VK_KHR_shader_maximal_reconvergence, VK_KHR_shader_non_semantic_info, VK_KHR_shader_quad_control, VK_KHR_shader_relaxed_extended_instruction, VK_KHR_shader_subgroup_extended_types, VK_KHR_shader_subgroup_rotate, VK_KHR_shader_subgroup_uniform_control_flow, VK_KHR_shader_terminate_invocation, VK_KHR_shader_untyped_pointers, VK_KHR_spirv_1_4, VK_KHR_storage_buffer_storage_class, VK_KHR_swapchain, VK_KHR_swapchain_maintenance1, VK_KHR_swapchain_mutable_format, VK_KHR_synchronization2, VK_KHR_timeline_semaphore, VK_KHR_uniform_buffer_standard_layout, VK_KHR_variable_pointers, VK_KHR_vertex_attribute_divisor, VK_KHR_vulkan_memory_model, VK_KHR_workgroup_memory_explicit_layout, VK_KHR_zero_initialize_workgroup_memory, VK_MESA_image_alignment_control, VK_NV_compute_shader_derivatives, VK_VALVE_mutable_descriptor_type

### Formats
Formats with any support (optimal-tiling features abbreviated: S sampled, F linear filter, C colour attachment, B blend, D depth/stencil, I storage image, A storage atomic, T transfer). Compressed families summarised first.

- BC: 16 of 16 formats sampleable
- ETC2: 0 of 6 formats sampleable
- EAC: 0 of 4 formats sampleable
- ASTC: 0 of 72 formats sampleable

| format | optimal | buffer bits |
|---|---|---|
| R4G4B4A4_UNORM_PACK16 | SFCBIT | 0x0 |
| B4G4R4A4_UNORM_PACK16 | SFCBIT | 0x0 |
| R5G6B5_UNORM_PACK16 | SFCBIT | 0x0 |
| B5G6R5_UNORM_PACK16 | SFCBIT | 0x0 |
| R5G5B5A1_UNORM_PACK16 | SFCBIT | 0x0 |
| B5G5R5A1_UNORM_PACK16 | SFCBIT | 0x0 |
| A1R5G5B5_UNORM_PACK16 | SFCBIT | 0x0 |
| R8_UNORM | SFCBIT | 0x180000058 |
| R8_SNORM | SFCBIT | 0x180000058 |
| R8_USCALED |  | 0x180000050 |
| R8_SSCALED |  | 0x180000050 |
| R8_UINT | SCIT | 0x180000058 |
| R8_SINT | SCIT | 0x180000058 |
| R8_SRGB | SFCBT | 0x180000010 |
| R8G8_UNORM | SFCBIT | 0x1a0000058 |
| R8G8_SNORM | SFCBIT | 0x1a0000058 |
| R8G8_USCALED |  | 0x180000050 |
| R8G8_SSCALED |  | 0x180000050 |
| R8G8_UINT | SCIT | 0x180000058 |
| R8G8_SINT | SCIT | 0x180000058 |
| R8G8_SRGB | SFCBT | 0x180000010 |
| R8G8B8_UNORM |  | 0x40 |
| R8G8B8_SNORM |  | 0x40 |
| R8G8B8_USCALED |  | 0x40 |
| R8G8B8_SSCALED |  | 0x40 |
| R8G8B8_UINT |  | 0x40 |
| R8G8B8_SINT |  | 0x40 |
| R8G8B8_SRGB |  | 0x0 |
| B8G8R8_UNORM |  | 0x40 |
| B8G8R8_SNORM |  | 0x40 |
| B8G8R8_USCALED |  | 0x40 |
| B8G8R8_SSCALED |  | 0x40 |
| B8G8R8_UINT |  | 0x40 |
| B8G8R8_SINT |  | 0x40 |
| B8G8R8_SRGB |  | 0x0 |
| R8G8B8A8_UNORM | SFCBIT | 0x1a0000058 |
| R8G8B8A8_SNORM | SFCBIT | 0x1a0000058 |
| R8G8B8A8_USCALED |  | 0x180000050 |
| R8G8B8A8_SSCALED |  | 0x180000050 |
| R8G8B8A8_UINT | SCIT | 0x180000058 |
| R8G8B8A8_SINT | SCIT | 0x180000058 |
| R8G8B8A8_SRGB | SFCBT | 0x180000010 |
| B8G8R8A8_UNORM | SFCBIT | 0x180000058 |
| B8G8R8A8_SNORM | SFCBIT | 0x180000058 |
| B8G8R8A8_USCALED |  | 0x180000050 |
| B8G8R8A8_SSCALED |  | 0x180000050 |
| B8G8R8A8_UINT | SCIT | 0x180000058 |
| B8G8R8A8_SINT | SCIT | 0x180000058 |
| B8G8R8A8_SRGB | SFCBT | 0x180000010 |
| A8B8G8R8_UNORM_PACK32 | SFCBIT | 0x180000058 |
| A8B8G8R8_SNORM_PACK32 | SFCBIT | 0x180000058 |
| A8B8G8R8_USCALED_PACK32 |  | 0x180000050 |
| A8B8G8R8_SSCALED_PACK32 |  | 0x180000050 |
| A8B8G8R8_UINT_PACK32 | SCIT | 0x180000058 |
| A8B8G8R8_SINT_PACK32 | SCIT | 0x180000058 |
| A8B8G8R8_SRGB_PACK32 | SFCBT | 0x180000010 |
| A2R10G10B10_UNORM_PACK32 | SFCBIT | 0x180000058 |
| A2R10G10B10_SNORM_PACK32 |  | 0x180000040 |
| A2R10G10B10_USCALED_PACK32 |  | 0x180000050 |
| A2R10G10B10_SSCALED_PACK32 |  | 0x180000040 |
| A2R10G10B10_UINT_PACK32 | SCIT | 0x180000058 |
| A2R10G10B10_SINT_PACK32 |  | 0x180000040 |
| A2B10G10R10_UNORM_PACK32 | SFCBIT | 0x1a0000058 |
| A2B10G10R10_SNORM_PACK32 |  | 0x180000040 |
| A2B10G10R10_USCALED_PACK32 |  | 0x180000050 |
| A2B10G10R10_SSCALED_PACK32 |  | 0x180000040 |
| A2B10G10R10_UINT_PACK32 | SCIT | 0x180000058 |
| A2B10G10R10_SINT_PACK32 |  | 0x180000040 |
| R16_UNORM | SFCBIT | 0x180000058 |
| R16_SNORM | SFCBIT | 0x180000058 |
| R16_USCALED |  | 0x180000050 |
| R16_SSCALED |  | 0x180000050 |
| R16_UINT | SCIT | 0x180000058 |
| R16_SINT | SCIT | 0x180000058 |
| R16_SFLOAT | SFCBIT | 0x180000058 |
| R16G16_UNORM | SFCBIT | 0x1a0000058 |
| R16G16_SNORM | SFCBIT | 0x1a0000058 |
| R16G16_USCALED |  | 0x180000050 |
| R16G16_SSCALED |  | 0x180000050 |
| R16G16_UINT | SCIT | 0x180000058 |
| R16G16_SINT | SCIT | 0x180000058 |
| R16G16_SFLOAT | SFCBIT | 0x1a0000058 |
| R16G16B16_UNORM |  | 0x40 |
| R16G16B16_SNORM |  | 0x40 |
| R16G16B16_USCALED |  | 0x40 |
| R16G16B16_SSCALED |  | 0x40 |
| R16G16B16_UINT |  | 0x40 |
| R16G16B16_SINT |  | 0x40 |
| R16G16B16_SFLOAT |  | 0x20000040 |
| R16G16B16A16_UNORM | SFCBIT | 0x1a0000058 |
| R16G16B16A16_SNORM | SFCBIT | 0x1a0000058 |
| R16G16B16A16_USCALED |  | 0x180000050 |
| R16G16B16A16_SSCALED |  | 0x180000050 |
| R16G16B16A16_UINT | SCIT | 0x180000058 |
| R16G16B16A16_SINT | SCIT | 0x180000058 |
| R16G16B16A16_SFLOAT | SFCBIT | 0x1a0000058 |
| R32_UINT | SCIAT | 0x180000078 |
| R32_SINT | SCIAT | 0x180000078 |
| R32_SFLOAT | SFCBIAT | 0x180000078 |
| R32G32_UINT | SCIT | 0x180000058 |
| R32G32_SINT | SCIT | 0x180000058 |
| R32G32_SFLOAT | SFCBIT | 0x1a0000058 |
| R32G32B32_UINT |  | 0x180000058 |
| R32G32B32_SINT |  | 0x180000058 |
| R32G32B32_SFLOAT |  | 0x1a0000058 |
| R32G32B32A32_UINT | SCIT | 0x180000058 |
| R32G32B32A32_SINT | SCIT | 0x180000058 |
| R32G32B32A32_SFLOAT | SFCBIT | 0x1a0000058 |
| R64_UINT | IAT | 0x180000070 |
| R64_SINT | IAT | 0x180000070 |
| R64_SFLOAT | T | 0x40 |
| R64G64_UINT |  | 0x40 |
| R64G64_SINT |  | 0x40 |
| R64G64_SFLOAT |  | 0x40 |
| R64G64B64_UINT |  | 0x40 |
| R64G64B64_SINT |  | 0x40 |
| R64G64B64_SFLOAT |  | 0x40 |
| R64G64B64A64_UINT |  | 0x40 |
| R64G64B64A64_SINT |  | 0x40 |
| R64G64B64A64_SFLOAT |  | 0x40 |
| B10G11R11_UFLOAT_PACK32 | SFCBIT | 0x180000058 |
| E5B9G9R9_UFLOAT_PACK32 | SFIT | 0x0 |
| D16_UNORM | SFDT | 0x0 |
| X8_D24_UNORM_PACK32 |  | 0x0 |
| D32_SFLOAT | SFDT | 0x0 |
| S8_UINT | SDT | 0x0 |
| D16_UNORM_S8_UINT | SFDT | 0x0 |
| D24_UNORM_S8_UINT |  | 0x0 |
| D32_SFLOAT_S8_UINT | SFDT | 0x0 |
| BC1_RGB_UNORM_BLOCK | SFT | 0x0 |
| BC1_RGB_SRGB_BLOCK | SFT | 0x0 |
| BC1_RGBA_UNORM_BLOCK | SFT | 0x0 |
| BC1_RGBA_SRGB_BLOCK | SFT | 0x0 |
| BC2_UNORM_BLOCK | SFT | 0x0 |
| BC2_SRGB_BLOCK | SFT | 0x0 |
| BC3_UNORM_BLOCK | SFT | 0x0 |
| BC3_SRGB_BLOCK | SFT | 0x0 |
| BC4_UNORM_BLOCK | SFT | 0x0 |
| BC4_SNORM_BLOCK | SFT | 0x0 |
| BC5_UNORM_BLOCK | SFT | 0x0 |
| BC5_SNORM_BLOCK | SFT | 0x0 |
| BC6H_UFLOAT_BLOCK | SFT | 0x0 |
| BC6H_SFLOAT_BLOCK | SFT | 0x0 |
| BC7_UNORM_BLOCK | SFT | 0x0 |
| BC7_SRGB_BLOCK | SFT | 0x0 |
| G8_B8_R8_3PLANE_420_UNORM | SFT | 0x0 |
| G8_B8R8_2PLANE_420_UNORM | SFT | 0x0 |
| G8_B8_R8_3PLANE_422_UNORM | SFT | 0x0 |
| G8_B8R8_2PLANE_422_UNORM | SFT | 0x0 |
| G8_B8_R8_3PLANE_444_UNORM | SFT | 0x0 |
| R10X6_UNORM_PACK16 | SFCBIT | 0x180000058 |
| R10X6G10X6_UNORM_2PACK16 | SFCBIT | 0x180000058 |
| G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 | SFT | 0x0 |
| R12X4_UNORM_PACK16 | SFCBIT | 0x180000058 |
| R12X4G12X4_UNORM_2PACK16 | SFCBIT | 0x180000058 |
| G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16 | SFT | 0x0 |
| G16_B16_R16_3PLANE_420_UNORM | SFT | 0x0 |
| G16_B16R16_2PLANE_420_UNORM | SFT | 0x0 |
| G16_B16_R16_3PLANE_422_UNORM | SFT | 0x0 |
| G16_B16R16_2PLANE_422_UNORM | SFT | 0x0 |
| G16_B16_R16_3PLANE_444_UNORM | SFT | 0x0 |
| G8_B8R8_2PLANE_444_UNORM | SFT | 0x0 |
| G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16 | SFT | 0x0 |
| G12X4_B12X4R12X4_2PLANE_444_UNORM_3PACK16 | SFT | 0x0 |
| G16_B16R16_2PLANE_444_UNORM | SFT | 0x0 |
| A4R4G4B4_UNORM_PACK16 | SFCBIT | 0x0 |
| A4B4G4R4_UNORM_PACK16 | SFCBIT | 0x0 |
| A1B5G5R5_UNORM_PACK16 | SFCBIT | 0x0 |
| A8_UNORM | SFCBIT | 0x180000058 |
