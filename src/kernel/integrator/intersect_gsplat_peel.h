/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/bvh/bvh.h"

#include "kernel/camera/camera.h"

#include "kernel/film/cryptomatte_passes.h"
#include "kernel/film/light_passes.h"

#include "kernel/geom/gsplat.h"
#include "kernel/geom/gsplat_peel.h"
#include "kernel/geom/object.h"

#include "kernel/util/colorspace.h"

CCL_NAMESPACE_BEGIN

#if defined(__POINTCLOUD__) && defined(__GSPLATS__)

/* Peel queries per ray segment: up to 1024 splats on the GPU, 4096 on the CPU. */
#  define GSPLAT_PEEL_MAX_ROUNDS 64
/* Transmittance at which the composite stops, as in [3dgs2023]. */
#  define GSPLAT_PEEL_TRANSMITTANCE_MIN 1e-4f
/* First-hit data passes peeled splats write (film_write_data_passes), as Karma XPU's peeling. */
#  define GSPLAT_PEEL_DATA_PASSES     (PASSMASK(DEPTH) | PASSMASK(OBJECT_ID) | PASSMASK(MATERIAL_ID) | PASSMASK(POSITION) |      PASSMASK(NORMAL))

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

/* Passes of one peeled splat on the camera chain, which stochastic splats get from their hit:
 * a deep sample, Cryptomatte and the first-hit data passes. Its coverage is the transmittance it takes (all that is left
 * when the composite stops there), its light the change of the decoded composite it makes, so
 * the deep samples add up to the composite and every front part of them is the composite of
 * the splats in it. Not inlined: only with these passes, and kept out of the registers of the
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
  const float coverage = average(throughput) *
                         (transmittance_before - ((transmittance_after <
                                                   GSPLAT_PEEL_TRANSMITTANCE_MIN) ?
                                                      0.0f :
                                                      transmittance_after));
  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);

  if ((kernel_data.kernel_features & KERNEL_FEATURE_DEEP) &&
      INTEGRATOR_STATE(state, path, bounce) == 0 && !(path_flag & PATH_RAY_LPE_HOLDOUT))
  {
    const int slot = film_write_deep_hit(kg,
                                         buffer,
                                         object,
                                         object_cryptomatte_id(kg, object),
                                         camera_z_depth(kg, ray->P + ray->D * t),
                                         coverage);
    /* shortcut: not clamped per splat (film_clamp_light clamps the composite of the ray), so a
     * clamped direct light makes the deep samples brighter than the beauty. */
    const float3 L = gsplat_peel_decode(kg, color_after, 1.0f - transmittance_after) -
                     gsplat_peel_decode(kg, color_before, 1.0f - transmittance_before);
    film_write_deep_light(kg, slot, path_flag, throughput * rgb_to_spectrum(L), buffer);
  }

  if (kernel_data.film.cryptomatte_passes && (path_flag & PATH_RAY_TRANSPARENT_BACKGROUND) &&
      !(path_flag & (PATH_RAY_SHADOW_CATCHER_PASS | PATH_RAY_LPE_HOLDOUT)) && coverage > 0.0f)
  {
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

  /* The data passes of the splat that makes the composite reach the alpha threshold, as of the
   * first transparent surface that does (film_write_data_passes): the surfaces behind write none.
   * shortcut: depth, ids, position and normal only (not roughness, UV, motion, denoising
   * features), add them when asked for. */
  const int pass_flag = kernel_data.film.pass_flag;
  if ((pass_flag & GSPLAT_PEEL_DATA_PASSES) && (path_flag & PATH_RAY_TRANSPARENT_BACKGROUND) &&
      !(path_flag & (PATH_RAY_SHADOW_CATCHER_PASS | PATH_RAY_SINGLE_PASS_DONE |
                     PATH_RAY_LPE_HOLDOUT)) &&
      (1.0f - transmittance_after >= kernel_data.film.pass_alpha_threshold ||
       transmittance_after < GSPLAT_PEEL_TRANSMITTANCE_MIN))
  {
    const float3 P = ray->P + ray->D * t;
    if (INTEGRATOR_STATE(state, path, sample) == 0) {
      if (pass_flag & PASSMASK(DEPTH)) {
        film_overwrite_pass_float(buffer + kernel_data.film.pass_depth, camera_z_depth(kg, P));
      }
      if (pass_flag & PASSMASK(OBJECT_ID)) {
        film_overwrite_pass_float(buffer + kernel_data.film.pass_object_id,
                                  object_pass_id(kg, object));
      }
      if (pass_flag & PASSMASK(MATERIAL_ID)) {
        const int shader = kernel_data_fetch(points_shader, prim);
        film_overwrite_pass_float(buffer + kernel_data.film.pass_material_id,
                                  kernel_data_fetch(shaders, (shader & SHADER_MASK)).pass_id);
      }
      if (pass_flag & PASSMASK(POSITION)) {
        film_overwrite_pass_float3(buffer + kernel_data.film.pass_position, P);
      }
    }
    if (pass_flag & PASSMASK(NORMAL)) {
      /* The splat's normal in world space facing the ray, as shader_setup_from_ray() makes it. */
      Transform itfm;
      object_fetch_transform_motion_test(kg, object, ray->time, &itfm);
      float3 N = safe_normalize(transform_direction_transposed(
          &itfm,
          gsplat_normal(kg, object, prim, ray->time, kernel_object(object).primitive_type)));
      if (dot(N, ray->D) > 0.0f) {
        N = -N;
      }
      film_write_pass_float3(buffer + kernel_data.film.pass_normal, N);
    }
    INTEGRATOR_STATE_WRITE(state, path, flag) |= PATH_RAY_SINGLE_PASS_DONE;
  }
}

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
  /* Deep, Cryptomatte and data passes of the splats on the camera chain. */
  const bool write_passes = ((kernel_data.kernel_features & KERNEL_FEATURE_DEEP) ||
                             kernel_data.film.cryptomatte_passes ||
                             (kernel_data.film.pass_flag & GSPLAT_PEEL_DATA_PASSES)) &&
                            (INTEGRATOR_STATE(state, path, flag) &
                             PATH_RAY_TRANSPARENT_BACKGROUND);

  for (int round = 0; round < GSPLAT_PEEL_MAX_ROUNDS; round++) {
    buffer.num = 0;
    peel_ray.tmin = buffer.last_t;
    scene_intersect_gsplat_peel(kg, &peel_ray, visibility, &buffer);

    for (int i = 0; i < buffer.num; i++) {
      const int object = buffer.object[i];
      if (object != cached_object) {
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

    if (transmittance < GSPLAT_PEEL_TRANSMITTANCE_MIN || buffer.num < GSPLAT_PEEL_SIZE) {
      break;
    }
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
    /* shortcut: the light group of the nearest splat object for all splats of the ray. */
    film_write_surface_emission(
        kg, state, L, 1.0f, render_buffer, object_lightgroup(kg, first_object));
  }

  if (transmittance < GSPLAT_PEEL_TRANSMITTANCE_MIN) {
    return true;
  }
  INTEGRATOR_STATE_WRITE(state, path, throughput) *= transmittance;
  return false;
}

#endif

CCL_NAMESPACE_END
