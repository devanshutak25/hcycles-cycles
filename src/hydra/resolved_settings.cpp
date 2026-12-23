/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/resolved_settings.h"
#include "hydra/enum_tokens.h"
#include "hydra/karma_settings.h"
#include "hydra/node_util.h"
#include "hydra/render_delegate.h"
#include "scene/background.h"
#include "scene/film.h"
#include "scene/integrator.h"
#include "util/hash.h"

#include <algorithm>
#include <cmath>
#include <memory>

#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/stringUtils.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

VtValue Find(const HdRenderSettingsMap &values, const TfToken &key)
{
  const auto it = values.find(key);
  return it != values.end() ? it->second : VtValue();
}

/* Set `member` from a setting. It keeps its value, the default, when the setting is not authored
 * or cannot be converted. */
template<typename T> void Read(T &member, const HdRenderSettingsMap &values, const TfToken &key)
{
  member = VtValue::Cast<T>(Find(values, key)).GetWithDefault(member);
}
void Read(std::string &member, const HdRenderSettingsMap &values, const TfToken &key)
{
  member = GetStringSetting(Find(values, key), member);
}

/* The same, but no value for one that cannot be converted. */
template<typename T>
void Read(std::optional<T> &member, const HdRenderSettingsMap &values, const TfToken &key)
{
  const VtValue value = Find(values, key);
  if (!value.IsEmpty()) {
    const VtValue cast = VtValue::Cast<T>(value);
    member = cast.IsEmpty() ? std::nullopt : std::optional<T>(cast.UncheckedGet<T>());
  }
}

/* Blender's Subdivision panel and Simplify, with Blender's limits. */
HdCyclesSession::DicingSettings ResolveDicing(const HdRenderSettingsMap &values)
{
  HdCyclesSession::DicingSettings dicing;
  Read(dicing.rate, values, HdCyclesRenderSettingsTokens->dicingRate);
  Read(dicing.previewRate, values, HdCyclesRenderSettingsTokens->previewDicingRate);
  Read(dicing.maxLevel, values, HdCyclesRenderSettingsTokens->maxSubdivisions);
  Read(dicing.offscreenScale, values, HdCyclesRenderSettingsTokens->offscreenDicingScale);
  Read(dicing.camera, values, HdCyclesRenderSettingsTokens->dicingCamera);
  Read(dicing.simplify, values, HdCyclesRenderSettingsTokens->useSimplify);
  Read(dicing.simplifyLevel, values, HdCyclesRenderSettingsTokens->simplifySubdivisionRender);
  Read(dicing.previewSimplifyLevel, values, HdCyclesRenderSettingsTokens->simplifySubdivision);
  Read(dicing.previewVolumeResolution, values, HdCyclesRenderSettingsTokens->volumeResolution);
  dicing.rate = std::max(0.1f, dicing.rate);
  dicing.previewRate = std::max(0.1f, dicing.previewRate);
  dicing.maxLevel = std::clamp(dicing.maxLevel, 0, 16);
  dicing.offscreenScale = std::max(1.0f, dicing.offscreenScale);
  dicing.simplifyLevel = std::max(0, dicing.simplifyLevel);
  dicing.previewSimplifyLevel = std::max(0, dicing.previewSimplifyLevel);
  dicing.previewVolumeResolution = std::clamp(dicing.previewVolumeResolution, 0.0f, 1.0f);
  return dicing;
}

/* Blender's Simplify > Culling. */
HdCyclesSession::CullSettings ResolveCulling(const HdRenderSettingsMap &values)
{
  HdCyclesSession::CullSettings culling;
  Read(culling.simplify, values, HdCyclesRenderSettingsTokens->useSimplify);
  Read(culling.useCameraCull, values, HdCyclesRenderSettingsTokens->useCameraCull);
  Read(culling.useDistanceCull, values, HdCyclesRenderSettingsTokens->useDistanceCull);
  Read(culling.cameraCullMargin, values, HdCyclesRenderSettingsTokens->cameraCullMargin);
  Read(culling.distanceCullMargin, values, HdCyclesRenderSettingsTokens->distanceCullMargin);
  culling.cameraCullMargin = std::max(0.0f, culling.cameraCullMargin);
  culling.distanceCullMargin = std::max(0.0f, culling.distanceCullMargin);
  return culling;
}

BakeSettings ResolveBake(const HdRenderSettingsMap &values)
{
  BakeSettings bake;
  Read(bake.object, values, HdCyclesRenderSettingsTokens->bakeObject);
  Read(bake.instance, values, HdCyclesRenderSettingsTokens->bakeInstance);
  Read(bake.uvMap, values, HdCyclesRenderSettingsTokens->bakeUVMap);
  Read(bake.selectedToActive, values, HdCyclesRenderSettingsTokens->bakeSelectedToActive);
  Read(bake.sources, values, HdCyclesRenderSettingsTokens->bakeSource);
  Read(bake.cage, values, HdCyclesRenderSettingsTokens->bakeCageObject);
  Read(bake.cageExtrusion, values, HdCyclesRenderSettingsTokens->bakeCageExtrusion);
  Read(bake.maxRayDistance, values, HdCyclesRenderSettingsTokens->bakeMaxRayDistance);
  Read(bake.udim, values, HdCyclesRenderSettingsTokens->bakeUdim);
  bake.instance = std::max(0, bake.instance);
  bake.cageExtrusion = std::max(0.0f, bake.cageExtrusion);
  bake.maxRayDistance = std::max(0.0f, bake.maxRayDistance);
  bake.udim = std::max(1001, bake.udim);
  return bake;
}

void ResolveBakeNormals(ResolvedSettings &result)
{
  const std::string space = GetStringSetting(
      Find(result.values, HdCyclesRenderSettingsTokens->bakeNormalSpace), "");
  result.bakeNormalSpace = space == "world" ? 0 : space == "object" ? 1 : result.bakeNormalSpace;
  static const std::string axes[] = {"pos_x", "pos_y", "pos_z", "neg_x", "neg_y", "neg_z"};
  const TfToken channels[] = {HdCyclesRenderSettingsTokens->bakeNormalR,
                              HdCyclesRenderSettingsTokens->bakeNormalG,
                              HdCyclesRenderSettingsTokens->bakeNormalB};
  for (int i = 0; i < 3; i++) {
    const auto axis = std::find(
        std::begin(axes), std::end(axes), GetStringSetting(Find(result.values, channels[i]), ""));
    if (axis != std::end(axes)) {
      result.bakeNormalSwizzle[i] = int(axis - std::begin(axes));
    }
  }
}

/* The cycles:outline:* render settings (rm40 M2), unset ones at their defaults. Values from
 * Karma's outline settings come as Karma authors them (bools, ints, floats, a color). */
OutlineSettings ResolveOutlines(const HdRenderSettingsMap &values)
{
  OutlineSettings s;
  Read(s.enable, values, HdCyclesOutlineSettingsTokens->enable);
  Read(s.apply, values, HdCyclesOutlineSettingsTokens->apply);
  Read(s.linesAovs, values, HdCyclesOutlineSettingsTokens->linesAovs);
  Read(s.radius, values, HdCyclesOutlineSettingsTokens->radius);
  Read(s.primary, values, HdCyclesOutlineSettingsTokens->primary);
  Read(s.primarySamples, values, HdCyclesOutlineSettingsTokens->primarySamples);
  Read(s.primaryStencils, values, HdCyclesOutlineSettingsTokens->primaryStencils);
  Read(s.secondary, values, HdCyclesOutlineSettingsTokens->secondary);
  Read(s.secondarySamples, values, HdCyclesOutlineSettingsTokens->secondarySamples);
  Read(s.secondaryStencils, values, HdCyclesOutlineSettingsTokens->secondaryStencils);
  Read(s.intensity, values, HdCyclesOutlineSettingsTokens->intensity);
  Read(s.fitMin, values, HdCyclesOutlineSettingsTokens->fitMin);
  Read(s.fitMax, values, HdCyclesOutlineSettingsTokens->fitMax);
  Read(s.depthBlend, values, HdCyclesOutlineSettingsTokens->depthBlend);
  Read(s.depthThreshold, values, HdCyclesOutlineSettingsTokens->depthThreshold);
  Read(s.debug, values, HdCyclesOutlineSettingsTokens->debug);
  /* The menu token, or Karma's index (0 Determined, 1 Random). */
  const VtValue mode = Find(values, HdCyclesOutlineSettingsTokens->mode);
  s.random = GetStringSetting(mode, "") == "random" ||
             VtValue::Cast<int>(mode).GetWithDefault(0) == 1;
  GfVec3f color(0.0f);
  Read(color, values, HdCyclesOutlineSettingsTokens->color);
  s.color = make_float3(color[0], color[1], color[2]);
  return s;
}

/* The cycles:fake_caustics tokens, by HdCyclesSession::FakeCausticsSettings mode. */
const char *const FakeCausticsModes[] = {"off", "karma", "on"};

/* The fake caustics mode and Karma's fake caustics properties of the render settings, each unset
 * unless authored with a usable value. */
HdCyclesSession::FakeCausticsSettings ResolveFakeCaustics(const HdRenderSettingsMap &values)
{
  HdCyclesSession::FakeCausticsSettings result;
  /* The menu token, or its index (0 Off, 1 Karma Properties Only, 2 On). */
  const VtValue modeValue = Find(values, HdCyclesRenderSettingsTokens->fakeCaustics);
  const auto mode = std::find(
      std::begin(FakeCausticsModes), std::end(FakeCausticsModes), GetStringSetting(modeValue, ""));
  const int index = mode != std::end(FakeCausticsModes) ?
                        int(mode - std::begin(FakeCausticsModes)) :
                        VtValue::Cast<int>(modeValue).GetWithDefault(result.mode);
  result.mode = index >= 0 && index <= 2 ? index : result.mode;
  KarmaFakeCaustics &global = result.global;
  for (const auto &[name, flag] : {std::pair("karma:object:causticsenable", &global.caustics),
                                   std::pair("karma:object:fakecausticsbsdfenable", &global.bsdf)})
  {
    const VtValue value = VtValue::Cast<int>(Find(values, TfToken(name)));
    if (!value.IsEmpty()) {
      *flag = value.UncheckedGet<int>() != 0;
    }
  }
  for (const auto &[name, color] :
       {std::pair("karma:object:fakecausticscolor", &global.color),
        std::pair("karma:object:fakecausticsopacity", &global.opacity)})
  {
    const VtValue value = Find(values, TfToken(name));
    if (value.CanCast<GfVec3f>()) {
      const GfVec3f v = VtValue::Cast<GfVec3f>(value).UncheckedGet<GfVec3f>();
      *color = make_float3(v[0], v[1], v[2]);
    }
    else if (value.CanCast<float>()) {
      *color = make_float3(VtValue::Cast<float>(value).UncheckedGet<float>());
    }
  }
  const VtValue darken = VtValue::Cast<float>(
      Find(values, TfToken("karma:object:fakecausticsfresneldarken")));
  if (!darken.IsEmpty()) {
    global.fresnelDarken = darken.UncheckedGet<float>();
  }
  return result;
}

ResolvedSettings::SampleSubset ResolveSampleSubset(const HdRenderSettingsMap &values)
{
  int offset = 0;
  Read(offset, values, HdCyclesRenderSettingsTokens->sampleOffset);
  if (offset > 0) {
    return {true, offset, Integrator::MAX_SAMPLES};
  }
  const NodeType *const type = Integrator::get_node_type();
  const std::unique_ptr<Node> scratch = type->create(type);
  for (const char *name : {"use_sample_subset", "sample_subset_offset", "sample_subset_length"}) {
    const VtValue value = Find(values, TfToken(std::string("cycles:integrator:") + name));
    if (!value.IsEmpty()) {
      SetNodeValue(scratch.get(), *type->find_input(ustring(name)), value);
    }
  }
  const Integrator &subset = static_cast<const Integrator &>(*scratch);
  /* The numbers of a subset that is not used count for nothing. */
  if (!subset.get_use_sample_subset()) {
    return {};
  }
  return {subset.get_use_sample_subset(),
          subset.get_sample_subset_offset(),
          subset.get_sample_subset_length()};
}

/* The sockets that a setting names, but not those that another group or the session sets. */
std::map<std::string, VtValue> ResolveSockets(const HdRenderSettingsMap &values)
{
  static const TfToken::Set elsewhere = {
      /* Set from the Shadow Catcher pass, like Blender (HdCyclesSession::SyncAovBindings). */
      TfToken("cycles:film:use_approximate_shadow_catcher"),
      HdCyclesRenderSettingsTokens->transparentBackground,
      /* A dome light has its own (ResolveBackground). */
      TfToken("cycles:background:visibility"),
      TfToken("cycles:background:lightgroup"),
      HdCyclesRenderSettingsTokens->useAdaptiveSampling,
      HdCyclesRenderSettingsTokens->adaptiveThreshold,
      HdCyclesRenderSettingsTokens->adaptiveMinSamples,
      HdCyclesRenderSettingsTokens->samplingPattern,
      HdCyclesRenderSettingsTokens->scramblingDistance,
      HdCyclesRenderSettingsTokens->seed};
  const std::pair<std::string, const NodeType *> nodes[] = {
      {"cycles:integrator:", Integrator::get_node_type()},
      {"cycles:film:", Film::get_node_type()},
      {"cycles:background:", Background::get_node_type()}};
  std::map<std::string, VtValue> sockets;
  for (const auto &[key, value] : values) {
    const std::string &name = key.GetString();
    for (const auto &[prefix, type] : nodes) {
      if (!TfStringStartsWith(name, prefix) || elsewhere.count(key)) {
        continue;
      }
      const std::string socketName = name.substr(prefix.size());
      const SocketType *const socket = type->find_input(ustring(socketName));
      /* Node sockets are not settings. */
      if (socket && socket->type != SocketType::NODE && socket->type != SocketType::NODE_ARRAY &&
          std::find(std::begin(kDenoiserSockets), std::end(kDenoiserSockets), socketName) ==
              std::end(kDenoiserSockets))
      {
        sockets[name] = value;
      }
    }
  }
  return sockets;
}

void ResolveBackground(ResolvedSettings &result)
{
  const NodeType *const type = Background::get_node_type();
  const std::unique_ptr<Node> scratch = type->create(type);
  for (const char *name : {"visibility", "lightgroup"}) {
    const VtValue value = Find(result.values, TfToken(std::string("cycles:background:") + name));
    if (!value.IsEmpty()) {
      SetNodeValue(scratch.get(), *type->find_input(ustring(name)), value);
    }
  }
  const Background &background = static_cast<const Background &>(*scratch);
  result.backgroundVisibility = background.get_visibility();
  result.backgroundLightgroup = background.get_lightgroup();
}

/* Like Blender: Replace uses AO instead of indirect light after the bounces, Add adds AO to
 * diffuse surfaces. Cycles has no bounces without the replace factor. Without these settings, the
 * sockets authored by older Cycles render settings still apply. */
void ResolveFastGi(ResolvedSettings &result)
{
  const HdRenderSettingsMap &values = result.values;
  ResolvedSettings::FastGi &fastGi = result.fastGi;
  Read(fastGi.enable, values, HdCyclesRenderSettingsTokens->fastGi);
  Read(fastGi.method, values, HdCyclesRenderSettingsTokens->fastGiMethod);
  Read(fastGi.bounces, values, HdCyclesRenderSettingsTokens->aoBounces);
  Read(fastGi.factor, values, HdCyclesRenderSettingsTokens->aoFactor);
  if (values.count(HdCyclesRenderSettingsTokens->fastGi) ||
      values.count(HdCyclesRenderSettingsTokens->fastGiMethod) ||
      values.count(HdCyclesRenderSettingsTokens->aoBounces) ||
      values.count(HdCyclesRenderSettingsTokens->aoFactor))
  {
    const bool add = fastGi.method == "add";
    const float factor = fastGi.enable ? fastGi.factor : 0.0f;
    result.sockets["cycles:integrator:ao_factor"] = VtValue(add ? 0.0f : factor);
    result.sockets["cycles:integrator:ao_additive_factor"] = VtValue(add ? factor : 0.0f);
    result.sockets["cycles:integrator:ao_bounces"] = VtValue(fastGi.enable ? fastGi.bounces : 0);
  }
}

void ResolveMotionBlur(ResolvedSettings &result)
{
  const HdRenderSettingsMap &values = result.values;
  /* instantaneousShutter is the deprecated UsdRenderSettings name of disableMotionBlur. */
  bool instantaneous = false;
  Read(instantaneous, values, HdCyclesRenderSettingsTokens->instantaneousShutter);
  Read(result.motionBlurDisabled, values, HdCyclesRenderSettingsTokens->disableMotionBlur);
  result.motionBlurDisabled = result.motionBlurDisabled || instantaneous;
  Read(result.motionSteps, values, HdCyclesRenderSettingsTokens->motionSteps);
  const auto shutter = [&](const TfToken &key) {
    const VtValue value = Find(values, key);
    return value.IsEmpty() ?
               std::nullopt :
               std::optional<float>(float(VtValue::Cast<double>(value).GetWithDefault(0.0)));
  };
  result.shutterOpen = shutter(HdCyclesRenderSettingsTokens->shutterOpen);
  result.shutterClose = shutter(HdCyclesRenderSettingsTokens->shutterClose);

  /* Without the Cycles Motion Blur setting, motion blur is on while the shutter is open, as in
   * Karma: husk and the Houdini viewport send the camera's shutter as shutter:open / close.
   * disableMotionBlur keeps it off, so the Vector pass still gets the motion (Cycles writes none
   * with motion blur). shortcut: a shutter only on the camera (a host that sends no shutter
   * settings) leaves it off; set it from the camera sync if one needs it. */
  result.sockets.emplace(
      "cycles:integrator:motion_blur",
      VtValue(result.shutterClose.value_or(0.0f) > result.shutterOpen.value_or(0.0f) &&
              !result.motionBlurDisabled));
}

ResolvedSettings::Denoiser ResolveDenoiser(const HdRenderSettingsMap &values, const bool viewport)
{
  ResolvedSettings::Denoiser denoiser;
  for (const char *name : kDenoiserSockets) {
    const VtValue value = Find(values, TfToken(std::string("cycles:integrator:") + name));
    if (!value.IsEmpty()) {
      denoiser.sockets[name] = value;
    }
  }
  /* Like Blender, the viewport has a prefilter and quality of its own, by default Fast and
   * Balanced (Blender's preview_denoising_prefilter and preview_denoising_quality), final renders
   * Accurate and High. */
  if (viewport) {
    const auto preview = [&](const char *name, const TfToken &key, const char *fallback) {
      const VtValue value = Find(values, key);
      const NodeEnum *const items =
          Integrator::get_node_type()->find_input(ustring(name))->enum_values;
      const bool text = value.IsHolding<TfToken>() || value.IsHolding<std::string>();
      const bool unknown = text && !items->exists(enum_token_from_wire(
                                       *items, ustring(GetStringSetting(value, ""))));
      denoiser.sockets[name] = value.IsEmpty() || unknown ? VtValue(std::string(fallback)) : value;
    };
    preview("denoiser_prefilter",
            HdCyclesRenderSettingsTokens->previewDenoisingPrefilter,
            ResolvedSettings::Denoiser::previewPrefilter);
    preview("denoiser_quality",
            HdCyclesRenderSettingsTokens->previewDenoisingQuality,
            ResolvedSettings::Denoiser::previewQuality);
  }
  /* Blender's denoising input passes menu, Albedo in the viewport and Albedo and Normal for
   * final renders by default, unless the passes socket is authored. */
  if (!denoiser.sockets.count("denoiser_passes")) {
    const VtValue value = Find(values,
                               viewport ?
                                   HdCyclesRenderSettingsTokens->previewDenoisingInputPasses :
                                   HdCyclesRenderSettingsTokens->denoisingInputPasses);
    const std::string passes = !value.IsEmpty() ? GetStringSetting(value, "") :
                               viewport         ? ResolvedSettings::Denoiser::previewPasses :
                                                  ResolvedSettings::Denoiser::passes;
    denoiser.sockets["denoiser_passes"] = VtValue(
        int(passes == "none"   ? DENOISER_PASS_NONE :
            passes == "albedo" ? DENOISER_PASS_ALBEDO :
                                 DENOISER_PASS_ALBEDO | DENOISER_PASS_NORMAL));
  }
  Read(denoiser.upscale,
       values,
       viewport ? HdCyclesRenderSettingsTokens->previewDenoisingUpscaleQuality :
                  HdCyclesRenderSettingsTokens->denoisingDlssFinalUpscale);
#ifdef WITH_DLSS
  /* Not in the public tokens: builds without DLSS have no Upscaler setting. */
  denoiser.superResolution = GetStringSetting(Find(values, TfToken("cycles:denoising_upscaler")),
                                              "none") == "super_resolution";
#endif
  Read(denoiser.dlssFinal, values, HdCyclesRenderSettingsTokens->denoisingDlssFinal);
  return denoiser;
}

ResolvedSettings::Sampling ResolveSampling(const HdRenderSettingsMap &values, const bool viewport)
{
  ResolvedSettings::Sampling sampling;
  const auto enabled = [&](const TfToken &key) {
    bool on = false;
    Read(on, values, key);
    return on;
  };

  /* Like Blender's sync_integrator, the viewport has its own adaptive sampling toggle, threshold
   * and min samples, final renders the integrator's sockets. Unauthored, the toggle and min
   * samples are the socket defaults (the UI's too, rendersettings2ds.py load_sockets). */
  const std::pair<const char *, TfToken> adaptive[] = {
      {"use_adaptive_sampling",
       viewport ? HdCyclesRenderSettingsTokens->usePreviewAdaptiveSampling :
                  HdCyclesRenderSettingsTokens->useAdaptiveSampling},
      {"adaptive_threshold",
       viewport ? HdCyclesRenderSettingsTokens->previewAdaptiveThreshold :
                  HdCyclesRenderSettingsTokens->adaptiveThreshold},
      {"adaptive_min_samples",
       viewport ? HdCyclesRenderSettingsTokens->previewAdaptiveMinSamples :
                  HdCyclesRenderSettingsTokens->adaptiveMinSamples}};
  if (viewport) {
    const float threshold = ResolvedSettings::Sampling::previewAdaptiveThreshold;
    sampling.adaptive["adaptive_threshold"] = VtValue(threshold);
  }
  for (const auto &[name, key] : adaptive) {
    const VtValue value = Find(values, key);
    if (!value.IsEmpty()) {
      sampling.adaptive[name] = value;
    }
  }

  /* Blender's Automatic pattern, the default (sync.cpp sync_integrator). */
  if (viewport) {
    sampling.pattern = SAMPLING_PATTERN_BLUE_NOISE_FIRST;
  }
  const ustring pattern(
      GetStringSetting(Find(values, HdCyclesRenderSettingsTokens->samplingPattern), "automatic"));
  const NodeEnum *const patterns =
      Integrator::get_node_type()->find_input(ustring("sampling_pattern"))->enum_values;
  if (patterns->exists(pattern)) {
    sampling.pattern = SamplingPattern((*patterns)[pattern]);
  }

  /* Only for the Classic (Tabulated Sobol) pattern and in the viewport only with its Viewport
   * toggle. */
  sampling.scrambling = sampling.pattern == SAMPLING_PATTERN_TABULATED_SOBOL &&
                        (!viewport ||
                         enabled(HdCyclesRenderSettingsTokens->previewScramblingDistance));
  Read(sampling.scramblingDistance, values, HdCyclesRenderSettingsTokens->scramblingDistance);
  sampling.scramblingDistance = std::max(0.0f, sampling.scramblingDistance);
  sampling.autoScrambling = enabled(HdCyclesRenderSettingsTokens->autoScramblingDistance);

  /* Animated seed: a seed per frame, and per subframe. */
  Read(sampling.seed, values, HdCyclesRenderSettingsTokens->seed);
  if (enabled(HdCyclesRenderSettingsTokens->useAnimatedSeed)) {
    double frame = 0.0;
    Read(frame, values, HdCyclesRenderSettingsTokens->houdiniFrame);
    /* A whole frame from time * fps rounding (2.9999999) is that frame, not a subframe. */
    if (std::abs(frame - std::round(frame)) < 1e-4) {
      frame = std::round(frame);
    }
    const int cfra = int(std::floor(frame));
    const float subframe = float(frame - cfra);
    uint seed = hash_uint2(uint(cfra), uint(sampling.seed));
    if (subframe != 0.0f) {
      seed += hash_uint2(uint(int(subframe * float(INT_MAX))), uint(sampling.seed));
    }
    sampling.seed = int(seed);
  }
  return sampling;
}

/* Override Lighting, a menu token or the mode's index, as cycles:fake_caustics and Karma's int. */
int ResolveOverrideLighting(const VtValue &value)
{
  const auto mode = std::find(std::begin(OverrideLightingModes),
                              std::end(OverrideLightingModes),
                              GetStringSetting(value, ""));
  if (mode != std::end(OverrideLightingModes)) {
    return int(mode - std::begin(OverrideLightingModes));
  }
  const int index = VtValue::Cast<int>(value).GetWithDefault(0);
  return index >= 0 && index < 4 ? index : 0;
}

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

}  // namespace

HdRenderSettingsMap ResolveKarmaSettings(const HdRenderSettingsMap &authored)
{
  HdRenderSettingsMap values = authored;
  for (const KarmaFallback &fallback : GetKarmaFallbacks()) {
    if (authored.count(fallback.cycles)) {
      continue;
    }
    const auto first = authored.find(fallback.karma.front());
    const VtValue value = fallback.value(authored,
                                         first == authored.end() ? VtValue() : first->second);
    if (!value.IsEmpty()) {
      values[fallback.cycles] = value;
    }
  }
  return values;
}

ResolvedSettings ResolveRenderSettings(const HdRenderSettingsMap &authored)
{
  ResolvedSettings result;
  result.values = ResolveKarmaSettings(authored);
  const HdRenderSettingsMap &values = result.values;

  Read(result.viewport, values, HdCyclesRenderSettingsTokens->houdiniViewport);
  Read(result.threads, values, HdCyclesRenderSettingsTokens->threads);
  Read(result.metersPerUnit, values, HdCyclesRenderSettingsTokens->stageMetersPerUnit);
  Read(result.upAxis, values, HdCyclesRenderSettingsTokens->stageUpAxis);

  Read(result.samples, values, HdCyclesRenderSettingsTokens->samples);
  if (result.samples) {
    result.samples = std::clamp(*result.samples, 1, int(Integrator::MAX_SAMPLES));
  }
  Read(result.timeLimit, values, HdCyclesRenderSettingsTokens->timeLimit);
  result.sampleSubset = ResolveSampleSubset(values);
  result.sockets = ResolveSockets(values);
  ResolveFastGi(result);
  ResolveMotionBlur(result);
  result.denoiser = ResolveDenoiser(values, result.viewport);
  result.sampling = ResolveSampling(values, result.viewport);

  result.dicing = ResolveDicing(values);
  result.culling = ResolveCulling(values);

  result.bake = ResolveBake(values);
  Read(result.bakeMargin, values, HdCyclesRenderSettingsTokens->bakeMargin);
  result.bakeMargin = std::max(0, result.bakeMargin);
  ResolveBakeNormals(result);

  Read(result.materialOverride, values, HdCyclesRenderSettingsTokens->materialOverride);
  result.fakeCaustics = ResolveFakeCaustics(values);
  /* The menu token, or its index (0 Manual, 1 On). */
  const VtValue shadowCaustics = Find(values, HdCyclesRenderSettingsTokens->shadowCaustics);
  result.shadowCaustics = GetStringSetting(shadowCaustics, "") == "on" ||
                          VtValue::Cast<int>(shadowCaustics).GetWithDefault(0) == 1;
  result.outlines = ResolveOutlines(values);

  result.overrideLighting = ResolveOverrideLighting(
      Find(values, HdCyclesRenderSettingsTokens->overrideLighting));
  result.viewportLighting = ViewportLightingMode(
      Find(values, HdCyclesRenderSettingsTokens->lightingMode));
  Read(result.studioLight.light, values, HdCyclesRenderSettingsTokens->viewportStudioLight);
  Read(result.studioLight.file, values, HdCyclesRenderSettingsTokens->viewportStudioFile);
  Read(result.studioLight.strength, values, HdCyclesRenderSettingsTokens->viewportStudioStrength);
  Read(result.studioLight.rotation, values, HdCyclesRenderSettingsTokens->viewportStudioRotation);
  Read(result.studioLight.opacity, values, HdCyclesRenderSettingsTokens->viewportStudioOpacity);
  Read(result.lightMix, values, HdCyclesRenderSettingsTokens->viewportLightMix);
  Read(result.lightMixWeights, values, HdCyclesRenderSettingsTokens->viewportLightMixWeights);
  if (const VtValue value = Find(values, HdCyclesRenderSettingsTokens->transparentBackground);
      !value.IsEmpty())
  {
    result.transparentBackground = VtValue::Cast<bool>(value).GetWithDefault(false);
  }
  ResolveBackground(result);

  Read(result.depthOfFieldDisabled, values, HdCyclesRenderSettingsTokens->disableDepthOfField);
  Read(result.instanceArrays, values, HdCyclesRenderSettingsTokens->instanceArrays);
  Read(result.instanceArrayMin, values, HdCyclesRenderSettingsTokens->instanceArrayMin);
  result.instanceArrayMin = std::max(1, result.instanceArrayMin);
  Read(result.framesPerSecond, values, HdCyclesRenderSettingsTokens->houdiniFps);
  if (!authored.count(HdCyclesRenderSettingsTokens->curveShape)) {
    result.karmaCurveStyle = Find(values, TfToken("karma:object:curve_style"));
  }
  result.karmaPointStyle = Find(values, TfToken("karma:object:point_style"));

  result.dataWindow = Find(values, HdCyclesRenderSettingsTokens->dataWindowNDC);
  Read(result.imageFilters, values, TfToken("karma:global:imagefilter"));
  result.renderProducts = Find(values, TfToken("delegateRenderProducts"));
  Read(result.deepExcludeHoldouts, values, TfToken("karma:global:dcm_excludeholdouts"));

  Read(result.temporalDenoise, values, HdCyclesRenderSettingsTokens->denoisingTemporal);
  result.frame = Find(values, HdCyclesRenderSettingsTokens->houdiniFrame);
  if (const VtValue frame = VtValue::Cast<double>(result.frame); !frame.IsEmpty()) {
    const double number = frame.UncheckedGet<double>();
    result.denoiseFrame = int(std::lround(number));
    result.denoiseBetweenFrames = std::abs(number - std::round(number)) > 1e-4;
  }
  return result;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
