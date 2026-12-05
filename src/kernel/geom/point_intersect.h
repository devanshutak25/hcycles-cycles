/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/globals.h"
#include "kernel/types.h"

#include "kernel/geom/gsplat.h"
#include "kernel/geom/motion_point.h"
#include "kernel/geom/object.h"
#include "kernel/geom/point_lifetime.h"

CCL_NAMESPACE_BEGIN

/* Point primitive intersection functions. */

#ifdef __POINTCLOUD__

template<bool use_backface_culling = true>
ccl_device_forceinline bool point_intersect_test(const float4 point,
                                                 const float3 ray_P,
                                                 const float3 ray_D,
                                                 const float ray_tmin,
                                                 const float ray_tmax,
                                                 ccl_private float *t)
{
  const float3 center = make_float3(point);
  const float radius = point.w;

  const float rd2 = 1.0f / dot(ray_D, ray_D);

  const float3 c0 = center - ray_P;
  const float projC0 = dot(c0, ray_D) * rd2;
  const float3 perp = c0 - projC0 * ray_D;
  const float l2 = dot(perp, perp);
  const float r2 = radius * radius;
  if (!(l2 <= r2)) {
    return false;
  }

  const float td = sqrt((r2 - l2) * rd2);
  const float t_front = projC0 - td;
  const bool valid_front = (ray_tmin <= t_front) & (t_front <= ray_tmax);

  if constexpr (use_backface_culling == false) {
    const float t_back = projC0 + td;
    const bool valid_back = (ray_tmin <= t_back) & (t_back <= ray_tmax);

    /* check if there is a first hit */
    const bool valid_first = valid_front | valid_back;
    if (!valid_first) {
      return false;
    }

    *t = (valid_front) ? t_front : t_back;
    return true;
  }

  if (!valid_front) {
    return false;
  }
  *t = t_front;
  return true;
}

/* Two-sided disc through the point center with normal `N` (any length), radius `point.w`. */
ccl_device_forceinline bool point_intersect_disc_test(const float4 point,
                                                      const float3 N,
                                                      const float3 ray_P,
                                                      const float3 ray_D,
                                                      const float ray_tmin,
                                                      const float ray_tmax,
                                                      ccl_private float *t)
{
  const float3 center = make_float3(point);
  const float DN = dot(ray_D, N);
  if (DN == 0.0f) {
    return false;
  }
  const float t_plane = dot(center - ray_P, N) / DN;
  if (!((ray_tmin <= t_plane) & (t_plane <= ray_tmax))) {
    return false;
  }
  const float3 d = ray_P + t_plane * ray_D - center;
  if (!(dot(d, d) <= point.w * point.w)) {
    return false;
  }
  *t = t_plane;
  return true;
}

/* PointShapeType of a point object. Embree on oneAPI GPUs builds spheres (BVHEmbree::add_points). */
ccl_device_inline int point_shape(KernelGlobals kg, const int object)
{
#  ifdef __KERNEL_ONEAPI__
  return POINT_SPHERE;
#  else
  return kernel_object(object).point.shape;
#  endif
}

/* Object space vertex normal of an oriented disc. */
ccl_device_inline float3 point_disc_normal(KernelGlobals kg, const int object, const int prim)
{
  return kernel_data_fetch(attributes_float3, kernel_object(object).point.normal_offset + prim);
}

ccl_device_forceinline bool point_intersect(KernelGlobals kg,
                                            ccl_private Intersection *isect,
                                            const float3 ray_P,
                                            const float3 ray_D,
                                            const float ray_tmin,
                                            const float ray_tmax,
                                            const int object,
                                            const int prim,
                                            const float time,
                                            const int type)
{
  if (!point_is_alive(kg, object, prim, time)) {
    return false;
  }
  const int position_offset = kernel_object(object).position_offset;
  const float4 point = (type & PRIMITIVE_MOTION) ?
                           motion_point(kg, object, prim, time) :
                           kernel_data_fetch(points, position_offset + prim);

  const int shape = point_shape(kg, object);
  if (shape == POINT_SPHERE) {
    if (!point_intersect_test(point, ray_P, ray_D, ray_tmin, ray_tmax, &isect->t)) {
      return false;
    }
  }
  else {
    /* A disc facing the ray: its plane's normal is the ray direction. */
    const float3 N = (shape == POINT_DISC_ORIENTED) ? point_disc_normal(kg, object, prim) : ray_D;
    if (!point_intersect_disc_test(point, N, ray_P, ray_D, ray_tmin, ray_tmax, &isect->t)) {
      return false;
    }
  }

  isect->prim = prim;
  isect->object = object;
  isect->type = type;
  isect->u = 0.0f;
  isect->v = 0.0f;
  return true;
}

ccl_device_inline void point_shader_setup(KernelGlobals kg,
                                          ccl_private ShaderData *sd,
                                          const ccl_private Intersection *isect,
                                          const ccl_private Ray *ray)
{
  sd->shader = kernel_data_fetch(points_shader, isect->prim);
  sd->P = ray->P + ray->D * isect->t;

  /* Texture coordinates, zero for now. */
#  ifdef __UV__
  sd->u = isect->u;
  sd->v = isect->v;
#  endif

  /* Compute point center for normal. */
  const int position_offset = kernel_object(sd->object).position_offset;
  float3 center = make_float3((isect->type & PRIMITIVE_MOTION) ?
                                  motion_point(kg, sd->object, sd->prim, sd->time) :
                                  kernel_data_fetch(points, position_offset + sd->prim));
#  if defined(__GSPLATS__)
  if (isect->type & PRIMITIVE_POINT)
#  endif
  {
    const int shape = point_shape(kg, sd->object);
    if (shape == POINT_DISC) {
      sd->Ng = sd->wi;
    }
    else if (shape == POINT_DISC_ORIENTED) {
      /* shortcut: the normals of the center motion step for all steps; interpolate them if
       * moving oriented discs look wrong. */
      sd->Ng = point_disc_normal(kg, sd->object, sd->prim);
      if (!(sd->object_flag & SD_OBJECT_TRANSFORM_APPLIED)) {
        object_normal_transform(kg, sd, &sd->Ng);
      }
      sd->Ng = safe_normalize_fallback(sd->Ng, sd->wi);
    }
    else {
      /* The ellipsoid normal is the inverse transpose of the object-space sphere normal. */
      float3 P = sd->P;
      if (!(sd->object_flag & SD_OBJECT_TRANSFORM_APPLIED)) {
        object_inverse_position_transform(kg, sd, &P);
      }
      sd->Ng = normalize(P - center);
      if (!(sd->object_flag & SD_OBJECT_TRANSFORM_APPLIED)) {
        object_normal_transform(kg, sd, &sd->Ng);
      }
    }
  }
#  if defined(__GSPLATS__)
  else {
    sd->Ng = gsplat_normal(kg, sd->object, sd->prim, sd->time, sd->type);
    kernel_assert((kernel_data_fetch(object_flag, sd->object) & SD_OBJECT_TRANSFORM_APPLIED) == 0);
    object_normal_transform(kg, sd, &sd->Ng);
  }
#  endif

  sd->N = sd->Ng;

#  ifdef __DPDU__
  /* dPdu/dPdv: arbitrary tangent frame so bump mapping works. */
  make_orthonormals(sd->Ng, &sd->dPdu, &sd->dPdv);
#  endif
}

#endif

CCL_NAMESPACE_END
