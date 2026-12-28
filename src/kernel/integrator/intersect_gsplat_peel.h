/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/bvh/bvh.h"

#include "kernel/camera/camera.h"

#include "kernel/film/cryptomatte_passes.h"
#include "kernel/film/data_passes.h"
#include "kernel/film/denoising_passes.h"
#include "kernel/film/light_passes.h"

#include "kernel/geom/gsplat.h"
#include "kernel/geom/gsplat_peel.h"
#include "kernel/geom/object.h"
#include "kernel/geom/primitive.h"
#include "kernel/geom/shader_data.h"

#include "kernel/integrator/path_state.h"
#include "kernel/integrator/state_util.h"

#include "kernel/sample/mapping.h"

#include "kernel/util/colorspace.h"

CCL_NAMESPACE_BEGIN

#if defined(__POINTCLOUD__) && defined(__GSPLATS__)

/* Peel queries per ray segment: up to 1536 splats on the GPU, 4096 on the CPU. */
#  define GSPLAT_PEEL_MAX_ROUNDS 64
/* Depth of a round after a full one, in depth spans of that round (see
 * integrator_intersect_gsplat_peel). */
#  define GSPLAT_PEEL_ROUND_SPAN 1.5f
/* Transmittance at which the composite stops (Integrator::gsplat_peel_transmittance_min, 1e-4
 * by default as in [3dgs2023]). */
#  define GSPLAT_PEEL_TRANSMITTANCE_MIN (kernel_data.integrator.gsplat_peel_transmittance_min)
/* First-hit data passes peeled splats write (film_write_data_passes). */
#  define GSPLAT_PEEL_DATA_PASSES \
    (PASSMASK(DEPTH) | PASSMASK(OBJECT_ID) | PASSMASK(MATERIAL_ID) | PASSMASK(POSITION) | \
     PASSMASK(NORMAL) | PASSMASK(ROUGHNESS) | PASSMASK(UV) | PASSMASK(MOTION))

/* Linear light of composited splats with encoded color `color` and coverage `coverage`: the
 * unpremultiplied color decoded, so a lone splat of opacity a and color c is a * c in linear
 * light, as with the stochastic splats and Karma. */
ccl_device_inline float3 gsplat_peel_decode(KernelGlobals kg,
                                            const float3 color,
                                            const float coverage)
{
  return (coverage > 0.0f) ?
             rec709_to_rgb(kg, color_srgb_to_linear_v3(color / coverage)) * coverage :
             zero_float3();
}

/* Whether peeled splats make AO pass rays, as integrate_surface_ao() for their stochastic hits:
 * with no BSDF the rays add no light, so only for the AO pass. */
ccl_device_inline bool gsplat_peel_write_ao(KernelGlobals kg, ConstIntegratorState state)
{
#  ifdef __AO__
  return (kernel_data.kernel_features & KERNEL_FEATURE_AO_PASS) &&
         (INTEGRATOR_STATE(state, path, visibility) & PATH_RAY_VISIBILITY_CAMERA) &&
         !(INTEGRATOR_STATE(state, path, flag) & PATH_RAY_SHADOW_CATCHER_PASS);
#  else
  return false;
#  endif
}

#  ifdef __AO__
/* The AO ray of a peeled splat, as integrate_surface_ao() makes it for a stochastic hit with no
 * BSDF: around the shading normal, from the splat's center, skipping the splat. The Cycles GPU
 * scheduler then counts a shadow path per intersect_closest path
 * (PathTraceWorkGPU::kernel_creates_shadow_paths). */
ccl_device_inline void gsplat_peel_ao(KernelGlobals kg,
                                      IntegratorState state,
                                      const ccl_private ShaderData *ccl_restrict sd,
                                      const float2 rand)
{
  float3 ao_D;
  float ao_pdf;
  sample_cos_hemisphere(sd->N, rand, &ao_D, &ao_pdf);

  Ray ray ccl_optional_struct_init;
  ray.P = sd->P;
  ray.D = ao_D;
  ray.tmin = 0.0f;
  ray.tmax = kernel_data.integrator.ao_bounces_distance;
  ray.time = sd->time;
  ray.self.object = sd->object;
  ray.self.prim = sd->prim;
  ray.self.light_object = OBJECT_NONE;
  ray.self.light_prim = PRIM_NONE;
  ray.dP = differential_zero_compact();
  ray.dD = differential_zero_compact();

  IntegratorShadowState shadow_state = integrator_shadow_path_init(
      kg, state, DEVICE_KERNEL_INTEGRATOR_INTERSECT_SHADOW, true);
#    ifdef __VOLUME__
  integrator_state_copy_volume_stack_to_shadow(kg, shadow_state, state);
#    endif
  integrator_state_write_shadow_ray(shadow_state, &ray);
  integrator_state_write_shadow_ray_self(shadow_state, &ray);

  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, render_pixel_index) = INTEGRATOR_STATE(
      state, path, render_pixel_index);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, rng_offset) = INTEGRATOR_STATE(
      state, path, rng_offset);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, rng_pixel) = INTEGRATOR_STATE(
      state, path, rng_pixel);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, sample) = INTEGRATOR_STATE(
      state, path, sample);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, visibility) = INTEGRATOR_STATE(
      state, path, visibility);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, flag) = INTEGRATOR_STATE(state, path, flag) |
                                                            PATH_RAY_SHADOW_FOR_AO;
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, bounce) = INTEGRATOR_STATE(
      state, path, bounce);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, transparent_bounce) = INTEGRATOR_STATE(
      state, path, transparent_bounce);
  if (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, deep_slot) = INTEGRATOR_STATE(
        state, path, deep_slot);
  }
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, volume_bounds_bounce) = INTEGRATOR_STATE(
      state, path, volume_bounds_bounce);
  /* The whole path: the splat is hit with the probability of its part of it. */
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, throughput) = INTEGRATOR_STATE(
      state, path, throughput);
  if (kernel_data.kernel_features & KERNEL_FEATURE_AO_ADDITIVE) {
    /* No diffuse closure: no AO light (surface_shader_ao()). */
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, unshadowed_throughput) = zero_spectrum();
  }
}
#  endif

/* Passes of one peeled splat, which stochastic splats get from their hit: on the camera chain a
 * deep sample, Cryptomatte, mist and the first-hit data passes, and the denoising depth and
 * motion; the AO ray and the specular motion of a reflection if it is the splat a stochastic
 * splat path would hit. Its coverage is the transmittance it takes (all that is left when the
 * composite stops there), its light the change of the decoded composite it makes, so the deep
 * samples add up to the composite and every front part of them is the composite of the splats
 * in it. Peeled splats have the default splat shader, an emission: like their stochastic hits
 * they have roughness 1, no albedo, normal or color in the denoising and color passes, and no
 * shader AOVs. Not inlined: only with these passes, and kept out of the registers of the
 * intersect kernel. */
ccl_device_noinline void integrator_intersect_gsplat_peel_passes(
    KernelGlobals kg,
    IntegratorState state,
    const ccl_private Ray *ccl_restrict ray,
    const float t,
    const int object,
    const int prim,
    const float transmittance_before,
    const float transmittance_after,
    const float3 color_before,
    const float3 color_after,
    ccl_global float *ccl_restrict render_buffer)
{
  const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);
  const Spectrum throughput = INTEGRATOR_STATE(state, path, throughput);
  /* Fraction of the path the splat takes. */
  const float weight = transmittance_before - ((transmittance_after <
                                                GSPLAT_PEEL_TRANSMITTANCE_MIN) ?
                                                   0.0f :
                                                   transmittance_after);
  const float coverage = average(throughput) * weight;
  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
  const bool camera_chain = (path_flag & PATH_RAY_TRANSPARENT_BACKGROUND) &&
                            !(path_flag &
                              (PATH_RAY_SHADOW_CATCHER_PASS | PATH_RAY_LPE_HOLDOUT));
  const int bounce = INTEGRATOR_STATE(state, path, bounce);

  if ((kernel_data.kernel_features & KERNEL_FEATURE_DEEP) &&
      (path_flag & PATH_RAY_TRANSPARENT_BACKGROUND) && bounce == 0 &&
      !(path_flag & PATH_RAY_LPE_HOLDOUT))
  {
    const int slot = film_write_deep_hit(kg,
                                         buffer,
                                         object,
                                         object_cryptomatte_id(kg, object),
                                         camera_z_depth(kg, ray->P + ray->D * t),
                                         coverage);
    /* The change of the composite clamped as film_write_surface_emission() clamps it (direct
     * light), so the samples add up to the beauty with a clamped direct light too. */
    Spectrum L_before = throughput *
                        rgb_to_spectrum(gsplat_peel_decode(
                            kg, color_before, 1.0f - transmittance_before));
    Spectrum L_after = throughput * rgb_to_spectrum(gsplat_peel_decode(
                                        kg, color_after, 1.0f - transmittance_after));
    film_clamp_light(kg, &L_before, 0);
    film_clamp_light(kg, &L_after, 0);
    film_write_deep_light(kg, slot, path_flag, L_after - L_before, buffer);
  }

  if (kernel_data.film.cryptomatte_passes && camera_chain && coverage > 0.0f) {
    /* As film_write_data_passes() with an opaque hit of the splat's coverage. */
    const int depth = kernel_data.film.cryptomatte_depth;
    ccl_global float *cryptomatte_buffer = buffer + kernel_data.film.pass_cryptomatte;
    if (kernel_data.film.cryptomatte_passes & CRYPT_OBJECT) {
      film_write_cryptomatte_slots(
          cryptomatte_buffer, depth * 2, object_cryptomatte_id(kg, object), coverage);
      cryptomatte_buffer += depth * 4;
    }
    if (kernel_data.film.cryptomatte_passes & CRYPT_MATERIAL) {
      const int shader = kernel_data_fetch(points_shader, prim);
      film_write_cryptomatte_slots(cryptomatte_buffer,
                                   depth * 2,
                                   kernel_data_fetch(shaders, (shader & SHADER_MASK)).cryptomatte_id,
                                   coverage);
      cryptomatte_buffer += depth * 4;
    }
    if (kernel_data.film.cryptomatte_passes & CRYPT_ASSET) {
      film_write_cryptomatte_slots(
          cryptomatte_buffer, depth * 2, object_cryptomatte_asset_id(kg, object), coverage);
    }
  }

  const int pass_flag = kernel_data.film.pass_flag;
  if ((pass_flag & PASSMASK(MIST)) && camera_chain) {
    /* As film_write_data_passes() with an alpha of the splat's coverage. */
    film_write_pass_float(buffer + kernel_data.film.pass_mist,
                          (1.0f - film_mist(kg, ray->P + ray->D * t)) * coverage);
  }

#  ifdef __DENOISING_FEATURES__
  const bool denoising = (path_flag & PATH_RAY_DENOISING_FEATURES) &&
                         !(path_flag & PATH_RAY_SHADOW_CATCHER_PASS);
  const bool write_specular_motion = denoising && bounce == 1 && (path_flag & PATH_RAY_REFLECT) &&
                                     kernel_data.film.pass_denoising_specular_motion !=
                                         PASS_UNUSED &&
                                     !(path_flag & PATH_RAY_SPECULAR_MOTION_DONE);
#  else
  const bool write_specular_motion = false;
#  endif

  /* The AO ray and the specular motion come from the splat a stochastic splat path would hit,
   * chosen with the probability of its part of the path, so the surfaces behind keep the rest
   * of them, as with stochastic splats. */
  const bool write_ao = gsplat_peel_write_ao(kg, state);
  float3 rand = zero_float3();
  bool hit = false;
  if (write_ao || write_specular_motion) {
    RNGState rng_state;
    path_state_rng_load(state, &rng_state);
    rand = path_state_rng_3D(kg, &rng_state, PRNG_GSPLAT_PEEL);
    hit = (rand.x < transmittance_before) && (rand.x >= transmittance_before - weight);
  }

#  ifdef __DENOISING_FEATURES__
  const bool follow_reflections = (kernel_data.film.denoising_pass_options_flag &
                                   DENOISING_PASS_FOLLOW_REFLECTIONS) != 0;
  const bool write_denoising_depth = denoising &&
                                     kernel_data.film.pass_denoising_depth != PASS_UNUSED &&
                                     (bounce == 0 || follow_reflections) && weight > 0.0f;
  const bool write_backward_motion = denoising && bounce == 0 &&
                                     kernel_data.film.pass_denoising_backward_motion !=
                                         PASS_UNUSED;
#  else
  const bool write_denoising_depth = false;
  const bool write_backward_motion = false;
#  endif

  /* The data passes of the splat that makes the composite reach the alpha threshold, as of the
   * first transparent surface that does (film_write_data_passes): the surfaces behind write none. */
  const bool write_data = camera_chain && !(path_flag & PATH_RAY_SINGLE_PASS_DONE) &&
                          ((pass_flag & GSPLAT_PEEL_DATA_PASSES) || write_backward_motion) &&
                          (1.0f - transmittance_after >= kernel_data.film.pass_alpha_threshold ||
                           transmittance_after < GSPLAT_PEEL_TRANSMITTANCE_MIN);
  if (!write_data && !write_denoising_depth && !hit) {
    return;
  }

  /* The splat's shading point, as its stochastic hit has it (no closures). */
  ShaderDataTinyStorage sd_storage;
  ccl_private ShaderData *sd = AS_SHADER_DATA(&sd_storage);
  Intersection isect;
  isect.t = t;
  isect.u = 0.0f;
  isect.v = 0.0f;
  isect.prim = prim;
  isect.object = object;
  isect.type = kernel_object(object).primitive_type;
  shader_setup_from_ray(kg, sd, ray, &isect);

#  ifdef __DENOISING_FEATURES__
  if (write_denoising_depth) {
    /* As film_write_denoising_features_surface() with the splat's part of the path. */
    const Spectrum feature_throughput = INTEGRATOR_STATE(state, path, denoising_feature_throughput);
    film_write_pass_float(
        buffer + kernel_data.film.pass_denoising_depth,
        denoising_depth_compute(kg, state, sd, feature_throughput * weight, follow_reflections));
  }
  if (hit && write_specular_motion) {
    /* As film_write_denoising_features_surface(), which then writes none behind. shortcut: no
     * specular hit distance, which DLSS-RR ignores when it has the specular motion (the Hydra
     * delegate does not ask for it); write it here too if something does. */
    const float4 specular_motion = primitive_motion_vector_reflection(
        kg, INTEGRATOR_STATE(state, ray, P), INTEGRATOR_STATE(state, path, mis_origin_n), sd);
    film_write_pass_float(buffer + kernel_data.film.pass_denoising_specular_motion + 0,
                          specular_motion.x);
    film_write_pass_float(buffer + kernel_data.film.pass_denoising_specular_motion + 1,
                          specular_motion.y);
    INTEGRATOR_STATE_WRITE(state, path, flag) |= PATH_RAY_SPECULAR_MOTION_DONE;
  }
#  endif
#  ifdef __AO__
  if (hit && write_ao) {
    gsplat_peel_ao(kg, state, sd, make_float2(rand.y, rand.z));
  }
#  endif

  if (!write_data) {
    return;
  }
  if (INTEGRATOR_STATE(state, path, sample) == 0) {
    if (pass_flag & PASSMASK(DEPTH)) {
      film_overwrite_pass_float(buffer + kernel_data.film.pass_depth, camera_z_depth(kg, sd->P));
    }
    if (pass_flag & PASSMASK(OBJECT_ID)) {
      film_overwrite_pass_float(buffer + kernel_data.film.pass_object_id,
                                object_pass_id(kg, object));
    }
    if (pass_flag & PASSMASK(MATERIAL_ID)) {
      film_overwrite_pass_float(buffer + kernel_data.film.pass_material_id,
                                shader_pass_id(kg, sd));
    }
    if (pass_flag & PASSMASK(POSITION)) {
      film_overwrite_pass_float3(buffer + kernel_data.film.pass_position, sd->P);
    }
  }
  if (pass_flag & PASSMASK(NORMAL)) {
    /* The splat's normal facing the ray (surface_shader_average_normal() without a BSDF). */
    film_write_pass_float3(buffer + kernel_data.film.pass_normal, sd->N);
  }
  if (pass_flag & PASSMASK(ROUGHNESS)) {
    /* surface_shader_average_roughness() without a BSDF. */
    film_write_pass_float(buffer + kernel_data.film.pass_roughness, 1.0f);
  }
  if (pass_flag & PASSMASK(UV)) {
    film_write_pass_float3(buffer + kernel_data.film.pass_uv, primitive_uv(kg, sd));
  }
  if (pass_flag & PASSMASK(MOTION)) {
    film_write_pass_float4(buffer + kernel_data.film.pass_motion, primitive_motion_vector(kg, sd));
    film_write_pass_float(buffer + kernel_data.film.pass_motion_weight, 1.0f);
  }
#  ifdef __DENOISING_FEATURES__
  if (write_backward_motion) {
    film_write_pass_float3(buffer + kernel_data.film.pass_denoising_backward_motion,
                           primitive_motion_vector_backward_depth_delta(kg, sd));
  }
#  endif
  INTEGRATOR_STATE_WRITE(state, path, flag) |= PATH_RAY_SINGLE_PASS_DONE;
}

#  if !defined(__KERNEL_GPU__) && defined(__PASSES__)
/* Adjacent decoded prefix differences telescope within a group. Only decode at changes,
 * including changes to ungrouped objects and LPE-only tags. Keep signed channel differences. */
ccl_device_inline void gsplat_peel_write_group(KernelGlobals kg,
                                               ConstIntegratorState state,
                                               const int group,
                                               const Spectrum contribution,
                                               float *pixel)
{
  if (group != LIGHTGROUP_NONE && group < kernel_data.film.num_lightgroup_passes) {
    film_write_pass_spectrum(pixel + kernel_data.film.pass_lightgroup + 3 * group, contribution);
  }
  film_write_lpe_hit(kg, state, LPE_EVENT_O, group, contribution, pixel);
}
#  endif

/* Composite the depth-peeled Gaussian splats in front of t_end, front to back, in the sRGB encoded
 * space their radiance was optimized in ([3dgs2023] alpha-blends encoded colors, Karma XPU's
 * default depth peeling does the same). The emission is written to the film and the path
 * throughput is multiplied by the transmittance of the splats. Returns true when the splats are
 * opaque and the path ends there. */
ccl_device_inline bool integrator_intersect_gsplat_peel(KernelGlobals kg,
                                                        IntegratorState state,
                                                        const ccl_private Ray *ccl_restrict ray,
                                                        const uint visibility,
                                                        const float t_end,
                                                        ccl_global float *ccl_restrict
                                                            render_buffer)
{
  GSplatPeelBuffer buffer;
  buffer.last_t = ray->tmin;
  buffer.last_object = OBJECT_NONE;
  buffer.last_prim = PRIM_NONE;

  Ray peel_ray = *ray;
  peel_ray.tmax = t_end;

  float3 color = zero_float3();
  float transmittance = 1.0f;
  int first_object = OBJECT_NONE;
  int cached_object = OBJECT_NONE;
  float3 direction = zero_float3();
  /* Deep, Cryptomatte, mist and data passes of the splats on the camera chain, denoising depth,
   * motion and specular motion, AO. */
  const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);
  const bool write_passes = (((kernel_data.kernel_features & KERNEL_FEATURE_DEEP) ||
                              kernel_data.film.cryptomatte_passes ||
                              (kernel_data.film.pass_flag &
                               (GSPLAT_PEEL_DATA_PASSES | PASSMASK(MIST)))) &&
                             (path_flag & PATH_RAY_TRANSPARENT_BACKGROUND)) ||
                            ((path_flag & PATH_RAY_DENOISING_FEATURES) &&
                             (kernel_data.film.pass_denoising_depth != PASS_UNUSED ||
                              kernel_data.film.pass_denoising_backward_motion != PASS_UNUSED ||
                              (kernel_data.film.pass_denoising_specular_motion != PASS_UNUSED &&
                               (path_flag & PATH_RAY_REFLECT)))) ||
                            gsplat_peel_write_ao(kg, state);

#  if !defined(__KERNEL_GPU__) && defined(__PASSES__)
  const bool split_groups = kernel_data.film.pass_lightgroup != PASS_UNUSED &&
                            (kernel_data.film.light_pass_flag & PASS_ANY) &&
                            kernel_data.integrator.sample_clamp_direct == FLT_MAX &&
                            INTEGRATOR_STATE(state, path, bounce) == 0 &&
                            (INTEGRATOR_STATE(state, path, visibility) & PATH_RAY_VISIBILITY_CAMERA) &&
                            !(path_flag & (PATH_RAY_SHADOW_CATCHER_HIT |
                                           PATH_RAY_SHADOW_CATCHER_PASS | PATH_RAY_LPE_HOLDOUT));
  int group = LIGHTGROUP_NONE;
  Spectrum prefix = zero_spectrum();
  float *group_pixel = nullptr;
#  endif

  /* Depth span of the last full round. A round after a full one only traces to a multiple of it:
   * the query then meets fewer splats behind the ones it keeps. */
  float span = 0.0f;
  for (int round = 0; round < GSPLAT_PEEL_MAX_ROUNDS; round++) {
    buffer.num = 0;
    const float round_start = buffer.last_t;
    const float round_end = (span > 0.0f) ?
                                fminf(t_end, round_start + GSPLAT_PEEL_ROUND_SPAN * span) :
                                t_end;
    peel_ray.tmin = round_start;
    peel_ray.tmax = round_end;
    scene_intersect_gsplat_peel(kg, &peel_ray, visibility, &buffer);

    for (int i = 0; i < buffer.num; i++) {
      const int object = buffer.object[i];
      if (object != cached_object) {
#  if !defined(__KERNEL_GPU__) && defined(__PASSES__)
        if (split_groups) {
          const int next_group = object_lightgroup(kg, object);
          if (cached_object != OBJECT_NONE && next_group != group) {
            group_pixel = film_pass_pixel_render_buffer(kg, state, render_buffer);
            Spectrum end = INTEGRATOR_STATE(state, path, throughput) *
                           rgb_to_spectrum(gsplat_peel_decode(kg, color, 1.0f - transmittance));
            film_clamp_light(kg, &end, 0);
            gsplat_peel_write_group(kg, state, group, end - prefix, group_pixel);
            prefix = end;
          }
          group = next_group;
        }
#  endif
        /* Spherical harmonics are evaluated in the object space, like gsplat_radiance(). */
        Transform itfm;
        object_fetch_transform_motion_test(kg, object, ray->time, &itfm);
        direction = safe_normalize(transform_direction(&itfm, ray->D));
        cached_object = object;
        if (first_object == OBJECT_NONE) {
          first_object = object;
        }
      }
      const float3 c = max(gsplat_radiance_encoded(kg,
                                                   object,
                                                   buffer.prim[i],
                                                   kernel_object(object).primitive_type,
                                                   ray->time,
                                                   direction),
                           zero_float3());
      const float alpha = buffer.alpha[i];
      const float3 color_before = color;
      const float transmittance_before = transmittance;
      color += (transmittance * alpha) * c;
      transmittance *= 1.0f - alpha;
      if (write_passes) {
        integrator_intersect_gsplat_peel_passes(kg,
                                                state,
                                                ray,
                                                buffer.t[i],
                                                object,
                                                buffer.prim[i],
                                                transmittance_before,
                                                transmittance,
                                                color_before,
                                                color,
                                                render_buffer);
      }
      if (transmittance < GSPLAT_PEEL_TRANSMITTANCE_MIN) {
        break;
      }
    }

    if (transmittance < GSPLAT_PEEL_TRANSMITTANCE_MIN) {
      break;
    }
    if (buffer.num < GSPLAT_PEEL_SIZE) {
      if (!(round_end < t_end)) {
        break;
      }
      /* Every splat up to round_end is composited: go on behind it with a longer span. */
      span *= 4.0f;
      buffer.last_t = round_end;
      buffer.last_object = 0x7fffffff;
      buffer.last_prim = 0x7fffffff;
      continue;
    }
    span = buffer.t[buffer.num - 1] - round_start;
    buffer.last_t = buffer.t[buffer.num - 1];
    buffer.last_object = buffer.object[buffer.num - 1];
    buffer.last_prim = buffer.prim[buffer.num - 1];
  }

  if (first_object == OBJECT_NONE) {
    return false;
  }

  const float coverage = 1.0f - transmittance;
  if (coverage > 0.0f) {
    const float3 L = gsplat_peel_decode(kg, color, coverage);
#  if !defined(__KERNEL_GPU__) && defined(__PASSES__)
    if (group_pixel != nullptr) {
      /* As film_write_surface_emission, but the group and LPE writes belong to each run. */
      Spectrum total = INTEGRATOR_STATE(state, path, throughput) * L;
      film_clamp_light(kg, &total, 0);
      gsplat_peel_write_group(kg, state, group, total - prefix, group_pixel);
      film_write_combined_pass(kg,
                               INTEGRATOR_STATE(state, path, visibility),
                               path_flag,
                               INTEGRATOR_STATE(state, path, sample),
                               total,
                               group_pixel);
      if (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) {
        film_write_deep_light(
            kg, INTEGRATOR_STATE(state, path, deep_slot), path_flag, total, group_pixel);
      }
      film_write_emission_or_background_pass(
          kg, state, total, group_pixel, kernel_data.film.pass_emission, LIGHTGROUP_NONE);
    }
    else
#  endif
    {
      film_write_surface_emission(
          kg, state, L, 1.0f, render_buffer, object_lightgroup(kg, first_object));
    }
  }

  if (transmittance < GSPLAT_PEEL_TRANSMITTANCE_MIN) {
    return true;
  }
  INTEGRATOR_STATE_WRITE(state, path, throughput) *= transmittance;
#  ifdef __DENOISING_FEATURES__
  if (path_flag & PATH_RAY_DENOISING_FEATURES) {
    /* The splats take the rest of the denoising features with no albedo or normal, as their
     * stochastic hits do. */
    const Spectrum feature_throughput = INTEGRATOR_STATE(state, path, denoising_feature_throughput);
    INTEGRATOR_STATE_WRITE(state, path, denoising_feature_throughput) = feature_throughput *
                                                                        transmittance;
  }
#  endif
  return false;
}

#endif

CCL_NAMESPACE_END
