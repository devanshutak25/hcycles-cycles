/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "scene/shader_graph.h"

CCL_NAMESPACE_BEGIN

/* Outlines like Karma's: contour, crease and depth lines found by stencil rays traced around the
 * shading point, so they also show in reflections and refractions. Not a kernel node:
 * expand_outline() replaces it with Raycast and math nodes before the graph is compiled. */
class OutlineNode : public ShaderNode {
 public:
  SHADER_NODE_CLASS(OutlineNode)

  NODE_SOCKET_API(float, radius)
  NODE_SOCKET_API(float, depth_threshold)
  NODE_SOCKET_API(float, crease_threshold)
  NODE_SOCKET_API(float, depth_blend)
  NODE_SOCKET_API(float, id_threshold)
  NODE_SOCKET_API(float, id)
  NODE_SOCKET_API(ustring, id_attribute)
  NODE_SOCKET_API(int, samples)
  NODE_SOCKET_API(int, stencils)
  NODE_SOCKET_API(int, secondary_samples)
  NODE_SOCKET_API(int, secondary_stencils)
  NODE_SOCKET_API(bool, primary)
  NODE_SOCKET_API(bool, secondary)
  NODE_SOCKET_API(bool, random)
};

/* Replace every Outline node of the graph by rings of stencil rays around the shading point, cast
 * from the origin of the incoming ray: a ray that misses the object (or hits a point whose Id
 * Attribute differs) gives a contour line, a hit off the tangent plane a depth line and a hit
 * with another normal a crease line. With OSL on the
 * GPU, which traces no rays, the outputs are 0 instead. */
void expand_outline(ShaderGraph *graph, const Scene *scene);

CCL_NAMESPACE_END
