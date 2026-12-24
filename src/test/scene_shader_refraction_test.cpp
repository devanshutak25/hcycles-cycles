/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"

CCL_NAMESPACE_BEGIN

namespace {

void connect_surface(ShaderGraph &graph, ShaderNode *node, const char *output)
{
  graph.connect(node->output(output), graph.output()->input("Surface"));
}

}  // namespace

TEST(ShaderRefraction, no_surface)
{
  ShaderGraph graph;
  /* Not connected: does not count. */
  graph.create_node<GlassBsdfNode>();
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_NONE);
}

TEST(ShaderRefraction, principled)
{
  ShaderGraph graph;
  PrincipledBsdfNode *node = graph.create_node<PrincipledBsdfNode>();
  connect_surface(graph, node, "BSDF");
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_NONE);
  node->set_transmission_weight(0.5f);
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_MANIFOLD);
  node->set_thin_wall(true);
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_PATH_TRACED);
  /* Metal has no transmission. */
  node->set_metallic(1.0f);
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_NONE);
}

TEST(ShaderRefraction, principled_textured_weight)
{
  ShaderGraph graph;
  PrincipledBsdfNode *node = graph.create_node<PrincipledBsdfNode>();
  connect_surface(graph, node, "BSDF");
  graph.connect(graph.create_node<ValueNode>()->output("Value"),
                node->input("Transmission Weight"));
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_MANIFOLD);
}

TEST(ShaderRefraction, principled_own_transmission_roughness)
{
  ShaderGraph graph;
  PrincipledBsdfNode *node = graph.create_node<PrincipledBsdfNode>();
  connect_surface(graph, node, "BSDF");
  node->set_transmission_weight(1.0f);
  node->set_roughness(0.3f);
  node->set_transmission_roughness(0.1f);
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_PATH_TRACED);
  node->set_transmission_roughness(0.3f);
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_MANIFOLD);
  ValueNode *value = graph.create_node<ValueNode>();
  graph.connect(value->output("Value"), node->input("Roughness"));
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_PATH_TRACED);
  graph.connect(value->output("Value"), node->input("Transmission Roughness"));
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_MANIFOLD);
}

TEST(ShaderRefraction, openpbr)
{
  ShaderGraph graph;
  OpenPBRBsdfNode *node = graph.create_node<OpenPBRBsdfNode>();
  connect_surface(graph, node, "BSDF");
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_NONE);
  node->set_transmission_weight(1.0f);
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_MANIFOLD);
  node->set_geometry_thin_walled(true);
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_PATH_TRACED);
}

TEST(ShaderRefraction, dispersion)
{
  ShaderGraph graph;
  PrincipledBsdfNode *node = graph.create_node<PrincipledBsdfNode>();
  connect_surface(graph, node, "BSDF");
  node->set_transmission_weight(1.0f);
  node->set_transmission_dispersion_scale(1.0f);
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_PATH_TRACED);

  ShaderGraph glass_graph;
  GlassBsdfNode *glass = glass_graph.create_node<GlassBsdfNode>();
  connect_surface(glass_graph, glass, "BSDF");
  EXPECT_EQ(glass_graph.get_refraction(), SHADER_REFRACTION_MANIFOLD);
  glass->set_dispersion_scale(1.0f);
  EXPECT_EQ(glass_graph.get_refraction(), SHADER_REFRACTION_PATH_TRACED);
}

TEST(ShaderRefraction, strongest_of_mixed_closures)
{
  ShaderGraph graph;
  MixClosureNode *mix = graph.create_node<MixClosureNode>();
  AddClosureNode *add = graph.create_node<AddClosureNode>();
  PrincipledBsdfNode *thin = graph.create_node<PrincipledBsdfNode>();
  thin->set_transmission_weight(1.0f);
  thin->set_thin_wall(true);
  graph.connect(graph.create_node<DiffuseBsdfNode>()->output("BSDF"), mix->input("Closure1"));
  graph.connect(add->output("Closure"), mix->input("Closure2"));
  graph.connect(thin->output("BSDF"), add->input("Closure1"));
  connect_surface(graph, mix, "Closure");
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_PATH_TRACED);
  graph.connect(graph.create_node<RefractionBsdfNode>()->output("BSDF"), add->input("Closure2"));
  EXPECT_EQ(graph.get_refraction(), SHADER_REFRACTION_MANIFOLD);
}

CCL_NAMESPACE_END
