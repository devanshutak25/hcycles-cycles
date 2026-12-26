/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#ifndef KERNEL_STRUCT_BEGIN
#  define KERNEL_STRUCT_BEGIN(name, parent)
#endif
#ifndef KERNEL_STRUCT_END
#  define KERNEL_STRUCT_END(name)
#endif
#ifndef KERNEL_STRUCT_MEMBER
#  define KERNEL_STRUCT_MEMBER(parent, type, name)
#endif
#ifndef KERNEL_STRUCT_MEMBER_DONT_SPECIALIZE
#  define KERNEL_STRUCT_MEMBER_DONT_SPECIALIZE
#endif

/* Background. */

KERNEL_STRUCT_BEGIN(KernelBackground, background)
/* xyz store direction, w the angle. float4 instead of float3 is used
 * to ensure consistent padding/alignment across devices. */
KERNEL_STRUCT_MEMBER(background, float4, sun)
KERNEL_STRUCT_MEMBER(background, int, use_sun_guiding)
/* Only shader index. */
KERNEL_STRUCT_MEMBER(background, int, surface_shader)
KERNEL_STRUCT_MEMBER(background, int, volume_shader)
KERNEL_STRUCT_MEMBER(background, int, transparent)
KERNEL_STRUCT_MEMBER(background, float, transparent_roughness_squared_threshold)
/* Sun sampling. */
KERNEL_STRUCT_MEMBER(background, float, sun_weight)
/* Importance map sampling. */
KERNEL_STRUCT_MEMBER(background, float, map_weight)
KERNEL_STRUCT_MEMBER(background, float, portal_weight)
KERNEL_STRUCT_MEMBER(background, int, map_res_x)
KERNEL_STRUCT_MEMBER(background, int, map_res_y)
/* Ray differential used for generating the importance map. */
KERNEL_STRUCT_MEMBER(background, float, map_dD)
/* Multiple importance sampling. */
KERNEL_STRUCT_MEMBER(background, int, use_mis)
/* Light-group. */
KERNEL_STRUCT_MEMBER(background, int, lightgroup)
/* Object Index. */
KERNEL_STRUCT_MEMBER(background, int, object_index)
/* Distance haze (kernel/integrator/haze.h), in km. */
KERNEL_STRUCT_MEMBER(background, int, use_haze)
/* w: km per scene unit. */
KERNEL_STRUCT_MEMBER(background, float4, haze_up)
/* w: height of the ground, where the density stops growing. */
KERNEL_STRUCT_MEMBER(background, float4, haze_sun)
/* Horizontal direction towards the sun. */
KERNEL_STRUCT_MEMBER(background, float4, haze_sun_azimuth)
KERNEL_STRUCT_MEMBER(background, float4, haze_air_extinction)
KERNEL_STRUCT_MEMBER(background, float4, haze_aerosol_extinction)
/* Light scattered per km: from the sun, without the phase function, and from the sky. */
KERNEL_STRUCT_MEMBER(background, float4, haze_air_sun)
KERNEL_STRUCT_MEMBER(background, float4, haze_air_sky)
KERNEL_STRUCT_MEMBER(background, float4, haze_aerosol_sun)
KERNEL_STRUCT_MEMBER(background, float4, haze_aerosol_sky)
/* Sky at the horizon: polynomials of the cosine of the azimuth from the sun. */
KERNEL_STRUCT_MEMBER(background, float4, haze_horizon_sky_0)
KERNEL_STRUCT_MEMBER(background, float4, haze_horizon_sky_1)
KERNEL_STRUCT_MEMBER(background, float4, haze_horizon_sky_2)
KERNEL_STRUCT_MEMBER(background, float4, haze_horizon_air_0)
KERNEL_STRUCT_MEMBER(background, float4, haze_horizon_air_1)
KERNEL_STRUCT_MEMBER(background, float4, haze_horizon_air_2)
KERNEL_STRUCT_MEMBER(background, float4, haze_horizon_aerosol_0)
KERNEL_STRUCT_MEMBER(background, float4, haze_horizon_aerosol_1)
KERNEL_STRUCT_MEMBER(background, float4, haze_horizon_aerosol_2)
KERNEL_STRUCT_END(KernelBackground)

/* BVH: own BVH2 if no native device acceleration struct used. */

KERNEL_STRUCT_BEGIN(KernelBVH, bvh)
KERNEL_STRUCT_MEMBER(bvh, int, root)
KERNEL_STRUCT_MEMBER(bvh, int, have_motion)
KERNEL_STRUCT_MEMBER(bvh, int, have_curves)
KERNEL_STRUCT_MEMBER(bvh, int, have_points)
KERNEL_STRUCT_MEMBER(bvh, int, have_volumes)
KERNEL_STRUCT_MEMBER(bvh, int, bvh_layout)
KERNEL_STRUCT_MEMBER(bvh, int, use_bvh_steps)
KERNEL_STRUCT_MEMBER(bvh, int, curve_subdivisions)
/* Some object is in a trace set, so object_trace_sets is filled. */
KERNEL_STRUCT_MEMBER(bvh, int, have_trace_sets)
/* Ray visibility for which objects with SD_OBJECT_GSPLAT_PEEL are depth peeled, 0 for none. */
KERNEL_STRUCT_MEMBER(bvh, int, gsplat_peel_visibility)
/* Padding. */
KERNEL_STRUCT_MEMBER(bvh, int, pad2)
KERNEL_STRUCT_MEMBER(bvh, int, pad3)
KERNEL_STRUCT_END(KernelBVH)

/* Film. */

KERNEL_STRUCT_BEGIN(KernelFilm, film)
/* XYZ to rendering color space transform. float4 instead of float3 to
 * ensure consistent padding/alignment across devices. */
KERNEL_STRUCT_MEMBER(film, float4, xyz_to_r)
KERNEL_STRUCT_MEMBER(film, float4, xyz_to_g)
KERNEL_STRUCT_MEMBER(film, float4, xyz_to_b)
KERNEL_STRUCT_MEMBER(film, float4, rgb_to_y)
KERNEL_STRUCT_MEMBER(film, float4, white_xyz)
/* Rec709 to rendering color space. */
KERNEL_STRUCT_MEMBER(film, float4, rec709_to_r)
KERNEL_STRUCT_MEMBER(film, float4, rec709_to_g)
KERNEL_STRUCT_MEMBER(film, float4, rec709_to_b)
KERNEL_STRUCT_MEMBER(film, int, is_rec709)
/* Exposure. */
KERNEL_STRUCT_MEMBER(film, float, exposure)
/* Passed used. */
KERNEL_STRUCT_MEMBER(film, int, pass_flag)
KERNEL_STRUCT_MEMBER(film, int, denoising_pass_flag)
KERNEL_STRUCT_MEMBER(film, int, light_pass_flag)
/* Pass offsets. */
KERNEL_STRUCT_MEMBER(film, int, pass_stride)
KERNEL_STRUCT_MEMBER(film, int, pass_combined)
KERNEL_STRUCT_MEMBER(film, int, pass_depth)
KERNEL_STRUCT_MEMBER(film, int, pass_position)
KERNEL_STRUCT_MEMBER(film, int, pass_normal)
KERNEL_STRUCT_MEMBER(film, int, pass_roughness)
KERNEL_STRUCT_MEMBER(film, int, pass_motion)
KERNEL_STRUCT_MEMBER(film, int, pass_motion_weight)
KERNEL_STRUCT_MEMBER(film, int, pass_uv)
KERNEL_STRUCT_MEMBER(film, int, pass_object_id)
KERNEL_STRUCT_MEMBER(film, int, pass_material_id)
KERNEL_STRUCT_MEMBER(film, int, pass_diffuse_color)
KERNEL_STRUCT_MEMBER(film, int, pass_glossy_color)
KERNEL_STRUCT_MEMBER(film, int, pass_transmission_color)
KERNEL_STRUCT_MEMBER(film, int, pass_diffuse_indirect)
KERNEL_STRUCT_MEMBER(film, int, pass_glossy_indirect)
KERNEL_STRUCT_MEMBER(film, int, pass_transmission_indirect)
KERNEL_STRUCT_MEMBER(film, int, pass_volume_indirect)
KERNEL_STRUCT_MEMBER(film, int, pass_diffuse_direct)
KERNEL_STRUCT_MEMBER(film, int, pass_glossy_direct)
KERNEL_STRUCT_MEMBER(film, int, pass_transmission_direct)
KERNEL_STRUCT_MEMBER(film, int, pass_volume_direct)
KERNEL_STRUCT_MEMBER(film, int, pass_volume_scatter)
KERNEL_STRUCT_MEMBER(film, int, pass_volume_scatter_denoised)
KERNEL_STRUCT_MEMBER(film, int, pass_volume_transmit)
KERNEL_STRUCT_MEMBER(film, int, pass_volume_transmit_denoised)
KERNEL_STRUCT_MEMBER(film, int, pass_volume_majorant)
KERNEL_STRUCT_MEMBER(film, int, pass_volume_majorant_sample_count)
KERNEL_STRUCT_MEMBER(film, int, pass_emission)
KERNEL_STRUCT_MEMBER(film, int, pass_background)
KERNEL_STRUCT_MEMBER(film, int, pass_ao)
KERNEL_STRUCT_MEMBER(film, float, pass_alpha_threshold)
KERNEL_STRUCT_MEMBER(film, int, pass_shadow_catcher)
KERNEL_STRUCT_MEMBER(film, int, pass_shadow_catcher_sample_count)
KERNEL_STRUCT_MEMBER(film, int, pass_shadow_catcher_matte)
KERNEL_STRUCT_MEMBER(film, int, pass_render_time)
/* Cryptomatte. */
KERNEL_STRUCT_MEMBER(film, int, cryptomatte_passes)
KERNEL_STRUCT_MEMBER(film, int, cryptomatte_depth)
KERNEL_STRUCT_MEMBER(film, int, pass_cryptomatte)
/* Refracted Cryptomatte: CryptomatteType bits with the CRYPT_REFRACT_* options, ranks per type,
 * first slot pass and the pass of the sum of the sample weights (film/cryptomatte_refract.h). */
KERNEL_STRUCT_MEMBER(film, int, cryptomatte_refract_passes)
KERNEL_STRUCT_MEMBER(film, int, cryptomatte_refract_depth)
KERNEL_STRUCT_MEMBER(film, int, pass_cryptomatte_refract)
KERNEL_STRUCT_MEMBER(film, int, pass_cryptomatte_refract_weight)
/* Deep output: first pass, number of slots, depth bucket scale 1 / log2(1 + tolerance) (or
 * -1 / bucket size for absolute buckets), and holdouts left out of the slots
 * (film/deep_passes.h). */
KERNEL_STRUCT_MEMBER(film, int, pass_deep)
KERNEL_STRUCT_MEMBER(film, int, deep_slots)
KERNEL_STRUCT_MEMBER(film, float, deep_bucket_scale)
KERNEL_STRUCT_MEMBER(film, int, deep_exclude_holdouts)
/* Adaptive sampling. */
KERNEL_STRUCT_MEMBER(film, int, pass_adaptive_aux_buffer)
KERNEL_STRUCT_MEMBER(film, int, pass_sample_count)
/* Mist. */
KERNEL_STRUCT_MEMBER(film, int, pass_mist)
KERNEL_STRUCT_MEMBER(film, float, mist_start)
KERNEL_STRUCT_MEMBER(film, float, mist_inv_depth)
KERNEL_STRUCT_MEMBER(film, float, mist_falloff)
/* Denoising. */
KERNEL_STRUCT_MEMBER(film, int, pass_denoising_albedo)
KERNEL_STRUCT_MEMBER(film, int, pass_denoising_specular_albedo)
KERNEL_STRUCT_MEMBER(film, int, pass_denoising_normal)
KERNEL_STRUCT_MEMBER(film, int, pass_denoising_roughness)
KERNEL_STRUCT_MEMBER(film, int, pass_denoising_depth)
KERNEL_STRUCT_MEMBER(film, int, pass_denoising_backward_motion)
KERNEL_STRUCT_MEMBER(film, int, pass_denoising_specular_motion)
KERNEL_STRUCT_MEMBER(film, int, pass_denoising_specular_hit_distance)
KERNEL_STRUCT_MEMBER(film, int, denoising_pass_options_flag)
/* AOVs. */
KERNEL_STRUCT_MEMBER(film, int, pass_aov_color)
KERNEL_STRUCT_MEMBER(film, int, pass_aov_value)
/* Light groups. */
KERNEL_STRUCT_MEMBER(film, int, pass_lightgroup)
/* Baking. */
KERNEL_STRUCT_MEMBER(film, int, pass_bake_primitive)
KERNEL_STRUCT_MEMBER(film, int, pass_bake_seed)
KERNEL_STRUCT_MEMBER(film, int, pass_bake_differential)
/* Shadow catcher. */
KERNEL_STRUCT_MEMBER(film, int, use_approximate_shadow_catcher)
/* Path Guiding */
KERNEL_STRUCT_MEMBER(film, int, pass_guiding_color)
KERNEL_STRUCT_MEMBER(film, int, pass_guiding_probability)
KERNEL_STRUCT_MEMBER(film, int, pass_guiding_avg_roughness)
/* Baking: object index per pixel (in place of the padding). */
KERNEL_STRUCT_MEMBER(film, int, pass_bake_object)
/* Lights seen directly by the camera (Karma's CL). */
KERNEL_STRUCT_MEMBER(film, int, pass_visible_lights)
/* Light groups with a pass: the ids after them are tags of light path expressions only. */
KERNEL_STRUCT_MEMBER(film, int, num_lightgroup_passes)
/* Light path expressions, see LpeEventKind. */
KERNEL_STRUCT_MEMBER(film, int, lpe_start)
KERNEL_STRUCT_MEMBER(film, int, lpe_num_tags)
KERNEL_STRUCT_MEMBER(film, int, lpe_num_labels)
KERNEL_STRUCT_MEMBER(film, int, lpe_num_classes)
/* Ray count passes (KERNEL_FEATURE_RAY_COUNT). */
KERNEL_STRUCT_MEMBER(film, int, pass_ray_count)
KERNEL_STRUCT_MEMBER(film, int, pass_indirect_ray_count)
/* Light candidates cache (film/light_cache.h), in the place of a padding member. */
KERNEL_STRUCT_MEMBER(film, int, pass_light_cache)
/* Deep output: the optical depth the bins of a world volume end at (integrator/shade_volume.h),
 * in the place of a padding member. */
KERNEL_STRUCT_MEMBER(film, float, deep_world_depth)
KERNEL_STRUCT_END(KernelFilm)

/* Integrator. */

KERNEL_STRUCT_BEGIN(KernelIntegrator, integrator)
/* Emission. */
KERNEL_STRUCT_MEMBER(integrator, int, use_direct_light)
KERNEL_STRUCT_MEMBER(integrator, int, use_light_mis)
KERNEL_STRUCT_MEMBER(integrator, int, use_light_tree)
KERNEL_STRUCT_MEMBER(integrator, int, num_lights)
KERNEL_STRUCT_MEMBER(integrator, int, num_distant_lights)
KERNEL_STRUCT_MEMBER(integrator, int, num_background_lights)
/* Portal sampling. */
KERNEL_STRUCT_MEMBER(integrator, int, num_portals)
KERNEL_STRUCT_MEMBER(integrator, int, portal_offset)
/* Flat light distribution. */
KERNEL_STRUCT_MEMBER(integrator, int, num_distribution)
KERNEL_STRUCT_MEMBER(integrator, float, distribution_pdf_triangles)
KERNEL_STRUCT_MEMBER(integrator, float, distribution_pdf_lights)
KERNEL_STRUCT_MEMBER(integrator, float, light_inv_rr_threshold)
/* Bounces. */
KERNEL_STRUCT_MEMBER(integrator, int, min_bounce)
KERNEL_STRUCT_MEMBER(integrator, int, max_bounce)
KERNEL_STRUCT_MEMBER(integrator, int, max_diffuse_bounce)
KERNEL_STRUCT_MEMBER(integrator, int, max_glossy_bounce)
KERNEL_STRUCT_MEMBER(integrator, int, max_transmission_bounce)
KERNEL_STRUCT_MEMBER(integrator, int, max_volume_bounce)
/* AO bounces. */
KERNEL_STRUCT_MEMBER(integrator, int, ao_bounces)
KERNEL_STRUCT_MEMBER(integrator, float, ao_bounces_distance)
KERNEL_STRUCT_MEMBER(integrator, float, ao_bounces_factor)
KERNEL_STRUCT_MEMBER(integrator, float, ao_additive_factor)
/* Transparency. */
KERNEL_STRUCT_MEMBER(integrator, int, transparent_min_bounce)
KERNEL_STRUCT_MEMBER(integrator, int, transparent_max_bounce)
KERNEL_STRUCT_MEMBER(integrator, int, transparent_shadows)
/* Caustics. */
KERNEL_STRUCT_MEMBER(integrator, int, caustics_reflective)
KERNEL_STRUCT_MEMBER(integrator, int, caustics_refractive)
KERNEL_STRUCT_MEMBER(integrator, float, filter_glossy)
KERNEL_STRUCT_MEMBER(integrator, float, differential_widen_scale)
/* Seed. */
KERNEL_STRUCT_MEMBER_DONT_SPECIALIZE
KERNEL_STRUCT_MEMBER(integrator, int, seed)
/* Clamp. */
KERNEL_STRUCT_MEMBER(integrator, float, sample_clamp_direct)
KERNEL_STRUCT_MEMBER(integrator, float, sample_clamp_indirect)
/* Caustics. */
KERNEL_STRUCT_MEMBER(integrator, int, use_caustics)
/* Sampling pattern. */
KERNEL_STRUCT_MEMBER(integrator, int, sampling_pattern)
KERNEL_STRUCT_MEMBER(integrator, float, scrambling_distance)
/* Sobol pattern. */
KERNEL_STRUCT_MEMBER_DONT_SPECIALIZE
KERNEL_STRUCT_MEMBER(integrator, int, tabulated_sobol_sequence_size)
KERNEL_STRUCT_MEMBER_DONT_SPECIALIZE
KERNEL_STRUCT_MEMBER(integrator, int, sobol_index_mask)
KERNEL_STRUCT_MEMBER_DONT_SPECIALIZE
KERNEL_STRUCT_MEMBER(integrator, int, blue_noise_sequence_length)
/* Volume render. */
KERNEL_STRUCT_MEMBER(integrator, int, use_volumes)
KERNEL_STRUCT_MEMBER(integrator, int, volume_ray_marching)
KERNEL_STRUCT_MEMBER(integrator, int, volume_max_steps)
/* Shadow catcher. */
KERNEL_STRUCT_MEMBER(integrator, int, has_shadow_catcher)
/* Closure filter. */
KERNEL_STRUCT_MEMBER(integrator, int, filter_closures)
/* MIS debugging. */
KERNEL_STRUCT_MEMBER(integrator, int, direct_light_sampling_type)
/* Path Guiding */
KERNEL_STRUCT_MEMBER(integrator, float, surface_guiding_probability)
KERNEL_STRUCT_MEMBER(integrator, float, volume_guiding_probability)
KERNEL_STRUCT_MEMBER(integrator, int, guiding_distribution_type)
KERNEL_STRUCT_MEMBER(integrator, int, guiding_directional_sampling_type)
KERNEL_STRUCT_MEMBER(integrator, float, guiding_roughness_threshold)
KERNEL_STRUCT_MEMBER(integrator, int, use_guiding)
KERNEL_STRUCT_MEMBER(integrator, int, train_guiding)
KERNEL_STRUCT_MEMBER(integrator, int, use_surface_guiding)
KERNEL_STRUCT_MEMBER(integrator, int, use_volume_guiding)
KERNEL_STRUCT_MEMBER(integrator, int, use_guiding_direct_light)
KERNEL_STRUCT_MEMBER(integrator, int, use_guiding_mis_weights)
/* Nested dielectric priority of objects and shaders without one. */
KERNEL_STRUCT_MEMBER(integrator, int, dielectric_default_priority)
/* Thin wall at the transmission limit. */
KERNEL_STRUCT_MEMBER(integrator, int, thin_wall_at_transmission_limit)
/* Light candidates resampled per camera hit (1 = off). Padded to keep the size 16 byte aligned. */
KERNEL_STRUCT_MEMBER(integrator, int, light_candidates)
/* Transmittance at which depth-peeled Gaussian splats are opaque. */
KERNEL_STRUCT_MEMBER(integrator, float, gsplat_peel_transmittance_min)
/* The light candidates' emission estimate of each light is in `light_emission`. */
KERNEL_STRUCT_MEMBER(integrator, int, use_light_emission)
/* Jackknife transmittance estimator for heterogeneous volumes (biased, fixed cost). */
KERNEL_STRUCT_MEMBER(integrator, int, volume_jackknife)
/* Light candidates of volume segments (1 = off), in their own 16 byte group. */
KERNEL_STRUCT_MEMBER(integrator, int, volume_light_candidates)
KERNEL_STRUCT_MEMBER(integrator, int, pad_volume_light_candidates1)
KERNEL_STRUCT_MEMBER(integrator, int, pad_volume_light_candidates2)
KERNEL_STRUCT_MEMBER(integrator, int, pad_volume_light_candidates3)
/* hdCycles: sample the pixel filter around pixel_jitter, not a point at it (DLSS upscale of a
 * final render). Also keeps pixel_jitter 8 byte aligned. */
KERNEL_STRUCT_MEMBER(integrator, int, pixel_jitter_filter)

KERNEL_STRUCT_MEMBER(integrator, float2, pixel_jitter)
KERNEL_STRUCT_END(KernelIntegrator)

/* Image. */

KERNEL_STRUCT_BEGIN(KernelImage, image)
KERNEL_STRUCT_MEMBER(image, float, mip_bias)

/* Padding. */
KERNEL_STRUCT_MEMBER(image, int, pad1)
KERNEL_STRUCT_MEMBER(image, int, pad2)
KERNEL_STRUCT_MEMBER(image, int, pad3)
KERNEL_STRUCT_END(KernelImage)

/* SVM. For shader specialization. */

KERNEL_STRUCT_BEGIN(KernelSVMUsage, svm_usage)
#define SHADER_NODE_TYPE(type) KERNEL_STRUCT_MEMBER(svm_usage, int, type)
#define SHADER_NODE_TYPE_DERIVATIVE(type) \
  SHADER_NODE_TYPE(type) \
  SHADER_NODE_TYPE(type##_DERIVATIVE)
#include "kernel/svm/node_types_template.h"
KERNEL_STRUCT_END(KernelSVMUsage)

#undef KERNEL_STRUCT_BEGIN
#undef KERNEL_STRUCT_MEMBER
#undef KERNEL_STRUCT_MEMBER_DONT_SPECIALIZE
#undef KERNEL_STRUCT_END
