/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"

CCL_NAMESPACE_BEGIN

/* Helpers for the delegate nodes that expand into standard nodes. */

/* A node input: linked to an output, or a constant. */
struct Value {
  ShaderOutput *link = nullptr;
  float3 value = zero_float3();
  Value(ShaderOutput *link) : link(link) {}
  Value(const float value) : value(make_float3(value)) {}
  Value(const float3 value) : value(value) {}
};

inline void set_input(ShaderGraph *graph, ShaderInput *input, const Value &v)
{
  if (v.link) {
    graph->connect(v.link, input);
  }
  else if (input->type() == SocketType::FLOAT) {
    input->set(v.value.x);
  }
  else {
    input->set(v.value);
  }
}

inline ShaderOutput *math(ShaderGraph *graph,
                          const NodeMathType type,
                          const Value &a,
                          const Value &b,
                          const Value &c = 0.0f)
{
  MathNode *node = graph->create_node<MathNode>();
  node->set_math_type(type);
  set_input(graph, node->input("Value1"), a);
  set_input(graph, node->input("Value2"), b);
  set_input(graph, node->input("Value3"), c);
  return node->output("Value");
}

inline ShaderOutput *vector_math(ShaderGraph *graph,
                                 const NodeVectorMathType type,
                                 const Value &a,
                                 const Value &b,
                                 const Value &c = 0.0f,
                                 const Value &scale = 1.0f,
                                 const char *output = "Vector")
{
  VectorMathNode *node = graph->create_node<VectorMathNode>();
  node->set_math_type(type);
  set_input(graph, node->input("Vector1"), a);
  set_input(graph, node->input("Vector2"), b);
  set_input(graph, node->input("Vector3"), c);
  set_input(graph, node->input("Scale"), scale);
  return node->output(output);
}

CCL_NAMESPACE_END
