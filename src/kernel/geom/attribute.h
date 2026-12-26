/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/globals.h"
#include "kernel/types.h"
#include "kernel/util/colorspace.h"

#include "util/color.h"

CCL_NAMESPACE_BEGIN

/* Preserve exactly uniform field components through interpolation. Weighted sums
 * can change their last bits even when all source values agree; float hashes
 * (such as White Noise) then turn a constant per-copy field into visible noise.
 * Keep the ordinary interpolation for varying components, without quantizing
 * user values or changing interpolation of unrelated geometry quantities. */
ccl_device_inline float attribute_select_constant(
    const float a, const float b, const float c, const float uniform, const float varying)
{
  return a == b && a == c ? uniform : varying;
}

ccl_device_inline float2 attribute_select_constant(
    const float2 a, const float2 b, const float2 c, const float2 uniform, const float2 varying)
{
  return make_float2(attribute_select_constant(a.x, b.x, c.x, uniform.x, varying.x),
                     attribute_select_constant(a.y, b.y, c.y, uniform.y, varying.y));
}

ccl_device_inline float3 attribute_select_constant(
    const float3 a, const float3 b, const float3 c, const float3 uniform, const float3 varying)
{
  return make_float3(attribute_select_constant(a.x, b.x, c.x, uniform.x, varying.x),
                     attribute_select_constant(a.y, b.y, c.y, uniform.y, varying.y),
                     attribute_select_constant(a.z, b.z, c.z, uniform.z, varying.z));
}

ccl_device_inline float4 attribute_select_constant(
    const float4 a, const float4 b, const float4 c, const float4 uniform, const float4 varying)
{
  return make_float4(attribute_select_constant(a.x, b.x, c.x, uniform.x, varying.x),
                     attribute_select_constant(a.y, b.y, c.y, uniform.y, varying.y),
                     attribute_select_constant(a.z, b.z, c.z, uniform.z, varying.z),
                     attribute_select_constant(a.w, b.w, c.w, uniform.w, varying.w));
}

/* Quaternion attributes are read through the same triangle and curve readers. */
ccl_device_inline Quaternion attribute_select_constant(const Quaternion a,
                                                        const Quaternion b,
                                                        const Quaternion c,
                                                        const Quaternion uniform,
                                                        const Quaternion varying)
{
  return make_quaternion(attribute_select_constant(a.w, b.w, c.w, uniform.w, varying.w),
                         attribute_select_constant(a.x, b.x, c.x, uniform.x, varying.x),
                         attribute_select_constant(a.y, b.y, c.y, uniform.y, varying.y),
                         attribute_select_constant(a.z, b.z, c.z, uniform.z, varying.z));
}

/* Attributes
 *
 * We support an arbitrary number of attributes on various mesh elements.
 * On vertices, triangles, curve keys, curves, meshes and volume grids.
 * Most of the code for attribute reading is in the primitive files.
 *
 * Lookup of attributes is different between OSL and SVM, as OSL is ustring
 * based while for SVM we use integer ids. */

ccl_device_forceinline bool is_attribute_found(const ccl_private AttributeDescriptor &desc)
{
  return desc.offset != ATTR_STD_NOT_FOUND;
}

ccl_device_inline AttributeDescriptor attribute_not_found()
{
  const AttributeDescriptor desc = {ATTR_ELEMENT_NONE, (NodeAttributeType)0, ATTR_STD_NOT_FOUND};
  return desc;
}

/* Find attribute based on ID */

ccl_device_inline uint object_attribute_map_offset(KernelGlobals kg, const int object)
{
  return kernel_object(object).attribute_map_offset;
}

ccl_device bool find_attr_offset(const ccl_global AttributeMap *attributes_map,
                                 ccl_private uint &attr_offset,
                                 const uint64_t id)
{
  /* ATTR_STD_NONE is the id of the map terminators and OSL's hash of an empty name (e.g. the
   * Principled Volume default Color Attribute). Matching it would stop at a terminator, and an
   * object table's chained terminator reads as a found object float at a map offset. */
  if (id == ATTR_STD_NONE) {
    return false;
  }

  /* For SVM, find attribute by unique id. */
  AttributeMap attr_map = attributes_map[attr_offset];

  while (attr_map.id != id) {
    if (UNLIKELY(attr_map.id == ATTR_STD_NONE)) {
      if (UNLIKELY(attr_map.element == 0)) {
        return false;
      }
      /* Chain jump to a different part of the table. */
      attr_offset = attr_map.offset;
    }
    else {
      attr_offset += ATTR_PRIM_TYPES;
    }
    attr_map = attributes_map[attr_offset];
  }

  return true;
}

ccl_device_inline AttributeDescriptor find_attribute(const ccl_global AttributeMap *attributes_map,
                                                     uint attr_offset,
                                                     const int prim,
                                                     const uint64_t id)
{
  if (!find_attr_offset(attributes_map, attr_offset, id)) {
    return attribute_not_found();
  }

  const AttributeMap attr_map = attributes_map[attr_offset];

  AttributeDescriptor desc;
  desc.element = (AttributeElement)attr_map.element;

  if (prim == PRIM_NONE &&
      !(desc.element & (ATTR_ELEMENT_MESH | ATTR_ELEMENT_VOXEL | ATTR_ELEMENT_OBJECT)))
  {
    return attribute_not_found();
  }

  /* return result */
  desc.offset = (attr_map.element == ATTR_ELEMENT_NONE) ? (int)ATTR_STD_NOT_FOUND :
                                                          attr_map.offset;
  desc.type = (NodeAttributeType)attr_map.type;

  return desc;
}

/* Lookup in the attribute map of an object, which may be a row of an instance array. */
ccl_device_inline AttributeDescriptor find_attribute(const ccl_global AttributeMap *attributes_map,
                                                     const uint attr_offset,
                                                     const int object,
                                                     const int prim,
                                                     const uint64_t id)
{
  AttributeDescriptor desc = find_attribute(attributes_map, attr_offset, prim, id);
  if (desc.element & ATTR_ELEMENT_IS_INSTANCED) {
    /* One value per row: the map's leading entry holds the first row of the array. */
    int row = object - attributes_map[attr_offset].offset;
    if (desc.element & ATTR_ELEMENT_IS_MOTION) {
      /* The motion steps of a row are stored together. */
      uint index = attr_offset;
      find_attr_offset(attributes_map, index, id);
      row *= attributes_map[index].steps;
    }
    desc.element = (AttributeElement)(desc.element & ~ATTR_ELEMENT_IS_INSTANCED);
    desc.offset += row;
  }
  return desc;
}

ccl_device_inline AttributeDescriptor find_attribute(KernelGlobals kg,
                                                     const int object,
                                                     const int prim,
                                                     const uint64_t id)
{
  if (object == OBJECT_NONE) {
    return attribute_not_found();
  }

  return find_attribute(&kernel_data_fetch(attributes_map, 0),
                        object_attribute_map_offset(kg, object),
                        object,
                        prim,
                        id);
}

ccl_device_inline AttributeDescriptor find_attribute(KernelGlobals kg,
                                                     const ccl_private ShaderData *sd,
                                                     const uint64_t id)
{
  return find_attribute(kg, sd->object, sd->prim, id);
}

/* Templated functions to read from the attribute data */
template<typename T>
ccl_device_inline T attribute_data_fetch(KernelGlobals kg, AttributeElement element, int offset);

ccl_device_template_spec float attribute_data_fetch(KernelGlobals kg,
                                                    AttributeElement /*element*/,
                                                    int offset)
{
  return kernel_data_fetch(attributes_float, offset);
}

ccl_device_template_spec float2 attribute_data_fetch(KernelGlobals kg,
                                                     AttributeElement /*element*/,
                                                     int offset)
{
  return kernel_data_fetch(attributes_float2, offset);
}

ccl_device_template_spec float3 attribute_data_fetch(KernelGlobals kg,
                                                     AttributeElement element,
                                                     int offset)
{
  if (element & ATTR_ELEMENT_IS_NORMAL) {
    const packed_normal normal = kernel_data_fetch(attributes_normal, offset);
    return normal.decode();
  }
  return kernel_data_fetch(attributes_float3, offset);
}

ccl_device_template_spec float4 attribute_data_fetch(KernelGlobals kg,
                                                     AttributeElement element,
                                                     int offset)
{
  if (element & ATTR_ELEMENT_IS_BYTE) {
    const float4 rec709 = color_srgb_to_linear_v4(
        color_uchar4_to_float4(kernel_data_fetch(attributes_uchar4, offset)));
    return make_float4(rec709_to_rgb(kg, make_float3(rec709)), rec709.w);
  }
  return kernel_data_fetch(attributes_float4, offset);
}

ccl_device_inline float3 attribute_data_fetch_normal(KernelGlobals kg, int offset)
{
  const packed_normal normal = kernel_data_fetch(attributes_normal, offset);
  return normal.decode();
}

ccl_device_inline void attribute_data_fetch_normals(KernelGlobals kg,
                                                    const int offset,
                                                    const int i0,
                                                    const int i1,
                                                    const int i2,
                                                    ccl_private float3 N[3])
{
#ifndef __KERNEL_GPU__
  float4 nx, ny, nz;
  const int4 packed_values = make_int4(kernel_data_fetch(attributes_normal, offset + i0).value,
                                       kernel_data_fetch(attributes_normal, offset + i1).value,
                                       kernel_data_fetch(attributes_normal, offset + i2).value,
                                       0);
  packed_normal_decode_simd(packed_values, nx, ny, nz);
  N[0] = make_float3(nx.x, ny.x, nz.x);
  N[1] = make_float3(nx.y, ny.y, nz.y);
  N[2] = make_float3(nx.z, ny.z, nz.z);
#else
  N[0] = attribute_data_fetch_normal(kg, offset + i0);
  N[1] = attribute_data_fetch_normal(kg, offset + i1);
  N[2] = attribute_data_fetch_normal(kg, offset + i2);
#endif
}

ccl_device_inline float3 attribute_data_interpolate_normals(KernelGlobals kg,
                                                            const int offset,
                                                            const int i0,
                                                            const int i1,
                                                            const int i2,
                                                            const float u,
                                                            const float v)
{
#ifndef __KERNEL_GPU__
  float4 nx, ny, nz;
  const int4 packed_values = make_int4(kernel_data_fetch(attributes_normal, offset + i0).value,
                                       kernel_data_fetch(attributes_normal, offset + i1).value,
                                       kernel_data_fetch(attributes_normal, offset + i2).value,
                                       0);
  packed_normal_decode_simd(packed_values, nx, ny, nz);

  const float4 weights = make_float4(1.0f - u - v, u, v, 0.0f);
  return make_float3(dot(nx, weights), dot(ny, weights), dot(nz, weights));
#else
  const float3 n0 = attribute_data_fetch_normal(kg, offset + i0);
  const float3 n1 = attribute_data_fetch_normal(kg, offset + i1);
  const float3 n2 = attribute_data_fetch_normal(kg, offset + i2);
  return (1.0f - u - v) * n0 + u * n1 + v * n2;
#endif
}

#ifdef __KERNEL_METAL__
template<typename U, typename V> using attribute_data_type_is_same = metal::is_same<U, V>;
#else
template<typename U, typename V> using attribute_data_type_is_same = std::is_same<U, V>;
#endif

template<typename T>
ccl_device_inline void attribute_data_fetch_3(KernelGlobals kg,
                                              const AttributeElement element,
                                              const int offset,
                                              const int i0,
                                              const int i1,
                                              const int i2,
                                              ccl_private T f[3])
{
  if constexpr (attribute_data_type_is_same<T, float3>::value) {
    if (element & ATTR_ELEMENT_IS_NORMAL) {
      attribute_data_fetch_normals(kg, offset, i0, i1, i2, f);
    }
    else {
      f[0] = kernel_data_fetch(attributes_float3, offset + i0);
      f[1] = kernel_data_fetch(attributes_float3, offset + i1);
      f[2] = kernel_data_fetch(attributes_float3, offset + i2);
    }
  }
  else {
    f[0] = attribute_data_fetch<T>(kg, element, offset + i0);
    f[1] = attribute_data_fetch<T>(kg, element, offset + i1);
    f[2] = attribute_data_fetch<T>(kg, element, offset + i2);
  }
}

ccl_device_template_spec Transform attribute_data_fetch(KernelGlobals kg,

                                                        AttributeElement /*element*/,
                                                        int offset)
{
  Transform tfm;

  tfm.x = kernel_data_fetch(attributes_float4, offset + 0);
  tfm.y = kernel_data_fetch(attributes_float4, offset + 1);
  tfm.z = kernel_data_fetch(attributes_float4, offset + 2);

  return tfm;
}

ccl_device_template_spec Quaternion attribute_data_fetch(KernelGlobals kg,
                                                         AttributeElement /*element*/,
                                                         const int offset)
{
  return kernel_data_fetch(attributes_quaternion, offset);
}

/* Attributes with motion steps are stored like the positions: the center step first, then the
 * other ones in the order of time, `stride` values apart. Positions, radii and normals of motion
 * primitives have their own readers. */

struct AttributeMotionSteps {
  /* Offsets of the two steps around the time, and the weight of the second one. */
  int first, second;
  float t;
};

ccl_device_inline AttributeMotionSteps attribute_motion_steps(KernelGlobals kg,
                                                              const ccl_private ShaderData *sd,
                                                              const int stride)
{
  const int maxstep = kernel_object(sd->object).num_geom_steps - 1;
  const int center = maxstep / 2;
  const float time = (sd->time < 0.0f ? 0.5f : min(sd->time, 1.0f)) * maxstep;
  const int step = min((int)time, maxstep - 1);
  const int next = step + 1;

  AttributeMotionSteps steps;
  steps.first = (step == center ? 0 : step < center ? step + 1 : step) * stride;
  steps.second = (next == center ? 0 : next < center ? next + 1 : next) * stride;
  steps.t = time - step;
  return steps;
}

template<typename T>
ccl_device_inline T attribute_data_fetch_motion(KernelGlobals kg,
                                                const ccl_private ShaderData *sd,
                                                const AttributeDescriptor desc,
                                                const int index,
                                                const int stride)
{
  if (!(desc.element & ATTR_ELEMENT_IS_MOTION)) {
    return attribute_data_fetch<T>(kg, desc.element, desc.offset + index);
  }
  const AttributeMotionSteps steps = attribute_motion_steps(kg, sd, stride);
  const T first = attribute_data_fetch<T>(kg, desc.element, desc.offset + index + steps.first);
  const T second = attribute_data_fetch<T>(kg, desc.element, desc.offset + index + steps.second);
  return attribute_select_constant(
      first, second, second, first, (1.0f - steps.t) * first + steps.t * second);
}

template<typename T>
ccl_device_inline void attribute_data_fetch_3_motion(KernelGlobals kg,
                                                     const ccl_private ShaderData *sd,
                                                     const AttributeDescriptor desc,
                                                     const int i0,
                                                     const int i1,
                                                     const int i2,
                                                     const int stride,
                                                     ccl_private T f[3])
{
  const AttributeMotionSteps steps = attribute_motion_steps(kg, sd, stride);
  T second[3];
  attribute_data_fetch_3<T>(kg, desc.element, desc.offset + steps.first, i0, i1, i2, f);
  attribute_data_fetch_3<T>(kg, desc.element, desc.offset + steps.second, i0, i1, i2, second);
  for (int i = 0; i < 3; i++) {
    f[i] = attribute_select_constant(
        f[i], second[i], second[i], f[i], (1.0f - steps.t) * f[i] + steps.t * second[i]);
  }
}

/* Transform matrix attribute on meshes */

ccl_device Transform primitive_attribute_matrix(KernelGlobals kg, const AttributeDescriptor desc)
{
  return attribute_data_fetch<Transform>(kg, desc.element, desc.offset);
}

CCL_NAMESPACE_END
