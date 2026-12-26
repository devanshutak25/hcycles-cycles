/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/globals.h"

#include "kernel/film/light_passes.h"

#include "kernel/integrator/state.h"

#include "kernel/util/colorspace.h"

CCL_NAMESPACE_BEGIN

/* Distance haze: the air between two events of a path, in closed form, from the coefficients of
 * the world's multiple scattering Sky Texture (Background::device_update_haze).
 *
 * It applies where a path scatters, over the full distance from the previous scattering
 * (ray.P: transparent surfaces and volume boundaries only move ray.tmin). A transparent share of
 * a surface gets none, what is behind it brings its own. Rays that leave the scene get none: the
 * sky already contains its air. */

/* Scale heights of the densities, in km. */
#define HAZE_AIR_SCALE_HEIGHT 9.0f
#define HAZE_AEROSOL_SCALE_HEIGHT 0.73f

/* Mean of exp(-h / scale_height) over a segment, constant below the ground. */
ccl_device_inline float haze_mean_density(const float start,
                                          const float end,
                                          const float ground,
                                          const float scale_height)
{
  const float a = max(start, ground);
  const float b = max(end, ground);
  const float k = (b - a) / scale_height;
  float density;
  if (fabsf(k) < 0.5f) {
    /* Series around the middle, the difference below loses its precision. */
    density = expf(-0.5f * (a + b) / scale_height) *
              (1.0f + sqr(k) * (1.0f / 24.0f) * (1.0f + sqr(k) * (1.0f / 80.0f)));
  }
  else {
    density = (expf(-a / scale_height) - expf(-b / scale_height)) / k;
  }
  if ((start < ground) != (end < ground)) {
    density = mix(expf(-ground / scale_height), density, (b - a) / (end - start));
  }
  return density;
}

/* Kilometers of air (x) and aerosols (y) at the density of height 0. */
ccl_device_inline float2 haze_path_length(KernelGlobals kg,
                                          const float3 P,
                                          const float3 D,
                                          const float t)
{
  const float3 up = make_float3(kernel_data.background.haze_up);
  const float scale = kernel_data.background.haze_up.w;
  const float ground = kernel_data.background.haze_sun.w;
  const float start = dot(P, up) * scale;
  const float end = start + dot(D, up) * t * scale;
  return make_float2(haze_mean_density(start, end, ground, HAZE_AIR_SCALE_HEIGHT),
                     haze_mean_density(start, end, ground, HAZE_AEROSOL_SCALE_HEIGHT)) *
         (t * scale);
}

ccl_device_inline float3 haze_optical_depth(KernelGlobals kg, const float2 length)
{
  return make_float3(kernel_data.background.haze_air_extinction) * length.x +
         make_float3(kernel_data.background.haze_aerosol_extinction) * length.y;
}

/* Transmittance to a light at a finite distance. */
ccl_device_inline Spectrum haze_transmittance(KernelGlobals kg,
                                              const float3 P,
                                              const float3 D,
                                              const float t)
{
  return rgb_to_spectrum(exp(-haze_optical_depth(kg, haze_path_length(kg, P, D, t))));
}

/* (1 - exp(-x)) / x */
ccl_device_inline float haze_scatter_fraction(const float x, const float transmittance)
{
  return (x < 0.02f) ? 1.0f - x * (0.5f - x * (1.0f / 6.0f)) : (1.0f - transmittance) / x;
}

/* Transmittance of the segment and the light its air scatters towards P. */
ccl_device void haze_eval(KernelGlobals kg,
                          const float3 P,
                          const float3 D,
                          const float t,
                          ccl_private Spectrum *transmittance,
                          ccl_private Spectrum *light)
{
  const float2 length = haze_path_length(kg, P, D, t);
  const float3 depth = haze_optical_depth(kg, length);
  const float3 T = exp(-depth);
  const float3 alpha = one_float3() - T;

  /* Phase functions of the sky: Rayleigh, and Henyey-Greenstein with an anisotropy of 0.8. */
  const float cos_theta = dot(D, make_float3(kernel_data.background.haze_sun));
  const float air_phase = (3.0f / 16.0f) * M_1_PI_F * (1.0f + sqr(cos_theta));
  const float den = 1.64f - 1.6f * cos_theta;
  const float aerosol_phase = M_1_4PI_F * 0.36f / (den * sqrtf(den));

  /* Single scattering with the sun and sky of height 0. */
  const float3 source = (make_float3(kernel_data.background.haze_air_sky) +
                         make_float3(kernel_data.background.haze_air_sun) * air_phase) *
                            length.x +
                        (make_float3(kernel_data.background.haze_aerosol_sky) +
                         make_float3(kernel_data.background.haze_aerosol_sun) * aerosol_phase) *
                            length.y;
  const float3 near_light = source * make_float3(haze_scatter_fraction(depth.x, T.x),
                                                 haze_scatter_fraction(depth.y, T.y),
                                                 haze_scatter_fraction(depth.z, T.z));

  /* What is too far to see through the haze has the color of the sky at the horizon, which also
   * holds the changes of sun and density along the ray. */
  const float up = dot(D, make_float3(kernel_data.background.haze_up));
  const float u = clamp(dot(D, make_float3(kernel_data.background.haze_sun_azimuth)) *
                            inversesqrtf(max(1.0f - sqr(up), 1e-6f)),
                        -1.0f,
                        1.0f);
  const float3 horizon_sky = make_float3(kernel_data.background.haze_horizon_sky_0) +
                             (make_float3(kernel_data.background.haze_horizon_sky_1) +
                              make_float3(kernel_data.background.haze_horizon_sky_2) * u) *
                                 u;
  const float3 horizon_air = make_float3(kernel_data.background.haze_horizon_air_0) +
                             (make_float3(kernel_data.background.haze_horizon_air_1) +
                              make_float3(kernel_data.background.haze_horizon_air_2) * u) *
                                 u;
  const float3 horizon_aerosol = make_float3(kernel_data.background.haze_horizon_aerosol_0) +
                                 (make_float3(kernel_data.background.haze_horizon_aerosol_1) +
                                  make_float3(kernel_data.background.haze_horizon_aerosol_2) * u) *
                                     u;
  const float3 far_light = alpha * (horizon_sky + horizon_air * air_phase +
                                    horizon_aerosol * aerosol_phase);

  /* The sky texture has no negative colors either. */
  const float3 weight = sqr(sqr(alpha));
  *light = rgb_to_spectrum(max(near_light, zero_float3()) * (one_float3() - weight) +
                           max(far_light, zero_float3()) * weight);
  *transmittance = rgb_to_spectrum(T);
}

/* Adds the light of the haze to the passes, in the light group of the world, but not to the
 * denoising albedo, which shows the surfaces without haze. `weight` includes the path
 * throughput. */
ccl_device_inline void haze_write_light(KernelGlobals kg,
                                        ConstIntegratorState state,
                                        const Spectrum weight,
                                        const Spectrum light,
                                        ccl_global float *ccl_restrict render_buffer)
{
  film_write_volume_emission(
      kg, state, weight * light, render_buffer, kernel_data.background.lightgroup, false);
}

/* The light sample of a shadow path through the haze, at the end of the shadow path. */
ccl_device_inline void haze_shadow_path(KernelGlobals kg, IntegratorShadowState state)
{
  if (!kernel_data.background.use_haze ||
      (INTEGRATOR_STATE(state, shadow_path, flag) & PATH_RAY_SHADOW_FOR_AO))
  {
    return;
  }
  const float t = INTEGRATOR_STATE(state, shadow_ray, tmax);
  if (t == FLT_MAX) {
    /* The sun and the sky contain their air. */
    return;
  }
  const Spectrum transmittance = haze_transmittance(
      kg, INTEGRATOR_STATE(state, shadow_ray, P), INTEGRATOR_STATE(state, shadow_ray, D), t);
  INTEGRATOR_STATE_WRITE(state, shadow_path, throughput) *= transmittance;
  if (kernel_data.kernel_features & KERNEL_FEATURE_SHADOW_COLOR) {
    INTEGRATOR_STATE_WRITE(state, shadow_path, shadow_color_throughput) *= transmittance;
  }
  if (kernel_data.kernel_features & KERNEL_FEATURE_LPE_UNOCCLUDED) {
    INTEGRATOR_STATE_WRITE(state, shadow_path, unshadowed_throughput) *= transmittance;
  }
}

CCL_NAMESPACE_END
