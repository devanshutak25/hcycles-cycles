/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/globals.h"

#include "kernel/geom/object.h"

#include "kernel/light/common.h"

#include "util/defines.h"
#include "util/math_intersect.h"

CCL_NAMESPACE_BEGIN

/* Sample the visible cone in sphere space. Mapping a unit direction d through M and
 * renormalizing changes solid angle by |det M| / |M d|^3. The reverse MIS evaluation
 * uses |M d| = 1 / |M^-1 D| for the corresponding world direction D. */
ccl_device_inline float ellipsoid_light_pdf(KernelGlobals kg,
                                            const ccl_global KernelLight *klight,
                                            const float3 P,
                                            const float3 D)
{
  const Transform itfm = lamp_get_inverse_transform(kg, klight);
  const float d_sq = len_squared(transform_direction(&itfm, P - klight->co));
  const float r_sq = sqr(klight->spot.local_radius);
  const float pdf = d_sq > r_sq ? M_1_2PI_F / sin_sqr_to_one_minus_cos(r_sq / d_sq) :
                                 M_1_2PI_F * 0.5f;
  const float scale = len(transform_direction(&itfm, D));
  return pdf / (klight->spot.abs_det * scale * scale * scale);
}

ccl_device_inline bool ellipsoid_light_sample(KernelGlobals kg,
                                              const ccl_global KernelLight *klight,
                                              const float2 rand,
                                              const float3 P,
                                              ccl_private LightSample *ls)
{
  const Transform itfm = lamp_get_inverse_transform(kg, klight);
  const Transform tfm = object_fetch_transform(kg, klight->object_id, OBJECT_TRANSFORM);
  const float3 p = transform_direction(&itfm, P - klight->co);
  const float d_sq = len_squared(p);
  const float r_sq = sqr(klight->spot.local_radius);
  float3 d;
  if (d_sq > r_sq) {
    float unused;
    d = sample_uniform_cone(
        -normalize(p), sin_sqr_to_one_minus_cos(r_sq / d_sq), rand, &unused, &ls->pdf);
  }
  else {
    d = sample_uniform_sphere(rand);
    ls->pdf = M_1_2PI_F * 0.5f;
  }
  const float closest = -dot(p, d);
  const float half_chord = safe_sqrtf(r_sq - len_squared(p + d * closest));
  const float t = closest + (d_sq > r_sq ? -half_chord : half_chord);
  if (!(t > 0.0f)) {
    return false;
  }
  float scale;
  ls->D = safe_normalize_len(transform_direction(&tfm, d), &scale);
  ls->t = t * scale;
  ls->P = P + ls->D * ls->t;
  ls->Ng = safe_normalize(transform_direction_transposed(&itfm, p + d * t));
  ls->pdf *= (scale * scale * scale) / klight->spot.abs_det;
  ls->eval_fac = klight->spot.eval_fac;
  return true;
}

ccl_device_inline bool point_light_sample(KernelGlobals kg,
                                          const ccl_global KernelLight *klight,
                                          const float2 rand,
                                          const float3 P,
                                          const float3 N,
                                          const int runtime_flags,
                                          ccl_private LightSample *ls)
{
  if (klight->spot.local_radius > 0.0f) {
    return ellipsoid_light_sample(kg, klight, rand, P, ls);
  }
  const float r_sq = sqr(klight->spot.radius);

  float3 lightN = P - klight->co;
  const float d_sq = len_squared(lightN);
  const float d = sqrtf(d_sq);
  lightN /= d;

  ls->eval_fac = klight->spot.eval_fac;

  if (klight->spot.is_sphere) {
    /* Spherical light geometry. */
    float cos_theta;
    if (d_sq > r_sq) {
      /* Outside sphere. */
      const float one_minus_cos = sin_sqr_to_one_minus_cos(r_sq / d_sq);
      ls->D = sample_uniform_cone(-lightN, one_minus_cos, rand, &cos_theta, &ls->pdf);
    }
    else {
      /* Inside sphere. */
      const bool has_transmission = (runtime_flags & SR_BSDF_HAS_TRANSMISSION);
      if (has_transmission) {
        ls->D = sample_uniform_sphere(rand);
        ls->pdf = M_1_2PI_F * 0.5f;
      }
      else {
        sample_cos_hemisphere(N, rand, &ls->D, &ls->pdf);
      }
      cos_theta = -dot(ls->D, lightN);
    }

    /* Law of cosines. */
    ls->t = d * cos_theta -
            copysignf(safe_sqrtf(r_sq - d_sq + d_sq * sqr(cos_theta)), d_sq - r_sq);

    /* Remap sampled point onto the sphere to prevent precision issues with small radius. */
    ls->P = P + ls->D * ls->t;
    ls->Ng = normalize(ls->P - klight->co);
    ls->P = ls->Ng * klight->spot.radius + klight->co;
  }
  else {
    /* Point light with ad-hoc radius based on oriented disk. */
    ls->P = klight->co;
    if (r_sq > 0.0f) {
      ls->P += disk_light_sample(lightN, rand) * klight->spot.radius;
    }

    ls->D = safe_normalize_len(ls->P - P, &ls->t);
    ls->Ng = -ls->D;

    /* PDF. */
    const float invarea = (r_sq > 0.0f) ? 1.0f / (r_sq * M_PI_F) : 1.0f;
    ls->pdf = invarea * light_pdf_area_to_solid_angle(lightN, -ls->D, ls->t);
  }

  return true;
}

ccl_device_forceinline float sphere_light_pdf(
    const float d_sq, const float r_sq, const float3 N, const float3 D, const uint32_t path_flag)
{
  if (d_sq > r_sq) {
    return M_1_2PI_F / sin_sqr_to_one_minus_cos(r_sq / d_sq);
  }

  const bool has_transmission = (path_flag & PATH_RAY_MIS_HAD_TRANSMISSION);
  return has_transmission ? M_1_2PI_F * 0.5f : pdf_cos_hemisphere(N, D);
}

ccl_device_forceinline float2 point_light_uv(KernelGlobals kg,
                                             const ccl_global KernelLight *klight,
                                             const float3 Ng)
{
  /* Texture coordinates. */
  const Transform itfm = lamp_get_inverse_transform(kg, klight);
  const float2 uv = map_to_sphere(transform_direction(&itfm, Ng));
  /* NOTE: Return barycentric coordinates in the same notation as Embree and OptiX. */
  return make_float2(uv.y, 1.0f - uv.x - uv.y);
}

ccl_device_forceinline void point_light_mnee_sample_update(const ccl_global KernelLight *klight,
                                                           ccl_private LightSample *ls,
                                                           const float3 P,
                                                           const float3 N,
                                                           const uint32_t path_flag)
{
  ls->D = safe_normalize_len(ls->P - P, &ls->t);

  const float radius = klight->spot.radius;

  if (klight->spot.is_sphere) {
    const float d_sq = len_squared(P - klight->co);
    const float r_sq = sqr(radius);
    const float t_sq = sqr(ls->t);

    /* NOTE : preserve pdf in area measure. */
    const float jacobian_solid_angle_to_area = 0.5f * fabsf(d_sq - r_sq - t_sq) /
                                               (radius * ls->t * t_sq);
    ls->pdf = sphere_light_pdf(d_sq, r_sq, N, ls->D, path_flag) * jacobian_solid_angle_to_area;

    ls->Ng = normalize(ls->P - klight->co);
  }
  else {
    /* NOTE : preserve pdf in area measure. */
    ls->pdf = ls->eval_fac * 4.0f * M_PI_F;

    ls->Ng = -ls->D;
  }
}

ccl_device_inline bool point_light_intersect(KernelGlobals kg,
                                             const ccl_global KernelLight *klight,
                                             const ccl_private Ray *ccl_restrict ray,
                                             ccl_private float *t)
{
  const float radius = klight->spot.radius;
  if (radius == 0.0f) {
    return false;
  }

  if (klight->spot.local_radius > 0.0f) {
    const Transform itfm = lamp_get_inverse_transform(kg, klight);
    const float3 p = transform_direction(&itfm, ray->P - klight->co);
    float scale;
    const float3 d = safe_normalize_len(transform_direction(&itfm, ray->D), &scale);
    float3 hit;
    float local_t;
    if (!ray_sphere_intersect(
            p, d, 0.0f, FLT_MAX, zero_float3(), klight->spot.local_radius, &hit, &local_t))
    {
      return false;
    }
    *t = local_t / scale;
    return *t > ray->tmin && *t < ray->tmax;
  }

  if (klight->spot.is_sphere) {
    float3 P;
    return ray_sphere_intersect(ray->P, ray->D, ray->tmin, ray->tmax, klight->co, radius, &P, t);
  }

  float3 P;
  const float3 diskN = normalize(ray->P - klight->co);
  return ray_disk_intersect(
      ray->P, ray->D, ray->tmin, ray->tmax, klight->co, diskN, radius, &P, t);
}

ccl_device_inline LightEval
point_light_eval_from_intersection(KernelGlobals kg,
                                   const ccl_global KernelLight *klight,
                                   const float3 ray_P,
                                   const float3 ray_D,
                                   const float t,
                                   const float3 N,
                                   const uint32_t path_flag)
{
  const float r_sq = sqr(klight->spot.radius);

  LightEval light_eval = {klight->spot.eval_fac, 0.0f};

  if (klight->spot.local_radius > 0.0f) {
    light_eval.pdf = ellipsoid_light_pdf(kg, klight, ray_P, ray_D);
    return light_eval;
  }

  if (klight->spot.is_sphere) {
    const float d_sq = len_squared(ray_P - klight->co);
    light_eval.pdf = sphere_light_pdf(d_sq, r_sq, N, ray_D, path_flag);
  }
  else {
    if (t != FLT_MAX) {
      const float3 lightN = normalize(ray_P - klight->co);
      const float invarea = (r_sq > 0.0f) ? 1.0f / (r_sq * M_PI_F) : 1.0f;
      light_eval.pdf = invarea * light_pdf_area_to_solid_angle(lightN, -ray_D, t);
    }
  }

  return light_eval;
}

template<bool in_volume_segment>
ccl_device_forceinline bool point_light_tree_parameters(const ccl_global KernelLight *klight,
                                                        const float3 centroid,
                                                        const float3 P,
                                                        ccl_private float &cos_theta_u,
                                                        ccl_private float2 &distance,
                                                        ccl_private float3 &point_to_centroid)
{
  float min_distance;
  point_to_centroid = safe_normalize_len(centroid - P, &min_distance);
  distance = min_distance * one_float2();

  if (in_volume_segment) {
    cos_theta_u = 1.0f; /* Any value in [-1, 1], irrelevant since theta = 0 */
    return true;
  }

  const float radius = klight->spot.radius;

  if (klight->spot.is_sphere) {
    if (min_distance > radius) {
      /* Equivalent to a disk light with the same angular span. */
      cos_theta_u = cos_from_sin(radius / min_distance);
      distance.x = min_distance / cos_theta_u;
    }
    else {
      /* Similar to background light. */
      cos_theta_u = -1.0f;
      /* HACK: pack radiance scaling in the distance. */
      distance = one_float2() * radius / M_SQRT2_F;
    }
  }
  else {
    const float hypotenuse = sqrtf(sqr(radius) + sqr(min_distance));
    cos_theta_u = min_distance / hypotenuse;

    distance.x = hypotenuse;
  }

  return true;
}

CCL_NAMESPACE_END
