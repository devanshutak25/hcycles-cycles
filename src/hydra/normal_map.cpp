/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/normal_map.h"

CCL_NAMESPACE_BEGIN

TangentFrame uv_tangent_frame(ShaderGraph *graph)
{
  const auto transform = [&](ShaderOutput *v,
                             const NodeVectorTransformType type,
                             const NodeVectorTransformConvertSpace from,
                             const NodeVectorTransformConvertSpace to) {
    VectorTransformNode *node = graph->create_node<VectorTransformNode>();
    node->set_transform_type(type);
    node->set_convert_from(from);
    node->set_convert_to(to);
    graph->connect(v, node->input("Vector"));
    return node->output("Vector");
  };
  const auto attribute = [&](const char *name, const char *output) {
    AttributeNode *node = graph->create_node<AttributeNode>();
    node->set_attribute(ustring(name));
    return node->output(output);
  };

  GeometryNode *geometry = graph->create_node<GeometryNode>();
  ShaderOutput *const normal = geometry->output("Normal");
  const auto to_world = [&](ShaderOutput *v) {
    return transform(v,
                     NODE_VECTOR_TRANSFORM_TYPE_VECTOR,
                     NODE_VECTOR_TRANSFORM_CONVERT_SPACE_OBJECT,
                     NODE_VECTOR_TRANSFORM_CONVERT_SPACE_WORLD);
  };

  TangentFrame frame;
  frame.normal = normal;
  frame.uv_sign = math(graph,
                       NODE_MATH_MULTIPLY_ADD,
                       math(graph, NODE_MATH_LESS_THAN, attribute("tangent_sign", "Fac"), 0.0f),
                       -2.0f,
                       1.0f);

  ShaderOutput *const object_tangent = attribute("tangent", "Vector");
  /* Perpendicular to the normal and to each other in world space. */
  ShaderOutput *const bitangent = vector_math(
      graph,
      NODE_VECTOR_MATH_NORMALIZE,
      vector_math(graph, NODE_VECTOR_MATH_CROSS_PRODUCT, normal, to_world(object_tangent)),
      0.0f);
  ShaderOutput *const tangent = vector_math(
      graph, NODE_VECTOR_MATH_CROSS_PRODUCT, bitangent, normal);
  /* Mirroring transforms keep the side that the bitangent has in object space. */
  ShaderOutput *const object_bitangent = vector_math(
      graph,
      NODE_VECTOR_MATH_CROSS_PRODUCT,
      transform(normal,
                NODE_VECTOR_TRANSFORM_TYPE_NORMAL,
                NODE_VECTOR_TRANSFORM_CONVERT_SPACE_WORLD,
                NODE_VECTOR_TRANSFORM_CONVERT_SPACE_OBJECT),
      object_tangent);
  frame.object_sign = math(graph,
                           NODE_MATH_SIGN,
                           vector_math(graph,
                                       NODE_VECTOR_MATH_DOT_PRODUCT,
                                       bitangent,
                                       to_world(object_bitangent),
                                       0.0f,
                                       1.0f,
                                       "Value"),
                           0.0f);
  frame.bitangent = vector_math(graph,
                                NODE_VECTOR_MATH_SCALE,
                                bitangent,
                                0.0f,
                                0.0f,
                                math(graph, NODE_MATH_MULTIPLY, frame.uv_sign, frame.object_sign));
  /* The bitangent follows the normal on back faces, Karma turns the tangent too. */
  frame.tangent = vector_math(
      graph,
      NODE_VECTOR_MATH_SCALE,
      tangent,
      0.0f,
      0.0f,
      math(graph, NODE_MATH_MULTIPLY_ADD, geometry->output("Backfacing"), -2.0f, 1.0f));
  return frame;
}

ShaderOutput *tangent_normal_map(ShaderGraph *graph,
                                 const Value &map,
                                 const Value &scale,
                                 const Value &tangent,
                                 const Value &bitangent,
                                 const Value &normal)
{
  /* 2 map - 1, or (0, 0, 1) for black. */
  ShaderOutput *const black = math(
      graph,
      NODE_MATH_LESS_THAN,
      vector_math(graph, NODE_VECTOR_MATH_DOT_PRODUCT, map, map, 0.0f, 1.0f, "Value"),
      1e-8f);
  ShaderOutput *decoded = vector_math(
      graph,
      NODE_VECTOR_MATH_MULTIPLY_ADD,
      map,
      2.0f,
      vector_math(
          graph, NODE_VECTOR_MATH_MULTIPLY_ADD, black, make_float3(1.0f, 1.0f, 2.0f), -1.0f));
  decoded = vector_math(graph, NODE_VECTOR_MATH_MULTIPLY, decoded, scale);
  SeparateXYZNode *separate = graph->create_node<SeparateXYZNode>();
  graph->connect(decoded, separate->input("Vector"));

  ShaderOutput *sum = vector_math(
      graph, NODE_VECTOR_MATH_SCALE, tangent, 0.0f, 0.0f, separate->output("X"));
  sum = vector_math(graph, NODE_VECTOR_MATH_MULTIPLY_ADD, bitangent, separate->output("Y"), sum);
  sum = vector_math(graph, NODE_VECTOR_MATH_MULTIPLY_ADD, normal, separate->output("Z"), sum);
  return vector_math(graph, NODE_VECTOR_MATH_NORMALIZE, sum, 0.0f);
}

CCL_NAMESPACE_END
