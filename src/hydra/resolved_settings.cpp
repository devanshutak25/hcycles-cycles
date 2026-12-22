/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/resolved_settings.h"
#include "hydra/karma_settings.h"
#include "hydra/node_util.h"
#include "hydra/render_delegate.h"
#include "scene/integrator.h"

#include <algorithm>
#include <cmath>
#include <memory>

#include <pxr/base/gf/vec3f.h>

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
  bool authored = values.count(HdCyclesRenderSettingsTokens->sampleOffset) != 0;
  for (const char *name : {"use_sample_subset", "sample_subset_offset", "sample_subset_length"}) {
    const VtValue value = Find(values, TfToken(std::string("cycles:integrator:") + name));
    if (!value.IsEmpty()) {
      authored = true;
      SetNodeValue(scratch.get(), *type->find_input(ustring(name)), value);
    }
  }
  if (!authored) {
    return {};
  }
  const Integrator &subset = static_cast<const Integrator &>(*scratch);
  return {subset.get_use_sample_subset(),
          subset.get_sample_subset_offset(),
          subset.get_sample_subset_length()};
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

  Read(result.metersPerUnit, values, HdCyclesRenderSettingsTokens->stageMetersPerUnit);
  Read(result.upAxis, values, HdCyclesRenderSettingsTokens->stageUpAxis);

  Read(result.samples, values, HdCyclesRenderSettingsTokens->samples);
  if (result.samples) {
    result.samples = std::clamp(*result.samples, 1, int(Integrator::MAX_SAMPLES));
  }
  Read(result.timeLimit, values, HdCyclesRenderSettingsTokens->timeLimit);
  result.sampleSubset = ResolveSampleSubset(values);

  result.dicing = ResolveDicing(values);
  result.culling = ResolveCulling(values);

  result.bake = ResolveBake(values);
  Read(result.bakeMargin, values, HdCyclesRenderSettingsTokens->bakeMargin);
  result.bakeMargin = std::max(0, result.bakeMargin);
  ResolveBakeNormals(result);

  Read(result.materialOverride, values, HdCyclesRenderSettingsTokens->materialOverride);
  result.fakeCaustics = ResolveFakeCaustics(values);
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
