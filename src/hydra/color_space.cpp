/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/color_space.h"
#include "scene/image_ptex.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "util/colorspace.h"
#include "util/image_metadata.h"
#include "util/log.h"
#include "util/path.h"
#include "util/progress.h"
#include "util/string.h"

#include <pxr/base/gf/vec4f.h>
#include <pxr/imaging/hd/dataSourceMaterialNetworkInterface.h>
#include <pxr/imaging/hd/light.h>
#include <pxr/imaging/hd/materialConnectionSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/tokens.h>

#ifdef WITH_OCIO
#  include <OpenColorIO/OpenColorIO.h>
#endif
#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <set>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

#ifdef WITH_OCIO
namespace OCIO = OCIO_NAMESPACE;
#endif

/* The color space the file rules of the configuration give a file, empty when only the Default
 * rule matches (which Houdini does not use) or there is no configuration. */
ustring FileRuleColorSpace(const std::string &file)
{
#ifdef WITH_OCIO
  try {
    const OCIO::ConstConfigRcPtr config = OCIO::GetCurrentConfig();
    if (config && config->hasRole(OCIO::ROLE_SCENE_LINEAR) &&
        !config->filepathOnlyMatchesDefaultRule(file.c_str()))
    {
      return ustring(config->getColorSpaceFromFilepath(file.c_str()));
    }
  }
  catch (const OCIO::Exception &exception) {
    LOG_WARNING << "OCIO config error: " << exception.what();
  }
#endif
  (void)file;
  return ustring();
}

bool SceneLinearIsRec709()
{
  return strcmp(ColorSpaceManager::get_scene_linear_interop_id(), "lin_rec709_scene") == 0;
}

/* sRGB, compressed in memory where Cycles can. */
ustring SrgbColorSpace()
{
  return ColorSpaceManager::colorspace_exists("srgb_rec709_scene") ? ustring("srgb_rec709_scene") :
         SceneLinearIsRec709() ? u_colorspace_scene_linear_srgb :
                                 u_colorspace_srgb;
}

/* Metadata of an image file, false when it can not be read. */
bool ReadMetadata(const std::string &file, ImageMetaData &metadata)
{
#ifdef WITH_PTEX
  if (string_iequals(path_filename(file).substr(path_filename(file).find_last_of('.') + 1), "ptx"))
  {
    std::atomic<int> loadFailures = 0;
    std::atomic<int> txFailures = 0;
    bool incomplete = false;
    const ImageLoaderParams params = {.use_texture_cache = false,
                                      .auto_texture_cache = false,
                                      .colorspace = u_colorspace_auto,
                                      .alpha_type = IMAGE_ALPHA_AUTO,
                                      .load_failure_num = loadFailures,
                                      .tx_failure_num = txFailures,
                                      .metadata_incomplete = incomplete};
    Progress progress;
    return PtexImageLoader(file, PtexImageLoader::ATLAS).load_metadata(metadata, params, progress);
  }
#endif
  if (!path_exists(file) || !metadata.oiio_load_metadata(file)) {
    /* Reported when the image is loaded. */
    OIIO::geterror();
    return false;
  }
  return true;
}

/* Color space of a color image on automatic. */
ustring AutoColorSpace(const std::string &source, const std::string &file)
{
  /* Copernicus and COP images are computed in scene linear, or tagged by their node. */
  if (string_startswith(source, "op:")) {
    return u_colorspace_auto;
  }
  if (const ustring rule = FileRuleColorSpace(source); !rule.empty()) {
    return rule;
  }

  const std::string name = string_to_lower(path_filename(source));
  const std::string extension = name.substr(name.find_last_of('.') + 1);
  if (extension == "exr" || extension == "hdr") {
    return u_colorspace_rec709;
  }
  static const std::set<std::string> srgbFiles = {
      "png", "jpg", "jpeg", "tga", "tif", "tiff", "bmp"};
  if (srgbFiles.count(extension)) {
    return SrgbColorSpace();
  }

  /* Other files (tx, rat, ptx) by their pixels. A color space they name is used, since the ones
   * Cycles and other tools write into converted textures are right. */
  ImageMetaData metadata;
  if (!ReadMetadata(file, metadata)) {
    return u_colorspace_auto;
  }
  const std::string tag = metadata.colorspace_file_hint.c_str();
  if (tag == u_colorspace_scene_linear.string() ||
      tag == u_colorspace_scene_linear_srgb.string() || tag == u_colorspace_data.string() ||
      (!tag.empty() && ColorSpaceManager::colorspace_exists(tag.c_str())))
  {
    return u_colorspace_auto;
  }
  return metadata.is_float() ? u_colorspace_rec709 : SrgbColorSpace();
}

/* Whether a color reaches a color of a closure or AOV through the nodes after it, not only data:
 * normals, displacement, texture coordinates, factors of mixes and scalars like roughness. */
bool DrivesColor(const ShaderOutput *output, std::set<const ShaderNode *> &visited)
{
  for (const ShaderInput *input : output->links) {
    const ShaderNode *node = input->parent;
    const bool isColor = input->type() == SocketType::COLOR;
    const auto hasClosure = [](const auto &sockets) {
      return std::any_of(sockets.begin(), sockets.end(), [](const auto *socket) {
        return socket->type() == SocketType::CLOSURE;
      });
    };
    if (node->special_type == SHADER_SPECIAL_TYPE_OUTPUT ||
        node->special_type == SHADER_SPECIAL_TYPE_BUMP || input->type() == SocketType::NORMAL ||
        node->type == NormalMapNode::get_node_type() ||
        node->type == DisplacementNode::get_node_type() ||
        node->type == VectorDisplacementNode::get_node_type())
    {
      continue;
    }
    if (node->special_type == SHADER_SPECIAL_TYPE_OUTPUT_AOV ||
        node->special_type == SHADER_SPECIAL_TYPE_OSL || hasClosure(node->outputs))
    {
      if (isColor) {
        return true;
      }
      continue;
    }
    if (!isColor && (dynamic_cast<const TextureNode *>(node) || input->name() == "Fac" ||
                     input->name() == "Factor"))
    {
      continue;
    }
    if (!visited.insert(node).second) {
      continue;
    }
    for (const ShaderOutput *next : node->outputs) {
      if (DrivesColor(next, visited)) {
        return true;
      }
    }
  }
  return false;
}

/* Cycles color space of the colorSpace metadata of a constant, empty for none. */
ustring ConstantColorSpace(const std::string &name)
{
  if (name.empty() || name == "raw" || name == "identity" || name == "data" || name == "unknown" ||
      name == "auto")
  {
    return ustring();
  }
#ifdef WITH_OCIO
  try {
    const OCIO::ConstConfigRcPtr config = OCIO::GetCurrentConfig();
    if (!config || !config->hasRole(OCIO::ROLE_SCENE_LINEAR)) {
      return ustring();
    }
  }
  catch (const OCIO::Exception &) {
    return ustring();
  }
#endif
  if (name == "srgb_texture" || name == "srgb_rec709_scene" || name == "sRGB") {
    return u_colorspace_srgb;
  }
  if (name == "lin_rec709" || name == "lin_srgb" || name == "lin_rec709_scene") {
    return u_colorspace_rec709;
  }
  /* Other names as the configuration has them, like Karma: not MaterialX's gamma22, which Karma
   * leaves as it is. */
  std::string space = name;
  if (name == "acescg" || name == "lin_ap1" || name == "lin_ap1_scene") {
    space = "ACEScg";
  }
  return ColorSpaceManager::colorspace_exists(space.c_str()) ? ustring(space) : ustring();
}

}  // namespace

ustring UsdImageColorSpace(const std::string &colorSpace)
{
  if (colorSpace.empty() || colorSpace == "auto") {
    return u_colorspace_auto;
  }
  /* Cycles' builtin sRGB transform (__builtin_srgb, not an OCIO color space) for float images,
   * which automatic detection reads as linear. Byte images keep automatic detection. */
  if (colorSpace == "sRGB") {
    return u_colorspace_srgb_float;
  }
  /* "Non-Color" is Blender's name, which Houdini's configurations do not have. */
  if (colorSpace == "raw" || colorSpace == "identity" || colorSpace == "Non-Color") {
    return u_colorspace_data;
  }
  /* USD's standard names (UsdColorSpaceAPI): aliases in Houdini's configurations, Cycles' own
   * spaces in configurations without them (else OpenColorIO reads them as scene linear). */
  if (!ColorSpaceManager::colorspace_exists(colorSpace.c_str())) {
    if (colorSpace == "srgb_rec709_scene") {
      return u_colorspace_srgb;
    }
    if (colorSpace == "unknown") {
      return u_colorspace_auto;
    }
    if (colorSpace == "lin_rec709_scene") {
      return u_colorspace_rec709;
    }
    if (colorSpace == "lin_ap1_scene" && ColorSpaceManager::colorspace_exists("ACEScg")) {
      return ustring("ACEScg");
    }
    /* The other standard names (lin_ap0_scene, g22_rec709_scene, ...), once per name. */
    if (colorSpace.size() > 6 && colorSpace.compare(colorSpace.size() - 6, 6, "_scene") == 0) {
      static std::mutex mutex;
      static std::set<std::string> warned;
      const std::lock_guard lock(mutex);
      if (warned.insert(colorSpace).second) {
        TF_WARN(
            "Image color space %s is not in the OpenColorIO configuration: read as scene "
            "linear",
            colorSpace.c_str());
      }
    }
  }
  return ustring(colorSpace);
}

void ResolveAutoColorSpace(ShaderNode *node, const std::string &source, const std::string &file)
{
  const SocketType *socket = node->type->find_input(ustring("colorspace"));
  if (!socket || source.empty() || node->get_string(*socket) != u_colorspace_auto) {
    return;
  }
  std::set<const ShaderNode *> visited;
  if (DrivesColor(node->output("Color"), visited)) {
    node->set(*socket, AutoColorSpace(source, file));
  }
}

GfVec3f SceneLinearColor(const GfVec3f &color, const std::string &colorSpace)
{
  const ustring space = ConstantColorSpace(colorSpace);
  if (space.empty()) {
    return color;
  }
  float pixel[4] = {color[0], color[1], color[2], 1.0f};
  ColorSpaceManager::to_scene_linear(space, pixel, 1, 1, 4, true, false, true);
  return GfVec3f(pixel[0], pixel[1], pixel[2]);
}

HdMaterialNetworkSchema SceneLinearColors(const HdMaterialNetworkSchema &network,
                                          const SdfPath &id)
{
  /* Most materials have no such colors: look before the network is copied. */
  HdMaterialNodeContainerSchema nodes = network.GetNodes();
  std::vector<std::pair<TfToken, TfToken>> colors;
  for (const TfToken &nodeName : nodes.GetNames()) {
    const HdMaterialNodeParameterContainerSchema params = nodes.Get(nodeName).GetParameters();
    for (const TfToken &name : params.GetNames()) {
      const HdMaterialNodeParameterSchema param = params.Get(name);
      const HdTokenDataSourceHandle space = param.GetColorSpace();
      const HdTokenDataSourceHandle type = space ? param.GetTypeName() : nullptr;
      if (type && type->GetTypedValue(0.0f).GetString().starts_with("color") &&
          !ConstantColorSpace(space->GetTypedValue(0.0f).GetString()).empty())
      {
        colors.emplace_back(nodeName, name);
      }
    }
  }
  if (colors.empty()) {
    return network;
  }

  HdDataSourceMaterialNetworkInterface networkInterface(id, network.GetContainer(), nullptr);
  for (const auto &[nodeName, name] : colors) {
    HdMaterialNetworkInterface::NodeParamData data = networkInterface.GetNodeParameterData(
        nodeName, name);
    const std::string space = data.colorSpace.GetString();
    if (data.value.IsHolding<GfVec3f>()) {
      data.value = SceneLinearColor(data.value.UncheckedGet<GfVec3f>(), space);
    }
    else if (data.value.IsHolding<GfVec4f>()) {
      const GfVec4f color = data.value.UncheckedGet<GfVec4f>();
      const GfVec3f rgb = SceneLinearColor(GfVec3f(color[0], color[1], color[2]), space);
      data.value = GfVec4f(rgb[0], rgb[1], rgb[2], color[3]);
    }
    else {
      continue;
    }
    data.colorSpace = TfToken();
    networkInterface.SetNodeParameterData(nodeName, name, data);
  }
  return HdMaterialNetworkSchema(networkInterface.Finish());
}

HdContainerDataSourceHandle SceneLinearLight(const HdContainerDataSourceHandle &primDs,
                                             const HdContainerDataSourceHandle &light)
{
  static const TfToken kma("kma");
  const HdMaterialNetworkSchema network =
      HdMaterialSchema::GetFromParent(primDs).GetMaterialNetwork(TfTokenVector{kma});
  const HdTokenDataSourceHandle nodePath =
      network.GetTerminals().Get(HdMaterialTerminalTokens->light).GetUpstreamNodePath();
  const HdMaterialNodeParameterContainerSchema params =
      network.GetNodes().Get(nodePath ? nodePath->GetTypedValue(0.0f) : TfToken()).GetParameters();
  HdContainerDataSourceHandle result = light;
  for (const TfToken &name :
       {HdLightTokens->color, HdLightTokens->shadowColor, HdLightTokens->shapingFocusTint})
  {
    HdTokenDataSourceHandle space =
        params.Get(TfToken("inputs:" + name.GetString())).GetColorSpace();
    if (!space) {
      space = params.Get(name).GetColorSpace();
    }
    const HdVec3fDataSourceHandle color = HdVec3fDataSource::Cast(light ? light->Get(name) :
                                                                          nullptr);
    if (space && color && !ConstantColorSpace(space->GetTypedValue(0.0f).GetString()).empty()) {
      result = HdOverlayContainerDataSource::New(
          HdRetainedContainerDataSource::New(
              name,
              HdRetainedTypedSampledDataSource<GfVec3f>::New(SceneLinearColor(
                  color->GetTypedValue(0.0f), space->GetTypedValue(0.0f).GetString()))),
          result);
    }
  }
  return result;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
