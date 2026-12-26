/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/decal.h"
#include "hydra/graph_util.h"
#include "hydra/normal_map.h"
#include "hydra/util.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "util/colorspace.h"

#include <pxr/imaging/hd/cameraSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/visibilitySchema.h>
#include <pxr/imaging/hd/xformSchema.h>
#include <pxr/usd/sdf/assetPath.h>

#include <algorithm>

HDCYCLES_NAMESPACE_OPEN_SCOPE

extern Transform convert_transform(const GfMatrix4d &matrix);

namespace {

VtValue ReadSetting(const HdContainerDataSourceHandle &primDs, const char *setting)
{
  return ReadPrimvar(HdPrimvarsSchema::GetFromParent(primDs),
                     TfToken(std::string("cycles:decal:") + setting));
}

template<typename T>
void ReadSetting(const HdContainerDataSourceHandle &primDs, const char *setting, T &value)
{
  value = VtValue::Cast<T>(ReadSetting(primDs, setting)).GetWithDefault(value);
}

template<>
void ReadSetting(const HdContainerDataSourceHandle &primDs,
                 const char *setting,
                 std::string &value)
{
  const VtValue v = ReadSetting(primDs, setting);
  if (v.IsHolding<SdfAssetPath>()) {
    const SdfAssetPath &path = v.UncheckedGet<SdfAssetPath>();
    value = path.GetResolvedPath().empty() ? path.GetAssetPath() : path.GetResolvedPath();
  }
  else if (v.IsHolding<TfToken>()) {
    value = v.UncheckedGet<TfToken>().GetString();
  }
  else {
    value = v.GetWithDefault(value);
  }
}

bool SetProjection(DecalProjectionNode *node, const HdCyclesDecal::Projection &projection)
{
  const float angleLimit = DEG2RADF(std::clamp(projection.angleLimit, 0.0f, 180.0f));
  const float angleFade = DEG2RADF(std::max(projection.angleFade, 0.0f));
  const float depthFade = std::clamp(projection.depthFade, 0.0f, 0.5f);
  if (node->get_tfm() == projection.tfm && node->get_opacity() == projection.opacity &&
      node->get_depth_fade() == depthFade && node->get_angle_limit() == angleLimit &&
      node->get_angle_fade() == angleFade && node->get_both_sides() == projection.bothSides)
  {
    return false;
  }
  node->set_tfm(projection.tfm);
  node->set_opacity(projection.opacity);
  node->set_depth_fade(depthFade);
  node->set_angle_limit(angleLimit);
  node->set_angle_fade(angleFade);
  node->set_both_sides(projection.bothSides);
  return true;
}

/* The nodes of a decal, shared by the BSDFs of a graph. */
struct DecalNodes {
  const HdCyclesDecal::Look *look;
  DecalProjectionNode *projection;
  ShaderOutput *amount;
  Value color = zero_float3();
  Value roughness = 0.0f;
  ShaderOutput *normalMap = nullptr;
};

ImageTextureNode *AddImage(ShaderGraph *graph,
                           DecalProjectionNode *projection,
                           const std::string &file,
                           const ustring colorspace)
{
  ImageTextureNode *image = graph->create_node<ImageTextureNode>();
  image->set_filename(ustring(file));
  image->set_colorspace(colorspace);
  image->set_extension(EXTENSION_CLIP);
  graph->connect(projection->output("UV"), image->input("Vector"));
  return image;
}

ShaderOutput *Red(ShaderGraph *graph, ImageTextureNode *image)
{
  SeparateColorNode *separate = graph->create_node<SeparateColorNode>();
  graph->connect(image->output("Color"), separate->input("Color"));
  return separate->output("Red");
}

DecalNodes AddNodes(ShaderGraph *graph,
                    const SdfPath &id,
                    const HdCyclesDecal &decal,
                    ShaderOutput *objects)
{
  const HdCyclesDecal::Look &look = decal.look;
  DecalNodes nodes{&look, graph->create_node<DecalProjectionNode>()};
  nodes.projection->set_decal(ustring(id.GetString()));
  SetProjection(nodes.projection, decal.projection);

  /* The primvars of the object. Missing on objects that do not take a linked decal. */
  ShaderOutput *weight = objects;
  if (!look.link.empty()) {
    AttributeNode *link = graph->create_node<AttributeNode>();
    link->set_attribute(ustring(look.link));
    weight = math(graph, NODE_MATH_MULTIPLY, weight, link->output("Fac"));
  }
  graph->connect(weight, nodes.projection->input("Weight"));

  nodes.amount = nodes.projection->output("Mask");
  nodes.color = make_float3(look.color[0], look.color[1], look.color[2]);
  if (!look.colorMap.empty()) {
    ImageTextureNode *image = AddImage(graph, nodes.projection, look.colorMap, u_colorspace_auto);
    nodes.amount = math(graph, NODE_MATH_MULTIPLY, nodes.amount, image->output("Alpha"));
    ShaderOutput *const color = image->output("Color");
    nodes.color = look.color == GfVec3f(1.0f) ?
                      color :
                      vector_math(graph, NODE_VECTOR_MATH_MULTIPLY, color, nodes.color);
  }
  if (!look.maskMap.empty()) {
    ImageTextureNode *image = AddImage(graph, nodes.projection, look.maskMap, u_colorspace_data);
    nodes.amount = math(graph, NODE_MATH_MULTIPLY, nodes.amount, Red(graph, image));
  }
  nodes.roughness = look.roughness;
  if (look.roughnessAmount > 0.0f && !look.roughnessMap.empty()) {
    nodes.roughness = Red(graph,
                          AddImage(graph, nodes.projection, look.roughnessMap, u_colorspace_data));
  }
  if (look.normalStrength != 0.0f && !look.normalMap.empty()) {
    ImageTextureNode *image = AddImage(graph, nodes.projection, look.normalMap, u_colorspace_data);
    /* A missing file is black, which leaves the normal. */
    image->set_missing(zero_float3());
    nodes.normalMap = image->output("Color");
  }
  return nodes;
}

/* The inputs of a BSDF that decals change, nullptr where it has none. */
struct BsdfInputs {
  const char *color = nullptr;
  const char *subsurfaceColor = nullptr;
  const char *weight = nullptr;
  const char *metallic = nullptr;
  const char *transmission = nullptr;
  const char *roughness = nullptr;
  const char *normal = nullptr;
};

const BsdfInputs *FindInputs(const ShaderNode *node)
{
  static const std::map<const NodeType *, BsdfInputs> bsdfs = {
      {PrincipledBsdfNode::get_node_type(),
       {.color = "Base Color",
        .metallic = "Metallic",
        .transmission = "Transmission Weight",
        .roughness = "Roughness",
        .normal = "Normal"}},
      {OpenPBRBsdfNode::get_node_type(),
       {.color = "Base Color",
        .subsurfaceColor = "Subsurface Color",
        .weight = "Base Weight",
        .metallic = "Base Metalness",
        .transmission = "Transmission Weight",
        .roughness = "Specular Roughness",
        .normal = "Geometry Normal"}},
      {DiffuseBsdfNode::get_node_type(), {.color = "Color", .normal = "Normal"}},
      {SubsurfaceScatteringNode::get_node_type(), {.color = "Color", .normal = "Normal"}},
      {GlossyBsdfNode::get_node_type(), {.roughness = "Roughness", .normal = "Normal"}},
      {MetallicBsdfNode::get_node_type(), {.roughness = "Roughness", .normal = "Normal"}},
      {GlintBsdfNode::get_node_type(), {.roughness = "Roughness", .normal = "Normal"}},
  };
  const auto it = bsdfs.find(node->type);
  return it == bsdfs.end() ? nullptr : &it->second;
}

/* Put a mix node, given by its input A and its output, between an input and its link or value. */
void Insert(ShaderGraph *graph, ShaderInput *input, ShaderInput *a, ShaderOutput *result)
{
  if (ShaderOutput *link = input->link) {
    graph->disconnect(input);
    graph->connect(link, a);
  }
  else if (input->type() == SocketType::FLOAT) {
    a->set(input->parent->get_float(input->socket_type));
  }
  else {
    a->set(input->parent->get_float3(input->socket_type));
  }
  graph->connect(result, input);
}

void MixColor(ShaderGraph *graph, ShaderInput *input, ShaderOutput *factor, const Value &color)
{
  MixColorNode *mix = graph->create_node<MixColorNode>();
  graph->connect(factor, mix->input("Factor"));
  set_input(graph, mix->input("B"), color);
  Insert(graph, input, mix->input("A"), mix->output("Result"));
}

void MixFloat(ShaderGraph *graph, ShaderInput *input, ShaderOutput *factor, const Value &value)
{
  /* Nothing to mix, for example the transmission of opaque materials. */
  if (!input->link && !value.link && input->parent->get_float(input->socket_type) == value.value.x)
  {
    return;
  }
  MixFloatNode *mix = graph->create_node<MixFloatNode>();
  graph->connect(factor, mix->input("Factor"));
  set_input(graph, mix->input("B"), value);
  Insert(graph, input, mix->input("A"), mix->output("Result"));
}

}  // namespace

bool HdCyclesDecal::IsDecal(const HdContainerDataSourceHandle &primDs)
{
  bool enable = false;
  ReadSetting(primDs, "enable", enable);
  return enable;
}

std::optional<HdCyclesDecal> HdCyclesDecal::Read(const SdfPath &id,
                                                 const HdContainerDataSourceHandle &primDs)
{
  const HdBoolDataSourceHandle visibility =
      HdVisibilitySchema::GetFromParent(primDs).GetVisibility();
  if (!IsDecal(primDs) || (visibility && !visibility->GetTypedValue(0.0f))) {
    return std::nullopt;
  }

  HdCyclesDecal decal;
  Projection &projection = decal.projection;
  ReadSetting(primDs, "opacity", projection.opacity);
  ReadSetting(primDs, "depth_fade", projection.depthFade);
  ReadSetting(primDs, "angle_limit", projection.angleLimit);
  ReadSetting(primDs, "angle_fade", projection.angleFade);
  ReadSetting(primDs, "both_sides", projection.bothSides);

  Look &look = decal.look;
  ReadSetting(primDs, "color_map", look.colorMap);
  ReadSetting(primDs, "color", look.color);
  ReadSetting(primDs, "mask_map", look.maskMap);
  ReadSetting(primDs, "color_amount", look.colorAmount);
  ReadSetting(primDs, "metallic", look.metallic);
  ReadSetting(primDs, "roughness_map", look.roughnessMap);
  ReadSetting(primDs, "roughness", look.roughness);
  ReadSetting(primDs, "roughness_amount", look.roughnessAmount);
  ReadSetting(primDs, "normal_map", look.normalMap);
  ReadSetting(primDs, "normal_strength", look.normalStrength);
  ReadSetting(primDs, "order", look.order);
  ReadSetting(primDs, "link", look.link);

  if (!(projection.opacity > 0.0f) ||
      (!(look.colorAmount > 0.0f) && !(look.roughnessAmount > 0.0f) &&
       (look.normalMap.empty() || look.normalStrength == 0.0f)))
  {
    return std::nullopt;
  }

  const HdCameraSchema camera = HdCameraSchema::GetFromParent(primDs);
  const auto read = [](const auto &ds, const auto fallback) {
    return ds ? ds->GetTypedValue(0.0f) : fallback;
  };
  if (read(camera.GetProjection(), HdCameraSchemaTokens->perspective) !=
      HdCameraSchemaTokens->orthographic)
  {
    TF_WARN("Decal %s: a perspective camera projects like an orthographic one", id.GetText());
  }
  const float width = read(camera.GetHorizontalAperture(), 0.0f);
  const float height = read(camera.GetVerticalAperture(), 0.0f);
  const GfVec2f range = read(camera.GetClippingRange(), GfVec2f(0.0f));
  const float depth = range[1] - range[0];
  if (!(width > 0.0f && height > 0.0f && depth > 0.0f)) {
    TF_WARN("Decal %s has no size or depth", id.GetText());
    return std::nullopt;
  }
  /* Cameras look along -Z. */
  decal._cameraToBox = make_transform(
      1.0f / width,
      0.0f,
      0.0f,
      0.5f - read(camera.GetHorizontalApertureOffset(), 0.0f) / width,
      0.0f,
      1.0f / height,
      0.0f,
      0.5f - read(camera.GetVerticalApertureOffset(), 0.0f) / height,
      0.0f,
      0.0f,
      -1.0f / depth,
      -range[0] / depth);
  decal._matrix = HdXformSchema::GetFromParent(primDs).GetMatrix();
  return decal;
}

void HdCyclesDecal::SetTime(const float time)
{
  projection.tfm = _matrix ?
                       _cameraToBox *
                           transform_inverse(convert_transform(_matrix->GetTypedValue(time))) :
                       _cameraToBox;
}

void AddDecals(ShaderGraph *graph, const HdCyclesDecals &decals)
{
  if (decals.empty() || !graph->output()->input("Surface")->link) {
    return;
  }
  std::vector<std::pair<ShaderNode *, const BsdfInputs *>> bsdfs;
  for (ShaderNode *node : graph->nodes) {
    /* Hair materials add Diffuse and Glossy BSDFs for some of their lobes. */
    if (node->type == PrincipledHairBsdfNode::get_node_type() ||
        node->type == HairBsdfNode::get_node_type())
    {
      return;
    }
    if (const BsdfInputs *inputs = node->name == kAboveDecals ? nullptr : FindInputs(node)) {
      bsdfs.emplace_back(node, inputs);
    }
  }
  if (bsdfs.empty()) {
    return;
  }

  std::vector<const HdCyclesDecals::value_type *> sorted;
  for (const HdCyclesDecals::value_type &decal : decals) {
    sorted.push_back(&decal);
  }
  std::stable_sort(sorted.begin(), sorted.end(), [](const auto *a, const auto *b) {
    return a->second.look.order < b->second.look.order;
  });

  /* Objects take decals unless they say no. */
  AttributeNode *objects = graph->create_node<AttributeNode>();
  objects->set_attribute(ustring("cycles:object:decals"));
  objects->set_missing(one_float3());

  for (const HdCyclesDecals::value_type *item : sorted) {
    const DecalNodes decal = AddNodes(graph, item->first, item->second, objects->output("Fac"));
    const HdCyclesDecal::Look &look = *decal.look;
    const auto amount = [&](const float factor) {
      return factor < 1.0f ? math(graph, NODE_MATH_MULTIPLY, decal.amount, factor) : decal.amount;
    };
    ShaderOutput *const color = look.colorAmount > 0.0f ? amount(look.colorAmount) : nullptr;
    ShaderOutput *const roughness = look.roughnessAmount > 0.0f ? amount(look.roughnessAmount) :
                                                                  nullptr;
    ShaderOutput *normalScale = nullptr;
    if (decal.normalMap) {
      /* The X and Y of the normal by the amount, its Z stays. */
      ShaderOutput *const strength = math(
          graph, NODE_MATH_MULTIPLY, decal.amount, look.normalStrength);
      CombineXYZNode *combine = graph->create_node<CombineXYZNode>();
      graph->connect(strength, combine->input("X"));
      graph->connect(strength, combine->input("Y"));
      combine->set_z(1.0f);
      normalScale = combine->output("Vector");
    }

    for (const auto &[bsdf, inputs] : bsdfs) {
      if (color && inputs->color) {
        MixColor(graph, bsdf->input(inputs->color), color, decal.color);
        if (inputs->subsurfaceColor) {
          MixColor(graph, bsdf->input(inputs->subsurfaceColor), color, decal.color);
        }
        if (inputs->weight) {
          MixFloat(graph, bsdf->input(inputs->weight), color, 1.0f);
        }
        if (inputs->metallic) {
          MixFloat(graph, bsdf->input(inputs->metallic), color, look.metallic);
        }
        if (inputs->transmission) {
          MixFloat(graph, bsdf->input(inputs->transmission), color, 0.0f);
        }
      }
      if (roughness && inputs->roughness) {
        MixFloat(graph, bsdf->input(inputs->roughness), roughness, decal.roughness);
      }
      if (normalScale) {
        ShaderInput *const input = bsdf->input(inputs->normal);
        ShaderOutput *normal = input->link;
        if (normal) {
          graph->disconnect(input);
        }
        else {
          normal = graph->create_node<GeometryNode>()->output("Normal");
        }
        graph->connect(tangent_normal_map(graph,
                                          decal.normalMap,
                                          normalScale,
                                          decal.projection->output("Tangent"),
                                          decal.projection->output("Bitangent"),
                                          normal),
                       input);
      }
    }
  }
}

bool SetDecalProjections(ShaderGraph *graph, const HdCyclesDecals &decals)
{
  bool changed = false;
  for (ShaderNode *node : graph->nodes) {
    if (node->type == DecalProjectionNode::get_node_type()) {
      DecalProjectionNode *const projection = static_cast<DecalProjectionNode *>(node);
      const auto it = decals.find(SdfPath(projection->get_decal().string()));
      if (it != decals.end()) {
        changed |= SetProjection(projection, it->second.projection);
      }
    }
  }
  return changed;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
