/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/geom/shutter_center.h"

#include "kernel/svm/node_types.h"
#include "kernel/svm/util.h"

CCL_NAMESPACE_BEGIN

/* Decal Projection Node */

/* smoothstep() is not defined for equal edges on Metal. */
ccl_device_inline float decal_fade(const float edge0, const float edge1, const float x)
{
  return (x >= edge1) ? 1.0f : (x <= edge0) ? 0.0f : smoothstep(edge0, edge1, x);
}

/* Amount of a decal inside of its box, where the depth goes from 0 to 1. `cos_angle` is the cosine
 * between the surface normal and the direction to the projector. */
ccl_device_inline float decal_mask(const float depth,
                                   const float cos_angle,
                                   const float depth_fade,
                                   const float cos_limit,
                                   const float cos_full,
                                   const bool both_sides)
{
  return decal_fade(0.0f, depth_fade, min(depth, 1.0f - depth)) *
         decal_fade(cos_limit, cos_full, both_sides ? fabsf(cos_angle) : cos_angle);
}

/* The axes of the decal image on a surface, perpendicular to its normal. */
ccl_device_inline void decal_tangents(
    const float3 X, const float3 Y, const float3 N, ccl_private float3 *T, ccl_private float3 *B)
{
  *T = safe_normalize(X - N * dot(X, N));
  *B = cross(N, *T);
  if (dot(*B, Y) < 0.0f) {
    *B = -*B;
  }
}

template<typename Float3Type>
ccl_device_noinline void svm_node_decal_projection(
    KernelGlobals kg,
    ccl_private ShaderData *sd,
    ccl_private float *ccl_restrict stack,
    const ccl_global SVMNodeDecalProjection &ccl_restrict node)
{
  using FloatType = dual_scalar_t<Float3Type>;

  /* Outside of 0..1 images that are clipped at their border do no lookup. */
  Float3Type uv(make_float3(-1.0f, -1.0f, 0.0f));
  float mask = 0.0f;
  float3 T = zero_float3();
  float3 B = zero_float3();

  const float amount = stack_load(stack, node.weight) * node.opacity;
  if (amount > 0.0f && sd->object != OBJECT_NONE) {
    const Transform tfm = make_transform(node.tfm);
    const dual3 P = transform_point(&tfm, shutter_center_position(kg, sd));

    if (reduce_min(P.val) >= 0.0f && reduce_max(P.val) <= 1.0f) {
      const float3 N = shutter_center_normal(kg, sd);
      mask = saturatef(amount) * decal_mask(P.val.z,
                                            -dot(N, safe_normalize(make_float3(tfm.z))),
                                            node.depth_fade,
                                            node.cos_limit,
                                            node.cos_full,
                                            node.both_sides);

      if constexpr (is_dual_v<Float3Type>) {
        uv = dual3(make_float3(P.val.x, P.val.y, 0.0f),
                   make_float3(P.dx.x, P.dx.y, 0.0f),
                   make_float3(P.dy.x, P.dy.y, 0.0f));
      }
      else {
        uv = make_float3(P.val.x, P.val.y, 0.0f);
      }

      if (stack_valid(node.tangent_offset) || stack_valid(node.bitangent_offset)) {
        decal_tangents(make_float3(tfm.x), make_float3(tfm.y), N, &T, &B);
        /* Turned to the ray like the shading normal. */
        const float sign = (sd->runtime_flag & SR_BACKFACING) ? -1.0f : 1.0f;
        T = sign * safe_normalize(shutter_center_direction_to_ray(kg, sd, T));
        B = sign * safe_normalize(shutter_center_direction_to_ray(kg, sd, B));
      }
    }
  }

  if (stack_valid(node.uv_offset)) {
    stack_store(stack, node.uv_offset, uv);
  }
  if (stack_valid(node.mask_offset)) {
    stack_store(stack, node.mask_offset, FloatType(mask));
  }
  if (stack_valid(node.tangent_offset)) {
    stack_store(stack, node.tangent_offset, Float3Type(T));
  }
  if (stack_valid(node.bitangent_offset)) {
    stack_store(stack, node.bitangent_offset, Float3Type(B));
  }
}

/* Decal Mix Node */

/* A decal over the inputs of a BSDF. One node for all of them, so that a chain of many decals
 * keeps only these values on the stack. */
ccl_device_noinline void svm_node_decal_mix(ccl_private float *ccl_restrict stack,
                                            const ccl_global SVMNodeDecalMix &ccl_restrict node)
{
  const float mask = stack_load(stack, node.mask);
  const float fac = mask * node.color_amount;

  if (stack_valid(node.color_offset) || stack_valid(node.subsurface_color_offset)) {
    const float3 decal_color = stack_load(stack, node.decal_color);
    if (stack_valid(node.color_offset)) {
      stack_store_float3(
          stack, node.color_offset, mix(stack_load(stack, node.color), decal_color, fac));
    }
    if (stack_valid(node.subsurface_color_offset)) {
      stack_store_float3(stack,
                         node.subsurface_color_offset,
                         mix(stack_load(stack, node.subsurface_color), decal_color, fac));
    }
  }
  if (stack_valid(node.weight_offset)) {
    stack_store_float(stack, node.weight_offset, mix(stack_load(stack, node.weight), 1.0f, fac));
  }
  if (stack_valid(node.metallic_offset)) {
    stack_store_float(stack,
                      node.metallic_offset,
                      mix(stack_load(stack, node.metallic), node.decal_metallic, fac));
  }
  if (stack_valid(node.transmission_offset)) {
    stack_store_float(
        stack, node.transmission_offset, stack_load(stack, node.transmission) * (1.0f - fac));
  }
  if (stack_valid(node.roughness_offset)) {
    stack_store_float(stack,
                      node.roughness_offset,
                      mix(stack_load(stack, node.roughness),
                          stack_load(stack, node.decal_roughness),
                          mask * node.roughness_amount));
  }
  if (stack_valid(node.normal_offset)) {
    float3 N = stack_load(stack, node.normal);
    const float3 map = stack_load(stack, node.normal_map);
    /* A black map, as from a missing file, leaves the normal. */
    if (mask > 0.0f && dot(map, map) > 1e-8f) {
      const float3 d = 2.0f * map - one_float3();
      const float scale = mask * node.normal_strength;
      N = safe_normalize(stack_load(stack, node.tangent) * (d.x * scale) +
                         stack_load(stack, node.bitangent) * (d.y * scale) + N * d.z);
    }
    stack_store_float3(stack, node.normal_offset, N);
  }
}

CCL_NAMESPACE_END
