/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "graph/node.h"
#include "hydra/config.h"

#include <pxr/base/vt/value.h>

#include <string>
#include <vector>

CCL_NAMESPACE_BEGIN
class ShaderGraph;
class ShaderOutput;
CCL_NAMESPACE_END

HDCYCLES_NAMESPACE_OPEN_SCOPE

void SetNodeValue(CCL_NS::Node *node, const CCL_NS::SocketType &socket, const VtValue &value);

VtValue GetNodeValue(const CCL_NS::Node *node, const CCL_NS::SocketType &socket);

/* Karma's light projection (kma_light_projection) in a light shader: `uv` of the shading point the
 * light is evaluated for in the light's perspective projection along -Z, with a field of view of
 * twice `halfAngleDeg` scaled by `uscale` and `vscale` and moved by the offsets; `z` its distance
 * from the light, `valid` 1 in front of the light and 0 behind. `local`, when given, replaces the
 * shading point in the light's space (a dome light: the direction from the light). */
struct LightProjection {
  CCL_NS::ShaderOutput *uv, *z, *valid;
};
LightProjection BuildLightProjectionNodes(CCL_NS::ShaderGraph *graph,
                                          float halfAngleDeg,
                                          float uscale,
                                          float vscale,
                                          float uoffset,
                                          float voffset,
                                          CCL_NS::ShaderOutput *local = nullptr);

/* A Houdini ramp sampled at RAMP_TABLE_SIZE even positions in 0..1: `channels` floats per key in
 * `values`, the key positions (evenly spaced when their count differs) and the interpolation of
 * the segment from each key (Houdini's basis names, linear when missing). Returns `channels`
 * floats per sample, the end values outside the keys. */
std::vector<float> SampleRamp(std::vector<float> positions,
                              const std::vector<float> &values,
                              int channels,
                              const std::vector<std::string> &bases);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
