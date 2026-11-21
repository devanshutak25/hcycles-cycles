/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "scene/shader_nodes_mx.h"

#include "scene/osl.h"
#include "scene/svm.h"

CCL_NAMESPACE_BEGIN

/* MaterialX Noise */

NODE_DEFINE(MxNoiseNode)
{
  NodeType *type = NodeType::add("mx_noise", create, NodeType::SHADER);

  static NodeEnum type_enum;
  type_enum.insert("perlin", NODE_MX_NOISE_PERLIN);
  type_enum.insert("fractal", NODE_MX_NOISE_FRACTAL);
  type_enum.insert("cell", NODE_MX_NOISE_CELL);
  type_enum.insert("worley", NODE_MX_NOISE_WORLEY);
  SOCKET_ENUM(noise_type, "Type", type_enum, NODE_MX_NOISE_PERLIN);

  static NodeEnum dimensions_enum;
  dimensions_enum.insert("2D", 2);
  dimensions_enum.insert("3D", 3);
  SOCKET_ENUM(dimensions, "Dimensions", dimensions_enum, 3);

  static NodeEnum style_enum;
  style_enum.insert("distance", 0);
  style_enum.insert("solid", 1);
  SOCKET_ENUM(style, "Style", style_enum, 0);

  SOCKET_IN_POINT(position, "Position", zero_float3(), SocketType::LINK_TEXTURE_GENERATED);
  SOCKET_IN_FLOAT(octaves, "Octaves", 3.0f);
  SOCKET_IN_FLOAT(lacunarity, "Lacunarity", 2.0f);
  SOCKET_IN_FLOAT(diminish, "Diminish", 0.5f);
  SOCKET_IN_FLOAT(jitter, "Jitter", 1.0f);

  SOCKET_OUT_FLOAT(value, "Value");
  SOCKET_OUT_VECTOR(vector, "Vector");

  return type;
}

MxNoiseNode::MxNoiseNode() : ShaderNode(get_node_type()) {}

void MxNoiseNode::compile(SVMCompiler &compiler)
{
  compiler.add_node(this,
                    NODE_MX_NOISE,
                    SVMNodeMxNoise{
                        .noise_type = noise_type,
                        .dimensions = uint(dimensions),
                        .style = uint(style),
                        .position = compiler.input_float3("Position"),
                        .octaves = compiler.input_float("Octaves"),
                        .lacunarity = compiler.input_float("Lacunarity"),
                        .diminish = compiler.input_float("Diminish"),
                        .jitter = compiler.input_float("Jitter"),
                        .value_offset = compiler.output("Value"),
                        .vector_offset = compiler.output("Vector"),
                    });
}

void MxNoiseNode::compile(OSLCompiler &compiler)
{
  compiler.parameter(this, "noise_type");
  compiler.parameter(this, "dimensions");
  compiler.parameter(this, "style");
  compiler.add(this, "node_mx_noise");
}

/* MaterialX Flake */

NODE_DEFINE(MxFlakeNode)
{
  NodeType *type = NodeType::add("mx_flake", create, NodeType::SHADER);

  SOCKET_IN_FLOAT(size, "Size", 0.01f);
  SOCKET_IN_FLOAT(roughness, "Roughness", 0.1f);
  SOCKET_IN_FLOAT(coverage, "Coverage", 0.5f);
  SOCKET_IN_POINT(position, "Position", zero_float3(), SocketType::LINK_TEXTURE_GENERATED);
  SOCKET_IN_NORMAL(normal, "Normal", make_float3(0.0f, 0.0f, 1.0f), SocketType::LINK_NORMAL);
  SOCKET_IN_VECTOR(tangent, "Tangent", make_float3(1.0f, 0.0f, 0.0f), SocketType::LINK_TANGENT);
  /* Zero: cross(Normal, Tangent). */
  SOCKET_IN_VECTOR(bitangent, "Bitangent", zero_float3());

  SOCKET_OUT_FLOAT(id, "ID");
  SOCKET_OUT_FLOAT(rand, "Rand");
  SOCKET_OUT_FLOAT(presence, "Presence");
  SOCKET_OUT_NORMAL(flake_normal, "Flake Normal");

  return type;
}

MxFlakeNode::MxFlakeNode() : ShaderNode(get_node_type()) {}

void MxFlakeNode::compile(SVMCompiler &compiler)
{
  compiler.add_node(this,
                    NODE_MX_FLAKE,
                    SVMNodeMxFlake{
                        .size = compiler.input_float("Size"),
                        .roughness = compiler.input_float("Roughness"),
                        .coverage = compiler.input_float("Coverage"),
                        .position = compiler.input_float3("Position"),
                        .normal = compiler.input_float3("Normal"),
                        .tangent = compiler.input_float3("Tangent"),
                        .bitangent = compiler.input_float3("Bitangent"),
                        .id_offset = compiler.output("ID"),
                        .rand_offset = compiler.output("Rand"),
                        .presence_offset = compiler.output("Presence"),
                        .normal_offset = compiler.output("Flake Normal"),
                    });
}

void MxFlakeNode::compile(OSLCompiler &compiler)
{
  compiler.add(this, "node_mx_flake");
}

/* MaterialX / Karma Hex Tiling */

NODE_DEFINE(MxHextileNode)
{
  NodeType *type = NodeType::add("mx_hextile", create, NodeType::SHADER);

  static NodeEnum mode_enum;
  mode_enum.insert("materialx", NODE_MX_HEXTILE_MATERIALX);
  mode_enum.insert("karma", NODE_MX_HEXTILE_KARMA);
  SOCKET_ENUM(mode, "Mode", mode_enum, NODE_MX_HEXTILE_MATERIALX);

  SOCKET_IN_POINT(vector, "Vector", zero_float3(), SocketType::LINK_TEXTURE_UV);
  SOCKET_IN_FLOAT(rotation, "Rotation", 1.0f);
  SOCKET_IN_VECTOR(rotation_range, "Rotation Range", make_float3(0.0f, 360.0f, 0.0f));
  SOCKET_IN_FLOAT(rand_rotation, "Rand Rotation", 0.5f);
  SOCKET_IN_FLOAT(scale, "Scale", 1.0f);
  SOCKET_IN_VECTOR(scale_range, "Scale Range", make_float3(0.5f, 2.0f, 0.0f));
  SOCKET_IN_FLOAT(rand_scale, "Rand Scale", 0.0f);
  SOCKET_IN_FLOAT(offset, "Offset", 1.0f);
  SOCKET_IN_VECTOR(offset_range, "Offset Range", make_float3(0.0f, 1.0f, 0.0f));
  SOCKET_IN_FLOAT(seed, "Seed", 0.0f);
  SOCKET_IN_FLOAT(direction_angle, "Direction Angle", 0.0f);
  SOCKET_IN_VECTOR(luminance, "Luminance", one_float3());
  SOCKET_IN_FLOAT(falloff, "Falloff", 0.5f);
  SOCKET_IN_FLOAT(falloff_contrast, "Falloff Contrast", 0.5f);
  SOCKET_IN_FLOAT(exponent, "Exponent", 7.0f);

  SOCKET_OUT_POINT(coord1, "Coord1");
  SOCKET_OUT_POINT(coord2, "Coord2");
  SOCKET_OUT_POINT(coord3, "Coord3");
  SOCKET_OUT_VECTOR(weights, "Weights");
  SOCKET_OUT_VECTOR(rotations, "Rotations");
  SOCKET_OUT_VECTOR(blend, "Blend");
  SOCKET_OUT_VECTOR(hex_weights, "Hex Weights");

  return type;
}

MxHextileNode::MxHextileNode() : ShaderNode(get_node_type()) {}

void MxHextileNode::compile(SVMCompiler &compiler)
{
  compiler.add_node(this,
                    NODE_MX_HEXTILE,
                    SVMNodeMxHextile{
                        .mode = mode,
                        .vector = compiler.input_float3("Vector"),
                        .rotation = compiler.input_float("Rotation"),
                        .rotation_range = compiler.input_float3("Rotation Range"),
                        .rand_rotation = compiler.input_float("Rand Rotation"),
                        .scale = compiler.input_float("Scale"),
                        .scale_range = compiler.input_float3("Scale Range"),
                        .rand_scale = compiler.input_float("Rand Scale"),
                        .offset = compiler.input_float("Offset"),
                        .offset_range = compiler.input_float3("Offset Range"),
                        .seed = compiler.input_float("Seed"),
                        .direction_angle = compiler.input_float("Direction Angle"),
                        .luminance = compiler.input_float3("Luminance"),
                        .falloff = compiler.input_float("Falloff"),
                        .falloff_contrast = compiler.input_float("Falloff Contrast"),
                        .exponent = compiler.input_float("Exponent"),
                        .coord1_offset = compiler.output("Coord1"),
                        .coord2_offset = compiler.output("Coord2"),
                        .coord3_offset = compiler.output("Coord3"),
                        .weights_offset = compiler.output("Weights"),
                        .rotations_offset = compiler.output("Rotations"),
                        .blend_offset = compiler.output("Blend"),
                        .hex_weights_offset = compiler.output("Hex Weights"),
                    });
}

void MxHextileNode::compile(OSLCompiler &compiler)
{
  compiler.parameter(this, "mode");
  compiler.add(this, "node_mx_hextile");
}

CCL_NAMESPACE_END
