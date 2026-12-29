/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

/************************************ Path State *****************************/

KERNEL_STRUCT_BEGIN(path)
/* Index of a pixel within the device render buffer where this path will write its result.
 * To get an actual offset within the buffer the value needs to be multiplied by the
 * `kernel_data.film.pass_stride`.
 *
 * The multiplication is delayed for later, so that state can use 32bit integer. */
KERNEL_STRUCT_MEMBER(path, uint32_t, render_pixel_index, KERNEL_FEATURE_PATH_TRACING)
/* Current sample number. */
KERNEL_STRUCT_MEMBER(path, uint32_t, sample, KERNEL_FEATURE_PATH_TRACING)
/* Current ray bounce depth. */
KERNEL_STRUCT_MEMBER(path, uint16_t, bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current transparent ray bounce depth. */
KERNEL_STRUCT_MEMBER(path, uint16_t, transparent_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current diffuse ray bounce depth. */
KERNEL_STRUCT_MEMBER(path, uint16_t, diffuse_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current glossy ray bounce depth. */
KERNEL_STRUCT_MEMBER(path, uint16_t, glossy_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current transmission ray bounce depth. */
KERNEL_STRUCT_MEMBER(path, uint16_t, transmission_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current volume ray bounce depth. */
KERNEL_STRUCT_MEMBER(path, uint16_t, volume_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current volume bounds ray bounce depth. */
KERNEL_STRUCT_MEMBER(path, uint16_t, volume_bounds_bounce, KERNEL_FEATURE_PATH_TRACING)
/* Current portal ray bounce depth. */
KERNEL_STRUCT_MEMBER(path, uint16_t, portal_bounce, KERNEL_FEATURE_NODE_PORTAL)
/* DeviceKernel bit indicating queued kernels. */
KERNEL_STRUCT_MEMBER(path, uint16_t, queued_kernel, KERNEL_FEATURE_PATH_TRACING)
/* Random number generator per-pixel info. */
KERNEL_STRUCT_MEMBER(path, uint32_t, rng_pixel, KERNEL_FEATURE_PATH_TRACING)
/* Random number dimension offset. */
KERNEL_STRUCT_MEMBER(path, uint16_t, rng_offset, KERNEL_FEATURE_PATH_TRACING)
/* enum PathRayVisibilityFlag, limited to bits from PATH_RAY_VISIBILITY_ALL */
KERNEL_STRUCT_MEMBER(path, uint8_t, visibility, KERNEL_FEATURE_PATH_TRACING)
/* enum PathRayFlag */
KERNEL_STRUCT_MEMBER(path, uint32_t, flag, KERNEL_FEATURE_PATH_TRACING)
/* enum PathRayMNEE */
KERNEL_STRUCT_MEMBER(path, uint8_t, mnee, KERNEL_FEATURE_PATH_TRACING)
/* Index of shadow state path used for storing MNEE state. */
KERNEL_STRUCT_MEMBER(path, int, mnee_shadow_state, KERNEL_FEATURE_MNEE)
/* Forward hit support test for smooth glass. Exit position is still in ray.P. */
KERNEL_STRUCT_MEMBER(path, packed_float3, mnee_receiver_P, KERNEL_FEATURE_MNEE)
KERNEL_STRUCT_MEMBER(path, uint, mnee_receiver_Ng, KERNEL_FEATURE_MNEE)
KERNEL_STRUCT_MEMBER(path, int, mnee_receiver_object, KERNEL_FEATURE_MNEE)
KERNEL_STRUCT_MEMBER(path, int, mnee_receiver_prim, KERNEL_FEATURE_MNEE)
KERNEL_STRUCT_MEMBER(path, packed_float3, mnee_entry_P, KERNEL_FEATURE_MNEE)
KERNEL_STRUCT_MEMBER(path, int, mnee_caster_object, KERNEL_FEATURE_MNEE)
KERNEL_STRUCT_MEMBER(path, int, mnee_caster_shader, KERNEL_FEATURE_MNEE)
KERNEL_STRUCT_MEMBER(path, float, mnee_caster_ior, KERNEL_FEATURE_MNEE)
/* Majorant volume optical depth. */
KERNEL_STRUCT_MEMBER(path, float, optical_depth, KERNEL_FEATURE_PATH_TRACING)
/* Deep output slot the light of this path goes to, DEEP_SLOT_NONE for none
 * (film/deep_passes.h). */
KERNEL_STRUCT_MEMBER(path, uint16_t, deep_slot, KERNEL_FEATURE_DEEP)
/* Refracted Cryptomatte: CryptoRefractState, and the last pass-through surface hit (object,
 * shader and sample weight there), which a path ending inside glass gives its sample to
 * (film/cryptomatte_refract.h). */
KERNEL_STRUCT_MEMBER(path, uint8_t, crypto_refract_state, KERNEL_FEATURE_CRYPTOMATTE_REFRACT)
KERNEL_STRUCT_MEMBER(path, int, crypto_refract_object, KERNEL_FEATURE_CRYPTOMATTE_REFRACT)
KERNEL_STRUCT_MEMBER(path, int, crypto_refract_shader, KERNEL_FEATURE_CRYPTOMATTE_REFRACT)
KERNEL_STRUCT_MEMBER(path, float, crypto_refract_weight, KERNEL_FEATURE_CRYPTOMATTE_REFRACT)
/* Multiple importance sampling
 * The PDF of BSDF sampling at the last scatter point, which is at ray distance
 * zero and distance. Note that transparency and volume attenuation increase
 * the ray tmin but keep P unmodified so that this works. */
KERNEL_STRUCT_MEMBER(path, float, mis_ray_pdf, KERNEL_FEATURE_PATH_TRACING)
/* Object at last scatter point for light linking. */
KERNEL_STRUCT_MEMBER(path, int, mis_ray_object, KERNEL_FEATURE_LIGHT_LINKING)
/* Normal at last scatter point for light tree. */
KERNEL_STRUCT_MEMBER(path, packed_float3, mis_origin_n, KERNEL_FEATURE_PATH_TRACING)
/* Filter glossy. */
KERNEL_STRUCT_MEMBER(path, float, min_ray_pdf, KERNEL_FEATURE_PATH_TRACING)
/* Continuation probability for path termination. */
KERNEL_STRUCT_MEMBER(path,
                     FloatCompressedOnGPU,
                     continuation_probability,
                     KERNEL_FEATURE_PATH_TRACING)
/* Throughput. */
KERNEL_STRUCT_MEMBER(path, PackedSpectrum, throughput, KERNEL_FEATURE_PATH_TRACING)
/* Factor to multiple with throughput to get remove any guiding PDFS.
 * Such throughput without guiding PDFS is used for Russian roulette termination. */
KERNEL_STRUCT_MEMBER(path, float, unguided_throughput, KERNEL_FEATURE_PATH_GUIDING)
/* Ratio of throughput to distinguish diffuse / glossy / transmission render passes.
 * Preserve float precision: independent half rounding leaks reflection energy into the
 * implicit transmission remainder, which cannot reconstruct a zero-transmission material. */
KERNEL_STRUCT_MEMBER(path,
                     PackedSpectrum,
                     pass_diffuse_weight,
                     KERNEL_FEATURE_LIGHT_PASSES)
KERNEL_STRUCT_MEMBER(path,
                     PackedSpectrum,
                     pass_glossy_weight,
                     KERNEL_FEATURE_LIGHT_PASSES)
/* Ratio of the last bounce's BSDF evaluation that is diffuse / glossy, to scale a light hit by
 * its diffuse and glossy multipliers as next event estimation does. */
KERNEL_STRUCT_MEMBER(path,
                     PackedSpectrum,
                     light_mult_diffuse_weight,
                     KERNEL_FEATURE_LIGHT_MULTIPLIERS)
KERNEL_STRUCT_MEMBER(path,
                     PackedSpectrum,
                     light_mult_glossy_weight,
                     KERNEL_FEATURE_LIGHT_MULTIPLIERS)
/* Light path expression automaton state (LPE_STATE_DEAD: no expression can match any more), and
 * the weight of the event classes picked so far (film/lpe.h). */
KERNEL_STRUCT_MEMBER(path, uint16_t, lpe_state, KERNEL_FEATURE_LPE)
KERNEL_STRUCT_MEMBER(path, PackedSpectrum, lpe_weight, KERNEL_FEATURE_LPE)
/* The LpeEventKind the last surface bounce picked (lpe_light_multiplier). */
KERNEL_STRUCT_MEMBER(path, uint8_t, lpe_kind, KERNEL_FEATURE_LPE)
/* Denoising. */
KERNEL_STRUCT_MEMBER(path,
                     SpectrumCompressedOnGPU,
                     denoising_feature_throughput,
                     KERNEL_FEATURE_DENOISING)
/* Shader sorting. */
/* TODO: compress as uint16? or leave out entirely and recompute key in sorting code? */
KERNEL_STRUCT_MEMBER(path, uint32_t, shader_sort_key, KERNEL_FEATURE_PATH_TRACING)
/* Rays the path traced, and its indirect ones, written to the ray count passes when it ends
 * (write_ray_count). */
KERNEL_STRUCT_MEMBER(path, uint16_t, num_rays, KERNEL_FEATURE_RAY_COUNT)
KERNEL_STRUCT_MEMBER(path, uint16_t, num_indirect_rays, KERNEL_FEATURE_RAY_COUNT)
KERNEL_STRUCT_END(path)

/************************************** Ray ***********************************/

KERNEL_STRUCT_BEGIN_PACKED(ray, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(ray, packed_float3, P, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(ray, packed_float3, D, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(ray, float, tmin, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(ray, float, tmax, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(ray, float, dP, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(ray, FloatCompressedOnGPU, dD, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(ray, FloatCompressedOnGPU, time, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER(ray, float, previous_dt, KERNEL_FEATURE_LIGHT_TREE)
KERNEL_STRUCT_END(ray)

/*************************** Intersection result ******************************/

/* Result from scene intersection. */
KERNEL_STRUCT_BEGIN_PACKED(isect, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(isect, float, t, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(isect, float, u, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(isect, float, v, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(isect, int, prim, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(isect, int, object, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_MEMBER_PACKED(isect, int, type, KERNEL_FEATURE_PATH_TRACING)
KERNEL_STRUCT_END(isect)

/*************** Subsurface closure state for subsurface kernel ***************/

KERNEL_STRUCT_BEGIN_PACKED(subsurface, KERNEL_FEATURE_SUBSURFACE)
KERNEL_STRUCT_MEMBER_PACKED(subsurface, PackedSpectrum, radius, KERNEL_FEATURE_SUBSURFACE)
KERNEL_STRUCT_MEMBER_PACKED(subsurface, packed_float3, N, KERNEL_FEATURE_SUBSURFACE)
KERNEL_STRUCT_MEMBER_PACKED(subsurface, SpectrumCompressedOnGPU, albedo, KERNEL_FEATURE_SUBSURFACE)
KERNEL_STRUCT_MEMBER_PACKED(subsurface,
                            FloatCompressedOnGPU,
                            anisotropy,
                            KERNEL_FEATURE_SUBSURFACE)
KERNEL_STRUCT_END(subsurface)

/********************************** Volume Stack ******************************/

KERNEL_STRUCT_BEGIN(volume_stack)
KERNEL_STRUCT_ARRAY_MEMBER(volume_stack, int, object, KERNEL_FEATURE_VOLUME)
KERNEL_STRUCT_ARRAY_MEMBER(volume_stack, int, shader, KERNEL_FEATURE_VOLUME)
KERNEL_STRUCT_END_ARRAY(volume_stack,
                        KERNEL_STRUCT_VOLUME_STACK_SIZE,
                        KERNEL_STRUCT_VOLUME_STACK_SIZE)

/***************************** Dielectric Priority Stack **********************/

KERNEL_STRUCT_BEGIN(dielectric_stack)
KERNEL_STRUCT_ARRAY_MEMBER(dielectric_stack, int, object, KERNEL_FEATURE_DIELECTRIC_PRIORITY)
KERNEL_STRUCT_ARRAY_MEMBER(dielectric_stack, int, shader, KERNEL_FEATURE_DIELECTRIC_PRIORITY)
KERNEL_STRUCT_ARRAY_MEMBER(dielectric_stack, float, ior, KERNEL_FEATURE_DIELECTRIC_PRIORITY)
KERNEL_STRUCT_END_ARRAY(dielectric_stack, MAX_DIELECTRIC_STACK_SIZE, MAX_DIELECTRIC_STACK_SIZE)

/************************************ Path Guiding *****************************/
KERNEL_STRUCT_BEGIN(guiding)
#if defined(__PATH_GUIDING__)
/* Current path segment of the random walk/path. */
KERNEL_STRUCT_MEMBER(guiding,
                     openpgl::cpp::PathSegment *,
                     path_segment,
                     KERNEL_FEATURE_PATH_GUIDING)
#else
/* Current path segment of the random walk/path. */
KERNEL_STRUCT_MEMBER(guiding, uint64_t, path_segment, KERNEL_FEATURE_PATH_GUIDING)
#endif
/* If surface guiding is enabled */
KERNEL_STRUCT_MEMBER(guiding, bool, use_surface_guiding, KERNEL_FEATURE_PATH_GUIDING)
/* Random number used for additional guiding decisions (e.g., cache query, selection to use guiding
 * or BSDF sampling) */
KERNEL_STRUCT_MEMBER(guiding,
                     FloatCompressedOnGPU,
                     sample_surface_guiding_rand,
                     KERNEL_FEATURE_PATH_GUIDING)
/* The probability to use surface guiding (i.e., diffuse sampling prob * guiding prob). */
KERNEL_STRUCT_MEMBER(guiding,
                     FloatCompressedOnGPU,
                     surface_guiding_sampling_prob,
                     KERNEL_FEATURE_PATH_GUIDING)
/* Probability of sampling a BSSRDF closure instead of a BSDF closure. */
KERNEL_STRUCT_MEMBER(guiding,
                     FloatCompressedOnGPU,
                     bssrdf_sampling_prob,
                     KERNEL_FEATURE_PATH_GUIDING)
/* If volume guiding is enabled */
KERNEL_STRUCT_MEMBER(guiding, bool, use_volume_guiding, KERNEL_FEATURE_PATH_GUIDING)
/* Random number used for additional guiding decisions (e.g., cache query, selection to use guiding
 * or BSDF sampling) */
KERNEL_STRUCT_MEMBER(guiding,
                     FloatCompressedOnGPU,
                     sample_volume_guiding_rand,
                     KERNEL_FEATURE_PATH_GUIDING)
/* The probability to use surface guiding (i.e., diffuse sampling prob * guiding prob). */
KERNEL_STRUCT_MEMBER(guiding,
                     FloatCompressedOnGPU,
                     volume_guiding_sampling_prob,
                     KERNEL_FEATURE_PATH_GUIDING)
KERNEL_STRUCT_END(guiding)

/******************************* Shadow linking *******************************/

KERNEL_STRUCT_BEGIN(shadow_link)
/* Number of dedicated light hits along the shadow ray. */
KERNEL_STRUCT_MEMBER(shadow_link, uint16_t, dedicated_light_weight, KERNEL_FEATURE_SHADOW_LINKING)
/* Copy of primitive and object from the last main path intersection. */
KERNEL_STRUCT_MEMBER(shadow_link, int, last_isect_prim, KERNEL_FEATURE_SHADOW_LINKING)
KERNEL_STRUCT_MEMBER(shadow_link, int, last_isect_object, KERNEL_FEATURE_SHADOW_LINKING)
KERNEL_STRUCT_END(shadow_link)
