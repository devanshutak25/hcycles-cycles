/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/outline.h"
#include "hydra/graph_util.h"

#include "device/device.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_nodes.h"

#include "util/log.h"

#include <algorithm>

CCL_NAMESPACE_BEGIN

NODE_DEFINE(OutlineNode)
{
  NodeType *type = NodeType::add("outline", create, NodeType::SHADER);

  /* Tangent of the stencil cone angle, Karma's object outline radius. */
  SOCKET_IN_FLOAT(radius, "Radius", 0.002f);
  /* Depth change relative to the distance, and normal change (1 - cosine), that make a line. */
  SOCKET_IN_FLOAT(depth_threshold, "Depth Threshold", 0.5f);
  SOCKET_IN_FLOAT(crease_threshold, "Crease Threshold", 0.1f);
  /* 0 keeps the line width on screen, 1 makes it a width in scene units, thinner when far. */
  SOCKET_IN_FLOAT(depth_blend, "Depth Blend", 0.0f);
  /* With an Id, contour lines also where its value at a stencil hit on the same object differs
   * by more than Id Threshold (Karma's export_outline_id and object Id Threshold). Id linked: its
   * graph (a texture, a primvar), read at the hit with the hit's attributes, position, normal and
   * UV. Else the Id Attribute primvar, if any. */
  SOCKET_IN_FLOAT(id_threshold, "Id Threshold", 0.001f);
  SOCKET_IN_FLOAT(id, "Id", 0.0f);
  SOCKET_STRING(id_attribute, "Id Attribute", ustring());
  /* Rays of the first ring; each further stencil ring has twice as many. */
  SOCKET_INT(samples, "Samples", 4);
  SOCKET_INT(stencils, "Stencils", 1);
  SOCKET_INT(secondary_samples, "Secondary Samples", 4);
  SOCKET_INT(secondary_stencils, "Secondary Stencils", 1);
  /* Lines on camera rays, and on glossy reflection and refraction rays. */
  SOCKET_BOOLEAN(primary, "Primary", true);
  SOCKET_BOOLEAN(secondary, "Secondary", true);
  /* Rings rotated randomly per shading point instead of a fixed pattern. */
  SOCKET_BOOLEAN(random, "Random", false);

  SOCKET_OUT_FLOAT(line, "Line");
  SOCKET_OUT_FLOAT(contour, "Contour");
  SOCKET_OUT_FLOAT(crease, "Crease");
  SOCKET_OUT_FLOAT(depth, "Depth");

  return type;
}

OutlineNode::OutlineNode() : ShaderNode(get_node_type()) {}

/* Never compiled: expand_outline() replaces the node. */
void OutlineNode::compile(SVMCompiler & /*compiler*/) {}

void OutlineNode::compile(OSLCompiler & /*compiler*/) {}

namespace {

/* Position of ray i in the stencil rings, in units of the radius: ring k has samples * 2^k rays,
 * at radius (k + 1) / stencils, rotated by half a step from the previous ring. */
float2 stencil_offset(int i, const int samples, const int stencils)
{
  int ring = 0;
  while (i >= samples << ring) {
    i -= samples << ring;
    ring++;
  }
  /* A quarter step off the axes: horizontal, vertical and diagonal edges cross the same number
   * of rays, so their lines are equally strong (on the axes, 4 rays drew them at 0.5 or 1). */
  const float angle = M_2PI_F * (i + 0.5f * ring + 0.25f) / float(samples << ring);
  return make_float2(cosf(angle), sinf(angle)) * (float(ring + 1) / float(stencils));
}

/* OSL on the GPU (OptiX) traces no rays (rs_trace is a stub), and the ray chains exceed OptiX's
 * OSL group data limit, which fails the whole render. */
bool can_raycast(const Scene *scene)
{
  if (!scene->shader_manager->use_osl()) {
    return true;
  }
  const DeviceInfo &info = scene->device->info;
  const auto cpu = [](const DeviceInfo &device) { return device.type == DEVICE_CPU; };
  return info.multi_devices.empty() ?
             cpu(info) :
             std::all_of(info.multi_devices.begin(), info.multi_devices.end(), cpu);
}

/* The nodes `input` depends on, like ShaderGraph::find_dependencies() (protected). */
void find_dependencies(ShaderNodeSet &nodes, ShaderInput *input)
{
  ShaderNode *node = input->link ? input->link->parent : nullptr;
  if (node && !nodes.contains(node)) {
    for (ShaderInput *in : node->inputs) {
      find_dependencies(nodes, in);
    }
    nodes.insert(node);
  }
}

/* Where an output of a node that reads the shading point is found at a stencil hit: a ray output,
 * or an attribute the ray reads there. False where Cycles cannot read it at the hit. */
bool hit_source(const ShaderNode *node,
                const ustring name,
                ustring &rayOutput,
                ustring &attribute,
                RaycastNode::AttributeOutputType &type)
{
  if (node->type == GeometryNode::get_node_type()) {
    rayOutput = name == "Position" ? ustring("Hit Position") :
                name == "Normal"   ? ustring("Hit Normal") :
                                     ustring();
    return !rayOutput.empty();
  }
  if (node->type == TextureCoordinateNode::get_node_type()) {
    attribute = ustring("uv");
    type = RaycastNode::ATTR_OUTPUT_FLOAT3;
    return name == "UV";
  }
  if (node->type == AttributeNode::get_node_type()) {
    attribute = static_cast<const AttributeNode *>(node)->get_attribute();
    type = name == "Fac"   ? RaycastNode::ATTR_OUTPUT_FLOAT :
           name == "Alpha" ? RaycastNode::ATTR_OUTPUT_FLOAT_ALPHA :
                             RaycastNode::ATTR_OUTPUT_FLOAT3;
    return true;
  }
  return false;
}

bool is_hit_source(const ShaderNode *node)
{
  return node->type == GeometryNode::get_node_type() ||
         node->type == TextureCoordinateNode::get_node_type() ||
         node->type == AttributeNode::get_node_type();
}

/* Whether the graph of the id can be read at a hit: it reads the shading point only through
 * attributes, position, normal and UV, and no texture uses its default coordinates. */
bool readable_at_hit(const ShaderNodeSet &nodes)
{
  for (ShaderNode *node : nodes) {
    for (const ShaderInput *in : node->inputs) {
      if (!in->link && (in->flags() & SocketType::DEFAULT_LINK_MASK)) {
        return false;
      }
    }
    if (!is_hit_source(node)) {
      if (node->has_spatial_varying()) {
        return false;
      }
      continue;
    }
    for (const ShaderOutput *out : node->outputs) {
      ustring rayOutput, attribute;
      RaycastNode::AttributeOutputType type;
      if (!out->links.empty() && !hit_source(node, out->name(), rayOutput, attribute, type)) {
        return false;
      }
    }
  }
  return true;
}

/* The ray's output with the value at the hit of `name` of `node`, or nullptr. */
ShaderOutput *read_at_hit(const ShaderNode *node, const ustring name, RaycastNode *ray)
{
  ustring rayOutput, attribute;
  RaycastNode::AttributeOutputType type;
  if (!is_hit_source(node) || !hit_source(node, name, rayOutput, attribute, type)) {
    return nullptr;
  }
  if (rayOutput.empty()) {
    rayOutput = ustring(attribute.string() + ":" + name.string());
    if (!ray->output(rayOutput)) {
      ray->add_output_attribute_socket(attribute, type, rayOutput);
    }
  }
  return ray->output(rayOutput);
}

/* The value of the id graph `nodes` (output `id`) at the hit of `ray`: a copy of the graph that
 * reads the hit, or the hit's attribute for a primvar id. */
ShaderOutput *id_at_hit(ShaderGraph *graph,
                        ShaderNodeSet &nodes,
                        ShaderOutput *id,
                        RaycastNode *ray)
{
  if (ShaderOutput *direct = read_at_hit(id->parent, id->name(), ray)) {
    return direct;
  }
  /* Like ShaderGraph::copy_nodes() (protected). */
  ShaderNodeMap copies;
  for (ShaderNode *node : nodes) {
    copies[node] = node->clone(graph);
  }
  for (ShaderNode *node : nodes) {
    for (ShaderInput *in : node->inputs) {
      if (in->link) {
        graph->connect(copies[in->link->parent]->output(in->link->name()),
                       copies[node]->input(in->name()));
      }
    }
  }
  for (const auto &[node, copy] : copies) {
    for (ShaderOutput *out : copy->outputs) {
      if (ShaderOutput *hit = read_at_hit(node, out->name(), ray)) {
        graph->relink(out, hit);
      }
    }
  }
  return copies[id->parent]->output(id->name());
}

void expand(ShaderGraph *graph, OutlineNode *outline, const bool raycast)
{
  ShaderOutput *outputs[] = {outline->output("Line"),
                             outline->output("Contour"),
                             outline->output("Crease"),
                             outline->output("Depth")};
  bool linked = false;
  for (ShaderOutput *out : outputs) {
    linked |= !out->links.empty();
  }
  if (!linked) {
    return;
  }
  if (!raycast) {
    /* No lines: every output is 0. */
    for (ShaderOutput *out : outputs) {
      const vector<ShaderInput *> links = out->links;
      for (ShaderInput *to : links) {
        graph->disconnect(to);
        set_input(graph, to, 0.0f);
      }
    }
    return;
  }
  const auto in = [&](const char *name, const float value) -> Value {
    ShaderInput *input = outline->input(name);
    return input->link ? Value(input->link) : Value(value);
  };
  /* Rays per shading point are graph constants. */
  const int stencils = clamp(outline->get_stencils(), 1, 4);
  const int secondaryStencils = clamp(outline->get_secondary_stencils(), 1, 4);
  const int samples = clamp(outline->get_samples(), 1, 64);
  const int secondarySamples = clamp(outline->get_secondary_samples(), 1, 64);
  const int primaryRays = outline->get_primary() ? samples * ((1 << stencils) - 1) : 0;
  const int secondaryRays = outline->get_secondary() ?
                                secondarySamples * ((1 << secondaryStencils) - 1) :
                                0;

  GeometryNode *geometry = graph->create_node<GeometryNode>();
  LightPathNode *lightPath = graph->create_node<LightPathNode>();
  ShaderOutput *position = geometry->output("Position");
  ShaderOutput *normal = geometry->output("Normal");
  ShaderOutput *incoming = geometry->output("Incoming");
  ShaderOutput *length = lightPath->output("Ray Length");
  ShaderOutput *camera = lightPath->output("Is Camera Ray");
  const auto dot = [&](const Value &a, const Value &b) {
    return vector_math(graph, NODE_VECTOR_MATH_DOT_PRODUCT, a, b, 0.0f, 1.0f, "Value");
  };

  /* 1 where the rays of each kind are traced, else 0, which skips them. */
  ShaderOutput *primary = math(graph, NODE_MATH_MULTIPLY, camera, primaryRays ? 1.0f : 0.0f);
  ShaderOutput *secondary = math(graph,
                                 NODE_MATH_MULTIPLY,
                                 math(graph,
                                      NODE_MATH_MULTIPLY,
                                      lightPath->output("Is Glossy Ray"),
                                      math(graph, NODE_MATH_SUBTRACT, 1.0f, camera)),
                                 secondaryRays ? 1.0f : 0.0f);
  constexpr float maxDistance = 1e10f;
  ShaderOutput *lengthBoth = math(
      graph, NODE_MATH_MULTIPLY, math(graph, NODE_MATH_ADD, primary, secondary), maxDistance);
  ShaderOutput *lengthPrimary = math(graph, NODE_MATH_MULTIPLY, primary, maxDistance);
  ShaderOutput *lengthSecondary = math(graph, NODE_MATH_MULTIPLY, secondary, maxDistance);
  ShaderOutput *count = math(graph,
                             NODE_MATH_MULTIPLY_ADD,
                             primary,
                             float(primaryRays),
                             math(graph, NODE_MATH_MULTIPLY, secondary, float(secondaryRays)));

  /* The stencil rays start at the origin of the incoming ray, the camera or the reflecting point,
   * moved a little towards the shading point to not hit the surface they start from. */
  ShaderOutput *toPosition = vector_math(graph,
                                         NODE_VECTOR_MATH_SCALE,
                                         incoming,
                                         0.0f,
                                         0.0f,
                                         math(graph, NODE_MATH_MULTIPLY, length, -0.999f));
  ShaderOutput *origin = vector_math(graph, NODE_VECTOR_MATH_SUBTRACT, position, toPosition);
  ShaderOutput *planeDistance = dot(toPosition, normal);

  /* Basis of the plane perpendicular to the incoming direction. */
  ShaderOutput *steep = math(
      graph,
      NODE_MATH_GREATER_THAN,
      math(graph, NODE_MATH_ABSOLUTE, dot(incoming, make_float3(0.0f, 0.0f, 1.0f)), 0.0f),
      0.9f);
  ShaderOutput *up = vector_math(graph,
                                 NODE_VECTOR_MATH_MULTIPLY_ADD,
                                 steep,
                                 make_float3(0.0f, 1.0f, -1.0f),
                                 make_float3(0.0f, 0.0f, 1.0f));
  ShaderOutput *tangent = vector_math(
      graph,
      NODE_VECTOR_MATH_NORMALIZE,
      vector_math(graph, NODE_VECTOR_MATH_CROSS_PRODUCT, incoming, up),
      0.0f);
  if (outline->get_random()) {
    WhiteNoiseTextureNode *noise = graph->create_node<WhiteNoiseTextureNode>();
    graph->connect(position, noise->input("Vector"));
    ShaderOutput *angle = math(graph, NODE_MATH_MULTIPLY, noise->output("Value"), M_2PI_F);
    ShaderOutput *bitangent = vector_math(
        graph, NODE_VECTOR_MATH_CROSS_PRODUCT, incoming, tangent);
    tangent = vector_math(graph,
                          NODE_VECTOR_MATH_MULTIPLY_ADD,
                          tangent,
                          math(graph, NODE_MATH_COSINE, angle, 0.0f),
                          vector_math(graph,
                                      NODE_VECTOR_MATH_SCALE,
                                      bitangent,
                                      0.0f,
                                      0.0f,
                                      math(graph, NODE_MATH_SINE, angle, 0.0f)));
  }
  ShaderOutput *bitangent = vector_math(graph, NODE_VECTOR_MATH_CROSS_PRODUCT, incoming, tangent);
  /* Distance from the shading point to the rings: a cone angle, or with Depth Blend a length. */
  ShaderOutput *radius = math(graph,
                              NODE_MATH_MULTIPLY,
                              in("Radius", outline->get_radius()),
                              math(graph,
                                   NODE_MATH_MULTIPLY_ADD,
                                   in("Depth Blend", outline->get_depth_blend()),
                                   math(graph, NODE_MATH_SUBTRACT, 1.0f, length),
                                   length));
  ShaderOutput *radiusTangent = vector_math(
      graph, NODE_VECTOR_MATH_SCALE, tangent, 0.0f, 0.0f, radius);
  ShaderOutput *radiusBitangent = vector_math(
      graph, NODE_VECTOR_MATH_SCALE, bitangent, 0.0f, 0.0f, radius);
  const Value depthThreshold = in("Depth Threshold", outline->get_depth_threshold());
  ShaderOutput *creaseCosine = math(
      graph, NODE_MATH_SUBTRACT, 1.0f, in("Crease Threshold", outline->get_crease_threshold()));
  /* The id of the shading point, compared with the id at each stencil hit. An unlinked Id is the
   * same everywhere: no id lines. */
  ShaderInput *idInput = outline->input("Id");
  if (!idInput->link && !outline->get_id_attribute().empty()) {
    AttributeNode *node = graph->create_node<AttributeNode>();
    node->set_attribute(outline->get_id_attribute());
    graph->connect(node->output("Fac"), idInput);
  }
  ShaderOutput *id = idInput->link;
  ShaderNodeSet idNodes;
  if (id) {
    find_dependencies(idNodes, idInput);
    if (!readable_at_hit(idNodes)) {
      LOG_WARNING << "Outline: the Id reads the shading point in a way the stencil hits cannot "
                     "(only attributes, position, normal and UV): no id lines";
      id = nullptr;
    }
  }
  const Value idThreshold = in("Id Threshold", outline->get_id_threshold());

  /* Per stencil ray: 1 for a hit on the same object, and for those hits whether they are off the
   * tangent plane of the shading point or have another normal. Missed rays return 0.
   * A ray that hits a surface clearly in front of the tangent plane leaves the edge to that
   * surface, so lines are drawn on the near side only, like Karma. The margin keeps both sides of
   * concave corners (ground meets wall), whose hits are only a little nearer. */
  constexpr float nearMargin = 0.9f;
  Value blockedHits = 0.0f;
  Value depthHits = 0.0f;
  Value creaseHits = 0.0f;
  for (int i = 0; i < max(primaryRays, secondaryRays); ++i) {
    const bool isPrimary = i < primaryRays;
    const bool isSecondary = i < secondaryRays;
    const float2 offsetSecondary = isSecondary ?
                                       stencil_offset(i, secondarySamples, secondaryStencils) :
                                       zero_float2();
    const float2 offsetPrimary = isPrimary ? stencil_offset(i, samples, stencils) :
                                             offsetSecondary;
    /* Camera rays and secondary rays use their own ring patterns. */
    const auto coordinate = [&](const float forPrimary, const float forSecondary) -> Value {
      if (!isSecondary || forPrimary == forSecondary) {
        return forPrimary;
      }
      return math(graph, NODE_MATH_MULTIPLY_ADD, camera, forPrimary - forSecondary, forSecondary);
    };
    ShaderOutput *direction = vector_math(
        graph,
        NODE_VECTOR_MATH_NORMALIZE,
        vector_math(graph,
                    NODE_VECTOR_MATH_MULTIPLY_ADD,
                    radiusBitangent,
                    coordinate(offsetPrimary.y, offsetSecondary.y),
                    vector_math(graph,
                                NODE_VECTOR_MATH_MULTIPLY_ADD,
                                radiusTangent,
                                coordinate(offsetPrimary.x, offsetSecondary.x),
                                toPosition)),
        0.0f);

    RaycastNode *ray = graph->create_node<RaycastNode>();
    graph->connect(origin, ray->input("Position"));
    graph->connect(direction, ray->input("Direction"));
    graph->connect(isPrimary ? (isSecondary ? lengthBoth : lengthPrimary) : lengthSecondary,
                   ray->input("Length"));
    ShaderOutput *selfHit = ray->output("Self Hit");
    ShaderOutput *hitDistance = ray->output("Hit Distance");
    /* A hit on the same object blocks the contour, unless its id differs. */
    ShaderOutput *sameId = selfHit;
    if (id) {
      sameId = math(
          graph,
          NODE_MATH_MULTIPLY,
          selfHit,
          math(graph, NODE_MATH_COMPARE, id_at_hit(graph, idNodes, id, ray), id, idThreshold));
    }

    /* Distance along the ray to the tangent plane of the shading point. */
    ShaderOutput *plane = math(graph, NODE_MATH_DIVIDE, planeDistance, dot(direction, normal));
    ShaderOutput *nearer = math(graph,
                                NODE_MATH_LESS_THAN,
                                hitDistance,
                                math(graph, NODE_MATH_MULTIPLY, plane, nearMargin));
    /* Depth lines only where the hit is behind the plane: on the near side of the step. */
    ShaderOutput *depthEdge = math(graph,
                                   NODE_MATH_GREATER_THAN,
                                   math(graph, NODE_MATH_SUBTRACT, hitDistance, plane),
                                   math(graph, NODE_MATH_MULTIPLY, depthThreshold, plane));
    ShaderOutput *creaseEdge = math(
        graph,
        NODE_MATH_MULTIPLY,
        math(graph, NODE_MATH_LESS_THAN, dot(ray->output("Hit Normal"), normal), creaseCosine),
        math(graph, NODE_MATH_SUBTRACT, 1.0f, nearer));

    blockedHits = math(graph,
                       NODE_MATH_MULTIPLY_ADD,
                       ray->output("Is Hit"),
                       math(graph, NODE_MATH_MAXIMUM, sameId, nearer),
                       blockedHits);
    depthHits = math(graph, NODE_MATH_MULTIPLY_ADD, selfHit, depthEdge, depthHits);
    creaseHits = math(graph, NODE_MATH_MULTIPLY_ADD, selfHit, creaseEdge, creaseHits);
  }

  /* Like Karma's, a line is the fraction of the rays traced that find the edge (0.5 for a straight
   * edge through the shading point), at most 0.75. Where no rays are traced, the count is 0 and so
   * are the lines. */
  constexpr float maxLine = 0.75f;
  const auto coverage = [&](const Value &hits) {
    return math(graph, NODE_MATH_MINIMUM, math(graph, NODE_MATH_DIVIDE, hits, count), maxLine);
  };
  ShaderOutput *contour = coverage(math(graph, NODE_MATH_SUBTRACT, count, blockedHits));
  ShaderOutput *crease = coverage(creaseHits);
  ShaderOutput *depth = coverage(depthHits);
  ShaderOutput *results[] = {
      math(graph, NODE_MATH_MAXIMUM, contour, math(graph, NODE_MATH_MAXIMUM, crease, depth)),
      contour,
      crease,
      depth};

  for (int i = 0; i < 4; ++i) {
    const vector<ShaderInput *> links = outputs[i]->links;
    for (ShaderInput *to : links) {
      graph->disconnect(to);
      graph->connect(results[i], to);
    }
  }
}

}  // namespace

void expand_outline(ShaderGraph *graph, const Scene *scene)
{
  const bool raycast = can_raycast(scene);
  vector<OutlineNode *> nodes;
  for (ShaderNode *node : graph->nodes) {
    if (node->type == OutlineNode::get_node_type()) {
      nodes.push_back(static_cast<OutlineNode *>(node));
    }
  }
  for (OutlineNode *node : nodes) {
    expand(graph, node, raycast);
  }
}

CCL_NAMESPACE_END
