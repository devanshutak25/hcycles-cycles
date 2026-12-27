/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/decal.h"
#include "hydra/graph_util.h"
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
  const float angleLimit = std::clamp(projection.angleLimit, 0.0f, 180.0f) * (M_PI_F / 180.0f);
  const float angleFade = std::max(projection.angleFade, 0.0f) * (M_PI_F / 180.0f);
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

/* The nodes of a decal, for one BSDF: the chains of several BSDFs that share nodes would keep the
 * values of every decal on the SVM stack. `index` tells the BSDFs apart. */
DecalMixNode *AddNodes(ShaderGraph *graph,
                       const SdfPath &id,
                       const HdCyclesDecal &decal,
                       ShaderOutput *objects,
                       const int index)
{
  const HdCyclesDecal::Look &look = decal.look;
  DecalProjectionNode *const projection = graph->create_node<DecalProjectionNode>();
  projection->set_decal(ustring(id.GetString()));
  projection->set_index(index);
  SetProjection(projection, decal.projection);

  /* The primvars of the object. Missing on objects that do not take a linked decal. */
  ShaderOutput *weight = objects;
  if (!look.link.empty()) {
    AttributeNode *link = graph->create_node<AttributeNode>();
    link->set_attribute(ustring(look.link));
    weight = math(graph, NODE_MATH_MULTIPLY, weight, link->output("Fac"));
  }
  graph->connect(weight, projection->input("Weight"));

  DecalMixNode *const mix = graph->create_node<DecalMixNode>();
  mix->set_color_amount(std::clamp(look.colorAmount, 0.0f, 1.0f));
  mix->set_roughness_amount(std::clamp(look.roughnessAmount, 0.0f, 1.0f));
  mix->set_normal_strength(look.normalStrength);
  mix->set_decal_metallic(look.metallic);

  ShaderOutput *mask = projection->output("Mask");
  Value color = make_float3(look.color[0], look.color[1], look.color[2]);
  if (!look.colorMap.empty()) {
    ImageTextureNode *image = AddImage(graph, projection, look.colorMap, u_colorspace_auto);
    mask = math(graph, NODE_MATH_MULTIPLY, mask, image->output("Alpha"));
    ShaderOutput *const map = image->output("Color");
    color = look.color == GfVec3f(1.0f) ?
                map :
                vector_math(graph, NODE_VECTOR_MATH_MULTIPLY, map, color);
  }
  if (!look.maskMap.empty()) {
    ImageTextureNode *image = AddImage(graph, projection, look.maskMap, u_colorspace_data);
    mask = math(graph, NODE_MATH_MULTIPLY, mask, Red(graph, image));
  }
  graph->connect(mask, mix->input("Mask"));
  set_input(graph, mix->input("Decal Color"), color);

  mix->set_decal_roughness(look.roughness);
  if (look.roughnessAmount > 0.0f && !look.roughnessMap.empty()) {
    graph->connect(Red(graph, AddImage(graph, projection, look.roughnessMap, u_colorspace_data)),
                   mix->input("Decal Roughness"));
  }
  if (look.normalStrength != 0.0f && !look.normalMap.empty()) {
    ImageTextureNode *image = AddImage(graph, projection, look.normalMap, u_colorspace_data);
    /* A missing file is black, which leaves the normal. */
    image->set_missing(zero_float3());
    graph->connect(image->output("Color"), mix->input("Normal Map"));
    graph->connect(projection->output("Tangent"), mix->input("Tangent"));
    graph->connect(projection->output("Bitangent"), mix->input("Bitangent"));
  }
  return mix;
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

/* Put an input and output of the mix node between an input of a BSDF and its link or value. */
void Insert(ShaderGraph *graph, ShaderInput *input, DecalMixNode *mix, const char *name)
{
  ShaderInput *const in = mix->input(name);
  if (ShaderOutput *link = input->link) {
    graph->disconnect(input);
    graph->connect(link, in);
  }
  else if (input->type() == SocketType::FLOAT) {
    in->set(input->parent->get_float(input->socket_type));
  }
  else {
    in->set(input->parent->get_float3(input->socket_type));
  }
  graph->connect(mix->output(name), input);
}

/* The same for a value that the decal takes to a constant, unless it is that already, for example
 * the transmission of opaque materials. */
void InsertFloat(ShaderGraph *graph,
                 ShaderInput *input,
                 DecalMixNode *mix,
                 const char *name,
                 const float target)
{
  if (input->link || input->parent->get_float(input->socket_type) != target) {
    Insert(graph, input, mix, name);
  }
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

  int index = 0;
  for (const auto &[bsdf, inputs] : bsdfs) {
    for (const HdCyclesDecals::value_type *item : sorted) {
      const HdCyclesDecal::Look &look = item->second.look;
      DecalMixNode *const mix = AddNodes(
          graph, item->first, item->second, objects->output("Fac"), index);
      if (look.colorAmount > 0.0f && inputs->color) {
        Insert(graph, bsdf->input(inputs->color), mix, "Color");
        if (inputs->subsurfaceColor) {
          Insert(graph, bsdf->input(inputs->subsurfaceColor), mix, "Subsurface Color");
        }
        if (inputs->weight) {
          InsertFloat(graph, bsdf->input(inputs->weight), mix, "Weight", 1.0f);
        }
        if (inputs->metallic) {
          InsertFloat(graph, bsdf->input(inputs->metallic), mix, "Metallic", look.metallic);
        }
        if (inputs->transmission) {
          InsertFloat(graph, bsdf->input(inputs->transmission), mix, "Transmission", 0.0f);
        }
      }
      if (look.roughnessAmount > 0.0f && inputs->roughness) {
        Insert(graph, bsdf->input(inputs->roughness), mix, "Roughness");
      }
      if (mix->input("Normal Map")->link) {
        ShaderInput *const normal = bsdf->input(inputs->normal);
        if (!normal->link) {
          graph->connect(graph->create_node<GeometryNode>()->output("Normal"), normal);
        }
        Insert(graph, normal, mix, "Normal");
      }
    }
    index++;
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
