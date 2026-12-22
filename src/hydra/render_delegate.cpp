/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/render_delegate.h"
#include "hydra/camera.h"
#include "hydra/curves.h"
#include "hydra/cylinder_light.h"
#include "hydra/field.h"
#ifdef WITH_HOUDINI_IMAGES
#  include "hydra/houdini_image.h"
#endif
#include "hydra/instancer.h"
#include "hydra/light.h"
#include "hydra/material.h"
#ifdef WITH_HYDRA_MATERIALX
#  include "hydra/materialx.h"
#endif
#include "hydra/mesh.h"
#include "hydra/node_util.h"
#include "hydra/pointcloud.h"
#include "hydra/render_buffer.h"
#include "hydra/render_pass.h"
#include "hydra/render_settings.h"
#include "hydra/session.h"
#include "hydra/si_observer.h"
#include "hydra/util.h"
#include "hydra/volume.h"
#include "integrator/denoiser.h"
#include "integrator/denoiser_dlss.h"
#include "scene/background.h"
#include "scene/camera.h"
#include "scene/film.h"
#include "scene/hair.h"
#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/osl.h"
#include "scene/pointcloud.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "util/hash.h"
#include "util/log.h"
#include "util/murmurhash.h"
#include "util/path.h"
#include "util/string.h"
#include "util/system.h"
#include "util/task.h"
#include "util/thread.h"
#include "util/time.h"
#include "util/version.h"
#include "util/windows.h"
#include "session/session.h"

#include <array>
#include <atomic>
#include <cctype>
#include <climits>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#ifdef _WIN32
#  include <psapi.h>
#else
#  include <cstdio>
#  include <sys/resource.h>
#  include <unistd.h>
#endif

#include <pxr/base/arch/stackTrace.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/vec2d.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec2i.h>
#include <pxr/base/gf/vec4d.h>
#include <pxr/base/js/json.h>
#include <pxr/base/tf/getenv.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/hd/materialBindingsSchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/volumeFieldBindingSchema.h>
#include <pxr/imaging/hd/xformSchema.h>
#include <pxr/imaging/hgi/tokens.h>
#include <pxr/usd/usdGeom/metrics.h>
#include <pxr/usdImaging/usdImaging/dataSourcePrim.h>
#include <pxr/usdImaging/usdImaging/stageSceneIndex.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

TF_DEFINE_PUBLIC_TOKENS(HdCyclesRenderSettingsTokens, HD_CYCLES_RENDER_SETTINGS_TOKENS);

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
    (cycles)
    (openvdbAsset)
    (houdiniFieldAsset)
    (reloadTextures)
    ((houdiniCopTextureChanged, "houdini:cop_texture_changed"))
    (delegateRenderProducts)
    (productName)
    (productType)
    (orderedVars)
    ((aovSettings, "aovDescriptor.aovSettings"))
    ((sourceColorspace, "source_colorspace"))
    ((outputColorspace, "output_colorspace"))
    (saveFrequency)
    (resume)
    ((deepSlots, "deep_slots"))
    ((deepZTolerance, "deep_z_tolerance"))
    ((deepExcludeHoldouts, "deep_exclude_holdouts"))
    ((deepWorldDepth, "deep_world_depth"))
    ((karmaDcmExcludeHoldouts, "karma:global:dcm_excludeholdouts"))
    (dcmzbias)
    (dcmofsize)
    ((viewportLightMix, "cycles:viewport_light_mix"))
    ((viewportLightMixWeights, "cycles:viewport_light_mix_weights"))
);
// clang-format on

#ifdef WITH_DLSS
/* Not in the public tokens: builds without DLSS have no Upscaler setting. */
TF_DEFINE_PRIVATE_TOKENS(_dlssTokens, ((denoisingUpscaler, "cycles:denoising_upscaler")));
#endif

namespace {

bool IsUpscalerSetting(const TfToken &key)
{
#ifdef WITH_DLSS
  return key == _dlssTokens->denoisingUpscaler;
#else
  (void)key;
  return false;
#endif
}

const TfTokenVector kSupportedRPrimTypes = {
    HdPrimTypeTokens->basisCurves,
    HdPrimTypeTokens->mesh,
    HdPrimTypeTokens->points,
    HdPrimTypeTokens->particleField,
#ifdef WITH_OPENVDB
    HdPrimTypeTokens->volume,
#endif
};

const TfTokenVector kSupportedSPrimTypes = {
    HdPrimTypeTokens->camera,
    /* Hydra syncs sprims in this order: lights before materials, so that a world material
     * knows its dome light (HdCyclesSession::SetWorldMaterial) on the first sync. */
    HdPrimTypeTokens->cylinderLight,
    HdPrimTypeTokens->diskLight,
    HdPrimTypeTokens->distantLight,
    HdPrimTypeTokens->domeLight,
    HdPrimTypeTokens->rectLight,
    HdPrimTypeTokens->sphereLight,
    HdPrimTypeTokens->material,
};

const TfTokenVector kSupportedBPrimTypes = {
    HdPrimTypeTokens->renderBuffer,
    HdPrimTypeTokens->renderSettings,
#ifdef WITH_OPENVDB
    _tokens->openvdbAsset,
#endif
#ifdef WITH_HOUDINI_VOLUMES
    _tokens->houdiniFieldAsset,
#endif
};

// Houdini sends menu values as tokens, while other clients may use strings
std::string GetStringSetting(const VtValue &value, const std::string &defaultValue)
{
  if (value.IsHolding<TfToken>()) {
    return value.UncheckedGet<TfToken>().GetString();
  }
  return VtValue::Cast<std::string>(value).GetWithDefault(defaultValue);
}

/* husk's delegateRenderProducts setting: the products it does not write itself, each a map of
 * the product's properties (productName with $F expanded, productType, orderedVars, then the
 * others). Logged at the Cycles debug log level.
 * shortcut: the layout is from Arnold's fixture (rm45 M0), not a husk dump; an array of
 * dictionaries is taken too. Drop that once a dump confirms the type. */
std::vector<HdAovSettingsMap> GetDelegateRenderProducts(const VtValue &value)
{
  std::vector<HdAovSettingsMap> products;
  if (value.IsHolding<VtArray<HdAovSettingsMap>>()) {
    const auto &array = value.UncheckedGet<VtArray<HdAovSettingsMap>>();
    products.assign(array.begin(), array.end());
  }
  else if (value.IsHolding<VtArray<VtDictionary>>()) {
    for (const VtDictionary &dict : value.UncheckedGet<VtArray<VtDictionary>>()) {
      HdAovSettingsMap &product = products.emplace_back();
      for (const auto &[key, item] : dict) {
        product[TfToken(key)] = item;
      }
    }
  }
  else if (!value.IsEmpty()) {
    LOG_WARNING << "delegateRenderProducts of unknown type " << value.GetTypeName();
  }
  for (size_t i = 0; i < products.size(); ++i) {
    for (const auto &[key, item] : products[i]) {
      LOG_DEBUG << "delegateRenderProducts[" << i << "] " << key << " (" << item.GetTypeName()
                << ") = " << TfStringify(item);
      if (item.IsHolding<VtArray<HdAovSettingsMap>>()) {
        const auto &vars = item.UncheckedGet<VtArray<HdAovSettingsMap>>();
        for (size_t v = 0; v < vars.size(); ++v) {
          for (const auto &[varKey, varItem] : vars[v]) {
            LOG_DEBUG << "delegateRenderProducts[" << i << "] " << key << "[" << v << "] "
                      << varKey << " (" << varItem.GetTypeName() << ") = " << TfStringify(varItem);
          }
        }
      }
    }
  }
  return products;
}

/* A product property as authored, else by its name without namespaces in any case. */
VtValue GetProductValue(const HdAovSettingsMap &product, const TfToken &key)
{
  const auto it = product.find(key);
  if (it != product.end()) {
    return it->second;
  }
  for (const auto &[name, value] : product) {
    const std::string &text = name.GetString();
    if (TfStringToLower(text.substr(text.rfind(':') + 1)) == TfStringToLower(key.GetString())) {
      return value;
    }
  }
  return VtValue();
}

/* husk's colour space setting `key` (source_colorspace, output_colorspace, any namespace) of the
 * product's first render var (its driver:parameters:aov:* settings are in the var's
 * aovDescriptor.aovSettings), else of the product, else empty (husk's default). */
std::string GetProductColorSpace(const HdAovSettingsMap &product, const TfToken &key)
{
  const VtValue vars = GetProductValue(product, _tokens->orderedVars);
  if (vars.IsHolding<VtArray<HdAovSettingsMap>>() &&
      !vars.UncheckedGet<VtArray<HdAovSettingsMap>>().empty())
  {
    const HdAovSettingsMap &var = vars.UncheckedGet<VtArray<HdAovSettingsMap>>()[0];
    std::string space = GetStringSetting(GetProductValue(var, key), "");
    const auto settings = var.find(_tokens->aovSettings);
    if (space.empty() && settings != var.end()) {
      if (settings->second.IsHolding<HdAovSettingsMap>()) {
        space = GetStringSetting(
            GetProductValue(settings->second.UncheckedGet<HdAovSettingsMap>(), key), "");
      }
      else if (settings->second.IsHolding<VtDictionary>()) {
        HdAovSettingsMap map;
        for (const auto &[name, value] : settings->second.UncheckedGet<VtDictionary>()) {
          map[TfToken(name)] = value;
        }
        space = GetStringSetting(GetProductValue(map, key), "");
      }
    }
    if (!space.empty()) {
      return space;
    }
  }
  return GetStringSetting(GetProductValue(product, key), "");
}

/* The cycles:override_lighting tokens, by HdCyclesSession::OverrideLighting mode, Karma's order. */
const char *const OverrideLightingModes[] = {"off", "emissive", "headlight", "dome"};

/* Houdini's viewport Lighting buttons, the lighting_mode setting (HUSD_LightingMode: 0 Disable
 * Lighting, 1 Headlight Only, 2 Dome Light Only, 3 Physical Sky Only, 4 Three Point Only, 5-7
 * Normal and High Quality), as the closest Override Lighting mode: Emissive Objects, Headlight,
 * Dome Light, Dome Light, Headlight, else off. */
int ViewportLightingMode(const VtValue &value)
{
  static const int modes[] = {1, 2, 3, 3, 2};
  const int lighting = VtValue::Cast<int>(value).GetWithDefault(5);
  return lighting >= 0 && lighting < 5 ? modes[lighting] : 0;
}

/* The cycles:fake_caustics tokens, by HdCyclesSession::FakeCausticsSettings mode. */
const char *const FakeCausticsModes[] = {"off", "karma", "on"};

/* The cycles:outline:* render settings (rm40 M2), unset ones at their defaults. Values from
 * Karma's outline settings come as Karma authors them (bools, ints, floats, a color). */
OutlineSettings GetOutlineSettings(const HdRenderSettingsMap &settings)
{
  const auto find = [&](const char *name) {
    const auto it = settings.find(TfToken(std::string("cycles:outline:") + name));
    return it == settings.end() ? VtValue() : it->second;
  };
  const auto get = [&](const char *name, const auto fallback) {
    return VtValue::Cast<decltype(fallback)>(find(name)).GetWithDefault(fallback);
  };
  OutlineSettings s;
  s.enable = get("enable", s.enable);
  s.apply = get("apply", s.apply);
  s.linesAovs = get("lines_aovs", s.linesAovs);
  s.radius = get("radius", s.radius);
  s.primary = get("primary", s.primary);
  s.primarySamples = get("primary_samples", s.primarySamples);
  s.primaryStencils = get("primary_stencils", s.primaryStencils);
  s.secondary = get("secondary", s.secondary);
  s.secondarySamples = get("secondary_samples", s.secondarySamples);
  s.secondaryStencils = get("secondary_stencils", s.secondaryStencils);
  s.intensity = get("intensity", s.intensity);
  s.fitMin = get("fit_min", s.fitMin);
  s.fitMax = get("fit_max", s.fitMax);
  s.depthBlend = get("depth_blend", s.depthBlend);
  s.depthThreshold = get("depth_threshold", s.depthThreshold);
  s.debug = get("debug", s.debug);
  /* The menu token, or Karma's index (0 Determined, 1 Random). */
  const VtValue mode = find("mode");
  s.random = GetStringSetting(mode, "") == "random" ||
             VtValue::Cast<int>(mode).GetWithDefault(0) == 1;
  const GfVec3f color = get("color", GfVec3f(0.0f));
  s.color = make_float3(color[0], color[1], color[2]);
  return s;
}

/* The delegates alive, for SetViewportLightMix(). */
std::mutex &LiveDelegatesMutex()
{
  static std::mutex mutex;
  return mutex;
}
std::set<HdCyclesDelegate *> &LiveDelegates()
{
  static std::set<HdCyclesDelegate *> delegates;
  return delegates;
}
/* The delegates created so far, under LiveDelegatesMutex(). */
int &CreatedDelegateCount()
{
  static int count = 0;
  return count;
}

/* The viewport light mix weights (rm78): "<group>=<weight>" separated by spaces or commas, e.g.
 * "key=1.5 fill=0.4 Environment=0.8". Light group names cannot hold spaces, commas or '='.
 * Malformed entries are warned and skipped. */
std::map<std::string, float> ParseLightMixWeights(const std::string &text)
{
  std::map<std::string, float> weights;
  for (const std::string &entry : TfStringTokenize(text, " \t\n,")) {
    const size_t equals = entry.rfind('=');
    char *end = nullptr;
    const float weight = equals == std::string::npos ?
                             0.0f :
                             std::strtof(entry.c_str() + equals + 1, &end);
    if (equals == 0 || equals == std::string::npos || end == entry.c_str() + equals + 1 ||
        *end != '\0' || !std::isfinite(weight))
    {
      TF_WARN("Light mix weight '%s' is not <light group>=<number>", entry.c_str());
      continue;
    }
    weights[entry.substr(0, equals)] = weight;
  }
  return weights;
}

/* The cycles:viewport_studio_* settings (rm76): one of Blender's studio HDRIs (installed in
 * studiolights/world), a file, or white (no file). Unset ones at their defaults. */
HdCyclesSession::StudioLight GetStudioLight(const HdRenderSettingsMap &settings)
{
  const auto find = [&](const char *name) {
    const auto it = settings.find(TfToken(std::string("cycles:viewport_studio_") + name));
    return it == settings.end() ? VtValue() : it->second;
  };
  static const char *const studioLights[] = {
      "city", "courtyard", "forest", "interior", "night", "studio", "sunrise", "sunset"};
  HdCyclesSession::StudioLight light;
  const std::string name = GetStringSetting(find("light"), "forest");
  if (name == "file") {
    light.file = ResolvePackagedFile(GetStringSetting(find("file"), ""));
#ifdef WITH_HOUDINI_IMAGES
    light.file = HdCycles::ResolveHoudiniImage(light.file);
#endif
  }
  else if (std::find(std::begin(studioLights), std::end(studioLights), name) !=
           std::end(studioLights))
  {
    light.file = path_get("studiolights/world/" + name + ".exr");
  }
  light.strength = VtValue::Cast<float>(find("strength")).GetWithDefault(light.strength);
  light.rotation = VtValue::Cast<float>(find("rotation")).GetWithDefault(0.0f) *
                   (M_PI_F / 180.0f);
  light.opacity = VtValue::Cast<float>(find("opacity")).GetWithDefault(light.opacity);
  return light;
}

/* Karma's fake caustics properties of the render settings (KarmaRenderSettingsAPI). */
bool IsKarmaFakeCausticsSetting(const TfToken &key)
{
  return key.GetString() == "karma:object:causticsenable" ||
         TfStringStartsWith(key.GetString(), "karma:object:fakecaustics");
}

/* The fake caustics mode and Karma's fake caustics properties of the render settings, each unset
 * unless authored with a usable value. */
HdCyclesSession::FakeCausticsSettings GetFakeCausticsSettings(const HdRenderSettingsMap &settings)
{
  const auto find = [&](const char *name) {
    const auto it = settings.find(TfToken(name));
    return it == settings.end() ? VtValue() : it->second;
  };
  HdCyclesSession::FakeCausticsSettings result;
  /* The menu token, or its index (0 Off, 1 Karma Properties Only, 2 On). */
  const VtValue modeValue = find("cycles:fake_caustics");
  const auto mode = std::find(std::begin(FakeCausticsModes),
                              std::end(FakeCausticsModes),
                              GetStringSetting(modeValue, ""));
  const int index = mode != std::end(FakeCausticsModes) ?
                        int(mode - std::begin(FakeCausticsModes)) :
                        VtValue::Cast<int>(modeValue).GetWithDefault(1);
  result.mode = index >= 0 && index <= 2 ? index : 1;
  KarmaFakeCaustics &global = result.global;
  for (const auto &[name, flag] : {std::pair("karma:object:causticsenable", &global.caustics),
                                   std::pair("karma:object:fakecausticsbsdfenable", &global.bsdf)})
  {
    const VtValue value = VtValue::Cast<int>(find(name));
    if (!value.IsEmpty()) {
      *flag = value.UncheckedGet<int>() != 0;
    }
  }
  for (const auto &[name, color] :
       {std::pair("karma:object:fakecausticscolor", &global.color),
        std::pair("karma:object:fakecausticsopacity", &global.opacity)})
  {
    const VtValue value = find(name);
    if (value.CanCast<GfVec3f>()) {
      const GfVec3f v = VtValue::Cast<GfVec3f>(value).UncheckedGet<GfVec3f>();
      *color = make_float3(v[0], v[1], v[2]);
    }
    else if (value.CanCast<float>()) {
      *color = make_float3(VtValue::Cast<float>(value).UncheckedGet<float>());
    }
  }
  const VtValue darken = VtValue::Cast<float>(find("karma:object:fakecausticsfresneldarken"));
  if (!darken.IsEmpty()) {
    global.fresnelDarken = darken.UncheckedGet<float>();
  }
  return result;
}

/* An image of a true displacement shader read again (Reload Textures, a changed COP): sync its
 * material again, whose displacement hash includes the image files
 * (ShaderGraph::compute_displacement_hash), so a changed image displaces the meshes again from
 * their authored points (HdCyclesMaterial::Sync). Only shading would update otherwise. */
void RequestDisplacementResync(HdCyclesSession *session, const Shader *shader)
{
  if (shader->has_displacement && shader->get_displacement_method() != DISPLACE_BUMP) {
    session->RequestMaterialResync(shader->name.string());
  }
}

// Scene nodes whose sockets are exposed as "cycles:<node>:<socket>" render settings
std::array<std::pair<std::string, Node *>, 3> GetSettingNodes(Scene *scene)
{
  return {{
      {"cycles:integrator:", scene->integrator},
      {"cycles:film:", scene->film},
      {"cycles:background:", scene->background},
  }};
}

Node *FindSettingNode(Scene *scene, const std::string &key, ustring &socketName)
{
  for (const auto &[prefix, node] : GetSettingNodes(scene)) {
    if (key.compare(0, prefix.size(), prefix) == 0) {
      socketName = ustring(key.c_str() + prefix.size());
      return node;
    }
  }
  return nullptr;
}

// Edit distance of two strings (Levenshtein)
size_t EditDistance(const std::string &a, const std::string &b)
{
  std::vector<size_t> row(b.size() + 1);
  for (size_t j = 0; j <= b.size(); ++j) {
    row[j] = j;
  }
  for (size_t i = 1; i <= a.size(); ++i) {
    size_t diagonal = row[0];
    row[0] = i;
    for (size_t j = 1; j <= b.size(); ++j) {
      const size_t above = row[j];
      row[j] = std::min({row[j] + 1, row[j - 1] + 1, diagonal + (a[i - 1] != b[j - 1])});
      diagonal = above;
    }
  }
  return row[b.size()];
}

/* A "cycles:" render setting that nothing reads (a typo, a name of another tool) is ignored:
 * warn once per name, with the closest known name ("cycles:seed" -> "cycles:integrator:seed",
 * "cycles:max_bounces" -> "cycles:integrator:max_bounce"). */
void WarnUnknownCyclesSetting(Scene *scene, const TfToken &key)
{
  const std::string &name = key.GetString();
  if (!TfStringStartsWith(name, "cycles:") || TfStringStartsWith(name, "cycles:outline:") ||
      TfStringStartsWith(name, "cycles:viewport_studio_"))
  {
    return;
  }
  /* The settings read outside HdCyclesRenderSettingsTokens and the scene node sockets. */
  static const char *const kOtherSettings[] = {"cycles:checkpoint",
                                               "cycles:instance_arrays",
                                               "cycles:instance_array_min",
                                               "cycles:viewport_light_mix",
                                               "cycles:viewport_light_mix_weights"};
  std::vector<std::string> known(std::begin(kOtherSettings), std::end(kOtherSettings));
  for (const TfToken &token : HdCyclesRenderSettingsTokens->allTokens) {
    known.push_back(token.GetString());
  }
#ifdef WITH_DLSS
  for (const TfToken &token : _dlssTokens->allTokens) {
    known.push_back(token.GetString());
  }
#endif
  for (const auto &[prefix, node] : GetSettingNodes(scene)) {
    for (const SocketType &socket : node->type->inputs) {
      known.push_back(prefix + socket.name.string());
    }
  }
  if (std::find(known.begin(), known.end(), name) != known.end()) {
    return;
  }

  static std::mutex mutex;
  static std::set<std::string> warned;
  const std::lock_guard<std::mutex> lock(mutex);
  if (!warned.insert(name).second) {
    return;
  }
  /* Closest by the whole name or by its last part, the part after the last ':'. */
  const auto tail = [](const std::string &s) { return s.substr(s.rfind(':') + 1); };
  const std::string *best = nullptr;
  size_t bestDistance = SIZE_MAX;
  for (const std::string &candidate : known) {
    const size_t distance = std::min(EditDistance(name, candidate),
                                     EditDistance(tail(name), tail(candidate)));
    if (distance < bestDistance) {
      best = &candidate;
      bestDistance = distance;
    }
  }
  std::string message = "Unknown Cycles render setting " + name + " is ignored";
  if (best && bestDistance <= std::max<size_t>(2, tail(name).size() / 4)) {
    message += ", did you mean " + *best + "?";
  }
  /* Both: husk shows the Cycles log, Houdini the Hydra warnings. */
  TF_WARN("%s", message.c_str());
  LOG_WARNING << message;
}

// Integrator sockets of the denoiser that HdCyclesDelegate::UpdateDenoiser sets
const char *const kDenoiserSockets[] = {"denoiser_type",
                                        "denoiser_passes",
                                        "denoise_start_sample",
                                        "denoiser_prefilter",
                                        "denoiser_quality",
                                        "denoiser_upscale_factor",
#ifdef WITH_DLSS
                                        "denoiser_super_resolution",
#endif
};

/* Copy the sockets of `from` (a scratch node of the same type) that differ into `node`, with the
 * scene locked only when one does: the session thread reads the scene nodes locked, and a lock
 * stalls the caller during a scene update and makes the session redo it. Returns whether one
 * differed. */
bool CopyChangedSockets(HdCyclesSession *renderParam,
                        Node *node,
                        const Node &from,
                        const std::vector<const SocketType *> &sockets)
{
  /* Compared unlocked: only this thread writes the settings' sockets, except the sample subset
   * and aa_samples, which the session thread sets to the same values on reset (a benign race,
   * the next change compares again). */
  std::vector<const SocketType *> changed;
  for (const SocketType *socket : sockets) {
    /* Settings do not set node sockets (the scratch node has none). */
    const bool nodeSocket = socket->type == SocketType::NODE ||
                            socket->type == SocketType::NODE_ARRAY;
    if (!nodeSocket && !from.equals_value(*node, *socket)) {
      changed.push_back(socket);
    }
  }
  if (changed.empty()) {
    return false;
  }
  const SceneLock lock(renderParam);
  for (const SocketType *socket : changed) {
    node->set_value(*socket, from, *socket);
  }
  return true;
}

/* The samples to render: cycles:sample_offset above 0, else the sample subset sockets, whatever
 * order they are set in. The session writes the sockets itself, so they are read as authored. */
void SetSampleSubset(Session *session, const HdRenderSettingsMap &settings)
{
  const auto it = settings.find(HdCyclesRenderSettingsTokens->sampleOffset);
  const int offset = it == settings.end() ? 0 : VtValue::Cast<int>(it->second).GetWithDefault(0);
  if (offset > 0) {
    session->set_sample_subset(true, offset, Integrator::MAX_SAMPLES);
    return;
  }
  const NodeType *const type = Integrator::get_node_type();
  const std::unique_ptr<Node> scratch = type->create(type);
  for (const char *name : {"use_sample_subset", "sample_subset_offset", "sample_subset_length"}) {
    const auto authored = settings.find(TfToken(std::string("cycles:integrator:") + name));
    if (authored != settings.end()) {
      SetNodeValue(scratch.get(), *type->find_input(ustring(name)), authored->second);
    }
  }
  const Integrator &subset = static_cast<const Integrator &>(*scratch);
  session->set_sample_subset(subset.get_use_sample_subset(),
                             subset.get_sample_subset_offset(),
                             subset.get_sample_subset_length());
}

// Settings fixed when the session is created
bool IsSessionSetting(const TfToken &key)
{
  return key == HdCyclesRenderSettingsTokens->device ||
         key == HdCyclesRenderSettingsTokens->threads ||
         key == HdCyclesRenderSettingsTokens->useCpuToo ||
         key == HdCyclesRenderSettingsTokens->gpuDevices ||
         key == HdCyclesRenderSettingsTokens->shadingSystem ||
         key == HdCyclesRenderSettingsTokens->useResolutionDivider ||
         key == HdCyclesRenderSettingsTokens->curveShape ||
         key == HdCyclesRenderSettingsTokens->useTextureCache ||
         key == HdCyclesRenderSettingsTokens->autoTextureCache ||
         key == HdCyclesRenderSettingsTokens->textureCachePath ||
         key == HdCyclesRenderSettingsTokens->textureLimit ||
         key == HdCyclesRenderSettingsTokens->tileSize ||
         key == HdCyclesRenderSettingsTokens->pixelSize ||
         key == HdCyclesRenderSettingsTokens->useSpatialSplits ||
         key == HdCyclesRenderSettingsTokens->useCompactBvh ||
         key == HdCyclesRenderSettingsTokens->curveSubdivisions ||
         key == HdCyclesRenderSettingsTokens->useSimplify ||
         key == HdCyclesRenderSettingsTokens->textureResolution ||
         key == HdCyclesRenderSettingsTokens->textureResolutionRender ||
         key == HdCyclesRenderSettingsTokens->bvhTimeSteps ||
         key == HdCyclesRenderSettingsTokens->useCurvesBvh ||
         key == HdCyclesRenderSettingsTokens->renderMode;
}

SessionParams GetSessionParams(const HdRenderSettingsMap &settings)
{
  SessionParams params;
  params.threads = 0;
  params.background = false;

  HdRenderSettingsMap::const_iterator it;

  // Pull all setting that contribute to device creation first
  it = settings.find(HdCyclesRenderSettingsTokens->threads);
  if (it != settings.end()) {
    params.threads = VtValue::Cast<int>(it->second).GetWithDefault(params.threads);
  }

  // Shading system is fixed when the scene is created, like the device
  it = settings.find(HdCyclesRenderSettingsTokens->shadingSystem);
  if (it != settings.end() && VtValue::Cast<bool>(it->second).GetWithDefault(false)) {
    params.shadingsystem = SHADINGSYSTEM_OSL;
  }

  // Like Blender, only final renders use tiles: the viewport shows every sample, a tiled render
  // reaches the render buffers when it is done (see HdCyclesSession::CreateSession).
  it = settings.find(HdCyclesRenderSettingsTokens->houdiniViewport);
  const bool viewport = it != settings.end() &&
                        VtValue::Cast<bool>(it->second).GetWithDefault(false);
  params.use_auto_tile = !viewport;
  /* The viewport keeps the device's normal number of GPU integrator states instead of growing
   * them into spare memory, which leaves VRAM to Houdini and starts faster. husk and other final
   * renders keep the growth. The CYCLES_CONCURRENT_STATES_* overrides still apply. */
  params.use_gpu_concurrent_states_growth = !viewport;
  /* husk renders (renderMode "batch") run as a background session, like Blender's F12 render:
   * no lower resolution start, rarer progressive updates, denoising only at the end. */
  it = settings.find(HdCyclesRenderSettingsTokens->renderMode);
  params.background = !viewport && it != settings.end() &&
                      GetStringSetting(it->second, "") == "batch";
  it = settings.find(HdCyclesRenderSettingsTokens->tileSize);
  if (it != settings.end()) {
    params.tile_size = std::clamp(
        VtValue::Cast<int>(it->second).GetWithDefault(params.tile_size), 8, 8192);
  }
  // Blender's viewport Pixel Size: final renders always use full resolution pixels
  it = settings.find(HdCyclesRenderSettingsTokens->pixelSize);
  if (viewport && it != settings.end()) {
    params.pixel_size = std::max(1, std::atoi(GetStringSetting(it->second, "1").c_str()));
  }
  params.temp_dir = std::filesystem::temp_directory_path().string();

  // Lower resolution start of renders after a change, fixed when the session is created
  it = settings.find(HdCyclesRenderSettingsTokens->useResolutionDivider);
  if (it != settings.end()) {
    params.use_resolution_divider = VtValue::Cast<bool>(it->second).GetWithDefault(true);
  }

  // Get the Cycles device from settings or environment, defaulting to the best available GPU
  std::string deviceType = "AUTO";
  it = settings.find(HdCyclesRenderSettingsTokens->device);
  if (it != settings.end()) {
    deviceType = GetStringSetting(it->second, deviceType);
  }
  else {
    const std::string deviceTypeEnv = TfGetenv("CYCLES_DEVICE");
    if (!deviceTypeEnv.empty()) {
      deviceType = deviceTypeEnv;
    }
  }

  // Move to all uppercase for Device::type_from_string
  std::transform(deviceType.begin(), deviceType.end(), deviceType.begin(), ::toupper);

  vector<DeviceInfo> devices;
  /* GPUs that cannot render, with the reason: the other GPUs or the CPU render without them. */
  string skippedGpus;
  const auto add = [&](const DeviceInfo &info) {
    if (info.has_kernel && info.meets_driver_requirement) {
      devices.push_back(info);
    }
    /* A GPU comes as OptiX and as CUDA device: name it once. */
    else if (skippedGpus.find(info.description + " (") == string::npos) {
      skippedGpus += (skippedGpus.empty() ? "" : ", ") + info.description +
                     (info.has_kernel ? " (driver too old, NVIDIA: 580 or above)" :
                                        " (no GPU kernel for it in this install, NVIDIA: GTX 16 "
                                        "or RTX 20 series or newer)");
    }
  };
  if (deviceType == "AUTO") {
    // Prefer OptiX over CUDA on NVIDIA, like the order of the Blender preferences
    for (const DeviceType type :
         {DEVICE_OPTIX, DEVICE_CUDA, DEVICE_HIP, DEVICE_METAL, DEVICE_ONEAPI})
    {
      for (const DeviceInfo &info : Device::available_devices(DEVICE_MASK(type))) {
        add(info);
      }
      if (!devices.empty()) {
        break;
      }
    }
  }
  else {
    for (const DeviceInfo &info :
         Device::available_devices(DEVICE_MASK(Device::type_from_string(deviceType.c_str()))))
    {
      add(info);
    }
  }
  if (!skippedGpus.empty()) {
    const string message = "GPU not used: " + skippedGpus + ". Rendering on " +
                           (devices.empty() ? "the CPU" : "the other GPUs");
    /* This function runs again for each setting of the session: warn once. */
    static thread_mutex mutex;
    static std::set<string> warned;
    const thread_scoped_lock lock(mutex);
    if (warned.insert(message).second) {
      TF_WARN("Cycles: %s", message.c_str());
      /* husk hides TF warnings, the Cycles log reaches its output. */
      LOG_WARNING << message;
    }
  }
  /* GPU subset, like the device checkboxes in Blender's preferences: comma separated indices
   * into the GPUs of the chosen type or parts of their names or ids (PCI bus), empty or "*" for
   * all of them. */
  it = settings.find(HdCyclesRenderSettingsTokens->gpuDevices);
  const std::string gpuDevices = it != settings.end() ? GetStringSetting(it->second, "") : "";
  if (!devices.empty() && devices.front().type != DEVICE_CPU && !gpuDevices.empty() &&
      gpuDevices != "*")
  {
    vector<string> tokens;
    string_split(tokens, string_to_lower(gpuDevices), ",");
    vector<DeviceInfo> chosen;
    for (size_t i = 0; i < devices.size(); i++) {
      for (const string &part : tokens) {
        const string token = string_strip(part);
        const bool index = std::all_of(token.begin(), token.end(), [](const unsigned char c) {
          return std::isdigit(c) != 0;
        });
        if (index ? token == std::to_string(i) :
                    string_to_lower(devices[i].id + " " + devices[i].description).find(token) != string::npos)
        {
          chosen.push_back(devices[i]);
          break;
        }
      }
    }
    if (chosen.empty()) {
      TF_WARN("Cycles: no GPU matches cycles:gpu_devices \"%s\", using all of them",
              gpuDevices.c_str());
      /* husk hides TF warnings, the Cycles log reaches its output. */
      LOG_WARNING << "No GPU matches cycles:gpu_devices \"" << gpuDevices
                  << "\", using all of them";
    }
    else {
      devices = chosen;
    }
  }

  /* Blender's CPU checkbox next to the GPUs. get_multi_device leaves the CPU out of interactive
   * renders and frees a CPU thread for each GPU in background (husk) renders. */
  it = settings.find(HdCyclesRenderSettingsTokens->useCpuToo);
  if (!devices.empty() && devices.front().type != DEVICE_CPU && it != settings.end() &&
      VtValue::Cast<bool>(it->second).GetWithDefault(false))
  {
    for (const DeviceInfo &info : Device::available_devices(DEVICE_MASK_CPU)) {
      devices.push_back(info);
    }
  }

  if (devices.empty()) {
    devices = Device::available_devices(DEVICE_MASK_CPU);
    if (!devices.empty()) {
      params.device = devices.front();
    }
  }
  else {
    params.device = Device::get_multi_device(devices, params.threads, params.background);
  }

  /* Set same device for denoising for now. */
  params.denoise_device = params.device;

  return params;
}

SceneParams GetSceneParams(const HdRenderSettingsMap &settings, const SessionParams &sessionParams)
{
  SceneParams params;
  params.shadingsystem = sessionParams.shadingsystem;

  /* Like Blender (sync.cpp get_scene_params), interactive scenes load all UDIM tiles, use the
   * interactive motion pass and the full closure count. Unlike Blender, final renders also
   * build the dynamic BVH: the static one (applied transforms of single user geometry) was not
   * faster on the CPU and took 0.8 s longer to load (session 37 timing). */
  params.background = sessionParams.background;
  params.bvh_type = BVH_TYPE_DYNAMIC;
  /* shortcut: static only via env until OptiX timing shows a win; HD_CYCLES_BVH_TYPE=static
   * (or dynamic) sets it, like Blender's developer-only Debug BVH Type. */
  const std::string bvhType = TfGetenv("HD_CYCLES_BVH_TYPE");
  if (bvhType == "static" || bvhType == "dynamic") {
    params.bvh_type = bvhType == "static" ? BVH_TYPE_STATIC : BVH_TYPE_DYNAMIC;
  }

  // Curve shape is fixed when the scene is created, like the shading system. Without a Cycles
  // one, Karma's Render Curves As (also its fallback, so the session is not created twice).
  auto it = settings.find(HdCyclesRenderSettingsTokens->curveShape);
  if (it != settings.end() && GetStringSetting(it->second, "ribbon") == "thick") {
    params.hair_shape = CURVE_THICK;
  }
  else if (it != settings.end() && GetStringSetting(it->second, "ribbon") == "thick_linear") {
    params.hair_shape = CURVE_THICK_LINEAR;
  }
  else if (it == settings.end() &&
           (it = settings.find(TfToken("karma:object:curve_style"))) != settings.end() &&
           KarmaCurveShape(it->second) == CURVE_THICK)
  {
    params.hair_shape = CURVE_THICK;
  }

  // The image manager reads the texture cache settings when the scene is created
  it = settings.find(HdCyclesRenderSettingsTokens->useTextureCache);
  if (it != settings.end()) {
    params.use_texture_cache = VtValue::Cast<bool>(it->second).GetWithDefault(true);
  }
  it = settings.find(HdCyclesRenderSettingsTokens->autoTextureCache);
  if (it != settings.end()) {
    params.auto_texture_cache = VtValue::Cast<bool>(it->second).GetWithDefault(false);
  }
  it = settings.find(HdCyclesRenderSettingsTokens->textureCachePath);
  if (it != settings.end()) {
    params.texture_cache_path = GetStringSetting(it->second, "");
  }
  // Menu of sizes in pixels, "off" for no limit
  it = settings.find(HdCyclesRenderSettingsTokens->textureLimit);
  if (it != settings.end()) {
    params.texture_limit = std::max(0, std::atoi(GetStringSetting(it->second, "off").c_str()));
  }

  // Blender's Performance > Acceleration Structure and Curves > Curve Subdivisions
  it = settings.find(HdCyclesRenderSettingsTokens->useSpatialSplits);
  if (it != settings.end()) {
    params.use_bvh_spatial_split = VtValue::Cast<bool>(it->second).GetWithDefault(false);
  }
  it = settings.find(HdCyclesRenderSettingsTokens->useCompactBvh);
  if (it != settings.end()) {
    params.use_bvh_compact_structure = VtValue::Cast<bool>(it->second).GetWithDefault(true);
  }
  it = settings.find(HdCyclesRenderSettingsTokens->curveSubdivisions);
  if (it != settings.end()) {
    params.hair_subdivisions = std::clamp(
        VtValue::Cast<int>(it->second).GetWithDefault(params.hair_subdivisions), 0, 24);
  }
  /* Blender shows these for the GPU and for CPUs without Embree (Cycles' own BVH2). */
  it = settings.find(HdCyclesRenderSettingsTokens->bvhTimeSteps);
  if (it != settings.end()) {
    params.num_bvh_time_steps = std::clamp(
        VtValue::Cast<int>(it->second).GetWithDefault(params.num_bvh_time_steps), 0, 16);
  }
  it = settings.find(HdCyclesRenderSettingsTokens->useCurvesBvh);
  if (it != settings.end()) {
    params.use_bvh_unaligned_nodes = VtValue::Cast<bool>(it->second).GetWithDefault(true);
  }

  /* Blender's Simplify Texture Resolution, of the viewport or of final renders, only while
   * Simplify is on (sync.cpp get_scene_params).
   * shortcut: Simplify does not gate the Texture Size Limit like in Blender, which saved scenes
   * use without it; gate it too if exact Blender parity matters more. */
  it = settings.find(HdCyclesRenderSettingsTokens->useSimplify);
  if (it != settings.end() && VtValue::Cast<bool>(it->second).GetWithDefault(false)) {
    it = settings.find(HdCyclesRenderSettingsTokens->houdiniViewport);
    const bool viewport = it != settings.end() &&
                          VtValue::Cast<bool>(it->second).GetWithDefault(false);
    it = settings.find(viewport ? HdCyclesRenderSettingsTokens->textureResolution :
                                  HdCyclesRenderSettingsTokens->textureResolutionRender);
    if (it != settings.end()) {
      params.texture_resolution = std::clamp(
          VtValue::Cast<float>(it->second).GetWithDefault(1.0f), 1e-5f, 1.0f);
    }
  }

  return params;
}

/* Image files of the scene's used shaders (materials, lights, world), a file per UDIM tile.
 * Called with the scene locked.
 * shortcut: the files are checked to exist, not to load (corrupt files, OSL textures are not
 * seen), count the image manager's load failures if farms need that. */
std::vector<std::string> GetTextureFiles(Scene *scene)
{
  std::vector<std::string> files;
  for (Shader *shader : scene->shaders) {
    /* Deleted and unassigned shaders stay in the scene unreferenced, Cycles loads none of their
     * images. */
    if (!shader->graph || shader->reference_count() == 0) {
      continue;
    }
    for (ShaderNode *node : shader->graph->nodes) {
      string filename;
      array<int> tiles;
      if (node->type == ImageTextureNode::get_node_type()) {
        const ImageTextureNode *image = static_cast<ImageTextureNode *>(node);
        filename = image->get_filename().string();
        tiles = image->get_tiles();
      }
      else if (node->type == EnvironmentTextureNode::get_node_type()) {
        filename = static_cast<EnvironmentTextureNode *>(node)->get_filename().string();
      }
      if (filename.empty()) {
        continue;
      }
      if (tiles.empty()) {
        files.push_back(filename);
      }
      /* The tile file names ImageManager::add_image loads. */
      for (const int tile : tiles) {
        string tileFilename = filename;
        string_replace(tileFilename, "<UDIM>", string_printf("%04d", tile));
        string_replace(tileFilename,
                       "<UVTILE>",
                       string_printf("u%d_v%d", (tile - 1001) % 10 + 1, (tile - 1001) / 10 + 1));
        files.push_back(tileFilename);
      }
    }
  }
  return files;
}

/* A Cycles setting from Karma Render Settings LOP attributes, used while the Cycles setting is not
 * authored, so scenes set up for Karma render alike. Karma's LOP authors all its attributes, also
 * at its defaults. `value` gets the settings and the first Karma attribute's value, and returns
 * the Cycles value, empty for no opinion. */
struct KarmaFallback {
  TfToken cycles;
  std::vector<TfToken> karma;
  std::function<VtValue(const HdRenderSettingsMap &settings, const VtValue &first)> value;
};

/* Trace Bias or Trace Max of Karma Texture Baker as a Cycles distance (>= 0, 0 no limit): the
 * constant, also when the baker reads it from an attribute or a texture (warned). */
VtValue KarmaTraceDistance(const HdRenderSettingsMap &settings,
                           const VtValue &value,
                           const char *mode)
{
  if (value.IsEmpty()) {
    return VtValue();
  }
  const auto it = settings.find(TfToken(mode));
  const std::string source = it == settings.end() ? "" : GetStringSetting(it->second, "");
  if (TfStringContains(source, "attr") || TfStringContains(source, "tex")) {
    /* Once: Houdini sets the settings again on every change. */
    static std::once_flag warned;
    std::call_once(warned, [] {
      TF_WARN("Karma Texture Baker trace bias or max from an attribute or texture is not "
              "supported: the constants are used");
    });
  }
  return VtValue(std::max(VtValue::Cast<float>(value).GetWithDefault(0.0f), 0.0f));
}

/* Karma's Add Holdout Shadows To Beauty: a "background" image filter with "shadowcatcherenable"
 * on (husd/karmautils.py _make_imagefilters), which puts the holdout shadows into the beauty
 * alpha. */
bool HasHoldoutShadowFilter(const std::string &imageFilters)
{
  if (imageFilters.find("shadowcatcherenable") == std::string::npos) {
    return false;
  }
  const JsValue root = JsParseString(imageFilters);
  if (!root.IsArray()) {
    return false;
  }
  for (const JsValue &filter : root.GetJsArray()) {
    if (!filter.IsArray()) {
      continue;
    }
    const JsArray &entry = filter.GetJsArray();
    if (entry.size() < 2 || !entry[0].IsString() || entry[0].GetString() != "background" ||
        !entry[1].IsObject())
    {
      continue;
    }
    const JsObject &args = entry[1].GetJsObject();
    const auto it = args.find("shadowcatcherenable");
    if (it != args.end() && ((it->second.IsBool() && it->second.GetBool()) ||
                             (it->second.IsInt() && it->second.GetInt() != 0)))
    {
      return true;
    }
  }
  return false;
}

/* The AOVs Karma's denoise image filter denoises: its "aovs" list, render var names
 * (husd/karmautils.py _make_denoiser, the Denoise AOVs parameter of the Karma LOP). */
std::vector<std::string> DenoiseFilterAovs(const std::string &imageFilters)
{
  std::vector<std::string> aovs;
  if (imageFilters.find("\"denoise\"") == std::string::npos) {
    return aovs;
  }
  const JsValue root = JsParseString(imageFilters);
  if (!root.IsArray()) {
    return aovs;
  }
  for (const JsValue &filter : root.GetJsArray()) {
    if (!filter.IsArray()) {
      continue;
    }
    const JsArray &entry = filter.GetJsArray();
    if (entry.size() < 2 || !entry[0].IsString() || entry[0].GetString() != "denoise" ||
        !entry[1].IsObject())
    {
      continue;
    }
    const JsObject &args = entry[1].GetJsObject();
    const auto it = args.find("aovs");
    if (it == args.end() || !it->second.IsArray()) {
      continue;
    }
    for (const JsValue &aov : it->second.GetJsArray()) {
      if (aov.IsString()) {
        aovs.push_back(aov.GetString());
      }
    }
  }
  return aovs;
}

const std::vector<KarmaFallback> &GetKarmaFallbacks()
{
  using Settings = HdRenderSettingsMap;
  static const TfToken diffuseLimit("karma:object:diffuselimit");
  static const TfToken reflectLimit("karma:object:reflectlimit");
  static const TfToken refractLimit("karma:object:refractlimit");
  static const TfToken volumeLimit("karma:object:volumelimit");
  static const TfToken colorLimit("karma:global:colorlimit");
  static const TfToken imageFilter("karma:global:imagefilter");
  static const TfToken bakeLow("karma:global:bake_low");
  static const TfToken bakeMode("karma:global:bake_mode");
  static const TfToken bakeTraceset("karma:global:bake_traceset");
  static const TfToken bakeCage("karma:global:bake_cage");
  static const TfToken bakeCageMode("karma:global:bake_cagemode");

  const auto find = [](const Settings &settings, const TfToken &key) {
    const auto it = settings.find(key);
    return it == settings.end() ? VtValue() : it->second;
  };
  /* Karma's limits are floats, picked stochastically between the integers around them. */
  const auto limit = [](const VtValue &value) {
    const VtValue number = VtValue::Cast<float>(value);
    return number.IsEmpty() ?
               VtValue() :
               VtValue(int(std::lround(std::max(number.UncheckedGet<float>(), 0.0f))));
  };
  const auto inverse = [](const VtValue &value) {
    const float x = VtValue::Cast<float>(value).GetWithDefault(0.0f);
    return x > 0.0f ? VtValue(1.0f / x) : VtValue();
  };
  /* The engine of Karma's denoise image filter, `[["denoise", {"engine": "oidn", ...}], ...]` as
   * the LOP writes it with json.dumps, empty without one.
   * shortcut: string search, not a JSON parse; parse it if other writers' spacing matters. */
  const auto denoiseEngine = [](const VtValue &value) -> std::optional<std::string> {
    if (value.IsEmpty()) {
      return std::nullopt;
    }
    const std::string filters = GetStringSetting(value, "");
    const size_t denoise = filters.find("[\"denoise\",");
    if (denoise == std::string::npos) {
      return std::string();
    }
    static const std::string engineKey = "\"engine\": \"";
    const size_t engine = filters.find(engineKey, denoise);
    if (engine == std::string::npos) {
      return std::string("oidn");
    }
    const size_t begin = engine + engineKey.size();
    return filters.substr(begin, filters.find('"', begin) - begin);
  };

  /* Karma's Outlines, karma:global:outline_<karma> for cycles:outline:<cycles>, as authored
   * (GetOutlineSettings converts them). */
  const auto outline = [](const char *cycles, const char *karma) {
    return KarmaFallback{TfToken(std::string("cycles:outline:") + cycles),
                         {TfToken(std::string("karma:global:outline_") + karma)},
                         [](const Settings &, const VtValue &first) { return first; }};
  };

  static const std::vector<KarmaFallback> fallbacks = {
      outline("enable", "enable"),
      outline("apply", "apply"),
      outline("lines_aovs", "linesaovs"),
      outline("radius", "radius"),
      outline("primary", "primary"),
      outline("primary_samples", "primary_samples"),
      outline("primary_stencils", "primary_stencils"),
      outline("secondary", "secondary"),
      outline("secondary_samples", "secondary_samples"),
      outline("secondary_stencils", "secondary_stencils"),
      outline("mode", "mode"),
      outline("intensity", "intensity"),
      outline("fit_min", "fitmin"),
      outline("fit_max", "fitmax"),
      outline("depth_blend", "depthblend"),
      outline("depth_threshold", "depththreshold"),
      outline("color", "color"),
      outline("debug", "debug"),
      /* Path Traced Samples: Cycles is a path tracer (one indirect ray per bounce). */
      {HdCyclesRenderSettingsTokens->samples,
       {TfToken("karma:global:pathtracedsamples")},
       [](const Settings &, const VtValue &first) { return VtValue::Cast<int>(first); }},
      {TfToken("cycles:integrator:max_diffuse_bounce"),
       {diffuseLimit},
       [=](const Settings &, const VtValue &first) { return limit(first); }},
      {TfToken("cycles:integrator:max_glossy_bounce"),
       {reflectLimit},
       [=](const Settings &, const VtValue &first) { return limit(first); }},
      {TfToken("cycles:integrator:max_transmission_bounce"),
       {refractLimit},
       [=](const Settings &, const VtValue &first) { return limit(first); }},
      /* Karma's Thinwall at Refract Limit, only when authored (on by default in both). */
      {TfToken("cycles:integrator:thin_wall_at_transmission_limit"),
       {TfToken("karma:object:thinwallatrefractlimit")},
       [](const Settings &, const VtValue &first) { return VtValue::Cast<bool>(first); }},
      {TfToken("cycles:integrator:max_volume_bounce"),
       {volumeLimit},
       [=](const Settings &, const VtValue &first) { return limit(first); }},
      /* Karma has no total limit: a path does at most the sum of the limits. */
      {TfToken("cycles:integrator:max_bounce"),
       {diffuseLimit, reflectLimit, refractLimit, volumeLimit},
       [=](const Settings &settings, const VtValue &) {
         int total = 0;
         bool any = false;
         /* Karma's defaults (RenderPropertiesKA.json) stand in for the limits not authored. */
         const std::pair<TfToken, int> limits[] = {
             {diffuseLimit, 1}, {reflectLimit, 4}, {refractLimit, 4}, {volumeLimit, 0}};
         for (const auto &[key, fallback] : limits) {
           const VtValue value = limit(find(settings, key));
           total += value.IsEmpty() ? fallback : value.UncheckedGet<int>();
           any = any || !value.IsEmpty();
         }
         return any ? VtValue(total) : VtValue();
       }},
      /* Only the indirect limit: Cycles' direct clamp also clamps emission and the background
       * seen by the camera. */
      {TfToken("cycles:integrator:sample_clamp_indirect"),
       {TfToken("karma:global:colorlimitindlinked"),
        colorLimit,
        TfToken("karma:global:colorlimitindirect")},
       [=](const Settings &settings, const VtValue &first) {
         const bool shared = VtValue::Cast<bool>(first).GetWithDefault(true);
         const VtValue value = VtValue::Cast<float>(
             find(settings, shared ? colorLimit : TfToken("karma:global:colorlimitindirect")));
         return value.IsEmpty() ? VtValue() :
                                  VtValue(std::max(value.UncheckedGet<float>(), 0.0f));
       }},
      {TfToken("cycles:integrator:use_denoise"),
       {imageFilter},
       [=](const Settings &, const VtValue &first) {
         const std::optional<std::string> engine = denoiseEngine(first);
         return engine ? VtValue(!engine->empty()) : VtValue();
       }},
      /* Other engines keep Cycles' denoiser. */
      {TfToken("cycles:integrator:denoiser_type"),
       {imageFilter},
       [=](const Settings &, const VtValue &first) {
         const std::optional<std::string> engine = denoiseEngine(first);
         return !engine ? VtValue() :
                *engine == "oidn" ? VtValue(TfToken("openimagedenoise")) :
                *engine == "optix" ? VtValue(TfToken("optix")) :
                                     VtValue();
       }},
      /* Karma's dicing quality 2 dices twice as finely as 1: half the Cycles dicing rate. */
      {HdCyclesRenderSettingsTokens->dicingRate,
       {TfToken("karma:global:dicingqualityscale")},
       [=](const Settings &, const VtValue &first) { return inverse(first); }},
      {HdCyclesRenderSettingsTokens->offscreenDicingScale,
       {TfToken("karma:global:offscreenquality")},
       [=](const Settings &, const VtValue &first) { return inverse(first); }},
      {HdCyclesRenderSettingsTokens->dicingCamera,
       {TfToken("karma:global:dicingcamera")},
       [](const Settings &, const VtValue &first) {
         const std::string camera = GetStringSetting(first, "");
         return camera.empty() ? VtValue() : VtValue(camera);
       }},
      {TfToken("cycles:integrator:use_light_tree"),
       {TfToken("karma:global:light_sampling_mode")},
       [](const Settings &, const VtValue &first) {
         return first.IsEmpty() ? VtValue() : VtValue(GetStringSetting(first, "") != "Uniform");
       }},
      /* Karma's Render Curves As, round by default: the scene's curve shape (GetSceneParams). */
      {HdCyclesRenderSettingsTokens->curveShape,
       {TfToken("karma:object:curve_style")},
       [](const Settings &, const VtValue &first) {
         const int shape = KarmaCurveShape(first);
         return shape < 0 ? VtValue() :
                            VtValue(TfToken(shape == CURVE_THICK ? "thick" : "ribbon"));
       }},
      {TfToken("cycles:integrator:seed"),
       {TfToken("karma:global:randomseed")},
       [](const Settings &, const VtValue &first) { return VtValue::Cast<int>(first); }},
      {HdCyclesRenderSettingsTokens->abortMissingTexture,
       {TfToken("karma:global:abortmissingtexture")},
       [](const Settings &, const VtValue &first) { return VtValue::Cast<bool>(first); }},
      {HdCyclesRenderSettingsTokens->abortNoGpu,
       {TfToken("karma:global:abortnogpudevice")},
       [](const Settings &, const VtValue &first) { return VtValue::Cast<bool>(first); }},
      /* Karma's LOP authors its Enable Motion Blur as disableMotionBlur, this is for others. */
      {HdCyclesRenderSettingsTokens->disableMotionBlur,
       {TfToken("karma:global:enablemblur")},
       [](const Settings &, const VtValue &first) {
         const VtValue enable = VtValue::Cast<bool>(first);
         return enable.IsEmpty() ? VtValue() : VtValue(!enable.UncheckedGet<bool>());
       }},
      {HdCyclesRenderSettingsTokens->disableDepthOfField,
       {TfToken("karma:global:enable_dof")},
       [](const Settings &, const VtValue &first) {
         const VtValue enable = VtValue::Cast<bool>(first);
         return enable.IsEmpty() ? VtValue() : VtValue(!enable.UncheckedGet<bool>());
       }},
      /* Karma Texture Baker (husd/karmatexturebaker.py): one render settings prim per UDIM tile,
       * the Low Res Mesh baked alone (single) or from the other meshes (trace). It hides the
       * meshes it does not bake from (Render Visibility), and authors no High Res Mesh. */
      {HdCyclesRenderSettingsTokens->bakeObject,
       {bakeLow, TfToken("karma:global:bake_pbox_mode")},
       [=](const Settings &settings, const VtValue &first) {
         const std::string low = GetStringSetting(first, "");
         const std::string pbox = GetStringSetting(
             find(settings, TfToken("karma:global:bake_pbox_mode")), "world");
         if (!low.empty() && pbox != "world") {
           static std::once_flag warned;
           std::call_once(warned, [] {
             TF_WARN("Karma Texture Baker P shading space other than World Space is not "
                     "supported: P is in world space");
           });
         }
         return low.empty() ? VtValue() : VtValue(low);
       }},
      {HdCyclesRenderSettingsTokens->bakeUVMap,
       {TfToken("karma:global:bake_uv")},
       [](const Settings &, const VtValue &first) {
         const std::string uv = GetStringSetting(first, "");
         return uv.empty() ? VtValue() : VtValue(uv);
       }},
      {HdCyclesRenderSettingsTokens->bakeUdim,
       {TfToken("karma:global:bake_udim")},
       [](const Settings &, const VtValue &first) { return VtValue::Cast<int>(first); }},
      {HdCyclesRenderSettingsTokens->bakeSelectedToActive,
       {bakeMode},
       [=](const Settings &, const VtValue &first) {
         if (first.IsEmpty()) {
           return VtValue();
         }
         const std::string mode = GetStringSetting(first, "");
         if (mode == "uvmatch") {
           static std::once_flag warned;
           std::call_once(warned, [] {
             TF_WARN("Karma Texture Baker UV Match mode is not supported: the Low Res Mesh is "
                     "baked alone");
           });
         }
         return VtValue(mode == "trace");
       }},
      /* All meshes: the baker hides those its High Res Mesh pattern (a Houdini prim pattern, not
       * a path) does not match, and the bake skips hidden meshes of "/". */
      {HdCyclesRenderSettingsTokens->bakeSource,
       {bakeMode, bakeTraceset},
       [=](const Settings &settings, const VtValue &) {
         if (GetStringSetting(find(settings, bakeMode), "") != "trace") {
           return VtValue();
         }
         const std::string traceset = GetStringSetting(find(settings, bakeTraceset), "");
         if (!traceset.empty() && traceset != "*") {
           static std::once_flag warned;
           std::call_once(warned, [] {
             TF_WARN("Karma Texture Baker trace sets are not supported: rays hit every mesh "
                     "visible to rays");
           });
         }
         return VtValue(std::string("/"));
       }},
      {HdCyclesRenderSettingsTokens->bakeCageObject,
       {bakeCage, bakeCageMode},
       [=](const Settings &settings, const VtValue &first) {
         const std::string cage = GetStringSetting(first, "");
         const std::string mode = GetStringSetting(find(settings, bakeCageMode), "");
         if (cage.empty() || mode.empty()) {
           return VtValue();
         }
         /* Cage Offset is the Cycles extrusion (Trace Bias), without a cage object. */
         if (mode == "cageuv") {
           static std::once_flag warned;
           std::call_once(warned, [] {
             TF_WARN("Karma Texture Baker cage mode UV Match is not supported (the cage needs "
                     "the Low Res Mesh's topology): no cage");
           });
         }
         if (mode != "cagetopology") {
           return VtValue();
         }
         return VtValue(cage);
       }},
      {HdCyclesRenderSettingsTokens->bakeCageExtrusion,
       {TfToken("karma:global:bake_trace_bias"), TfToken("karma:global:bake_trace_bias_opt")},
       [=](const Settings &settings, const VtValue &first) {
         return KarmaTraceDistance(settings, first, "karma:global:bake_trace_bias_opt");
       }},
      {HdCyclesRenderSettingsTokens->bakeMaxRayDistance,
       {TfToken("karma:global:bake_trace_max"), TfToken("karma:global:bake_trace_max_opt")},
       [=](const Settings &settings, const VtValue &first) {
         return KarmaTraceDistance(settings, first, "karma:global:bake_trace_max_opt");
       }},
      /* Karma's Override Lighting, an index (the LOP's int) or a label: the mode's token. */
      {HdCyclesRenderSettingsTokens->overrideLighting,
       {TfToken("karma:global:override_lighting")},
       [](const Settings &, const VtValue &first) {
         static const std::string labels[] = {
             "Off", "Emissive Objects", "Headlight", "Dome Light"};
         const auto it = std::find(
             std::begin(labels), std::end(labels), GetStringSetting(first, ""));
         const int mode = it != std::end(labels) ? int(it - std::begin(labels)) :
                                                   VtValue::Cast<int>(first).GetWithDefault(-1);
         return mode >= 0 && mode < 4 ? VtValue(TfToken(OverrideLightingModes[mode])) :
                                        VtValue();
       }},
  };
  return fallbacks;
}

HdCyclesResyncSceneIndexPtr FindResyncSceneIndex(const HdSceneIndexBaseRefPtr &sceneIndex)
{
  if (auto resync = TfDynamic_cast<HdCyclesResyncSceneIndexRefPtr>(sceneIndex)) {
    return resync;
  }
  if (auto filtering = TfDynamic_cast<HdFilteringSceneIndexBaseRefPtr>(sceneIndex)) {
    for (const HdSceneIndexBaseRefPtr &input : filtering->GetInputScenes()) {
      if (HdCyclesResyncSceneIndexPtr resync = FindResyncSceneIndex(input)) {
        return resync;
      }
    }
  }
  return nullptr;
}

/* UsdImagingDataSourcePrim shows its USD prim to derived classes only. */
struct UsdPrimDataSource : UsdImagingDataSourcePrim {
  using UsdImagingDataSourcePrim::_GetUsdPrim;
};

/* The upAxis of the USD stage behind the scene index, empty if not found. Neither Hydra nor
 * Houdini passes it on without a dome light, so ask the stage of a root prim. Houdini's viewport
 * always has one that works, its free camera. Prims with API schemas may hide theirs. */
TfToken FindStageUpAxis(const HdSceneIndexBaseRefPtr &sceneIndex)
{
  if (TfDynamic_cast<UsdImagingStageSceneIndexRefPtr>(sceneIndex)) {
    for (const SdfPath &path : sceneIndex->GetChildPrimPaths(SdfPath::AbsoluteRootPath())) {
      if (const auto prim = UsdImagingDataSourcePrim::Cast(sceneIndex->GetPrim(path).dataSource)) {
        return UsdGeomGetStageUpAxis(((*prim).*(&UsdPrimDataSource::_GetUsdPrim))().GetStage());
      }
    }
  }
  else if (auto filtering = TfDynamic_cast<HdFilteringSceneIndexBaseRefPtr>(sceneIndex)) {
    for (const HdSceneIndexBaseRefPtr &input : filtering->GetInputScenes()) {
      const TfToken upAxis = FindStageUpAxis(input);
      if (!upAxis.IsEmpty()) {
        return upAxis;
      }
    }
  }
  return TfToken();
}

/* Viewport CPU renders leave two threads to the Houdini UI, which otherwise stalls on redraws
 * while the render holds every core (about 6 % less render speed). Only the render arena shrinks:
 * a session thread count would limit TBB in the whole Houdini process (see SetRenderSetting). An
 * authored Threads count is used instead. GPU devices and husk keep all threads. */
void SetViewportCpuThreads(const HdCyclesSession &renderParam, const HdRenderSettingsMap &settings)
{
  DeviceInfo &info = renderParam.session->device->info;
  if (!renderParam.IsViewport() || info.type != DEVICE_CPU) {
    return;
  }
  const auto it = settings.find(HdCyclesRenderSettingsTokens->threads);
  const int authored = it != settings.end() ? VtValue::Cast<int>(it->second).GetWithDefault(0) :
                                              0;
  /* All threads: the CPU device was created with them and made thread globals for that many.
   * Not the current count, so a setting sent again does not take two more. */
  const int all = TaskScheduler::max_concurrency();
  const int threads = authored > 0 ? std::min(authored, all) : std::max(1, all - 2);
  /* A running render sized its thread globals by the count at its start: only lower it then. */
  info.cpu_threads = renderParam.IsSessionUnused() ? threads : std::min(threads, info.cpu_threads);
}

// Render resolution divider of a DLSS Upscale Mode (Blender's sync.cpp) and its DLSS quality
float DlssUpscaleFactor(const std::string &mode, DenoiserQuality &quality)
{
  quality = DENOISER_QUALITY_HIGH;
  if (mode == "quality") {
    return 1.5f;
  }
  if (mode == "balanced") {
    quality = DENOISER_QUALITY_BALANCED;
    return 1.0f / 0.58f;
  }
  if (mode == "performance") {
    quality = DENOISER_QUALITY_FAST;
    return 2.0f;
  }
  if (mode == "ultra_performance") {
    quality = DENOISER_QUALITY_FAST;
    return 3.0f;
  }
  return 1.0f;
}

/* A multi device (several GPUs, or GPU and CPU) lists its devices instead of "Multi Device". */
std::string DeviceDescription(const DeviceInfo &info)
{
  std::string device;
  for (const DeviceInfo &subdevice : info.multi_devices) {
    device += (device.empty() ? "" : " + ") + subdevice.description;
  }
  return device.empty() ? info.description : device;
}

}  // namespace

HdCyclesDelegate::HdCyclesDelegate(const HdRenderSettingsMap &settingsMap,
                                   Session *session_,
                                   const bool keep_nodes)
    : HdRenderDelegate()
{
  if (session_) {
    _renderParam = std::make_unique<HdCyclesSession>(session_, keep_nodes);
  }
  else {
    /* Hosts send settings after this, Houdini's viewport the session ones too, which made a
     * second device (120-190 ms on OptiX). Start on a device that costs nothing: UpdateSession()
     * makes the real one from all settings at the first sync. */
    SessionParams params = GetSessionParams(settingsMap);
    const SceneParams sceneParams = GetSceneParams(settingsMap, params);
    _firstDevice = DeviceDescription(params.device);
    _firstDeviceType = TfToken(Device::string_from_type(params.device.type));
    params.device = params.denoise_device = Device::dummy_device();
    _renderParam = std::make_unique<HdCyclesSession>(params, sceneParams);
    _sessionOutdated = true;
  }

  _settingsMap = settingsMap;
  /* Before the settings, which come in no fixed order: the denoiser settings check it (DLSS only
   * denoises final renders with its own setting on). */
  const auto viewport = settingsMap.find(HdCyclesRenderSettingsTokens->houdiniViewport);
  if (viewport != settingsMap.end()) {
    _renderParam->SetViewport(VtValue::Cast<bool>(viewport->second).GetWithDefault(false));
  }
  for (const auto &setting : settingsMap) {
    // Skip over the settings known to be used for initialization only
    if (IsSessionSetting(setting.first)) {
      continue;
    }

    ApplyRenderSetting(setting.first, setting.second);
  }
  /* The defaults of settings that are not authored (Automatic sampling pattern), and Simplify,
   * a session setting skipped above. */
  UpdateSampling();
  UpdateDicing();
  /* The default studio HDRI (forest), unless set above. */
  _renderParam->SetStudioLight(GetStudioLight(_settingsMap));

  const std::lock_guard<std::mutex> lock(LiveDelegatesMutex());
  LiveDelegates().insert(this);
  ++CreatedDelegateCount();
}

HdCyclesDelegate::~HdCyclesDelegate()
{
  const std::lock_guard<std::mutex> lock(LiveDelegatesMutex());
  LiveDelegates().erase(this);
}

int HdCyclesDelegate::SetViewportLightMix(const int enable, const char *weights)
{
  const std::lock_guard<std::mutex> lock(LiveDelegatesMutex());
  int viewports = 0;
  for (HdCyclesDelegate *delegate : LiveDelegates()) {
    HdCyclesSession *const session = delegate->_renderParam.get();
    if (!session->IsViewport()) {
      continue;
    }
    /* Both thread safe: the render pass takes them up at its next execute (as from the
     * display options, which also set them). */
    if (enable >= 0) {
      session->SetLightMix(enable != 0);
    }
    if (weights) {
      session->SetLightMixWeights(ParseLightMixWeights(weights));
    }
    ++viewports;
  }
  return viewports;
}

int HdCyclesDelegate::CreatedDelegates()
{
  const std::lock_guard<std::mutex> lock(LiveDelegatesMutex());
  return CreatedDelegateCount();
}

void HdCyclesDelegate::SetDrivers(const HdDriverVector &drivers)
{
  for (HdDriver *hdDriver : drivers) {
    if (hdDriver->name == HgiTokens->renderDriver && hdDriver->driver.IsHolding<Hgi *>()) {
      _hgi = hdDriver->driver.UncheckedGet<Hgi *>();
      break;
    }
  }
}

bool HdCyclesDelegate::IsDisplaySupported() const
{
#if defined(_WIN32) && defined(WITH_HYDRA_DISPLAY_DRIVER)
  return _hgi && _hgi->GetAPIName() == HgiTokens->OpenGL;
#else
  return false;
#endif
}

const TfTokenVector &HdCyclesDelegate::GetSupportedRprimTypes() const
{
  return kSupportedRPrimTypes;
}

const TfTokenVector &HdCyclesDelegate::GetSupportedSprimTypes() const
{
  return kSupportedSPrimTypes;
}

const TfTokenVector &HdCyclesDelegate::GetSupportedBprimTypes() const
{
  return kSupportedBPrimTypes;
}

HdRenderParam *HdCyclesDelegate::GetRenderParam() const
{
  return _renderParam.get();
}

HdResourceRegistrySharedPtr HdCyclesDelegate::GetResourceRegistry() const
{
  return HdResourceRegistrySharedPtr();
}

bool HdCyclesDelegate::IsPauseSupported() const
{
  return true;
}

bool HdCyclesDelegate::Pause()
{
  _renderParam->SetPause(true);
  return true;
}

bool HdCyclesDelegate::Resume()
{
  _renderParam->SetPause(false);
  return true;
}

HdRenderPassSharedPtr HdCyclesDelegate::CreateRenderPass(HdRenderIndex *index,
                                                         const HdRprimCollection &collection)
{
  /* The render pass sets the output driver of the session: make the real one now if a host
   * creates it before the first sync. */
  UpdateSession(true);
  _renderIndex = index;
  /* Frame rate of velocities, set before the render index was known (houdini:fps). */
  if (HdCyclesResyncSceneIndexPtr resyncSceneIndex = GetResyncSceneIndex()) {
    resyncSceneIndex->SetTimeCodesPerSecond(_renderParam->GetFramesPerSecond());
  }
  return HdRenderPassSharedPtr(new HdCyclesRenderPass(index, collection, _renderParam.get()));
}

HdInstancer *HdCyclesDelegate::CreateInstancer(HdSceneDelegate *delegate,
                                               const SdfPath &instancerId)
{
  UpdateSession();
  return new HdCyclesInstancer(delegate, instancerId);
}

void HdCyclesDelegate::DestroyInstancer(HdInstancer *instancer)
{
  delete instancer;
}

HdRprim *HdCyclesDelegate::CreateRprim(const TfToken &typeId, const SdfPath &rprimId)
{
  UpdateSession();
  if (GetSceneIndexObserverFlags() & OBSERVE_GEOMETRY) {
    return new HdCyclesHandleRprim(rprimId, this);
  }
  return CreateGeometry(typeId, rprimId);
}

HdRprim *HdCyclesDelegate::CreateGeometry(const TfToken &typeId, const SdfPath &rprimId)
{
  if (typeId == HdPrimTypeTokens->mesh) {
    return new HdCyclesMesh(rprimId);
  }
  if (typeId == HdPrimTypeTokens->basisCurves) {
    return new HdCyclesCurves(rprimId);
  }
  if (typeId == HdPrimTypeTokens->points) {
    return new HdCyclesPoints(rprimId);
  }
  if (typeId == HdPrimTypeTokens->particleField) {
    return new HdCyclesPoints(rprimId, true);
  }
#ifdef WITH_OPENVDB
  if (typeId == HdPrimTypeTokens->volume) {
    return new HdCyclesVolume(rprimId);
  }
#endif

  TF_CODING_ERROR("Unknown Rprim type %s", typeId.GetText());
  return nullptr;
}

void HdCyclesDelegate::DestroyRprim(HdRprim *rPrim)
{
  delete rPrim;
}

HdSprim *HdCyclesDelegate::CreateSprim(const TfToken &typeId, const SdfPath &sprimId)
{
  UpdateSession();
  if (typeId == HdPrimTypeTokens->camera) {
    return new HdCyclesCamera(sprimId);
  }
  if (typeId == HdPrimTypeTokens->material) {
    return new HdCyclesMaterial(sprimId);
  }
  if (typeId == HdPrimTypeTokens->cylinderLight) {
    return new HdCyclesCylinderLight(sprimId);
  }
  if (typeId == HdPrimTypeTokens->diskLight || typeId == HdPrimTypeTokens->distantLight ||
      typeId == HdPrimTypeTokens->domeLight || typeId == HdPrimTypeTokens->rectLight ||
      typeId == HdPrimTypeTokens->sphereLight)
  {
    return new HdCyclesLight(sprimId, typeId);
  }

  TF_CODING_ERROR("Unknown Sprim type %s", typeId.GetText());
  return nullptr;
}

HdSprim *HdCyclesDelegate::CreateFallbackSprim(const TfToken &typeId)
{
  return CreateSprim(typeId, SdfPath::EmptyPath());
}

void HdCyclesDelegate::DestroySprim(HdSprim *sPrim)
{
  delete sPrim;
}

HdBprim *HdCyclesDelegate::CreateBprim(const TfToken &typeId, const SdfPath &bprimId)
{
  UpdateSession();
  if (typeId == HdPrimTypeTokens->renderBuffer) {
    return new HdCyclesRenderBuffer(bprimId);
  }
  if (typeId == HdPrimTypeTokens->renderSettings) {
    return new HdCyclesRenderSettings(bprimId);
  }
#ifdef WITH_OPENVDB
  if (typeId == _tokens->openvdbAsset) {
    return new HdCyclesField(bprimId, typeId);
  }
#endif
#ifdef WITH_HOUDINI_VOLUMES
  if (typeId == _tokens->houdiniFieldAsset) {
    return new HdCyclesField(bprimId, typeId);
  }
#endif

  TF_CODING_ERROR("Unknown Bprim type %s", typeId.GetText());
  return nullptr;
}

HdBprim *HdCyclesDelegate::CreateFallbackBprim(const TfToken &typeId)
{
  return CreateBprim(typeId, SdfPath::EmptyPath());
}

void HdCyclesDelegate::DestroyBprim(HdBprim *bPrim)
{
  delete bPrim;
}

void HdCyclesDelegate::CommitResources(HdChangeTracker *tracker)
{
  TF_UNUSED(tracker);

  /* The scene index observer's materials when no geometry synced (HdCyclesGeometry::Sync syncs
   * them first), then its geometry, after the render index synced its prims. */
  if (_observer) {
    _observer->SyncMaterials();
    _observer->SyncGeometry();
  }

  /* HD_CYCLES_TIMING_LOCK: the scene lock waits of the prim syncs since the last commit. */
  static const bool timeLock = TfGetenvBool("HD_CYCLES_TIMING_LOCK", false);
  if (timeLock && _renderParam->lockWaits > 0) {
    printf(
        "hdCycles timing: sync waited %.3f ms for the scene lock (%d locks, max %.3f ms, "
        "thread %lu; commit thread %lu)\n",
        double(_renderParam->lockWaitUs.exchange(0)) / 1000.0,
        _renderParam->lockWaits.exchange(0),
        double(_renderParam->lockWaitMaxUs.exchange(0)) / 1000.0,
        _renderParam->lockWaitMaxThread.exchange(0),
        NativeThreadId());
  }
  if (timeLock) {
    /* Geometry::Type order. */
    static const char *const geometryTypes[] = {"mesh", "curves", "volume", "points"};
    for (int type = 0; type < 4; ++type) {
      HdCyclesSession::SyncHold &hold = _renderParam->syncHolds[type];
      const int syncs = hold.syncs.exchange(0);
      if (syncs > 0) {
        printf(
            "hdCycles timing: %s sync held the scene lock %.3f ms (%d syncs, max %.3f ms; "
            "%d staged %.3f ms before the lock)\n",
            geometryTypes[type],
            double(hold.heldUs.exchange(0)) / 1000.0,
            syncs,
            double(hold.heldMaxUs.exchange(0)) / 1000.0,
            hold.staged.exchange(0),
            double(hold.stagedUs.exchange(0)) / 1000.0);
      }
    }
    /* Viewport syncs that skipped their prim (CanDeferSync), and syncs of deferred prims that
     * SendResync() asked for, which then synced or were deferred again. */
    const int deferred = _renderParam->deferredSyncs.exchange(0);
    const int retried = _renderParam->deferredRetries.exchange(0);
    if (deferred > 0 || retried > 0) {
      printf("hdCycles timing: %d syncs deferred (scene locked), %d deferred syncs ran again\n",
             deferred,
             retried);
    }
  }

  /* The viewport's studio light stands on the stage's up axis, which may change with the stage. */
  if (_renderIndex && _renderParam->IsViewport() && _renderParam->GetOverrideLighting() == 3) {
    const TfToken upAxis = FindStageUpAxis(_renderIndex->GetTerminalSceneIndex());
    if (!upAxis.IsEmpty()) {
      _renderParam->SetStageUpAxis(upAxis);
    }
  }

  /* The locked work below only applies what prims and settings changed under a SceneLock (they
   * all lock: deleted nodes, lights, light linking, the world) and the COP images. Without such
   * a change, take no lock: the session thread may hold it for a whole scene update (BVH,
   * images), which would stall Houdini's UI thread on every redraw. */
  const bool locked = _renderParam->lockedSinceCommit || _copTexturesChanged;
  /* The viewport does not wait for the session thread's scene update, it retries at the next
   * sync (IsConverged stays false). Safe: until then the render shows the scene without this
   * commit's world and light linking update, and keeps deleted nodes a little longer, which
   * the next update replaces. Batch renders wait, they have no UI to keep responsive. */
  const bool tryLock = !_renderParam->session->params.background;
  if (locked) {
    const SceneLock lock(_renderParam.get(), tryLock);
    if (lock.OwnsLock()) {
      if (timeLock) {
        printf("hdCycles timing: commit waited %.3f ms for the scene lock (thread %lu)\n",
               lock.waitedMs,
               NativeThreadId());
        /* Its own lock is not a sync lock. */
        _renderParam->lockWaits = 0;
        _renderParam->lockWaitUs = 0;
        _renderParam->lockWaitMaxUs = 0;
        _renderParam->lockWaitMaxThread = 0;
      }
      CommitLocked(lock);
      /* Cleared locked, so that a SceneLock waiting for this one sets it again. */
      _renderParam->lockedSinceCommit = false;
    }
    else if (timeLock) {
      printf("hdCycles timing: commit deferred (scene locked)\n");
      /* Its own try lock is not a sync. */
      --_renderParam->deferredSyncs;
    }
    _renderParam->commitDeferred = !lock.OwnsLock();
  }

  _renderParam->rprimsResyncing = false;
  _renderParam->materialsResyncing = false;

  /* The settings that arrived during the sync can change the scene: the next sync commits it,
   * which the render waits for. */
  SetSyncThread(std::thread::id());
  if (_renderParam->lockedSinceCommit) {
    _renderParam->commitDeferred = true;
  }

  /* Requests of the prims just synced, for the next sync. */
  SendResync();
}

void HdCyclesDelegate::SetSyncThread(const std::thread::id thread)
{
  /* This thread, before the lock: other threads keep their settings from now on, so this only
   * waits for the one being set. */
  _syncThread = std::this_thread::get_id();
  std::unique_lock<std::recursive_mutex> lock(_syncMutex);
  std::vector<std::pair<TfToken, VtValue>> settings;
  settings.swap(_syncSettings);
  const bool reload = std::exchange(_syncReload, false);
  /* At the end of a sync other threads wait until these are applied: else a newer value of the
   * same setting could be applied before the one kept here. At the start they keep theirs. */
  if (thread == std::this_thread::get_id()) {
    lock.unlock();
  }
  for (const auto &[key, value] : settings) {
    ApplyRenderSetting(key, value);
  }
  if (reload) {
    InvokeCommand(_tokens->reloadTextures, HdCommandArgs());
  }
  _syncThread = thread;
}

void HdCyclesDelegate::CommitLocked(const SceneLock &lock)
{
  TF_UNUSED(lock);
#ifdef WITH_HOUDINI_IMAGES
  /* houdini:cop_texture_changed: convert the op: images again, through Houdini's resolver cache
   * again so that its viewport keeps watching their COPs, and update the shaders whose image file
   * changed. Only the op: images: this is set every frame of a time dependent COP, other images
   * would stat files and list UDIM directories each time. */
  if (_copTexturesChanged.exchange(false)) {
    HdCycles::ForgetHoudiniOpImages();
    const auto convertAgain = [](auto *image) {
      const ustring file = image->get_filename();
      if (!HdCycles::IsHoudiniOpImage(file.string())) {
        return false;
      }
      const ustring resolved(HdCycles::ResolveHoudiniImage(file.string()));
      if (resolved == file) {
        return false;
      }
      image->set_filename(resolved);
      image->handle.clear();
      return true;
    };
    bool changed = false;
    for (Shader *shader : lock.scene->shaders) {
      bool shaderChanged = false;
      for (ShaderNode *node : shader->graph->nodes) {
        if (node->type == ImageTextureNode::get_node_type()) {
          shaderChanged |= convertAgain(static_cast<ImageTextureNode *>(node));
        }
        else if (node->type == EnvironmentTextureNode::get_node_type()) {
          shaderChanged |= convertAgain(static_cast<EnvironmentTextureNode *>(node));
        }
      }
      if (shaderChanged) {
        shader->tag_update(lock.scene);
        RequestDisplacementResync(_renderParam.get(), shader);
        changed = true;
      }
    }
    if (changed) {
      ++_settingsVersion;
    }
  }
#endif

  _renderParam->UpdateScene();
}

void HdCyclesDelegate::SetTerminalSceneIndex(const HdSceneIndexBaseRefPtr &terminalSceneIndex)
{
  _observer.reset();
  if (GetSceneIndexObserverFlags() && terminalSceneIndex) {
    _observer = std::make_unique<HdCyclesSceneIndexObserver>(
        this, _renderParam.get(), terminalSceneIndex);
  }
}

/* Whether the render index has no dirty sprim or bprim to sync: render settings, cameras, and
 * the lights and materials the scene index observer does not own. */
static bool SprimsAndBprimsClean(HdRenderIndex &renderIndex, const HdRenderDelegate &delegate)
{
  HdChangeTracker &tracker = renderIndex.GetChangeTracker();
  for (const TfToken &type : delegate.GetSupportedSprimTypes()) {
    for (const SdfPath &id : renderIndex.GetSprimSubtree(type, SdfPath::AbsoluteRootPath())) {
      if (tracker.GetSprimDirtyBits(id) != HdChangeTracker::Clean) {
        return false;
      }
    }
  }
  for (const TfToken &type : delegate.GetSupportedBprimTypes()) {
    for (const SdfPath &id : renderIndex.GetBprimSubtree(type, SdfPath::AbsoluteRootPath())) {
      if (tracker.GetBprimDirtyBits(id) != HdChangeTracker::Clean) {
        return false;
      }
    }
  }
  return true;
}

/* Called at the start of HdRenderIndex::SyncAll, which syncs the prims SendResync() dirtied. */
void HdCyclesDelegate::Update()
{
  SetSyncThread(std::this_thread::get_id());
  UpdateSession(true);
  /* Restart the render with the synced prims. The session thread takes scene changes into the
   * running render without restarting it, which the render pass could miss. */
  if (_renderParam->resyncPending.exchange(false)) {
    ++_settingsVersion;
  }
  _renderParam->deferredPending = false;
  /* Not when the lights still wait for SendResync(). */
  if (!_renderParam->resyncLights) {
    _renderParam->LightMixLightsSynced();
  }
  if (_frameChanged.exchange(false)) {
    if (HdCyclesResyncSceneIndexPtr resyncSceneIndex = GetResyncSceneIndex()) {
      resyncSceneIndex->ResyncAnimatedSubsets();
    }
  }
  /* Before the render index syncs its prims: its materials see the lights synced here. The
   * observer's materials sync after the render index's lights and render settings
   * (SyncMaterials). */
  if (_observer) {
    const bool primsChanged = _observer->Process();
    /* Houdini's viewport runs SyncAll on a background thread but CommitResources on the UI
     * thread, which then waits for the scene lock while the session thread updates the scene
     * (light tree, BVH). So when no prim was added or removed and none of the render index's own
     * prims is dirty, sync the observer's materials and geometry here, on the sync thread like
     * Hydra 1.0 prims: nothing they sync after changes in this sync. */
    if (!primsChanged && _renderIndex && SprimsAndBprimsClean(*_renderIndex, *this)) {
      _observer->SyncMaterials();
      _observer->SyncGeometry();
    }
  }
}

void HdCyclesDelegate::ResyncLights()
{
  if (_renderIndex) {
    _renderParam->resyncLights = true;
  }
}

std::unique_lock<std::recursive_mutex> HdCyclesDelegate::TryLockSync()
{
  std::unique_lock<std::recursive_mutex> lock(_syncMutex, std::try_to_lock);
  const std::thread::id syncThread = _syncThread;
  if (lock && syncThread != std::thread::id() && syncThread != std::this_thread::get_id()) {
    lock.unlock();
  }
  return lock;
}

void HdCyclesDelegate::SendResync()
{
  if (!_renderIndex) {
    return;
  }
  const std::unique_lock<std::recursive_mutex> syncLock = TryLockSync();
  if (!syncLock) {
    return;
  }
  if (_renderParam->resyncLights.exchange(false)) {
    for (const TfToken &type : {HdPrimTypeTokens->cylinderLight,
                                HdPrimTypeTokens->diskLight,
                                HdPrimTypeTokens->distantLight,
                                HdPrimTypeTokens->domeLight,
                                HdPrimTypeTokens->rectLight,
                                HdPrimTypeTokens->sphereLight})
    {
      for (const SdfPath &id : _renderIndex->GetSprimSubtree(type, SdfPath::AbsoluteRootPath())) {
        _renderParam->DeferSync(id, type);
      }
      if (_observer) {
        for (const SdfPath &id : _observer->GetPaths(type)) {
          _renderParam->DeferSync(id, type);
        }
      }
    }
  }
  /* Checked before taking the requests: they stay queued until the scene index is found. */
  HdCyclesResyncSceneIndexPtr resyncSceneIndex = GetResyncSceneIndex();
  if (!resyncSceneIndex) {
    if (_renderParam->IsResyncing()) {
      TF_WARN("No Cycles resync scene index, changed render settings may need a render restart");
    }
    return;
  }
  const bool materials = _renderParam->resyncMaterials.exchange(false);
  const bool rprims = _renderParam->resyncRprims.exchange(false);
  const std::set<std::string> materialIds = _renderParam->TakeMaterialResyncs();
  const std::vector<std::pair<SdfPath, TfToken>> deferred = _renderParam->TakeDeferredSyncs();
  const std::set<std::string> rebinds = _renderParam->TakeRebinds();
  if (!(materials || rprims || !materialIds.empty() || !deferred.empty() || !rebinds.empty())) {
    return;
  }

  const SdfPath &root = SdfPath::AbsoluteRootPath();
  HdSceneIndexObserver::DirtiedPrimEntries entries;
  /* Materials of the scene index observer sync again through it, without a notice. */
  HdSceneIndexObserver::DirtiedPrimEntries observerEntries;
  const HdDataSourceLocatorSet materialLocators = {HdMaterialSchema::GetDefaultLocator()};
  if (materials) {
    for (const SdfPath &id : _renderIndex->GetSprimSubtree(HdPrimTypeTokens->material, root)) {
      entries.emplace_back(id, materialLocators);
    }
    if (_observer) {
      for (const SdfPath &id : _observer->GetPaths(HdPrimTypeTokens->material)) {
        observerEntries.emplace_back(id, materialLocators);
      }
    }
    _renderParam->materialsResyncing = true;
  }
  else {
    for (const std::string &material : materialIds) {
      /* A world material may not be synced yet: its first sync sees its world. */
      if (!SdfPath::IsValidPathString(material)) {
        continue;
      }
      const SdfPath id(material);
      if (_observer && _observer->FindMaterial(id)) {
        observerEntries.emplace_back(id, materialLocators);
      }
      else if (_renderIndex->GetSprim(HdPrimTypeTokens->material, id)) {
        entries.emplace_back(id, materialLocators);
      }
    }
  }
  if (rprims) {
    /* Transforms and points at the motion steps, and the primvars and volume fields shaders read
     * (the fields only dirty volumes).
     * shortcut: every rprim, also when one material reads new attributes; filter by the bound
     * materials if re-reading the primvars of big scenes gets slow. */
    const HdDataSourceLocatorSet locators = {HdXformSchema::GetDefaultLocator(),
                                             HdPrimvarsSchema::GetDefaultLocator(),
                                             HdVolumeFieldBindingSchema::GetDefaultLocator()};
    for (const SdfPath &id : _renderIndex->GetRprimSubtree(root)) {
      entries.emplace_back(id, locators);
    }
    const HdDataSourceLocatorSet cameraLocators = {HdXformSchema::GetDefaultLocator()};
    for (const SdfPath &id : _renderIndex->GetSprimSubtree(HdPrimTypeTokens->camera, root)) {
      entries.emplace_back(id, cameraLocators);
    }
    /* The rebuilt materials request an rprim sync for the attributes they read now, which this
     * sync does already: another one would re-read every rprim and restart the render again. */
    _renderParam->rprimsResyncing = true;
  }
  /* Prims whose sync found the scene locked (DeferSync). They keep their dirty bits themselves:
   * any locator syncs them again. Skips prims removed since. The scene index observer's lights
   * sync again through it, without a notice. */
  const HdDataSourceLocatorSet deferredLocators = {HdXformSchema::GetDefaultLocator()};
  /* HD_CYCLES_TIMING_LOCK: which deferred prims and materials are sent to sync again (the
   * first few), to tell a lost edit from one that was never deferred. */
  static const bool timeLock = TfGetenvBool("HD_CYCLES_TIMING_LOCK", false);
  std::string sentIds;
  int listed = 0;
  const auto listId = [&](const std::string &id) {
    if (++listed <= 8) {
      sentIds += " " + id;
    }
  };
  int sentDeferred = 0;
  for (const auto &[id, sprimType] : deferred) {
    const bool observed = _observer && _observer->Owns(id);
    if (observed || (sprimType.IsEmpty() ? _renderIndex->GetRprim(id) != nullptr :
                                           _renderIndex->GetSprim(sprimType, id) != nullptr))
    {
      (observed ? observerEntries : entries).emplace_back(id, deferredLocators);
      ++sentDeferred;
      if (timeLock) {
        listId(id.GetString());
      }
    }
  }
  /* Geometry bound again to a material back at the path it lost (RequestRebind). The scene index
   * observer's geometry through it, and also through the render index: the notice for its handle
   * rprim makes Houdini sync again. */
  const HdDataSourceLocatorSet bindingLocators = {HdMaterialBindingsSchema::GetDefaultLocator()};
  for (const std::string &path : rebinds) {
    if (!SdfPath::IsValidPathString(path)) {
      continue;
    }
    const SdfPath id(path);
    if (_observer && _observer->Owns(id)) {
      observerEntries.emplace_back(id, bindingLocators);
    }
    if (_renderIndex->GetRprim(id)) {
      entries.emplace_back(id, bindingLocators);
    }
  }
  if (timeLock && !(deferred.empty() && materialIds.empty())) {
    for (const std::string &material : materialIds) {
      listId(material);
    }
    printf(
        "hdCycles timing: resync sent for %d deferred prims (%d removed), %d material requests:"
        "%s%s\n",
        sentDeferred,
        int(deferred.size()) - sentDeferred,
        int(materialIds.size()),
        sentIds.c_str(),
        listed > 8 ? " ..." : "");
  }
  resyncSceneIndex->Resync(entries);
  if (!observerEntries.empty()) {
    _observer->Dirty(observerEntries);
  }
  /* One restart per round for the resync requests, none for deferred prims only. */
  if (materials || rprims || !materialIds.empty() || !rebinds.empty()) {
    _renderParam->resyncPending = true;
  }
  if (!deferred.empty()) {
    _renderParam->deferredPending = true;
  }
}

HdCyclesResyncSceneIndexPtr HdCyclesDelegate::GetResyncSceneIndex()
{
  if (!_resyncSceneIndex && _renderIndex) {
    _resyncSceneIndex = FindResyncSceneIndex(_renderIndex->GetTerminalSceneIndex());
  }
  /* Deferred syncs need it to be sent again (CanDeferSync). */
  _renderParam->resyncSceneIndexFound = bool(_resyncSceneIndex);
  return _resyncSceneIndex;
}

TfToken HdCyclesDelegate::GetMaterialBindingPurpose() const
{
  return HdTokens->full;
}

TfTokenVector HdCyclesDelegate::GetMaterialRenderContexts() const
{
  TfTokenVector contexts = {_tokens->cycles};
#ifdef WITH_HYDRA_MATERIALX
  contexts.insert(contexts.end(), MaterialXRenderContexts().begin(), MaterialXRenderContexts().end());
#endif
  return contexts;
}

/* This process, for Karma's render stats keys (hostname, system_time, system_memory). */
struct ProcessInfo {
  std::string hostname;
  double cpu = 0.0; /* User and system CPU seconds. */
  double sys = 0.0;
  int64_t memory = 0; /* Resident and peak resident bytes. */
  int64_t peakMemory = 0;
  double wallclock = 0.0; /* Seconds since the process started. */
};

static ProcessInfo GetProcessInfo()
{
  ProcessInfo info;
  char name[256] = "";
#ifdef _WIN32
  DWORD size = sizeof(name);
  GetComputerNameA(name, &size);
  FILETIME creation, exit, kernel, user;
  if (GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) {
    const auto seconds = [](const FILETIME &t) {
      return (double(t.dwHighDateTime) * 4294967296.0 + double(t.dwLowDateTime)) * 1e-7;
    };
    info.cpu = seconds(user);
    info.sys = seconds(kernel);
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    info.wallclock = seconds(now) - seconds(creation);
  }
  PROCESS_MEMORY_COUNTERS counters;
  if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
    info.memory = counters.WorkingSetSize;
    info.peakMemory = counters.PeakWorkingSetSize;
  }
#else
  gethostname(name, sizeof(name) - 1);
  struct rusage usage;
  if (getrusage(RUSAGE_SELF, &usage) == 0) {
    info.cpu = usage.ru_utime.tv_sec + usage.ru_utime.tv_usec * 1e-6;
    info.sys = usage.ru_stime.tv_sec + usage.ru_stime.tv_usec * 1e-6;
#  ifdef __APPLE__
    info.peakMemory = usage.ru_maxrss;
#  else
    info.peakMemory = int64_t(usage.ru_maxrss) * 1024;
#  endif
  }
  long pages = 0;
  long resident = 0;
  FILE *statm = fopen("/proc/self/statm", "r");
  if (statm) {
    if (fscanf(statm, "%ld %ld", &pages, &resident) == 2) {
      info.memory = int64_t(resident) * sysconf(_SC_PAGESIZE);
    }
    fclose(statm);
  }
  if (info.memory == 0) {
    info.memory = info.peakMemory;
  }
#endif
  /* Whole seconds (shortcut: no process start time with sub-second precision used off Windows). */
  if (info.wallclock <= 0.0) {
    info.wallclock = double(time(nullptr) - ArchGetAppLaunchTime());
  }
  info.hostname = name;
  return info;
}

/* Karma's object counts, light types and geometry counts of the render report, from the Cycles
 * scene: totals over the objects (instances included), unique over their geometry. Triangles
 * are counted after Cycles tessellated the meshes. */
static void CountScene(const Scene &scene,
                       VtDictionary &objectCounts,
                       VtDictionary &lightTypes,
                       VtDictionary &geometryCounts)
{
  using Count = std::pair<int64_t, int64_t>; /* total, unique */
  std::map<std::string, Count> objects = {{"camera", {1, 1}},
                                          {"polygonmesh", {}},
                                          {"subdivisionmesh", {}},
                                          {"curvemesh", {}},
                                          {"pointmesh", {}},
                                          {"volume", {}},
                                          {"light", {}}};
  std::map<std::string, int64_t> lights = {{"distant", 0},
                                           {"environment", 0},
                                           {"disk", 0},
                                           {"point", 0},
                                           {"rect", 0},
                                           {"sphere", 0}};
  std::map<std::string, Count> elements = {{"triangle", {}}, {"curve", {}}, {"point", {}}};
  std::set<const Geometry *> counted;
  for (const Object *object : scene.objects) {
    const Geometry *const geom = object->get_geometry();
    if (!geom) {
      continue;
    }
    const bool unique = counted.insert(geom).second;
    const char *type = "light";
    const char *element = nullptr;
    int64_t size = 0;
    switch (geom->geometry_type) {
      case Geometry::MESH: {
        const Mesh *const mesh = static_cast<const Mesh *>(geom);
        type = mesh->get_subdivision_type() == Mesh::SUBDIVISION_NONE ? "polygonmesh" :
                                                                         "subdivisionmesh";
        element = "triangle";
        size = mesh->num_triangles();
        break;
      }
      case Geometry::HAIR:
        type = "curvemesh";
        element = "curve";
        size = static_cast<const Hair *>(geom)->num_curves();
        break;
      case Geometry::POINTCLOUD:
        type = "pointmesh";
        element = "point";
        size = static_cast<const PointCloud *>(geom)->num_points();
        break;
      case Geometry::VOLUME:
        type = "volume";
        break;
      case Geometry::AREA_LIGHT:
        lights[static_cast<const AreaLight *>(geom)->get_ellipse() ? "disk" : "rect"]++;
        break;
      case Geometry::POINT_LIGHT:
      case Geometry::SPOT_LIGHT:
        lights[static_cast<const PointLight *>(geom)->get_radius() > 0.0f ? "sphere" : "point"]++;
        break;
      case Geometry::SUN_LIGHT:
        lights["distant"]++;
        break;
      case Geometry::BACKGROUND_LIGHT:
        lights["environment"]++;
        break;
    }
    objects[type].first++;
    objects[type].second += unique;
    if (element) {
      elements[element].first += size;
      elements[element].second += unique ? size : 0;
    }
  }
  const auto toDictionary = [](const std::map<std::string, Count> &counts) {
    VtDictionary dictionary;
    for (const auto &[name, count] : counts) {
      dictionary[name] = VtValue(VtDictionary{{"total", VtValue(count.first)},
                                              {"unique", VtValue(count.second)}});
    }
    return dictionary;
  };
  objectCounts = toDictionary(objects);
  geometryCounts = toDictionary(elements);
  lightTypes.clear();
  for (const auto &[name, count] : lights) {
    lightTypes[name] = VtValue(count);
  }
}

VtDictionary HdCyclesDelegate::GetRenderStats() const
{
  const Stats &stats = _renderParam->session->stats;
  const Progress &progress = _renderParam->session->progress;

  double totalTime;
  double renderTime;
  progress.get_time(totalTime, renderTime);
  const double fractionDone = progress.get_progress();

  std::string status;
  std::string substatus;
  progress.get_status(status, substatus);
  if (!substatus.empty()) {
    status += " | " + substatus;
  }

  Session *const session = _renderParam->session;
  /* The scheduler's sample count (RenderScheduler::set_sample_params). */
  const int samplesTotal = session->params.use_sample_subset ?
                               std::max(std::min(session->params.sample_subset_offset +
                                                     session->params.sample_subset_length,
                                                 session->params.samples) -
                                            session->params.sample_subset_offset,
                                        0) :
                               session->params.samples;
  const int samplesDone = std::min(progress.get_current_sample(), samplesTotal);
  /* Remaining time from the render time so far, like Blender's status bar. */
  const double remaining = (fractionDone > 0.0 && fractionDone < 1.0) ?
                               renderTime * (1.0 / fractionDone - 1.0) :
                               0.0;
  std::string device;
  if (session->device) {
    /* The first session has no device until the first sync: the one it is made with. A device
     * that failed is a dummy device with an error. */
    device = session->device->info.type == DEVICE_DUMMY && !progress.get_error() ?
                 _firstDevice :
                 DeviceDescription(session->device->info);
  }

  VtDictionary renderStats = {{"rendererName", VtValue("Cycles")},
                              {"rendererVersion",
                               VtValue(GfVec3i(CYCLES_VERSION_MAJOR,
                                               CYCLES_VERSION_MINOR,
                                               CYCLES_VERSION_PATCH))},
                              {"cyclesSamples",
                               VtValue(std::to_string(samplesDone) + " / " +
                                       std::to_string(samplesTotal))},
                              {"cyclesRemaining",
                               VtValue(remaining > 0.0 ? time_human_readable_from_seconds(remaining) :
                                                         std::string("-"))},
                              {"cyclesDevice", VtValue(device)},
                              {"percentDone", VtValue(floor_to_int(fractionDone * 100))},
                              {"fractionDone", VtValue(fractionDone)},
                              {"loadClockTime", VtValue(totalTime - renderTime)},
                              {"peakMemory", VtValue(stats.mem_peak.load())},
                              {"totalClockTime", VtValue(totalTime)},
                              {"totalMemory", VtValue(stats.mem_used.load())},
                              {"renderProgressAnnotation", VtValue(status)}};

  /* The render camera, under Karma's names for husk.metadata (UsdRenderers.json): OpenEXR
   * worldToCamera, worldToNDC, clipNear and clipFar, with Karma's values: camera space looks
   * along +Z, and NDC has x and y in -1..1 and depth in 0..1 (z of the projection remapped). */
  const HdCyclesSession::RenderCamera camera = _renderParam->GetRenderCamera();
  GfMatrix4d depth01(1.0);
  depth01[2][2] = depth01[3][2] = 0.5;
  renderStats["world_to_camera"] = VtValue(camera.worldToCamera *
                                           GfMatrix4d(GfVec4d(1.0, 1.0, -1.0, 1.0)));
  renderStats["world_to_screen"] = VtValue(camera.worldToCamera *
                                           _renderParam->GetProjectionMatrix() * depth01);
  renderStats["camera_near_far"] = VtValue(GfVec2d(camera.nearclip, camera.farclip));

  /* Karma's names for the stats, which husk's verbose report (cycles_stats.py), the render report
   * (renderstatsreport, from the image's husk:render_stats) and the image metadata read. */
  Scene *const scene = _renderParam->session->scene.get();
  const ProcessInfo process = GetProcessInfo();
  renderStats["percent_complete"] = VtValue(fractionDone * 100.0);
  renderStats["engine"] = VtValue(
      session->device ? Device::string_from_type(session->device->info.type) : std::string());
  renderStats["karma_version"] = VtValue(string_printf(
      "Cycles %d.%d.%d", CYCLES_VERSION_MAJOR, CYCLES_VERSION_MINOR, CYCLES_VERSION_PATCH));
  renderStats["hostname"] = VtValue(process.hostname);
  renderStats["cpu_brand"] = VtValue(system_cpu_brand_string());
  renderStats["username"] = VtValue(TfGetenv(
#ifdef _WIN32
      "USERNAME"
#else
      "USER"
#endif
      ));
  renderStats["threads"] = VtValue(TaskScheduler::max_concurrency());
  renderStats["system_time"] = VtValue(
      VtDictionary{{"wallclock", VtValue(totalTime)},
                   {"totaltime", VtValue(process.wallclock)},
                   {"cpu", VtValue(process.cpu)},
                   {"sys", VtValue(process.sys)}});
  renderStats["load_time"] = VtValue(VtDictionary{{"wallclock", VtValue(totalTime - renderTime)}});
  /* The process, as Karma's (peakMemory and totalMemory are what Cycles allocated). */
  renderStats["system_memory"] = VtValue(VtDictionary{{"current", VtValue(process.memory)},
                                                      {"peak", VtValue(process.peakMemory)}});
  /* Cycles does not count rays: zeros, which the render report's ray chart needs. */
  renderStats["ray_counts"] = VtValue(VtDictionary{{"primary", VtValue(0)},
                                                   {"occlusion", VtValue(0)},
                                                   {"light_geometry", VtValue(0)},
                                                   {"indirect", VtValue(0)},
                                                   {"probe", VtValue(0)},
                                                   {"total", VtValue(0)}});
  if (!camera.path.IsEmpty()) {
    renderStats["render_camera"] = VtValue(camera.path.GetString());
  }
  /* Read before the first pixel time: a reset in between clears that. */
  const unsigned int resets = _renderParam->GetConvergedResets();
  const double firstPixelTime = _renderParam->GetFirstPixelTime();
  if (firstPixelTime >= 0.0) {
    renderStats["ttfp"] = VtValue(firstPixelTime);
  }
  /* Counted once per final render, after its first pixels (meshes tessellated), when the session
   * does not update the scene. Empty tables in the viewport: the render report needs them. */
  {
    const std::lock_guard<std::mutex> lock(_sceneCountsMutex);
    if (session->params.background && firstPixelTime >= 0.0 && resets != _sceneCountsResets) {
      const std::unique_lock<thread_mutex> sceneLock(scene->mutex, std::try_to_lock);
      if (sceneLock.owns_lock()) {
        CountScene(*scene, _objectCounts, _lightTypes, _geometryCounts);
        _sceneCountsResets = resets;
      }
    }
    renderStats["object_counts"] = VtValue(_objectCounts);
    renderStats["geometry_counts"] = VtValue(_geometryCounts);
    if (!_lightTypes.empty()) {
      renderStats["light_types"] = VtValue(_lightTypes);
    }
  }
  renderStats["render_settings"] = VtValue(
      VtDictionary{{"samplesperpixel", VtValue(samplesTotal)},
                   {"pathtracedsamples", VtValue(samplesTotal)},
                   {"convergence_mode", VtValue(std::string("Path Traced"))}});

  /* The bound AOVs. A Cryptomatte layer is one entry under its base name, marked "cryptomatte",
   * so the render report shows its ranks (CryptoObject00, ...) as data layers, as Karma's. */
  VtArray<VtDictionary> aovBuffers;
  std::map<std::string, int64_t> cryptomatteBuffers;
  /* The image size, of the bound buffers: the camera's is not synced when husk starts the frame. */
  std::optional<GfVec2i> resolution;
  _renderParam->ForEachAovBinding([&](const HdRenderPassAovBinding &binding) {
    std::string name = binding.aovName.GetString();
    const auto setting = binding.aovSettings.find(TfToken("driver:parameters:aov:name"));
    if (setting != binding.aovSettings.end()) {
      name = VtValue::Cast<std::string>(setting->second).GetWithDefault(name);
    }
    const std::string source = HdCyclesSession::GetAovSourceName(binding).GetString();
    const HdRenderBuffer *const buffer = binding.renderBuffer;
    const int64_t memory = buffer ? int64_t(buffer->GetWidth()) * buffer->GetHeight() *
                                        HdDataSizeOfFormat(buffer->GetFormat()) :
                                    0;
    if (buffer && !resolution) {
      resolution = GfVec2i(buffer->GetWidth(), buffer->GetHeight());
    }
    const std::string base = TfStringTrimRight(name, "0123456789");
    if (base != name &&
        (string_startswith(source, "CryptoObject") || string_startswith(source, "CryptoMaterial") ||
         string_startswith(source, "CryptoAsset")))
    {
      cryptomatteBuffers[base] += memory;
      return;
    }
    aovBuffers.push_back(VtDictionary{{"name", VtValue(name)},
                                      {"source", VtValue(source)},
                                      {"memory", VtValue(memory)},
                                      {"cryptomatte", VtValue(false)}});
  });
  for (const auto &[name, memory] : cryptomatteBuffers) {
    aovBuffers.push_back(VtDictionary{{"name", VtValue(name)},
                                      {"source", VtValue(name)},
                                      {"memory", VtValue(memory)},
                                      {"cryptomatte", VtValue(true)}});
  }
  renderStats["aov_buffers"] = VtValue(aovBuffers);
  if (!resolution) {
    /* Before the first render: husk's resolution setting, else the camera's. */
    resolution = VtValue::Cast<GfVec2i>(GetRenderSetting(TfToken("resolution")))
                     .GetWithDefault(GfVec2i(scene->camera->get_full_width(),
                                             scene->camera->get_full_height()));
  }
  renderStats["resolution"] = VtValue(*resolution);

  /* Material translation warnings (MaterialWarning) for the viewport overlay and the image
   * metadata, which artists see rather than the console: the count (always, the overlay row) and,
   * when there are any, the count and the first messages (metadata, too long for the overlay). */
  std::vector<std::string> warnings;
  const size_t count = _renderParam->GetMaterialWarnings(warnings);
  renderStats["cyclesWarningCount"] = VtValue(int(count));
  if (count) {
    std::string text = std::to_string(count) + (count == 1 ? " warning: " : " warnings: ");
    for (size_t i = 0; i < warnings.size(); i++) {
      text += (i ? " | " : "") + warnings[i];
    }
    renderStats["cyclesWarnings"] = VtValue(count > warnings.size() ? text + " | ..." : text);
  }

  // Cryptomatte metadata of the specification, which husk writes into the image with the stats.
  // The refracted Cryptomatte has the same IDs, so the same manifests.
  const int cryptomatte = scene->film->get_cryptomatte_passes();
  const int cryptomatteRefract = scene->film->get_cryptomatte_refract_passes();
  if ((cryptomatte | cryptomatteRefract) != CRYPT_NONE) {
    const std::lock_guard<std::mutex> cacheLock(_cryptomatteMutex);
    thread_scoped_lock lock;
    if (resets != _cryptomatteResets) {
      /* husk writes them into the image: wait. The viewport polls on Houdini's UI thread, which
       * must not wait for a scene update: the last manifests until a poll after the first pixels
       * finds the scene unlocked. */
      if (session->params.background) {
        lock = thread_scoped_lock(scene->mutex);
      }
      else if (firstPixelTime >= 0.0) {
        lock = thread_scoped_lock(scene->mutex, std::try_to_lock);
      }
    }
    if (lock.owns_lock()) {
      _cryptomatteStats.clear();
      auto addLayer = [&](const string &name, const string &manifest) {
        const uint32_t hash = util_murmur_hash3(name.c_str(), name.length(), 0);
        const string prefix = string_printf("cryptomatte/%08x", hash).substr(0, 19) + "/";
        _cryptomatteStats[prefix + "name"] = VtValue(name);
        _cryptomatteStats[prefix + "hash"] = VtValue(string("MurmurHash3_32"));
        _cryptomatteStats[prefix + "conversion"] = VtValue(string("uint32_to_float32"));
        _cryptomatteStats[prefix + "manifest"] = VtValue(manifest);
      };
      for (const auto &[types, suffix] :
           {std::pair<int, const char *>(cryptomatte, ""),
            std::pair<int, const char *>(cryptomatteRefract, "Refract")})
      {
        if (types & CRYPT_OBJECT) {
          addLayer(string("CryptoObject") + suffix,
                   scene->object_manager->get_cryptomatte_objects(scene));
        }
        if (types & CRYPT_MATERIAL) {
          addLayer(string("CryptoMaterial") + suffix,
                   scene->shader_manager->get_cryptomatte_materials(scene));
        }
        if (types & CRYPT_ASSET) {
          addLayer(string("CryptoAsset") + suffix,
                   scene->object_manager->get_cryptomatte_assets(scene));
        }
      }
      /* Before the first pixels the scene can still change without another reset. */
      if (firstPixelTime >= 0.0) {
        _cryptomatteResets = resets;
      }
    }
    for (const auto &[key, value] : _cryptomatteStats) {
      renderStats[key] = value;
    }
  }

  /* Farm aborts, like Karma's Cancel Render on No Working GPU Devices and Redshift's Abort on
   * Missing Resources: husk stops with "Delegate fatal error" when huskErrorStatus is not 0. */
  const auto enabled = [&](const TfToken &key) {
    return VtValue::Cast<bool>(GetRenderSetting(key)).GetWithDefault(false);
  };
  std::string abortReason;
  if (enabled(HdCyclesRenderSettingsTokens->abortNoGpu) && session->device &&
      (session->device->info.type == DEVICE_CPU || progress.get_error()))
  {
    /* The device error through the progress, which locks it against the render threads. */
    abortReason = "no working GPU device (" +
                  (session->device->info.type == DEVICE_CPU ? device :
                                                              progress.get_error_message()) +
                  ")";
  }
  /* Whatever the options say: husk would save unfinished buffers, or those of the last frame. */
  if (abortReason.empty() && session->params.background && progress.get_error()) {
    abortReason = "render failed: " + progress.get_error_message();
  }
  if (abortReason.empty() && enabled(HdCyclesRenderSettingsTokens->abortMissingTexture)) {
    /* Don't wait for a scene update in progress, the next stats call checks again. */
    std::vector<std::string> files;
    bool locked = false;
    {
      const thread_scoped_lock lock(scene->mutex, std::try_to_lock);
      if (lock.owns_lock()) {
        files = GetTextureFiles(scene);
        locked = true;
      }
    }
    /* Files are checked outside the scene lock (slow network storage), again when they change. */
    const std::lock_guard<std::mutex> lock(_abortMutex);
    if (locked && files != _checkedTextures) {
      _missingTexture.clear();
      for (const std::string &file : files) {
        if (!path_exists(file)) {
          _missingTexture = file;
          break;
        }
      }
      _checkedTextures = std::move(files);
    }
    if (!_missingTexture.empty()) {
      abortReason = "missing texture " + _missingTexture;
    }
  }
  if (!abortReason.empty()) {
    renderStats["huskErrorStatus"] = VtValue(1);
    renderStats["renderProgressAnnotation"] = VtValue("Cycles abort: " + abortReason);
    /* Stats are polled while rendering: report the reason once. */
    if (!_abortReported.exchange(true)) {
      TF_RUNTIME_ERROR("Cycles render aborted: %s", abortReason.c_str());
      /* husk hides TF errors at every verbosity, the Cycles log reaches the farm log. */
      LOG_ERROR << "Cycles render aborted: " << abortReason;
    }
  }

  return renderStats;
}

HdAovDescriptor HdCyclesDelegate::GetDefaultAovDescriptor(const TfToken &name) const
{
  if (name == HdAovTokens->color) {
    HdFormat colorFormat = HdFormatFloat32Vec4;
    if (IsDisplaySupported()) {
      // Can use Cycles 'DisplayDriver' in OpenGL, but it only supports 'half4' format
      colorFormat = HdFormatFloat16Vec4;
    }

    return HdAovDescriptor(colorFormat, false, VtValue(GfVec4f(0.0f)));
  }
  if (name == HdAovTokens->depth) {
    return HdAovDescriptor(HdFormatFloat32, false, VtValue(1.0f));
  }
  if (name == HdAovTokens->normal) {
    return HdAovDescriptor(HdFormatFloat32Vec3, false, VtValue(GfVec3f(0.0f)));
  }
  if (name == HdAovTokens->primId || name == HdAovTokens->instanceId) {
    return HdAovDescriptor(HdFormatInt32, false, VtValue(-1));
  }

  const PassType type = HdCyclesSession::GetPassType(name);
  if (type != PASS_NONE) {
    switch (Pass::get_info(type).num_components) {
      case 1:
        return HdAovDescriptor(HdFormatFloat32, false, VtValue(0.0f));
      case 3:
        return HdAovDescriptor(HdFormatFloat32Vec3, false, VtValue(GfVec3f(0.0f)));
      case 4:
        return HdAovDescriptor(HdFormatFloat32Vec4, false, VtValue(GfVec4f(0.0f)));
      default:
        break;
    }
  }

  // Render vars are queried by prim name ("Normal", "DiffDir", ...); the pass comes from their
  // source name in the binding settings. Houdini leaves out AOVs without a valid descriptor.
  return HdAovDescriptor(HdFormatFloat32Vec3, false, VtValue(GfVec3f(0.0f)));
}

HdRenderSettingDescriptorList HdCyclesDelegate::GetRenderSettingDescriptors() const
{
  Scene *const scene = _renderParam->session->scene.get();

  HdRenderSettingDescriptorList descriptors;

  descriptors.push_back({
      "Time Limit",
      HdCyclesRenderSettingsTokens->timeLimit,
      VtValue(0.0),
  });
  descriptors.push_back({
      "Sample Count",
      HdCyclesRenderSettingsTokens->samples,
      VtValue(1024),
  });
  descriptors.push_back({
      "Sample Offset",
      HdCyclesRenderSettingsTokens->sampleOffset,
      VtValue(0),
  });

  for (const auto &[prefix, node] : GetSettingNodes(scene)) {
    for (const SocketType &socket : node->type->inputs) {
      if (socket.type == SocketType::NODE) {
        continue;
      }
      descriptors.push_back({socket.ui_name.string(),
                             TfToken(prefix + socket.name.string()),
                             GetNodeValue(node, socket)});
    }
  }

  return descriptors;
}

HdRenderSettingsMap HdCyclesDelegate::GetSessionSettings() const
{
  /* A thread count limits TBB in the whole process, which hangs Houdini with one thread: keep
   * the count the session was created with (all threads, unless husk set it). */
  HdRenderSettingsMap settings = _settingsMap;
  settings[HdCyclesRenderSettingsTokens->threads] = VtValue(_renderParam->session->params.threads);
  return settings;
}

void HdCyclesDelegate::UpdateSession(const bool sync)
{
  /* The first session has no device (see the constructor) until the first sync: the render index
   * and the host make prims (fallbacks, render buffers, the camera) before they send settings. */
  if (!sync && _renderParam->session->device->info.type == DEVICE_DUMMY) {
    return;
  }
  if (!_sessionOutdated.exchange(false)) {
    return;
  }
  /* A setting that arrived during the first sync, which put prims into the session. */
  if (!_renderParam->IsSessionUnused()) {
    TF_WARN("Cycles render settings of the session only apply to a new render");
    return;
  }

  const HdRenderSettingsMap sessionSettings = GetSessionSettings();
  const SessionParams params = GetSessionParams(sessionSettings);
  _renderParam->RecreateSession(params, GetSceneParams(sessionSettings, params));

  const HdRenderSettingsMap settings = _settingsMap;
  for (const auto &[key, value] : settings) {
    /* Settings from Karma are set again by their Karma settings. */
    if (!IsSessionSetting(key) && !_karmaFallbacks.count(key)) {
      ApplyRenderSetting(key, value);
    }
  }
  UpdateSampling();
  /* The new session has rendered nothing yet. */
  ++_settingsVersion;
}

void HdCyclesDelegate::SetRenderSetting(const PXR_NS::TfToken &key, const PXR_NS::VtValue &value)
{
  /* Every setting the host sends, with its value type: what a viewer tool sends (Render Region,
   * click-to-focus, Lighting) without a debugger. */
  static const bool debugSettings = TfGetenvBool("HD_CYCLES_DEBUG_SETTINGS", false);
  if (debugSettings) {
    LOG_WARNING << "HD_CYCLES_DEBUG_SETTINGS: " << key.GetString() << " ("
                << value.GetTypeName() << ") = " << TfStringify(value);
  }

#ifdef WITH_HOUDINI_IMAGES
  /* Houdini's viewport sets this when a COP read by an op: image changed (or the frame of a time
   * dependent one), which syncs no material (KNOWN_ISSUES #55). It sets it on its main thread,
   * also while a sync runs, and only then clears the changed COPs from its resolver cache (all of
   * them on frame changes): converting here read the stale raster, left the COP unwatched once
   * Houdini cleared it, and blocked the main thread on the scene. The next sync converts. */
  if (key == _tokens->houdiniCopTextureChanged) {
    _copTexturesChanged = true;
    return;
  }
#endif

  /* Houdini's viewport syncs on a background thread while its main thread can send settings. That
   * sync replaces the session and changes the prims that SendResync() below reads: set them after
   * it, in CommitResources() or the next Update() (Houdini syncs again on its main thread, and
   * commits that sync only). A sync that starts meanwhile waits for this in Update(). */
  const std::lock_guard<std::recursive_mutex> lock(_syncMutex);
  const std::thread::id syncThread = _syncThread;
  if (syncThread != std::thread::id() && syncThread != std::this_thread::get_id()) {
    /* Only the last value: a long sync can see many. */
    const auto it = std::find_if(_syncSettings.begin(),
                                 _syncSettings.end(),
                                 [&](const auto &setting) { return setting.first == key; });
    if (it != _syncSettings.end()) {
      it->second = value;
    }
    else {
      _syncSettings.emplace_back(key, value);
    }
    return;
  }
  ApplyRenderSetting(key, value);
}

void HdCyclesDelegate::ApplyRenderSetting(const TfToken &key, const VtValue &value)
{
  Scene *const scene = _renderParam->session->scene.get();
  Session *const session = _renderParam->session;
  const std::vector<float> motionTimes = _renderParam->GetMotionTimes();
  const bool motionBlur = scene->integrator->get_motion_blur();
  static const TfToken instanceArraysSetting("cycles:instance_arrays");
  static const TfToken instanceArrayMinSetting("cycles:instance_array_min");

  /* Houdini's viewport creates the render delegate without settings and sets them afterwards,
   * also the ones it restarts the delegate for, one at a time. While nothing uses the session,
   * UpdateSession() makes it again for all of them at once. */
  /* A value sent again restarts nothing, unless something else changed what it sets. */
  bool changed = false;
  /* Houdini sets the settings of a render settings prim that went away (display flag moved above
   * it) to empty values: they go back to their defaults, not to zero (zero film exposure renders
   * black). */
  {
    /* Houdini sets some on its background thread while it polls the render stats, which read
     * others (GetRenderSetting), on its main thread. */
    const std::lock_guard<std::mutex> lock(_settingsMutex);
    if (value.IsEmpty()) {
      changed = _settingsMap.erase(key) != 0;
    }
    else {
      /* UpdateSession() sets the same values again during a sync, while the host can read them on
       * another thread (GetRenderSetting): only write changes. */
      const auto it = _settingsMap.find(key);
      if (it == _settingsMap.end() || it->second != value) {
        _settingsMap[key] = value;
        changed = true;
      }
    }
  }
  /* Karma settings only set the Cycles settings they are a fallback for. */
  if (TfStringStartsWith(key.GetString(), "karma:")) {
    /* Karma Texture Baker's normal ranges and world space axes. Output only: restart the render,
     * so a finished one gets them too. */
    static const TfToken imageFilter("karma:global:imagefilter");
    if (key == imageFilter &&
        _renderParam->SetBakeShifts(ParseBakeShifts(GetStringSetting(value, ""))))
    {
      ++_settingsVersion;
    }
    if (key == imageFilter) {
      const bool holdoutShadowAlpha = HasHoldoutShadowFilter(GetStringSetting(value, ""));
      if (_renderParam->holdoutShadowAlpha.exchange(holdoutShadowAlpha) != holdoutShadowAlpha) {
        /* Read when the passes are made. */
        _renderParam->denoiseAovsChanged = true;
      }
      _renderParam->SetDenoiseAovs(DenoiseFilterAovs(GetStringSetting(value, "")));
    }
    WarnUnsupportedKarmaSetting(key, value);
    /* Karma's Exclude Holdouts of deep output, also when set after the products. */
    if (key == _tokens->karmaDcmExcludeHoldouts) {
      const auto products = _settingsMap.find(_tokens->delegateRenderProducts);
      if (products != _settingsMap.end()) {
        ApplyRenderSetting(_tokens->delegateRenderProducts, VtValue(products->second));
      }
    }
    if (IsKarmaFakeCausticsSetting(key)) {
      _renderParam->SetFakeCaustics(GetFakeCausticsSettings(_settingsMap));
      SendResync();
    }
    ApplyKarmaFallbacks(key);
    return;
  }
  /* Authored or unset: no longer from Karma (unset gets Karma's value again at the end). */
  _karmaFallbacks.erase(key);
  if (key == HdCyclesRenderSettingsTokens->curveShape) {
    UpdateKarmaObjectStyles();
  }
  if (!value.IsEmpty()) {
    WarnUnknownCyclesSetting(scene, key);
  }
  /* Simplify also gates the Max Subdivision of meshes, which needs no new session. */
  if (key == HdCyclesRenderSettingsTokens->useSimplify) {
    UpdateDicing();
  }
  if (IsSessionSetting(key)) {
    if (key == HdCyclesRenderSettingsTokens->threads) {
      SetViewportCpuThreads(*_renderParam, _settingsMap);
    }
    /* The first session, which has no device, is made at the first sync from all settings. */
    if (session->device->info.type == DEVICE_DUMMY) {
      _sessionOutdated = true;
      return;
    }
    const HdRenderSettingsMap settings = GetSessionSettings();
    const SessionParams params = GetSessionParams(settings);
    const SceneParams sceneParams = GetSceneParams(settings, params);
    if (!session->params.modified(params) && !scene->params.modified(sceneParams)) {
      return;
    }
    if (_renderIndex || !_renderParam->IsSessionUnused()) {
      TF_WARN("Cycles render setting %s only applies to a new render", key.GetText());
      return;
    }
    _sessionOutdated = true;
    return;
  }

  const bool fastGiAuthored = _settingsMap.count(HdCyclesRenderSettingsTokens->fastGi) ||
                              _settingsMap.count(HdCyclesRenderSettingsTokens->fastGiMethod) ||
                              _settingsMap.count(HdCyclesRenderSettingsTokens->aoBounces) ||
                              _settingsMap.count(HdCyclesRenderSettingsTokens->aoFactor);
  if (key == HdCyclesRenderSettingsTokens->stageMetersPerUnit) {
    _renderParam->SetStageMetersPerUnit(
        VtValue::Cast<double>(value).GetWithDefault(_renderParam->GetStageMetersPerUnit()));
  }
  else if (key == HdCyclesRenderSettingsTokens->stageUpAxis) {
    _renderParam->SetStageUpAxis(
      VtValue::Cast<TfToken>(value).GetWithDefault(_renderParam->GetStageUpAxis()));
  }
  else if (key == HdCyclesRenderSettingsTokens->timeLimit) {
    const double timeLimit = value.IsEmpty() ? SessionParams().time_limit :
                                               VtValue::Cast<double>(value).GetWithDefault(
                                                   session->params.time_limit);
    /* Only a reset continues a render that stopped at the old limit. */
    if (timeLimit != session->params.time_limit) {
      session->set_time_limit(timeLimit);
      ++_settingsVersion;
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->samples) {
    static const int max_samples = Integrator::MAX_SAMPLES;
    int samples = value.IsEmpty() ?
                      SessionParams().samples :
                      VtValue::Cast<int>(value).GetWithDefault(session->params.samples);
    samples = std::min(std::max(1, samples), max_samples);
    /* Only a reset continues a render that adaptive sampling finished, or shows the new samples
     * of one that rendered all the old ones. */
    if (samples != session->params.samples) {
      session->set_samples(samples);
      ++_settingsVersion;
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->sampleOffset) {
    SetSampleSubset(session, _settingsMap);
    _settingsVersion += changed;
  }
  else if (key == HdCyclesRenderSettingsTokens->dataWindowNDC) {
    /* Houdini's Render Region tool sets it in the viewport: render the new region (the render
     * pass reads it). */
    _settingsVersion += changed;
  }
  else if (key == HdCyclesRenderSettingsTokens->viewerMouseClick) {
    /* Click-to-focus (Houdini's Render Region tool): the clicked pixel, none when unset.
     * shortcut: the value type and pixel convention are unverified (GfVec2i of the render
     * buffers, y up, assumed; other 2-vectors are rounded); check with HD_CYCLES_DEBUG_SETTINGS
     * in the viewport. */
    GfVec2d click(-1.0);
    if (value.IsHolding<GfVec2i>()) {
      click = GfVec2d(value.UncheckedGet<GfVec2i>());
    }
    else if (value.IsHolding<GfVec2f>()) {
      click = GfVec2d(value.UncheckedGet<GfVec2f>());
    }
    else if (value.IsHolding<GfVec2d>()) {
      click = value.UncheckedGet<GfVec2d>();
    }
    _renderParam->SetFocus(make_int2(int(std::floor(click[0])), int(std::floor(click[1]))));
  }
  else if (key == HdCyclesRenderSettingsTokens->houdiniViewport) {
    _renderParam->SetViewport(VtValue::Cast<bool>(value).GetWithDefault(false));
    /* Houdini redraws a viewport render that has not converged about every 0.2 s: show new
     * samples at each redraw, instead of every 2 s after a few seconds. */
    session->params.max_display_update_interval = _renderParam->IsViewport() ? 0.2 : 0.0;
    session->params.use_auto_tile = !_renderParam->IsViewport();
    /* The session was created before this setting arrived: the devices read the growth flag
     * when they first allocate integrator states, so set it there too (see GetSessionParams). */
    session->params.use_gpu_concurrent_states_growth = !_renderParam->IsViewport();
    session->device->use_gpu_concurrent_states_growth =
        session->params.use_gpu_concurrent_states_growth;
    session->device->foreach_device([&](Device *renderDevice) {
      renderDevice->use_gpu_concurrent_states_growth =
          session->params.use_gpu_concurrent_states_growth;
    });
    /* Runs again for each new session, which is created before this setting arrives. */
    SetViewportCpuThreads(*_renderParam, _settingsMap);
    /* Pixel Size and Simplify's Texture Resolution differ in the viewport: set one again when
     * it came before this setting, which compares all session settings. */
    for (const TfToken &setting :
         {HdCyclesRenderSettingsTokens->pixelSize, HdCyclesRenderSettingsTokens->useSimplify})
    {
      const auto it = _settingsMap.find(setting);
      if (it != _settingsMap.end()) {
        const VtValue settingValue = it->second;
        ApplyRenderSetting(setting, settingValue);
        break;
      }
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->houdiniFps) {
    const double fps = _renderParam->GetFramesPerSecond();
    _renderParam->SetFramesPerSecond(VtValue::Cast<double>(value).GetWithDefault(0.0));
    /* Velocities move points by the frame rate. */
    if (HdCyclesResyncSceneIndexPtr resyncSceneIndex = GetResyncSceneIndex()) {
      resyncSceneIndex->SetTimeCodesPerSecond(_renderParam->GetFramesPerSecond());
    }
    if (_renderParam->GetFramesPerSecond() != fps) {
      _renderParam->RequestResync(false, true);
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->disableMotionBlur ||
           key == HdCyclesRenderSettingsTokens->instantaneousShutter)
  {
    /* instantaneousShutter is the deprecated UsdRenderSettings name of disableMotionBlur. */
    const auto get = [&](const TfToken &setting) {
      const auto it = _settingsMap.find(setting);
      return it != _settingsMap.end() && VtValue::Cast<bool>(it->second).GetWithDefault(false);
    };
    _renderParam->SetMotionBlurDisabled(get(HdCyclesRenderSettingsTokens->disableMotionBlur) ||
                                        get(HdCyclesRenderSettingsTokens->instantaneousShutter));
  }
  else if (key == HdCyclesRenderSettingsTokens->disableDepthOfField) {
    const bool disabled = VtValue::Cast<bool>(value).GetWithDefault(false);
    /* Camera only: restart the render, so a finished one gets it too. */
    if (_renderParam->depthOfFieldDisabled.exchange(disabled) != disabled) {
      ++_settingsVersion;
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->motionSteps) {
    _renderParam->SetMotionSteps(VtValue::Cast<int>(value).GetWithDefault(1));
  }
  else if (key == HdCyclesRenderSettingsTokens->dicingRate ||
           key == HdCyclesRenderSettingsTokens->previewDicingRate ||
           key == HdCyclesRenderSettingsTokens->maxSubdivisions ||
           key == HdCyclesRenderSettingsTokens->offscreenDicingScale ||
           key == HdCyclesRenderSettingsTokens->dicingCamera ||
           key == HdCyclesRenderSettingsTokens->simplifySubdivision ||
           key == HdCyclesRenderSettingsTokens->simplifySubdivisionRender ||
           key == HdCyclesRenderSettingsTokens->volumeResolution ||
           key == HdCyclesRenderSettingsTokens->useCameraCull ||
           key == HdCyclesRenderSettingsTokens->useDistanceCull ||
           key == HdCyclesRenderSettingsTokens->cameraCullMargin ||
           key == HdCyclesRenderSettingsTokens->distanceCullMargin)
  {
    UpdateDicing();
  }
  else if (key == instanceArraysSetting || key == instanceArrayMinSetting) {
    const auto get = [&](const TfToken &setting, const auto fallback) {
      const auto it = _settingsMap.find(setting);
      return it == _settingsMap.end() ?
                 fallback :
                 VtValue::Cast<decltype(fallback)>(it->second).GetWithDefault(fallback);
    };
    /* The prototypes build their objects again in the other kind. */
    if (_renderParam->SetInstanceArrays(get(instanceArraysSetting, true),
                                        std::max(1, get(instanceArrayMinSetting, 1024))))
    {
      _renderParam->RequestResync(false, true);
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->samplingPattern ||
           key == HdCyclesRenderSettingsTokens->scramblingDistance ||
           key == HdCyclesRenderSettingsTokens->seed ||
           key == HdCyclesRenderSettingsTokens->autoScramblingDistance ||
           key == HdCyclesRenderSettingsTokens->previewScramblingDistance ||
           key == HdCyclesRenderSettingsTokens->usePreviewAdaptiveSampling ||
           key == HdCyclesRenderSettingsTokens->previewAdaptiveThreshold ||
           key == HdCyclesRenderSettingsTokens->previewAdaptiveMinSamples ||
           key == HdCyclesRenderSettingsTokens->useAnimatedSeed ||
           key == HdCyclesRenderSettingsTokens->houdiniFrame)
  {
    /* Set from all of them by UpdateSampling() below. */
  }
  else if (key == HdCyclesRenderSettingsTokens->denoisingTemporal) {
    /* Set with the frame below. */
  }
  else if (key == HdCyclesRenderSettingsTokens->denoisingDlssFinal ||
           key == HdCyclesRenderSettingsTokens->denoisingDlssFinalUpscale ||
           IsUpscalerSetting(key))
  {
    /* Read by UpdateDenoiser() below. */
  }
  else if (key == HdCyclesRenderSettingsTokens->denoisingDlssFinalUpscaleFilter) {
    /* Read by HdCyclesRenderPass with the jitter of each frame. */
  }
  else if (key == HdCyclesRenderSettingsTokens->materialOverride) {
    _renderParam->SetMaterialOverride(GetStringSetting(value, ""));
  }
  else if (key == HdCyclesRenderSettingsTokens->fakeCaustics) {
    _renderParam->SetFakeCaustics(GetFakeCausticsSettings(_settingsMap));
  }
  else if (TfStringStartsWith(key.GetString(), "cycles:outline:")) {
    _renderParam->SetOutlines(GetOutlineSettings(_settingsMap));
  }
  else if (key == _tokens->viewportLightMix) {
    /* On or off makes or removes the light group passes: one restart. */
    if (_renderParam->SetLightMix(VtValue::Cast<bool>(value).GetWithDefault(false))) {
      ++_settingsVersion;
    }
  }
  else if (key == _tokens->viewportLightMixWeights) {
    /* No restart now: the render pass shows them (HdCyclesSession::LightMixPending), and gives
     * them to the lights once the edits settle (one restart, ApplyLightMixScene). */
    _renderParam->SetLightMixWeights(ParseLightMixWeights(GetStringSetting(value, "")));
  }
  else if (TfStringStartsWith(key.GetString(), "cycles:viewport_studio_")) {
    _renderParam->SetStudioLight(GetStudioLight(_settingsMap));
    _settingsVersion += changed;
  }
  else if (key == HdCyclesRenderSettingsTokens->overrideLighting ||
           key == HdCyclesRenderSettingsTokens->lightingMode)
  {
    const auto it = std::find(std::begin(OverrideLightingModes),
                              std::end(OverrideLightingModes),
                              GetStringSetting(value, ""));
    /* Or the mode's index, as cycles:fake_caustics and Karma's int. */
    const int index = VtValue::Cast<int>(value).GetWithDefault(0);
    const int mode = it != std::end(OverrideLightingModes) ?
                         int(it - std::begin(OverrideLightingModes)) :
                     index >= 0 && index < 4 ? index :
                                               0;
    const bool wasOff = _renderParam->GetOverrideLighting() == 0;
    if (key == HdCyclesRenderSettingsTokens->lightingMode) {
      _renderParam->SetViewportLighting(ViewportLightingMode(value));
      _settingsVersion += changed;
    }
    else {
      _renderParam->SetOverrideLighting(mode);
    }
    /* The lights read the mode in their sync (zero strength while overridden). */
    if (wasOff != (_renderParam->GetOverrideLighting() == 0)) {
      ResyncLights();
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->bakeObject ||
           key == HdCyclesRenderSettingsTokens->bakeInstance ||
           key == HdCyclesRenderSettingsTokens->bakeUVMap ||
           key == HdCyclesRenderSettingsTokens->bakeSelectedToActive ||
           key == HdCyclesRenderSettingsTokens->bakeSource ||
           key == HdCyclesRenderSettingsTokens->bakeCageObject ||
           key == HdCyclesRenderSettingsTokens->bakeCageExtrusion ||
           key == HdCyclesRenderSettingsTokens->bakeMaxRayDistance ||
           key == HdCyclesRenderSettingsTokens->bakeUdim)
  {
    const auto get = [&](const TfToken &setting) {
      const auto it = _settingsMap.find(setting);
      return it == _settingsMap.end() ? VtValue() : it->second;
    };
    const auto getFloat = [&](const TfToken &setting) {
      return std::max(0.0f, VtValue::Cast<float>(get(setting)).GetWithDefault(0.0f));
    };
    BakeSettings bake;
    bake.object = GetStringSetting(get(HdCyclesRenderSettingsTokens->bakeObject), "");
    bake.instance = std::max(
        0, VtValue::Cast<int>(get(HdCyclesRenderSettingsTokens->bakeInstance)).GetWithDefault(0));
    bake.uvMap = GetStringSetting(get(HdCyclesRenderSettingsTokens->bakeUVMap), "");
    bake.selectedToActive =
        VtValue::Cast<bool>(get(HdCyclesRenderSettingsTokens->bakeSelectedToActive))
            .GetWithDefault(false);
    bake.sources = GetStringSetting(get(HdCyclesRenderSettingsTokens->bakeSource), "");
    bake.cage = GetStringSetting(get(HdCyclesRenderSettingsTokens->bakeCageObject), "");
    bake.cageExtrusion = getFloat(HdCyclesRenderSettingsTokens->bakeCageExtrusion);
    bake.maxRayDistance = getFloat(HdCyclesRenderSettingsTokens->bakeMaxRayDistance);
    bake.udim = std::max(
        1001,
        VtValue::Cast<int>(get(HdCyclesRenderSettingsTokens->bakeUdim)).GetWithDefault(1001));
    _renderParam->SetBake(bake);
  }
  else if (key == HdCyclesRenderSettingsTokens->bakeNormalSpace) {
    const std::string space = GetStringSetting(value, "tangent");
    const int bakeNormalSpace = space == "world" ? 0 : space == "object" ? 1 : 2;
    /* Output only: restart the render, so a finished one gets it too. */
    if (_renderParam->bakeNormalSpace.exchange(bakeNormalSpace) != bakeNormalSpace) {
      ++_settingsVersion;
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->bakeNormalR ||
           key == HdCyclesRenderSettingsTokens->bakeNormalG ||
           key == HdCyclesRenderSettingsTokens->bakeNormalB)
  {
    static const std::string axes[] = {"pos_x", "pos_y", "pos_z", "neg_x", "neg_y", "neg_z"};
    const int channel = key == HdCyclesRenderSettingsTokens->bakeNormalR ? 0 :
                        key == HdCyclesRenderSettingsTokens->bakeNormalG ? 1 :
                                                                           2;
    const std::string axis = GetStringSetting(value, axes[channel]);
    const auto found = std::find(std::begin(axes), std::end(axes), axis);
    const int index = found != std::end(axes) ? int(found - std::begin(axes)) : channel;
    /* Output only: restart the render, so a finished one gets it too. */
    if (_renderParam->bakeNormalSwizzle[channel].exchange(index) != index) {
      ++_settingsVersion;
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->bakeMargin) {
    const int bakeMargin = std::max(0, VtValue::Cast<int>(value).GetWithDefault(16));
    /* Output only: restart the render, so a finished one gets it too. */
    if (_renderParam->bakeMargin.exchange(bakeMargin) != bakeMargin) {
      ++_settingsVersion;
    }
  }
  else if (key == HdCyclesRenderSettingsTokens->shutterOpen ||
           key == HdCyclesRenderSettingsTokens->shutterClose)
  {
    _renderParam->SetShutterSetting(
        key == HdCyclesRenderSettingsTokens->shutterClose,
        value.IsEmpty() ? std::nullopt :
                          std::optional<float>(VtValue::Cast<double>(value).GetWithDefault(0.0)));
  }
  else if (key == _tokens->delegateRenderProducts) {
    /* Karma's checkpoint product, or ours (rm38d). Off unless one is authored. Karma's defaults
     * for missing properties; a save frequency <= 0 writes none but still resumes. */
    HdCyclesSession::Checkpoint checkpoint;
    const std::vector<HdAovSettingsMap> products = GetDelegateRenderProducts(value);
    for (const HdAovSettingsMap &product : products) {
      const std::string type = GetStringSetting(GetProductValue(product, _tokens->productType),
                                                "");
      if (type != "cycles:checkpoint" && type != "karma:checkpoint") {
        continue;
      }
      if (!checkpoint.path.empty()) {
        static std::once_flag warned;
        std::call_once(warned, [] {
          LOG_WARNING << "Several checkpoint render products, using the first one";
        });
        break;
      }
      checkpoint.path = GetStringSetting(GetProductValue(product, _tokens->productName), "");
      checkpoint.interval = std::max(
          0.0,
          VtValue::Cast<double>(GetProductValue(product, _tokens->saveFrequency))
              .GetWithDefault(60.0));
      checkpoint.resume = VtValue::Cast<bool>(GetProductValue(product, _tokens->resume))
                              .GetWithDefault(true);
    }
    _renderParam->SetCheckpoint(checkpoint);

    /* A deep product: ours, Karma's Deep Camera Map or USD's deep raster. Off unless one is
     * authored. Its deep_* properties in any namespace, else 8 slots, a relative depth tolerance
     * of 1e-3, world volumes binned down to 3 mean free paths and holdouts in the deep samples
     * unless Karma's render setting leaves them out. */
    HdCyclesSession::DeepOutput deep;
    for (const HdAovSettingsMap &product : products) {
      const std::string type = GetStringSetting(GetProductValue(product, _tokens->productType),
                                                "");
      if (type != "cycles:deep" && type != "karma:deep" && type != "deepRaster") {
        continue;
      }
      if (deep.slots > 0) {
        static std::once_flag warned;
        std::call_once(warned,
                       [] { LOG_WARNING << "Several deep render products, using the first one"; });
        break;
      }
      deep.path = GetStringSetting(GetProductValue(product, _tokens->productName), "");
      deep.slots = std::clamp(
          VtValue::Cast<int>(GetProductValue(product, _tokens->deepSlots)).GetWithDefault(8),
          1,
          64);
      const VtValue tolerance = GetProductValue(product, _tokens->deepZTolerance);
      deep.zTolerance = std::max(1e-6f, VtValue::Cast<float>(tolerance).GetWithDefault(1e-3f));
      /* Karma's DCM Z-Bias merges samples within an absolute depth, unless a tolerance is set. */
      if (tolerance.IsEmpty()) {
        deep.zBias = std::max(
            0.0f,
            VtValue::Cast<float>(GetProductValue(product, _tokens->dcmzbias)).GetWithDefault(0.0f));
      }
      deep.colorOpacity =
          VtValue::Cast<int>(GetProductValue(product, _tokens->dcmofsize)).GetWithDefault(1) == 3;
      deep.worldDepth = VtValue::Cast<float>(GetProductValue(product, _tokens->deepWorldDepth))
                            .GetWithDefault(3.0f);
      deep.sourceColorSpace = GetProductColorSpace(product, _tokens->sourceColorspace);
      deep.outputColorSpace = GetProductColorSpace(product, _tokens->outputColorspace);
      const auto karmaExclude = _settingsMap.find(_tokens->karmaDcmExcludeHoldouts);
      deep.excludeHoldouts =
          VtValue::Cast<bool>(GetProductValue(product, _tokens->deepExcludeHoldouts))
              .GetWithDefault(karmaExclude != _settingsMap.end() &&
                              VtValue::Cast<bool>(karmaExclude->second).GetWithDefault(false));
    }
    /* The output driver writes the file at the end of a render: a frame of a sequence in which
     * nothing else changes needs one too. */
    if (deep.slots > 0 && !_renderParam->IsViewport() &&
        deep.path != _renderParam->GetDeepOutput().path)
    {
      ++_settingsVersion;
    }
    _renderParam->SetDeepOutput(deep);
  }
  else if (key == HdCyclesRenderSettingsTokens->transparentBackground) {
    _renderParam->SetTransparentBackground(
        value.IsEmpty() ? std::nullopt :
                          std::optional<bool>(VtValue::Cast<bool>(value).GetWithDefault(false)));
    _settingsVersion += changed;
  }
  else if (key == HdCyclesRenderSettingsTokens->fastGi ||
           key == HdCyclesRenderSettingsTokens->fastGiMethod ||
           key == HdCyclesRenderSettingsTokens->aoBounces ||
           key == HdCyclesRenderSettingsTokens->aoFactor)
  {
    if (key == HdCyclesRenderSettingsTokens->fastGi) {
      _fastGi = VtValue::Cast<bool>(value).GetWithDefault(false);
    }
    else if (key == HdCyclesRenderSettingsTokens->fastGiMethod) {
      _fastGiMethod = GetStringSetting(value, "replace");
    }
    else if (key == HdCyclesRenderSettingsTokens->aoBounces) {
      _aoBounces = VtValue::Cast<int>(value).GetWithDefault(1);
    }
    else {
      _aoFactor = VtValue::Cast<float>(value).GetWithDefault(1.0f);
    }
    /* Like Blender: Replace uses AO instead of indirect light after the bounces, Add adds AO to
     * diffuse surfaces. Cycles has no bounces without the replace factor. */
    const bool add = _fastGiMethod == "add";
    const float factor = _fastGi ? _aoFactor : 0.0f;
    Integrator *const integrator = scene->integrator;
    const std::vector<const SocketType *> sockets = {
        integrator->type->find_input(ustring("ao_factor")),
        integrator->type->find_input(ustring("ao_additive_factor")),
        integrator->type->find_input(ustring("ao_bounces"))};
    const std::unique_ptr<Node> scratch = integrator->type->create(integrator->type);
    if (fastGiAuthored) {
      Integrator &ao = static_cast<Integrator &>(*scratch);
      ao.set_ao_factor(add ? 0.0f : factor);
      ao.set_ao_additive_factor(add ? factor : 0.0f);
      ao.set_ao_bounces(_fastGi ? _aoBounces : 0);
    }
    else {
      /* The last Fast GI setting was removed: the authored sockets count again. */
      for (const SocketType *socket : sockets) {
        const auto it = _settingsMap.find(TfToken("cycles:integrator:" + socket->name.string()));
        if (it != _settingsMap.end()) {
          SetNodeValue(scratch.get(), *socket, it->second);
        }
      }
    }
    changed |= CopyChangedSockets(_renderParam.get(), integrator, *scratch, sockets);
    _settingsVersion += changed;
  }
  else {
    ustring socketName;
    if (Node *const node = FindSettingNode(scene, key.GetString(), socketName)) {
      /* The Fast GI settings set the AO sockets when authored, in any order. Without them, the
       * sockets authored by older Cycles render settings still apply. */
      const bool fastGiSocket = node == scene->integrator &&
                                (socketName == "ao_factor" || socketName == "ao_additive_factor" ||
                                 socketName == "ao_bounces");
      const SocketType *socket = node->type->find_input(socketName);
      /* Set from the Shadow Catcher pass, like Blender (HdCyclesSession::SyncAovBindings). */
      const bool approximateShadowCatcher = node == scene->film &&
                                            socketName == "use_approximate_shadow_catcher";
      /* Node sockets are not settings (CopyChangedSockets skips them), and copying one onto the
       * scratch node would reference the shader without releasing it. */
      const bool nodeSocket = socket && (socket->type == SocketType::NODE ||
                                         socket->type == SocketType::NODE_ARRAY);
      /* The viewport denoises with its own prefilter and quality (UpdateDenoiser below). */
      const bool finalDenoiseSocket = node == scene->integrator && _renderParam->IsViewport() &&
                                      (socketName == "denoiser_prefilter" ||
                                       socketName == "denoiser_quality");
      /* The viewport has its own adaptive sampling settings too (UpdateSampling below). */
      const bool finalAdaptiveSocket = node == scene->integrator && _renderParam->IsViewport() &&
                                       (socketName == "use_adaptive_sampling" ||
                                        socketName == "adaptive_threshold" ||
                                        socketName == "adaptive_min_samples");
      /* Unset, motion blur follows the shutter (below), set once. */
      const bool unsetMotionBlur = node == scene->integrator && socketName == "motion_blur" &&
                                   value.IsEmpty();
      if (socket && !nodeSocket && !(fastGiSocket && fastGiAuthored) &&
          !approximateShadowCatcher && !finalDenoiseSocket && !finalAdaptiveSocket &&
          !unsetMotionBlur)
      {
        /* Set on a scratch node, copied with the scene locked when it changes. */
        const std::unique_ptr<Node> scratch = node->type->create(node->type);
        if (value.IsEmpty()) {
          scratch->set_default_value(*socket);
          /* Karma's Volume Limit default, as on a new scene (HdCyclesSession::CreateSession). */
          if (node == scene->integrator && socketName == "max_volume_bounce") {
            static_cast<Integrator *>(scratch.get())->set_max_volume_bounce(0);
          }
        }
        else {
          /* From the current value: one SetNodeValue cannot convert (an unknown menu item)
           * leaves the socket unchanged, as before the scratch node. */
          scratch->set_value(*socket, *node, *socket);
          SetNodeValue(scratch.get(), *socket, value);
        }
        if (node == scene->film && socketName == "exposure") {
          /* The render pass multiplies the socket by the exposure of the camera. */
          const float exposure = static_cast<Film *>(scratch.get())->get_exposure();
          if (exposure != _renderParam->GetFilmExposure()) {
            CopyChangedSockets(_renderParam.get(), node, *scratch, {socket});
            _renderParam->SetFilmExposure(exposure);
            changed = true;
          }
        }
        else {
          changed |= CopyChangedSockets(_renderParam.get(), node, *scratch, {socket});
        }
        _settingsVersion += changed;

        /* Karma priorities set the scene default when it is not authored (or no longer is). */
        if (node == scene->integrator && socketName == "dielectric_default_priority") {
          _renderParam->SetDielectricDefaultAuthored(!value.IsEmpty());
        }

        /* The session overwrites the integrator sample subset with its own on every reset. */
        if (node == scene->integrator &&
            (socketName == "use_sample_subset" || socketName == "sample_subset_offset" ||
             socketName == "sample_subset_length"))
        {
          SetSampleSubset(session, _settingsMap);
        }
      }
    }
  }

  /* Without the Cycles Motion Blur setting, motion blur is on while the shutter is open, as in
   * Karma: husk and the Houdini viewport send the camera's shutter as shutter:open / close.
   * disableMotionBlur keeps it off, so the Vector pass still gets the motion (Cycles writes none
   * with motion blur). shortcut: a shutter only on the camera (a host that sends no shutter
   * settings) leaves it off; set it from the camera sync if one needs it. */
  static const TfToken motionBlurSetting("cycles:integrator:motion_blur");
  if ((key == motionBlurSetting || key == HdCyclesRenderSettingsTokens->shutterOpen ||
       key == HdCyclesRenderSettingsTokens->shutterClose ||
       key == HdCyclesRenderSettingsTokens->disableMotionBlur ||
       key == HdCyclesRenderSettingsTokens->instantaneousShutter) &&
      !_settingsMap.count(motionBlurSetting))
  {
    const auto shutter = _renderParam->GetShutterSetting();
    Integrator *const integrator = scene->integrator;
    const std::unique_ptr<Node> scratch = integrator->type->create(integrator->type);
    static_cast<Integrator &>(*scratch).set_motion_blur(shutter &&
                                                        shutter->second > shutter->first &&
                                                        !_renderParam->IsMotionBlurDisabled());
    if (CopyChangedSockets(_renderParam.get(),
                           integrator,
                           *scratch,
                           {integrator->type->find_input(ustring("motion_blur"))}))
    {
      ++_settingsVersion;
    }
  }

  /* Motion blur on or off, or a new shutter: geometry and cameras need their motion steps. A
   * motion pass without motion blur has the times of a shutter of -1 to 1, but geometry synced
   * for one does not fit the other. */
  const std::vector<float> newMotionTimes = _renderParam->GetMotionTimes();
  if (newMotionTimes != motionTimes ||
      (!newMotionTimes.empty() &&
       _renderParam->session->scene->integrator->get_motion_blur() != motionBlur))
  {
    _renderParam->RequestResync(false, true);
  }

  if (TfStringStartsWith(key.GetString(), "cycles:integrator:denois") ||
      key == HdCyclesRenderSettingsTokens->denoisingInputPasses ||
      key == HdCyclesRenderSettingsTokens->previewDenoisingInputPasses ||
      key == HdCyclesRenderSettingsTokens->previewDenoisingPrefilter ||
      key == HdCyclesRenderSettingsTokens->previewDenoisingQuality ||
      key == HdCyclesRenderSettingsTokens->previewDenoisingUpscaleQuality ||
      key == HdCyclesRenderSettingsTokens->denoisingDlssFinal ||
      key == HdCyclesRenderSettingsTokens->denoisingDlssFinalUpscale ||
      IsUpscalerSetting(key) ||
      key == HdCyclesRenderSettingsTokens->houdiniViewport)
  {
    /* The menus have no socket of their own: restart the render when they change the passes, so
     * the denoiser gets its passes from the start (and a finished render is denoised again). */
    if (UpdateDenoiser() && (key == HdCyclesRenderSettingsTokens->denoisingInputPasses ||
                             key == HdCyclesRenderSettingsTokens->previewDenoisingInputPasses ||
                             key == HdCyclesRenderSettingsTokens->previewDenoisingPrefilter ||
                             key == HdCyclesRenderSettingsTokens->previewDenoisingQuality ||
                             key == HdCyclesRenderSettingsTokens->previewDenoisingUpscaleQuality ||
                             key == HdCyclesRenderSettingsTokens->denoisingDlssFinal ||
                             key == HdCyclesRenderSettingsTokens->denoisingDlssFinalUpscale ||
                             IsUpscalerSetting(key)))
    {
      ++_settingsVersion;
    }
  }
  /* After the settings it reads: its own, the sample count, adaptive sampling, the denoiser and
   * the viewport. The frame only matters with Animated Seed (Houdini sets it during playback). */
  const bool samplingInput =
      TfStringStartsWith(key.GetString(), "cycles:integrator:") ||
      key == HdCyclesRenderSettingsTokens->samples ||
      key == HdCyclesRenderSettingsTokens->autoScramblingDistance ||
      key == HdCyclesRenderSettingsTokens->previewScramblingDistance ||
      key == HdCyclesRenderSettingsTokens->usePreviewAdaptiveSampling ||
      key == HdCyclesRenderSettingsTokens->previewAdaptiveThreshold ||
      key == HdCyclesRenderSettingsTokens->previewAdaptiveMinSamples ||
      key == HdCyclesRenderSettingsTokens->useAnimatedSeed ||
      key == HdCyclesRenderSettingsTokens->denoisingInputPasses ||
      key == HdCyclesRenderSettingsTokens->previewDenoisingInputPasses ||
      key == HdCyclesRenderSettingsTokens->houdiniViewport ||
      (key == HdCyclesRenderSettingsTokens->houdiniFrame &&
       VtValue::Cast<bool>(GetRenderSetting(HdCyclesRenderSettingsTokens->useAnimatedSeed))
           .GetWithDefault(false));
  if (samplingInput && UpdateSampling()) {
    ++_settingsVersion;
  }

  /* OptiX temporal denoising of frame sequences: the render pass hands the frame to the
   * denoiser, which keeps the result of the frame before (HdCyclesSession::UseTemporalDenoise). */
  if (key == HdCyclesRenderSettingsTokens->denoisingTemporal ||
      key == HdCyclesRenderSettingsTokens->houdiniFrame)
  {
    _renderParam->temporalDenoise = VtValue::Cast<bool>(
                                        GetRenderSetting(
                                            HdCyclesRenderSettingsTokens->denoisingTemporal))
                                        .GetWithDefault(false);
    const VtValue frame = VtValue::Cast<double>(
        GetRenderSetting(HdCyclesRenderSettingsTokens->houdiniFrame));
    _renderParam->temporalDenoiseFrame = frame.IsEmpty() ?
                                             INT_MIN :
                                             int(std::lround(frame.UncheckedGet<double>()));
    _renderParam->temporalDenoiseBetweenFrames =
        !frame.IsEmpty() && std::abs(frame.UncheckedGet<double>() -
                                     std::round(frame.UncheckedGet<double>())) > 1e-4;
  }
  /* Houdini's viewport sends the same frame again on each redraw. */
  if (key == HdCyclesRenderSettingsTokens->houdiniFrame && value != _frame) {
    _frame = value;
    _frameChanged = true;
  }

  SendResync();

  if (value.IsEmpty()) {
    ApplyKarmaFallbacks(key);
  }
}

void HdCyclesDelegate::ApplyKarmaFallbacks(const TfToken &key)
{
  for (const KarmaFallback &fallback : GetKarmaFallbacks()) {
    if (fallback.cycles != key &&
        std::find(fallback.karma.begin(), fallback.karma.end(), key) == fallback.karma.end())
    {
      continue;
    }
    /* An authored Cycles setting wins. */
    const bool fromKarma = _karmaFallbacks.count(fallback.cycles) != 0;
    if (_settingsMap.count(fallback.cycles) && !fromKarma) {
      continue;
    }
    const auto first = _settingsMap.find(fallback.karma.front());
    const VtValue value = fallback.value(
        _settingsMap, first == _settingsMap.end() ? VtValue() : first->second);
    if (value.IsEmpty() && !fromKarma) {
      continue;
    }
    /* Empty resets it to the Cycles default. Setting it erases it from _karmaFallbacks. */
    ApplyRenderSetting(fallback.cycles, value);
    if (!value.IsEmpty()) {
      _karmaFallbacks.insert(fallback.cycles);
    }
  }
  /* After the fallbacks: whether the Cycles Curve Shape comes from Karma's. */
  UpdateKarmaObjectStyles();
}

void HdCyclesDelegate::UpdateKarmaObjectStyles()
{
  const auto find = [&](const TfToken &key) {
    const auto it = _settingsMap.find(key);
    return it != _settingsMap.end() ? it->second : VtValue();
  };
  const TfToken &curveShape = HdCyclesRenderSettingsTokens->curveShape;
  const bool cyclesShape = _settingsMap.count(curveShape) && !_karmaFallbacks.count(curveShape);
  if (_renderParam->SetKarmaObjectStyles(
          cyclesShape ? VtValue() : find(TfToken("karma:object:curve_style")),
          find(TfToken("karma:object:point_style"))))
  {
    SendResync();
  }
}

void HdCyclesDelegate::UpdateDicing()
{
  // Blender's Subdivision panel and Simplify, with Blender's defaults and limits
  const auto get = [&](const TfToken &setting, const auto fallback) {
    const auto it = _settingsMap.find(setting);
    return it == _settingsMap.end() ?
               fallback :
               VtValue::Cast<decltype(fallback)>(it->second).GetWithDefault(fallback);
  };
  HdCyclesSession::DicingSettings dicing;
  dicing.rate = std::max(0.1f, get(HdCyclesRenderSettingsTokens->dicingRate, 1.0f));
  dicing.previewRate = std::max(0.1f, get(HdCyclesRenderSettingsTokens->previewDicingRate, 8.0f));
  dicing.maxLevel = std::clamp(get(HdCyclesRenderSettingsTokens->maxSubdivisions, 12), 0, 16);
  dicing.offscreenScale = std::max(1.0f,
                                   get(HdCyclesRenderSettingsTokens->offscreenDicingScale, 4.0f));
  if (const auto it = _settingsMap.find(HdCyclesRenderSettingsTokens->dicingCamera);
      it != _settingsMap.end())
  {
    dicing.camera = GetStringSetting(it->second, "");
  }
  dicing.simplify = get(HdCyclesRenderSettingsTokens->useSimplify, false);
  dicing.simplifyLevel = std::max(
      0, get(HdCyclesRenderSettingsTokens->simplifySubdivisionRender, 6));
  dicing.previewSimplifyLevel = std::max(
      0, get(HdCyclesRenderSettingsTokens->simplifySubdivision, 6));
  dicing.previewVolumeResolution = std::clamp(
      get(HdCyclesRenderSettingsTokens->volumeResolution, 1.0f), 0.0f, 1.0f);
  _renderParam->SetDicing(dicing);

  // Blender's Simplify > Culling, with Blender's defaults
  HdCyclesSession::CullSettings culling;
  culling.simplify = dicing.simplify;
  culling.useCameraCull = get(HdCyclesRenderSettingsTokens->useCameraCull, false);
  culling.useDistanceCull = get(HdCyclesRenderSettingsTokens->useDistanceCull, false);
  culling.cameraCullMargin = std::max(
      0.0f, get(HdCyclesRenderSettingsTokens->cameraCullMargin, 0.1f));
  culling.distanceCullMargin = std::max(
      0.0f, get(HdCyclesRenderSettingsTokens->distanceCullMargin, 50.0f));
  _renderParam->SetCulling(culling);
}

bool HdCyclesDelegate::UpdateDenoiser()
{
  Integrator *const target = _renderParam->session->scene->integrator;
  std::vector<const SocketType *> sockets;
  for (const char *name : kDenoiserSockets) {
    sockets.push_back(target->type->find_input(ustring(name)));
  }
  /* Computed on a scratch integrator, copied with the scene locked when they change. */
  const std::unique_ptr<Node> scratch = target->type->create(target->type);
  SetDenoiserSockets(static_cast<Integrator *>(scratch.get()));
  return CopyChangedSockets(_renderParam.get(), target, *scratch, sockets);
}

void HdCyclesDelegate::SetDenoiserSockets(Integrator *integrator)
{
  /* The sockets set for DLSS, from their settings when it is not used. Like Blender, the
   * viewport has a prefilter and quality of its own, by default Fast and Balanced (Blender's
   * preview_denoising_prefilter and preview_denoising_quality), final renders Accurate and
   * High. */
  const bool viewport = _renderParam->IsViewport();
  for (const char *name : kDenoiserSockets) {
    const SocketType *socket = integrator->type->find_input(ustring(name));
    const std::string socketName = name;
    const bool prefilter = socketName == "denoiser_prefilter";
    const bool previewSetting = viewport && (prefilter || socketName == "denoiser_quality");
    const TfToken key = !previewSetting ? TfToken("cycles:integrator:" + socketName) :
                        prefilter       ? HdCyclesRenderSettingsTokens->previewDenoisingPrefilter :
                                          HdCyclesRenderSettingsTokens->previewDenoisingQuality;
    const auto setting = _settingsMap.find(key);
    /* Blender's viewport default also when the authored value cannot be converted. */
    if (previewSetting) {
      SetNodeValue(integrator, *socket, VtValue(std::string(prefilter ? "fast" : "balanced")));
    }
    if (setting != _settingsMap.end()) {
      SetNodeValue(integrator, *socket, setting->second);
    }
    else if (!previewSetting) {
      integrator->set_default_value(*socket);
    }
  }
  /* Blender's denoising input passes menu, Albedo in the viewport and Albedo and Normal for
   * final renders by default, unless the passes socket is authored. */
  if (!_settingsMap.count(TfToken("cycles:integrator:denoiser_passes"))) {
    const auto it = _settingsMap.find(
        viewport ? HdCyclesRenderSettingsTokens->previewDenoisingInputPasses :
                   HdCyclesRenderSettingsTokens->denoisingInputPasses);
    const std::string passes = it != _settingsMap.end() ? GetStringSetting(it->second, "") :
                               viewport                 ? "albedo" :
                                                          "albedo_normal";
    integrator->set_denoiser_passes(passes == "none"   ? DENOISER_PASS_NONE :
                                    passes == "albedo" ? DENOISER_PASS_ALBEDO :
                                                         DENOISER_PASS_ALBEDO |
                                                             DENOISER_PASS_NORMAL);
  }
  /* Like Blender, DLSS denoises interactive renders, and husk renders with DLSS in Final Renders
   * on. It needs an NVIDIA RTX GPU and a driver with the DLSS Ray Reconstruction runtime (620 or
   * newer, or its nvngx_dlssd.dll in the install root). */
  const DeviceInfo &device = _renderParam->session->params.denoise_device;
  /* The device list's DLSS bit is only a candidate (device/cuda/device.cpp): ask the driver,
   * once per GPU (cached), when DLSS is picked. Not under the scene lock (a scratch integrator,
   * UpdateDenoiser). With several GPUs every one must pass, since any of them may denoise.
   * Ray Reconstruction, or Super Resolution (nvngx_dlss.dll). */
  const auto dlssSupported = [](const DeviceInfo &info, const bool superResolution = false) {
    const auto supported = [superResolution](const DeviceInfo &sub) {
      if (!(sub.denoisers & DENOISER_DLSS)) {
        return false;
      }
#ifdef WITH_DLSS
      if (superResolution) {
        return DLSSDenoiser::is_device_supported(sub, true);
      }
#else
      (void)superResolution;
#endif
      return Denoiser::is_device_supported(DENOISER_DLSS, sub);
    };
    if (!(info.denoisers & DENOISER_DLSS)) {
      return false;
    }
    if (info.multi_devices.empty()) {
      return supported(info);
    }
    return std::all_of(info.multi_devices.begin(), info.multi_devices.end(), supported);
  };
  const bool finalRender = !viewport;
  const auto upscale = _settingsMap.find(
      finalRender ? HdCyclesRenderSettingsTokens->denoisingDlssFinalUpscale :
                    HdCyclesRenderSettingsTokens->previewDenoisingUpscaleQuality);
  const std::string mode = upscale != _settingsMap.end() ? GetStringSetting(upscale->second, "") :
                                                           "none";
  DenoiserQuality quality;
  const float factor = DlssUpscaleFactor(mode, quality);

  if (integrator->get_denoiser_type() != DENOISER_DLSS) {
#ifdef WITH_DLSS
    /* DLSS Super Resolution (private test builds): the Upscale Modes for the OpenImageDenoise and
     * OptiX denoisers. Path trace at 1 / factor of the resolution, the denoiser keeps that
     * resolution and DLSS upscales its image (PathTrace), following the depth and motion passes.
     * Final renders jitter each frame as with Ray Reconstruction (HdCyclesRenderPass). */
    const auto upscaler = _settingsMap.find(_dlssTokens->denoisingUpscaler);
    if (factor == 1.0f || upscaler == _settingsMap.end() ||
        GetStringSetting(upscaler->second, "") != "super_resolution")
    {
      return;
    }
    const char *reason = finalRender && !_renderParam->session->params.background ?
                             "only upscales batch (husk) final renders" :
                         !dlssSupported(device, true) ? "is not supported by this GPU or driver" :
                                                        nullptr;
    if (reason) {
      /* An outdated session may have another device: UpdateSession() comes here again. */
      if (!_dlssWarned && !_sessionOutdated) {
        const std::string message = TfStringPrintf(
            "Cycles: DLSS Super Resolution %s, rendering at full resolution", reason);
        TF_WARN("%s", message.c_str());
        LOG_WARNING << message;
        _dlssWarned = true;
      }
      return;
    }
    integrator->set_denoiser_super_resolution(true);
    integrator->set_denoiser_upscale_factor(factor);
    integrator->set_denoiser_passes(integrator->get_denoiser_passes() | DENOISER_PASS_DEPTH |
                                    DENOISER_PASS_BACKWARD_MOTION);
#endif
    return;
  }

  const auto finalSetting = _settingsMap.find(HdCyclesRenderSettingsTokens->denoisingDlssFinal);
  const char *reason =
      finalRender && (finalSetting == _settingsMap.end() ||
                      !VtValue::Cast<bool>(finalSetting->second).GetWithDefault(false)) ?
          "only denoises final renders with DLSS in Final Renders on" :
      finalRender && !_renderParam->session->params.background ?
          "only denoises batch (husk) final renders" :
      !dlssSupported(device) ? "is not supported by this GPU or driver" :
                               nullptr;
#ifndef WITH_DLSS
  reason = "is not available in this build";
#endif
  if (reason) {
    const DenoiserType fallback = viewport ? Denoiser::automatic_viewport_denoiser_type(device) :
                                             DENOISER_OPENIMAGEDENOISE;
    integrator->set_denoiser_type(fallback != DENOISER_NONE ? fallback :
                                                              DENOISER_OPENIMAGEDENOISE);
    /* An outdated session may have another device: UpdateSession() comes here again. */
    if (!_dlssWarned && !_sessionOutdated) {
      const std::string message = TfStringPrintf(
          "Cycles: DLSS %s, denoising with %s instead",
          reason,
          denoiserTypeToHumanReadable(integrator->get_denoiser_type()));
      TF_WARN("%s", message.c_str());
      /* husk hides TF warnings, the Cycles log reaches its output. */
      LOG_WARNING << message;
      _dlssWarned = true;
    }
    return;
  }

  /* What Blender's viewport sets for DLSS. Every sample is denoised. No specular hit distance
   * guide: Ray Reconstruction ignores it when specular motion vectors are given (same output with
   * and without it, s61), so it only cost a pass. */
  integrator->set_denoiser_passes(DENOISER_PASS_ALBEDO | DENOISER_PASS_SPECULAR_ALBEDO |
                                  DENOISER_PASS_NORMAL | DENOISER_PASS_ROUGHNESS |
                                  DENOISER_PASS_DEPTH | DENOISER_PASS_BACKWARD_MOTION |
                                  DENOISER_PASS_SPECULAR_MOTION);
  integrator->set_denoise_start_sample(0);
  /* Blender's viewport Upscale Mode (sync.cpp), None by default: path trace at 1 / factor of the
   * resolution, DLSS upscales the color, the output driver upsamples the other AOVs (nearest).
   * Final renders have their own menu; they jitter each frame (HdCyclesRenderPass). */
  integrator->set_denoiser_quality(quality);
  integrator->set_denoiser_upscale_factor(factor);
}

bool HdCyclesDelegate::UpdateSampling()
{
  Session *const session = _renderParam->session;
  Integrator *const integrator = session->scene->integrator;
  const bool viewport = _renderParam->IsViewport();
  const auto find = [&](const TfToken &key) {
    const auto it = _settingsMap.find(key);
    return it == _settingsMap.end() ? VtValue() : it->second;
  };
  const auto enabled = [&](const TfToken &key) {
    return VtValue::Cast<bool>(find(key)).GetWithDefault(false);
  };

  /* Like Blender's sync_integrator, the viewport has its own adaptive sampling toggle, threshold
   * and min samples, final renders the integrator's sockets. Unauthored, the toggle and min
   * samples are the socket defaults (the UI's too, rendersettings2ds.py load_sockets). */
  const char *const adaptiveNames[] = {
      "use_adaptive_sampling", "adaptive_threshold", "adaptive_min_samples"};
  const TfToken previewAdaptive[] = {HdCyclesRenderSettingsTokens->usePreviewAdaptiveSampling,
                                     HdCyclesRenderSettingsTokens->previewAdaptiveThreshold,
                                     HdCyclesRenderSettingsTokens->previewAdaptiveMinSamples};
  const TfToken finalAdaptive[] = {HdCyclesRenderSettingsTokens->useAdaptiveSampling,
                                   HdCyclesRenderSettingsTokens->adaptiveThreshold,
                                   HdCyclesRenderSettingsTokens->adaptiveMinSamples};
  const std::unique_ptr<Node> adaptive = integrator->type->create(integrator->type);
  /* Blender's viewport default, no socket: keep it equal to cycles:preview_adaptive_threshold in
   * SESSION_SETTINGS (rendersettings2ds.py), the UI default. */
  constexpr float previewAdaptiveThreshold = 0.1f;
  if (viewport) {
    static_cast<Integrator *>(adaptive.get())->set_adaptive_threshold(previewAdaptiveThreshold);
  }
  std::vector<const SocketType *> adaptiveSockets;
  for (int i = 0; i < 3; i++) {
    const SocketType *socket = integrator->type->find_input(ustring(adaptiveNames[i]));
    adaptiveSockets.push_back(socket);
    const VtValue value = find(viewport ? previewAdaptive[i] : finalAdaptive[i]);
    if (!value.IsEmpty()) {
      SetNodeValue(adaptive.get(), *socket, value);
    }
  }
  const bool adaptiveChanged = CopyChangedSockets(
      _renderParam.get(), integrator, *adaptive, adaptiveSockets);

  /* Blender's Automatic pattern, the default (sync.cpp sync_integrator). */
  SamplingPattern pattern = viewport ? SAMPLING_PATTERN_BLUE_NOISE_FIRST :
                                       SAMPLING_PATTERN_BLUE_NOISE_PURE;
  const std::string patternName = GetStringSetting(
      find(HdCyclesRenderSettingsTokens->samplingPattern), "automatic");
  const NodeEnum *patterns =
      integrator->type->find_input(ustring("sampling_pattern"))->enum_values;
  if (patternName != "automatic" && patterns->exists(ustring(patternName))) {
    pattern = SamplingPattern((*patterns)[ustring(patternName)]);
  }

  /* Scrambling distance, automatic from the sample count, only for the Classic (Tabulated Sobol)
   * pattern and in the viewport only with its Viewport toggle. DLSS accumulates 1 sample renders,
   * which scrambling makes too different. */
  float scrambling = 1.0f;
  bool aaSamplesChanged = false;
  if (!((viewport && !enabled(HdCyclesRenderSettingsTokens->previewScramblingDistance)) ||
        pattern != SAMPLING_PATTERN_TABULATED_SOBOL ||
        (integrator->get_use_denoise() && integrator->get_denoiser_type() == DENOISER_DLSS)))
  {
    scrambling = std::max(
        0.0f,
        VtValue::Cast<float>(find(HdCyclesRenderSettingsTokens->scramblingDistance))
            .GetWithDefault(1.0f));
    if (enabled(HdCyclesRenderSettingsTokens->autoScramblingDistance)) {
      int samples = session->params.samples;
      if (samples == 0) {
        samples = 4096;
      }
      if (integrator->get_use_adaptive_sampling()) {
        /* The automatic min samples depend on the sample count, which the session sets on
         * reset: set it here (and restart) so they are known now. Read unlocked, like
         * CopyChangedSockets: the session thread writes the same count. */
        aaSamplesChanged = integrator->get_aa_samples() != session->params.samples;
        if (aaSamplesChanged) {
          /* Locked only to write: the lock stalls during scene updates and makes them redo. */
          const SceneLock lock(_renderParam.get());
          integrator->set_aa_samples(session->params.samples);
        }
        /* 0 when adaptive sampling is off for the denoiser upscale. */
        samples = std::max(1, std::min(samples, integrator->get_adaptive_sampling().min_samples));
      }
      scrambling *= 4.0f / sqrtf(float(samples));
    }
  }

  /* Animated seed: a seed per frame, and per subframe. */
  int seed = VtValue::Cast<int>(find(HdCyclesRenderSettingsTokens->seed)).GetWithDefault(0);
  if (enabled(HdCyclesRenderSettingsTokens->useAnimatedSeed)) {
    double frame = VtValue::Cast<double>(find(HdCyclesRenderSettingsTokens->houdiniFrame))
                       .GetWithDefault(0.0);
    /* A whole frame from time * fps rounding (2.9999999) is that frame, not a subframe. */
    if (std::abs(frame - std::round(frame)) < 1e-4) {
      frame = std::round(frame);
    }
    const int cfra = int(std::floor(frame));
    const float subframe = float(frame - cfra);
    uint animatedSeed = hash_uint2(uint(cfra), uint(seed));
    if (subframe != 0.0f) {
      animatedSeed += hash_uint2(uint(int(subframe * float(INT_MAX))), uint(seed));
    }
    seed = int(animatedSeed);
  }

  const bool changed = integrator->get_sampling_pattern() != pattern ||
                       integrator->get_scrambling_distance() != scrambling ||
                       integrator->get_seed() != seed || aaSamplesChanged;
  if (changed) {
    /* The session thread reads the integrator with the scene locked. */
    const SceneLock lock(_renderParam.get());
    integrator->set_sampling_pattern(pattern);
    integrator->set_scrambling_distance(scrambling);
    integrator->set_seed(seed);
    LOG_INFO << "Sampling pattern " << (*patterns)[int(pattern)] << ", scrambling distance "
             << scrambling << ", seed " << seed;
  }
  return changed || adaptiveChanged;
}

std::string HdCyclesDelegate::GetCheckpointSettings() const
{
  /* Sorted, the map's order changes between runs. Not the products (their file names), nor values
   * without a text form: VtValue prints their address, which changes too. Includes the frame.
   * shortcut: render settings only, a stage edit is not seen (Karma's limit too). */
  std::map<std::string, std::string> settings;
  for (const auto &[key, value] : _settingsMap) {
    /* husk's per run values: a re-exported or moved USD file, or other husk arguments. */
    const std::string &name = key.GetString();
    if (name == "batchCommandLine" || name == "usdFilename" || name == "usdFileTimeStamp") {
      continue;
    }
    const std::string text = TfStringify(value);
    if (key != _tokens->delegateRenderProducts && text.find("' @ ") == std::string::npos) {
      settings[name] = text;
    }
  }
  std::string result;
  for (const auto &[key, text] : settings) {
    result += key + " = " + text + "\n";
  }
  return result;
}

VtValue HdCyclesDelegate::GetRenderSetting(const TfToken &key) const
{
  Scene *const scene = _renderParam->session->scene.get();
  Session *const session = _renderParam->session;

  if (key == HdCyclesRenderSettingsTokens->stageMetersPerUnit) {
    return VtValue(_renderParam->GetStageMetersPerUnit());
  }
  if (key == HdCyclesRenderSettingsTokens->stageUpAxis) {
    return VtValue(_renderParam->GetStageUpAxis());
  }
  if (key == HdCyclesRenderSettingsTokens->device) {
    /* The first session has no device until the first sync. */
    return VtValue(session->params.device.type == DEVICE_DUMMY ?
                       _firstDeviceType :
                       TfToken(Device::string_from_type(session->params.device.type)));
  }
  if (key == HdCyclesRenderSettingsTokens->threads) {
    return VtValue(session->params.threads);
  }
  if (key == HdCyclesRenderSettingsTokens->shadingSystem) {
    return VtValue(session->params.shadingsystem == SHADINGSYSTEM_OSL);
  }
  if (key == HdCyclesRenderSettingsTokens->useResolutionDivider) {
    return VtValue(session->params.use_resolution_divider);
  }
  if (key == HdCyclesRenderSettingsTokens->curveShape) {
    return VtValue(TfToken(scene->params.hair_shape == CURVE_THICK        ? "thick" :
                           scene->params.hair_shape == CURVE_THICK_LINEAR ? "thick_linear" :
                                                                            "ribbon"));
  }
  if (key == HdCyclesRenderSettingsTokens->tileSize) {
    return VtValue(session->params.tile_size);
  }
  if (key == HdCyclesRenderSettingsTokens->pixelSize) {
    return VtValue(TfToken(std::to_string(session->params.pixel_size)));
  }
  if (key == HdCyclesRenderSettingsTokens->useSpatialSplits) {
    return VtValue(scene->params.use_bvh_spatial_split);
  }
  if (key == HdCyclesRenderSettingsTokens->useCompactBvh) {
    return VtValue(scene->params.use_bvh_compact_structure);
  }
  if (key == HdCyclesRenderSettingsTokens->curveSubdivisions) {
    return VtValue(scene->params.hair_subdivisions);
  }
  if (key == HdCyclesRenderSettingsTokens->timeLimit) {
    return VtValue(session->params.time_limit);
  }
  if (key == HdCyclesRenderSettingsTokens->samples) {
    return VtValue(session->params.samples);
  }
  if (key == HdCyclesRenderSettingsTokens->sampleOffset) {
    return VtValue((session->params.use_sample_subset) ? session->params.sample_subset_offset : 0);
  }
  if (key == HdCyclesRenderSettingsTokens->fastGi) {
    return VtValue(_fastGi);
  }
  if (key == HdCyclesRenderSettingsTokens->fastGiMethod) {
    /* Not _fastGiMethod, which another thread may be setting. */
    const std::lock_guard<std::mutex> lock(_settingsMutex);
    const auto it = _settingsMap.find(key);
    return VtValue(
        TfToken(it == _settingsMap.end() ? "replace" : GetStringSetting(it->second, "replace")));
  }
  if (key == HdCyclesRenderSettingsTokens->aoBounces) {
    return VtValue(_aoBounces);
  }
  if (key == HdCyclesRenderSettingsTokens->aoFactor) {
    return VtValue(_aoFactor);
  }

  ustring socketName;
  if (Node *const node = FindSettingNode(scene, key.GetString(), socketName)) {
    if (const SocketType *socket = node->type->find_input(socketName)) {
      return GetNodeValue(node, *socket);
    }
  }

  // Other settings as they were set, like HdRenderDelegate does (husk's resolution)
  const std::lock_guard<std::mutex> lock(_settingsMutex);
  const auto it = _settingsMap.find(key);
  return it != _settingsMap.end() ? it->second : VtValue();
}

/* Houdini lists the commands in the viewport renderer menu. */
HdCommandDescriptors HdCyclesDelegate::GetCommandDescriptors() const
{
  return {HdCommandDescriptor(_tokens->reloadTextures, "Reload Textures")};
}

bool HdCyclesDelegate::InvokeCommand(const TfToken &command, const HdCommandArgs & /*args*/)
{
  if (command != _tokens->reloadTextures) {
    return false;
  }

  /* After a sync that runs on another thread, like SetRenderSetting(). */
  const std::lock_guard<std::recursive_mutex> syncLock(_syncMutex);
  const std::thread::id syncThread = _syncThread;
  if (syncThread != std::thread::id() && syncThread != std::this_thread::get_id()) {
    _syncReload = true;
    return true;
  }

  /* Shaders add their images again when compiled without an image handle, and the image manager
   * loads the files that changed on disk since they were loaded (OIIOImageLoader::equals). OSL
   * holds handles of its own. */
#ifdef WITH_HOUDINI_IMAGES
  HdCycles::ForgetHoudiniOpImages();
#endif
  const SceneLock lock(_renderParam.get());
  lock.scene->osl_manager->free_textures(lock.scene);
  for (Shader *shader : lock.scene->shaders) {
    /* UDIM tiles added or removed on disk. */
    HdCyclesMaterial::SetUdimTiles(shader->graph.get());
    for (ShaderNode *node : shader->graph->nodes) {
      if (node->special_type == SHADER_SPECIAL_TYPE_IMAGE_SLOT) {
        static_cast<ImageSlotTextureNode *>(node)->handle.clear();
      }
    }
    shader->tag_update(lock.scene);
    RequestDisplacementResync(_renderParam.get(), shader);
  }
  /* Translate the materials again: the wrap mode stored in a file (useMetadata, GetFileWrap) is
   * read there. Reaches the render index's materials and the scene index observer's. */
  _renderParam->RequestResync(true, false);
  /* Restart the render, see Update(). */
  ++_settingsVersion;
  return true;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
