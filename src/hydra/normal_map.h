/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/graph_util.h"

CCL_NAMESPACE_BEGIN

/* Normal maps of translated materials (MaterialX, UsdPreviewSurface, Karma's VEX shaders), which
 * match Karma. Native Cycles materials keep the Normal Map node, which matches Blender: it decodes
 * in object space, ignores bump from displacement and blends the Strength. */

/* World space frame of the UV map around the shading normal, displaced and bumped. */
struct TangentFrame {
  ShaderOutput *tangent;
  ShaderOutput *bitangent;
  ShaderOutput *normal;
  /* -1 on mirrored UVs, else 1. */
  ShaderOutput *uv_sign;
  /* -1 on objects mirrored by their transform, else 1. */
  ShaderOutput *object_sign;
};

TangentFrame uv_tangent_frame(ShaderGraph *graph);

/* The normal of a tangent space map encoded to 0..1, its X and Y multiplied by those of `scale`.
 * A black map, as from a missing file, gives `normal`. */
ShaderOutput *tangent_normal_map(ShaderGraph *graph,
                                 const Value &map,
                                 const Value &scale,
                                 const Value &tangent,
                                 const Value &bitangent,
                                 const Value &normal);

CCL_NAMESPACE_END
