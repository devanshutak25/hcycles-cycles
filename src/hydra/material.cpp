/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/material.h"
#ifdef WITH_HYDRA_MATERIALX
#  include "hydra/materialx.h"
#endif
#ifdef WITH_HOUDINI_IMAGES
#  include "hydra/houdini_image.h"
#endif
#include "hydra/color_space.h"
#include "hydra/decal.h"
#include "hydra/dome_texture.h"
#include "hydra/graph_util.h"
#include "hydra/node_util.h"
#include "hydra/normal_map.h"
#include "hydra/outline.h"
#include "hydra/parallax_occlusion.h"
#include "hydra/session.h"
#include "hydra/si_observer.h"
#include "hydra/util.h"
#ifdef WITH_OSL
#  include "scene/osl.h"
#endif
#include "scene/light.h"
#include "scene/scene.h"
#include "scene/shader.h"
// After shader.h, so that Background::set_shader uses the correct set()
#include "scene/background.h"
#include "scene/shader_graph.h"
#include "session/session.h"
#include "scene/shader_nodes.h"
#include "scene/shader_nodes_mx.h"
#include "util/colorspace.h"
#include "util/log.h"
#include "util/md5.h"
#include "util/path.h"
#include "util/string.h"
#include "util/time.h"

#include <pxr/base/js/json.h>
#include <pxr/base/tf/getenv.h>
#include <pxr/base/tf/stopwatch.h>
#include <pxr/imaging/hd/material.h>
#include <pxr/imaging/hd/dataSourceHash.h>
#include <pxr/imaging/hd/materialConnectionSchema.h>
#include <pxr/imaging/hd/materialNetworkSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/usd/ar/asset.h>
#include <pxr/usd/ar/resolvedPath.h>
#include <pxr/usd/ar/resolver.h>

#include <OpenImageIO/filesystem.h>
#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* The session and material of the material sync on this thread, for MaterialWarning(). */
static thread_local std::pair<HdCyclesSession *, const SdfPath *> t_warningScope = {nullptr,
                                                                                    nullptr};

void MaterialWarning(const std::string &text, const std::string &key)
{
  std::string message = text;
  std::string id = key.empty() ? text : key;
  bool first;
  if (HdCyclesSession *const session = t_warningScope.first) {
    /* Named by the prim being synced (node paths are relative to the material), and kept per
     * prim: the same node name in two materials gives two warnings. */
    const SdfPath &path = *t_warningScope.second;
    const std::string &prim = path.GetString();
    /* The console line starts with the full path. The render stats keep the kind of warning
     * first and the path (its last 2 elements) after, so a deep path is not what gets cut. */
    std::string suffix;
    if (message.find(prim) == std::string::npos) {
      message = prim + ": " + message;
      suffix = " (" +
               (path.GetPathElementCount() > 2 ?
                    ".../" + path.GetParentPath().GetName() + "/" + path.GetName() :
                    prim) +
               ")";
    }
    id = prim + "\n" + id;
    first = session->AddMaterialWarning(prim, id, suffix.empty() ? message : text, suffix);
  }
  else {
    /* Outside a material or light sync (geometry, settings): once per process. */
    static thread_mutex mutex;
    static std::set<std::string> warned;
    const std::lock_guard<thread_mutex> lock(mutex);
    /* Bounded: past 1024 keys, warnings print again. */
    if (warned.size() >= 1024) {
      warned.clear();
    }
    first = warned.insert(id).second;
  }
  if (first) {
    TF_WARN("%s", message.c_str());
    /* husk hides TF warnings, the Cycles log reaches its output. */
    LOG_WARNING << message;
  }
}

MaterialWarningScope::MaterialWarningScope(HdCyclesSession *session, const SdfPath &id)
    : _previous(std::exchange(t_warningScope, std::make_pair(session, &id)))
{
}

MaterialWarningScope::~MaterialWarningScope()
{
  t_warningScope = _previous;
}

/* Normalize a material network node name to a full SdfPath. The schema may
 * provide a full path, a bare identifier, or a path relative to the material
 * for a node inside a node graph. */
static SdfPath MaterialNodeNameToSdfPath(const TfToken &nodeName)
{
  const std::string &s = nodeName.GetString();
  if (!SdfPath::IsValidPathString(s)) {
    return SdfPath::EmptyPath();
  }
  return SdfPath(s).MakeAbsolutePath(SdfPath::AbsoluteRootPath());
}

/* USD property names cannot contain '.', so replace '.' with '_'. */
std::string SanitizeName(const std::string &name)
{
  std::string sanitized = name;
  std::replace(sanitized.begin(), sanitized.end(), '.', '_');
  return sanitized;
}

/* Houdini's AOV Output node has a "shader" input passed through to its "out" output, see
 * shader2hda.py. */
static const TfToken kAovPassThroughInput("shader");

static bool IsAovPassThrough(const ShaderNode *node, const TfToken &socketName)
{
  return node && node->type->name == "aov_output" &&
         (socketName == kAovPassThroughInput || socketName == "out");
}

/* OSL script node, like Blender's Script node: "cycles_script" with the shader file (.osl or
 * .oso) in "filepath", its inputs and outputs are the shader parameters. */
static const TfToken kScriptFilepath("filepath");

static std::string GetFilepath(const VtValue &value)
{
  if (value.IsHolding<SdfAssetPath>()) {
    const SdfAssetPath &asset = value.UncheckedGet<SdfAssetPath>();
    return asset.GetResolvedPath().empty() ? asset.GetAssetPath() : asset.GetResolvedPath();
  }
  return VtValue::Cast<std::string>(value).GetWithDefault(std::string());
}

/* OSL node from a shader file, or from its bytecode when given (the file is then only a name). */
static ShaderNode *CreateOSLNode(ShaderGraph *graph,
                                 Scene *scene,
                                 const std::string &filepath,
                                 const SdfPath &nodePath,
                                 const std::string &bytecode = "")
{
  if (filepath.empty()) {
    TF_WARN("Script node '%s' has no shader file", nodePath.GetText());
    return nullptr;
  }
#ifdef WITH_OSL
  if (!scene->shader_manager->use_osl()) {
    TF_WARN(
        "Script node '%s' needs Open Shading Language (render setting) and a CPU or OptiX "
        "device",
        nodePath.GetText());
    return nullptr;
  }
  ShaderNode *node;
  if (bytecode.empty()) {
    node = OSLShaderManager::osl_node(graph, scene, filepath, "");
  }
  else {
    MD5Hash md5;
    md5.append(bytecode);
    node = OSLShaderManager::osl_node(graph, scene, "", md5.get_hex(), bytecode);
  }
  if (!node) {
    TF_WARN("Script node '%s' could not load '%s'", nodePath.GetText(), filepath.c_str());
  }
  return node;
#else
  (void)graph;
  (void)scene;
  (void)bytecode;
  TF_WARN("Script node '%s' needs a build with OSL", nodePath.GetText());
  return nullptr;
#endif
}

static ShaderNode *CreateScriptNode(ShaderGraph *graph,
                                    Scene *scene,
                                    HdMaterialNodeParameterContainerSchema params,
                                    const SdfPath &nodePath)
{
  const auto valueDs = params.Get(kScriptFilepath).GetValue();
  return CreateOSLNode(
      graph, scene, valueDs ? GetFilepath(valueDs->GetValue(0.0f)) : std::string(), nodePath);
}

/* Raycast "Attributes" panel, like Blender's Raycast node: a string parameter "attribute<N>" names
 * an attribute to read at the hit point, through the outputs "attribute<N>" (color or vector),
 * "attribute<N>_fac" and "attribute<N>_alpha" (see shader2hda.py). The outputs depend on the
 * parameters, so they are added when the node is created, before the connections. */
static bool IsRaycastAttribute(const ShaderNode *node, const TfToken &name)
{
  return node->type == RaycastNode::get_node_type() && name.GetString().starts_with("attribute");
}

static void AddRaycastAttributeOutputs(ShaderNode *node,
                                       HdMaterialNodeParameterContainerSchema params)
{
  for (const TfToken &name : params.GetNames()) {
    if (!IsRaycastAttribute(node, name)) {
      continue;
    }
    const auto valueDs = params.Get(name).GetValue();
    const VtValue value = valueDs ? valueDs->GetValue(0.0f) : VtValue();
    if (!value.IsHolding<std::string>() || value.UncheckedGet<std::string>().empty()) {
      continue;
    }
    const ustring attribute(value.UncheckedGet<std::string>());
    RaycastNode *raycast = static_cast<RaycastNode *>(node);
    raycast->add_output_attribute_socket(
        attribute, RaycastNode::ATTR_OUTPUT_FLOAT3, ustring(name.GetString()));
    raycast->add_output_attribute_socket(
        attribute, RaycastNode::ATTR_OUTPUT_FLOAT, ustring(name.GetString() + "_fac"));
    raycast->add_output_attribute_socket(
        attribute, RaycastNode::ATTR_OUTPUT_FLOAT_ALPHA, ustring(name.GetString() + "_alpha"));
  }
}

/* A shader implemented by an OSL file (info:implementationSource = "sourceAsset" with
 * info:OSL:sourceAsset), e.g. Houdini's OSL shader nodes, is a script node too. */
static ShaderNode *CreateSourceAssetNode(ShaderGraph *graph,
                                         Scene *scene,
                                         const HdContainerDataSourceHandle &typeInfo,
                                         const SdfPath &nodePath)
{
  if (!typeInfo) {
    return nullptr;
  }
  const auto value = [&](const char *name) {
    const auto valueDs = HdSampledDataSource::Cast(typeInfo->Get(TfToken(name)));
    return valueDs ? valueDs->GetValue(0.0f) : VtValue();
  };

  const std::string implementation =
      VtValue::Cast<TfToken>(value("implementationSource")).GetWithDefault(TfToken()).GetString();
  if (implementation == "sourceAsset") {
    const std::string filepath = GetFilepath(value("OSL:sourceAsset"));
    if (filepath.empty() || path_is_file(filepath)) {
      return filepath.empty() ? nullptr : CreateOSLNode(graph, scene, filepath, nodePath);
    }
    /* Not a file, e.g. Houdini serves the compiled OSL of its shader nodes through its asset
     * resolver. */
    std::string bytecode;
    if (const std::shared_ptr<ArAsset> asset = ArGetResolver().OpenAsset(ArResolvedPath(filepath)))
    {
      if (const std::shared_ptr<const char> buffer = asset->GetBuffer()) {
        bytecode.assign(buffer.get(), asset->GetSize());
      }
    }
    if (bytecode.empty()) {
      TF_WARN("Script node '%s' could not read '%s'", nodePath.GetText(), filepath.c_str());
      return nullptr;
    }
    return CreateOSLNode(graph, scene, filepath, nodePath, bytecode);
  }
  if (implementation == "sourceCode") {
    const std::string code =
        VtValue::Cast<std::string>(value("OSL:sourceCode")).GetWithDefault(std::string());
    if (code.empty()) {
      return nullptr;
    }
    /* Cycles compiles shader files, so write the code to a file named by its hash. */
    MD5Hash md5;
    md5.append(code);
    const std::string dir = path_join(std::filesystem::temp_directory_path().string(),
                                      "hdCycles_osl");
    const std::string filepath = path_join(dir, md5.get_hex() + ".osl");
    if (!path_is_file(filepath) && !path_write_text(filepath, code)) {
      TF_WARN("Script node '%s' could not write '%s'", nodePath.GetText(), filepath.c_str());
      return nullptr;
    }
    return CreateOSLNode(graph, scene, filepath, nodePath);
  }
  return nullptr;
}

/* Default values for Cycles shader node sockets that differ from the Cycles socket defaults,
 * read from "shader_defaults.json" in the resource directory. Host integrations write this
 * when their shader node UI shows other defaults, e.g. the Houdini shader nodes show Blender's
 * defaults. Hosts only write values that differ from the UI default to USD, so the render only
 * matches the UI when these are applied first. */
class ShaderNodeDefaults {
  using Defaults = std::vector<std::pair<ustring, VtValue>>;

 public:
  ShaderNodeDefaults()
  {
    const string filepath = path_get("shader_defaults.json");
    if (!path_exists(filepath)) {
      return;
    }
    string text;
    if (!path_read_text(filepath, text)) {
      TF_WARN("Could not read shader node defaults from '%s'", filepath.c_str());
      return;
    }
    JsParseError error;
    const JsValue root = JsParseString(text, &error);
    if (!root.IsObject()) {
      TF_WARN("Could not parse shader node defaults from '%s', line %u: %s",
              filepath.c_str(),
              error.line,
              error.reason.c_str());
      return;
    }
    for (const auto &[nodeName, sockets] : root.GetJsObject()) {
      if (!sockets.IsObject()) {
        continue;
      }
      Defaults &defaults = _nodes[nodeName];
      for (const auto &[socketName, value] : sockets.GetJsObject()) {
        VtValue converted = ConvertValue(value);
        if (!converted.IsEmpty()) {
          defaults.emplace_back(ustring(socketName), std::move(converted));
        }
      }
    }
  }

  void Apply(ShaderNode *node, const string &nodeType) const
  {
    const auto it = _nodes.find(nodeType);
    if (it == _nodes.end()) {
      return;
    }
    for (const auto &[socketName, value] : it->second) {
      if (const SocketType *socket = node->type->find_input(socketName)) {
        SetNodeValue(node, *socket, value);
      }
    }
  }

 private:
  static VtValue ConvertValue(const JsValue &value)
  {
    if (value.IsBool()) {
      return VtValue(value.GetBool());
    }
    if (value.IsInt()) {
      return VtValue(value.GetInt());
    }
    if (value.IsReal()) {
      return VtValue(float(value.GetReal()));
    }
    if (value.IsString()) {
      return VtValue(value.GetString());
    }
    if (value.IsArrayOf<double>()) {
      const std::vector<double> array = value.GetArrayOf<double>();
      if (array.size() == 2) {
        return VtValue(GfVec2f(array[0], array[1]));
      }
      if (array.size() == 3) {
        return VtValue(GfVec3f(array[0], array[1], array[2]));
      }
    }
    return VtValue();
  }

  std::unordered_map<string, Defaults> _nodes;
};

static const ShaderNodeDefaults &GetShaderNodeDefaults()
{
  static const ShaderNodeDefaults defaults;
  return defaults;
}

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(CyclesMaterialTokens,
    (cycles)
    (vex)
    ((cyclesSurface, "cycles:surface"))
    ((cyclesDisplacement, "cycles:displacement"))
    ((cyclesVolume, "cycles:volume"))
    (UsdPreviewSurface)
    (UsdUVTexture)
    (UsdPrimvarReader_float)
    (UsdPrimvarReader_float2)
    (UsdPrimvarReader_float3)
    (UsdPrimvarReader_float4)
    (UsdPrimvarReader_int)
    (UsdPrimvarReader_normal)
    (UsdPrimvarReader_point)
    (UsdPrimvarReader_vector)
    (UsdTransform2d)
    (a)
    (rgb)
    (r)
    (g)
    (b)
    (result)
    (st)
    (wrapS)
    (wrapT)
    (periodic)
    (specularColor)
    (useSpecularWorkflow)
    (ior)
    (scale)
    (bias)
    (metallic)
    (fallback)
    (opacityThreshold)
    (kma_hair)
    (kma_fur)
    (kma_fur_2)
    (medulla_radius)
    (medulla_phase)
    (medulla_diffuse)
    (medulla_opacity)
    (medulla_pigment)
    (wetness)
    (wetness_color)
    (wetness_ior)
    (wetness_roughness)
    (shift)
    (roughnessAnisotropic)
    (roughnessAzimuthal)
    (roughness_advanced)
    (base)
    (thicknessScale)
    (tint)
    (diffuse)
    (diffuseColor)
    (in)
    (rotation)
    (translation)
);
// clang-format on

/* The value of a node parameter, or `fallback` when it is not authored. */
template<typename T>
static T GetParameter(const HdMaterialNodeParameterContainerSchema &params,
                      const TfToken &name,
                      const T &fallback)
{
  const HdSampledDataSourceHandle ds = params.Get(name).GetValue();
  return ds ? VtValue::Cast<T>(ds->GetValue(0.0f)).GetWithDefault(fallback) : fallback;
}

/* USD's fallback input of texture and primvar readers (float, float2, float3, float4 or int), as
 * a color and alpha, or `value` when it is not authored. */
static GfVec4f GetFallback(const HdMaterialNodeParameterContainerSchema &params,
                           const GfVec4f &value)
{
  const HdSampledDataSourceHandle ds = params.Get(CyclesMaterialTokens->fallback).GetValue();
  const VtValue fallback = ds ? ds->GetValue(0.0f) : VtValue();
  if (fallback.IsHolding<float>() || fallback.IsHolding<int>()) {
    const float f = VtValue::Cast<float>(fallback).Get<float>();
    return GfVec4f(f, f, f, 1.0f);
  }
  if (fallback.IsHolding<GfVec2f>()) {
    const GfVec2f v = fallback.UncheckedGet<GfVec2f>();
    return GfVec4f(v[0], v[1], 0.0f, 1.0f);
  }
  if (fallback.IsHolding<GfVec3f>()) {
    const GfVec3f v = fallback.UncheckedGet<GfVec3f>();
    return GfVec4f(v[0], v[1], v[2], 1.0f);
  }
  return VtValue::Cast<GfVec4f>(fallback).GetWithDefault(value);
}

/* Simple class to handle remapping of USDPreviewSurface nodes and parameters to Cycles
 * equivalents. */
class UsdToCyclesMapping {
  using ParamMap = std::unordered_map<TfToken, ustring, TfToken::HashFunctor>;

 public:
  UsdToCyclesMapping(const char *nodeType, ParamMap paramMap)
      : _nodeType(nodeType), _paramMap(std::move(paramMap))
  {
  }

  ustring nodeType() const
  {
    return _nodeType;
  }

  bool hasParameterMapping(const TfToken &name) const
  {
    return _paramMap.find(name) != _paramMap.end();
  }

  /* Set the values where the USD and Cycles defaults differ, on a new node. */
  virtual void initialize(ShaderNode * /*node*/) const {}

  /* Whether a USD input applies, given the other parameters of the node. */
  virtual bool isInputUsed(const TfToken & /*name*/,
                           const HdMaterialNodeParameterContainerSchema & /*params*/) const
  {
    return true;
  }

  /* Add the nodes that an input needs besides its socket, once the graph is linked. A node whose
   * closure needs more nodes after it replaces `node` by the last one, for the terminals. */
  virtual void finalize(ShaderGraph * /*graph*/,
                        ShaderNode *& /*node*/,
                        const HdMaterialNodeParameterContainerSchema & /*params*/) const
  {
  }

  virtual std::string parameterName(const TfToken &name,
                                    const ShaderInput *inputConnection,
                                    VtValue * /*value*/ = nullptr) const
  {
    /* UsdNode.name -> Node.input. These all follow a simple pattern that we can just
     * remap based on the name or 'Node.input' type. */
    if (inputConnection) {
      if (name == CyclesMaterialTokens->a) {
        return "alpha";
      }
      if (name == CyclesMaterialTokens->rgb) {
        return "color";
      }
      /* UsdUVTexture's channels of the color, separated by UsdToCyclesTexture::channel(). */
      if (name == CyclesMaterialTokens->r || name == CyclesMaterialTokens->g ||
          name == CyclesMaterialTokens->b)
      {
        return "color";
      }

      if (name == CyclesMaterialTokens->result) {
        switch (inputConnection->socket_type.type) {
          case SocketType::BOOLEAN:
          case SocketType::FLOAT:
          case SocketType::INT:
          case SocketType::UINT:
            /* Alpha is 1 for attributes without alpha, Fac is the value (or average). */
            return "fac";
          case SocketType::COLOR:
          case SocketType::VECTOR:
          case SocketType::POINT:
          case SocketType::NORMAL:
          default:
            return "color";
        }
      }
    }

    /* Simple mapping case */
    const auto it = _paramMap.find(name);
    return it != _paramMap.end() ? it->second.string() : name.GetString();
  }

  /* The output a USD output links from, given the one parameterName() found: for outputs that
   * need a node after it. */
  virtual ShaderOutput *channel(ShaderGraph * /*graph*/,
                                ShaderOutput *output,
                                const TfToken & /*name*/) const
  {
    return output;
  }

 private:
  const ustring _nodeType;
  ParamMap _paramMap;
};

/* The wrap mode stored in a texture file, for UsdUVTexture's useMetadata, like Karma's
 * teximport("texture:swrap"): OIIO's "wrapmodes" of .tx, .exr and .tif textures (maketx,
 * imaketx --wrap), the "swrap" and "twrap" texture options of a .rat. Black for files without it.
 * Only the header is read, once per file (again when it changes). Returns the s and t modes. */
static std::pair<ExtensionType, ExtensionType> GetFileWrap(const std::string &filename)
{
  if (filename.empty()) {
    return {EXTENSION_CLIP, EXTENSION_CLIP};
  }
  static std::mutex mutex;
  static std::map<std::string, std::pair<ExtensionType, ExtensionType>> cache;
  std::error_code ec;
  const std::string key = filename + "|" +
                          std::to_string(std::filesystem::last_write_time(filename, ec)
                                             .time_since_epoch()
                                             .count());
  {
    const std::lock_guard<std::mutex> lock(mutex);
    if (const auto it = cache.find(key); it != cache.end()) {
      return it->second;
    }
  }
  std::string wrap;
#ifdef WITH_HOUDINI_IMAGES
  wrap = HdCycles::HoudiniImageWrap(filename);
#endif
  if (wrap.empty()) {
    if (const auto in = OIIO::ImageInput::open(filename)) {
      wrap = in->spec().get_string_attribute("wrapmodes");
    }
    else {
      OIIO::geterror();
    }
  }
  /* "s,t" or one mode for both. */
  const size_t comma = wrap.find(',');
  const auto parse = [](const std::string &mode) {
    return mode == "clamp"    ? EXTENSION_EXTEND :
           mode == "periodic" ? EXTENSION_REPEAT :
           mode == "mirror"   ? EXTENSION_MIRROR :
                                EXTENSION_CLIP;
  };
  const std::pair<ExtensionType, ExtensionType> extension(
      parse(wrap.substr(0, comma)),
      parse(comma == std::string::npos ? wrap : wrap.substr(comma + 1)));
  const std::lock_guard<std::mutex> lock(mutex);
  cache[key] = extension;
  return extension;
}

class UsdToCyclesTexture : public UsdToCyclesMapping {
 public:
  using UsdToCyclesMapping::UsdToCyclesMapping;

  void initialize(ShaderNode *node) const override
  {
    /* wrapS and wrapT default to useMetadata, black without wrap metadata in the file (USD spec,
     * Karma), where Cycles repeats. */
    static_cast<ImageTextureNode *>(node)->set_extension(EXTENSION_CLIP);
    static_cast<ImageTextureNode *>(node)->set_extension_t(EXTENSION_CLIP);
  }

  std::string parameterName(const TfToken &name,
                            const ShaderInput *inputConnection,
                            VtValue *value) const override
  {
    if (value) {
      /* Remap UsdUVTexture.wrapS and UsdUVTexture.wrapT to the extension and extension_t of
       * cycles_image_texture. */
      if (name == CyclesMaterialTokens->wrapS || name == CyclesMaterialTokens->wrapT) {
        const std::string valueString = VtValue::Cast<std::string>(*value).Get<std::string>();

        /* A value of 'repeat' in USD is equivalent to 'periodic' in Cycles. */
        if (valueString == "repeat") {
          *value = VtValue(CyclesMaterialTokens->periodic);
        }

        return name == CyclesMaterialTokens->wrapS ? "extension" : "extension_t";
      }
    }

    return UsdToCyclesMapping::parameterName(name, inputConnection, value);
  }

  /* The r, g and b outputs are the channels of the color, from one Separate Color node per
   * texture: linked to a float input, the color would convert to its luminance. A single channel
   * texture repeats its value in all three, like the spec says (Cycles loads it as gray). */
  ShaderOutput *channel(ShaderGraph *graph,
                        ShaderOutput *output,
                        const TfToken &name) const override
  {
    const char *socket = name == CyclesMaterialTokens->r ? "Red" :
                         name == CyclesMaterialTokens->g ? "Green" :
                         name == CyclesMaterialTokens->b ? "Blue" :
                                                           nullptr;
    if (!socket || !output) {
      return output;
    }
    SeparateColorNode *separate = nullptr;
    for (ShaderInput *link : output->links) {
      if (link->parent->type == SeparateColorNode::get_node_type() &&
          static_cast<SeparateColorNode *>(link->parent)->get_color_type() ==
              NODE_COMBSEP_COLOR_RGB)
      {
        separate = static_cast<SeparateColorNode *>(link->parent);
        break;
      }
    }
    if (!separate) {
      separate = graph->create_node<SeparateColorNode>();
      graph->connect(output, separate->input("Color"));
    }
    return separate->output(socket);
  }

  bool isInputUsed(const TfToken &name,
                   const HdMaterialNodeParameterContainerSchema &params) const override
  {
    /* useMetadata is read from the file in finalize(). */
    if (name == CyclesMaterialTokens->wrapS || name == CyclesMaterialTokens->wrapT) {
      return GetParameter(params, name, std::string()) != "useMetadata";
    }
    /* Applied to the outputs in finalize(), they are not the texture mapping "Scale". */
    return name != CyclesMaterialTokens->scale && name != CyclesMaterialTokens->bias &&
           name != CyclesMaterialTokens->fallback;
  }

  void finalize(ShaderGraph *graph,
                ShaderNode *&node,
                const HdMaterialNodeParameterContainerSchema &params) const override
  {
    /* A missing file or UDIM tile reads the fallback, (0, 0, 0, 1) by default, like in Karma and
     * Storm, instead of Cycles' pink. */
    ImageTextureNode *image = static_cast<ImageTextureNode *>(node);
    const GfVec4f fallback = GetFallback(params, GfVec4f(0.0f, 0.0f, 0.0f, 1.0f));
    image->set_missing(make_float3(fallback[0], fallback[1], fallback[2]));
    image->set_missing_alpha(fallback[3]);

    /* UDIM tiles clamp to their edges whatever the wrap, like Karma: the other modes blend the
     * opposite edge of the tile, or black, into the tile borders. */
    const std::string file = image->get_filename().string();
    if (file.find("<UDIM>") != std::string::npos || file.find("<UVTILE>") != std::string::npos) {
      image->set_extension(EXTENSION_EXTEND);
      image->set_extension_t(EXTENSION_EXTEND);
    }
    else {
      /* useMetadata (or unauthored): the wrap of this axis stored in the file, like Karma. */
      const auto useMetadata = [&](const TfToken &name) {
        return GetParameter(params, name, std::string("useMetadata")) == "useMetadata";
      };
      const bool metadataS = useMetadata(CyclesMaterialTokens->wrapS);
      const bool metadataT = useMetadata(CyclesMaterialTokens->wrapT);
      if (metadataS || metadataT) {
        const auto [wrapS, wrapT] = GetFileWrap(ResolvePackagedFile(file));
        if (metadataS) {
          image->set_extension(wrapS);
        }
        if (metadataT) {
          image->set_extension_t(wrapT);
        }
      }
    }
    clipOutside(graph, image);

    /* Karma's colors have associated alpha, straight files premultiplied per texel in linear
     * space, also when the alpha is used. The scale and bias apply to these colors. */
    image->set_alpha_type(IMAGE_ALPHA_AUTO_SCENE_LINEAR);
  }

  /* Black outside 0..1, the black wrap (also unauthored or useMetadata without file metadata), as
   * Karma: Cycles' clip extension also blends black into the outer half texel inside 0..1. So the
   * image clamps on a black axis and its linked outputs are multiplied by 1 where the coordinate
   * is in 0..1 there, else 0. Runs after scaleBias(), the relink puts the mask between the image
   * and it. */
  static void clipOutside(ShaderGraph *graph, ImageTextureNode *image)
  {
    const bool clipS = image->get_extension() == EXTENSION_CLIP;
    const bool clipT = image->get_extension_t() == EXTENSION_CLIP;
    if (!clipS && !clipT) {
      return;
    }
    if (clipS) {
      image->set_extension(EXTENSION_EXTEND);
    }
    if (clipT) {
      image->set_extension_t(EXTENSION_EXTEND);
    }
    ShaderOutput *color = image->output("Color");
    ShaderOutput *alpha = image->output("Alpha");
    if (color->links.empty() && alpha->links.empty()) {
      return;
    }
    ShaderInput *vector = image->input("Vector");
    ShaderOutput *uv = vector->link;
    if (!uv) {
      /* The default an unlinked image vector uses. */
      uv = graph->create_node<TextureCoordinateNode>()->output("UV");
      graph->connect(uv, vector);
    }
    SeparateXYZNode *separate = graph->create_node<SeparateXYZNode>();
    graph->connect(uv, separate->input("Vector"));
    MathNode *mask = graph->create_node<MathNode>();
    mask->set_math_type(NODE_MATH_MULTIPLY);
    mask->set_value1(1.0f);
    mask->set_value2(1.0f);
    for (const char *axis : {"X", "Y"}) {
      if (!(axis[0] == 'X' ? clipS : clipT)) {
        continue;
      }
      /* |u - 0.5| <= 0.5 */
      MathNode *inside = graph->create_node<MathNode>();
      inside->set_math_type(NODE_MATH_COMPARE);
      inside->set_value2(0.5f);
      inside->set_value3(0.5f);
      graph->connect(separate->output(axis), inside->input("Value1"));
      graph->connect(inside->output("Value"), mask->input(axis[0] == 'X' ? "Value1" : "Value2"));
    }
    if (!color->links.empty()) {
      VectorMathNode *masked = graph->create_node<VectorMathNode>();
      masked->set_math_type(NODE_VECTOR_MATH_SCALE);
      graph->relink(color, masked->output("Vector"));
      graph->connect(color, masked->input("Vector1"));
      graph->connect(mask->output("Value"), masked->input("Scale"));
    }
    if (!alpha->links.empty()) {
      MathNode *masked = graph->create_node<MathNode>();
      masked->set_math_type(NODE_MATH_MULTIPLY);
      graph->relink(alpha, masked->output("Value"));
      graph->connect(alpha, masked->input("Value1"));
      graph->connect(mask->output("Value"), masked->input("Value2"));
    }
  }

  /* The outputs are the texture values times scale plus bias, e.g. to unpack normal maps, also
   * the channels of channel() after them. `linked` is the Vector Math node that connections to
   * scale and bias link to (UpdateConnections()), or nullptr.
   * shortcut: a connection scales the color only, the alpha uses the authored value: Cycles
   * outputs have no 4th component to link it from. */
  void scaleBias(ShaderGraph *graph,
                 ShaderNode *node,
                 const HdMaterialNodeParameterContainerSchema &params,
                 ShaderNode *linked) const
  {
    const GfVec4f scale = GetParameter(params, CyclesMaterialTokens->scale, GfVec4f(1.0f));
    const GfVec4f bias = GetParameter(params, CyclesMaterialTokens->bias, GfVec4f(0.0f));
    const bool scaled = scale != GfVec4f(1.0f) || bias != GfVec4f(0.0f);
    ShaderOutput *color = node->output("Color");
    ShaderOutput *alpha = node->output("Alpha");
    if ((scaled || linked) && !color->links.empty()) {
      VectorMathNode *math = linked ? static_cast<VectorMathNode *>(linked) :
                                      graph->create_node<VectorMathNode>();
      math->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
      math->set_vector2(make_float3(scale[0], scale[1], scale[2]));
      math->set_vector3(make_float3(bias[0], bias[1], bias[2]));
      graph->relink(color, math->output("Vector"));
      graph->connect(color, math->input("Vector1"));
    }
    if (scaled && !alpha->links.empty()) {
      MathNode *math = graph->create_node<MathNode>();
      math->set_math_type(NODE_MATH_MULTIPLY_ADD);
      math->set_value2(scale[3]);
      math->set_value3(bias[3]);
      graph->relink(alpha, math->output("Value"));
      graph->connect(alpha, math->input("Value1"));
    }
  }
};

class UsdToCyclesPreviewSurface : public UsdToCyclesMapping {
 public:
  using UsdToCyclesMapping::UsdToCyclesMapping;

  void initialize(ShaderNode *node) const override
  {
    /* USD's diffuseColor default. emissiveColor is the emitted radiance and defaults to black. */
    PrincipledBsdfNode *bsdf = static_cast<PrincipledBsdfNode *>(node);
    bsdf->set_base_color(make_float3(0.18f));
    bsdf->set_emission_color(zero_float3());
    bsdf->set_emission_strength(1.0f);
    /* USD's clearcoatRoughness default, Cycles' is 0.03. */
    bsdf->set_coat_roughness(0.01f);
  }

  static bool isSpecularWorkflow(const HdMaterialNodeParameterContainerSchema &params)
  {
    return GetParameter(params, CyclesMaterialTokens->useSpecularWorkflow, 0) != 0;
  }

  bool isInputUsed(const TfToken &name,
                   const HdMaterialNodeParameterContainerSchema &params) const override
  {
    /* specularColor only applies in the specular workflow, like in USD and Karma (Blender's USD
     * import always uses it). There metallic does not apply, and the IOR only shapes the Fresnel
     * curve: keep the default, so that the Specular Tint scale in finalize() is fixed. */
    if (name == CyclesMaterialTokens->specularColor) {
      return isSpecularWorkflow(params);
    }
    if (name == CyclesMaterialTokens->ior || name == CyclesMaterialTokens->metallic) {
      return !isSpecularWorkflow(params);
    }
    /* Applied to the opacity in finalize(), and as the displacement terminal. The workflow is
     * read from the parameters (isSpecularWorkflow()). */
    return name != CyclesMaterialTokens->opacityThreshold &&
           name != HdMaterialTerminalTokens->displacement &&
           name != CyclesMaterialTokens->useSpecularWorkflow;
  }

  void finalize(ShaderGraph *graph,
                ShaderNode *&node,
                const HdMaterialNodeParameterContainerSchema &params) const override
  {
    PrincipledBsdfNode *bsdf = static_cast<PrincipledBsdfNode *>(node);
    if (isSpecularWorkflow(params)) {
      /* specularColor is the reflectance at normal incidence. Cycles reflects the Specular Tint
       * times the reflectance of the IOR (0.04 for 1.5), so scale it by the inverse. */
      const float ior = bsdf->get_ior();
      const float scale = 1.0f / sqr((ior - 1.0f) / (ior + 1.0f));
      ShaderInput *tint = bsdf->input("Specular Tint");
      if (ShaderOutput *link = tint->link) {
        VectorMathNode *math = graph->create_node<VectorMathNode>();
        math->set_math_type(NODE_VECTOR_MATH_SCALE);
        math->set_scale(scale);
        graph->disconnect(tint);
        graph->connect(link, math->input("Vector1"));
        graph->connect(math->output("Vector"), tint);
      }
      else {
        /* An unauthored specularColor is black, unlike the white Specular Tint default. */
        const bool authored = bool(params.Get(CyclesMaterialTokens->specularColor).GetValue());
        bsdf->set_specular_tint(authored ? bsdf->get_specular_tint() * scale : zero_float3());
      }
    }

    /* An opacityThreshold above 0 makes a cutout: opacity below it is transparent, the rest
     * opaque. */
    const float threshold = GetParameter(params, CyclesMaterialTokens->opacityThreshold, 0.0f);
    if (threshold > 0.0f) {
      ShaderInput *alpha = bsdf->input("Alpha");
      if (ShaderOutput *link = alpha->link) {
        MathNode *below = graph->create_node<MathNode>();
        below->set_math_type(NODE_MATH_LESS_THAN);
        below->set_value2(threshold);
        MathNode *opaque = graph->create_node<MathNode>();
        opaque->set_math_type(NODE_MATH_SUBTRACT);
        opaque->set_value1(1.0f);
        graph->disconnect(alpha);
        graph->connect(link, below->input("Value1"));
        graph->connect(below->output("Value"), opaque->input("Value2"));
        graph->connect(opaque->output("Value"), alpha);
      }
      else {
        bsdf->set_alpha(bsdf->get_alpha() < threshold ? 0.0f : 1.0f);
      }
    }

    /* normal is in tangent space in [-1, 1] (a normal map unpacked with the texture's scale and
     * bias), the Principled Normal in world space. */
    ShaderInput *normal = bsdf->input("Normal");
    if (ShaderOutput *link = normal->link) {
      const TangentFrame frame = uv_tangent_frame(graph);
      graph->disconnect(normal);
      graph->connect(
          tangent_normal_map(graph,
                             vector_math(graph, NODE_VECTOR_MATH_MULTIPLY_ADD, link, 0.5f, 0.5f),
                             1.0f,
                             frame.tangent,
                             frame.bitangent,
                             frame.normal),
          normal);
    }
  }
};

class UsdToCyclesPrimvarReader : public UsdToCyclesMapping {
 public:
  using UsdToCyclesMapping::UsdToCyclesMapping;

  bool isInputUsed(const TfToken &name,
                   const HdMaterialNodeParameterContainerSchema & /*params*/) const override
  {
    return name != CyclesMaterialTokens->fallback;
  }

  void finalize(ShaderGraph * /*graph*/,
                ShaderNode *&node,
                const HdMaterialNodeParameterContainerSchema &params) const override
  {
    /* Geometry without the primvar reads the fallback (e.g. 1 for a displayOpacity reader into
     * opacity), the Attribute node's Fac is its average. */
    AttributeNode *attribute = static_cast<AttributeNode *>(node);
    const GfVec4f fallback = GetFallback(params, GfVec4f(0.0f, 0.0f, 0.0f, 1.0f));
    attribute->set_missing(make_float3(fallback[0], fallback[1], fallback[2]));
    attribute->set_missing_alpha(fallback[3]);
  }
};

/* UsdTransform2d as a point Mapping node, R * (in * S) + L: scale, then rotate counterclockwise
 * by `rotation` degrees, both about the UV origin, then translate. */
class UsdToCyclesTransform2d : public UsdToCyclesMapping {
 public:
  using UsdToCyclesMapping::UsdToCyclesMapping;

  bool isInputUsed(const TfToken &name,
                   const HdMaterialNodeParameterContainerSchema & /*params*/) const override
  {
    /* rotation, scale and translation are float2 or float values, applied in finalize(). */
    return name == CyclesMaterialTokens->in;
  }

  std::string parameterName(const TfToken &name,
                            const ShaderInput *inputConnection,
                            VtValue *value) const override
  {
    if (value && name == CyclesMaterialTokens->in) {
      const GfVec2f in = VtValue::Cast<GfVec2f>(*value).GetWithDefault(GfVec2f(0.0f));
      *value = VtValue(GfVec3f(in[0], in[1], 0.0f));
    }
    if (inputConnection && name == CyclesMaterialTokens->result) {
      return "vector";
    }
    return UsdToCyclesMapping::parameterName(name, inputConnection, value);
  }

  void finalize(ShaderGraph * /*graph*/,
                ShaderNode *&node,
                const HdMaterialNodeParameterContainerSchema &params) const override
  {
    MappingNode *mapping = static_cast<MappingNode *>(node);
    const GfVec2f scale = GetParameter(params, CyclesMaterialTokens->scale, GfVec2f(1.0f));
    const float rotation = GetParameter(params, CyclesMaterialTokens->rotation, 0.0f);
    const GfVec2f translation = GetParameter(
        params, CyclesMaterialTokens->translation, GfVec2f(0.0f));
    mapping->set_scale(make_float3(scale[0], scale[1], 1.0f));
    mapping->set_rotation(make_float3(0.0f, 0.0f, rotation * (M_PI_F / 180.0f)));
    mapping->set_location(make_float3(translation[0], translation[1], 0.0f));
  }
};

/* Karma Hair (kma_hair, Chiang et al.) as the Chiang Principled Hair BSDF with melanin, with
 * Karma's defaults. Base Color is a dye like the Principled Hair Tint, Base darkens it, Thickness
 * Scale scales the absorption, Diffuse mixes in a Diffuse BSDF and Tint weights the result.
 * Absorption and the hair ID and seed have no Cycles input and are ignored, Cycles' TT/TRT
 * roughness scales are fixed at Karma's defaults. */
class UsdToCyclesKarmaHair : public UsdToCyclesMapping {
 public:
  using UsdToCyclesMapping::UsdToCyclesMapping;

  void initialize(ShaderNode *node) const override
  {
    PrincipledHairBsdfNode *hair = static_cast<PrincipledHairBsdfNode *>(node);
    hair->set_model(NODE_PRINCIPLED_HAIR_CHIANG);
    hair->set_parametrization(NODE_PRINCIPLED_HAIR_PIGMENT_CONCENTRATION);
    hair->set_melanin(0.4f);
    hair->set_melanin_redness(0.1f);
    hair->set_offset(0.03f * M_PI_2_F);
  }

  bool isInputUsed(const TfToken &name,
                   const HdMaterialNodeParameterContainerSchema &params) const override
  {
    if (name == CyclesMaterialTokens->roughnessAzimuthal) {
      return GetParameter(params, CyclesMaterialTokens->roughnessAnisotropic, 0) != 0;
    }
    return hasParameterMapping(name);
  }

  std::string parameterName(const TfToken &name,
                            const ShaderInput *inputConnection,
                            VtValue *value) const override
  {
    /* Shift -1..1 is the cuticle angle -90..90 degrees, Offset is in radians. */
    if (value && name == CyclesMaterialTokens->shift) {
      *value = VtValue(VtValue::Cast<float>(*value).GetWithDefault(0.03f) * M_PI_2_F);
    }
    return UsdToCyclesMapping::parameterName(name, inputConnection, value);
  }

  void finalize(ShaderGraph *graph,
                ShaderNode *&node,
                const HdMaterialNodeParameterContainerSchema &params) const override
  {
    PrincipledHairBsdfNode *hair = static_cast<PrincipledHairBsdfNode *>(node);
    /* Without Roughness Anisotropic, Roughness is also the azimuthal roughness. */
    if (GetParameter(params, CyclesMaterialTokens->roughnessAnisotropic, 0) == 0) {
      hair->set_radial_roughness(hair->get_roughness());
      if (ShaderOutput *link = hair->input("Roughness")->link) {
        graph->connect(link, hair->input("Radial Roughness"));
      }
    }
    /* Lit from behind, Karma's TT lobe covers more of the fiber width than Cycles' at low
     * azimuthal roughness: azimuthal^1.25 fits Karma CPU (session 57 kmahair probe), front
     * lighting moves by about 1 %. */
    ShaderInput *radial = hair->input("Radial Roughness");
    if (ShaderOutput *link = radial->link) {
      MathNode *power = graph->create_node<MathNode>();
      power->set_math_type(NODE_MATH_POWER);
      power->set_value2(1.25f);
      graph->disconnect(radial);
      graph->connect(link, power->input("Value1"));
      graph->connect(power->output("Value"), radial);
    }
    else {
      const float azimuthal = std::clamp(hair->get_radial_roughness(), 0.0f, 1.0f);
      hair->set_radial_roughness(powf(azimuthal, 1.25f));
    }
    if (GetParameter(params, CyclesMaterialTokens->roughness_advanced, 0) != 0) {
      MaterialWarning("Karma Hair TT and TRT roughness scales are fixed at 0.25 and 4 in Cycles");
    }

    /* Base scales the dye towards black. Thickness Scale k scales the absorption, which is
     * -log(1 - melanin) for the melanin and log(dye)^2 / f(roughness) for the dye: melanin
     * becomes 1 - (1 - melanin)^k, the dye dye^sqrt(k).
     * shortcut: authored values only, Base and Thickness Scale leave a linked Base Color or
     * Melanin as is; add math nodes when an asset needs it. */
    const float base = GetParameter(params, CyclesMaterialTokens->base, 1.0f);
    const float thickness = std::max(
        GetParameter(params, CyclesMaterialTokens->thicknessScale, 1.0f), 0.0f);
    if (!hair->input("Tint")->link) {
      const float3 dye = max(hair->get_tint() * base, zero_float3());
      const float e = sqrtf(thickness);
      hair->set_tint(make_float3(powf(dye.x, e), powf(dye.y, e), powf(dye.z, e)));
    }
    if (!hair->input("Melanin")->link) {
      const float melanin = std::clamp(hair->get_melanin(), 0.0f, 1.0f);
      hair->set_melanin(1.0f - powf(1.0f - melanin, thickness));
    }

    /* Diffuse moves the hair towards a Diffuse BSDF of Diffuse Color.
     * shortcut: authored values only for Diffuse, Diffuse Color and Tint, like Base. */
    ShaderOutput *closure = medulla(graph, hair, params, hair->output("BSDF"));
    const float diffuse = std::clamp(
        GetParameter(params, CyclesMaterialTokens->diffuse, 0.0f), 0.0f, 1.0f);
    if (diffuse > 0.0f) {
      const GfVec3f color = GetParameter(
          params, CyclesMaterialTokens->diffuseColor, GfVec3f(1.0f));
      DiffuseBsdfNode *bsdf = graph->create_node<DiffuseBsdfNode>();
      bsdf->set_color(make_float3(color[0], color[1], color[2]));
      MixClosureNode *mix = graph->create_node<MixClosureNode>();
      mix->set_fac(diffuse);
      graph->connect(closure, mix->input("Closure1"));
      graph->connect(bsdf->output("BSDF"), mix->input("Closure2"));
      closure = mix->output("Closure");
    }
    closure = wetness(graph, params, closure);

    /* Tint multiplies the lighting.
     * shortcut: closures only have scalar weights in Cycles, so the average of Tint weights the
     * closure and values above 1 are clamped; a colored Tint only darkens. */
    const GfVec3f tint = GetParameter(params, CyclesMaterialTokens->tint, GfVec3f(1.0f));
    const float weight = std::clamp((tint[0] + tint[1] + tint[2]) / 3.0f, 0.0f, 1.0f);
    if (weight < 1.0f) {
      MixClosureNode *mix = graph->create_node<MixClosureNode>();
      mix->set_fac(weight);
      graph->connect(closure, mix->input("Closure2"));
      closure = mix->output("Closure");
    }
    node = closure->parent;
  }

 protected:
  /* Karma Fur's layers: under the diffuse and over it. */
  virtual ShaderOutput *medulla(ShaderGraph * /*graph*/,
                                PrincipledHairBsdfNode * /*hair*/,
                                const HdMaterialNodeParameterContainerSchema & /*params*/,
                                ShaderOutput *closure) const
  {
    return closure;
  }
  virtual ShaderOutput *wetness(ShaderGraph * /*graph*/,
                                const HdMaterialNodeParameterContainerSchema & /*params*/,
                                ShaderOutput *closure) const
  {
    return closure;
  }
};

/* Karma Fur (kma_fur 1.0 and 2.0) as Karma Hair, plus an approximation of the medulla and the
 * wetness layer of 2.0. Cuticle Reflectance, the extra R lobe of 1.0 and the custom cortex and
 * medulla normals have no Cycles input and are ignored (warned). */
class UsdToCyclesKarmaFur : public UsdToCyclesKarmaHair {
 public:
  /* The inputs of Karma Hair. */
  explicit UsdToCyclesKarmaFur(const UsdToCyclesKarmaHair &hair) : UsdToCyclesKarmaHair(hair) {}

 protected:
  /* The medulla core, fitted to Karma CPU renders (s57, test/kmafurvol_s48/fit_medulla.py): a
   * fraction min(Radius x IOR, 1)^(1/4) of the fiber (times Opacity) scatters in the medulla
   * instead of the Chiang TT and TRT lobes. That part keeps the cuticle reflection R (a copy of
   * the hair that absorbs everything inside) and adds a medulla lobe: Diffuse (back) and
   * Translucent (forward), ((1 + g) / 2)^2 forward for the Phase g, Medulla Diffuse moving it all
   * to the back and darkening it. Its color is the cortex transmittance in and out of the medulla
   * (the mean chord of rays through it) and through the pigmented medulla, times the dye.
   * shortcut: authored values only, a linked Melanin, Base Color or medulla input uses the
   * authored or default value; per-strand randomness does not reach the medulla lobe. */
  ShaderOutput *medulla(ShaderGraph *graph,
                        PrincipledHairBsdfNode *hair,
                        const HdMaterialNodeParameterContainerSchema &params,
                        ShaderOutput *closure) const override
  {
    const auto param = [&](const TfToken &name, const float fallback) {
      return std::clamp(GetParameter(params, name, fallback), 0.0f, 1.0f);
    };
    const float radius = param(CyclesMaterialTokens->medulla_radius, 0.5f);
    const float fraction = powf(std::min(radius * std::max(hair->get_ior(), 1.0f), 1.0f),
                                0.25f) *
                           param(CyclesMaterialTokens->medulla_opacity, 1.0f);
    for (const char *name : {"cuticle_reflectance", "cortex_blendN", "medulla_blendN"}) {
      const float fallback = string(name) == "cuticle_reflectance" ? 1.0f : 0.0f;
      if (GetParameter(params, TfToken(name), fallback) != fallback) {
        MaterialWarning(string_printf(
            "Karma Fur input '%s' is not supported in Cycles and is ignored", name));
      }
    }
    if (GetParameter(params, TfToken("color_R2"), GfVec3f(0.0f)) != GfVec3f(0.0f)) {
      MaterialWarning(
          "Karma Fur extra R lobe (color_R2) is not supported in Cycles and is ignored");
    }
    if (fraction <= 0.0f) {
      return closure;
    }

    PrincipledHairBsdfNode *cuticle = static_cast<PrincipledHairBsdfNode *>(hair->clone(graph));
    for (ShaderInput *in : hair->inputs) {
      if (in->link) {
        graph->connect(in->link, cuticle->input(in->name()));
      }
    }
    cuticle->set_parametrization(NODE_PRINCIPLED_HAIR_DIRECT_ABSORPTION);
    cuticle->set_absorption_coefficient(make_float3(1000.0f));

    /* Cycles' melanin absorption per fiber radius (svm/closure.h), as the hair's. */
    const float melanin = -logf(std::max(1.0f - hair->get_melanin(), 0.0001f));
    const float redness = hair->get_melanin_redness();
    const float3 absorption = melanin * (1.0f - redness) * make_float3(0.506f, 0.841f, 1.653f) +
                              melanin * redness * make_float3(0.343f, 0.733f, 1.924f);
    /* Mean cortex path in and out of rays through the medulla, in fiber radii:
     * (2 / r) integral_0^r sqrt(1 - x^2) - sqrt(r^2 - x^2) dx (1.13 at r 0.5, 0 at r 1). The fit
     * gives Medulla Pigment a path of 1.8 medulla radii and Medulla Diffuse 1.5 fiber radii more
     * (Karma's reflected medulla light is redder) and a darkening of 0.2. */
    const float chord = (2.0f / radius) *
                        (0.5f * (radius * sqrtf(1.0f - radius * radius) + asinf(radius)) -
                         M_PI_4_F * radius * radius);
    const float pigment = param(CyclesMaterialTokens->medulla_pigment, 1.0f);
    const float diffuse = param(CyclesMaterialTokens->medulla_diffuse, 0.0f);
    const float3 color = exp(-absorption * (chord + 1.8f * pigment * radius + 1.5f * diffuse)) *
                         (1.0f - 0.2f * diffuse) * hair->get_tint();

    const float g = std::clamp(GetParameter(params, CyclesMaterialTokens->medulla_phase, 0.0f),
                               -1.0f,
                               1.0f);
    const float forward = (1.0f - diffuse) * sqr((1.0f + g) * 0.5f);
    DiffuseBsdfNode *back = graph->create_node<DiffuseBsdfNode>();
    back->set_color(color);
    TranslucentBsdfNode *through = graph->create_node<TranslucentBsdfNode>();
    through->set_color(color);
    MixClosureNode *lobe = graph->create_node<MixClosureNode>();
    lobe->set_fac(forward);
    graph->connect(back->output("BSDF"), lobe->input("Closure1"));
    graph->connect(through->output("BSDF"), lobe->input("Closure2"));
    AddClosureNode *core = graph->create_node<AddClosureNode>();
    graph->connect(cuticle->output("BSDF"), core->input("Closure1"));
    graph->connect(lobe->output("Closure"), core->input("Closure2"));

    MixClosureNode *mix = graph->create_node<MixClosureNode>();
    mix->set_fac(fraction);
    graph->connect(closure, mix->input("Closure1"));
    graph->connect(core->output("Closure"), mix->input("Closure2"));
    return mix->output("Closure");
  }

  /* Wetness (2.0): a GGX layer over all lobes, weighted by its Fresnel.
   * shortcut: authored values only, like Diffuse. */
  ShaderOutput *wetness(ShaderGraph *graph,
                        const HdMaterialNodeParameterContainerSchema &params,
                        ShaderOutput *closure) const override
  {
    const float weight = std::clamp(
        GetParameter(params, CyclesMaterialTokens->wetness, 0.0f), 0.0f, 1.0f);
    if (weight <= 0.0f) {
      return closure;
    }
    const GfVec3f color = GetParameter(
        params, CyclesMaterialTokens->wetness_color, GfVec3f(1.0f));
    GlossyBsdfNode *wet = graph->create_node<GlossyBsdfNode>();
    wet->set_distribution(CLOSURE_BSDF_MICROFACET_GGX_ID);
    wet->set_color(make_float3(color[0], color[1], color[2]));
    wet->set_roughness(GetParameter(params, CyclesMaterialTokens->wetness_roughness, 0.01f));
    FresnelNode *fresnel = graph->create_node<FresnelNode>();
    fresnel->set_IOR(GetParameter(params, CyclesMaterialTokens->wetness_ior, 1.333f));
    MathNode *fac = graph->create_node<MathNode>();
    fac->set_math_type(NODE_MATH_MULTIPLY);
    fac->set_value2(weight);
    graph->connect(fresnel->output("Fac"), fac->input("Value1"));
    MixClosureNode *mix = graph->create_node<MixClosureNode>();
    graph->connect(fac->output("Value"), mix->input("Fac"));
    graph->connect(closure, mix->input("Closure1"));
    graph->connect(wet->output("BSDF"), mix->input("Closure2"));
    return mix->output("Closure");
  }
};

/* The VEX code a Houdini VOP's shader prim compiles from (its info:sourceAsset, e.g.
 * "opdef:/Vop/principledshader::2.0?SurfaceVexCode"), or empty for other nodes. */
static std::string GetVexSourceAsset(const HdContainerDataSourceHandle &typeInfo)
{
  if (!typeInfo) {
    return std::string();
  }
  for (const TfToken &name : typeInfo->GetNames()) {
    if (!TfStringEndsWith(name.GetString(), "sourceAsset")) {
      continue;
    }
    const auto ds = HdSampledDataSource::Cast(typeInfo->Get(name));
    const VtValue value = ds ? ds->GetValue(0.0f) : VtValue();
    const std::string asset = value.IsHolding<SdfAssetPath>() ?
                                  value.UncheckedGet<SdfAssetPath>().GetAssetPath() :
                                  VtValue::Cast<std::string>(value).GetWithDefault(std::string());
    if (TfStringStartsWith(asset, "opdef:")) {
      return asset;
    }
  }
  return std::string();
}

static const char *const kVexPrincipledDisplacement =
    "opdef:/Vop/principledshader::2.0?DisplacementVexCode";
static const char *const kVexClassicDisplacement = "opdef:/Vop/classicshader?DisplacementVexCode";

static bool IsVexPrincipledShader(const std::string &sourceAsset)
{
  return TfStringStartsWith(sourceAsset, "opdef:/Vop/principledshader::2.0?SurfaceVexCode");
}

static bool IsVexClassicShader(const std::string &sourceAsset)
{
  return TfStringStartsWith(sourceAsset, "opdef:/Vop/classicshader?SurfaceVexCode");
}

/* Houdini's Principled Shader VOP 2.0 as a Principled BSDF. It is a VEX shader on the "vex"
 * render context; the UsdPreviewSurface Houdini also authors for it has no subsurface,
 * transmission, sheen or anisotropy. All inputs are read in finalize(), unauthored ones with the
 * VOP's defaults. A texture multiplies its parameter (Houdini's docs). Karma's lobes are not
 * Cycles', so the inputs map to the closest Principled ones. */
class UsdToCyclesVexPrincipled : public UsdToCyclesMapping {
 public:
  using UsdToCyclesMapping::UsdToCyclesMapping;

  bool isInputUsed(const TfToken & /*name*/,
                   const HdMaterialNodeParameterContainerSchema & /*params*/) const override
  {
    return false;
  }

  void finalize(ShaderGraph *graph,
                ShaderNode *&node,
                const HdMaterialNodeParameterContainerSchema &params) const override
  {
    PrincipledBsdfNode *bsdf = static_cast<PrincipledBsdfNode *>(node);
    const auto value = [&](const char *name, const float fallback) {
      return GetParameter(params, TfToken(name), fallback);
    };
    const auto color = [&](const char *name, const float fallback) {
      const GfVec3f c = GetParameter(params, TfToken(name), GfVec3f(fallback));
      return make_float3(c[0], c[1], c[2]);
    };
    const auto flag = [&](const string &name, const int fallback) {
      return GetParameter(params, TfToken(name), fallback) != 0;
    };

    const float3 base = color("basecolor", 0.2f) * value("albedomult", 1.0f);
    const float metallic = value("metallic", 0.0f);
    const float sss = value("sss", 0.0f);
    const float transparency = value("transparency", 0.0f);
    /* Karma's diffuse is rough too, and loses more light with it than Cycles' energy preserving
     * Oren-Nayar: Karma CPU / Cycles 1 / (1 + 0.345 Roughness) on spheres without reflection
     * (Roughness 0, 0.5, 1). */
    const float rough = value("rough", 0.3f);
    const float diffuse = 1.0f / (1.0f + 0.345f * std::clamp(rough, 0.0f, 1.0f));
    /* Diffuse, subsurface and transmission share Cycles' Base Color: the diffuse part is darkened
     * as above, the subsurface albedo is the base color (a thick slab with and without
     * subsurface looks the same in Karma CPU), the transmission is untinted (its color is the
     * absorption below).
     * shortcut: a metallic part keeps the base color, mixed by metallic; a roughness texture
     * does not change the darkening. */
    const float3 surface = interp(base * interp(diffuse, 1.0f, sss), one_float3(), transparency);
    bsdf->set_base_color(interp(surface, base, metallic));
    bsdf->set_metallic(metallic);
    bsdf->set_roughness(rough);
    bsdf->set_diffuse_roughness(rough);
    bsdf->set_ior(value("ior", 1.5f));
    /* Reflectivity scales the reflectance at normal incidence, as the IOR Level does from 0.5. */
    bsdf->set_specular_ior_level(0.5f * value("reflect", 1.0f));
    /* Karma's reflect and sheen tints are the hue of the base color: divided by its luminance.
     * shortcut: the hue of the Base Color value, not of its texture or point color. */
    const float luminance = dot(max(base, zero_float3()), make_float3(0.2126f, 0.7152f, 0.0722f));
    const float3 hue = luminance > 0.0f ? max(base, zero_float3()) / luminance : one_float3();
    bsdf->set_specular_tint(interp(one_float3(), hue, value("reflecttint", 0.0f)));
    /* Direction 1 is 180 degrees; a negative anisotropy swaps the tangents (below). */
    const float aniso = value("aniso", 0.0f);
    bsdf->set_anisotropic(fabsf(aniso));
    bsdf->set_anisotropic_rotation(0.5f * value("anisodir", 0.0f));
    uvTangent(graph, bsdf);
    /* Karma's coat is a GGX reflection weighted 0.25 x Coat, with a roughness of
     * 0.1 + 0.45 x Coat Roughness (remapped after its texture below). */
    bsdf->set_coat_weight(0.25f * value("coat", 0.0f));
    bsdf->set_coat_roughness(value("coatrough", 0.0f));
    bsdf->set_transmission_weight(transparency);
    dispersion(bsdf, value("dispersion", 0.0f));
    bsdf->set_subsurface_weight(sss);
    /* The Subsurface Color scales the distance per channel: in Karma a red one gives a bluish
     * surface, the red light travelling further. */
    bsdf->set_subsurface_radius(color("ssscolor", 1.0f));
    bsdf->set_subsurface_scale(value("sssdist", 0.1f));
    bsdf->set_subsurface_anisotropy(value("sssphase", 0.0f));
    bsdf->set_sheen_weight(value("sheen", 0.0f));
    bsdf->set_sheen_tint(interp(one_float3(), hue, value("sheentint", 0.0f)));
    bsdf->set_emission_color(color("emitcolor", 1.0f));
    bsdf->set_emission_strength(value("emitint", 0.0f));
    const float3 opacity = color("opaccolor", 1.0f) * value("opac", 1.0f);
    const std::string alphaMode = GetParameter(params, TfToken("alphablendmode"), string("blend"));
    bsdf->set_alpha(alphaMode == "opaque" ? 1.0f : average(opacity));

    /* The point color Cd (displayColor) tints a color when its Use Point Color is on, 1 without
     * it. */
    static const std::tuple<const char *, const char *, int> pointColors[] = {
        {"basecolor", "Base Color", 1},
        {"ssscolor", "Subsurface Radius", 0},
        {"emitcolor", "Emission Color", 0},
    };
    for (const auto &[name, socket, fallback] : pointColors) {
      if (flag(string(name) + "_usePointColor", fallback)) {
        AttributeNode *cd = graph->create_node<AttributeNode>();
        cd->set_attribute(ustring(HdTokens->displayColor.GetString()));
        cd->set_missing(one_float3());
        multiply(graph, cd->output("Color"), bsdf->input(socket));
      }
    }
    /* Use Point Alpha: displayOpacity scales the opacity, 1 without it. */
    if (alphaMode != "opaque" && flag("opacpointalpha", 1)) {
      AttributeNode *alpha = graph->create_node<AttributeNode>();
      alpha->set_attribute(ustring(HdTokens->displayOpacity.GetString()));
      alpha->set_missing(one_float3());
      multiply(graph, alpha->output("Fac"), bsdf->input("Alpha"));
    }

    ShaderOutput *uv = uvTransform(graph, params);

    static const std::pair<const char *, const char *> maps[] = {
        {"basecolor", "Base Color"},
        {"rough", "Roughness"},
        {"metallic", "Metallic"},
        {"ior", "IOR"},
        {"reflect", "Specular IOR Level"},
        {"aniso", "Anisotropic"},
        {"anisodir", "Anisotropic Rotation"},
        {"coat", "Coat Weight"},
        {"coatrough", "Coat Roughness"},
        {"transparency", "Transmission Weight"},
        {"dispersion", "Transmission Dispersion Scale"},
        {"sss", "Subsurface Weight"},
        {"sssdist", "Subsurface Scale"},
        {"ssscolor", "Subsurface Radius"},
        {"sheen", "Sheen Weight"},
        {"emitcolor", "Emission Color"},
        {"opaccolor", "Alpha"},
    };
    for (const auto &[name, socket] : maps) {
      const string parm(name);
      if (!flag(parm + "_useTexture", 0) || (parm == "opaccolor" && alphaMode == "opaque")) {
        continue;
      }
      ShaderInput *input = bsdf->input(socket);
      const bool isColor = input->type() == SocketType::COLOR;
      ShaderOutput *map = image(graph,
                                params,
                                parm + "_texture",
                                parm + "_textureColorSpace",
                                parm + "_textureWrap",
                                isColor ? "auto" : "linear",
                                uv);
      if (!map) {
        continue;
      }
      if (parm == "basecolor" && alphaMode != "opaque" && flag("basecolor_useTextureAlpha", 0)) {
        multiply(graph, map->parent->output("Alpha"), bsdf->input("Alpha"));
      }
      if (isColor) {
        map = intensity(graph, map, value((parm + "_textureIntensity").c_str(), 1.0f));
      }
      else if (input->type() == SocketType::FLOAT) {
        map = channel(graph, map, GetParameter(params, TfToken(parm + "_monoChannel"), 0));
      }
      multiply(graph, map, input);
    }

    /* Mask cuts the finished opacity out below the cutoff and keeps it above. */
    if (alphaMode == "mask") {
      const float cutoff = value("alphacutoff", 0.5f);
      if (ShaderOutput *link = bsdf->input("Alpha")->link) {
        MathNode *below = graph->create_node<MathNode>();
        below->set_math_type(NODE_MATH_LESS_THAN);
        below->set_value2(cutoff);
        MathNode *keep = graph->create_node<MathNode>();
        keep->set_math_type(NODE_MATH_SUBTRACT);
        keep->set_value1(1.0f);
        graph->connect(link, below->input("Value1"));
        graph->connect(below->output("Value"), keep->input("Value2"));
        multiply(graph, keep->output("Value"), bsdf->input("Alpha"));
      }
      else if (bsdf->get_alpha() < cutoff) {
        bsdf->set_alpha(0.0f);
      }
    }

    /* A negative anisotropy turns the direction (after its texture) by 90 degrees. */
    if (aniso < 0.0f) {
      ShaderInput *rotation = bsdf->input("Anisotropic Rotation");
      if (ShaderOutput *link = rotation->link) {
        MathNode *turn = graph->create_node<MathNode>();
        turn->set_math_type(NODE_MATH_ADD);
        turn->set_value2(0.25f);
        graph->disconnect(rotation);
        graph->connect(link, turn->input("Value1"));
        graph->connect(turn->output("Value"), rotation);
      }
      else {
        bsdf->set_anisotropic_rotation(bsdf->get_anisotropic_rotation() + 0.25f);
      }
    }

    ShaderInput *coatRough = bsdf->input("Coat Roughness");
    if (coatRough->link) {
      MathNode *remap = graph->create_node<MathNode>();
      remap->set_math_type(NODE_MATH_MULTIPLY_ADD);
      remap->set_value2(0.45f);
      remap->set_value3(0.1f);
      ShaderOutput *link = coatRough->link;
      graph->disconnect(coatRough);
      graph->connect(link, remap->input("Value1"));
      graph->connect(remap->output("Value"), coatRough);
    }
    else {
      bsdf->set_coat_roughness(0.1f + 0.45f * bsdf->get_coat_roughness());
    }

    /* A texture scales the Reflect / Sheen Tint: the tint goes from white to the hue by it. */
    static const std::pair<const char *, const char *> tints[] = {
        {"reflecttint", "Specular Tint"},
        {"sheentint", "Sheen Tint"},
    };
    for (const auto &[name, socket] : tints) {
      const string parm(name);
      ShaderOutput *map = flag(parm + "_useTexture", 0) ? image(graph,
                                                                params,
                                                                parm + "_texture",
                                                                parm + "_textureColorSpace",
                                                                parm + "_textureWrap",
                                                                "linear",
                                                                uv) :
                                                          nullptr;
      if (map) {
        VectorMathNode *tint = graph->create_node<VectorMathNode>();
        tint->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
        tint->set_vector1((hue - one_float3()) * value(name, 0.0f));
        tint->set_vector3(one_float3());
        graph->connect(
            channel(graph, map, GetParameter(params, TfToken(parm + "_monoChannel"), 0)),
            tint->input("Vector2"));
        graph->connect(tint->output("Vector"), bsdf->input(socket));
      }
    }

    /* The base normal or bump map, also of the coat unless it has its own. */
    ShaderOutput *baseNormal = bumpOrNormal(graph, params, "base", false, uv);
    ShaderOutput *coatNormal = flag("separateCoatNormals", 0) ?
                                   bumpOrNormal(graph, params, "coat", true, uv) :
                                   baseNormal;
    if (baseNormal) {
      graph->connect(baseNormal, bsdf->input("Normal"));
    }
    if (coatNormal) {
      graph->connect(coatNormal, bsdf->input("Coat Normal"));
    }

    /* Without Emission Illuminates Objects only camera rays see the emission. */
    if (!flag("emitillum", 1)) {
      multiply(graph,
               graph->create_node<LightPathNode>()->output("Is Camera Ray"),
               bsdf->input("Emission Strength"));
    }

    if (transparency > 0.0f && !transmissionTextures(graph, bsdf, params, transparency, uv)) {
      absorption(graph, color("transcolor", 1.0f), value("transdist", 0.1f));
    }
  }

 protected:
  /* Karma's anisotropy follows the UV tangent (dP/du), not Cycles' default radial tangent around
   * the object's Z axis. Without UVs (a zero UV tangent) the default tangent stays. */
  static void uvTangent(ShaderGraph *graph, PrincipledBsdfNode *bsdf)
  {
    if (bsdf->get_anisotropic() == 0.0f) {
      return;
    }
    TangentNode *tangent = graph->create_node<TangentNode>();
    tangent->set_direction_type(NODE_TANGENT_UVMAP);
    VectorMathNode *length = graph->create_node<VectorMathNode>();
    length->set_math_type(NODE_VECTOR_MATH_LENGTH);
    graph->connect(tangent->output("Tangent"), length->input("Vector1"));
    MathNode *found = graph->create_node<MathNode>();
    found->set_math_type(NODE_MATH_GREATER_THAN);
    found->set_value2(1e-6f);
    graph->connect(length->output("Value"), found->input("Value1"));
    MixNode *mix = graph->create_node<MixNode>();
    graph->connect(found->output("Value"), mix->input("Fac"));
    graph->connect(graph->create_node<GeometryNode>()->output("Tangent"), mix->input("Color1"));
    graph->connect(tangent->output("Tangent"), mix->input("Color2"));
    graph->connect(mix->output("Color"), bsdf->input("Tangent"));
  }

  /* Karma's ggx() Dispersion d spreads the IOR over the wavelengths by ((1 - f)^2 - 0.2348) x d
   * (dispersion.h), so n_F - n_C = 0.444 x d whatever the IOR, and Cycles' n_F - n_C is
   * (IOR - 1) x Dispersion Scale / Abbe number. Dispersion Scale = d, Abbe number = 2.1 x (IOR - 1):
   * 2.1 is fitted to Karma prism renders (red - blue spread within 3 % at IOR 1.5 and 1.8, test
   * s67_prism; 1 / 0.444 = 2.25 matches the Fraunhofer lines only). IOR <= 1: no dispersion.
   * shortcut: an IOR texture does not change the Abbe number. */
  static void dispersion(PrincipledBsdfNode *bsdf, const float amount)
  {
    bsdf->set_transmission_dispersion_scale(amount);
    bsdf->set_transmission_dispersion_abbe_number(2.1f * (bsdf->get_ior() - 1.0f));
  }

  /* Transmission Color is the color after At Distance inside the surface: an absorption. */
  static void absorption(ShaderGraph *graph, const float3 transColor, const float distance)
  {
    if (isequal(transColor, one_float3())) {
      return;
    }
    const float3 absorption = -log(max(transColor, make_float3(1e-4f))) /
                              std::max(distance, 1e-4f);
    const float density = reduce_max(absorption);
    AbsorptionVolumeNode *volume = graph->create_node<AbsorptionVolumeNode>();
    volume->set_density(density);
    volume->set_color(one_float3() - absorption / density);
    graph->connect(volume->output("Volume"), graph->output()->input("Volume"));
  }

  /* Textures of the Transmission Color and At Distance. Karma absorbs inside the object with
   * -log(color x texture) / (distance x distance texture). Cycles' absorption volume has no UVs, so
   * the surface absorbs instead where the ray enters the object, with the textures read there as
   * Karma does: front faces transmit (color x texture) ^ (L / (distance x distance texture)), L the
   * object's depth along the refracted view direction (a local Raycast), i.e. Base Color times its
   * square (Cycles' glass tints by the square root of the Base Color), mixed in by Transparency.
   * Returns false without textures (the absorption volume does it).
   * shortcut: the depth of the straight refracted ray (no rough or internally reflected paths);
   * upgrade when volumes can read UVs. */
  static bool transmissionTextures(ShaderGraph *graph,
                                   PrincipledBsdfNode *bsdf,
                                   const HdMaterialNodeParameterContainerSchema &params,
                                   const float transparency,
                                   ShaderOutput *uv)
  {
    const auto texture = [&](const string &name, const char *colorspace) {
      return GetParameter(params, TfToken(name + "_useTexture"), 0) != 0 ?
                 image(graph,
                       params,
                       name + "_texture",
                       name + "_textureColorSpace",
                       name + "_textureWrap",
                       colorspace,
                       uv) :
                 nullptr;
    };
    ShaderOutput *colorMap = texture("transcolor", "auto");
    ShaderOutput *distanceMap = texture("transdist", "linear");
    if (!colorMap && !distanceMap) {
      return false;
    }
    const GfVec3f c = GetParameter(params, TfToken("transcolor"), GfVec3f(1.0f));
    VectorMathNode *transColor = graph->create_node<VectorMathNode>();
    transColor->set_math_type(NODE_VECTOR_MATH_MAXIMUM);
    transColor->set_vector1(make_float3(c[0], c[1], c[2]));
    transColor->set_vector2(make_float3(1e-4f));
    if (colorMap) {
      multiply(graph,
               intensity(graph,
                         colorMap,
                         GetParameter(params, TfToken("transcolor_textureIntensity"), 1.0f)),
               transColor->input("Vector1"));
    }
    /* Exponent 2 x L / (distance x distance texture), the 2 for the square. */
    MathNode *distance = graph->create_node<MathNode>();
    distance->set_math_type(NODE_MATH_MAXIMUM);
    distance->set_value1(GetParameter(params, TfToken("transdist"), 0.1f));
    distance->set_value2(1e-4f);
    if (distanceMap) {
      multiply(graph,
               channel(graph, distanceMap, GetParameter(params, TfToken("transdist_monoChannel"), 0)),
               distance->input("Value1"));
    }
    MathNode *exponent = graph->create_node<MathNode>();
    exponent->set_math_type(NODE_MATH_DIVIDE);
    GeometryNode *geometry = graph->create_node<GeometryNode>();
    VectorMathNode *view = graph->create_node<VectorMathNode>();
    view->set_math_type(NODE_VECTOR_MATH_SCALE);
    view->set_scale(-1.0f);
    graph->connect(geometry->output("Incoming"), view->input("Vector1"));
    VectorMathNode *refracted = graph->create_node<VectorMathNode>();
    refracted->set_math_type(NODE_VECTOR_MATH_REFRACT);
    refracted->set_scale(1.0f / std::max(bsdf->get_ior(), 1e-4f));
    graph->connect(view->output("Vector"), refracted->input("Vector1"));
    graph->connect(geometry->output("Normal"), refracted->input("Vector2"));
    RaycastNode *depth = graph->create_node<RaycastNode>();
    depth->set_only_local(true);
    depth->set_length(1e6f);
    graph->connect(refracted->output("Vector"), depth->input("Direction"));
    graph->connect(depth->output("Hit Distance"), exponent->input("Value1"));
    graph->connect(distance->output("Value"), exponent->input("Value2"));
    VectorMathNode *power = graph->create_node<VectorMathNode>();
    power->set_math_type(NODE_VECTOR_MATH_POWER);
    graph->connect(transColor->output("Vector"), power->input("Vector1"));
    MathNode *twice = graph->create_node<MathNode>();
    twice->set_math_type(NODE_MATH_MULTIPLY);
    twice->set_value2(2.0f);
    graph->connect(exponent->output("Value"), twice->input("Value1"));
    graph->connect(twice->output("Value"), power->input("Vector2"));
    /* Only where the ray enters (front faces), mixed in by Transparency. */
    MathNode *fac = graph->create_node<MathNode>();
    fac->set_math_type(NODE_MATH_MULTIPLY_ADD);
    fac->set_value2(-transparency);
    fac->set_value3(transparency);
    graph->connect(geometry->output("Backfacing"), fac->input("Value1"));
    MixNode *mix = graph->create_node<MixNode>();
    mix->set_color1(one_float3());
    graph->connect(fac->output("Value"), mix->input("Fac"));
    graph->connect(power->output("Vector"), mix->input("Color2"));
    multiply(graph, mix->output("Color"), bsdf->input("Base Color"));
    return true;
  }

  /* The image of a texture parameter, or nullptr without a file. `uv` is the texture
   * coordinate, nullptr for the default UV map. */
  static ShaderOutput *image(ShaderGraph *graph,
                             const HdMaterialNodeParameterContainerSchema &params,
                             const string &file,
                             const string &colorspace,
                             const string &wrap,
                             const char *defaultColorspace,
                             ShaderOutput *uv)
  {
    const HdSampledDataSourceHandle ds = params.Get(TfToken(file)).GetValue();
    const string filename = ds ? GetFilepath(ds->GetValue(0.0f)) : string();
    if (filename.empty()) {
      return nullptr;
    }
    ImageTextureNode *image = graph->create_node<ImageTextureNode>();
    image->set_filename(ustring(filename));
    /* Houdini's "linear" reads the values as they are. */
    const string space = GetParameter(params, TfToken(colorspace), string(defaultColorspace));
    image->set_colorspace(UsdImageColorSpace(space == "linear" ? "raw" :
                                             space == "repeat" ? "auto" :
                                                                 space));
    const string mode = GetParameter(params, TfToken(wrap), string("repeat"));
    image->set_extension(mode == "clamp" || mode == "streak" ? EXTENSION_EXTEND :
                         mode == "decal" || mode == "black"  ? EXTENSION_CLIP :
                                                               EXTENSION_REPEAT);
    if (uv) {
      graph->connect(uv, image->input("Vector"));
    }
    return image->output("Color");
  }

  /* The UV Transform of every texture (Translate, Rotate in degrees, Scale): the VOP looks the
   * textures up at uv x inverse(scale x rotate x translate). nullptr when it is the identity. */
  static ShaderOutput *uvTransform(ShaderGraph *graph,
                                   const HdMaterialNodeParameterContainerSchema &params)
  {
    const GfVec2f translate = GetParameter(params, TfToken("uvtrans"), GfVec2f(0.0f));
    const float rotate = GetParameter(params, TfToken("uvrot"), 0.0f);
    const GfVec2f scale = GetParameter(params, TfToken("uvscale"), GfVec2f(1.0f));
    if (translate == GfVec2f(0.0f) && rotate == 0.0f && scale == GfVec2f(1.0f)) {
      return nullptr;
    }
    MappingNode *mapping = graph->create_node<MappingNode>();
    mapping->set_mapping_type(NODE_MAPPING_TYPE_TEXTURE);
    mapping->set_location(make_float3(translate[0], translate[1], 0.0f));
    mapping->set_rotation(make_float3(0.0f, 0.0f, rotate * (M_PI_F / 180.0f)));
    mapping->set_scale(make_float3(scale[0], scale[1], 1.0f));
    graph->connect(graph->create_node<TextureCoordinateNode>()->output("UV"),
                   mapping->input("Vector"));
    return mapping->output("Vector");
  }

  /* A color texture's Tint Intensity: 1 + (texture - 1) x intensity up to 1, texture x intensity
   * above. */
  static ShaderOutput *intensity(ShaderGraph *graph, ShaderOutput *map, float scale)
  {
    scale = std::max(scale, 0.0f);
    if (scale == 1.0f) {
      return map;
    }
    VectorMathNode *math = graph->create_node<VectorMathNode>();
    math->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
    math->set_vector2(make_float3(scale));
    math->set_vector3(make_float3(std::max(1.0f - scale, 0.0f)));
    graph->connect(map, math->input("Vector1"));
    return math->output("Vector");
  }

  /* One channel of a color: the mono texture's Channel (0 = luminance, else 1-based). */
  static ShaderOutput *channel(ShaderGraph *graph, ShaderOutput *color, const int index)
  {
    if (index < 1 || index > 3) {
      RGBToBWNode *luminance = graph->create_node<RGBToBWNode>();
      graph->connect(color, luminance->input("Color"));
      return luminance->output("Val");
    }
    SeparateColorNode *separate = graph->create_node<SeparateColorNode>();
    graph->connect(color, separate->input("Color"));
    return separate->output(index == 1 ? "Red" : index == 2 ? "Green" : "Blue");
  }

  /* The normal of the base or coat (`layer`) normal or bump map, nullptr without one.
   * shortcut: tangent space normal maps only (Normal Space and Vector Space are ignored). */
  static ShaderOutput *bumpOrNormal(ShaderGraph *graph,
                                    const HdMaterialNodeParameterContainerSchema &params,
                                    const string &layer,
                                    const bool enabled,
                                    ShaderOutput *uv,
                                    const char *bumpTexture = "Bump_bumpTexture",
                                    const char *bumpScale = "Bump_bumpScale")
  {
    if (GetParameter(params, TfToken(layer + "BumpAndNormal_enable"), int(enabled)) == 0) {
      return nullptr;
    }
    if (GetParameter(params, TfToken(layer + "BumpAndNormal_type"), string("normal")) == "normal")
    {
      ShaderOutput *map = image(graph,
                                params,
                                layer + "Normal_texture",
                                layer + "Normal_colorspace",
                                layer + "Normal_wrap",
                                "linear",
                                uv);
      if (!map) {
        return nullptr;
      }
      /* A missing file is black, which leaves the normal, instead of Cycles' pink. */
      static_cast<ImageTextureNode *>(map->parent)->set_missing(zero_float3());
      /* The VEX tangent changes side with mirrored UVs and on mirrored objects, the bitangent does
       * not (vop_computeTangents() in voplib.h). */
      const TangentFrame frame = uv_tangent_frame(graph);
      ShaderOutput *const tangent = vector_math(
          graph,
          NODE_VECTOR_MATH_SCALE,
          frame.tangent,
          0.0f,
          0.0f,
          math(graph, NODE_MATH_MULTIPLY, frame.uv_sign, frame.object_sign));
      /* Effect Scale blends with the smooth normal, above 1 it scales the slope. */
      const float scale = GetParameter(params, TfToken(layer + "Normal_scale"), 1.0f);
      const float slope = max(scale, 1.0f);
      const bool flipX = GetParameter(params, TfToken(layer + "Normal_flipX"), 0) != 0;
      const bool flipY = GetParameter(params, TfToken(layer + "Normal_flipY"), 0) != 0;
      ShaderOutput *normal = tangent_normal_map(
          graph,
          map,
          make_float3(flipX ? -slope : slope, flipY ? -slope : slope, 1.0f),
          tangent,
          frame.bitangent,
          frame.normal);
      if (scale < 1.0f) {
        ShaderOutput *smooth = vector_math(
            graph, NODE_VECTOR_MATH_SCALE, frame.normal, 0.0f, 0.0f, 1.0f - scale);
        normal = vector_math(
            graph,
            NODE_VECTOR_MATH_NORMALIZE,
            vector_math(graph, NODE_VECTOR_MATH_MULTIPLY_ADD, normal, scale, smooth),
            0.0f);
      }
      return normal;
    }
    ShaderOutput *map = image(graph,
                              params,
                              layer + bumpTexture,
                              layer + "Bump_colorSpace",
                              layer + "Bump_wrap",
                              "linear",
                              uv);
    if (!map) {
      return nullptr;
    }
    BumpNode *bump = graph->create_node<BumpNode>();
    bump->set_distance(GetParameter(params, TfToken(layer + bumpScale), 0.05f));
    graph->connect(channel(graph, map, GetParameter(params, TfToken(layer + "Bump_channel"), 0)),
                   bump->input("Height"));
    return bump->output("Normal");
  }

  /* Multiplies an input (its link or value) by `factor`. */
  static void multiply(ShaderGraph *graph, ShaderOutput *factor, ShaderInput *input)
  {
    ShaderOutput *link = input->link;
    ShaderNode *node = input->parent;
    if (input->type() == SocketType::FLOAT) {
      MathNode *math = graph->create_node<MathNode>();
      math->set_math_type(NODE_MATH_MULTIPLY);
      math->set_value1(node->get_float(input->socket_type));
      if (link) {
        graph->disconnect(input);
        graph->connect(link, math->input("Value1"));
      }
      graph->connect(factor, math->input("Value2"));
      graph->connect(math->output("Value"), input);
      return;
    }
    VectorMathNode *math = graph->create_node<VectorMathNode>();
    math->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
    math->set_vector1(node->get_float3(input->socket_type));
    if (link) {
      graph->disconnect(input);
      graph->connect(link, math->input("Vector1"));
    }
    graph->connect(factor, math->input("Vector2"));
    graph->connect(math->output("Vector"), input);
  }
};

/* The Principled and Classic Shader's displacement, a VEX shader on the "vex" context's
 * displacement terminal. The VOP adds the offsets of its enabled displacements: the texture (along
 * the normal, (channel + Offset) x Effect Scale in object units, or a vector displacement), the
 * noise along the normal and the input displacement (the Principled Shader's disp / vdisp
 * values). Without any the Displacement node stays unlinked. */
class UsdToCyclesVexPrincipledDisplacement : public UsdToCyclesVexPrincipled {
 public:
  using UsdToCyclesVexPrincipled::UsdToCyclesVexPrincipled;

  void finalize(ShaderGraph *graph,
                ShaderNode *&node,
                const HdMaterialNodeParameterContainerSchema &params) const override
  {
    vector<ShaderNode *> offsets;
    if (GetParameter(params, TfToken("dispTex_enable"), 0) != 0) {
      if (ShaderNode *texture = textureDisplacement(graph, params)) {
        offsets.push_back(texture);
      }
    }
    if (GetParameter(params, TfToken("dispNoise_enable"), 0) != 0) {
      if (ShaderNode *noise = noiseDisplacement(graph, params)) {
        offsets.push_back(noise);
      }
    }
    if (GetParameter(params, TfToken("dispInput_enable"), 0) != 0) {
      /* shortcut: the authored values only; VOPs wired into Normal / Vector Displacement are not
       * followed (connections to VEX shader inputs are not translated). */
      const float disp = GetParameter(params, TfToken("disp"), 0.0f);
      const GfVec3f vdisp = GetParameter(params, TfToken("vdisp"), GfVec3f(0.0f));
      if (disp != 0.0f) {
        DisplacementNode *along = alongNormal(graph);
        along->set_height(disp);
        offsets.push_back(along);
      }
      if (vdisp != GfVec3f(0.0f)) {
        CombineXYZNode *value = graph->create_node<CombineXYZNode>();
        value->set_x(vdisp[0]);
        value->set_y(vdisp[1]);
        value->set_z(vdisp[2]);
        offsets.push_back(vectorDisplacement(
            graph,
            GetParameter(params, TfToken("dispInput_vectorspace"), string("uvtangent")),
            "xyz",
            value->output("Vector")));
      }
    }
    if (offsets.empty()) {
      return;
    }
    if (offsets.size() == 1) {
      node = offsets[0];
      return;
    }
    ShaderOutput *sum = offsets[0]->output("Displacement");
    for (size_t i = 1; i < offsets.size(); i++) {
      VectorMathNode *add = graph->create_node<VectorMathNode>();
      add->set_math_type(NODE_VECTOR_MATH_ADD);
      graph->connect(sum, add->input("Vector1"));
      graph->connect(offsets[i]->output("Displacement"), add->input("Vector2"));
      sum = add->output("Vector");
    }
    /* World space, midlevel 0 and scale 1 pass the sum through to the terminal. */
    VectorDisplacementNode *total = vectorDisplacement(graph, "world", "xyz");
    graph->connect(sum, total->input("Vector"));
    node = total;
  }

 private:
  /* An object space Displacement node with midlevel 0 and scale 1, like the VOP's
   * vop_displaceAlongNormal(): Karma 22 displaces in object space, so the offset scales with the
   * object (a box scaled 3x, disp 0.2: 0.6 world units in Karma 22.0.429). */
  static DisplacementNode *alongNormal(ShaderGraph *graph)
  {
    DisplacementNode *displacement = graph->create_node<DisplacementNode>();
    displacement->set_space(NODE_NORMAL_MAP_OBJECT);
    displacement->set_midlevel(0.0f);
    displacement->set_scale(1.0f);
    return displacement;
  }

  /* A Vector Displacement node in the VOP's Vector Space (uvtangent, object, world) with midlevel
   * 0 and scale 1. In UV tangent space the VOP's X, Y, Z run along the U tangent, the V tangent
   * and the normal, Cycles' X, Y, Z along the tangent, the normal and the bitangent: Y and Z swap,
   * and X is flipped. Channel Order XZY swaps Y and Z first. shortcut: X flip as tested on
   * mirrored UVs, normal maps flip only there; in tangent space Cycles scales the offset with the
   * object, the VOP does not. */
  static VectorDisplacementNode *vectorDisplacement(ShaderGraph *graph,
                                                    const string &space,
                                                    const string &order,
                                                    ShaderOutput *value = nullptr)
  {
    VectorDisplacementNode *displacement = graph->create_node<VectorDisplacementNode>();
    const bool tangent = space != "object" && space != "world";
    displacement->set_space(tangent           ? NODE_NORMAL_MAP_TANGENT :
                            space == "object" ? NODE_NORMAL_MAP_OBJECT :
                                                NODE_NORMAL_MAP_WORLD);
    displacement->set_midlevel(0.0f);
    displacement->set_scale(1.0f);
    if (!value) {
      return displacement;
    }
    const bool swap = tangent != (order == "xzy");
    if (swap || tangent) {
      SeparateXYZNode *separate = graph->create_node<SeparateXYZNode>();
      graph->connect(value, separate->input("Vector"));
      CombineXYZNode *combine = graph->create_node<CombineXYZNode>();
      if (tangent) {
        MathNode *flip = graph->create_node<MathNode>();
        flip->set_math_type(NODE_MATH_MULTIPLY);
        flip->set_value2(-1.0f);
        graph->connect(separate->output("X"), flip->input("Value1"));
        graph->connect(flip->output("Value"), combine->input("X"));
      }
      else {
        graph->connect(separate->output("X"), combine->input("X"));
      }
      graph->connect(separate->output(swap ? "Z" : "Y"), combine->input("Y"));
      graph->connect(separate->output(swap ? "Y" : "Z"), combine->input("Z"));
      value = combine->output("Vector");
    }
    graph->connect(value, displacement->input("Vector"));
    return displacement;
  }

  /* Texture displacement: along the normal or a Vector Displacement (no Offset). */
  static ShaderNode *textureDisplacement(ShaderGraph *graph,
                                         const HdMaterialNodeParameterContainerSchema &params)
  {
    const string type = GetParameter(params, TfToken("dispTex_type"), string("disp"));
    if (type != "disp" && type != "vectordisp") {
      MaterialWarning("VEX shader texture displacement: type '" + type + "' is not supported");
      return nullptr;
    }
    ShaderOutput *map = image(graph,
                              params,
                              "dispTex_texture",
                              "dispTex_colorSpace",
                              "dispTex_wrap",
                              "linear",
                              uvTransform(graph, params));
    if (!map) {
      return nullptr;
    }
    const float scale = GetParameter(params, TfToken("dispTex_scale"), 0.05f);
    if (type == "vectordisp") {
      VectorDisplacementNode *displacement = vectorDisplacement(
          graph,
          GetParameter(params, TfToken("dispTex_vectorSpace"), string("uvtangent")),
          GetParameter(params, TfToken("dispTex_channelOrder"), string("xyz")),
          map);
      displacement->set_scale(scale);
      return displacement;
    }
    DisplacementNode *displacement = alongNormal(graph);
    displacement->set_midlevel(-GetParameter(params, TfToken("dispTex_offset"), -0.5f));
    displacement->set_scale(scale);
    graph->connect(channel(graph, map, GetParameter(params, TfToken("dispTex_channel"), 0)),
                   displacement->input("Height"));
    return displacement;
  }

  /* Noise displacement along the normal: Type at the object space position x Frequency - Offset
   * (the VOP's rest position), Turbulence octaves of halving size whose amplitude falls by
   * Roughness, times Amplitude, to the power of Attenuation. Perlin and Simplex (the VOP's sums
   * of noise() / xnoise() octaves), Original Perlin and Sparse Convolution (VEX's onoise() and
   * snoise(), octaves averaged) become Cycles' fBM Noise Texture (signed, not normalized:
   * S = sum of Roughness^i x noise_i); Alligator (anoise(), sparse bumps, octaves averaged)
   * becomes a fractal Voronoi F1 distance, high near the cell points. Each is mapped linearly to
   * the mean and standard deviation of the VEX noise per octave (sampled at 200k points in
   * hython, Cycles' from its noise code, s69 vexnoise). VEX's octaves correlate (about 0.5 between
   * neighbours), Cycles' do not: the deviation of the sum is scaled up to match.
   * shortcut: the object space position, not the rest primvar; Cycles' Perlin and Voronoi are
   * not VEX's noises, only their statistics match (VEX's builtins weight octaves differently at
   * Roughness far from 0.5). */
  static ShaderNode *noiseDisplacement(ShaderGraph *graph,
                                       const HdMaterialNodeParameterContainerSchema &params)
  {
    const string type = GetParameter(params, TfToken("dispNoise_type"), string("xnoise"));
    const GfVec3f freq = GetParameter(params, TfToken("dispNoise_freq"), GfVec3f(10.0f));
    const GfVec3f offset = GetParameter(params, TfToken("dispNoise_offset"), GfVec3f(0.0f));
    const float amp = GetParameter(params, TfToken("dispNoise_amp"), 1.0f);
    const float rough = GetParameter(params, TfToken("dispNoise_rough"), 0.5f);
    const float atten = GetParameter(params, TfToken("dispNoise_atten"), 1.0f);
    const int turb = GetParameter(params, TfToken("dispNoise_turb"), 5);
    if (turb < 1 || amp == 0.0f) {
      return nullptr;
    }

    VectorMathNode *position = graph->create_node<VectorMathNode>();
    position->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
    graph->connect(graph->create_node<TextureCoordinateNode>()->output("Object"),
                   position->input("Vector1"));
    position->set_vector2(make_float3(freq[0], freq[1], freq[2]));
    position->set_vector3(-make_float3(offset[0], offset[1], offset[2]));

    /* The sum of the octave amplitudes M (the offset of the 0..1 noises, the builtins' average)
     * and the deviation of a sum of octaves correlated by 0.5^distance relative to independent
     * ones. */
    float octaves = 0.0f;
    float independent = 0.0f;
    float correlated = 0.0f;
    for (int i = 0; i < turb; i++) {
      octaves += powf(rough, float(i));
      independent += powf(rough, 2.0f * i);
      for (int j = 0; j < turb; j++) {
        correlated += powf(rough, float(i + j)) * powf(0.5f, float(std::abs(i - j)));
      }
    }
    const float spread = sqrtf(correlated / std::max(independent, 1e-12f));
    /* Per octave: Cycles' signed Perlin has a deviation of 0.2655 around 0, its Voronoi F1
     * distance 0.1727 around 0.5203; VEX's noise() 0.1001 around 0.5, xnoise() 0.126 around 0.5,
     * onoise() 0.2044 around 0, snoise() 0.2561 around 0.029, anoise() 0.1167 around 0.133. */
    const float perlin = 0.2655f;
    /* noise = scale x S + bias. VEX's own onoise(), snoise() and anoise() attenuate before the
     * VOP multiplies by Amplitude, the VOP's Perlin and Simplex functions after. */
    const bool builtin = type == "onoise" || type == "snoise" || type == "anoise";
    const float gain = builtin ? 1.0f / octaves : amp;
    float scale = gain;
    float bias = 0.0f;
    ShaderOutput *sum;
    if (type == "anoise") {
      VoronoiTextureNode *voronoi = graph->create_node<VoronoiTextureNode>();
      voronoi->set_dimensions(3);
      voronoi->set_feature(NODE_VORONOI_F1);
      voronoi->set_metric(NODE_VORONOI_EUCLIDEAN);
      voronoi->set_use_normalize(false);
      voronoi->set_scale(1.0f);
      voronoi->set_detail(float(turb - 1));
      voronoi->set_roughness(rough);
      voronoi->set_lacunarity(2.0f);
      graph->connect(position->output("Vector"), voronoi->input("Vector"));
      sum = voronoi->output("Distance");
      /* 0.133 + 0.1167 / 0.1727 x (0.5203 - distance) per octave, averaged. */
      const float slope = 0.1167f / 0.1727f * spread;
      scale = -slope * gain;
      bias = 0.133f + slope * 0.5203f;
    }
    else {
      NoiseTextureNode *noise = graph->create_node<NoiseTextureNode>();
      noise->set_dimensions(3);
      noise->set_type(NODE_NOISE_FBM);
      noise->set_use_normalize(false);
      noise->set_scale(1.0f);
      noise->set_detail(float(turb - 1));
      noise->set_roughness(rough);
      noise->set_lacunarity(2.0f);
      noise->set_distortion(0.0f);
      graph->connect(position->output("Vector"), noise->input("Vector"));
      sum = noise->output("Fac");
      if (type == "xnoise" || type == "correctnoise") {
        /* amp x sum of Roughness^i x 0.5 (xnoise_i - 0.5). */
        scale = 0.5f * 0.126f / perlin * spread * gain;
      }
      else if (type == "snoise") {
        scale = 0.2561f / perlin * spread * gain;
        bias = 0.029f;
      }
      else if (type == "onoise") {
        scale = 0.2044f / perlin * spread * gain;
      }
      else {
        /* Perlin: amp x sum of Roughness^i x noise_i. */
        scale = 0.1001f / perlin * spread * gain;
        bias = 0.5f * gain * octaves;
      }
    }
    MathNode *height = graph->create_node<MathNode>();
    height->set_math_type(NODE_MATH_MULTIPLY_ADD);
    height->set_value2(scale);
    height->set_value3(bias);
    /* anoise() is 0..1: no negative tail (Attenuation would zero it). */
    height->set_use_clamp(type == "anoise");
    graph->connect(sum, height->input("Value1"));
    ShaderOutput *value = height->output("Value");
    if (atten != 1.0f) {
      MathNode *power = graph->create_node<MathNode>();
      power->set_math_type(NODE_MATH_POWER);
      power->set_value2(atten);
      graph->connect(value, power->input("Value1"));
      value = power->output("Value");
    }
    DisplacementNode *displacement = alongNormal(graph);
    displacement->set_scale(builtin ? amp : 1.0f);
    graph->connect(value, displacement->input("Height"));
    return displacement;
  }
};

/* Houdini's Classic Shader VOP (Mantra's layered surface model) as a Principled BSDF, like the
 * Principled Shader above. In the VOP the layers add up: diffuse and refraction weighted by the
 * transmittance of the base reflection (IOR = Inside IOR / Outside IOR), the reflection, the coat
 * reflection (without darkening the base) and the subsurface; Conserve Energy then scales the sum
 * down to an albedo of 1. Diffuse, subsurface and refraction share Cycles' Base Color. */
class UsdToCyclesVexClassic : public UsdToCyclesVexPrincipled {
 public:
  using UsdToCyclesVexPrincipled::UsdToCyclesVexPrincipled;

  void finalize(ShaderGraph *graph,
                ShaderNode *&node,
                const HdMaterialNodeParameterContainerSchema &params) const override
  {
    PrincipledBsdfNode *bsdf = static_cast<PrincipledBsdfNode *>(node);
    const auto value = [&](const string &name, const float fallback) {
      return GetParameter(params, TfToken(name), fallback);
    };
    const auto color = [&](const string &name, const float fallback) {
      const GfVec3f c = GetParameter(params, TfToken(name), GfVec3f(fallback));
      return make_float3(c[0], c[1], c[2]);
    };
    const auto flag = [&](const string &name, const int fallback) {
      return GetParameter(params, TfToken(name), fallback) != 0;
    };
    const auto lum = [](const float3 c) {
      return dot(max(c, zero_float3()), make_float3(0.2126f, 0.7152f, 0.0722f));
    };

    const float ior = value("ior_in", 1.33f) / std::max(value("ior_out", 1.0f), 1e-4f);
    const bool reflEnable = flag("refl_enable", 1);
    /* Diffuse and Refraction Minimum: Karma weights them by lerp(1 - F, 1, Minimum) for the base
     * reflection's Fresnel F, Cycles always by about 1 - F, so Minimum gives some of it back with
     * the average Fresnel of the IOR (Kulla and Conty's fit).
     * shortcut: the average F, not per angle; use a Fresnel node if Karma renders show the
     * angle. Subsurface Minimum only weights the subsurface diffuse, which is not translated. */
    const float eta = std::max(ior, 1.0f / std::max(ior, 1e-4f));
    const float fresnel = reflEnable ? (eta - 1.0f) / (4.08567f + 1.00071f * eta) : 0.0f;
    const auto minimum = [&](const char *name) {
      return 1.0f / (1.0f - std::clamp(value(name, 0.0f), 0.0f, 1.0f) * fresnel);
    };
    /* Karma's Phong lobe of exponent 2 / r^2 - 2 around the mirror direction is about a Blinn
     * lobe of 4x that exponent, a GGX of alpha^2 = r^2 / (4 - 3 r^2); the Cone angle is that
     * Phong lobe's half width; Blinn's exponent gives GGX's alpha = r^2.
     * shortcut: matched lobe widths, not shapes, and a roughness texture scales the mapped
     * value; fit per model if Karma renders differ. */
    const auto roughness = [&](const char *model, const char *fallback, const float r) {
      const string name = GetParameter(params, TfToken(model), string(fallback));
      const float r2 = sqr(std::clamp(r, 0.0f, 1.0f));
      return name == "phong" || name == "cone" ? std::pow(r2 / (4.0f - 3.0f * r2), 0.25f) : r;
    };

    const float3 diffColor = (flag("diff_colorUseBaseColor", 1) ? color("diff_color", 0.2f) :
                                                                   one_float3()) *
                             value("diff_int", 1.0f);
    const float3 diffuse = flag("diff_enable", 1) ? diffColor * minimum("diff_min") :
                                                    zero_float3();
    const bool refrEnable = flag("refr_enable", 0);
    const float3 refraction = refrEnable ? color("refr_colorBaseColor", 1.0f) *
                                               value("refr_int", 1.0f) * minimum("refr_min") :
                                           zero_float3();
    /* Physically Based (point cloud) subsurface is Mantra's only: no subsurface lobe. */
    const string sssModel = GetParameter(params, TfToken("sss_model"), string("approxsss"));
    const bool sssEnable = flag("sss_enable", 0);
    const float sss = sssEnable && sssModel != "physicalsss" ?
                          std::clamp(value("sss_int", 1.0f), 0.0f, 1.0f) :
                          0.0f;
    /* Conserve Energy: the albedo counts diffuse and refraction (and with subsurface on a diffuse
     * of Subsurface Diffuse Color x Amount), not the subsurface lobe.
     * shortcut: the reflection and textures are not counted. */
    const float sssDiffuse = sssEnable ? value("sss_albedoint", 0.5f) *
                                             lum(color("sss_diffColor", 1.0f)) :
                                         0.0f;
    const float albedo = lum(diffuse) * (1.0f - sss) + lum(refraction) + sssDiffuse;
    const float scale = flag("conserveenergy", 1) ? 1.0f / std::max(albedo, 1.0f) : 1.0f;
    /* Karma's rough diffuse is darker than Cycles' (see the Principled Shader), the subsurface
     * albedo is the diffuse color (even with diffuse off). */
    const float rough = value("diff_rough", 0.0f);
    const float3 surface = interp(diffuse / (1.0f + 0.345f * std::clamp(rough, 0.0f, 1.0f)),
                                  diffColor,
                                  sss);
    const float3 base = (surface + refraction) * scale;
    bsdf->set_base_color(base);
    bsdf->set_diffuse_roughness(rough);
    bsdf->set_subsurface_weight(sss);
    bsdf->set_subsurface_radius(color("sss_color", 1.0f));
    bsdf->set_subsurface_scale(value("sss_dist", 0.1f));
    bsdf->set_subsurface_anisotropy(value("sss_phase", 0.0f));
    /* The refraction's part of the Base Color.
     * shortcut: diffuse and refraction share its hue, and either texture tints both. */
    const float transmission = lum(refraction) > 0.0f ?
                                   lum(refraction) / lum(surface + refraction) :
                                   0.0f;
    bsdf->set_transmission_weight(transmission);
    /* shortcut: the Diffuse refraction model (a translucency) is the roughest refraction. */
    const string refrModel = GetParameter(params, TfToken("refr_model"), string("phong"));
    bsdf->set_transmission_roughness(
        refrModel == "diffuse" ? 1.0f :
                                 roughness("refr_model", "phong", value("refr_rough", 0.0f)));
    bsdf->set_thin_wall(flag("refr_thin", 0));
    bsdf->set_ior(ior);
    /* Karma disperses the GGX refraction only. */
    if (refrModel == "ggx") {
      dispersion(bsdf, value("refr_disp", 0.0f));
    }

    /* Base reflection: Intensity scales the reflectance like the IOR Level from 0.5, Color
     * tints it, Minimum raises the Fresnel reflectance F to lerp(F, 1, Minimum) (here at normal
     * incidence). shortcut: Reflect Lights / Objects and separate object reflection parameters
     * are ignored. */
    const float f0 = std::max(sqr((ior - 1.0f) / (ior + 1.0f)), 1e-4f);
    const float specMin = std::clamp(value("spec_min", 0.0f), 0.0f, 1.0f);
    bsdf->set_specular_ior_level(
        reflEnable ? 0.5f * value("spec_int", 1.0f) * (1.0f + specMin * (1.0f / f0 - 1.0f)) :
                     0.0f);
    bsdf->set_specular_tint(color("spec_color", 1.0f));
    bsdf->set_roughness(roughness("spec_model", "ggx", value("spec_rough", 0.3f)));
    /* A negative anisotropy swaps the tangents: 90 degrees. */
    const float aniso = value("spec_aniso", 0.0f);
    bsdf->set_anisotropic(fabsf(aniso));
    bsdf->set_anisotropic_rotation(0.5f * value("spec_anisodir", 0.0f) +
                                   (aniso < 0.0f ? 0.25f : 0.0f));
    uvTangent(graph, bsdf);
    const float metallic = reflEnable ? value("spec_metallic", 0.0f) : 0.0f;
    bsdf->set_metallic(metallic);

    if (flag("emit_enable", 0)) {
      bsdf->set_emission_color(color("emission_color", 1.0f));
      bsdf->set_emission_strength(value("emit_int", 1.0f));
    }

    const float3 opacity = color("opacity_color", 1.0f) * value("opac_int", 1.0f);
    bsdf->set_alpha(average(opacity));

    /* Textures multiply their parameter: color ones with Tint Intensity, mono ones by Channel. */
    const auto map = [&](const string &use,
                         const string &file,
                         const string &colorspace,
                         const string &wrap,
                         const string &intensityOrChannel,
                         const bool mono,
                         ShaderInput *input) -> ShaderOutput * {
      if (!flag(use, 0)) {
        return nullptr;
      }
      ShaderOutput *tex = image(
          graph, params, file, colorspace, wrap, mono ? "linear" : "auto", nullptr);
      if (!tex) {
        return nullptr;
      }
      multiply(graph,
               mono ? channel(graph, tex, GetParameter(params, TfToken(intensityOrChannel), 0)) :
                      intensity(graph, tex, value(intensityOrChannel, 1.0f)),
               input);
      return tex;
    };
    /* Most are named <prefix>UseTexture, <prefix>Texture, ... (<suffix> 2 for the coat). */
    const auto layerMap = [&](const string &prefix,
                              const bool mono,
                              ShaderInput *input,
                              const string &suffix = string()) {
      return map(prefix + "UseTexture" + suffix,
                 prefix + "Texture" + suffix,
                 prefix + "TextureColorSpace" + suffix,
                 prefix + "TextureWrap" + suffix,
                 prefix + (mono ? "MonoChannel" : "TextureIntensity") + suffix,
                 mono,
                 input);
    };
    ShaderOutput *diffMap = layerMap("diff_color", false, bsdf->input("Base Color"));
    layerMap("refr_color", false, bsdf->input("Base Color"));
    layerMap("refr_mask", true, bsdf->input("Base Color"));
    layerMap("sss_color", false, bsdf->input("Subsurface Radius"));
    layerMap("refl_color", false, bsdf->input("Specular Tint"));
    layerMap("refl_mask", true, bsdf->input("Specular Tint"));
    layerMap("refl_rough", true, bsdf->input("Roughness"));
    layerMap("refr_rough", true, bsdf->input("Transmission Roughness"));
    map("emission_useTexture",
        "emission_texture",
        "emission_textureColorSpace",
        "emission_textureWrap",
        "emission_textureIntensity",
        false,
        bsdf->input("Emission Color"));
    map("opacity_colorUseTexture",
        "opacity_colorTexture",
        "textureSourceColorSpace",
        "opacity_colorTextureWrap",
        "opacity_colorTextureIntensity",
        false,
        bsdf->input("Alpha"));
    if (diffMap && flag("diff_enable", 1) && flag("diff_colorTextureUseAlpha", 0)) {
      multiply(graph, diffMap->parent->output("Alpha"), bsdf->input("Alpha"));
    }

    /* Use Point Color: displayColor tints the diffuse color, Use Point Alpha: displayOpacity
     * scales the opacity, 1 without them. */
    if (flag("diff_colorUsePointColor", 1)) {
      AttributeNode *cd = graph->create_node<AttributeNode>();
      cd->set_attribute(ustring(HdTokens->displayColor.GetString()));
      cd->set_missing(one_float3());
      multiply(graph, cd->output("Color"), bsdf->input("Base Color"));
    }
    if (flag("usePointAlpha", 1)) {
      AttributeNode *alpha = graph->create_node<AttributeNode>();
      alpha->set_attribute(ustring(HdTokens->displayOpacity.GetString()));
      alpha->set_missing(one_float3());
      multiply(graph, alpha->output("Fac"), bsdf->input("Alpha"));
    }

    /* Metallic reflection: the reflectance at normal incidence is the reflection color, Metallic
     * Edge Tint the color at grazing angles (Cycles' metallic Base Color and Specular Tint).
     * shortcut: Cycles' metal has no diffuse under it, and Intensity does not scale it. */
    ShaderOutput *metallicMap = layerMap("refl_metallic", true, bsdf->input("Metallic"));
    if (metallic > 0.0f || metallicMap) {
      ShaderInput *fac = bsdf->input("Metallic");
      MixNode *edge = graph->create_node<MixNode>();
      edge->set_color2(color("spec_edgetint", 1.0f));
      layerMap("refl_edgeTint", false, edge->input("Color2"));
      copy(graph, fac, edge->input("Fac"));
      copy(graph, bsdf->input("Specular Tint"), edge->input("Color1"));
      MixNode *metal = graph->create_node<MixNode>();
      copy(graph, fac, metal->input("Fac"));
      copy(graph, bsdf->input("Base Color"), metal->input("Color1"));
      copy(graph, bsdf->input("Specular Tint"), metal->input("Color2"));
      graph->disconnect(bsdf->input("Base Color"));
      graph->connect(metal->output("Color"), bsdf->input("Base Color"));
      graph->disconnect(bsdf->input("Specular Tint"));
      graph->connect(edge->output("Color"), bsdf->input("Specular Tint"));
    }

    /* The base normal or bump map, also of the coat unless it has its own. */
    ShaderOutput *baseNormal = bumpOrNormal(
        graph, params, "base", false, nullptr, "Bump_texture", "Bump_scale");
    ShaderOutput *coatNormal = flag("separateCoatNormals", 0) ?
                                   bumpOrNormal(graph,
                                                params,
                                                "coat",
                                                true,
                                                nullptr,
                                                "Bump_texture",
                                                "Bump_scale") :
                                   baseNormal;
    if (baseNormal) {
      graph->connect(baseNormal, bsdf->input("Normal"));
    }

    if (flag("emit_enable", 0) && !flag("emit_illum", 1)) {
      multiply(graph,
               graph->create_node<LightPathNode>()->output("Is Camera Ray"),
               bsdf->input("Emission Strength"));
    }

    /* Opacity Falloff: Parallel Opacity where the view is along the normal, Perp Opacity at
     * grazing angles: lerp(perp, para, |N.I| ^ (1 / Rolloff)), as in the VOP. */
    if (flag("opac_falloff", 0)) {
      MathNode *cosine = graph->create_node<MathNode>();
      cosine->set_math_type(NODE_MATH_SUBTRACT);
      cosine->set_value1(1.0f);
      graph->connect(graph->create_node<LayerWeightNode>()->output("Facing"),
                     cosine->input("Value2"));
      MathNode *power = graph->create_node<MathNode>();
      power->set_math_type(NODE_MATH_POWER);
      power->set_value2(1.0f / std::max(value("opac_rolloff", 1.0f), 1e-4f));
      graph->connect(cosine->output("Value"), power->input("Value1"));
      MathNode *falloff = graph->create_node<MathNode>();
      falloff->set_math_type(NODE_MATH_MULTIPLY_ADD);
      const float perp = value("opac_perp", 1.0f);
      falloff->set_value2(value("opac_para", 0.0f) - perp);
      falloff->set_value3(perp);
      graph->connect(power->output("Value"), falloff->input("Value1"));
      multiply(graph, falloff->output("Value"), bsdf->input("Alpha"));
    }

    if (refrEnable) {
      absorption(graph, color("refr_transcolor", 1.0f), value("refr_transdist", 0.1f));
    }

    /* Coat reflection: added over the rest without darkening it, a GGX reflection of the same
     * IOR weighted by its Fresnel F raised to lerp(F, 1, Minimum), Intensity, Color and the
     * opacity. Cycles' coat would darken the base and cannot be colored: a Glossy BSDF added to
     * the Principled BSDF. shortcut: the Fresnel of the shading normal, not per microfacet;
     * fine for the usual smooth coats, a microfacet Fresnel would need a kernel closure. */
    if (flag("refl_enable2", 0)) {
      GlossyBsdfNode *coat = graph->create_node<GlossyBsdfNode>();
      coat->name = ustring(kAboveDecals);
      coat->set_distribution(CLOSURE_BSDF_MICROFACET_GGX_ID);
      coat->set_roughness(roughness("spec_model2", "ggx", value("spec_rough2", 0.0f)));
      ShaderInput *alpha = bsdf->input("Alpha");
      coat->set_color(color("spec_color2", 1.0f) * value("spec_int2", 1.0f) *
                      (alpha->link ? 1.0f : bsdf->get_alpha()));
      layerMap("refl_rough", true, coat->input("Roughness"), "2");
      layerMap("refl_color", false, coat->input("Color"), "2");
      FresnelNode *fresnelNode = graph->create_node<FresnelNode>();
      fresnelNode->set_IOR(ior);
      const float coatMin = std::clamp(value("spec_min2", 0.0f), 0.0f, 1.0f);
      MathNode *raised = graph->create_node<MathNode>();
      raised->set_math_type(NODE_MATH_MULTIPLY_ADD);
      raised->set_value2(1.0f - coatMin);
      raised->set_value3(coatMin);
      graph->connect(fresnelNode->output("Fac"), raised->input("Value1"));
      multiply(graph, raised->output("Value"), coat->input("Color"));
      if (alpha->link) {
        multiply(graph, alpha->link, coat->input("Color"));
      }
      if (coatNormal) {
        graph->connect(coatNormal, coat->input("Normal"));
        graph->connect(coatNormal, fresnelNode->input("Normal"));
      }
      AddClosureNode *add = graph->create_node<AddClosureNode>();
      graph->connect(bsdf->output("BSDF"), add->input("Closure1"));
      graph->connect(coat->output("BSDF"), add->input("Closure2"));
      node = add;
    }
  }

 private:
  /* Copies an input's link or value to another input. */
  static void copy(ShaderGraph *graph, ShaderInput *from, ShaderInput *to)
  {
    if (from->link) {
      graph->connect(from->link, to);
    }
    else if (from->type() == SocketType::FLOAT) {
      to->parent->set(to->socket_type, from->parent->get_float(from->socket_type));
    }
    else {
      to->parent->set(to->socket_type, from->parent->get_float3(from->socket_type));
    }
  }
};

namespace {

class UsdToCycles {
  const UsdToCyclesPreviewSurface UsdPreviewSurface = {
      "principled_bsdf",
      {
          {TfToken("diffuseColor"), ustring("base_color")},
          {TfToken("emissiveColor"), ustring("emission_color")},
          {CyclesMaterialTokens->specularColor, ustring("specular_tint")},
          {TfToken("clearcoat"), ustring("coat_weight")},
          {TfToken("clearcoatRoughness"), ustring("coat_roughness")},
          {TfToken("opacity"), ustring("alpha")},
          /* occlusion */
          /* displacement */
      }};
  const UsdToCyclesTexture UsdUVTexture = {
      "image_texture",
      {
          {CyclesMaterialTokens->st, ustring("vector")},
          {CyclesMaterialTokens->wrapS, ustring("extension")},
          {CyclesMaterialTokens->wrapT, ustring("extension_t")},
          {TfToken("file"), ustring("filename")},
          {TfToken("sourceColorSpace"), ustring("colorspace")},
      }};
  const UsdToCyclesPrimvarReader UsdPrimvarReader = {
      "attribute", {{TfToken("varname"), ustring("attribute")}}};
  const UsdToCyclesTransform2d UsdTransform2d = {"mapping",
                                                 {{CyclesMaterialTokens->in, ustring("vector")}}};
  const UsdToCyclesKarmaHair KarmaHair = {
      "principled_hair_bsdf",
      {
          {TfToken("baseColor"), ustring("tint")},
          {TfToken("melanin"), ustring("melanin")},
          {TfToken("melaninRedness"), ustring("melanin_redness")},
          {TfToken("melaninRandomize"), ustring("random_color")},
          {CyclesMaterialTokens->shift, ustring("offset")},
          {CyclesMaterialTokens->ior, ustring("ior")},
          {TfToken("roughness"), ustring("roughness")},
          {CyclesMaterialTokens->roughnessAzimuthal, ustring("radial_roughness")},
          {TfToken("roughnessRandomize"), ustring("random_roughness")},
          {TfToken("coat"), ustring("coat")},
      }};
  const UsdToCyclesKarmaFur KarmaFur{KarmaHair};
  const UsdToCyclesVexPrincipled VexPrincipled = {"principled_bsdf", {}};
  const UsdToCyclesVexPrincipledDisplacement VexPrincipledDisplacement = {"displacement", {}};
  const UsdToCyclesVexClassic VexClassic = {"principled_bsdf", {}};

 public:
  const UsdToCyclesMapping *findUsd(const TfToken &usdNodeType)
  {
    if (usdNodeType == CyclesMaterialTokens->UsdPreviewSurface) {
      return &UsdPreviewSurface;
    }
    if (usdNodeType == CyclesMaterialTokens->UsdUVTexture) {
      return &UsdUVTexture;
    }
    if (usdNodeType == CyclesMaterialTokens->kma_hair) {
      return &KarmaHair;
    }
    if (usdNodeType == CyclesMaterialTokens->kma_fur ||
        usdNodeType == CyclesMaterialTokens->kma_fur_2)
    {
      return &KarmaFur;
    }
    if (usdNodeType == CyclesMaterialTokens->UsdTransform2d) {
      return &UsdTransform2d;
    }
    if (usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_float ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_float2 ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_float3 ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_float4 ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_int ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_normal ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_point ||
        usdNodeType == CyclesMaterialTokens->UsdPrimvarReader_vector)
    {
      return &UsdPrimvarReader;
    }

    return nullptr;
  }
  /* A VEX shader, by the VOP it compiles from (GetVexSourceAsset()). */
  const UsdToCyclesMapping *findVex(const std::string &sourceAsset)
  {
    if (IsVexPrincipledShader(sourceAsset)) {
      return &VexPrincipled;
    }
    if (IsVexClassicShader(sourceAsset)) {
      return &VexClassic;
    }
    /* The Classic Shader's displacement has the Principled Shader's parameters. */
    if (TfStringStartsWith(sourceAsset, kVexPrincipledDisplacement) ||
        TfStringStartsWith(sourceAsset, kVexClassicDisplacement))
    {
      return &VexPrincipledDisplacement;
    }
    return nullptr;
  }
  const UsdToCyclesMapping *vexDisplacement() const
  {
    return &VexPrincipledDisplacement;
  }
  const UsdToCyclesMapping *findCycles(const ustring & /*cyclesNodeType*/)
  {
    return nullptr;
  }
};
TfStaticData<UsdToCycles> sUsdToCyles;

/* Socket name for comparison, ignoring case, spaces, underscores and dots. Houdini parameter names
 * can't contain dots, so e.g. "tex_mapping.scale" becomes "tex_mapping_scale". */
static std::string NormalizeName(const std::string &name)
{
  std::string result;
  for (char c : name) {
    if (c != '_' && c != ' ' && c != '.') {
      result += std::tolower(static_cast<unsigned char>(c));
    }
  }
  if (result == "vectorin" || result == "vectorout") {
    return "vector";
  }
  return result;
}

/* Find a socket by either its identifier (e.g. "emission", as used by the Houdini shader nodes)
 * or its UI name (e.g. "Emission", as exported by Blender). Identifiers take precedence, as UI
 * names are ambiguous: e.g. texture nodes have both a "scale" input and a "tex_mapping.scale"
 * input with UI name "Scale". */
static bool SocketNameMatches(const SocketType &socket,
                              const std::string &normName,
                              const bool use_ui_name)
{
  return NormalizeName(use_ui_name ? socket.ui_name.string() : socket.name.string()) == normName;
}

static const SocketType *FindSocketType(const NodeType *type, const std::string &name)
{
  const std::string normName = NormalizeName(name);
  for (const bool use_ui_name : {false, true}) {
    for (const SocketType &socket : type->inputs) {
      if (SocketNameMatches(socket, normName, use_ui_name)) {
        return &socket;
      }
    }
  }
  return nullptr;
}

static ShaderInput *FindInput(ShaderNode *node, const std::string &name)
{
  const std::string normName = NormalizeName(name);
  for (const bool use_ui_name : {false, true}) {
    for (ShaderInput *in : node->inputs) {
      if (SocketNameMatches(in->socket_type, normName, use_ui_name)) {
        return in;
      }
    }
  }
  return nullptr;
}

static ShaderOutput *FindOutput(ShaderNode *node, const std::string &name)
{
  const std::string normName = NormalizeName(name);
  for (const bool use_ui_name : {false, true}) {
    for (ShaderOutput *out : node->outputs) {
      if (SocketNameMatches(out->socket_type, normName, use_ui_name)) {
        return out;
      }
    }
  }
  return nullptr;
}

}  // namespace

/* Karma Material Properties (kma_material_properties): Houdini's Material Library LOP authors them
 * as "karma:<property>" inputs on the shaders of the terminals. Returns the Cycles material
 * settings of those that have one, used when the setting is not authored, and the fake caustics
 * properties of the surface shader in `fakeCaustics`; the others are ignored with a warning, once
 * per property. */
static std::map<std::string, VtValue> GetKarmaMaterialSettings(
    const SdfPath &id, const HdMaterialNetworkSchema &network, KarmaFakeCaustics &fakeCaustics)
{
  std::map<std::string, VtValue> settings;
  const HdMaterialNodeContainerSchema nodes = network.GetNodes();
  const HdMaterialConnectionContainerSchema terminals = network.GetTerminals();
  if (!nodes || !terminals) {
    return settings;
  }
  /* Once per material, property and kind of message: the stats count each material. */
  const auto warn = [&](const std::string &key, const TfToken &name, const char *reason) {
    MaterialWarning(string_printf("Material %s: Karma material property %s is ignored (%s)",
                                  id.GetText(),
                                  name.GetText(),
                                  reason),
                    "karma:" + id.GetString() + ":" + key);
  };
  /* The surface shader's properties win over the volume's and displacement's. */
  TfTokenVector order = terminals.GetNames();
  std::stable_partition(order.begin(), order.end(), [](const TfToken &terminal) {
    return terminal == HdMaterialTerminalTokens->surface;
  });
  for (const TfToken &terminal : order) {
    const HdTokenDataSourceHandle upstream = terminals.Get(terminal).GetUpstreamNodePath();
    const HdMaterialNodeParameterContainerSchema params =
        upstream ? nodes.Get(upstream->GetTypedValue(0.0f)).GetParameters() :
                   HdMaterialNodeParameterContainerSchema(nullptr);
    if (!params) {
      continue;
    }
    for (const TfToken &name : params.GetNames()) {
      if (!name.GetString().starts_with("karma:")) {
        continue;
      }
      const HdSampledDataSourceHandle ds = params.Get(name).GetValue();
      const VtValue value = ds ? ds->GetValue(0.0f) : VtValue();
      const std::string property = name.GetString().substr(6);
      const bool fakeCausticsProperty = property == "causticsenable" ||
                                        property == "fakecausticsbsdfenable" ||
                                        property == "fakecausticscolor" ||
                                        property == "fakecausticsopacity" ||
                                        property == "fakecausticsfresneldarken";
      if (value.IsEmpty() && (property == "treat_as_lightsource" || property == "volumesteprate" ||
                              property == "dielectricpriority" || fakeCausticsProperty))
      {
        warn(property + ":connected", name, "a connection is not supported");
        continue;
      }
      if (fakeCausticsProperty) {
        if (terminal != HdMaterialTerminalTokens->surface) {
          continue;
        }
        if (property == "causticsenable" || property == "fakecausticsbsdfenable") {
          if (!value.CanCast<int>()) {
            warn(property + ":invalid", name, "not an integer");
            continue;
          }
          (property == "causticsenable" ? fakeCaustics.caustics : fakeCaustics.bsdf) =
              VtValue::Cast<int>(value).UncheckedGet<int>() != 0;
        }
        else if (property == "fakecausticsfresneldarken") {
          if (!value.CanCast<float>()) {
            warn(property + ":invalid", name, "not a number");
            continue;
          }
          fakeCaustics.fresnelDarken = VtValue::Cast<float>(value).UncheckedGet<float>();
        }
        else {
          std::optional<float3> &color = property == "fakecausticscolor" ?
                                             fakeCaustics.color :
                                             fakeCaustics.opacity;
          if (value.CanCast<GfVec3f>()) {
            const GfVec3f v = VtValue::Cast<GfVec3f>(value).UncheckedGet<GfVec3f>();
            color = make_float3(v[0], v[1], v[2]);
          }
          else if (value.CanCast<float>()) {
            color = make_float3(VtValue::Cast<float>(value).UncheckedGet<float>());
          }
          else {
            warn(property + ":invalid", name, "not a color");
            continue;
          }
        }
        continue;
      }
      if (property == "treat_as_lightsource") {
        /* Efficient Emission Sampling: No, Yes (as a light, both sides), Auto. */
        static const char *const methods[] = {"none", "front_back", "auto"};
        const int method = value.CanCast<int>() ? VtValue::Cast<int>(value).UncheckedGet<int>() :
                                                  -1;
        if (method >= 0 && method <= 2) {
          settings.emplace("emission_sampling_method", VtValue(std::string(methods[method])));
        }
        else {
          warn(property + ":invalid", name, "not an integer 0 (No), 1 (Yes) or 2 (Auto)");
        }
        continue;
      }
      if (property == "volumesteprate") {
        /* Karma samples `rate` times per voxel, Cycles steps `rate` voxels. */
        const float rate = value.CanCast<float>() ?
                               VtValue::Cast<float>(value).UncheckedGet<float>() :
                               0.0f;
        if (rate > 0.0f) {
          settings.emplace("volume_step_rate", VtValue(1.0f / rate));
        }
        else {
          warn(property + ":invalid", name, "not a number above 0");
        }
        continue;
      }
      if (property == "dielectricpriority") {
        if (value.CanCast<int>()) {
          settings.emplace(
              "volume_stack_priority",
              VtValue(KarmaDielectricPriority(VtValue::Cast<int>(value).UncheckedGet<int>())));
        }
        else {
          warn(property + ":invalid", name, "not an integer");
        }
        continue;
      }
      warn(property,
           name,
           property == "volumeuniform" ?
               "Cycles finds homogeneous volumes from the shader, it has no setting for them" :
               "no Cycles equivalent");
    }
  }
  return settings;
}

namespace {

/* The fake caustics values of a material as node inputs: constants, or links to the attributes
 * of per-object values. */
struct FakeCausticsInputs {
  Value bsdf = 1.0f; /* 1 tints with the BSDF, 0 not. */
  Value color = one_float3();
  Value opacity = one_float3();
  Value fresnelDarken = 0.0f;
};

/* The transmittance of a surface closure for shadow rays as fake caustics, per hit, as nodes. Fit
 * to Karma (rm41 M0 probes, notes/session52/f5_calib.py): the transmission color at each
 * interface times the transmission weight and Karma's Fresnel loss; white without
 * fakecausticsbsdfenable (weight and loss too); darkened by fakecausticsfresneldarken. */
class FakeCausticsTint {
 public:
  FakeCausticsTint(ShaderGraph *graph, const FakeCausticsInputs &fc) : graph(graph), fc(fc) {}

  /* A refractive lobe was found: only those graphs are rewritten. */
  bool refractive = false;

  /* nullptr when opaque for shadow rays (diffuse, glossy, emission, OSL scripts, ...). */
  ShaderOutput *Closure(ShaderOutput *closure)
  {
    if (!closure) {
      return nullptr;
    }
    ShaderNode *node = closure->parent;
    const ustring &type = node->type->name;
    if (type == "mix_closure") {
      ShaderOutput *a = Closure(node->input("Closure1")->link);
      ShaderOutput *b = Closure(node->input("Closure2")->link);
      return a || b ? Mix(Input(node, "Fac"), a, b) : nullptr;
    }
    if (type == "add_closure") {
      ShaderOutput *a = Closure(node->input("Closure1")->link);
      ShaderOutput *b = Closure(node->input("Closure2")->link);
      return a && b ? Math(NODE_VECTOR_MATH_MINIMUM,
                           Math(NODE_VECTOR_MATH_ADD, a, b),
                           Constant(one_float3())) :
                      (a ? a : b);
    }
    if (type == "transparent_bsdf") {
      return Input(node, "Color");
    }
    if (type == "glass_bsdf") {
      return Lobe(node, Input(node, "Color"), 1.0f, kSolidLoss, "IOR", "Normal");
    }
    if (type == "refraction_bsdf") {
      /* Without reflection: under a reflection layer (MaterialX dielectric_bsdf T), which lets
       * through 1 - F, as Lama's dielectric. */
      return Lobe(node, Input(node, "Color"), 1.0f, kSolidLoss - 1.0f, "IOR", "Normal");
    }
    if (type == "principled_bsdf") {
      /* Solid: sqrt(base color) per interface, see svm_node_closure_bsdf(). */
      PrincipledBsdfNode *principled = static_cast<PrincipledBsdfNode *>(node);
      ShaderOutput *lobe = nullptr;
      if (node->input("Transmission Weight")->link || principled->get_transmission_weight() > 0.0f)
      {
        const bool thin = principled->is_thin_wall();
        lobe = Lobe(node,
                    TransmissionColor(node),
                    thin ? 1.0f : 0.5f,
                    thin ? kThinLoss : kSolidLoss,
                    "IOR",
                    "Normal",
                    Weight(node, "Transmission Weight", "Metallic"));
      }
      return Opacity(node, "Alpha", lobe);
    }
    if (type == "open_pbr_bsdf") {
      /* With a transmission depth the interior volume tints. */
      ShaderOutput *lobe = nullptr;
      if (node->input("Transmission Weight")->link ||
          node->get_float(node->input("Transmission Weight")->socket_type) > 0.0f)
      {
        ShaderInput *depth = node->input("Transmission Depth");
        lobe = Lobe(node,
                    depth->link || node->get_float(depth->socket_type) > 0.0f ?
                        Constant(one_float3()) :
                        Input(node, "Transmission Color"),
                    1.0f,
                    node->get_int(node->input("Geometry Thin Walled")->socket_type) ? kThinLoss :
                                                                                     kSolidLoss,
                    "Specular IOR",
                    "Geometry Normal",
                    Weight(node, "Transmission Weight", "Base Metalness"));
      }
      return Opacity(node, "Geometry Opacity", lobe);
    }
    return nullptr;
  }

  ShaderOutput *Constant(const float3 value)
  {
    ColorNode *node = graph->create_node<ColorNode>();
    node->set_value(value);
    return node->output("Color");
  }

  /* The link of a value, else a node holding it. */
  ShaderOutput *Output(const Value &value)
  {
    return value.link ? value.link : Constant(value.value);
  }

  ShaderOutput *Math(const NodeVectorMathType type, ShaderOutput *a, ShaderOutput *b)
  {
    VectorMathNode *node = graph->create_node<VectorMathNode>();
    node->set_math_type(type);
    graph->connect(a, node->input("Vector1"));
    graph->connect(b, node->input("Vector2"));
    return node->output("Vector");
  }

 private:
  /* The link of a float or color input, else its value. */
  ShaderOutput *Input(ShaderNode *node, const char *name)
  {
    ShaderInput *input = node->input(name);
    if (input->link) {
      return input->link;
    }
    return Constant(input->type() == SocketType::FLOAT ?
                        make_float3(node->get_float(input->socket_type)) :
                        node->get_float3(input->socket_type));
  }

  /* mix(a, b, fac) like a Mix Shader, nullptr as black. */
  ShaderOutput *Mix(ShaderOutput *fac, ShaderOutput *a, ShaderOutput *b)
  {
    MixColorNode *mix = graph->create_node<MixColorNode>();
    graph->connect(fac, mix->input("Factor"));
    graph->connect(a ? a : Constant(zero_float3()), mix->input("A"));
    graph->connect(b ? b : Constant(zero_float3()), mix->input("B"));
    return mix->output("Result");
  }

  /* weight * (1 - metallic). */
  ShaderOutput *Weight(ShaderNode *node, const char *weight, const char *metallic)
  {
    return Math(
        NODE_VECTOR_MATH_MULTIPLY,
        Input(node, weight),
        Math(NODE_VECTOR_MATH_SUBTRACT, Constant(one_float3()), Input(node, metallic)));
  }

  /* (1 - opacity) + opacity * lobe, as the BSDF's own transparency; nullptr when opaque. */
  ShaderOutput *Opacity(ShaderNode *node, const char *opacity, ShaderOutput *lobe)
  {
    ShaderInput *input = node->input(opacity);
    if (!lobe && !input->link && node->get_float(input->socket_type) >= 1.0f) {
      return nullptr;
    }
    return Mix(Input(node, opacity), Constant(one_float3()), lobe);
  }

  /* Karma's loss per interface, a power of 1 - F (F the Fresnel reflectance at the hit), fit to
   * M0 P1 / P10: a sphere at IOR 1.5 lets through 0.884 = 0.96^3 solid and 0.849 = 0.96^4 with
   * a thin wall, for every node type. */
  static constexpr float kSolidLoss = 1.5f;
  static constexpr float kThinLoss = 2.0f;

  /* The Principled BSDF's transmission color. MaterialX standard_surface and OpenPBR mix it into
   * the base color by the transmission weight (materialx.cpp BaseColor()): Karma weights the
   * transmission color alone, so take it from that mix. */
  ShaderOutput *TransmissionColor(ShaderNode *node)
  {
    ShaderInput *weight = node->input("Transmission Weight");
    ShaderOutput *base = node->input("Base Color")->link;
    /* The mix's vector result reaches the color input through a vector to color convert node. */
    if (base && base->parent->special_type == SHADER_SPECIAL_TYPE_AUTOCONVERT) {
      base = base->parent->inputs[0]->link;
    }
    if (base && base->parent->type->name == "mix_vector") {
      ShaderNode *mix = base->parent;
      ShaderInput *fac = mix->input("Factor");
      if (fac->link ? fac->link == weight->link :
                      !weight->link && mix->get_float(fac->socket_type) ==
                                           node->get_float(weight->socket_type))
      {
        return Input(mix, "B");
      }
    }
    return Input(node, "Base Color");
  }

  /* The link of a float input, else its value. */
  static Value Float(ShaderNode *node, const char *name)
  {
    ShaderInput *input = node->input(name);
    return input->link ? Value(input->link) : Value(node->get_float(input->socket_type));
  }

  /* A refractive lobe: its tint to the power `exponent` per interface, times `weight` and
   * (1 - F)^loss, all white without fakecausticsbsdfenable; then fakecausticsfresneldarken d as
   * Schlick's bias of cos(theta) by 1 - d: 1 at d 0, cos(theta) at 0.5, black at 1 (M0 P4). */
  ShaderOutput *Lobe(ShaderNode *node,
                     ShaderOutput *tint,
                     const float exponent,
                     const float loss,
                     const char *ior,
                     const char *normal,
                     ShaderOutput *weight = nullptr)
  {
    refractive = true;
    ShaderOutput *const normalLink = node->input(normal)->link;
    ShaderOutput *result = exponent == 1.0f ? tint :
                                              Math(NODE_VECTOR_MATH_POWER,
                                                   tint,
                                                   Constant(make_float3(exponent)));
    if (weight) {
      result = Math(NODE_VECTOR_MATH_MULTIPLY, result, weight);
    }
    if (loss > 0.0f) {
      /* Karma has no total internal reflection for shadow rays: F as entering on the way out
       * too. The Fresnel node inverts the IOR on back faces, so invert it there first. */
      GeometryNode *geometry = graph->create_node<GeometryNode>();
      FresnelNode *fresnel = graph->create_node<FresnelNode>();
      graph->connect(
          math(graph,
               NODE_MATH_POWER,
               Float(node, ior),
               math(graph, NODE_MATH_MULTIPLY_ADD, geometry->output("Backfacing"), -2.0f, 1.0f)),
          fresnel->input("IOR"));
      if (normalLink) {
        graph->connect(normalLink, fresnel->input("Normal"));
      }
      result = Math(
          NODE_VECTOR_MATH_MULTIPLY,
          result,
          math(graph,
               NODE_MATH_POWER,
               math(graph, NODE_MATH_SUBTRACT, 1.0f, fresnel->output("Fac")),
               loss));
    }
    if (fc.bsdf.link) {
      result = Mix(fc.bsdf.link, Constant(one_float3()), result);
    }
    else if (fc.bsdf.value.x == 0.0f) {
      result = Constant(one_float3());
    }
    if (fc.fresnelDarken.link || fc.fresnelDarken.value.x > 0.0f) {
      /* x (1 - d) / ((2d - 1)(1 - x) + 1 - d), x = cos(theta); the safe divide gives 0 at d 1. */
      LayerWeightNode *layer = graph->create_node<LayerWeightNode>();
      if (normalLink) {
        graph->connect(normalLink, layer->input("Normal"));
      }
      ShaderOutput *const facing = layer->output("Facing"); /* 1 - x */
      const Value &darken = fc.fresnelDarken;
      ShaderOutput *const keep = math(graph, NODE_MATH_SUBTRACT, 1.0f, darken);
      result = Math(
          NODE_VECTOR_MATH_MULTIPLY,
          result,
          math(graph,
               NODE_MATH_DIVIDE,
               math(graph,
                    NODE_MATH_MULTIPLY,
                    math(graph, NODE_MATH_SUBTRACT, 1.0f, facing),
                    keep),
               math(graph,
                    NODE_MATH_MULTIPLY_ADD,
                    math(graph, NODE_MATH_MULTIPLY_ADD, darken, 2.0f, -1.0f),
                    facing,
                    keep)));
    }
    return result;
  }

  ShaderGraph *graph;
  const FakeCausticsInputs &fc;
};

}  // namespace

/* Karma's fake caustics (rm41): shadow rays, and rays after a diffuse bounce, see a refractive
 * surface as a Transparent BSDF tinted 1 - opacity * (1 - color * T), with T its transmittance (FakeCausticsTint). The material's
 * values (`material`) win over the render settings' (`settings`). With the cycles:fake_caustics
 * mode Karma Properties Only (rm41 Q1, the default), only materials with a fake caustics property
 * authored on them or in the render settings, so scenes without any keep their look; with On,
 * every material, as in Karma. Not with real caustics (causticsenable 1). Opaque and plain
 * transparent surfaces keep their graph. The Transparent BSDF gives the shader transparent
 * shadows, unless the material sets use_transparent_shadow off.
 *
 * Per object (rm41 M3), Karma's karma:object:* primvars win over both, read as attributes while
 * an rprim authors one, and the object attribute KarmaFakeCaustics::objectAttribute turns fake
 * caustics on or off per object (also off on MNEE caustics casters, rm41 Q5). */
static void AddFakeCaustics(ShaderGraph *graph,
                            const HdCyclesSession::FakeCausticsSettings &settings,
                            const KarmaFakeCaustics &material)
{
  ShaderInput *const surface = graph->output()->input("Surface");
  const KarmaFakeCaustics fc = material.Over(settings.global);
  const bool active = settings.mode == 2 ||
                      (settings.mode == 1 &&
                       (material.Authored() || settings.global.Authored(false)));
  const bool caustics = fc.caustics.value_or(false);
  /* Off for objects without an object attribute: then without objects nothing gets them. */
  const bool off = !active || caustics;
  if (settings.mode == 0 || (off && !settings.objects) || !surface->link) {
    return;
  }
  const auto attribute = [&](const char *name, const float3 missing) {
    AttributeNode *node = graph->create_node<AttributeNode>();
    node->set_attribute(ustring(name));
    node->set_missing(missing);
    return node;
  };
  FakeCausticsInputs inputs;
  inputs.bsdf = fc.bsdf.value_or(true) ? 1.0f : 0.0f;
  inputs.color = fc.color.value_or(one_float3());
  inputs.opacity = fc.opacity.value_or(one_float3());
  inputs.fresnelDarken = fc.fresnelDarken.value_or(0.0f);
  if (settings.objects) {
    inputs.bsdf = attribute("karma:object:fakecausticsbsdfenable", inputs.bsdf.value)
                      ->output("Fac");
    inputs.color = attribute("karma:object:fakecausticscolor", inputs.color.value)
                       ->output("Color");
    inputs.opacity = attribute("karma:object:fakecausticsopacity", inputs.opacity.value)
                         ->output("Color");
    inputs.fresnelDarken = attribute("karma:object:fakecausticsfresneldarken",
                                     inputs.fresnelDarken.value)
                               ->output("Fac");
  }
  /* Nodes made for an opaque surface are unused, ShaderGraph::clean() removes them. */
  FakeCausticsTint tint(graph, inputs);
  ShaderOutput *const transmittance = tint.Closure(surface->link);
  if (!tint.refractive || !transmittance) {
    return;
  }
  ShaderOutput *const one = tint.Constant(one_float3());
  ShaderOutput *const shadow = tint.Math(
      NODE_VECTOR_MATH_SUBTRACT,
      one,
      tint.Math(NODE_VECTOR_MATH_MULTIPLY,
                tint.Output(inputs.opacity),
                tint.Math(NODE_VECTOR_MATH_SUBTRACT,
                          one,
                          tint.Math(NODE_VECTOR_MATH_MULTIPLY,
                                    tint.Output(inputs.color),
                                    transmittance))));
  /* Opacity or color above 1 must not make the shadow negative or brighter than no occluder. */
  TransparentBsdfNode *transparent = graph->create_node<TransparentBsdfNode>();
  ShaderOutput *const zero = tint.Constant(zero_float3());
  graph->connect(tint.Math(NODE_VECTOR_MATH_MINIMUM,
                           tint.Math(NODE_VECTOR_MATH_MAXIMUM, shadow, zero),
                           one),
                 transparent->input("Color"));
  /* Shadow rays and every ray after a diffuse bounce (rm41 Q2): those would add the path traced
   * caustic on top of the fake one, for every light. Camera, glossy and refracted paths before
   * any diffuse bounce still see the real BSDF. */
  LightPathNode *lightPath = graph->create_node<LightPathNode>();
  /* Per object: no fake caustics where the attribute is 1, the material's where it is -1. */
  ShaderOutput *const state = attribute(KarmaFakeCaustics::objectAttribute,
                                        make_float3(off ? 1.0f : 0.0f))
                                  ->output("Fac");
  ShaderOutput *const objectOff = math(
      graph,
      NODE_MATH_MAXIMUM,
      state,
      caustics ? Value(math(graph, NODE_MATH_LESS_THAN, state, 0.0f)) : Value(0.0f));
  MixClosureNode *mix = graph->create_node<MixClosureNode>();
  ShaderOutput *const closure = surface->link;
  graph->disconnect(surface);
  graph->connect(
      math(graph,
           NODE_MATH_MULTIPLY,
           math(graph,
                NODE_MATH_MAXIMUM,
                lightPath->output("Is Shadow Ray"),
                math(graph, NODE_MATH_GREATER_THAN, lightPath->output("Diffuse Depth"), 0.5f)),
           math(graph, NODE_MATH_SUBTRACT, 1.0f, objectOff)),
      mix->input("Fac"));
  graph->connect(closure, mix->input("Closure1"));
  graph->connect(transparent->output("BSDF"), mix->input("Closure2"));
  graph->connect(mix->output("Closure"), surface);
}

/* Outlines on every surface (rm40 M2): an Outline node expanded into the graph, its line in the
 * outline AOVs and, unless only for the AOVs, over the surface as emission of the line color. */
static void AddOutline(ShaderGraph *graph, const OutlineSettings &settings, const Scene *scene)
{
  ShaderInput *const surface = graph->output()->input("Surface");
  if (!settings.enable || !surface->link) {
    return; /* Volumes only: no surface to draw on. */
  }
  /* Karma's per-object outline properties (Render Geometry Settings), Karma's defaults without. */
  const auto object = [&](const char *name, const float missing) {
    AttributeNode *node = graph->create_node<AttributeNode>();
    node->set_attribute(ustring(std::string("karma:object:outline_") + name));
    node->set_missing(make_float3(missing));
    return node->output("Fac");
  };
  /* Karma's shader exports export_outline_color, _thickness and _id: AOV outputs of the material
   * with these names. A value linked to an export, or its constant. */
  const auto exported = [&](const char *name) -> OutputAOVNode * {
    for (ShaderNode *node : graph->nodes) {
      if (node->type == OutputAOVNode::get_node_type() &&
          static_cast<OutputAOVNode *>(node)->get_name() == name)
      {
        return static_cast<OutputAOVNode *>(node);
      }
    }
    return nullptr;
  };
  const auto exportedValue = [](OutputAOVNode *aov, const char *input, const Value &constant) {
    if (!aov) {
      return constant;
    }
    ShaderInput *in = aov->input(input);
    return in->link ? Value(in->link) :
           in->type() == SocketType::FLOAT ? Value(aov->get_value()) :
                                             Value(aov->get_color());
  };
  const Value color = exportedValue(exported("export_outline_color"), "Color", settings.color);
  const Value thickness = exportedValue(exported("export_outline_thickness"), "Value", 1.0f);
  OutputAOVNode *const idExport = exported("export_outline_id");

  OutlineNode *outline = graph->create_node<OutlineNode>();
  outline->set_samples(settings.primarySamples);
  outline->set_stencils(settings.primaryStencils);
  outline->set_secondary_samples(settings.secondarySamples);
  outline->set_secondary_stencils(settings.secondaryStencils);
  outline->set_primary(settings.primary);
  outline->set_secondary(settings.secondary);
  outline->set_random(settings.random);
  outline->set_depth_blend(settings.depthBlend);
  /* Like Karma (s67 probes): an id export (a texture, a primvar) is read at the shading point and
   * at the stencil hits; a constant one is the same everywhere (no id lines). Karma does not read
   * a primvar export_outline_id without an export. */
  if (ShaderOutput *link = idExport ? idExport->input("Value")->link : nullptr) {
    graph->connect(link, outline->input("Id"));
  }
  ShaderOutput *radius = math(
      graph,
      NODE_MATH_MULTIPLY,
      math(graph, NODE_MATH_MULTIPLY, object("radius", 0.002f), settings.radius),
      thickness);
  graph->connect(radius, outline->input("Radius"));
  graph->connect(math(graph,
                      NODE_MATH_MULTIPLY,
                      object("depththreshold", 0.5f),
                      settings.depthThreshold),
                 outline->input("Depth Threshold"));
  graph->connect(object("creasethreshold", 0.1f), outline->input("Crease Threshold"));
  graph->connect(object("idthreshold", 0.001f), outline->input("Id Threshold"));

  /* The line types the object draws, the object's enable, then Karma's Fit and Intensity. */
  ShaderOutput *contour = math(
      graph, NODE_MATH_MULTIPLY, outline->output("Contour"), object("contour", 1.0f));
  ShaderOutput *crease = math(
      graph, NODE_MATH_MULTIPLY, outline->output("Crease"), object("crease", 1.0f));
  ShaderOutput *depth = math(
      graph, NODE_MATH_MULTIPLY, outline->output("Depth"), object("depth", 1.0f));
  ShaderOutput *line = math(graph,
                            NODE_MATH_MULTIPLY,
                            math(graph,
                                 NODE_MATH_MAXIMUM,
                                 contour,
                                 math(graph, NODE_MATH_MAXIMUM, crease, depth)),
                            object("enable", 1.0f));
  /* The object's Secondary: its lines in reflections and refractions (not on camera rays). */
  LightPathNode *lightPath = graph->create_node<LightPathNode>();
  line = math(graph,
              NODE_MATH_MULTIPLY,
              line,
              math(graph,
                   NODE_MATH_MAXIMUM,
                   object("secondary", 1.0f),
                   lightPath->output("Is Camera Ray")));
  line = math(graph,
              NODE_MATH_DIVIDE,
              math(graph, NODE_MATH_SUBTRACT, line, settings.fitMin),
              std::max(settings.fitMax - settings.fitMin, 1e-6f));
  static_cast<MathNode *>(line->parent)->set_use_clamp(true);
  /* Intensity above 1 makes lines more opaque, up to fully opaque. */
  line = math(graph, NODE_MATH_MULTIPLY, line, settings.intensity);
  static_cast<MathNode *>(line->parent)->set_use_clamp(true);

  const auto aov = [&](const char *name, ShaderOutput *value, const bool withColor) {
    OutputAOVNode *node = graph->create_node<OutputAOVNode>();
    node->set_name(ustring(name));
    graph->connect(value, node->input("Value"));
    if (withColor) {
      graph->connect(vector_math(graph, NODE_VECTOR_MATH_SCALE, color, 0.0f, 0.0f, value),
                     node->input("Color"));
    }
    else {
      graph->connect(value, node->input("Color"));
    }
  };
  aov("outline", line, true);
  if (settings.linesAovs) {
    aov("outline_contour", contour, false);
    aov("outline_crease", crease, false);
    aov("outline_depth", depth, false);
  }
  /* Karma's Debug: the outline data of the shading point, unless the material exports it. Like
   * Karma's (s67 probes): the id is the object's automatic id, a random value per object, and the
   * thickness is the outline radius. */
  if (settings.debug) {
    const std::pair<const char *, Value> data[] = {
        {"export_outline_id", graph->create_node<ObjectInfoNode>()->output("Random")},
        {"export_outline_thickness", radius},
        {"export_outline_color", color}};
    for (const auto &[name, value] : data) {
      if (ShaderNode *node = HdCyclesMaterial::AddKarmaAOV(graph, name)) {
        set_input(graph, node->input("Value"), value);
        set_input(graph, node->input("Color"), value);
      }
    }
  }

  if (settings.apply) {
    /* Karma composites the line color over the beauty: an emission of it, mixed by the line. */
    EmissionNode *emission = graph->create_node<EmissionNode>();
    set_input(graph, emission->input("Color"), color);
    emission->set_strength(1.0f);
    MixClosureNode *mix = graph->create_node<MixClosureNode>();
    ShaderOutput *const closure = surface->link;
    graph->disconnect(surface);
    graph->connect(line, mix->input("Fac"));
    graph->connect(closure, mix->input("Closure1"));
    graph->connect(emission->output("Emission"), mix->input("Closure2"));
    graph->connect(mix->output("Closure"), surface);
  }
  /* The graph's own Outline nodes were expanded when it was built. */
  expand_outline(graph, scene);
}

/* Settings like Blender's Material Properties > Settings, from "config:cycles:<socket>"
 * attributes of the material prim (Houdini's Cycles Material Builder authors them), else from
 * Karma Material Properties. Unset settings get the Cycles defaults, which are Blender's, except
 * that the displacement of non-Cycles networks (MaterialX, UsdPreviewSurface) displaces the
 * surface as in Karma (with bump mapping for details finer than the dicing). `karma` is from
 * GetKarmaMaterialSettings(). */
static void ApplyMaterialSettings(HdCyclesSession *session,
                                  Shader *shader,
                                  const SdfPath &id,
                                  const HdMaterialNetworkSchema &network,
                                  const std::map<std::string, VtValue> &karma,
                                  const bool cyclesNetwork)
{
  static const char *const settings[] = {"pass_id",
                                         "volume_stack_priority",
                                         "displacement_method",
                                         "emission_sampling_method",
                                         "use_transparent_shadow",
                                         "use_bump_map_correction",
                                         "use_cryptomatte_pass_through",
                                         "cryptomatte_name",
                                         "volume_sampling_method",
                                         "volume_interpolation_method",
                                         "volume_step_rate"};
  const HdSampledDataSourceContainerSchema config = network.GetConfig();
  for (const char *name : settings) {
    const SocketType *socket = shader->type->find_input(ustring(name));
    const HdSampledDataSourceHandle value = config ?
                                                config.Get(TfToken(string("cycles:") + name)) :
                                                nullptr;
    const auto karmaIt = karma.find(name);
    if (socket->name == "volume_stack_priority") {
      /* Dielectrics without a Karma priority take Karma's default, see ApplyObjectSettings(). */
      session->SetKarmaDielectricPriority(id, !value && karmaIt != karma.end());
    }
    if (value) {
      SetNodeValue(shader, *socket, value->GetValue(0.0f));
    }
    else if (karmaIt != karma.end()) {
      SetNodeValue(shader, *socket, karmaIt->second);
    }
    else if (!cyclesNetwork && socket->name == "displacement_method") {
      shader->set_displacement_method(DISPLACE_BOTH);
    }
    else {
      shader->set_default_value(*socket);
    }
  }
}

/* Instance and prim ID AOVs are provided for every network, to make picking work. They are
 * object attributes (HdCyclesGeometry::InitializeInstance). */
static void AddIdAOVs(ShaderGraph *graph)
{
  for (const TfToken &aov : {HdAovTokens->instanceId, HdAovTokens->primId}) {
    const ustring name(aov.GetString());

    OutputAOVNode *aovNode = graph->create_node<OutputAOVNode>();
    aovNode->set_name(name);

    AttributeNode *attributeNode = graph->create_node<AttributeNode>();
    attributeNode->set_attribute(name);

    graph->connect(attributeNode->output("Fac"), aovNode->input("Value"));
  }
}

ShaderNode *HdCyclesMaterial::AddKarmaAOV(ShaderGraph *graph, const string &name)
{
  /* Cycles adds the values of all AOV outputs of a name. */
  for (ShaderNode *node : graph->nodes) {
    if (node->type->name == "aov_output" &&
        static_cast<OutputAOVNode *>(node)->get_name() == name)
    {
      return nullptr;
    }
  }
  /* The render var of the AOV would show that pass (also with source type "raw", which the
   * Cycles render vars use for their passes), and the AOV output is removed. */
  if (HdCyclesSession::GetPassType(TfToken(name)) != PASS_NONE) {
    /* Once per name, not on every rebuild of every material. */
    static thread_mutex mutex;
    static std::set<string> warned;
    const std::lock_guard<thread_mutex> lock(mutex);
    if (warned.insert(name).second) {
      TF_WARN("AOV '%s' has the name of a Cycles or Hydra pass, which its render var shows",
              name.c_str());
    }
  }
  OutputAOVNode *aov = graph->create_node<OutputAOVNode>();
  aov->set_name(ustring(name));
  return aov;
}

namespace {

const char *const kGeometryAOVs[] = {
    "ray:hitNg",
    "ray:hitN_facing",
    "ray:hitNg_facing",
    "ray:hitN_facingratio",
    "ray:hitNg_facingratio",
    "ray:hitP_camera",
    "ray:hitN_camera",
    "ray:hitNg_camera",
    "ray:hitdist",
    "ray:direction",
    "ray:primid",
    "ray:element",
    "ray:hituv",
};

/* Karma's geometry value `name` of the primary hit, from the Geometry node. */
void AddGeometryAOV(ShaderGraph *graph, OutputAOVNode *aovNode, const string &name)
{
  /* The polygon (face) index plus one, which ID AOVs subtract (-1 for the background). Curves
   * and points have none: -1 like the background. Karma's ray:element is the same polygon
   * index, 0 for curves and the background (output driver). */
  if (name == "ray:primid" || name == "ray:element" || name == "ray:hituv") {
    graph->connect(HdCyclesMaterial::AddKarmaFaceValue(graph, name),
                   aovNode->input(name == "ray:hituv" ? "Color" : "Value"));
    return;
  }
  /* World distance from the camera ray's origin to the hit. */
  if (name == "ray:hitdist") {
    LightPathNode *lightPath = graph->create_node<LightPathNode>();
    graph->connect(lightPath->output("Ray Length"), aovNode->input("Value"));
    graph->connect(lightPath->output("Ray Length"), aovNode->input("Color"));
    return;
  }

  GeometryNode *geometry = graph->create_node<GeometryNode>();
  ShaderOutput *normal = geometry->output(name.find("Ng") != string::npos ? "True Normal" :
                                                                            "Normal");

  if (string_endswith(name, "_facingratio")) {
    VectorMathNode *dot = graph->create_node<VectorMathNode>();
    dot->set_math_type(NODE_VECTOR_MATH_DOT_PRODUCT);
    graph->connect(normal, dot->input("Vector1"));
    graph->connect(geometry->output("Incoming"), dot->input("Vector2"));
    MathNode *abs = graph->create_node<MathNode>();
    abs->set_math_type(NODE_MATH_ABSOLUTE);
    graph->connect(dot->output("Value"), abs->input("Value1"));
    graph->connect(abs->output("Value"), aovNode->input("Value"));
    graph->connect(abs->output("Value"), aovNode->input("Color"));
    return;
  }

  ShaderOutput *vector = normal;
  if (name == "ray:hitP_camera") {
    vector = geometry->output("Position");
  }
  else if (name == "ray:direction") {
    /* The camera ray's direction (world), Incoming points back along it. */
    VectorMathNode *negate = graph->create_node<VectorMathNode>();
    negate->set_math_type(NODE_VECTOR_MATH_SCALE);
    negate->set_scale(-1.0f);
    graph->connect(geometry->output("Incoming"), negate->input("Vector1"));
    vector = negate->output("Vector");
  }
  else if (!string_endswith(name, "_facing")) {
    /* Cycles flips the normals of back faces toward the ray, Karma's N and Ng are not flipped:
     * times 1 - 2 * backfacing. */
    MathNode *sign = graph->create_node<MathNode>();
    sign->set_math_type(NODE_MATH_MULTIPLY_ADD);
    sign->set_value2(-2.0f);
    sign->set_value3(1.0f);
    graph->connect(geometry->output("Backfacing"), sign->input("Value1"));
    VectorMathNode *scale = graph->create_node<VectorMathNode>();
    scale->set_math_type(NODE_VECTOR_MATH_SCALE);
    graph->connect(normal, scale->input("Vector1"));
    graph->connect(sign->output("Value"), scale->input("Scale"));
    vector = scale->output("Vector");
  }

  if (string_endswith(name, "_camera")) {
    VectorTransformNode *transform = graph->create_node<VectorTransformNode>();
    transform->set_transform_type(name == "ray:hitP_camera" ? NODE_VECTOR_TRANSFORM_TYPE_POINT :
                                                              NODE_VECTOR_TRANSFORM_TYPE_NORMAL);
    transform->set_convert_from(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_WORLD);
    transform->set_convert_to(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_CAMERA);
    graph->connect(vector, transform->input("Vector"));
    /* Cycles' camera looks down +Z, USD's (and Karma's camera space) down -Z. */
    VectorMathNode *flip = graph->create_node<VectorMathNode>();
    flip->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
    flip->set_vector2(make_float3(1.0f, 1.0f, -1.0f));
    graph->connect(transform->output("Vector"), flip->input("Vector1"));
    vector = flip->output("Vector");
  }

  graph->connect(vector, aovNode->input("Color"));
}

}  // namespace

ShaderOutput *HdCyclesMaterial::AddKarmaFaceValue(ShaderGraph *graph, const string &name)
{
  if (name != "ray:hituv") {
    AttributeNode *attribute = graph->create_node<AttributeNode>();
    attribute->set_attribute(ustring(kFaceIndexAttribute));
    return attribute->output("Fac");
  }
  /* Karma's face parameters: the corner attribute of meshes (mesh.cpp), (0, along the whole
   * curve) on curves. Each is 0 on the other geometry type, so their sum. Points get 0. */
  AttributeNode *attribute = graph->create_node<AttributeNode>();
  attribute->set_attribute(ustring(kHitUvAttribute));
  HairInfoNode *hairInfo = graph->create_node<HairInfoNode>();
  CombineXYZNode *curve = graph->create_node<CombineXYZNode>();
  graph->connect(hairInfo->output("Intercept"), curve->input("Y"));
  VectorMathNode *add = graph->create_node<VectorMathNode>();
  add->set_math_type(NODE_VECTOR_MATH_ADD);
  graph->connect(attribute->output("Vector"), add->input("Vector1"));
  graph->connect(curve->output("Vector"), add->input("Vector2"));
  return add->output("Vector");
}

bool HdCyclesMaterial::IsGeometryAOV(const string &sourceName)
{
  return std::find(std::begin(kGeometryAOVs), std::end(kGeometryAOVs), sourceName) !=
         std::end(kGeometryAOVs);
}

string HdCyclesMaterial::GetPrimvarPassName(const string &aovName)
{
  return "__primvar " + aovName;
}

/* Write primvars to AOVs, given as (AOV name, primvar name).
 * The primvar can also be a Karma geometry value (IsGeometryAOV), computed by shader nodes.
 * World graphs get none of those: background pixels would get the camera ray's values, Karma
 * writes 0 there. */
static void AddPrimvarAOVs(ShaderGraph *graph,
                           const std::vector<std::pair<string, string>> &aovs,
                           const bool world)
{
  for (const auto &[aovName, primvar] : aovs) {
    if (world && HdCyclesMaterial::IsGeometryAOV(primvar)) {
      continue;
    }
    OutputAOVNode *aovNode = graph->create_node<OutputAOVNode>();
    aovNode->set_name(ustring(HdCyclesMaterial::GetPrimvarPassName(aovName)));

    if (HdCyclesMaterial::IsGeometryAOV(primvar)) {
      AddGeometryAOV(graph, aovNode, primvar);
      continue;
    }

    AttributeNode *attributeNode = graph->create_node<AttributeNode>();
    attributeNode->set_attribute(ustring(primvar));

    graph->connect(attributeNode->output("Color"), aovNode->input("Color"));
    graph->connect(attributeNode->output("Fac"), aovNode->input("Value"));
  }
}

void HdCyclesMaterial::ResolveTextures(ShaderGraph *graph)
{
  /* Files inside USDZ packages and Houdini's .rat textures, as files OpenImageIO reads (before the
   * UDIM tiles are listed). */
  const auto resolve = [](auto *node) {
    const string filename = node->get_filename().string();
    node->set_filename(ustring(ResolveImageFile(filename)));
    ResolveAutoColorSpace(node, ImageFileSource(filename), node->get_filename().string());
  };
  for (ShaderNode *node : graph->nodes) {
    if (node->type == ImageTextureNode::get_node_type()) {
      resolve(static_cast<ImageTextureNode *>(node));
    }
    else if (node->type == EnvironmentTextureNode::get_node_type()) {
      resolve(static_cast<EnvironmentTextureNode *>(node));
    }
    else if (node->type == IESLightNode::get_node_type()) {
      IESLightNode *ies = static_cast<IESLightNode *>(node);
      ies->set_filename(ustring(ResolvePackagedFile(ies->get_filename().string())));
    }
  }
  for (ShaderNode *node : graph->nodes) {
    if (node->type != ImageTextureNode::get_node_type()) {
      continue;
    }
    ImageTextureNode *image = static_cast<ImageTextureNode *>(node);
    const string filename = image->get_filename().string();
    /* Mari's <UDIM> (1001, 1002, ...) or Mudbox's <UVTILE> (u1_v1, u2_v1, ...) tiles. */
    const bool uvtile = filename.find("<UVTILE>") != string::npos;
    const string token = uvtile ? "<UVTILE>" : "<UDIM>";
    const size_t udim = filename.find(token);
    if (udim == string::npos) {
      continue;
    }
    /* Windows file names are case insensitive. */
    auto fold = [](const string &name) {
#ifdef _WIN32
      return string_to_lower(name);
#else
      return name;
#endif
    };
    /* The prefix is empty for a file name that starts with the token. */
    const size_t slash = filename.find_last_of("/\\", udim);
    const size_t start = (slash == string::npos) ? 0 : slash + 1;
    const string prefix = fold(filename.substr(start, udim - start));
    const string suffix = fold(filename.substr(udim + token.size()));
    std::vector<string> files;
    OIIO::Filesystem::get_directory_entries(path_dirname(filename), files);

    array<int> tiles;
    for (const string &file : files) {
      const string name = fold(path_filename(file));
      if (uvtile) {
        /* u<U>_v<V>: tile 1001 + (U - 1) + 10 (V - 1), U in 1..10. */
        if (name.size() <= prefix.size() + suffix.size() || !string_startswith(name, prefix) ||
            !string_endswith(name, suffix))
        {
          continue;
        }
        const string middle = name.substr(prefix.size(),
                                          name.size() - prefix.size() - suffix.size());
        int u = 0;
        int v = 0;
        char end = 0;
        if (std::sscanf(middle.c_str(), "u%d_v%d%c", &u, &v, &end) == 2 && u >= 1 && u <= 10 &&
            v >= 1)
        {
          tiles.push_back_slow(1001 + (u - 1) + 10 * (v - 1));
        }
        continue;
      }
      if (name.size() != prefix.size() + 4 + suffix.size() || !string_startswith(name, prefix) ||
          !string_endswith(name, suffix))
      {
        continue;
      }
      const string number = name.substr(prefix.size(), 4);
      if (std::all_of(number.begin(), number.end(), [](char c) { return c >= '0' && c <= '9'; }) &&
          number >= "1001")
      {
        tiles.push_back_slow(std::stoi(number));
      }
    }
    /* Keep the tiles a native network authored when none are found. */
    if (!tiles.empty()) {
      std::sort(tiles.begin(), tiles.end());
      image->set_tiles(tiles);
    }
  }
}

/* AOV outputs with only a value write it as a gray color too, for render vars with more than one
 * channel. */
static void FillAovColors(ShaderGraph *graph)
{
  /* connect() can add a conversion node. */
  const vector<ShaderNode *> nodes(graph->nodes.begin(), graph->nodes.end());
  for (ShaderNode *node : nodes) {
    if (node->type != OutputAOVNode::get_node_type()) {
      continue;
    }
    OutputAOVNode *aov = static_cast<OutputAOVNode *>(node);
    ShaderInput *color = aov->input("Color");
    if (color->link || !is_zero(aov->get_color())) {
      continue;
    }
    aov->set_color(make_float3(aov->get_value()));
    if (ShaderOutput *value = aov->input("Value")->link) {
      graph->connect(value, color);
    }
  }
}

void HdCyclesMaterial::FinishGraph(ShaderGraph *graph,
                                   const HdCyclesSession &session,
                                   const GraphRole role,
                                   const KarmaFakeCaustics &fakeCaustics)
{
  ResolveTextures(graph);
  FillAovColors(graph);
  AddIdAOVs(graph);
  AddPrimvarAOVs(graph, session.GetPrimvarAovs(), role == GraphRole::WORLD);
  if (role == GraphRole::WORLD) {
    return;
  }
  /* Before the outline, which goes over the surface and hides its refractive closures. */
  AddFakeCaustics(graph, session.GetFakeCaustics(), fakeCaustics);
  if (role == GraphRole::SURFACE) {
    /* After the fake caustics, which read the color of the glass from the inputs decals change. */
    const HdCyclesDecals decals = session.GetDecals();
    if (!decals.empty() && session.GetMaterialOverride() != "clay") {
      AddDecals(graph, decals);
      ResolveTextures(graph);
    }
    AddOutline(graph, session.GetOutlines(), session.session->scene.get());
  }
}

HdCyclesMaterial::HdCyclesMaterial(const SdfPath &sprimId) : HdMaterial(sprimId) {}

HdCyclesMaterial::~HdCyclesMaterial() = default;

HdDirtyBits HdCyclesMaterial::GetInitialDirtyBitsMask() const
{
  return DirtyBits::DirtyResource | DirtyBits::DirtyParams;
}

/* Cycles' sky and environment textures have their pole on +Z and their center on +X, USD dome
 * lights on their +Y and +Z, like the dome light textures (light.cpp): look up light space
 * (x, y, z) as (z, x, y), in the texture mapping, so that Cycles still samples the sun of a sky
 * texture directly (LightManager::device_update_background).
 * Texture Mapping parameters set on such a node apply after this, in the texture's space (like
 * Blender): the rotation then goes into a Mapping node before the node instead. */
static float3 EulerAngles(const Transform &r)
{
  /* Euler angles of transform_euler() (Z * Y * X) and the Mapping node. */
  return make_float3(
      atan2f(r.z.y, r.z.z), asinf(clamp(-r.z.x, -1.0f, 1.0f)), atan2f(r.y.x, r.x.x));
}

static void OrientWorldTextures(ShaderGraph *graph, const Transform &lightRotation)
{
  const Transform swap = make_transform(0, 0, 1, 0, 1, 0, 0, 0, 0, 1, 0, 0);
  /* swap * inverse(light) = r * swap. */
  const Transform r = swap * transform_inverse(lightRotation) * transform_inverse(swap);
  const float3 euler = EulerAngles(r);
  const vector<ShaderNode *> nodes(graph->nodes.begin(), graph->nodes.end());
  for (ShaderNode *node : nodes) {
    if (node->type != SkyTextureNode::get_node_type() &&
        node->type != EnvironmentTextureNode::get_node_type())
    {
      continue;
    }
    TextureMapping &mapping = static_cast<TextureNode *>(node)->tex_mapping;
    if (!mapping.skip()) {
      /* The node's default vector (sky: Generated, environment: Position, both the direction in
       * the world) through the rotation. Sky sun sampling then falls back to the map. */
      ShaderInput *vectorIn = node->input("Vector");
      ShaderOutput *source = vectorIn->link;
      if (source) {
        graph->disconnect(vectorIn);
      }
      else if (vectorIn->flags() & SocketType::LINK_POSITION) {
        source = graph->create_node<GeometryNode>()->output("Position");
      }
      else {
        source = graph->create_node<TextureCoordinateNode>()->output("Generated");
      }
      MappingNode *orient = graph->create_node<MappingNode>();
      orient->set_mapping_type(NODE_MAPPING_TYPE_VECTOR);
      orient->set_rotation(EulerAngles(r * swap));
      graph->connect(source, orient->input("Vector"));
      graph->connect(orient->output("Vector"), vectorIn);
      continue;
    }
    mapping.type = TextureMapping::VECTOR;
    mapping.translation = zero_float3();
    mapping.rotation = euler;
    mapping.scale = one_float3();
    mapping.x_mapping = TextureMapping::Z;
    mapping.y_mapping = TextureMapping::X;
    mapping.z_mapping = TextureMapping::Y;
    mapping.use_minmax = false;
  }
}

void HdCyclesMaterial::Sync(HdSceneDelegate *sceneDelegate,
                            HdRenderParam *renderParam,
                            HdDirtyBits *dirtyBits)
{
  if (*dirtyBits == DirtyBits::Clean) {
    return;
  }

  const bool dirtyParams = (*dirtyBits & DirtyBits::DirtyParams);
  const bool dirtyResource = (*dirtyBits & DirtyBits::DirtyResource);

  const SdfPath &id = GetId();
  HdCyclesSession *const session = static_cast<HdCyclesSession *>(renderParam);

  if (dirtyResource || dirtyParams) {
    /* Prefer cycles network if it exists, then MaterialX, otherwise use universal network. */
    const auto getNetwork = [&id](const HdMaterialSchema &matSchema) {
      HdMaterialNetworkSchema network = matSchema.GetMaterialNetwork(CyclesMaterialTokens->cycles);
      /* The USD Cycles Material Builder authors its displacement on the universal terminal
       * (outputs:displacement), which UsdImaging lists in the universal network only: the Cycles
       * network's own terminals and nodes over the universal ones. */
      if (network) {
        if (const HdMaterialNetworkSchema universal = matSchema.GetMaterialNetwork()) {
          network = HdMaterialNetworkSchema(
              HdOverlayContainerDataSource::New(network.GetContainer(), universal.GetContainer()));
        }
      }
#ifdef WITH_HYDRA_MATERIALX
      for (const TfToken &context : MaterialXRenderContexts()) {
        if (!network) {
          network = matSchema.GetMaterialNetwork(context);
        }
      }
#endif
      /* Houdini's Principled and Classic Shader VOPs: their VEX shader instead of the
       * UsdPreviewSurface Houdini authors for them (UsdToCyclesVexPrincipled, -Classic). */
      if (!network) {
        const HdMaterialNetworkSchema vex = matSchema.GetMaterialNetwork(
            CyclesMaterialTokens->vex);
        const HdMaterialConnectionSchema surface = vex.GetTerminals().Get(
            HdMaterialTerminalTokens->surface);
        const std::string asset = surface.GetUpstreamNodePath() ?
                                      GetVexSourceAsset(
                                          vex.GetNodes()
                                              .Get(surface.GetUpstreamNodePath()->GetTypedValue(
                                                  0.0f))
                                              .GetNodeTypeInfo()) :
                                      std::string();
        if (IsVexPrincipledShader(asset) || IsVexClassicShader(asset)) {
          network = vex;
        }
      }
      if (!network) {
        network = matSchema.GetMaterialNetwork();
      }
      return SceneLinearColors(network, id);
    };

    const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);
    HdMaterialSchema matSchema = HdMaterialSchema::GetFromParent(prim.dataSource);
    HdMaterialNetworkSchema network = getNetwork(matSchema);

    /* The viewport does not wait for the session thread's scene update (a light tree can take
     * most of a second) to edit an existing material: like Blender's viewport sync, which skips
     * while the scene is locked, it asks for this material's sync again (SendResync, after this
     * sync) and leaves the dirty bits. Batch renders and the first sync (geometry binds _shader)
     * wait, and so does an edit deferred for 2 s already (no endless retries). */
    const bool tryLock = _shader && session->CanDeferSync(_deferredSince);
    const SceneLock lock(renderParam, tryLock);
    if (!lock.OwnsLock()) {
      if (_deferredSince == 0.0) {
        _deferredSince = time_dt();
      }
      session->RequestMaterialResync(id.GetString());
      return;
    }
    _deferredSince = 0.0;

    /* MaterialWarning() lists the warnings of this sync in the session's render stats, instead
     * of those of the previous sync. */
    session->ClearMaterialWarnings(id.GetString());
    const MaterialWarningScope warningScope(session, id);

    /* HD_CYCLES_TIMING_MATERIALS: print the translation time of each material sync. */
    static const bool printTiming = TfGetenvBool("HD_CYCLES_TIMING_MATERIALS", false);
    TfStopwatch timer;
    TfStopwatch graphTimer;
    timer.Start();

    const auto buildGraph = [&](const SdfPath &path,
                                const HdMaterialNetworkSchema &pathNetwork,
                                const HdContainerDataSourceHandle &primDs) {
      unique_ptr<ShaderGraph> graph;
      if (!pathNetwork) {
        TF_WARN("Could not get a material network for %s.", path.GetText());
        return graph;
      }
#ifdef WITH_HYDRA_MATERIALX
      if (IsMaterialXNetwork(pathNetwork)) {
        /* The node map is only for native networks. */
        _nodes.clear();
        graph = BuildMaterialXShaderGraph(path, pathNetwork, primDs);
      }
      else
#endif
      {
        graph = BuildShaderGraph(path, pathNetwork, primDs, lock.scene);
      }
      if (!graph) {
        TF_WARN("Could not build a shader graph for %s.", path.GetText());
      }
      return graph;
    };
    graphTimer.Start();
    unique_ptr<ShaderGraph> graph = buildGraph(id, network, prim.dataSource);
    graphTimer.Stop();

    if (!graph) {
      /* Default shader if translation failed, so something is visible. */
      graph = make_unique<ShaderGraph>();
      PrincipledBsdfNode *bsdf = graph->create_node<PrincipledBsdfNode>();
      graph->connect(bsdf->output("BSDF"), graph->output()->input("Surface"));
    }

    /* Not that of an override material, which replaces matSchema below. */
    const bool hasCyclesNetwork = bool(matSchema.GetMaterialNetwork(CyclesMaterialTokens->cycles));

    const auto worlds = session->GetWorldsOf(id.GetString());
    const HdCyclesSession::WorldMaterial *const world = worlds.empty() ? nullptr :
                                                                         &worlds[0].second;
    const Transform *const worldRotation = world ? &world->rotation : nullptr;
    const auto adjustWorld = [&](ShaderGraph *worldGraph,
                                 const HdCyclesSession::WorldMaterial &dome) {
      OrientWorldTextures(worldGraph, dome.rotation);
      HdCyclesSession::AdjustWorld(worldGraph, dome.strength, dome.saturation);
      session->ExpandDomeTextures(worldGraph, dome);
    };

    /* The cycles:material_override render setting: surfaces render as clay or as another
     * material, like Blender's View Layer Material Override. World and light materials and
     * materials without a surface (volumes) keep theirs. */
    const std::string materialOverride = session->GetMaterialOverride();
    if (materialOverride == id.GetString()) {
      /* The other materials build this graph: rebuild them when it changed (a sync without a
       * change, e.g. of an unchanged time sample, rebuilds none), not in the sync of the resync
       * this requests, which would request another one. */
      const size_t hash = HdDataSourceHash(matSchema.GetContainer(), 0.0f, 0.0f);
      const bool syncingMaterials = session->resync.SyncingMaterials();
      if (hash != _overrideHash && !syncingMaterials) {
        session->RequestResync(true, false);
      }
      /* Prims without a material too (in the resync after an override change, which reset the
       * default surface). Its own graph: a graph belongs to one shader. */
      if (hash != _overrideHash || syncingMaterials) {
        unique_ptr<ShaderGraph> defaultGraph = buildGraph(id, network, prim.dataSource);
        KarmaFakeCaustics fakeCaustics;
        if (defaultGraph) {
          GetKarmaMaterialSettings(id, network, fakeCaustics);
        }
        session->UpdateDefaultSurface(std::move(defaultGraph), fakeCaustics);
      }
      _overrideHash = hash;
    }
    ShaderInput *const surface = graph->output()->input("Surface");
    if (!materialOverride.empty() && materialOverride != id.GetString() && !worldRotation &&
        surface->link && !session->IsLightMaterial(id.GetString()))
    {
      if (materialOverride == "clay") {
        /* Only the surface: displacement and volumes keep the shapes of the beauty render. */
        graph->disconnect(surface);
        graph->connect(graph->create_node<DiffuseBsdfNode>()->output("BSDF"), surface);
      }
      else if (SdfPath::IsValidPathString(materialOverride)) {
        const SdfPath overrideId(materialOverride);
        const HdSceneIndexPrim overridePrim = GetPrim(sceneDelegate, overrideId);
        if (overridePrim.primType == HdPrimTypeTokens->material ||
            overridePrim.primType == HdCyclesPrimTypeTokens->material)
        {
          const HdMaterialSchema overrideSchema = HdMaterialSchema::GetFromParent(
              overridePrim.dataSource);
          const HdMaterialNetworkSchema overrideNetwork = getNetwork(overrideSchema);
          if (unique_ptr<ShaderGraph> overrideGraph = buildGraph(
                  overrideId, overrideNetwork, overridePrim.dataSource))
          {
            graph = std::move(overrideGraph);
            matSchema = overrideSchema;
            network = overrideNetwork;
          }
        }
      }
    }

    if (worldRotation) {
      adjustWorld(graph.get(), *world);
      session->RemoveWorldSource(worlds[0].first);
    }
    /* The other dome lights with this world material turn and scale it on their own. Not the
     * hidden ones, which come last: showing one syncs the material again (SetWorldMaterial). */
    for (size_t i = 1; i < worlds.size() && worlds[i].second.visible; ++i) {
      if (unique_ptr<ShaderGraph> domeGraph = buildGraph(id, network, prim.dataSource)) {
        ResolveTextures(domeGraph.get());
        adjustWorld(domeGraph.get(), worlds[i].second);
        session->SetWorldSource(worlds[i].first, *domeGraph);
      }
    }
    KarmaFakeCaustics fakeCaustics;
    const std::map<std::string, VtValue> karma = GetKarmaMaterialSettings(
        id, network, fakeCaustics);
    FinishGraph(graph.get(),
                *session,
                worldRotation                            ? GraphRole::WORLD :
                session->IsLightMaterial(id.GetString()) ? GraphRole::SURFACE_WITHOUT_OUTLINE :
                                                           GraphRole::SURFACE,
                fakeCaustics);

    const bool existed = _shader != nullptr;
    if (!_shader) {
      _shader = lock.scene->create_node<Shader>();
      // Cryptomatte material name
      _shader->name = id.GetString();
      /* A dome light may use the material as world since before it existed. */
      if (worldRotation) {
        static_cast<HdCyclesSession *>(renderParam)->lightsChanged = true;
      }
    }
    session->materialUsers.MaterialSynced(id, hasCyclesNetwork);
    session->decalsTranslated = true;

    const AttributeRequestSet attributes = _shader->attributes;
    /* What makes a static BVH (final renders) skip applying the transform of the geometry. */
    const auto staticBvhInputs = [](const Shader *shader) {
      ShaderGraph *graph = shader->graph.get();
      if (!graph) {
        return std::pair(false, false);
      }
      const bool displacement = shader->get_displacement_method() != DISPLACE_BUMP &&
                                graph->output()->input("Displacement")->link != nullptr;
      bool bssrdf = false;
      for (ShaderNode *node : graph->nodes) {
        bssrdf |= node->has_surface_bssrdf();
      }
      return std::pair(displacement, bssrdf);
    };
    const auto oldStaticBvhInputs = staticBvhInputs(_shader);
    /* Prototypes with a volume are not instance arrays (HdCyclesGeometry::Sync). */
    const bool oldVolume = _shader->has_volume_connected;
    /* Before the graph: set_graph() hashes the displacement for the displacement method. */
    ApplyMaterialSettings(static_cast<HdCyclesSession *>(renderParam),
                          _shader,
                          id,
                          network,
                          karma,
                          bool(matSchema.GetMaterialNetwork(CyclesMaterialTokens->cycles)));
    if (worldRotation) {
      static_cast<HdCyclesSession *>(renderParam)->SetWorldSource(_shader, *graph);
    }
    _shader->set_graph(std::move(graph));
    _shader->tag_update(lock.scene);
    session->UpdateStencilShaders(_shader);

    if (printTiming) {
      timer.Stop();
      printf("hdCycles timing: material %s synced in %.3f ms (graph %.3f ms)\n",
             id.GetText(),
             timer.GetSeconds() * 1000.0,
             graphTimer.GetSeconds() * 1000.0);
    }

    /* Geometry only exports the primvars that shaders read when it is synced. With a static BVH,
     * geometry whose transform was applied is synced again when it gains or loses displacement or
     * SSS (HdCyclesGeometry::Sync), which no rprim dirty bit reports. A changed true displacement
     * starts again from the authored points and normals (HdCyclesMesh::Populate), like Blender
     * exports the mesh again: Cycles would evaluate it on the displaced points and normals. */
    const bool background =
        static_cast<HdCyclesSession *>(renderParam)->session->params.background;
    if (existed &&
        (_shader->attributes.modified(attributes) || _shader->need_update_displacement ||
         _shader->has_volume_connected != oldVolume ||
         (background && staticBvhInputs(_shader) != oldStaticBvhInputs)))
    {
      static_cast<HdCyclesSession *>(renderParam)->RequestResync(false, true);
    }
  }

  *dirtyBits = DirtyBits::Clean;
}

void HdCyclesMaterial::UpdateParameters(NodeDesc &nodeDesc,
                                        HdMaterialNodeParameterContainerSchema params,
                                        const SdfPath &nodePath)
{
  for (const TfToken &paramName : params.GetNames()) {
    auto valueDs = params.Get(paramName).GetValue();
    if (!valueDs) {
      continue;
    }
    if (paramName.GetString().starts_with("karma:")) {
      continue; /* Karma Material Properties, see GetKarmaMaterialSettings(). */
    }
    if (IsRaycastAttribute(nodeDesc.node, paramName)) {
      continue; /* Used to create the outputs. */
    }
    VtValue value = valueDs->GetValue(0.0f);

    /* See if the parameter name is in USDPreviewSurface terms, and needs to be converted .*/
    const UsdToCyclesMapping *inputMapping = nodeDesc.mapping;
    if (inputMapping && !inputMapping->isInputUsed(paramName, params)) {
      continue;
    }
    const std::string inputName = inputMapping ?
                                      inputMapping->parameterName(paramName, nullptr, &value) :
                                      paramName.GetString();

    /* Find the input to write the parameter value to. */
    const SocketType *input = FindSocketType(nodeDesc.node->type, inputName);

    if (!input) {
      if (inputMapping) {
        if (inputMapping->hasParameterMapping(paramName)) {
          MaterialWarning(
              string_printf("USD input '%s' on node '%s' maps to unavailable Cycles input '%s' "
                            "on '%s'",
                            paramName.GetText(),
                            nodePath.GetText(),
                            inputName.c_str(),
                            nodeDesc.node->name.c_str()));
        }
        else {
          MaterialWarning(string_printf("Unsupported USD input '%s' on node '%s' ('%s'); value "
                                        "ignored",
                                        paramName.GetText(),
                                        nodePath.GetText(),
                                        nodeDesc.node->name.c_str()));
        }
      }
      else {
        TF_WARN("Could not find parameter '%s' on node '%s' ('%s')",
                paramName.GetText(),
                nodePath.GetText(),
                nodeDesc.node->name.c_str());
      }
      continue;
    }

    SetNodeValue(nodeDesc.node, *input, value);

    /* UsdImaging passes UsdUVTexture's sourceColorSpace as the color space of the file
     * parameter, like the colorSpace metadata of asset inputs. Other parameters can have one too
     * (inherited, or empty), which is not the image's. An authored colorspace wins. */
    if (input->name == "filename" && !params.Get(TfToken("colorspace")).GetValue()) {
      const HdTokenDataSourceHandle colorSpaceDs = params.Get(paramName).GetColorSpace();
      const TfToken colorSpaceName = colorSpaceDs ? colorSpaceDs->GetTypedValue(0.0f) : TfToken();
      const SocketType *colorspace = nodeDesc.node->type->find_input(ustring("colorspace"));
      if (!colorSpaceName.IsEmpty() && colorspace) {
        nodeDesc.node->set(*colorspace, ustring(colorSpaceName.GetString()));
        input = colorspace;
      }
    }

    /* An empty color space (and UsdUVTexture's "auto") is automatic detection, not a color
     * space of that name. */
    if (input->type == SocketType::STRING && input->name == "colorspace") {
      nodeDesc.node->set(*input, UsdImageColorSpace(nodeDesc.node->get_string(*input).string()));
    }
  }
}

void HdCyclesMaterial::UpdateConnections(
    NodeDesc &nodeDesc,
    HdMaterialNodeSchema nodeSchema,
    const SdfPath &nodePath,
    ShaderGraph *shaderGraph,
    const std::function<bool(const TfToken &, const TfToken &, ShaderInput *)> &linkOther)
{
  HdMaterialConnectionVectorContainerSchema conns = nodeSchema.GetInputConnections();
  for (const TfToken &dstSocketName : conns.GetNames()) {
    HdMaterialConnectionVectorSchema connVec = conns.Get(dstSocketName);
    const size_t count = connVec.GetNumElements();
    if (count == 0) {
      continue;
    }

    /* The shader passed through an AOV Output node is resolved at the terminals. */
    if (IsAovPassThrough(nodeDesc.node, dstSocketName)) {
      continue;
    }

    /* Karma's AOVs (kma_aov): an input "aov:<name>" of the surface shader (a kma_hair) is
     * written to that AOV, as a color and as a value for the pass type. */
    ShaderNode *aov = nullptr;
    if (TfStringStartsWith(dstSocketName.GetString(), "aov:")) {
      aov = AddKarmaAOV(shaderGraph, dstSocketName.GetString().substr(4));
      if (!aov) {
        continue;
      }
    }
    /* The AOV output claims its name: remove it when its connection does not resolve, so that a
     * later writer of the name gets it. */
    const auto removeAov = [&]() {
      if (aov) {
        shaderGraph->nodes.erase(aov);
      }
    };

    const UsdToCyclesMapping *inputMapping = nodeDesc.mapping;
    /* UsdUVTexture's scale and bias link to the Vector Math node that scaleBias() puts after the
     * color: made here, before a finalize() moves the links of the output they link from. */
    ShaderInput *scaleBias = nullptr;
    if (inputMapping == sUsdToCyles->findUsd(CyclesMaterialTokens->UsdUVTexture) &&
        (dstSocketName == CyclesMaterialTokens->scale ||
         dstSocketName == CyclesMaterialTokens->bias))
    {
      if (!nodeDesc.scaleBias) {
        nodeDesc.scaleBias = shaderGraph->create_node<VectorMathNode>();
      }
      scaleBias = nodeDesc.scaleBias->input(
          dstSocketName == CyclesMaterialTokens->scale ? "Vector2" : "Vector3");
    }
    if (!aov && !scaleBias && inputMapping &&
        !inputMapping->isInputUsed(dstSocketName, nodeSchema.GetParameters()))
    {
      /* UsdTransform2d reads rotation, scale and translation as values only (finalize()),
       * UsdPreviewSurface its useSpecularWorkflow (isSpecularWorkflow()) and Karma Fur its
       * medulla and wetness inputs (medulla(), wetness()). */
      if (nodeDesc.node->type->name == "mapping" ||
          dstSocketName == CyclesMaterialTokens->useSpecularWorkflow ||
          TfStringStartsWith(dstSocketName.GetString(), "medulla_") ||
          TfStringStartsWith(dstSocketName.GetString(), "wetness"))
      {
        /* Once per node and input, not on every rebuild of the material. */
        MaterialWarning(
            string_printf("Connection to '%s.%s' is not supported: its authored value is used",
                          nodePath.GetText(),
                          dstSocketName.GetText()));
      }
      continue;
    }
    const std::string inputName = inputMapping ?
                                      inputMapping->parameterName(dstSocketName, nullptr) :
                                      dstSocketName.GetString();

    /* Find the input to connect to on the passed in node. */
    ShaderInput *input = aov       ? aov->input("Color") :
                         scaleBias ? scaleBias :
                                     FindInput(nodeDesc.node, inputName);

    if (!input) {
      if (inputMapping) {
        if (inputMapping->hasParameterMapping(dstSocketName)) {
          MaterialWarning(
              string_printf("USD input '%s' on node '%s' maps to unavailable Cycles input '%s' "
                            "on '%s'",
                            dstSocketName.GetText(),
                            nodePath.GetText(),
                            inputName.c_str(),
                            nodeDesc.node->name.c_str()));
        }
        else {
          MaterialWarning(string_printf("Unsupported USD input '%s' on node '%s' ('%s'); "
                                        "connection ignored",
                                        dstSocketName.GetText(),
                                        nodePath.GetText(),
                                        nodeDesc.node->name.c_str()));
        }
      }
      else {
        TF_WARN("Ignoring connection on '%s.%s', input '%s' was not found",
                nodePath.GetText(),
                dstSocketName.GetText(),
                inputName.c_str());
      }
      continue;
    }

    /* USD allows N connections per input (MaterialX <switch>, <combine>, struct
     * inputs etc). Cycles inputs are single-connection, and the right lowering
     * depends on the node type, so just take the first and warn. */
    if (count > 1) {
      MaterialWarning(string_printf("Ignoring multiple connections to '%s.%s'",
                                    nodePath.GetText(),
                                    dstSocketName.GetText()));
    }

    HdMaterialConnectionSchema connSchema = connVec.GetElement(0);
    const SdfPath upstreamNodePath =
        connSchema.GetUpstreamNodePath() ?
            MaterialNodeNameToSdfPath(connSchema.GetUpstreamNodePath()->GetTypedValue(0.0f)) :
            SdfPath();
    const TfToken upstreamOutputName = connSchema.GetUpstreamNodeOutputName() ?
                                           connSchema.GetUpstreamNodeOutputName()->GetTypedValue(
                                               0.0f) :
                                           TfToken();

    const auto srcNodeIt = _nodes.find(upstreamNodePath);
    if (srcNodeIt == _nodes.end() && connSchema.GetUpstreamNodePath() &&
        linkOther(
            connSchema.GetUpstreamNodePath()->GetTypedValue(0.0f), upstreamOutputName, input))
    {
      if (aov) {
        linkOther(connSchema.GetUpstreamNodePath()->GetTypedValue(0.0f),
                  upstreamOutputName,
                  aov->input("Value"));
      }
      continue;
    }
    if (srcNodeIt == _nodes.end()) {
      TF_WARN("Ignoring connection from '%s.%s' to '%s.%s', node '%s' was not found",
              upstreamNodePath.GetText(),
              upstreamOutputName.GetText(),
              nodePath.GetText(),
              dstSocketName.GetText(),
              upstreamNodePath.GetText());
      removeAov();
      continue;
    }

    const UsdToCyclesMapping *outputMapping = srcNodeIt->second.mapping;
    const std::string outputName = outputMapping ?
                                       outputMapping->parameterName(upstreamOutputName, input) :
                                       upstreamOutputName.GetString();

    ShaderOutput *output = FindOutput(srcNodeIt->second.node, outputName);
    if (outputMapping) {
      output = outputMapping->channel(shaderGraph, output, upstreamOutputName);
    }

    if (!output) {
      TF_WARN("Ignoring connection from '%s.%s' to '%s.%s', output '%s' was not found",
              upstreamNodePath.GetText(),
              upstreamOutputName.GetText(),
              nodePath.GetText(),
              dstSocketName.GetText(),
              outputName.c_str());
      removeAov();
      continue;
    }

    shaderGraph->connect(output, input);
    if (aov) {
      shaderGraph->connect(output, aov->input("Value"));
    }
  }
}

unique_ptr<ShaderGraph> HdCyclesMaterial::BuildShaderGraph(
    const SdfPath &materialId,
    HdMaterialNetworkSchema network,
    const HdContainerDataSourceHandle &primContainer,
    Scene *scene)
{
  _nodes.clear();

  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
  /* Register the delegate's node types for NodeType::find. */
  ParallaxOcclusionNode::get_node_type();
  OutlineNode::get_node_type();
  DomeTextureNode::get_node_type();
  MxNoiseNode::get_node_type();
  MxFlakeNode::get_node_type();
  MxHextileNode::get_node_type();

  HdMaterialNodeContainerSchema nodes = network.GetNodes();

  /* Iterate all the nodes first and build a complete but unconnected graph with parameters set. */
  std::unordered_map<SdfPath, TfToken, SdfPath::Hash> nodeNames;
  std::set<TfToken> materialXNodes;
  for (const TfToken &nodeName : nodes.GetNames()) {
    HdMaterialNodeSchema nodeSchema = nodes.Get(nodeName);
    const SdfPath nodePath = MaterialNodeNameToSdfPath(nodeName);
    nodeNames[nodePath] = nodeName;

    NodeDesc nodeDesc = {};
    HdMaterialNodeParameterContainerSchema params = nodeSchema.GetParameters();

    const auto nodeIt = _nodes.find(nodePath);
    /* Create new node only if it does not exist yet. */
    if (nodeIt != _nodes.end()) {
      nodeDesc = nodeIt->second;
    }
    else {
      /* E.g. cycles_principled_bsdf or UsdPreviewSurface. */
      const TfToken nodeTypeIdToken = nodeSchema.GetNodeIdentifier() ?
                                          nodeSchema.GetNodeIdentifier()->GetTypedValue(0.0f) :
                                          TfToken();
      const std::string &nodeTypeId = nodeTypeIdToken.GetString();
      /* MaterialX nodes in a network of other nodes (a kma_hair in a Karma Material Builder)
       * are translated where they are linked. */
#ifdef WITH_HYDRA_MATERIALX
      const bool isMaterialX = IsMaterialXNodeId(nodeTypeId);
#else
      const bool isMaterialX = nodeTypeId.starts_with("ND_");
#endif
      if (isMaterialX) {
        materialXNodes.insert(nodeName);
        continue;
      }

      ustring cyclesType(nodeTypeId);
      const bool isNativeNode = nodeTypeId.starts_with("cycles_") ||
                                nodeTypeId.starts_with("cycles:");
      if (isNativeNode) {
        /* Native Cycles note embedded in USDShade. */
        cyclesType = nodeTypeId.substr(strlen("cycles_"));
        nodeDesc.mapping = sUsdToCyles->findCycles(cyclesType);
      }
      else {
        /* Check if any remapping is needed (e.g. for USDPreviewSurface to Cycles nodes). */
        nodeDesc.mapping = sUsdToCyles->findUsd(nodeTypeIdToken);
        if (!nodeDesc.mapping) {
          nodeDesc.mapping = sUsdToCyles->findVex(
              GetVexSourceAsset(nodeSchema.GetNodeTypeInfo()));
        }
        if (nodeDesc.mapping) {
          cyclesType = nodeDesc.mapping->nodeType();
        }
      }

      if (isNativeNode && cyclesType == "script") {
        nodeDesc.node = CreateScriptNode(graph.get(), scene, params, nodePath);
        if (!nodeDesc.node) {
          continue;
        }
        /* The file is not a value of the shader, which may have a parameter of that name. */
        params = HdMaterialNodeParameterContainerSchema(HdOverlayContainerDataSource::New(
            HdRetainedContainerDataSource::New(kScriptFilepath, HdBlockDataSource::New()),
            params.GetContainer()));
        _nodes.emplace(nodePath, nodeDesc);
      }
      /* If it's a native Cycles' node-type, just do the lookup now. */
      else if (const NodeType *nodeType = NodeType::find(cyclesType)) {
        nodeDesc.node = graph->create_node(nodeType);
        AddRaycastAttributeOutputs(nodeDesc.node, params);
        if (nodeDesc.mapping) {
          nodeDesc.mapping->initialize(nodeDesc.node);
        }
        /* Image nodes start with scene linear, detect the color space unless one is set. */
        if (const SocketType *colorspace = nodeType->find_input(ustring("colorspace"))) {
          nodeDesc.node->set(*colorspace, u_colorspace_auto);
        }
        if (isNativeNode) {
          GetShaderNodeDefaults().Apply(nodeDesc.node, cyclesType.string());
        }
        _nodes.emplace(nodePath, nodeDesc);
      }
      else if (ShaderNode *oslNode = CreateSourceAssetNode(
                   graph.get(), scene, nodeSchema.GetNodeTypeInfo(), nodePath))
      {
        nodeDesc.node = oslNode;
        _nodes.emplace(nodePath, nodeDesc);
      }
      else if (const std::string vex = GetVexSourceAsset(nodeSchema.GetNodeTypeInfo());
               !vex.empty())
      {
        /* E.g. a VEX shader of another VOP. */
        MaterialWarning(string_printf("VEX shader '%s' (%s) is not supported and is ignored",
                                      nodePath.GetText(),
                                      vex.c_str()));
        continue;
      }
      else {
        TF_RUNTIME_ERROR("Could not create node '%s'", nodePath.GetText());
        continue;
      }
    }

    UpdateParameters(nodeDesc, params, nodePath);
  }

#ifdef WITH_HYDRA_MATERIALX
  std::shared_ptr<MaterialXLinkCache> materialXCache;
#endif
  const auto linkMaterialX =
      [&](const TfToken &upstreamNode, const TfToken &output, ShaderInput *input) {
#ifdef WITH_HYDRA_MATERIALX
        return materialXNodes.count(upstreamNode) && LinkMaterialXNode(graph.get(),
                                                                       materialId,
                                                                       network,
                                                                       primContainer,
                                                                       upstreamNode,
                                                                       output,
                                                                       input,
                                                                       materialXCache);
#else
        (void)upstreamNode, (void)output, (void)input, (void)primContainer, (void)materialId;
        return false;
#endif
      };

  /* Now that all nodes have been constructed, iterate the network again and build up any
   * connections between nodes. */
  for (const TfToken &nodeName : nodes.GetNames()) {
    const SdfPath nodePath = MaterialNodeNameToSdfPath(nodeName);

    const auto nodeIt = _nodes.find(nodePath);
    if (materialXNodes.count(nodeName)) {
      continue;
    }
    if (nodeIt == _nodes.end()) {
      TF_RUNTIME_ERROR("Could not find node '%s' to connect", nodePath.GetText());
      continue;
    }

    UpdateConnections(nodeIt->second, nodes.Get(nodeName), nodePath, graph.get(), linkMaterialX);
  }

  /* UsdPreviewSurface's displacement is a height along the normal, like MaterialX's displacement
   * (Midlevel 0, Scale 1). Returns no node when it is unauthored or 0. */
  auto previewSurfaceDisplacement = [&](HdMaterialNodeSchema surface) -> ShaderNode * {
    const TfToken &name = HdMaterialTerminalTokens->displacement;
    const float height = GetParameter(surface.GetParameters(), name, 0.0f);
    HdMaterialConnectionVectorSchema connVec = surface.GetInputConnections().Get(name);
    if (connVec.GetNumElements() == 0 && height == 0.0f) {
      return nullptr;
    }
    DisplacementNode *displacement = graph->create_node<DisplacementNode>();
    displacement->set_space(NODE_NORMAL_MAP_OBJECT);
    displacement->set_height(height);
    displacement->set_midlevel(0.0f);
    displacement->set_scale(1.0f);
    if (connVec.GetNumElements() > 0) {
      HdMaterialConnectionSchema conn = connVec.GetElement(0);
      const auto srcIt = _nodes.find(
          conn.GetUpstreamNodePath() ?
              MaterialNodeNameToSdfPath(conn.GetUpstreamNodePath()->GetTypedValue(0.0f)) :
              SdfPath());
      ShaderInput *input = displacement->input("Height");
      if (srcIt != _nodes.end()) {
        const TfToken output = conn.GetUpstreamNodeOutputName() ?
                                   conn.GetUpstreamNodeOutputName()->GetTypedValue(0.0f) :
                                   TfToken();
        const std::string outputName =
            srcIt->second.mapping ? srcIt->second.mapping->parameterName(output, input) :
                                    output.GetString();
        if (ShaderOutput *link = FindOutput(srcIt->second.node, outputName)) {
          if (srcIt->second.mapping) {
            link = srcIt->second.mapping->channel(graph.get(), link, output);
          }
          graph->connect(link, input);
        }
      }
    }
    return displacement;
  };

  const UsdToCyclesMapping *previewSurface = sUsdToCyles->findUsd(
      CyclesMaterialTokens->UsdPreviewSurface);
  /* Before scaleBias(), which applies UsdUVTexture's scale and bias to the linked outputs. A node
   * without a displacement terminal stays unlinked and the graph removes it. */
  std::unordered_map<SdfPath, ShaderNode *, SdfPath::Hash> previewDisplacements;
  for (const TfToken &nodeName : nodes.GetNames()) {
    const SdfPath nodePath = MaterialNodeNameToSdfPath(nodeName);
    const auto nodeIt = _nodes.find(nodePath);
    if (nodeIt != _nodes.end() && nodeIt->second.mapping == previewSurface) {
      previewDisplacements[nodePath] = previewSurfaceDisplacement(nodes.Get(nodeName));
    }
  }

  /* USD inputs that need more nodes than the one their node maps to. */
  const UsdToCyclesMapping *texture = sUsdToCyles->findUsd(CyclesMaterialTokens->UsdUVTexture);
  for (const TfToken &nodeName : nodes.GetNames()) {
    const auto nodeIt = _nodes.find(MaterialNodeNameToSdfPath(nodeName));
    if (nodeIt != _nodes.end() && nodeIt->second.mapping == texture) {
      static_cast<const UsdToCyclesTexture *>(texture)->scaleBias(
          graph.get(),
          nodeIt->second.node,
          nodes.Get(nodeName).GetParameters(),
          nodeIt->second.scaleBias);
    }
    if (nodeIt != _nodes.end() && nodeIt->second.mapping) {
      nodeIt->second.mapping->finalize(
          graph.get(), nodeIt->second.node, nodes.Get(nodeName).GetParameters());
    }
  }

  /* Finally connect the terminals to the graph output (Surface, Volume, Displacement). */
  HdMaterialConnectionContainerSchema terminals = network.GetTerminals();
  for (const TfToken &terminalName : terminals.GetNames()) {
    HdMaterialConnectionSchema termSchema = terminals.Get(terminalName);
    SdfPath upstreamNodePath = termSchema.GetUpstreamNodePath() ?
                                   MaterialNodeNameToSdfPath(
                                       termSchema.GetUpstreamNodePath()->GetTypedValue(0.0f)) :
                                   SdfPath();
    TfToken upstreamOutputName = termSchema.GetUpstreamNodeOutputName() ?
                                     termSchema.GetUpstreamNodeOutputName()->GetTypedValue(0.0f) :
                                     TfToken();

    /* Houdini only exports nodes linked to the material output, so its AOV Output node passes the
     * shader connected to its "shader" input through to its output. */
    for (auto aovIt = _nodes.find(upstreamNodePath);
         aovIt != _nodes.end() && IsAovPassThrough(aovIt->second.node, upstreamOutputName);
         aovIt = _nodes.find(upstreamNodePath))
    {
      HdMaterialConnectionVectorSchema connVec =
          nodes.Get(nodeNames[upstreamNodePath]).GetInputConnections().Get(kAovPassThroughInput);
      if (connVec.GetNumElements() == 0) {
        upstreamNodePath = SdfPath();
        break;
      }
      HdMaterialConnectionSchema connSchema = connVec.GetElement(0);
      upstreamNodePath = connSchema.GetUpstreamNodePath() ?
                             MaterialNodeNameToSdfPath(
                                 connSchema.GetUpstreamNodePath()->GetTypedValue(0.0f)) :
                             SdfPath();
      upstreamOutputName = connSchema.GetUpstreamNodeOutputName() ?
                               connSchema.GetUpstreamNodeOutputName()->GetTypedValue(0.0f) :
                               TfToken();
    }
    if (upstreamNodePath.IsEmpty()) {
      continue; /* Only an AOV Output node, nothing to shade with. */
    }

    /* A MaterialX terminal in a native network (the MaterialX displacement of a Karma Material
     * Builder with a Karma Hair surface). */
    const auto nameIt = nodeNames.find(upstreamNodePath);
    if (nameIt != nodeNames.end() && materialXNodes.count(nameIt->second)) {
      const char *graphInput =
          terminalName == HdMaterialTerminalTokens->surface ||
                  terminalName == CyclesMaterialTokens->cyclesSurface ?
              "Surface" :
          terminalName == HdMaterialTerminalTokens->displacement ||
                  terminalName == CyclesMaterialTokens->cyclesDisplacement ?
              "Displacement" :
          terminalName == HdMaterialTerminalTokens->volume ||
                  terminalName == CyclesMaterialTokens->cyclesVolume ?
              "Volume" :
              nullptr;
      if (!graphInput) {
        MaterialWarning(string_printf("Material %s: MaterialX node on the terminal '%s' is not "
                                      "supported",
                                      materialId.GetText(),
                                      terminalName.GetText()));
      }
      else if (!linkMaterialX(
                   nameIt->second, upstreamOutputName, graph->output()->input(graphInput)))
      {
        MaterialWarning(string_printf("Material %s: the MaterialX %s '%s' could not be translated",
                                      materialId.GetText(),
                                      terminalName.GetText(),
                                      nameIt->second.GetText()));
      }
      else if (string(graphInput) == "Displacement") {
        graph->world_space_displacement_bump = true;
      }
      continue;
    }

    const auto nodeIt = _nodes.find(upstreamNodePath);
    if (nodeIt == _nodes.end()) {
      /* A node of the network that could not be created was reported then. */
      if (nameIt == nodeNames.end()) {
        TF_RUNTIME_ERROR("Could not find terminal node '%s'", upstreamNodePath.GetText());
      }
      continue;
    }

    ShaderNode *node = nodeIt->second.node;

    const char *inputName = nullptr;
    const char *outputName = nullptr;
    if (terminalName == HdMaterialTerminalTokens->surface ||
        terminalName == CyclesMaterialTokens->cyclesSurface)
    {
      inputName = "Surface";
      /* Find default output name based on the node if none is provided. */
      if (node->type->name == "add_closure" || node->type->name == "mix_closure") {
        outputName = "Closure";
      }
      else if (node->type->name == "emission") {
        outputName = "Emission";
      }
      else if (node->special_type == SHADER_SPECIAL_TYPE_OSL) {
        /* Script node: its first closure output. */
        for (const ShaderOutput *out : node->outputs) {
          if (out->type() == SocketType::CLOSURE) {
            outputName = out->name().c_str();
            break;
          }
        }
      }
      else {
        outputName = "BSDF";
      }
    }
    else if (terminalName == HdMaterialTerminalTokens->displacement ||
             terminalName == CyclesMaterialTokens->cyclesDisplacement)
    {
      if (nodeIt->second.mapping == previewSurface) {
        node = previewDisplacements[upstreamNodePath];
        if (!node) {
          continue;
        }
      }
      else if (nodeIt->second.mapping == sUsdToCyles->vexDisplacement()) {
        /* finalize() replaced the node by the displacement it found, if any. */
        if (node->type->name == "displacement" && !node->input("Height")->link &&
            static_cast<DisplacementNode *>(node)->get_height() == 0.0f)
        {
          continue;
        }
      }
      else if (nodeIt->second.mapping) {
        /* Unsupported mapped USD inputs and connections are reported while
         * processing the node. */
        continue;
      }
      inputName = outputName = "Displacement";
    }
    else if (terminalName == HdMaterialTerminalTokens->volume ||
             terminalName == CyclesMaterialTokens->cyclesVolume)
    {
      inputName = outputName = "Volume";
    }
    else {
      /* Other terminals only pull nodes into the network, like an AOV Output node, which
       * writes its pass without being linked to the material output. */
      continue;
    }

    /* For native Cycles nodes we use the upstream output name as is, for
     * mapping from e.g. UsdPreviewSurface we need to use the default output
     * name that is known to exist. */
    if (!upstreamOutputName.IsEmpty() && nodeIt->second.mapping == nullptr) {
      outputName = upstreamOutputName.GetText();
    }

    /* Houdini's material builder authors every Cycles shader as surface terminal, also volume
     * shaders, which would leave volumes without a shader. */
    if (string(inputName) == "Surface" && string_iequals(outputName, "volume")) {
      inputName = "Volume";
    }

    ShaderInput *const input = inputName ? graph->output()->input(inputName) : nullptr;
    if (!input) {
      TF_WARN("Could not find terminal input '%s.%s'",
                       upstreamNodePath.GetText(),
                       inputName ? inputName : "<null>");
      continue;
    }

    ShaderOutput *const output = outputName ? FindOutput(node, outputName) : nullptr;
    if (!output) {
      TF_WARN("Could not find terminal output '%s.%s'",
                       upstreamNodePath.GetText(),
                       outputName ? outputName : "<null>");
      continue;
    }

    graph->connect(output, input);
    if (nodeIt->second.mapping && string(inputName) == "Displacement") {
      graph->world_space_displacement_bump = true;
    }
  }

  expand_parallax_occlusion(graph.get());
  expand_outline(graph.get(), scene);

  /* Return no graph if nothing got successfully linked due unsupported nodes,
   * avoids the surface becoming transparent then. */
  bool any_output_linked = false;
  for (ShaderInput *input : graph->output()->inputs) {
    any_output_linked |= input->link != nullptr;
  }
  if (!any_output_linked) {
    _nodes.clear();
    return nullptr;
  }

  return graph;
}

void HdCyclesMaterial::Finalize(HdRenderParam *renderParam)
{
  /* A deleted material's warnings leave the render stats. */
  static_cast<HdCyclesSession *>(renderParam)->ClearMaterialWarnings(GetId().GetString());
  if (!_shader) {
    return;
  }

  const SceneLock lock(renderParam);
  HdCyclesSession *const session = static_cast<HdCyclesSession *>(renderParam);
  const bool keep_nodes = session->keep_nodes;

  _nodes.clear();

  /* The world material of a dome light: UpdateScene() picks the light's own shader again. */
  session->ReleaseWorldShader(_shader);
  session->RemoveStencilShaders(_shader, keep_nodes);
  session->SetKarmaDielectricPriority(GetId(), false);
  session->materialUsers.MaterialRemoved(GetId());
  /* Materials rendered as this override material go back to their own. */
  if (session->GetMaterialOverride() == GetId().GetString()) {
    session->RequestResync(true, false);
    session->UpdateDefaultSurface();
  }

  if (!keep_nodes) {
    static_cast<HdCyclesSession *>(renderParam)->DeleteNode(_shader);
    /* Cycles keeps deleted shaders: without its name, world material lookups (by path) do not
     * find it, also not instead of a new material at the same path. */
    _shader->name = ustring();
  }
  _shader = nullptr;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
