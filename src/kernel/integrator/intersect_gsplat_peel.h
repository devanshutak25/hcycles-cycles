/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/bvh/bvh.h"

#include "kernel/film/light_passes.h"

#include "kernel/geom/gsplat.h"
#include "kernel/geom/gsplat_peel.h"
#include "kernel/geom/object.h"

#include "kernel/util/colorspace.h"

CCL_NAMESPACE_BEGIN

#if defined(__POINTCLOUD__) && defined(__GSPLATS__)

/* Peel queries per ray segment: with GSPLAT_PEEL_SIZE splats each, up to 1024 splats. */
#  define GSPLAT_PEEL_MAX_ROUNDS 64
/* Transmittance at which the composite stops, as in [3dgs2023]. */
#  define GSPLAT_PEEL_TRANSMITTANCE_MIN 1e-4f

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
      color += (transmittance * alpha) * c;
      transmittance *= 1.0f - alpha;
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

  /* Decode the unpremultiplied color, so a lone splat of opacity a and color c is a * c in linear
   * light, as with the stochastic splats and Karma. */
  const float coverage = 1.0f - transmittance;
  if (coverage > 0.0f) {
    const float3 L = rec709_to_rgb(kg, color_srgb_to_linear_v3(color / coverage)) * coverage;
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
