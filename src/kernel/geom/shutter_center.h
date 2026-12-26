/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/globals.h"

#include "kernel/geom/object.h"
#include "kernel/geom/triangle.h"

CCL_NAMESPACE_BEGIN

/* The shading point at the center of the shutter in world space, for shaders that stick to moving
 * geometry. Triangles use the vertices and normals outside of the motion attributes, which are
 * those of the center. Curves and points follow the motion of the object, not their own. */

ccl_device_inline dual3 shutter_center_position(KernelGlobals kg, const ccl_private ShaderData *sd)
{
  dual3 P(sd->P,
          sd->dPdu * sd->du.dx + sd->dPdv * sd->dv.dx,
          sd->dPdu * sd->du.dy + sd->dPdv * sd->dv.dy);

  if ((sd->type & PRIMITIVE_TRIANGLE) &&
      ((sd->type & PRIMITIVE_MOTION) || (sd->object_flag & SD_OBJECT_MOTION)))
  {
    float3 v[3];
    triangle_vertices(kg, sd->object, sd->prim, v);
    const float3 dPdu = v[1] - v[0];
    const float3 dPdv = v[2] - v[0];
    P.val = triangle_interpolate(sd->u, sd->v, v[0], v[1], v[2]);
    P.dx = dPdu * sd->du.dx + dPdv * sd->dv.dx;
    P.dy = dPdu * sd->du.dy + dPdv * sd->dv.dy;
    if (!(sd->object_flag & SD_OBJECT_TRANSFORM_APPLIED)) {
      const Transform tfm = object_fetch_transform(kg, sd->object, OBJECT_TRANSFORM);
      P = transform_point(&tfm, P);
    }
  }
#ifdef __OBJECT_MOTION__
  else if (sd->object_flag & SD_OBJECT_MOTION) {
    object_inverse_position_transform(kg, sd, &P);
    const Transform tfm = object_fetch_transform(kg, sd->object, OBJECT_TRANSFORM);
    P = transform_point(&tfm, P);
  }
#endif

  return P;
}

/* The outward normal: not turned to the ray. */
ccl_device_inline float3 shutter_center_normal(KernelGlobals kg, const ccl_private ShaderData *sd)
{
  const Transform itfm = object_fetch_transform(kg, sd->object, OBJECT_INVERSE_TRANSFORM);

  if (sd->type & PRIMITIVE_TRIANGLE) {
    float3 v[3];
    triangle_vertices(kg, sd->object, sd->prim, v);
    float3 N = safe_normalize(object_negative_scale_applied(sd->object_flag) ?
                                  cross(v[2] - v[0], v[1] - v[0]) :
                                  cross(v[1] - v[0], v[2] - v[0]));
    if (sd->shader & SHADER_SMOOTH_NORMAL) {
      N = triangle_smooth_normal(kg, N, sd->object, sd->object_flag, sd->prim, sd->u, sd->v);
    }
    return (sd->object_flag & SD_OBJECT_TRANSFORM_APPLIED) ?
               N :
               safe_normalize(transform_direction_transposed(&itfm, N));
  }

  float3 N = (sd->runtime_flag & SR_BACKFACING) ? -sd->N : sd->N;
#ifdef __OBJECT_MOTION__
  if (sd->object_flag & SD_OBJECT_MOTION) {
    object_inverse_normal_transform(kg, sd, &N);
    N = safe_normalize(transform_direction_transposed(&itfm, N));
  }
#endif
  return N;
}

/* Turn a direction with the object, from the center of the shutter to the time of the ray. */
ccl_device_inline float3 shutter_center_direction_to_ray(KernelGlobals kg,
                                                         const ccl_private ShaderData *sd,
                                                         const float3 D)
{
#ifdef __OBJECT_MOTION__
  if (sd->object_flag & SD_OBJECT_MOTION) {
    const Transform itfm = object_fetch_transform(kg, sd->object, OBJECT_INVERSE_TRANSFORM);
    return transform_direction_auto(&sd->ob_tfm_motion, transform_direction(&itfm, D));
  }
#endif
  return D;
}

CCL_NAMESPACE_END
