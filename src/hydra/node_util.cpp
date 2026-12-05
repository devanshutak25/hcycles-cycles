/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/node_util.h"
#include "hydra/enum_tokens.h"
#include "hydra/material.h"
#include "kernel/types.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "util/string.h"
#include "util/transform.h"

#include <pxr/base/gf/matrix3d.h>
#include <pxr/base/gf/matrix3f.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/math.h>
#include <pxr/base/gf/matrix4f.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/vt/array.h>
#include <pxr/usd/sdf/assetPath.h>

#include <algorithm>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

/* Set by a failed conversion, warned about by SetNodeValue with the node and socket. */
thread_local bool t_conversionFailed = false;

template<typename DstType> DstType convertToCycles(const VtValue &value)
{
  if (value.IsHolding<DstType>()) {
    return value.UncheckedGet<DstType>();
  }

  const VtValue castedValue = VtValue::Cast<DstType>(value);
  if (castedValue.IsHolding<DstType>()) {
    return castedValue.UncheckedGet<DstType>();
  }

  t_conversionFailed = true;
  return DstType(0);
}

template<> float2 convertToCycles<float2>(const VtValue &value)
{
  const GfVec2f convertedValue = convertToCycles<GfVec2f>(value);
  return make_float2(convertedValue[0], convertedValue[1]);
}

template<> float3 convertToCycles<float3>(const VtValue &value)
{
  if (value.IsHolding<GfVec3f>()) {
    const GfVec3f convertedValue = value.UncheckedGet<GfVec3f>();
    return make_float3(convertedValue[0], convertedValue[1], convertedValue[2]);
  }
  if (value.IsHolding<GfVec4f>()) {
    const GfVec4f convertedValue = value.UncheckedGet<GfVec4f>();
    return make_float3(convertedValue[0], convertedValue[1], convertedValue[2]);
  }

  if (value.CanCast<GfVec3f>()) {
    const GfVec3f convertedValue = VtValue::Cast<GfVec3f>(value).UncheckedGet<GfVec3f>();
    return make_float3(convertedValue[0], convertedValue[1], convertedValue[2]);
  }
  if (value.CanCast<GfVec4f>()) {
    const GfVec4f convertedValue = VtValue::Cast<GfVec4f>(value).UncheckedGet<GfVec4f>();
    return make_float3(convertedValue[0], convertedValue[1], convertedValue[2]);
  }

  t_conversionFailed = true;
  return zero_float3();
}

template<> ustring convertToCycles<ustring>(const VtValue &value)
{
  if (value.IsHolding<TfToken>()) {
    return ustring(value.UncheckedGet<TfToken>().GetString());
  }
  if (value.IsHolding<std::string>()) {
    return ustring(value.UncheckedGet<std::string>());
  }
  if (value.IsHolding<SdfAssetPath>()) {
    /* The authored path when it does not resolve (a missing file), like MaterialX. */
    const SdfAssetPath &path = value.UncheckedGet<SdfAssetPath>();
    const std::string &resolvedPath = path.GetResolvedPath();
    return ustring(resolvedPath.empty() ? path.GetAssetPath() : resolvedPath);
  }

  if (value.CanCast<TfToken>()) {
    return convertToCycles<ustring>(VtValue::Cast<TfToken>(value));
  }
  if (value.CanCast<std::string>()) {
    return convertToCycles<ustring>(VtValue::Cast<std::string>(value));
  }
  if (value.CanCast<SdfAssetPath>()) {
    return convertToCycles<ustring>(VtValue::Cast<SdfAssetPath>(value));
  }

  t_conversionFailed = true;
  return ustring();
}

template<typename Matrix>
Transform convertMatrixToCycles(
    const typename std::enable_if<Matrix::numRows == 3 && Matrix::numColumns == 3, Matrix>::type
        &matrix)
{
  return make_transform(matrix[0][0],
                        matrix[1][0],
                        matrix[2][0],
                        0,
                        matrix[0][1],
                        matrix[1][1],
                        matrix[2][1],
                        0,
                        matrix[0][2],
                        matrix[1][2],
                        matrix[2][2],
                        0);
}

template<typename Matrix>
Transform convertMatrixToCycles(
    const typename std::enable_if<Matrix::numRows == 4 && Matrix::numColumns == 4, Matrix>::type
        &matrix)
{
  return make_transform(matrix[0][0],
                        matrix[1][0],
                        matrix[2][0],
                        matrix[3][0],
                        matrix[0][1],
                        matrix[1][1],
                        matrix[2][1],
                        matrix[3][1],
                        matrix[0][2],
                        matrix[1][2],
                        matrix[2][2],
                        matrix[3][2]);
}

template<> Transform convertToCycles<Transform>(const VtValue &value)
{
  if (value.IsHolding<GfMatrix4f>()) {
    return convertMatrixToCycles<GfMatrix4f>(value.UncheckedGet<GfMatrix4f>());
  }
  if (value.IsHolding<GfMatrix3f>()) {
    return convertMatrixToCycles<GfMatrix3f>(value.UncheckedGet<GfMatrix3f>());
  }
  if (value.IsHolding<GfMatrix4d>()) {
    return convertMatrixToCycles<GfMatrix4d>(value.UncheckedGet<GfMatrix4d>());
  }
  if (value.IsHolding<GfMatrix3d>()) {
    return convertMatrixToCycles<GfMatrix3d>(value.UncheckedGet<GfMatrix3d>());
  }

  if (value.CanCast<GfMatrix4f>()) {
    return convertToCycles<Transform>(VtValue::Cast<GfMatrix4f>(value));
  }
  if (value.CanCast<GfMatrix3f>()) {
    return convertToCycles<Transform>(VtValue::Cast<GfMatrix3f>(value));
  }
  if (value.CanCast<GfMatrix4d>()) {
    return convertToCycles<Transform>(VtValue::Cast<GfMatrix4d>(value));
  }
  if (value.CanCast<GfMatrix3d>()) {
    return convertToCycles<Transform>(VtValue::Cast<GfMatrix3d>(value));
  }

  t_conversionFailed = true;
  return transform_identity();
}

template<typename DstType, typename SrcType = DstType>
array<DstType> convertToCyclesArray(const VtValue &value)
{
  static_assert(sizeof(DstType) == sizeof(SrcType),
                "Size mismatch between VtArray and array base type");

  using SrcArray = VtArray<SrcType>;

  if (value.IsHolding<SrcArray>()) {
    const auto &valueData = value.UncheckedGet<SrcArray>();
    array<DstType> cyclesArray;
    cyclesArray.resize(valueData.size());
    std::memcpy(cyclesArray.data(), valueData.data(), valueData.size() * sizeof(DstType));
    return cyclesArray;
  }

  if (value.CanCast<SrcArray>()) {
    const VtValue castedValue = VtValue::Cast<SrcArray>(value);
    const auto &valueData = castedValue.UncheckedGet<SrcArray>();
    array<DstType> cyclesArray;
    cyclesArray.resize(valueData.size());
    std::memcpy(cyclesArray.data(), valueData.data(), valueData.size() * sizeof(DstType));
    return cyclesArray;
  }

  return array<DstType>();
}

template<> array<packed_float3> convertToCyclesArray<packed_float3, GfVec3f>(const VtValue &value)
{
  if (value.IsHolding<VtVec3fArray>()) {
    const auto &valueData = value.UncheckedGet<VtVec3fArray>();
    array<packed_float3> cyclesArray;
    cyclesArray.reserve(valueData.size());
    for (const GfVec3f &vec : valueData) {
      cyclesArray.push_back_reserved(make_float3(vec[0], vec[1], vec[2]));
    }
    return cyclesArray;
  }
  if (value.IsHolding<VtVec4fArray>()) {
    const auto &valueData = value.UncheckedGet<VtVec4fArray>();
    array<packed_float3> cyclesArray;
    cyclesArray.reserve(valueData.size());
    for (const GfVec4f &vec : valueData) {
      cyclesArray.push_back_reserved(make_float3(vec[0], vec[1], vec[2]));
    }
    return cyclesArray;
  }

  if (value.CanCast<VtVec3fArray>()) {
    return convertToCyclesArray<packed_float3, GfVec3f>(VtValue::Cast<VtVec3fArray>(value));
  }
  if (value.CanCast<VtVec4fArray>()) {
    return convertToCyclesArray<packed_float3, GfVec3f>(VtValue::Cast<VtVec4fArray>(value));
  }

  return array<packed_float3>();
}

template<> array<ustring> convertToCyclesArray<ustring, void>(const VtValue &value)
{
  using SdfPathArray = VtArray<SdfAssetPath>;

  if (value.IsHolding<VtStringArray>()) {
    const auto &valueData = value.UncheckedGet<VtStringArray>();
    array<ustring> cyclesArray;
    cyclesArray.reserve(valueData.size());
    for (const auto &element : valueData) {
      cyclesArray.push_back_reserved(ustring(element));
    }
    return cyclesArray;
  }
  if (value.IsHolding<VtTokenArray>()) {
    const auto &valueData = value.UncheckedGet<VtTokenArray>();
    array<ustring> cyclesArray;
    cyclesArray.reserve(valueData.size());
    for (const auto &element : valueData) {
      cyclesArray.push_back_reserved(ustring(element.GetString()));
    }
    return cyclesArray;
  }
  if (value.IsHolding<SdfPathArray>()) {
    const auto &valueData = value.UncheckedGet<SdfPathArray>();
    array<ustring> cyclesArray;
    cyclesArray.reserve(valueData.size());
    for (const auto &element : valueData) {
      cyclesArray.push_back_reserved(ustring(element.GetResolvedPath()));
    }
    return cyclesArray;
  }

  if (value.CanCast<VtStringArray>()) {
    return convertToCyclesArray<ustring, void>(VtValue::Cast<VtStringArray>(value));
  }
  if (value.CanCast<VtTokenArray>()) {
    return convertToCyclesArray<ustring, void>(VtValue::Cast<VtTokenArray>(value));
  }
  if (value.CanCast<SdfPathArray>()) {
    return convertToCyclesArray<ustring, void>(VtValue::Cast<SdfPathArray>(value));
  }

  t_conversionFailed = true;
  return array<ustring>();
}

template<typename MatrixArray> array<Transform> convertToCyclesTransformArray(const VtValue &value)
{
  assert(value.IsHolding<MatrixArray>());

  const auto &valueData = value.UncheckedGet<MatrixArray>();
  array<Transform> cyclesArray;
  cyclesArray.reserve(valueData.size());
  for (const auto &element : valueData) {
    cyclesArray.push_back_reserved(
        convertMatrixToCycles<typename MatrixArray::value_type>(element));
  }
  return cyclesArray;
}

template<> array<Transform> convertToCyclesArray<Transform, void>(const VtValue &value)
{
  if (value.IsHolding<VtMatrix4fArray>()) {
    return convertToCyclesTransformArray<VtMatrix4fArray>(value);
  }
  if (value.IsHolding<VtMatrix3fArray>()) {
    return convertToCyclesTransformArray<VtMatrix3fArray>(value);
  }
  if (value.IsHolding<VtMatrix4dArray>()) {
    return convertToCyclesTransformArray<VtMatrix4dArray>(value);
  }
  if (value.IsHolding<VtMatrix3dArray>()) {
    return convertToCyclesTransformArray<VtMatrix3dArray>(value);
  }

  if (value.CanCast<VtMatrix4fArray>()) {
    return convertToCyclesTransformArray<VtMatrix4fArray>(VtValue::Cast<VtMatrix4fArray>(value));
  }
  if (value.CanCast<VtMatrix3fArray>()) {
    return convertToCyclesTransformArray<VtMatrix3fArray>(VtValue::Cast<VtMatrix3fArray>(value));
  }
  if (value.CanCast<VtMatrix4dArray>()) {
    return convertToCyclesTransformArray<VtMatrix4dArray>(VtValue::Cast<VtMatrix4dArray>(value));
  }
  if (value.CanCast<VtMatrix3dArray>()) {
    return convertToCyclesTransformArray<VtMatrix3dArray>(VtValue::Cast<VtMatrix3dArray>(value));
  }

  t_conversionFailed = true;
  return array<Transform>();
}

template<typename SrcType> VtValue convertFromCycles(const SrcType &value)
{
  return VtValue(value);
}

template<> VtValue convertFromCycles<float2>(const float2 &value)
{
  const GfVec2f convertedValue(value.x, value.y);
  return VtValue(convertedValue);
}

template<> VtValue convertFromCycles<float3>(const float3 &value)
{
  const GfVec3f convertedValue(value.x, value.y, value.z);
  return VtValue(convertedValue);
}

template<> VtValue convertFromCycles<ustring>(const ustring &value)
{
  return VtValue(value.string());
}

GfMatrix4f convertMatrixFromCycles(const Transform &matrix)
{
  return GfMatrix4f(matrix[0][0],
                    matrix[1][0],
                    matrix[2][0],
                    0.0f,
                    matrix[0][1],
                    matrix[1][1],
                    matrix[2][1],
                    0.0f,
                    matrix[0][2],
                    matrix[1][2],
                    matrix[2][2],
                    0.0f,
                    0.0f,
                    0.0f,
                    0.0f,
                    1.0f);
}

template<> VtValue convertFromCycles<Transform>(const Transform &value)
{
  return VtValue(convertMatrixFromCycles(value));
}

template<typename SrcType, typename DstType = SrcType>
VtValue convertFromCyclesArray(const array<SrcType> &value)
{
  static_assert(sizeof(DstType) == sizeof(SrcType),
                "Size mismatch between VtArray and array base type");

  VtArray<DstType> convertedValue;
  convertedValue.resize(value.size());
  std::memcpy(convertedValue.data(), value.data(), value.size() * sizeof(SrcType));
  return VtValue(convertedValue);
}

template<> VtValue convertFromCyclesArray<float2, GfVec2f>(const array<float2> &value)
{
  VtVec2fArray convertedValue;
  convertedValue.reserve(value.size());
  for (const auto &element : value) {
    convertedValue.push_back(GfVec2f(element.x, element.y));
  }
  return VtValue(convertedValue);
}

template<>
VtValue convertFromCyclesArray<packed_float3, GfVec3f>(const array<packed_float3> &value)
{
  VtVec3fArray convertedValue;
  convertedValue.reserve(value.size());
  for (const auto &element : value) {
    convertedValue.push_back(GfVec3f(element.x, element.y, element.z));
  }
  return VtValue(convertedValue);
}

template<> VtValue convertFromCyclesArray<ustring, void>(const array<ustring> &value)
{
  VtStringArray convertedValue;
  convertedValue.reserve(value.size());
  for (const auto &element : value) {
    convertedValue.push_back(element.string());
  }
  return VtValue(convertedValue);
}

template<> VtValue convertFromCyclesArray<Transform, void>(const array<Transform> &value)
{
  VtMatrix4fArray convertedValue;
  convertedValue.reserve(value.size());
  for (const auto &element : value) {
    convertedValue.push_back(convertMatrixFromCycles(element));
  }
  return VtValue(convertedValue);
}

}  // namespace

void SetNodeValue(Node *node, const SocketType &socket, const VtValue &value)
{
  t_conversionFailed = false;
  switch (socket.type) {
    default:
    case SocketType::UNDEFINED:
      TF_RUNTIME_ERROR("Unexpected conversion: SocketType::UNDEFINED");
      break;

    case SocketType::BOOLEAN:
      node->set(socket, convertToCycles<bool>(value));
      break;
    case SocketType::FLOAT:
      node->set(socket, convertToCycles<float>(value));
      break;
    case SocketType::INT:
      node->set(socket, convertToCycles<int>(value));
      break;
    case SocketType::UINT:
      node->set(socket, convertToCycles<unsigned int>(value));
      break;
    case SocketType::COLOR:
    case SocketType::VECTOR:
    case SocketType::POINT:
    case SocketType::NORMAL:
      node->set(socket, convertToCycles<float3>(value));
      break;
    case SocketType::POINT2:
      node->set(socket, convertToCycles<float2>(value));
      break;
    case SocketType::CLOSURE:
      // Handled by node connections
      break;
    case SocketType::STRING:
      node->set(socket, convertToCycles<ustring>(value));
      break;
    case SocketType::ENUM:
      // Enum's can accept a string or an int
      if (value.IsHolding<TfToken>() || value.IsHolding<std::string>()) {
        const ustring token = enum_token_from_wire(*socket.enum_values,
                                                   convertToCycles<ustring>(value));
        if (socket.enum_values->exists(token)) {
          node->set(socket, token);
        }
        else {
          t_conversionFailed = true; /* Unknown menu item: warned below, socket unchanged. */
        }
      }
      else {
        node->set(socket, convertToCycles<int>(value));
      }
      break;
    case SocketType::TRANSFORM:
      node->set(socket, convertToCycles<Transform>(value));
      break;
    case SocketType::NODE:
      // TODO: renderIndex->GetRprim()->cycles_node ?
      TF_WARN("Unimplemented conversion: SocketType::NODE");
      break;

    case SocketType::BOOLEAN_ARRAY: {
      auto cyclesArray = convertToCyclesArray<bool>(value);
      node->set(socket, cyclesArray);
      break;
    }
    case SocketType::FLOAT_ARRAY: {
      auto cyclesArray = convertToCyclesArray<float>(value);
      node->set(socket, cyclesArray);
      break;
    }
    case SocketType::INT_ARRAY: {
      auto cyclesArray = convertToCyclesArray<int>(value);
      node->set(socket, cyclesArray);
      break;
    }
    case SocketType::COLOR_ARRAY:
    case SocketType::VECTOR_ARRAY:
    case SocketType::POINT_ARRAY:
    case SocketType::NORMAL_ARRAY: {
      auto cyclesArray = convertToCyclesArray<packed_float3, GfVec3f>(value);
      node->set(socket, cyclesArray);
      break;
    }
    case SocketType::POINT2_ARRAY: {
      auto cyclesArray = convertToCyclesArray<float2, GfVec2f>(value);
      node->set(socket, cyclesArray);
      break;
    }
    case SocketType::STRING_ARRAY: {
      auto cyclesArray = convertToCyclesArray<ustring, void>(value);
      node->set(socket, cyclesArray);
      break;
    }
    case SocketType::TRANSFORM_ARRAY: {
      auto cyclesArray = convertToCyclesArray<Transform, void>(value);
      node->set(socket, cyclesArray);
      break;
    }
    case SocketType::NODE_ARRAY: {
      // TODO: renderIndex->GetRprim()->cycles_node ?
      TF_WARN("Unimplemented conversion: SocketType::NODE_ARRAY");
      break;
    }
  }
  if (t_conversionFailed) {
    /* In the render stats of the material or light being synced. */
    MaterialWarning(string_printf("Could not convert a %s value to the %s socket '%s' of a %s "
                                  "node",
                                  value.GetTypeName().c_str(),
                                  SocketType::type_name(socket.type).c_str(),
                                  socket.name.c_str(),
                                  node->type->name.c_str()));
  }
}

VtValue GetNodeValue(const Node *node, const SocketType &socket)
{
  switch (socket.type) {
    default:
    case SocketType::UNDEFINED:
      TF_RUNTIME_ERROR("Unexpected conversion: SocketType::UNDEFINED");
      return VtValue();

    case SocketType::BOOLEAN:
      return convertFromCycles(node->get_bool(socket));
    case SocketType::FLOAT:
      return convertFromCycles(node->get_float(socket));
    case SocketType::INT:
      return convertFromCycles(node->get_int(socket));
    case SocketType::UINT:
      return convertFromCycles(node->get_uint(socket));
    case SocketType::COLOR:
    case SocketType::VECTOR:
    case SocketType::POINT:
    case SocketType::NORMAL:
      return convertFromCycles(node->get_float3(socket));
    case SocketType::POINT2:
      return convertFromCycles(node->get_float2(socket));
    case SocketType::CLOSURE:
      return VtValue();
    case SocketType::STRING:
      return convertFromCycles(node->get_string(socket));
    case SocketType::ENUM:
      return convertFromCycles(node->get_int(socket));
    case SocketType::TRANSFORM:
      return convertFromCycles(node->get_transform(socket));
    case SocketType::NODE:
      TF_WARN("Unimplemented conversion: SocketType::NODE");
      return VtValue();

    case SocketType::BOOLEAN_ARRAY:
      return convertFromCyclesArray(node->get_bool_array(socket));
    case SocketType::FLOAT_ARRAY:
      return convertFromCyclesArray(node->get_float_array(socket));
    case SocketType::INT_ARRAY:
      return convertFromCyclesArray(node->get_int_array(socket));
    case SocketType::COLOR_ARRAY:
    case SocketType::VECTOR_ARRAY:
    case SocketType::POINT_ARRAY:
    case SocketType::NORMAL_ARRAY:
      return convertFromCyclesArray<packed_float3, GfVec3f>(node->get_float3_array(socket));
    case SocketType::POINT2_ARRAY:
      return convertFromCyclesArray<float2, GfVec2f>(node->get_float2_array(socket));
    case SocketType::STRING_ARRAY:
      return convertFromCyclesArray<ustring, void>(node->get_string_array(socket));
    case SocketType::TRANSFORM_ARRAY:
      return convertFromCyclesArray<Transform, void>(node->get_transform_array(socket));
    case SocketType::NODE_ARRAY: {
      TF_WARN("Unimplemented conversion: SocketType::NODE_ARRAY");
      return VtValue();
    }
  }
}

LightProjection BuildLightProjectionNodes(ShaderGraph *graph,
                                          const float halfAngleDeg,
                                          const float uscale,
                                          const float vscale,
                                          const float uoffset,
                                          const float voffset,
                                          ShaderOutput *local)
{
  if (!local) {
    /* The shading point: a light shader is evaluated at the light, from the shading point along
     * Incoming at the ray length. */
    GeometryNode *geometry = graph->create_node<GeometryNode>();
    LightPathNode *lightPath = graph->create_node<LightPathNode>();
    VectorMathNode *receiver = graph->create_node<VectorMathNode>();
    receiver->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
    graph->connect(geometry->output("Incoming"), receiver->input("Vector1"));
    graph->connect(lightPath->output("Ray Length"), receiver->input("Vector2"));
    graph->connect(geometry->output("Position"), receiver->input("Vector3"));

    VectorTransformNode *object = graph->create_node<VectorTransformNode>();
    object->set_transform_type(NODE_VECTOR_TRANSFORM_TYPE_POINT);
    object->set_convert_from(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_WORLD);
    object->set_convert_to(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_OBJECT);
    graph->connect(receiver->output("Vector"), object->input("Vector"));
    local = object->output("Vector");
  }

  SeparateXYZNode *separate = graph->create_node<SeparateXYZNode>();
  graph->connect(local, separate->input("Vector"));

  /* The light emits along -Z. */
  MathNode *depth = graph->create_node<MathNode>();
  depth->set_math_type(NODE_MATH_MULTIPLY);
  depth->set_value2(-1.0f);
  graph->connect(separate->output("Z"), depth->input("Value1"));

  MathNode *valid = graph->create_node<MathNode>();
  valid->set_math_type(NODE_MATH_GREATER_THAN);
  valid->set_value2(0.0f);
  graph->connect(depth->output("Value"), valid->input("Value1"));

  /* The image spans the tangent of the half angle times the scale, around 0.5 moved by minus the
   * offset over the scale (Karma: uscale 2, uoffset 0.25 centers u 0.375).
   * shortcut: measured at one scale, the alternative of minus half the offset whatever the scale
   * gives the same there; verify with another scale. */
  const float tanHalf = tanf(GfDegreesToRadians(clamp(halfAngleDeg, 0.01f, 89.9f)));
  CombineXYZNode *uv = graph->create_node<CombineXYZNode>();
  uv->set_z(0.0f);
  const auto axis = [&](const char *name, const float scale, const float offset) {
    MathNode *ratio = graph->create_node<MathNode>();
    ratio->set_math_type(NODE_MATH_DIVIDE);
    graph->connect(separate->output(name), ratio->input("Value1"));
    graph->connect(depth->output("Value"), ratio->input("Value2"));

    MathNode *coordinate = graph->create_node<MathNode>();
    coordinate->set_math_type(NODE_MATH_MULTIPLY_ADD);
    coordinate->set_value2(scale != 0.0f ? 0.5f / (tanHalf * scale) : 0.0f);
    coordinate->set_value3(scale != 0.0f ? 0.5f - offset / scale : 0.5f);
    graph->connect(ratio->output("Value"), coordinate->input("Value1"));
    graph->connect(coordinate->output("Value"), uv->input(name));
  };
  axis("X", uscale, uoffset);
  axis("Y", vscale, voffset);

  /* z is the distance from the light, as in Karma. */
  VectorMathNode *distance = graph->create_node<VectorMathNode>();
  distance->set_math_type(NODE_VECTOR_MATH_LENGTH);
  graph->connect(local, distance->input("Vector1"));

  return {uv->output("Vector"), distance->output("Value"), valid->output("Value")};
}

/* shortcut: bezier and hermite are evaluated as catmull-rom, bspline as a uniform cubic B-spline
 * of the values at linear positions (through the end keys), monotonecubic with PCHIP tangents;
 * evaluate each like Houdini if the shapes need to match. */
std::vector<float> SampleRamp(std::vector<float> positions,
                              const std::vector<float> &values,
                              const int channels,
                              const std::vector<std::string> &bases)
{
  const ptrdiff_t count = channels > 0 ? ptrdiff_t(values.size()) / channels : 0;
  std::vector<float> table(size_t(RAMP_TABLE_SIZE) * size_t(std::max(channels, 0)), 0.0f);
  if (count == 0) {
    return table;
  }
  if (positions.size() != size_t(count)) {
    positions.resize(count);
    for (ptrdiff_t i = 0; i < count; ++i) {
      positions[i] = count > 1 ? float(i) / float(count - 1) : 0.0f;
    }
  }
  /* Keys sorted by position. */
  std::vector<size_t> keys(count);
  for (ptrdiff_t i = 0; i < count; ++i) {
    keys[i] = size_t(i);
  }
  std::stable_sort(keys.begin(), keys.end(), [&](const size_t a, const size_t b) {
    return positions[a] < positions[b];
  });
  const auto key = [&](const ptrdiff_t k) { return keys[std::clamp<ptrdiff_t>(k, 0, count - 1)]; };
  const auto pos = [&](const ptrdiff_t k) { return positions[key(k)]; };
  const auto value = [&](const ptrdiff_t k, const int c) { return values[key(k) * channels + c]; };
  const auto secant = [&](const ptrdiff_t k, const int c) {
    const float h = pos(k + 1) - pos(k);
    return h > 0.0f ? (value(k + 1, c) - value(k, c)) / h : 0.0f;
  };
  /* Monotone tangent at key k: the weighted harmonic mean of its secants, 0 at extrema. */
  const auto tangent = [&](const ptrdiff_t k, const int c) {
    if (k <= 0 || k >= count - 1) {
      return secant(k <= 0 ? 0 : count - 2, c);
    }
    const float d0 = secant(k - 1, c), d1 = secant(k, c);
    if (d0 * d1 <= 0.0f) {
      return 0.0f;
    }
    const float h0 = pos(k) - pos(k - 1), h1 = pos(k + 1) - pos(k);
    const float w0 = 2.0f * h1 + h0, w1 = h1 + 2.0f * h0;
    return (w0 + w1) / (w0 / d0 + w1 / d1);
  };

  for (int i = 0; i < RAMP_TABLE_SIZE; ++i) {
    const float x = float(i) / float(RAMP_TABLE_SIZE - 1);
    /* Last key at or before x. */
    ptrdiff_t k = 0;
    while (k + 1 < count && pos(k + 1) <= x) {
      ++k;
    }
    const float x0 = pos(k), x1 = pos(k + 1);
    const float t = x1 > x0 ? (x - x0) / (x1 - x0) : 0.0f;
    const std::string &basis = size_t(key(k)) < bases.size() ? bases[key(k)] : "linear";
    for (int c = 0; c < channels; ++c) {
      float &out = table[size_t(i) * channels + c];
      if (x <= pos(0) || k + 1 >= count || basis == "constant") {
        out = value(x <= pos(0) ? 0 : k, c);
        continue;
      }
      const float p0 = value(k - 1, c), p1 = value(k, c), p2 = value(k + 1, c),
                  p3 = value(k + 2, c);
      const float t2 = t * t, t3 = t2 * t;
      if (basis == "linear") {
        out = p1 + (p2 - p1) * t;
      }
      else if (basis == "monotonecubic") {
        const float h = x1 - x0;
        out = (2.0f * t3 - 3.0f * t2 + 1.0f) * p1 + (t3 - 2.0f * t2 + t) * h * tangent(k, c) +
              (3.0f * t2 - 2.0f * t3) * p2 + (t3 - t2) * h * tangent(k + 1, c);
      }
      else if (basis == "bspline") {
        /* Phantom end keys reflected about the end values, so the curve reaches them as Houdini's
         * (VEX spline(): end points of multiplicity 3); inner keys are approximated. */
        const float q0 = k > 0 ? p0 : 2.0f * p1 - p2;
        const float q3 = k + 2 < count ? p3 : 2.0f * p2 - p1;
        out = ((1.0f - t) * (1.0f - t) * (1.0f - t) * q0 +
               (3.0f * t3 - 6.0f * t2 + 4.0f) * p1 + (3.0f * (t2 - t3) + 3.0f * t + 1.0f) * p2 +
               t3 * q3) /
              6.0f;
      }
      else {
        out = 0.5f * (2.0f * p1 + (p2 - p0) * t + (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t2 +
                      (3.0f * p1 - p0 - 3.0f * p2 + p3) * t3);
      }
    }
  }
  return table;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
