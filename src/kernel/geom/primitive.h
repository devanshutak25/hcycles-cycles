/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* Primitive Utilities
 *
 * Generic functions to look up mesh, curve and volume primitive attributes for
 * shading and render passes. */

#pragma once

#include "kernel/globals.h"

#include "kernel/camera/camera.h"

#include "kernel/geom/attribute.h"
#include "kernel/geom/curve.h"
#include "kernel/geom/object.h"
#include "kernel/geom/point.h"
#include "kernel/geom/triangle.h"
#include "kernel/geom/volume.h"

CCL_NAMESPACE_BEGIN

/* Surface Attributes
 *
 * Read geometry attributes for surface shading. This is distinct from volume
 * attributes for performance, mainly for GPU performance to avoid bringing in
 * heavy volume interpolation code. */

template<typename T>
ccl_device_forceinline T primitive_surface_attribute_step(KernelGlobals kg,
                                                          const ccl_private ShaderData *sd,
                                                          const AttributeDescriptor desc)
{
  using BaseT = dual_base_t<T>;

  if (desc.element & (ATTR_ELEMENT_OBJECT | ATTR_ELEMENT_MESH)) {
    return T(attribute_data_fetch<BaseT>(kg, desc.element, desc.offset));
  }

  if (sd->type & PRIMITIVE_TRIANGLE) {
    return triangle_attribute<T>(kg, sd, desc);
  }
#ifdef __HAIR__
  if (sd->type & PRIMITIVE_CURVE) {
    return curve_attribute<T>(kg, sd, desc);
  }
#endif
#ifdef __POINTCLOUD__
  else if (sd->type & PRIMITIVE_ANY_POINT) {
    return point_attribute<T>(kg, sd, desc);
  }
#endif
  else {
    return make_zero<T>();
  }
}

/* Number of values in one motion step of an attribute. */
ccl_device_inline int primitive_attribute_stride(KernelGlobals kg,
                                                 const ccl_private ShaderData *sd,
                                                 const AttributeElement element)
{
  if (element & (ATTR_ELEMENT_OBJECT | ATTR_ELEMENT_MESH)) {
    return 1;
  }
  if (element & ATTR_ELEMENT_CORNER) {
    return kernel_object(sd->object).mesh_volume.num_prims * 3;
  }
  if (element & ATTR_ELEMENT_FACE) {
    return kernel_object(sd->object).mesh_volume.num_prims;
  }
  if (element & ATTR_ELEMENT_CURVE) {
    return kernel_object(sd->object).curve.num_curves;
  }
  return kernel_object(sd->object).numverts;
}

template<typename T> ccl_device_inline T attribute_motion_mix(const T a, const T b, const float t)
{
  /* Values that agree at both steps stay exact. */
  return attribute_select_constant(a, b, b, a, (1.0f - t) * a + t * b);
}

template<typename T>
ccl_device_inline dual<T> attribute_motion_mix(const dual<T> a, const dual<T> b, const float t)
{
  return dual<T>(attribute_motion_mix(a.val, b.val, t),
                 attribute_motion_mix(a.dx, b.dx, t),
                 attribute_motion_mix(a.dy, b.dy, t));
}

/* Attribute with motion steps at the ray time. The steps are stored like those of the positions:
 * the center one first, then the others in the order of time. Positions, radii and normals of
 * motion primitives have their own readers.
 *
 * Out of line: inlined, it triples the code of the attribute nodes, for scenes without such
 * attributes too. */
template<typename T>
ccl_device_noinline T primitive_surface_attribute_motion(KernelGlobals kg,
                                                         const ccl_private ShaderData *sd,
                                                         const AttributeDescriptor desc)
{
  const int stride = primitive_attribute_stride(kg, sd, desc.element);
  const int maxstep = kernel_object(sd->object).num_geom_steps - 1;
  const int center = maxstep / 2;
  const float time = (sd->time < 0.0f ? 0.5f : min(sd->time, 1.0f)) * maxstep;
  const int first = min((int)time, maxstep - 1);

  T value[2];
  for (int i = 0; i < 2; i++) {
    const int step = first + i;
    AttributeDescriptor step_desc = desc;
    step_desc.offset += (step == center ? 0 : step < center ? step + 1 : step) * stride;
    value[i] = primitive_surface_attribute_step<T>(kg, sd, step_desc);
  }
  return attribute_motion_mix(value[0], value[1], time - first);
}

template<typename T>
ccl_device_forceinline T primitive_surface_attribute(KernelGlobals kg,
                                                     const ccl_private ShaderData *sd,
                                                     const AttributeDescriptor desc)
{
  if (UNLIKELY(desc.element & ATTR_ELEMENT_IS_MOTION)) {
    return primitive_surface_attribute_motion<T>(kg, sd, desc);
  }
  return primitive_surface_attribute_step<T>(kg, sd, desc);
}

/* Set sd->N to the undisplaced normal. For smooth shading, use the stored undisplaced
 * normal attribute. For flat shading, compute the geometric face normal from undisplaced
 * triangle positions. */
ccl_device void primitive_normal_set_undisplaced(KernelGlobals kg,
                                                 ccl_private ShaderData *sd,
                                                 const int position_undisplaced_offset)
{
  float3 N;

  if (sd->shader & SHADER_SMOOTH_NORMAL) {
    const AttributeDescriptor ndesc = find_attribute(kg, sd, ATTR_STD_NORMAL_UNDISPLACED);
    if (!is_attribute_found(ndesc)) {
      return;
    }
    N = safe_normalize(primitive_surface_attribute<float3>(kg, sd, ndesc));
  }
  else {
    N = triangle_face_normal_undisplaced(kg, sd, position_undisplaced_offset);
  }

  object_normal_transform(kg, sd, &N);
  sd->N = (sd->runtime_flag & SR_BACKFACING) ? -N : N;
}

#ifdef __VOLUME__
/* Volume Attributes
 *
 * Read geometry attributes for volume shading. This is distinct from surface
 * attributes for performance, mainly for GPU performance to avoid bringing in
 * heavy volume interpolation code. */

ccl_device_forceinline bool primitive_is_volume_attribute(const ccl_private ShaderData *sd)
{
  return sd->type == PRIMITIVE_VOLUME;
}

template<typename T>
ccl_device_inline T primitive_volume_attribute(KernelGlobals kg,
                                               ccl_private ShaderData *sd,
                                               const AttributeDescriptor desc,
                                               const bool stochastic)
{
  if (primitive_is_volume_attribute(sd)) {
    return volume_attribute_value<T>(volume_attribute_float4(kg, sd, desc, stochastic));
  }
  return make_zero<T>();
}
#endif

/* Default UV coordinate */

ccl_device_forceinline float3 primitive_uv(KernelGlobals kg, const ccl_private ShaderData *sd)
{
  const AttributeDescriptor desc = find_attribute(kg, sd, ATTR_STD_UV);

  if (!is_attribute_found(desc)) {
    return make_float3(0.0f, 0.0f, 0.0f);
  }

  const float2 uv = primitive_surface_attribute<float2>(kg, sd, desc);
  return make_float3(uv.x, uv.y, 1.0f);
}

/* PTEX coordinates. */

template<typename T /* float2 or dual2 */>
ccl_device bool primitive_ptex(KernelGlobals kg,
                               const ccl_private ShaderData *sd,
                               ccl_private T *uv,
                               ccl_private int *face_id)
{
  /* storing ptex data as attributes is not memory efficient but simple for tests */
  const AttributeDescriptor desc_face_id = find_attribute(kg, sd, ATTR_STD_PTEX_FACE_ID);
  const AttributeDescriptor desc_uv = find_attribute(kg, sd, ATTR_STD_PTEX_UV);

  if (!is_attribute_found(desc_face_id) || !is_attribute_found(desc_uv)) {
    return false;
  }

  /* The UV attribute is float2, the face id is stored as float (exact up to 2^24 faces). */
  *uv = primitive_surface_attribute<T>(kg, sd, desc_uv);
  *face_id = (int)primitive_surface_attribute<float>(kg, sd, desc_face_id);

  return true;
}

/* Surface tangent */

template<typename Float3Type>
ccl_device Float3Type primitive_tangent(KernelGlobals kg, ccl_private ShaderData *sd)
{
#if defined(__HAIR__) || defined(__POINTCLOUD__)
  if (sd->type & (PRIMITIVE_CURVE | PRIMITIVE_ANY_POINT)) {
#  ifdef __DPDU__
    return Float3Type(normalize(sd->dPdu));
  }
#  else
    return make_zero<Float3Type>();
#  endif
#endif

  /* try to create spherical tangent from generated coordinates */
  const AttributeDescriptor desc = find_attribute(kg, sd, ATTR_STD_GENERATED);

  if (is_attribute_found(desc)) {
    if constexpr (is_dual_v<Float3Type>) {
      dual3 data = primitive_surface_attribute<dual3>(kg, sd, desc);
      data = make_float3(-(data.y() - 0.5f), (data.x() - 0.5f), dual1());
      object_normal_transform(kg, sd, &data);
      return cross(sd->N, normalize(cross(data, sd->N)));
    }
    else {
      float3 data = primitive_surface_attribute<float3>(kg, sd, desc);
      data = make_float3(-(data.y - 0.5f), (data.x - 0.5f), 0.0f);
      object_normal_transform(kg, sd, &data);
      return cross(sd->N, normalize(cross(data, sd->N)));
    }
  }
  /* otherwise use surface derivatives */
#ifdef __DPDU__
  return Float3Type(normalize(sd->dPdu));
#else
  return make_zero<Float3Type>();
#endif
}

/* Motion vector common */

ccl_device_inline float3 primitive_motion_position(KernelGlobals kg,
                                                   const ccl_private ShaderData *sd,
                                                   const int offset)
{
#if defined(__HAIR__)
  if (sd->type & PRIMITIVE_CURVE) {
    const KernelCurve curve = kernel_data_fetch(curves, sd->prim);
    const int k0 = curve.first_key + PRIMITIVE_UNPACK_SEGMENT(sd->type);
    const int k1 = k0 + 1;
    const float4 f0 = kernel_data_fetch(curve_keys, offset + k0);
    const float4 f1 = kernel_data_fetch(curve_keys, offset + k1);
    return make_float3(mix(f0, f1, sd->u));
  }
#endif
#if defined(__POINTCLOUD__)
  if (sd->type & PRIMITIVE_ANY_POINT) {
    return make_float3(kernel_data_fetch(points, offset + sd->prim));
  }
#endif
  const uint3 tri_vindex = kernel_data_fetch(tri_vindex, sd->prim);
  const float3 v0 = kernel_data_fetch(tri_verts, offset + tri_vindex.x);
  const float3 v1 = kernel_data_fetch(tri_verts, offset + tri_vindex.y);
  const float3 v2 = kernel_data_fetch(tri_verts, offset + tri_vindex.z);
  return triangle_interpolate(sd->u, sd->v, v0, v1, v2);
}

#ifdef __OBJECT_MOTION__
/* Motion blur: the hit (pre = post = sd->P on entry, at its shutter time) at the shutter ends,
 * from the vertex motion's first and last step and the object motion at times 0 and 1. */
ccl_device_inline void primitive_motion_data_shutter(KernelGlobals kg,
                                                     const ccl_private ShaderData *sd,
                                                     ccl_private float3 *motion_pre,
                                                     ccl_private float3 *motion_post)
{
  const int object_flag = sd->object_flag;
  if (!(object_flag & (SD_OBJECT_MOTION | SD_OBJECT_HAS_VERTEX_MOTION))) {
    return;
  }

  if (object_flag & SD_OBJECT_HAS_VERTEX_MOTION) {
    /* The centre step is stored first, then the others in order (motion_triangle.h). */
    const ccl_global KernelObject &kobject = kernel_object(sd->object);
    const int numverts = kobject.numverts;
    const int numsteps = kobject.num_geom_steps;
    *motion_pre = primitive_motion_position(
        kg, sd, kobject.position_offset + (numsteps > 2 ? numverts : 0));
    *motion_post = primitive_motion_position(
        kg, sd, kobject.position_offset + (numsteps - 1) * numverts);
  }
  else {
    /* Object motion only: the hit in object space. */
    object_inverse_position_transform(kg, sd, motion_pre);
    *motion_post = *motion_pre;
  }

  if (object_flag & SD_OBJECT_TRANSFORM_APPLIED) {
    return;
  }
  if (object_flag & SD_OBJECT_MOTION) {
    Transform tfm = object_fetch_transform_motion(kg, sd->object, 0.0f);
    *motion_pre = transform_point(&tfm, *motion_pre);
    tfm = object_fetch_transform_motion(kg, sd->object, 1.0f);
    *motion_post = transform_point(&tfm, *motion_post);
  }
  else {
    const Transform tfm = object_fetch_transform(kg, sd->object, OBJECT_TRANSFORM);
    *motion_pre = transform_point(&tfm, *motion_pre);
    *motion_post = transform_point(&tfm, *motion_post);
  }
}
#endif

ccl_device_forceinline void primitive_motion_data_without_camera(KernelGlobals kg,
                                                                 const ccl_private ShaderData *sd,
                                                                 ccl_private float3 *motion_center,
                                                                 ccl_private float3 *motion_pre,
                                                                 ccl_private float3 *motion_post)
{
#if defined(__HAIR__) || defined(__POINTCLOUD__)
  const bool is_curve_or_point = sd->type & (PRIMITIVE_CURVE | PRIMITIVE_ANY_POINT);
  if (is_curve_or_point) {
    *motion_center = make_float3(0.0f, 0.0f, 0.0f);

    if (sd->type & PRIMITIVE_CURVE) {
#  if defined(__HAIR__)
      *motion_center = curve_motion_center_location(kg, sd);
#  endif
    }
    else if (sd->type & PRIMITIVE_ANY_POINT) {
#  if defined(__POINTCLOUD__)
      *motion_center = point_motion_center_location(kg, sd);
#  endif
    }

    if (!(sd->object_flag & SD_OBJECT_TRANSFORM_APPLIED)) {
      object_position_transform(kg, sd, motion_center);
    }
  }
  else
#endif
  {
    *motion_center = sd->P;
  }

  *motion_pre = *motion_center;
  *motion_post = *motion_center;

#ifdef __OBJECT_MOTION__
  /* Motion blur: the shutter ends, camera_motion_vector_shutter scales them to one frame. */
  if (kernel_data.cam.shuttertime > 0.0f) {
    primitive_motion_data_shutter(kg, sd, motion_pre, motion_post);
    return;
  }
#endif

  /* deformation motion */
  const ccl_global KernelObject &kobject = kernel_object(sd->object);
  const int pos_offset = kobject.position_offset;
  const int numverts = kobject.numverts;
  const int num_motion_steps = kobject.num_geom_steps;

  if (sd->object_flag & SD_OBJECT_HAS_VERTEX_MOTION) {
    /* Motion steps are stored after the center position in the dedicated position arrays. */
    int offset = pos_offset + numverts;
    *motion_pre = primitive_motion_position(kg, sd, offset);
    if (num_motion_steps > 2) {
      offset += numverts;
      *motion_post = primitive_motion_position(kg, sd, offset);
    }
    else {
      object_inverse_position_transform(kg, sd, motion_post);
    }
  }

  /* object motion. note that depending on the mesh having motion vectors, this
   * transformation was set match the world/object space of motion_pre/post */
  const uint motion_pass_offset = kernel_object_row(sd->object).motion_pass_offset;
  if (motion_pass_offset != OBJECT_MOTION_PASS_NONE) {
    Transform tfm;

    tfm = object_fetch_motion_pass_transform(kg, motion_pass_offset, OBJECT_PASS_MOTION_PRE);
    *motion_pre = transform_point(&tfm, *motion_pre);

    tfm = object_fetch_motion_pass_transform(kg, motion_pass_offset, OBJECT_PASS_MOTION_POST);
    *motion_post = transform_point(&tfm, *motion_post);
  }
  else if (sd->object_flag & SD_OBJECT_HAS_VERTEX_MOTION) {
    /* No object motion: the object transform for both, the identity without vertex motion. */
    const Transform tfm = object_fetch_transform(kg, sd->object, OBJECT_TRANSFORM);
    *motion_pre = transform_point(&tfm, *motion_pre);
    *motion_post = transform_point(&tfm, *motion_post);
  }
}

/* Motion vector for motion pass */

ccl_device_forceinline float4 primitive_motion_vector(KernelGlobals kg,
                                                      const ccl_private ShaderData *sd)
{
  float3 motion_center, motion_pre, motion_post;
  primitive_motion_data_without_camera(kg, sd, &motion_center, &motion_pre, &motion_post);

  return camera_motion_vector_shutter(
      kg, camera_motion_vector(kg, motion_center, motion_pre, motion_post));
}

/* Motion vector for denoising backward motion pass */

ccl_device_forceinline float3
primitive_motion_vector_backward_depth_delta(KernelGlobals kg, const ccl_private ShaderData *sd)
{
  Transform tfm;
  float3 motion_center, motion_pre, motion_post;
  primitive_motion_data_without_camera(kg, sd, &motion_center, &motion_pre, &motion_post);

  /* Get camera-space vectors for linear depth delta. */
  tfm = kernel_data.cam.worldtocamera;
  float3 motion_center_cam = transform_point(&tfm, motion_center);
  tfm = kernel_data.cam.motion_pass_pre;
  float3 motion_pre_cam = transform_point(&tfm, motion_pre);

  float4 motion = camera_motion_vector(kg, motion_center, motion_pre, motion_post);

  float linear_depth_delta_pre = motion_pre_cam.z - motion_center_cam.z;
  if (kernel_data.cam.shuttertime > 0.0f) {
    /* Motion blur: the depth change over the shutter, scaled to one frame. */
    motion = camera_motion_vector_shutter(kg, motion);
    tfm = kernel_data.cam.motion_pass_post;
    linear_depth_delta_pre = (motion_pre_cam.z - transform_point(&tfm, motion_post).z) /
                             kernel_data.cam.shuttertime;
  }

  return make_float3(motion.x, motion.y, linear_depth_delta_pre);
}

/* Motion vector for reflections */

ccl_device_forceinline float3 project_reflection(const float3 reflector_P,
                                                 const float3 reflector_N,
                                                 const float3 P)
{
  /* See Ray Tracing Gems chapter 32.4.3 Reflection Motion Vectors */

  float3 reflector_to_o = P - reflector_P;
  float3 N = dot(reflector_N, reflector_to_o) < 0.0f ? -reflector_N : reflector_N;
  float3 T, B;
  make_orthonormals(N, &T, &B);

  float3 P_o = to_local(reflector_to_o, T, B, N);

  float z_o = max(P_o.z, 1e-5f);
  float x_o = P_o.x;
  float y_o = P_o.y;
  const float inverse_f = 0.0f;
  float z_i = 1.0f / (inverse_f - 1.0f / z_o);
  float x_i = -(z_i / z_o) * x_o;
  float y_i = -(z_i / z_o) * y_o;

  float3 P_i = reflector_P + to_global(make_float3(x_i, y_i, z_i), T, B, N);
  return P_i;
}

ccl_device_forceinline float4 primitive_motion_vector_reflection(KernelGlobals kg,
                                                                 const float3 reflector_P,
                                                                 const float3 reflector_N,
                                                                 const ccl_private ShaderData *sd)
{
  float3 motion_center, motion_pre, motion_post;
  primitive_motion_data_without_camera(kg, sd, &motion_center, &motion_pre, &motion_post);

  /* TODO: This does not handle cases where the reflector is moving. */
  motion_center = project_reflection(reflector_P, reflector_N, motion_center);
  motion_pre = project_reflection(reflector_P, reflector_N, motion_pre);
  motion_post = project_reflection(reflector_P, reflector_N, motion_post);

  return camera_motion_vector_shutter(
      kg, camera_motion_vector(kg, motion_center, motion_pre, motion_post));
}

CCL_NAMESPACE_END
