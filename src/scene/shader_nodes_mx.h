/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "scene/shader_nodes.h"

CCL_NAMESPACE_BEGIN

/* MaterialX pattern nodes with the hashes of MaterialX's reference implementation (kernel:
 * kernel/svm/mx_pattern.h, OSL: node_mx_*.osl). Made by the MaterialX translator; they are not
 * Blender nodes. */

/* Perlin and fractal noise (Value = the float noise, Vector = the vector3 noise), cell noise and
 * worley noise (Value = the float noise, Vector = F1, F2, F3 or the solid cell's vector3). */
class MxNoiseNode : public ShaderNode {
 public:
  SHADER_NODE_CLASS(MxNoiseNode)

  NODE_SOCKET_API(NodeMxNoiseType, noise_type)
  NODE_SOCKET_API(int, dimensions)
  NODE_SOCKET_API(int, style)
  NODE_SOCKET_API(float3, position)
  NODE_SOCKET_API(float, octaves)
  NODE_SOCKET_API(float, lacunarity)
  NODE_SOCKET_API(float, diminish)
  NODE_SOCKET_API(float, jitter)
};

/* MaterialX flake2d / flake3d (ID as a float). */
class MxFlakeNode : public ShaderNode {
 public:
  SHADER_NODE_CLASS(MxFlakeNode)

  NODE_SOCKET_API(float, size)
  NODE_SOCKET_API(float, roughness)
  NODE_SOCKET_API(float, coverage)
  NODE_SOCKET_API(float3, position)
  NODE_SOCKET_API(float3, normal)
  NODE_SOCKET_API(float3, tangent)
  NODE_SOCKET_API(float3, bitangent)
};

/* Hex tiling coordinates of MaterialX's hextiledimage / hextilednormalmap or of Karma's
 * kma_hextiled_* nodes, and the blend weights of the 3 lookups. */
class MxHextileNode : public ShaderNode {
 public:
  SHADER_NODE_CLASS(MxHextileNode)
  ShaderNodeType shader_node_type() const override
  {
    return NODE_MX_HEXTILE;
  }

  NODE_SOCKET_API(NodeMxHextileMode, mode)
  NODE_SOCKET_API(float3, vector)
  NODE_SOCKET_API(float, rotation)
  NODE_SOCKET_API(float3, rotation_range)
  NODE_SOCKET_API(float, rand_rotation)
  NODE_SOCKET_API(float, scale)
  NODE_SOCKET_API(float3, scale_range)
  NODE_SOCKET_API(float, rand_scale)
  NODE_SOCKET_API(float, offset)
  NODE_SOCKET_API(float3, offset_range)
  NODE_SOCKET_API(float, seed)
  NODE_SOCKET_API(float, direction_angle)
  NODE_SOCKET_API(float3, luminance)
  NODE_SOCKET_API(float, falloff)
  NODE_SOCKET_API(float, falloff_contrast)
  NODE_SOCKET_API(float, exponent)
};

CCL_NAMESPACE_END
