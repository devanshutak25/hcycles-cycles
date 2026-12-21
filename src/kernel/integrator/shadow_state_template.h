/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

/********************************* Shadow Path State **************************/

KERNEL_STRUCT_BEGIN(shadow_path)
/* Index of a pixel within the device render buffer. */
KERNEL_STRUCT_MEMBER(shadow_path, uint32_t, render_pixel_index, KERNEL_FEATURE_PATH_TRACING)
/* Current sample number. */
KERNEL_STRUCT_MEMBER(shadow_path, uint32_t, sample, KERNEL_FEATURE_PATH_TRACING)
/* Random number generator per-pixel info. */
KERNEL_STRUCT_MEMBER(shadow_path, uint32_t, rng_pixel, KERNEL_FEATURE_PATH_TRACING)
/* Random number dimension offset. */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, rng_offset, KERNEL_FEATURE_PATH_TRACING)
/* Current ray bounce depth. */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current transparent ray bounce depth. */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, transparent_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current diffuse ray bounce depth. */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, diffuse_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current glossy ray bounce depth. */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, glossy_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current transmission ray bounce depth. */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, transmission_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current volume bounds ray bounce depth. */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, volume_bounds_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current portal ray bounce depth. */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, portal_bounce, KERNEL_FEATURE_NODE_PORTAL)
/* DeviceKernel bit indicating queued kernels. */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, queued_kernel, KERNEL_FEATURE_PATH_TRACING)
/* enum PathRayVisibilityFlag, limited to bits from PATH_RAY_VISIBILITY_ALL  */
KERNEL_STRUCT_MEMBER(shadow_path, uint8_t, visibility, KERNEL_FEATURE_PATH_TRACING)
/* enum PathRayFlag */
KERNEL_STRUCT_MEMBER(shadow_path, uint32_t, flag, KERNEL_FEATURE_PATH_TRACING)
/* Deep output slot of the path that cast this shadow ray (film/deep_passes.h). */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, deep_slot, KERNEL_FEATURE_DEEP)
/* Throughput. */
KERNEL_STRUCT_MEMBER(shadow_path, PackedSpectrum, throughput, KERNEL_FEATURE_PATH_TRACING)
/* Throughput for shadow pass. hdCycles: also the throughput before any blocker for `unoccluded;`
 * light path expressions (film_write_direct_light_unoccluded). */
KERNEL_STRUCT_MEMBER(shadow_path,
                     PackedSpectrum,
                     unshadowed_throughput,
                     KERNEL_FEATURE_AO_ADDITIVE | KERNEL_FEATURE_LPE_UNOCCLUDED)
/* Ratio of throughput to distinguish diffuse / glossy / transmission render passes.
 * Preserve float precision: independent half rounding leaks reflection energy into the
 * implicit transmission remainder, which cannot reconstruct a zero-transmission material. */
KERNEL_STRUCT_MEMBER(shadow_path,
                     PackedSpectrum,
                     pass_diffuse_weight,
                     KERNEL_FEATURE_LIGHT_PASSES)
KERNEL_STRUCT_MEMBER(shadow_path,
                     PackedSpectrum,
                     pass_glossy_weight,
                     KERNEL_FEATURE_LIGHT_PASSES)
/* Shadow color of the light: the unweighted light contribution times the shadow color, zero
 * without one, and the shadow color over the MIS weight (light_sample_shadow_color_init). */
KERNEL_STRUCT_MEMBER(shadow_path,
                     PackedSpectrum,
                     shadow_color_throughput,
                     KERNEL_FEATURE_SHADOW_COLOR)
KERNEL_STRUCT_MEMBER(shadow_path,
                     PackedSpectrum,
                     shadow_color_weight,
                     KERNEL_FEATURE_SHADOW_COLOR)
/* Shadow distance of the light, FLT_MAX for none, and one over the MIS weight of the light
 * sample, 1 once used (light_sample_shadow_distance_init). */
KERNEL_STRUCT_MEMBER(shadow_path, float, shadow_distance, KERNEL_FEATURE_SHADOW_DISTANCE)
KERNEL_STRUCT_MEMBER(shadow_path, float, shadow_distance_weight, KERNEL_FEATURE_SHADOW_DISTANCE)
/* Light path expression states after the light, one per lobe (diffuse, glossy, transmission)
 * in 16 bits each, and the lobe weights (film/lpe.h). */
KERNEL_STRUCT_MEMBER(shadow_path, uint64_t, lpe_states, KERNEL_FEATURE_LPE)
KERNEL_STRUCT_MEMBER(shadow_path, SpectrumCompressedOnGPU, lpe_diffuse_weight, KERNEL_FEATURE_LPE)
KERNEL_STRUCT_MEMBER(shadow_path, SpectrumCompressedOnGPU, lpe_glossy_weight, KERNEL_FEATURE_LPE)
KERNEL_STRUCT_MEMBER(shadow_path,
                     SpectrumCompressedOnGPU,
                     lpe_transmission_weight,
                     KERNEL_FEATURE_LPE)
/* One over the MIS weight of the light sample, for `unoccluded;` light path expressions
 * (lpe_unoccluded_init). */
KERNEL_STRUCT_MEMBER(shadow_path, float, lpe_unoccluded_weight, KERNEL_FEATURE_LPE_UNOCCLUDED)
/* Packed number of intersections found by ray-tracing, and on GPU also the resume hit index
 * and skip_volume flag for cache miss handling.
 * Note that this is the total number of intersections for the shadow ray.
 * The number of recorded intersections in the shadow_isect array might be different as it contains
 * up INTEGRATOR_SHADOW_ISECT_SIZE closest intersections. */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, packed_num_hits, KERNEL_FEATURE_PATH_TRACING)
/* Light group. */
KERNEL_STRUCT_MEMBER(shadow_path, uint8_t, lightgroup, KERNEL_FEATURE_PATH_TRACING)
/* Object lit by the shadow ray (light linking receiver), for light filters linked to objects. */
KERNEL_STRUCT_MEMBER(shadow_path, int, light_link_receiver, KERNEL_FEATURE_LIGHT_LINKING)
/* Light candidates cache: key of the picked light (0 for other shadow rays) and the factor that
 * turns the final throughput into the ratio to the candidate's target (film/light_cache.h). */
KERNEL_STRUCT_MEMBER(shadow_path, uint16_t, light_cache_key, KERNEL_FEATURE_LIGHT_CACHE)
KERNEL_STRUCT_MEMBER(shadow_path, float, light_cache_norm, KERNEL_FEATURE_LIGHT_CACHE)
/* Path guiding. */
KERNEL_STRUCT_MEMBER(shadow_path,
                     SpectrumCompressedOnGPU,
                     unlit_throughput,
                     KERNEL_FEATURE_PATH_GUIDING)
#if defined(__PATH_GUIDING__)
KERNEL_STRUCT_MEMBER(shadow_path,
                     openpgl::cpp::PathSegment *,
                     path_segment,
                     KERNEL_FEATURE_PATH_GUIDING)
#else
KERNEL_STRUCT_MEMBER(shadow_path, uint64_t, path_segment, KERNEL_FEATURE_PATH_GUIDING)
#endif
KERNEL_STRUCT_MEMBER(shadow_path,
                     float,
                     guiding_light_linking_mis_weight,
                     KERNEL_FEATURE_PATH_GUIDING)
/* Only need when path tracing without the light tree. Stored as a single float to save
 * space, as we do not expect to make it a big difference. */
KERNEL_STRUCT_MEMBER(shadow_path,
                     float,
                     bsdf_eval_average,
                     KernelFeatureRequest(KERNEL_FEATURE_PATH_TRACING, KERNEL_FEATURE_LIGHT_TREE))
KERNEL_STRUCT_END(shadow_path)

/********************************** Shadow Ray *******************************/

KERNEL_STRUCT_BEGIN_PACKED(shadow_ray, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(shadow_ray, packed_float3, P, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(shadow_ray, packed_float3, D, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(shadow_ray, float, tmin, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(shadow_ray, float, tmax, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(shadow_ray, float, dP, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(shadow_ray, int, self_light_object, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(shadow_ray, int, self_light_prim, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(shadow_ray, FloatCompressedOnGPU, time, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(shadow_ray, FloatCompressedOnGPU, dD, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_END(shadow_ray)

/*********************** Shadow Intersection result **************************/

/* Result from scene intersection.
 * It contains INTEGRATOR_SHADOW_ISECT_SIZE closest intersections of the shadow ray. */
KERNEL_STRUCT_BEGIN(shadow_isect)
KERNEL_STRUCT_ARRAY_MEMBER(shadow_isect, float, t, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_ARRAY_MEMBER(shadow_isect, float, u, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_ARRAY_MEMBER(shadow_isect, float, v, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_ARRAY_MEMBER(shadow_isect, int, prim, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_ARRAY_MEMBER(shadow_isect, int, object, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_ARRAY_MEMBER(shadow_isect, int, type, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_END_ARRAY(shadow_isect,
                        INTEGRATOR_SHADOW_ISECT_SIZE_CPU,
                        INTEGRATOR_SHADOW_ISECT_SIZE_GPU)

/**************************** Shadow Volume Stack *****************************/

KERNEL_STRUCT_BEGIN(shadow_volume_stack)
KERNEL_STRUCT_ARRAY_MEMBER(shadow_volume_stack, int, object, KERNEL_FEATURE_VOLUME)
KERNEL_STRUCT_ARRAY_MEMBER(shadow_volume_stack, int, shader, KERNEL_FEATURE_VOLUME)
KERNEL_STRUCT_END_ARRAY(shadow_volume_stack,
                        KERNEL_STRUCT_VOLUME_STACK_SIZE,
                        KERNEL_STRUCT_VOLUME_STACK_SIZE)
