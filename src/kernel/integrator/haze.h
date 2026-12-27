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
 * sky already contains its air.
 *
 * Callers test `kernel_data.background.haze_table` and then call functions that are out of line,
 * so that the kernels hold no haze code or values for scenes without it. */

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
ccl_device_noinline Spectrum haze_transmittance(KernelGlobals kg,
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

/* The sky seen along D without the sun disc, below the horizon that at the horizon. `air_phase`
 * and `aerosol_phase` are constant along the ray, so the table has a part for each. */
ccl_device_inline float3 haze_sky(KernelGlobals kg,
                                  const float3 D,
                                  const float up,
                                  const float air_phase,
                                  const float aerosol_phase)
{
  /* Cosine of the azimuth from the sun. */
  const float u = clamp(dot(D, make_float3(kernel_data.background.haze_sun_azimuth)) *
                            inversesqrtf(max(1.0f - sqr(up), 1e-6f)),
                        -1.0f,
                        1.0f);
  const float part[3] = {1.0f, air_phase, aerosol_phase};
  const float power[3] = {1.0f, u, sqr(u)};

  const float y = sqrtf(saturatef(up)) * (HAZE_SKY_ROWS - 1);
  const int row = min(int(y), HAZE_SKY_ROWS - 2);
  int offset = kernel_data.background.haze_table - 1 + row * HAZE_SKY_ROW_SIZE;
  float3 sky = zero_float3();
  for (int i = 0; i < 2; i++) {
    const float row_weight = (i == 0) ? 1.0f - (y - row) : y - row;
    for (int j = 0; j < 9; j++, offset += 3) {
      sky += make_float3(kernel_data_fetch(lookup_table, offset),
                         kernel_data_fetch(lookup_table, offset + 1),
                         kernel_data_fetch(lookup_table, offset + 2)) *
             (row_weight * part[j / 3] * power[j % 3]);
    }
  }
  /* The sky texture has no negative colors either. */
  return max(sky, zero_float3());
}

/* The light that the air of a segment scatters, in the color `source` close by and that of the
 * sky far away: a ray to space ends with the sky. `space` is the optical depth of that ray. */
ccl_device_inline float3 haze_scatter(const float3 source,
                                      const float3 sky,
                                      const float3 depth,
                                      const float3 space,
                                      const float3 transmittance)
{
  const float3 near_light = source * make_float3(haze_scatter_fraction(depth.x, transmittance.x),
                                                 haze_scatter_fraction(depth.y, transmittance.y),
                                                 haze_scatter_fraction(depth.z, transmittance.z));
  const float3 way = min((one_float3() - transmittance) /
                             max(one_float3() - exp(-space), make_float3(1e-5f)),
                         one_float3());
  const float3 weight = sqr(sqr(way));
  return max(near_light, zero_float3()) * (one_float3() - weight) + way * sky * weight;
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

  const float up = dot(D, make_float3(kernel_data.background.haze_up));
  const float3 sky = haze_sky(kg, D, up, air_phase, aerosol_phase);

  /* The rest of the ray to space, endless for level rays. */
  const float height = max(dot(P, make_float3(kernel_data.background.haze_up)) *
                               kernel_data.background.haze_up.w,
                           kernel_data.background.haze_sun.w);
  const float3 space = haze_optical_depth(
      kg,
      make_float2(expf(-height / HAZE_AIR_SCALE_HEIGHT) * HAZE_AIR_SCALE_HEIGHT,
                  expf(-height / HAZE_AEROSOL_SCALE_HEIGHT) * HAZE_AEROSOL_SCALE_HEIGHT) /
          max(up, 1e-6f));

  float3 L = haze_scatter(source, sky, depth, space, T);

  /* Denser than the air of the sky: mix towards the sky, so nothing gets brighter than the sky
   * behind it by haze, but keep at least the light of the sky's own air. */
  const float density = kernel_data.background.haze_air_extinction.w;
  if (density < 1.0f) {
    const float3 depth_sky = depth * density;
    const float3 L_sky = haze_scatter(
        source * density, sky, depth_sky, space * density, exp(-depth_sky));
    L = min(L, max((one_float3() - T) * sky, L_sky));
  }

  *light = rgb_to_spectrum(min(L, sky));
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

/* The haze over the segment that ends at a scattering of a volume, where the path throughput
 * already includes the volume. */
ccl_device_noinline void haze_volume_scatter(KernelGlobals kg,
                                             IntegratorState state,
                                             const float3 P,
                                             const float3 D,
                                             const float t,
                                             ccl_global float *ccl_restrict render_buffer)
{
  Spectrum transmittance;
  Spectrum light;
  haze_eval(kg, P, D, t, &transmittance, &light);
  haze_write_light(kg, state, INTEGRATOR_STATE(state, path, throughput), light, render_buffer);
  INTEGRATOR_STATE_WRITE(state, path, throughput) *= transmittance;
}

/* The light sample of a shadow path through the haze, at the end of the shadow path. */
ccl_device_noinline void haze_shadow_path(KernelGlobals kg, IntegratorShadowState state)
{
  if (INTEGRATOR_STATE(state, shadow_path, flag) & PATH_RAY_SHADOW_FOR_AO) {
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
