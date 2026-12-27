/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/parallax_occlusion.h"
#include "hydra/graph_util.h"

CCL_NAMESPACE_BEGIN

NODE_DEFINE(ParallaxOcclusionNode)
{
  NodeType *type = NodeType::add("parallax_occlusion", create, NodeType::SHADER);

  /* 1 is the surface, 0 the deepest point, Depth below the surface in UV units. */
  SOCKET_IN_FLOAT(height, "Height", 1.0f);
  SOCKET_IN_POINT(vector, "Vector", zero_float3(), SocketType::LINK_TEXTURE_UV);
  SOCKET_IN_FLOAT(depth, "Depth", 0.05f);
  SOCKET_INT(steps, "Steps", 16);
  SOCKET_STRING(uv_map, "UV Map", ustring());
  /* Where Inside is 1, in the texture coordinates of the Vector output. */
  SOCKET_IN_POINT(cut_min, "Cut Min", zero_float3());
  SOCKET_IN_POINT(cut_max, "Cut Max", one_float3());

  SOCKET_OUT_POINT(vector, "Vector");
  SOCKET_OUT_FLOAT(inside, "Inside");

  return type;
}

ParallaxOcclusionNode::ParallaxOcclusionNode() : ShaderNode(get_node_type()) {}

/* Never compiled: expand_parallax_occlusion() replaces the node. */
void ParallaxOcclusionNode::compile(SVMCompiler & /*compiler*/) {}

void ParallaxOcclusionNode::compile(OSLCompiler & /*compiler*/) {}

namespace {

/* The output linked to an input, in front of the type conversion node that each link from a
 * vector or color output has. */
ShaderOutput *find_source(const ShaderInput *input)
{
  ShaderOutput *out = input->link;
  return out && out->parent->special_type == SHADER_SPECIAL_TYPE_AUTOCONVERT ?
             out->parent->inputs[0]->link :
             out;
}

/* Whether an Attribute node reads by name the texture coordinates that the node uses, as MaterialX
 * nodes do. Other UV maps keep their coordinates, a mask on st next to a relief on map2 too. */
bool is_uv_attribute(const ShaderNode *node,
                     const ParallaxOcclusionNode *pom,
                     const ShaderOutput *source)
{
  if (node->type != AttributeNode::get_node_type()) {
    return false;
  }
  /* The UV map in use, empty for the default one. */
  ustring uv;
  if (!source) {
    uv = pom->get_uv_map();
  }
  else if (source->parent->type == AttributeNode::get_node_type()) {
    uv = static_cast<const AttributeNode *>(source->parent)->get_attribute();
  }
  else if (source->parent->type == UVMapNode::get_node_type()) {
    uv = static_cast<const UVMapNode *>(source->parent)->get_attribute();
  }
  else if (source->parent->type != TextureCoordinateNode::get_node_type() ||
           source->name() != "UV")
  {
    return false;
  }
  const ustring name = static_cast<const AttributeNode *>(node)->get_attribute();
  return uv.empty() ? name == "st" || name == "uv" : name == uv;
}

/* The inputs that read other texture coordinates in the copies of the height nodes: inputs linked
 * to source, where the node's Vector input comes from, or to the UV output of a Texture Coordinate
 * or UV Map node, or to an attribute with the UVs in use, or unlinked UV inputs. */
bool reads_uv(const ShaderInput *in,
              const ParallaxOcclusionNode *pom,
              const ShaderOutput *source)
{
  if (!in->link) {
    return in->flags() & SocketType::LINK_TEXTURE_UV;
  }
  const NodeType *type = in->link->parent->type;
  return in->link == source ||
         ((type == TextureCoordinateNode::get_node_type() || type == UVMapNode::get_node_type()) &&
          in->link->name() == "UV") ||
         is_uv_attribute(in->link->parent, pom, source);
}

/* The nodes linked to an input, up to the inputs that read other texture coordinates. */
void find_dependencies(ShaderNodeSet &dependencies,
                       ShaderInput *input,
                       const ParallaxOcclusionNode *pom,
                       const ShaderOutput *source)
{
  ShaderNode *node = input->link ? input->link->parent : nullptr;
  if (node && !dependencies.contains(node)) {
    for (ShaderInput *in : node->inputs) {
      if (!reads_uv(in, pom, source)) {
        find_dependencies(dependencies, in, pom, source);
      }
    }
    dependencies.insert(node);
  }
}

void expand(ShaderGraph *graph, ParallaxOcclusionNode *pom)
{
  ShaderOutput *out = pom->output("Vector");
  ShaderOutput *insideOut = pom->output("Inside");
  if (out->links.empty() && insideOut->links.empty()) {
    return;
  }
  ShaderInput *heightIn = pom->input("Height");
  ShaderInput *vectorIn = pom->input("Vector");
  ShaderInput *depthIn = pom->input("Depth");
  /* Parallax Occlusion nodes among the height nodes first: their copies would never expand. */
  ShaderNodeSet upstream;
  find_dependencies(upstream, heightIn, pom, find_source(vectorIn));
  for (ShaderNode *node : upstream) {
    if (node->type == ParallaxOcclusionNode::get_node_type()) {
      expand(graph, static_cast<ParallaxOcclusionNode *>(node));
    }
  }
  /* Each step copies the nodes linked to Height. */
  const int steps = clamp(pom->get_steps(), 1, 64);
  const float layer = 1.0f / float(steps);

  /* Unlinked: the UVs of the UV map of the tangent frame. */
  ShaderOutput *uv0 = vectorIn->link;
  if (!uv0 && !pom->get_uv_map().empty()) {
    UVMapNode *uvMap = graph->create_node<UVMapNode>();
    uvMap->set_attribute(pom->get_uv_map());
    uv0 = uvMap->output("UV");
  }
  else if (!uv0) {
    uv0 = graph->create_node<TextureCoordinateNode>()->output("UV");
  }

  /* View direction in the tangent space of the UV map. Normal Map nodes give the tangent and the
   * bitangent with its sign, like normal maps use them. */
  GeometryNode *geometry = graph->create_node<GeometryNode>();
  const auto axis = [&](const float3 color) {
    NormalMapNode *node = graph->create_node<NormalMapNode>();
    node->set_space(NODE_NORMAL_MAP_TANGENT);
    node->set_attribute(pom->get_uv_map());
    node->set_color(color);
    return node->output("Normal");
  };
  const auto dot = [&](ShaderOutput *a, ShaderOutput *b) {
    return vector_math(graph, NODE_VECTOR_MATH_DOT_PRODUCT, a, b, 0.0f, 1.0f, "Value");
  };
  ShaderOutput *incoming = geometry->output("Incoming");
  /* Limits the shift at grazing angles. */
  ShaderOutput *vz = math(
      graph, NODE_MATH_MAXIMUM, dot(incoming, geometry->output("Normal")), 0.05f);
  CombineXYZNode *view = graph->create_node<CombineXYZNode>();
  graph->connect(
      math(graph, NODE_MATH_DIVIDE, dot(incoming, axis(make_float3(1.0f, 0.5f, 0.5f))), vz),
      view->input("X"));
  graph->connect(
      math(graph, NODE_MATH_DIVIDE, dot(incoming, axis(make_float3(0.5f, 1.0f, 0.5f))), vz),
      view->input("Y"));
  /* Texture coordinate shift at the deepest point, away from the viewer. */
  ShaderOutput *shift = vector_math(graph,
                                    NODE_VECTOR_MATH_SCALE,
                                    view->output("Vector"),
                                    0.0f,
                                    0.0f,
                                    depthIn->link ? Value(depthIn->link) :
                                                    Value(pom->get_depth()));

  /* Copies of the height nodes reading other texture coordinates. */
  const ShaderOutput *source = find_source(vectorIn);
  ShaderNodeSet dependencies;
  find_dependencies(dependencies, heightIn, pom, source);
  const auto height = [&](ShaderOutput *uv) -> Value {
    if (!heightIn->link) {
      return pom->get_height();
    }
    ShaderNodeMap copies;
    for (ShaderNode *node : dependencies) {
      copies[node] = node->clone(graph);
    }
    for (ShaderNode *node : dependencies) {
      for (ShaderInput *in : node->inputs) {
        ShaderInput *copy = copies[node]->input(in->name());
        if (reads_uv(in, pom, source)) {
          graph->connect(uv, copy);
        }
        else if (in->link) {
          graph->connect(copies[in->link->parent]->output(in->link->name()), copy);
        }
      }
    }
    return copies[heightIn->link->parent]->output(heightIn->link->name());
  };

  /* Depth below the surface minus the depth of the height field at layer i: positive above it.
   * Heights below 0 are the deepest point. */
  const auto above = [&](const int i) {
    ShaderOutput *uv = vector_math(
        graph, NODE_VECTOR_MATH_MULTIPLY_ADD, shift, make_float3(-i * layer), uv0);
    return math(graph,
                NODE_MATH_SUBTRACT,
                1.0f - i * layer,
                math(graph, NODE_MATH_MAXIMUM, height(uv), 0.0f));
  };
  constexpr float epsilon = 1e-5f; /* A height of exactly 0 is hit at the last layer. */
  ShaderOutput *previous = above(0);
  ShaderOutput *found = math(graph, NODE_MATH_LESS_THAN, previous, epsilon);
  Value hit = 0.0f; /* Depth of the first hit, 0 to 1. */
  for (int i = 1; i <= steps; ++i) {
    ShaderOutput *current = above(i);
    ShaderOutput *foundNow = math(
        graph, NODE_MATH_MAXIMUM, found, math(graph, NODE_MATH_LESS_THAN, current, epsilon));
    ShaderOutput *first = math(graph, NODE_MATH_SUBTRACT, foundNow, found);
    /* Linear refinement between the layers above and below the height field. */
    ShaderOutput *t = math(
        graph, NODE_MATH_DIVIDE, previous, math(graph, NODE_MATH_SUBTRACT, previous, current));
    ShaderOutput *depth = math(graph, NODE_MATH_MULTIPLY_ADD, t, layer, (i - 1) * layer);
    hit = math(graph, NODE_MATH_MULTIPLY_ADD, first, depth, hit);
    found = foundNow;
    previous = current;
  }

  ShaderOutput *result = vector_math(graph,
                                     NODE_VECTOR_MATH_MULTIPLY_ADD,
                                     shift,
                                     math(graph, NODE_MATH_MULTIPLY, hit, -1.0f),
                                     uv0);
  const auto relink = [&](ShaderOutput *from, ShaderOutput *to) {
    const vector<ShaderInput *> links = from->links;
    for (ShaderInput *in : links) {
      graph->disconnect(in);
      graph->connect(to, in);
    }
  };
  relink(out, result);

  if (!insideOut->links.empty()) {
    /* The ray always hits, at the latest the deepest point, and its texture coordinates move on a
     * line: a hit in the rectangle means that the ray did not leave the rectangle before. */
    const auto value = [&](const char *name, const float3 constant) {
      ShaderInput *in = pom->input(name);
      return in->link ? Value(in->link) : Value(constant);
    };
    SeparateXYZNode *margin = graph->create_node<SeparateXYZNode>();
    graph->connect(vector_math(graph,
                               NODE_VECTOR_MATH_MINIMUM,
                               vector_math(graph,
                                           NODE_VECTOR_MATH_SUBTRACT,
                                           result,
                                           value("Cut Min", pom->get_cut_min())),
                               vector_math(graph,
                                           NODE_VECTOR_MATH_SUBTRACT,
                                           value("Cut Max", pom->get_cut_max()),
                                           result)),
                   margin->input("Vector"));
    relink(insideOut,
           math(graph,
                NODE_MATH_GREATER_THAN,
                math(graph, NODE_MATH_MINIMUM, margin->output("X"), margin->output("Y")),
                0.0f));
  }
}

}  // namespace

void expand_parallax_occlusion(ShaderGraph *graph)
{
  vector<ParallaxOcclusionNode *> nodes;
  for (ShaderNode *node : graph->nodes) {
    if (node->type == ParallaxOcclusionNode::get_node_type()) {
      nodes.push_back(static_cast<ParallaxOcclusionNode *>(node));
    }
  }
  for (ParallaxOcclusionNode *node : nodes) {
    expand(graph, node);
  }
}

CCL_NAMESPACE_END
