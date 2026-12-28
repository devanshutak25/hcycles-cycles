/* SPDX-FileCopyrightText: 2021-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* OptiX implementation of ray-scene intersection.
 *
 * Note on the payload registers.
 * Intersection and filtering functions might be sharing the same registers, even if it is not
 * very obvious from the trace/traverse call. The registers that have special meaning and are to
 * be kept "locked" to their meaning:
 *   uint p4 = visibility;
 *   uint p6 = pointer_pack_to_uint_0(ray);
 *   uint p7 = pointer_pack_to_uint_1(ray); */

#pragma once

#include "kernel/bvh/types.h"
#include "kernel/bvh/util.h"
#include "kernel/geom/object.h"

#define OPTIX_DEFINE_ABI_VERSION_ONLY
#include <optix_function_table.h>

CCL_NAMESPACE_BEGIN

/* Utilities. */

enum CustomPrimitiveHitKind {
  CUSTOM_PRIMITIVE_HIT_KIND_CURVE,
  CUSTOM_PRIMITIVE_HIT_KIND_POINT,
};

/* Payload registers 2 and 3 of a Gaussian splat peel query: no pointer packs to this pair. Ray
 * flags cannot mark the query, optixTraverse() drops them for the intersection program. */
#define GSPLAT_PEEL_PAYLOAD_MARKER 0x5a1a7c0du

template<typename T> ccl_device_forceinline T *get_payload_ptr_0()
{
  return pointer_unpack_from_uint<T>(optixGetPayload_0(), optixGetPayload_1());
}
template<typename T> ccl_device_forceinline T *get_payload_ptr_2()
{
  return pointer_unpack_from_uint<T>(optixGetPayload_2(), optixGetPayload_3());
}

template<typename T> ccl_device_forceinline T *get_payload_ptr_6()
{
  return (T *)(((uint64_t)optixGetPayload_7() << 32) | optixGetPayload_6());
}

ccl_device_forceinline int get_object_id()
{
#ifdef __OBJECT_MOTION__
  /* Get the instance ID from the instance of the object: the last transform, or the one before it
   * when there is a motion transform node between the instance and the BLAS, which has no ID.
   * A split top level (KERNEL_FEATURE_TOP_LEVEL_SPLIT) puts a chunk instance before it. */
  const uint last = optixGetTransformListSize() - 1;
  OptixTraversableHandle handle = optixGetTransformListHandle(last);
  if (optixGetTransformTypeFromHandle(handle) != OPTIX_TRANSFORM_TYPE_INSTANCE) {
    handle = optixGetTransformListHandle(last - 1);
  }
  return optixGetInstanceIdFromHandle(handle);
#else
  return optixGetInstanceId();
#endif
}

/* The hit of a trace that starts t_shift behind the ray origin (optix_ray_t_shift). */
ccl_device_forceinline Intersection get_intersection(const float t_shift)
{
  Intersection isect;

  isect.t = max(optixGetRayTmax() - t_shift, 0.0f);
  isect.prim = optixGetPrimitiveIndex();
  isect.object = get_object_id();

  if (optixIsTriangleHit()) {
    /* Triangle. */
    const float2 barycentrics = optixGetTriangleBarycentrics();
    isect.u = barycentrics.x;
    isect.v = barycentrics.y;
    isect.type = kernel_object(isect.object).primitive_type;
  }
#ifdef __HAIR__
  else if (optixGetHitKind() != CUSTOM_PRIMITIVE_HIT_KIND_POINT) {
    /* Curve. */
    isect.u = __uint_as_float(optixGetAttribute_0());
    isect.v = __uint_as_float(optixGetAttribute_1());

    const KernelCurveSegment segment = kernel_data_fetch(curve_segments, isect.prim);
    isect.type = segment.type;
    isect.prim = segment.prim;
  }
#endif
  else {
    /* Point. */
    kernel_assert(optixGetHitKind() == CUSTOM_PRIMITIVE_HIT_KIND_POINT);
    /* The distance from the true ray origin, see __intersection__point. */
    isect.t = __uint_as_float(optixGetAttribute_0());
    isect.u = 0.0f;
    isect.v = 0.0f;
    isect.type = kernel_object(isect.object).primitive_type;
  }

  return isect;
}

/* Hit/miss functions. */

extern "C" __global__ void __miss__kernel_optix_miss()
{
  /* 'kernel_path_lamp_emission' checks intersection distance, so need to set it even on a miss. */
  optixSetPayload_0(__float_as_uint(optixGetRayTmax()));
  optixSetPayload_5(PRIMITIVE_NONE);
}

extern "C" __global__ void __anyhit__kernel_optix_ignore()
{
  return optixIgnoreIntersection();
}

extern "C" __global__ void __closesthit__kernel_optix_ignore() {}

extern "C" __global__ void __anyhit__kernel_optix_local_hit()
{
#if defined(__HAIR__) || defined(__POINTCLOUD__)
  if (!optixIsTriangleHit()) {
    /* Ignore curves and points. */
    return optixIgnoreIntersection();
  }
#endif

#ifdef __BVH_LOCAL__
  const int object = get_object_id();
  /* local_object, or with bit 31 set the trace set mask (see scene_intersect_local). */
  const uint local_object_or_mask = optixGetPayload_4();
  const bool use_trace_sets = (local_object_or_mask & 0x80000000u) != 0;
  if (use_trace_sets) {
    /* Only intersect with members of the trace sets, and the local object, which p4 cannot hold
     * as well, so scene_intersect_local stores it in the hit record. */
    if (!(kernel_data_fetch(object_trace_sets, object).x & local_object_or_mask & 0x7fffffffu)) {
      const LocalIntersection *const local_isect_self = get_payload_ptr_2<LocalIntersection>();
      if (local_isect_self == nullptr || object != local_isect_self->local_object) {
        return optixIgnoreIntersection();
      }
    }
  }
  else if (object != local_object_or_mask) {
    /* Only intersect with matching object. */
    return optixIgnoreIntersection();
  }

  const int prim = optixGetPrimitiveIndex();
  ccl_private Ray *const ray = get_payload_ptr_6<Ray>();
  /* Instances of one mesh share primitive indices, so trace sets also compare the object. */
  if (use_trace_sets ? intersection_skip_self(ray->self, object, prim) :
                       intersection_skip_self_local(ray->self, prim))
  {
    return optixIgnoreIntersection();
  }

  const uint max_hits = optixGetPayload_5();
  if (max_hits == 0) {
    /* Special case for when no hit information is requested, just report that something was hit */
    optixSetPayload_5(true);
    return optixTerminateRay();
  }

  const float isect_t = optixGetRayTmax();
  uint *const lcg_state = get_payload_ptr_0<uint>();
  LocalIntersection *const local_isect = get_payload_ptr_2<LocalIntersection>();

  const int hit_index = local_intersect_get_record_index(
      local_isect, isect_t, lcg_state, max_hits);
  if (hit_index == -1) {
    return optixIgnoreIntersection();
  }

  Intersection *isect = &local_isect->hits[hit_index];
  isect->t = isect_t;
  isect->prim = prim;
  isect->object = get_object_id();
  isect->type = kernel_object(isect->object).primitive_type;

  const float2 barycentrics = optixGetTriangleBarycentrics();
  isect->u = barycentrics.x;
  isect->v = barycentrics.y;

  /* Record geometric normal. */
  const int position_offset = kernel_object(object).position_offset;
  const packed_uint3 tri_vindex = kernel_data_fetch(tri_vindex, prim);
  const float3 tri_a = kernel_data_fetch(tri_verts, position_offset + tri_vindex.x);
  const float3 tri_b = kernel_data_fetch(tri_verts, position_offset + tri_vindex.y);
  const float3 tri_c = kernel_data_fetch(tri_verts, position_offset + tri_vindex.z);

  local_isect->Ng[hit_index] = normalize(cross(tri_b - tri_a, tri_c - tri_a));

  /* Continue tracing (without this the trace call would return after the first hit). */
  optixIgnoreIntersection();
#endif
}

/* OptiX reports no hit at t == tmin, the other devices do (t >= tmin). A ray leaving a surface
 * that touches another one (a subsurface exit through the face of an object resting on the
 * ground, or a shadow ray from it) would pass through it. So scene_intersect,
 * scene_intersect_shadow and scene_intersect_shadow_all start such rays this far behind their
 * origin, and the any-hit drops the hits behind the true origin. */
ccl_device_forceinline float optix_ray_t_shift(const ccl_private Ray *ray)
{
  return (ray->self.prim != PRIM_NONE && ray->tmin == 0.0f) ?
             1e-5f * reduce_max(fabs(ray->P)) :
             0.0f;
}

/* Whether the current hit lies behind the true origin of a trace that starts behind it
 * (optix_ray_t_shift), which the other devices do not report: their depth test for triangles,
 * the distance for built-in curves. Custom primitives are intersected from the true origin
 * (optix_custom_ray_origin). */
ccl_device_forceinline bool optix_hit_behind_origin(const ccl_private Ray *ray, const int object)
{
  const float t_shift = optix_ray_t_shift(ray);
  /* Not near the origin, or a trace that starts at it (a Gaussian splat peel query). */
  if (!(optixGetRayTmax() < 2.0f * t_shift) || isequal(optixGetWorldRayOrigin(), ray->P)) {
    return false;
  }
  if (optixIsTriangleHit()) {
    const packed_uint3 tri_vindex = kernel_data_fetch(tri_vindex, optixGetPrimitiveIndex());
    const int position_offset = kernel_object(object).position_offset;
    const float3 tri_a = kernel_data_fetch(tri_verts, position_offset + tri_vindex.x);
    const float3 tri_b = kernel_data_fetch(tri_verts, position_offset + tri_vindex.y);
    const float3 tri_c = kernel_data_fetch(tri_verts, position_offset + tri_vindex.z);
    const float3 Ng = cross(tri_b - tri_a, tri_c - tri_a);
    const float3 P = optixTransformPointFromWorldToObjectSpace(ray->P);
    return dot(tri_a - P, Ng) / dot(optixGetObjectRayDirection(), Ng) < 0.0f;
  }
  return optixGetPrimitiveType() != OPTIX_PRIMITIVE_TYPE_CUSTOM && optixGetRayTmax() < t_shift;
}

extern "C" __global__ void __anyhit__kernel_optix_shadow_all_hit()
{
#ifdef __TRANSPARENT_SHADOWS__
  KernelGlobals kg = nullptr;

  ccl_private BVHShadowAllPayload *payload = get_payload_ptr_0<BVHShadowAllPayload>();
  const uint ray_visibility = optixGetPayload_4();
  ccl_private Ray *const ray = get_payload_ptr_6<Ray>();

  /* The trace starts behind the ray origin (scene_intersect_shadow_all). */
  if (optix_hit_behind_origin(ray, get_object_id())) {
    optixIgnoreIntersection();
    return;
  }
  const Intersection isect = get_intersection(optix_ray_t_shift(ray));
  if ((kernel_data.kernel_features & KERNEL_FEATURE_FACE_CULLING) && optixIsTriangleHit() &&
      object_culls_face(kg, isect.object, !optixIsTriangleFrontFaceHit()))
  {
    return optixIgnoreIntersection();
  }
  if (!bvh_shadow_all_anyhit_filter<ISECT_TEST_ALL>(
          kg, payload->state, *payload, ray->self, ray_visibility, isect))
  {
    optixTerminateRay();
    return;
  }

  /* The idea here is to accept the hit, so that traversal won't consider any more hits beyond the
   * distance of the current hit anymore.
   *
   * We could accept the hit which is furthest away from the ones that are already recorded (for
   * this `>` needs to be replaced with `>=`). However, doing so has a performance impact in the
   * pabellon benchmark scene. The hypothesis here is that allowing to traverse one extra hit after
   * the array is filled allows to hit an opaque surface and do early exit from the shadow shading.
   *
   * Similar to this logic (allowing an extra hit) was in the original OptiX integration, so we
   * just keep following it to avoid performance regression. There is no the correct solution here,
   * as it depends on the scene. For example, if there are many transparent surfaces with no opaque
   * hit then it is faster to start accepting hits as soon as possible. However, if there are many
   * transparent surfaces, followed up with an opaque surface, it is faster to not accept any hit
   * and allow the opaque optimization to lead to an early output from the intersect-shade loop. */
  if (isect.t > payload->max_record_isect_t) {
    return;
  }

  optixIgnoreIntersection();
#endif
}

extern "C" __global__ void __anyhit__kernel_optix_volume_test()
{
#if defined(__HAIR__) || defined(__POINTCLOUD__)
  if (!optixIsTriangleHit()) {
    /* Ignore curves. */
    return optixIgnoreIntersection();
  }
#endif

  KernelGlobals kg = nullptr;

  const int object = get_object_id();
  const int prim = optixGetPrimitiveIndex();
  ccl_private Ray *const ray = get_payload_ptr_6<Ray>();
  const uint ray_visibility = optixGetPayload_4();

  if (bvh_volume_anyhit_triangle_filter(kg, object, prim, ray->self, ray_visibility)) {
    return optixIgnoreIntersection();
  }
}

extern "C" __global__ void __anyhit__kernel_optix_visibility_test()
{
  const uint object = get_object_id();
  const uint visibility = optixGetPayload_4();
#ifdef __VISIBILITY_FLAG__
  if ((kernel_object(object).visibility & visibility) == 0) {
    return optixIgnoreIntersection();
  }
#endif

  int prim = optixGetPrimitiveIndex();
  if (optixIsTriangleHit()) {
    if ((kernel_data.kernel_features & KERNEL_FEATURE_FACE_CULLING) &&
        object_culls_face(nullptr, object, !optixIsTriangleFrontFaceHit()))
    {
      return optixIgnoreIntersection();
    }
  }
#ifdef __HAIR__
  else if (optixGetHitKind() != CUSTOM_PRIMITIVE_HIT_KIND_POINT) {
    /* Curve. */
    prim = kernel_data_fetch(curve_segments, prim).prim;
  }
#endif

  ccl_private Ray *const ray = get_payload_ptr_6<Ray>();

  /* The trace starts behind the ray origin (scene_intersect, scene_intersect_shadow). */
  if (optix_hit_behind_origin(ray, object)) {
    return optixIgnoreIntersection();
  }

  if (visibility & PATH_RAY_VISIBILITY_SHADOW_OPAQUE) {
#ifdef __SHADOW_LINKING__
    if (intersection_skip_shadow_link(nullptr, ray->self, object)) {
      return optixIgnoreIntersection();
    }
#endif

    if (intersection_skip_self_shadow(ray->self, object, prim)) {
      return optixIgnoreIntersection();
    }
    else {
      /* Shadow ray early termination. */
      return optixTerminateRay();
    }
  }
  else {
    if (intersection_skip_self(ray->self, object, prim)) {
      return optixIgnoreIntersection();
    }
  }
}

extern "C" __global__ void __closesthit__kernel_optix_hit()
{
  const int object = get_object_id();
  const int prim = optixGetPrimitiveIndex();

  optixSetPayload_0(__float_as_uint(optixGetRayTmax())); /* Intersection distance */
  optixSetPayload_4(object);

  if (optixIsTriangleHit()) {
    const float2 barycentrics = optixGetTriangleBarycentrics();
    optixSetPayload_1(__float_as_uint(barycentrics.x));
    optixSetPayload_2(__float_as_uint(barycentrics.y));
    optixSetPayload_3(prim);
    optixSetPayload_5(kernel_object(object).primitive_type);
  }
  else if (optixGetHitKind() != CUSTOM_PRIMITIVE_HIT_KIND_POINT) {
    const KernelCurveSegment segment = kernel_data_fetch(curve_segments, prim);
    optixSetPayload_1(optixGetAttribute_0()); /* Same as 'optixGetCurveParameter()' */
    optixSetPayload_2(optixGetAttribute_1());
    optixSetPayload_3(segment.prim);
    optixSetPayload_5(segment.type);
  }
  else {
    kernel_assert(optixGetHitKind() == CUSTOM_PRIMITIVE_HIT_KIND_POINT);
    /* The distance from the true ray origin, see __intersection__point. */
    optixSetPayload_1(optixGetAttribute_0());
    optixSetPayload_2(0);
    optixSetPayload_3(prim);
    optixSetPayload_5(kernel_object(object).primitive_type);
  }
}

/* Custom primitive intersection functions. */

#if defined(__HAIR__) || defined(__POINTCLOUD__)
/* Rays leaving a surface start behind their origin (optix_ray_t_shift()). Custom primitives
 * are intersected from the true origin instead, like on the other devices, so that hits behind
 * it are not reported. Returns the object space origin and the shift, zero for traces that start
 * at the ray origin (local, volume and Gaussian splat peel traces). */
ccl_device_forceinline float optix_custom_ray_origin(ccl_private float3 *ray_P)
{
  const ccl_private Ray *ray = get_payload_ptr_6<Ray>();
  if (isequal(optixGetWorldRayOrigin(), ray->P)) {
    *ray_P = optixGetObjectRayOrigin();
    return 0.0f;
  }
  /* Not the trace origin moved back: that would round the position of surfaces touching it. */
  *ray_P = optixTransformPointFromWorldToObjectSpace(ray->P);
  return optix_ray_t_shift(ray);
}
#endif

#ifdef __HAIR__
ccl_device_inline void optix_intersection_curve(const int prim, const int type)
{
  const int object = get_object_id();

#  ifdef __VISIBILITY_FLAG__
  const uint visibility = optixGetPayload_4();
  if ((kernel_object(object).visibility & visibility) == 0) {
    return;
  }
#  endif

  float3 ray_P;
  const float t_shift = optix_custom_ray_origin(&ray_P);
  const float3 ray_D = optixGetObjectRayDirection();
  const float ray_tmin = optixGetRayTmin();

#  ifdef __OBJECT_MOTION__
  const float time = optixGetRayTime();
#  else
  const float time = 0.0f;
#  endif

  Intersection isect;
  isect.t = optixGetRayTmax() - t_shift;

  if (curve_intersect(nullptr, &isect, ray_P, ray_D, ray_tmin, isect.t, object, prim, time, type))
  {
    optixReportIntersection(isect.t + t_shift,
                            CUSTOM_PRIMITIVE_HIT_KIND_CURVE,
                            __float_as_int(isect.u),  /* Attribute_0 */
                            __float_as_int(isect.v)); /* Attribute_1 */
  }
}

extern "C" __global__ void __intersection__curve_ribbon()
{
  const KernelCurveSegment segment = kernel_data_fetch(curve_segments, optixGetPrimitiveIndex());
  const int prim = segment.prim;
  const int type = segment.type;
  if ((type & PRIMITIVE_CURVE) == PRIMITIVE_CURVE_RIBBON) {
    optix_intersection_curve(prim, type);
  }
}
#endif

#ifdef __POINTCLOUD__
extern "C" __global__ void __intersection__point()
{
  const int prim = optixGetPrimitiveIndex();
  const int object = get_object_id();
  const int type = kernel_object(object).primitive_type;

#  ifdef __VISIBILITY_FLAG__
  const uint visibility = optixGetPayload_4();
  if ((kernel_object(object).visibility & visibility) == 0) {
    return;
  }
#  endif

  float3 ray_P;
  const float t_shift = optix_custom_ray_origin(&ray_P);
  const float3 ray_D = optixGetObjectRayDirection();
  const float ray_tmin = optixGetRayTmin();

  /* Existence can vary even for a static point BVH. OptiX's motion-disabled
   * pipeline does not retain ray time, but every traversal already carries
   * the original Cycles Ray in payload registers 6/7. */
  const float time = get_payload_ptr_6<Ray>()->time;

#  if defined(__GSPLATS__)
  if (type & PRIMITIVE_GSPLAT) {
    const uint ray_visibility = optixGetPayload_4();
    if (optixGetPayload_2() == GSPLAT_PEEL_PAYLOAD_MARKER &&
        optixGetPayload_3() == ~GSPLAT_PEEL_PAYLOAD_MARKER)
    {
      /* Peel query: record, and once the buffer is full accept a hit at its last splat so the
       * traversal culls what is behind it. */
      GSplatPeelBuffer *buffer = get_payload_ptr_0<GSplatPeelBuffer>();
      if (gsplat_peel_record(nullptr,
                             *buffer,
                             ray_P,
                             ray_D,
                             ray_tmin,
                             optixGetRayTmax(),
                             ray_visibility,
                             object,
                             prim,
                             time,
                             type))
      {
        optixReportIntersection(buffer->t[GSPLAT_PEEL_SIZE - 1], CUSTOM_PRIMITIVE_HIT_KIND_POINT);
      }
      return;
    }
    /* Depth-peeled splats are composited by scene_intersect_gsplat_peel_optix() instead. */
    if (gsplat_peel_object(nullptr, object, ray_visibility)) {
      return;
    }
  }
#  endif

  Intersection isect;
  isect.t = optixGetRayTmax() - t_shift;

  if (point_or_gsplat_intersect(
          nullptr, &isect, ray_P, ray_D, ray_tmin, isect.t, object, prim, time, type))
  {
    /* Shading computes the position from the distance, so pass the distance from the true
     * origin: removing the shift again would round it. */
    optixReportIntersection(
        isect.t + t_shift, CUSTOM_PRIMITIVE_HIT_KIND_POINT, __float_as_uint(isect.t));
  }
}
#endif

/* Scene intersection. */

ccl_device_intersect bool scene_intersect(KernelGlobals kg,
                                          const ccl_private Ray *ray,
                                          const uint visibility,
                                          ccl_private Intersection *isect)
{
  /* Note: some registers have hardcoded meaning.
   * Be careful when changing the values here. See the note at the top of this file for more
   * details. */
  uint p0 = 0;
  uint p1 = 0;
  uint p2 = 0;
  uint p3 = 0;
  uint p4 = visibility;
  uint p5 = PRIMITIVE_NONE;
  uint p6 = pointer_pack_to_uint_0(ray);
  uint p7 = pointer_pack_to_uint_1(ray);

  uint ray_mask = visibility & 0xFF;
  uint ray_flags = OPTIX_RAY_FLAG_ENFORCE_ANYHIT;
  if (0 == ray_mask && (visibility & ~0xFF) != 0) {
    ray_mask = 0xFF;
  }
  else if (visibility & PATH_RAY_VISIBILITY_SHADOW_OPAQUE) {
    ray_flags |= OPTIX_RAY_FLAG_TERMINATE_ON_FIRST_HIT;
  }
#if defined(__POINTCLOUD__) && defined(__GSPLATS__)
  if (visibility & PATH_RAY_VISIBILITY_GSPLAT_NO_PEEL) {
    /* Depth-peeled splat objects have the raycast bit instead of the peel visibility bits. */
    ray_mask |= PATH_RAY_VISIBILITY_RAYCAST;
  }
#endif

  /* Start rays leaving a surface behind their origin, see optix_ray_t_shift(). */
  const float t_shift = optix_ray_t_shift(ray);

  optixTrace(intersection_ray_valid(ray) ? kernel_data.device_bvh : 0,
             ray->P - t_shift * ray->D,
             ray->D,
             ray->tmin,
             ray->tmax + t_shift,
             ray->time,
             ray_mask,
             ray_flags,
             0, /* SBT offset for PG_HITD */
             0,
             0,
             p0,
             p1,
             p2,
             p3,
             p4,
             p5,
             p6,
             p7);

  isect->t = max(__uint_as_float(p0) - t_shift, 0.0f);
  isect->u = __uint_as_float(p1);
  isect->v = __uint_as_float(p2);
  isect->prim = p3;
  isect->object = p4;
  isect->type = p5;
#ifdef __POINTCLOUD__
  if (p5 & PRIMITIVE_ANY_POINT) {
    /* The distance from the true origin (__closesthit__kernel_optix_hit). */
    isect->t = __uint_as_float(p1);
    isect->u = 0.0f;
  }
#endif

  return p5 != PRIMITIVE_NONE;
}

ccl_device_intersect bool scene_intersect_shadow(KernelGlobals kg,
                                                 const ccl_private Ray *ray,
                                                 const uint visibility)
{
  /* Note: some registers have hardcoded meaning.
   * Be careful when changing the values here. See the note at the top of this file for more
   * details. */
  uint p0 = 0;
  uint p1 = 0;
  uint p2 = 0;
  uint p3 = 0;
  uint p4 = visibility;
  uint p5 = PRIMITIVE_NONE;
  uint p6 = pointer_pack_to_uint_0(ray);
  uint p7 = pointer_pack_to_uint_1(ray);

  uint ray_mask = visibility & 0xFF;
  uint ray_flags = OPTIX_RAY_FLAG_ENFORCE_ANYHIT;
  if (0 == ray_mask && (visibility & ~0xFF) != 0) {
    ray_mask = 0xFF;
  }
  else if (visibility & PATH_RAY_VISIBILITY_SHADOW_OPAQUE) {
    ray_flags |= OPTIX_RAY_FLAG_TERMINATE_ON_FIRST_HIT;
  }

  /* Start rays leaving a surface behind their origin, see optix_ray_t_shift(). */
  const float t_shift = optix_ray_t_shift(ray);

  optixTraverse(intersection_ray_valid(ray) ? kernel_data.device_bvh : 0,
                ray->P - t_shift * ray->D,
                ray->D,
                ray->tmin,
                ray->tmax + t_shift,
                ray->time,
                ray_mask,
                ray_flags,
                0, /* SBT offset for PG_HITD */
                0,
                0,
                p0,
                p1,
                p2,
                p3,
                p4,
                p5,
                p6,
                p7);

  return optixHitObjectIsHit();
}

#if defined(__POINTCLOUD__) && defined(__GSPLATS__)
ccl_device_intersect void scene_intersect_gsplat_peel_optix(const ccl_private Ray *ray,
                                                            const uint visibility,
                                                            ccl_private GSplatPeelBuffer *buffer)
{
  /* Note: some registers have hardcoded meaning.
   * Be careful when changing the values here. See the note at the top of this file for more
   * details. The any-hit program of PG_HITD skips self intersections, so a triangle is only
   * accepted at the end of the segment. */
  uint p0 = pointer_pack_to_uint_0(buffer);
  uint p1 = pointer_pack_to_uint_1(buffer);
  uint p2 = GSPLAT_PEEL_PAYLOAD_MARKER;
  uint p3 = ~GSPLAT_PEEL_PAYLOAD_MARKER;
  uint p4 = visibility;
  uint p5 = PRIMITIVE_NONE;
  uint p6 = pointer_pack_to_uint_0(ray);
  uint p7 = pointer_pack_to_uint_1(ray);

  /* Depth-peeled splat objects have the raycast bit instead of the peel visibility bits (see
   * OptiXDevice::build_bvh), the other objects add nothing to the query. */
  const uint ray_mask = PATH_RAY_VISIBILITY_RAYCAST;

  optixTraverse(intersection_ray_valid(ray) ? kernel_data.device_bvh : 0,
                ray->P,
                ray->D,
                ray->tmin,
                ray->tmax,
                ray->time,
                ray_mask,
                OPTIX_RAY_FLAG_ENFORCE_ANYHIT,
                0, /* SBT offset for PG_HITD */
                0,
                0,
                p0,
                p1,
                p2,
                p3,
                p4,
                p5,
                p6,
                p7);
}
#endif

#ifdef __BVH_LOCAL__
template<bool single_hit = false>
ccl_device_intersect bool scene_intersect_local(KernelGlobals kg,
                                                const ccl_private Ray *ray,
                                                ccl_private LocalIntersection *local_isect,
                                                const int local_object,
                                                ccl_private uint *lcg_state,
                                                const int max_hits,
                                                const uint trace_set_mask = 0)
{
  if (local_isect) {
    local_isect->num_hits = 0; /* Initialize hit count to zero. */
    /* Trace sets: the any-hit also accepts this object. Without local_isect (no hit records),
     * a trace set query hits the members only, so callers pass OBJECT_NONE there. */
    local_isect->local_object = local_object;
  }
  if (trace_set_mask && !kernel_data.bvh.have_trace_sets) {
    /* No object is in a trace set (object_trace_sets is empty). */
    return false;
  }

  /* Note: some registers have hardcoded meaning.
   * Be careful when changing the values here. See the note at the top of this file for more
   * details. */
  uint p0 = pointer_pack_to_uint_0(lcg_state);
  uint p1 = pointer_pack_to_uint_1(lcg_state);
  uint p2 = pointer_pack_to_uint_0(local_isect);
  uint p3 = pointer_pack_to_uint_1(local_isect);
  /* No payload register is free: bit 31 tells the any-hit that p4 is a trace set mask. */
  uint p4 = trace_set_mask ? (0x80000000u | trace_set_mask) : uint(local_object);
  uint p6 = pointer_pack_to_uint_0(ray);
  uint p7 = pointer_pack_to_uint_1(ray);

  /* Is set to zero on miss or if ray is aborted, so can be used as return value. */
  uint p5 = max_hits;
  optixTraverse(intersection_ray_valid(ray) ? kernel_data.device_bvh : 0,
                ray->P,
                ray->D,
                ray->tmin,
                ray->tmax,
                ray->time,
                0xFF,
                /* Need to always call into __anyhit__kernel_optix_local_hit. */
                OPTIX_RAY_FLAG_ENFORCE_ANYHIT,
                2, /* SBT offset for PG_HITL */
                0,
                0,
                p0,
                p1,
                p2,
                p3,
                p4,
                p5,
                p6,
                p7);

  return p5;
}
#endif

#ifdef __TRANSPARENT_SHADOWS__
ccl_device_intersect void scene_intersect_shadow_all_optix(
    const ccl_private Ray *ccl_restrict ray,
    const uint ray_visibility,
    ccl_private BVHShadowAllPayload &ccl_restrict payload)
{
  /* Note: some registers have hardcoded meaning.
   * Be careful when changing the values here. See the note at the top of this file for more
   * details. */
  uint p0 = pointer_pack_to_uint_0(&payload);
  uint p1 = pointer_pack_to_uint_1(&payload);
  uint p2 = 0;
  uint p3 = 0;
  uint p4 = ray_visibility;
  uint p5 = 0;
  uint p6 = pointer_pack_to_uint_0(ray);
  uint p7 = pointer_pack_to_uint_1(ray);

  uint ray_mask = ray_visibility & 0xFF;
  if (0 == ray_mask && (ray_visibility & ~0xFF) != 0) {
    ray_mask = 0xFF;
  }

  /* Start rays leaving a surface behind their origin, see optix_ray_t_shift(). */
  const float t_shift = optix_ray_t_shift(ray);

  optixTraverse(intersection_ray_valid(ray) ? kernel_data.device_bvh : 0,
                ray->P - t_shift * ray->D,
                ray->D,
                ray->tmin,
                ray->tmax + t_shift,
                ray->time,
                ray_mask,
                /* Need to always call into __anyhit__kernel_optix_shadow_all_hit. */
                OPTIX_RAY_FLAG_ENFORCE_ANYHIT,
                1, /* SBT offset for PG_HITS */
                0,
                0,
                p0,
                p1,
                p2,
                p3,
                p4,
                p5,
                p6,
                p7);
}
#endif

#ifdef __VOLUME__
ccl_device_intersect bool scene_intersect_volume(KernelGlobals kg,
                                                 const ccl_private Ray *ray,
                                                 ccl_private Intersection *isect,
                                                 const uint visibility)
{
  /* Note: some registers have hardcoded meaning.
   * Be careful when changing the values here. See the note at the top of this file for more
   * details. */
  uint p0 = 0;
  uint p1 = 0;
  uint p2 = 0;
  uint p3 = 0;
  uint p4 = visibility;
  uint p5 = PRIMITIVE_NONE;
  uint p6 = pointer_pack_to_uint_0(ray);
  uint p7 = pointer_pack_to_uint_1(ray);

  uint ray_mask = visibility & 0xFF;
  if (0 == ray_mask && (visibility & ~0xFF) != 0) {
    ray_mask = 0xFF;
  }

  optixTrace(intersection_ray_valid(ray) ? kernel_data.device_bvh : 0,
             ray->P,
             ray->D,
             ray->tmin,
             ray->tmax,
             ray->time,
             ray_mask,
             /* Need to always call into __anyhit__kernel_optix_volume_test. */
             OPTIX_RAY_FLAG_ENFORCE_ANYHIT,
             3, /* SBT offset for PG_HITV */
             0,
             0,
             p0,
             p1,
             p2,
             p3,
             p4,
             p5,
             p6,
             p7);

  isect->t = __uint_as_float(p0);
  isect->u = __uint_as_float(p1);
  isect->v = __uint_as_float(p2);
  isect->prim = p3;
  isect->object = p4;
  isect->type = p5;

  return p5 != PRIMITIVE_NONE;
}
#endif

CCL_NAMESPACE_END
