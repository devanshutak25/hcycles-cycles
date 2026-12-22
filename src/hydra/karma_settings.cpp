/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/karma_settings.h"
#include "hydra/render_delegate.h"
#include "hydra/util.h"
#include "scene/hair.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <optional>

#include <pxr/base/js/json.h>
#include <pxr/base/tf/diagnostic.h>
#include <pxr/base/tf/stringUtils.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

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

/* The arguments of a `shift` filter. */
BakeShift GetBakeShift(const JsObject &args)
{
  const auto number = [](const JsValue &value, float &out) {
    if (value.IsReal() || value.IsInt()) {
      out = value.IsReal() ? float(value.GetReal()) : float(value.GetInt());
      return true;
    }
    return false;
  };
  BakeShift shift;
  /* A number for all three channels, or three numbers. */
  const auto vec = [&](const char *name, float (&out)[3]) {
    const auto it = args.find(name);
    if (it == args.end()) {
      return;
    }
    float x;
    if (number(it->second, x)) {
      std::fill_n(out, 3, x);
    }
    else if (it->second.IsArray()) {
      const JsArray &values = it->second.GetJsArray();
      for (size_t i = 0; i < 3 && i < values.size(); ++i) {
        number(values[i], out[i]);
      }
    }
  };
  vec("scale", shift.scale);
  vec("offset", shift.offset);
  if (const auto it = args.find("swizzle"); it != args.end() && it->second.IsString()) {
    const std::string &swizzle = it->second.GetString();
    for (size_t i = 0; i < 3 && i < swizzle.size(); ++i) {
      const size_t c = std::string("xyzrgb").find(swizzle[i]);
      shift.swizzle[i] = c == std::string::npos ? int(i) : int(c % 3);
    }
  }
  if (const auto it = args.find("skipbackgroundcolor"); it != args.end()) {
    shift.skip = number(it->second, shift.skipColor);
  }
  if (const auto it = args.find("ispremultipliedalpha"); it != args.end() && it->second.IsBool())
  {
    shift.premultiplied = it->second.GetBool();
  }
  if (const auto it = args.find("aovs"); it != args.end()) {
    shift.hasAovs = true;
    if (it->second.IsString()) {
      shift.aovs.push_back(it->second.GetString());
    }
    else if (it->second.IsArray()) {
      for (const JsValue &aov : it->second.GetJsArray()) {
        if (aov.IsString()) {
          shift.aovs.push_back(aov.GetString());
        }
      }
    }
  }
  return shift;
}

}  // namespace

KarmaImageFilters ParseKarmaImageFilters(const std::string &json)
{
  KarmaImageFilters result;
  if (json.empty()) {
    return result;
  }
  JsParseError error;
  const JsValue root = JsParseString(json, &error);
  if (!root.IsArray()) {
    if (json.find("\"shift\"") != std::string::npos) {
      /* Once per value: each SetRenderSetting of it parses it again. */
      static std::mutex mutex;
      static std::string warned;
      const std::lock_guard lock(mutex);
      if (warned != json) {
        warned = json;
        if (root.IsNull() && !error.reason.empty()) {
          TF_WARN("Could not parse the Karma image filters, line %u: %s: no shift filter applied",
                  error.line,
                  error.reason.c_str());
        }
        else {
          TF_WARN("The Karma image filters are not a JSON array: no shift filter applied");
        }
      }
    }
    return result;
  }
  for (const JsValue &filter : root.GetJsArray()) {
    if (!filter.IsArray()) {
      continue;
    }
    const JsArray &entry = filter.GetJsArray();
    if (entry.size() < 2 || !entry[0].IsString() || !entry[1].IsObject()) {
      continue;
    }
    const std::string &name = entry[0].GetString();
    const JsObject &args = entry[1].GetJsObject();
    if (name == "shift") {
      result.bakeShifts.push_back(GetBakeShift(args));
    }
    else if (name == "background") {
      const auto it = args.find("shadowcatcherenable");
      if (it != args.end() && ((it->second.IsBool() && it->second.GetBool()) ||
                               (it->second.IsInt() && it->second.GetInt() != 0)))
      {
        result.holdoutShadowAlpha = true;
      }
    }
    else if (name == "denoise") {
      const auto it = args.find("aovs");
      if (it != args.end() && it->second.IsArray()) {
        for (const JsValue &aov : it->second.GetJsArray()) {
          if (aov.IsString()) {
            result.denoiseAovs.push_back(aov.GetString());
          }
        }
      }
    }
  }
  return result;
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

  /* Karma's Outlines, karma:global:outline_<karma>, as authored (GetOutlineSettings converts
   * them). */
  const auto outline = [](const TfToken &cycles, const char *karma) {
    return KarmaFallback{cycles,
                         {TfToken(std::string("karma:global:outline_") + karma)},
                         [](const Settings &, const VtValue &first) { return first; }};
  };

  static const std::vector<KarmaFallback> fallbacks = {
      outline(HdCyclesOutlineSettingsTokens->enable, "enable"),
      outline(HdCyclesOutlineSettingsTokens->apply, "apply"),
      outline(HdCyclesOutlineSettingsTokens->linesAovs, "linesaovs"),
      outline(HdCyclesOutlineSettingsTokens->radius, "radius"),
      outline(HdCyclesOutlineSettingsTokens->primary, "primary"),
      outline(HdCyclesOutlineSettingsTokens->primarySamples, "primary_samples"),
      outline(HdCyclesOutlineSettingsTokens->primaryStencils, "primary_stencils"),
      outline(HdCyclesOutlineSettingsTokens->secondary, "secondary"),
      outline(HdCyclesOutlineSettingsTokens->secondarySamples, "secondary_samples"),
      outline(HdCyclesOutlineSettingsTokens->secondaryStencils, "secondary_stencils"),
      outline(HdCyclesOutlineSettingsTokens->mode, "mode"),
      outline(HdCyclesOutlineSettingsTokens->intensity, "intensity"),
      outline(HdCyclesOutlineSettingsTokens->fitMin, "fitmin"),
      outline(HdCyclesOutlineSettingsTokens->fitMax, "fitmax"),
      outline(HdCyclesOutlineSettingsTokens->depthBlend, "depthblend"),
      outline(HdCyclesOutlineSettingsTokens->depthThreshold, "depththreshold"),
      outline(HdCyclesOutlineSettingsTokens->color, "color"),
      outline(HdCyclesOutlineSettingsTokens->debug, "debug"),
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

HDCYCLES_NAMESPACE_CLOSE_SCOPE
