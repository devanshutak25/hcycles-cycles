/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "graph/node.h"
#include "hydra/config.h"

#include <pxr/base/vt/value.h>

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
 * from the light, `valid` 1 in front of the light and 0 behind. */
struct LightProjection {
  CCL_NS::ShaderOutput *uv, *z, *valid;
};
LightProjection BuildLightProjectionNodes(CCL_NS::ShaderGraph *graph,
                                          float halfAngleDeg,
                                          float uscale,
                                          float vscale,
                                          float uoffset,
                                          float voffset);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
