/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* SVM node parameters of the MaterialX pattern nodes (mx_pattern.h): MaterialX noise, flake and
 * hex tiling coordinates, with the integer hashes of MaterialX's reference implementation. */

#pragma once

#include "kernel/svm/types.h"

CCL_NAMESPACE_BEGIN

enum NodeMxNoiseType : uint {
  NODE_MX_NOISE_PERLIN,
  NODE_MX_NOISE_FRACTAL,
  NODE_MX_NOISE_CELL,
  NODE_MX_NOISE_WORLEY,
};

enum NodeMxHextileMode : uint {
  NODE_MX_HEXTILE_MATERIALX,
  NODE_MX_HEXTILE_KARMA,
};

/* NODE_MX_NOISE */
struct SVMNodeMxNoise {
  NodeMxNoiseType noise_type;
  uint dimensions;
  uint style;
  SVMInputFloat3 position;
  SVMInputFloat octaves;
  SVMInputFloat lacunarity;
  SVMInputFloat diminish;
  SVMInputFloat jitter;
  SVMStackOffset value_offset;
  SVMStackOffset vector_offset;
  uint8_t _pad[2];
};
static_assert(alignof(SVMNodeMxNoise) <= alignof(uint));
static_assert(sizeof(SVMNodeMxNoise) % sizeof(uint) == 0);

/* NODE_MX_FLAKE */
struct SVMNodeMxFlake {
  SVMInputFloat size;
  SVMInputFloat roughness;
  SVMInputFloat coverage;
  SVMInputFloat3 position;
  SVMInputFloat3 normal;
  SVMInputFloat3 tangent;
  SVMInputFloat3 bitangent;
  SVMStackOffset id_offset;
  SVMStackOffset rand_offset;
  SVMStackOffset presence_offset;
  SVMStackOffset normal_offset;
};
static_assert(alignof(SVMNodeMxFlake) <= alignof(uint));
static_assert(sizeof(SVMNodeMxFlake) % sizeof(uint) == 0);

/* NODE_MX_HEXTILE */
struct SVMNodeMxHextile {
  NodeMxHextileMode mode;
  SVMInputFloat3 vector;
  SVMInputFloat rotation;
  SVMInputFloat3 rotation_range;
  SVMInputFloat rand_rotation;
  SVMInputFloat scale;
  SVMInputFloat3 scale_range;
  SVMInputFloat rand_scale;
  SVMInputFloat offset;
  SVMInputFloat3 offset_range;
  SVMInputFloat seed;
  SVMInputFloat direction_angle;
  SVMInputFloat3 luminance;
  SVMInputFloat falloff;
  SVMInputFloat falloff_contrast;
  SVMInputFloat exponent;
  SVMStackOffset coord1_offset;
  SVMStackOffset coord2_offset;
  SVMStackOffset coord3_offset;
  SVMStackOffset weights_offset;
  SVMStackOffset rotations_offset;
  SVMStackOffset blend_offset;
  SVMStackOffset hex_weights_offset;
  uint8_t _pad[1];
};
static_assert(alignof(SVMNodeMxHextile) <= alignof(uint));
static_assert(sizeof(SVMNodeMxHextile) % sizeof(uint) == 0);

CCL_NAMESPACE_END
