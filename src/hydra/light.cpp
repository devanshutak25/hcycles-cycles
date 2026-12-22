/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/light.h"
#include "hydra/instancer.h"
#include "hydra/material.h"
#ifdef WITH_HYDRA_MATERIALX
#  include "hydra/materialx.h"
#endif
#include "hydra/node_util.h"
#ifdef WITH_HOUDINI_IMAGES
#  include "hydra/houdini_image.h"
#endif
#include "hydra/session.h"
#include "hydra/si_observer.h"
#include "hydra/util.h"
#include "kernel/svm/math_util.h"
#include "kernel/types.h"
#include "scene/background.h"
#include "scene/light.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "session/session.h"
#include "util/hash.h"
#include "util/colorspace.h"
#include "util/ies.h"
#include "util/path.h"
#include "util/thread.h"
#include "util/time.h"
#include "util/transform.h"

#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/hd/instancedBySchema.h>
#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/materialBindingSchema.h>
#include <pxr/imaging/hd/materialBindingsSchema.h>
#include <pxr/imaging/hd/materialConnectionSchema.h>
#include <pxr/imaging/hd/materialNetworkSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/visibilitySchema.h>
#include <pxr/imaging/hd/xformSchema.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usdLux/tokens.h>

#include <algorithm>
#include <array>
#include <set>
#include <tuple>

HDCYCLES_NAMESPACE_OPEN_SCOPE

extern Transform convert_transform(const GfMatrix4d &matrix);

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
    (visibleInPrimaryRay)
    ((karmaRenderLightGeo, "inputs:karma:light:renderlightgeo"))
    ((karmaSpread, "inputs:karma:light:spread"))
    ((karmaSingleSided, "inputs:karma:light:singlesided"))
    ((karmaGeoCastsShadow, "inputs:karma:light:lightgeocastsshadow"))
    ((karmaContributesCaustics, "inputs:karma:light:contributescaustics"))
    (falloff)
    ((visibleCamera, "inputs:cycles:light:visible_camera"))
    ((useMis, "inputs:cycles:light:use_mis"))
    ((useCaustics, "inputs:cycles:light:use_caustics"))
    ((maxBounces, "inputs:cycles:light:max_bounces"))
    ((lightgroup, "inputs:cycles:light:lightgroup"))
    ((karmaLpeTag, "inputs:karma:light:lpetag"))
    ((worldMaterial, "inputs:cycles:light:world_material"))
    ((spread, "inputs:cycles:light:spread"))
    ((isPortal, "inputs:cycles:light:is_portal"))
    ((softFalloff, "inputs:cycles:light:use_soft_falloff"))
    ((mapResolution, "inputs:cycles:light:map_resolution"))
    ((worldExposure, "inputs:cycles:light:world_exposure"))
    ((worldSaturation, "inputs:cycles:light:world_saturation"))
    ((worldRotation, "inputs:cycles:light:world_rotation"))
    (cycles)
    (kma)
    ((gobo, "kma_lfilter_gobo"))
    ((gel, "kma_lfilter_gel"))
    ((barndoor, "kma_lfilter_barndoor"))
    ((blocker, "kma_lfilter_blocker"))
    ((attenuation, "kma_lfilter_attenuation"))
    (style)
    (atten)
    (poly0)
    (poly1)
    (poly2)
    ((nearEdge, "near"))
    (nearfalloff)
    ((farEdge, "far"))
    (farfalloff)
    (rampnear)
    (rampfar)
    (ramp_keys)
    (ramp_values)
    (ramp_basis)
    (shape)
    (radius)
    (width)
    (height)
    (depth)
    (roundedcorner)
    (space)
    (map)
    (wrap)
    (decal)
    (repeat)
    (streak)
    (border)
    (tint)
    (intensity)
    (exposure)
    (diffuse)
    (specular)
    (uscale)
    (vscale)
    (uoffset)
    (voffset)
    (effect)
    (invert)
    (blur)
    (saturation)
    (gamma)
    (brightness)
    (contrast)
    ((karmaSky, "cycles:karmaSky"))
    (dome)
    (atmosphere)
    (isKMAskyDomeLight)
    (solar_altitude)
    (solar_azimuth)
    (turbidity)
    (horizon_blur)
    (computegroundcolor)
    (ground_albedo)
    (ground_color)
    (portals)
    (enableatmosphere)
    (rayleighcoeff)
    (rayleighdist)
    (miescattercoeff)
    (mieabsorpcoeff)
    (miedist)
    (miephase)
    (extraabsorpcoeff)
    (extraaltitude)
    (extrawidth)
);
// clang-format on

/* The inputs of Karma's gobo, gel, barndoor, blocker and attenuation light filters with their
 * schema defaults: only authored inputs reach Hydra. The barndoor's sides and edges default to 0
 * (FilterFloat). */
static const std::map<TfToken, VtValue> &LightFilterDefaults(const TfToken &id)
{
  static const std::map<TfToken, VtValue> gel = {
      {_tokens->tint, VtValue(GfVec3f(1.0f))},
      {_tokens->intensity, VtValue(1.0f)},
      {_tokens->exposure, VtValue(0.0f)},
      {_tokens->diffuse, VtValue(1.0f)},
      {_tokens->specular, VtValue(1.0f)},
      {_tokens->saturation, VtValue(1.0f)},
      {_tokens->gamma, VtValue(1.0f)},
      {_tokens->brightness, VtValue(0.0f)},
      {_tokens->contrast, VtValue(0.0f)},
  };
  static const std::map<TfToken, VtValue> gobo = {
      {_tokens->map, VtValue(SdfAssetPath())},
      {_tokens->wrap, VtValue(_tokens->decal)},
      {_tokens->border, VtValue(GfVec3f(0.0f))},
      {_tokens->tint, VtValue(GfVec3f(1.0f))},
      {_tokens->intensity, VtValue(1.0f)},
      {_tokens->exposure, VtValue(0.0f)},
      {_tokens->diffuse, VtValue(1.0f)},
      {_tokens->specular, VtValue(1.0f)},
      {_tokens->uscale, VtValue(1.0f)},
      {_tokens->vscale, VtValue(1.0f)},
      {_tokens->uoffset, VtValue(0.0f)},
      {_tokens->voffset, VtValue(0.0f)},
      {_tokens->effect, VtValue(1.0f)},
      {_tokens->invert, VtValue(0)},
      {_tokens->blur, VtValue(0.0f)},
  };
  static const std::map<TfToken, VtValue> barndoor = {
      {_tokens->tint, VtValue(GfVec3f(1.0f))},
      {_tokens->intensity, VtValue(1.0f)},
      {_tokens->exposure, VtValue(0.0f)},
      {_tokens->diffuse, VtValue(1.0f)},
      {_tokens->specular, VtValue(1.0f)},
      {_tokens->invert, VtValue(0)},
  };
  /* The blocker's intensity and falloff are those of its shader (Sdr) and of the Karma Blocker
   * Light Filter LOP, not the schema's 1 and 0 (no effect).
   * The blocker has no diffuse and specular inputs: 1 keeps the light's ray visibility. */
  static const std::map<TfToken, VtValue> blocker = {
      {_tokens->shape, VtValue(TfToken("sphere"))},
      {_tokens->radius, VtValue(0.5f)},
      {_tokens->width, VtValue(1.0f)},
      {_tokens->height, VtValue(1.0f)},
      {_tokens->depth, VtValue(1.0f)},
      {_tokens->roundedcorner, VtValue(0.1f)},
      {_tokens->falloff, VtValue(0.1f)},
      {_tokens->tint, VtValue(GfVec3f(1.0f))},
      {_tokens->intensity, VtValue(0.0f)},
      {_tokens->exposure, VtValue(0.0f)},
      {_tokens->invert, VtValue(0)},
      {_tokens->diffuse, VtValue(1.0f)},
      {_tokens->specular, VtValue(1.0f)},
  };
  /* Those of its shader (Sdr), as for the blocker: Ramp Near 0 and a white to black ramp, not the
   * schema's 1 and black to white. No diffuse and specular inputs either: 1 keeps the light's ray
   * visibility. */
  static const std::map<TfToken, VtValue> attenuation = {
      {_tokens->style, VtValue(TfToken("physical"))},
      {_tokens->atten, VtValue(1e6f)},
      {_tokens->poly0, VtValue(0.0f)},
      {_tokens->poly1, VtValue(0.0f)},
      {_tokens->poly2, VtValue(1.0f)},
      {_tokens->nearEdge, VtValue(0.0f)},
      {_tokens->nearfalloff, VtValue(0.1f)},
      {_tokens->farEdge, VtValue(1e6f)},
      {_tokens->farfalloff, VtValue(0.1f)},
      {_tokens->rampnear, VtValue(0.0f)},
      {_tokens->rampfar, VtValue(1e6f)},
      {_tokens->ramp_keys, VtValue(VtFloatArray{0.0f, 1.0f})},
      {_tokens->ramp_values, VtValue(VtVec3fArray{GfVec3f(1.0f), GfVec3f(0.0f)})},
      {_tokens->ramp_basis, VtValue(VtTokenArray{TfToken("linear"), TfToken("linear")})},
      {_tokens->diffuse, VtValue(1.0f)},
      {_tokens->specular, VtValue(1.0f)},
  };
  return id == _tokens->gobo        ? gobo :
         id == _tokens->barndoor    ? barndoor :
         id == _tokens->blocker     ? blocker :
         id == _tokens->attenuation ? attenuation :
                                      gel;
}

static float FilterFloat(const HdCyclesLightFilter &filter, const TfToken &name)
{
  const auto it = filter.params.find(name);
  const VtValue value = it != filter.params.end() ? VtValue::Cast<float>(it->second) : VtValue();
  return value.IsHolding<float>() ? value.UncheckedGet<float>() : 0.0f;
}

static float3 FilterColor(const HdCyclesLightFilter &filter, const TfToken &name)
{
  const auto it = filter.params.find(name);
  const VtValue value = it != filter.params.end() ? VtValue::Cast<GfVec3f>(it->second) :
                                                    VtValue();
  if (!value.IsHolding<GfVec3f>()) {
    return make_float3(FilterFloat(filter, name));
  }
  const GfVec3f &c = value.UncheckedGet<GfVec3f>();
  return make_float3(c[0], c[1], c[2]);
}

/* A token, string or asset path (resolved, else as authored) input. */
static std::string FilterString(const HdCyclesLightFilter &filter, const TfToken &name)
{
  const auto it = filter.params.find(name);
  if (it == filter.params.end()) {
    return "";
  }
  const VtValue &value = it->second;
  if (value.IsHolding<TfToken>()) {
    return value.UncheckedGet<TfToken>().GetString();
  }
  if (value.IsHolding<std::string>()) {
    return value.UncheckedGet<std::string>();
  }
  if (value.IsHolding<SdfAssetPath>()) {
    const SdfAssetPath &path = value.UncheckedGet<SdfAssetPath>();
    return path.GetResolvedPath().empty() ? path.GetAssetPath() : path.GetResolvedPath();
  }
  return "";
}

/* The gobo, gel, barndoor, blocker and attenuation light filters of a light ("light:filters"), in
 * order. Other filters (RenderMan's) are warned about and left out. The filter prims are not
 * synced: they stay in the scene index as "lightFilter" prims, with the filter as the
 * "lightFilter" terminal of their "kma" material network. */
std::vector<HdCyclesLightFilter> ReadLightFilters(
    HdSceneDelegate *sceneDelegate,
    const HdContainerDataSourceHandle &lightDs,
    const SdfPath &id,
    const TfToken &lightType)
{
  std::vector<HdCyclesLightFilter> filters;
  /* Cylinder lights (HdCyclesCylinderLight) and geometry lights (HdCyclesGeometryLight): no
   * attenuation, constant tints and intensities. */
  const bool cylinder = lightType == HdPrimTypeTokens->cylinderLight ||
                        lightType == HdPrimTypeTokens->meshLight;
  for (const SdfPath &path : LightFilterPaths(lightDs)) {
    const auto warn = [&](const std::string &message) {
      MaterialWarning("Light filter " + path.GetString() + ": " + message,
                      path.GetString() + "\n" + message);
    };
    const HdSceneIndexPrim prim = GetPrim(sceneDelegate, path);
    if (prim.primType != HdPrimTypeTokens->lightFilter) {
      warn("not found, ignored (a filter of " + id.GetString() + ")");
      continue;
    }
    const HdMaterialNetworkSchema network = HdMaterialSchema::GetFromParent(prim.dataSource)
                                                .GetMaterialNetwork(TfTokenVector{_tokens->kma});
    const HdTokenDataSourceHandle nodePath =
        network.GetTerminals().Get(HdMaterialTerminalTokens->lightFilter).GetUpstreamNodePath();
    const HdMaterialNodeSchema node = network.GetNodes().Get(
        nodePath ? nodePath->GetTypedValue(0.0f) : TfToken());
    TfToken filterId;
    if (const HdTokenDataSourceHandle ds = node.GetNodeIdentifier()) {
      filterId = ds->GetTypedValue(0.0f);
    }
    if (filterId.IsEmpty()) {
      filterId = GetTypedValue<TfToken>(node.GetRenderContextNodeIdentifiers(), _tokens->kma);
    }
    if (filterId != _tokens->gobo && filterId != _tokens->gel && filterId != _tokens->barndoor &&
        filterId != _tokens->blocker && filterId != _tokens->attenuation)
    {
      warn((filterId.IsEmpty() ? std::string("this light filter") : filterId.GetString()) +
           " is not supported, ignored");
      continue;
    }
    /* Their distance is infinite (dome, distant) or not in the mesh's shader (cylinder). */
    if (filterId == _tokens->attenuation &&
        (lightType == HdPrimTypeTokens->domeLight ||
         lightType == HdPrimTypeTokens->distantLight || cylinder))
    {
      warn("an attenuation of a dome, distant, cylinder or geometry light is ignored");
      continue;
    }

    HdCyclesLightFilter &filter = filters.emplace_back();
    filter.path = path;
    filter.id = filterId;
    /* The category of its filterLink collection: HdsiLightLinkingSceneIndex puts it on the
     * filter as lightFilterLink (the Hydra 1.0 name). */
    filter.linkCategory = GetTypedValue<TfToken>(
        HdLightSchema::GetFromParent(prim.dataSource).GetContainer(), HdTokens->lightFilterLink);
    filter.params = LightFilterDefaults(filterId);
    filter.network = network.GetContainer();
    filter.primDs = prim.dataSource;
    const auto inputName = [](const TfToken &name) {
      const std::string &text = name.GetString();
      return TfStringStartsWith(text, "inputs:") ? TfToken(text.substr(7)) : name;
    };
    const HdMaterialNodeParameterContainerSchema params = node.GetParameters();
    for (const TfToken &name : params.GetNames()) {
      if (const HdSampledDataSourceHandle value = params.Get(name).GetValue()) {
        filter.params[inputName(name)] = value->GetValue(0.0f);
      }
    }
    const HdMaterialConnectionVectorContainerSchema connections = node.GetInputConnections();
    for (const TfToken &name : connections.GetNames()) {
      const HdMaterialConnectionVectorSchema vector = connections.Get(name);
      if (vector.GetNumElements() == 0) {
        continue;
      }
      const HdMaterialConnectionSchema connection = vector.GetElement(0);
      const HdTokenDataSourceHandle upstream = connection.GetUpstreamNodePath();
      const HdTokenDataSourceHandle output = connection.GetUpstreamNodeOutputName();
      if (upstream) {
        filter.links[inputName(name)] = {upstream->GetTypedValue(0.0f),
                                         output ? output->GetTypedValue(0.0f) : TfToken()};
      }
    }

    for (const auto &link : filter.links) {
#ifdef WITH_HYDRA_MATERIALX
      /* MaterialX nodes in the light shader (PopulateShaderGraph). */
      if ((link.first == _tokens->tint || link.first == _tokens->intensity) && !cylinder &&
          filterId != _tokens->blocker)
      {
        continue;
      }
#endif
      warn("connected input " + link.first.GetString() + " is not supported, its default is used");
    }
    if (filterId == _tokens->blocker) {
      /* Its tint and intensity are the light inside it, not factors of the whole light. */
      filter.links.clear();
      const std::string shape = FilterString(filter, _tokens->shape);
      if (shape != "sphere" && shape != "capsule" && shape != "box") {
        warn("blocker shape " + shape + " is not supported, it is a sphere");
      }
      /* The shape is in the space of the prim its space input names (the Karma Blocker Light
       * Filter LOP authors the filter's own path), else in world space: Karma ignores the filter
       * prim's own transform when space is unauthored (lightfilters_s38 B7).
       * shortcut: transform edits of another space prim do not update the light; map them to
       * its lights in HdCyclesResyncSceneIndex if blockers get animated that way. */
      const std::string space = FilterString(filter, _tokens->space);
      if (!space.empty() && SdfPath::IsValidPathString(space)) {
        const SdfPath spacePath = SdfPath(space).MakeAbsolutePath(path);
        const HdSceneIndexPrim spacePrim = spacePath == path ? prim :
                                                               GetPrim(sceneDelegate, spacePath);
        if (const auto matrix = HdXformSchema::GetFromParent(spacePrim.dataSource).GetMatrix()) {
          filter.space = matrix->GetTypedValue(0.0f);
        }
        else {
          warn("blocker space " + space + " has no transform, the blocker is in world space");
        }
      }
      else if (!space.empty()) {
        warn("blocker space " + space + " is not a prim path, the blocker is in world space");
      }
    }
    if (filterId == _tokens->gobo) {
      if (lightType == HdPrimTypeTokens->distantLight) {
        warn("a gobo of a distant light is not projected: only its tint, intensity and exposure "
             "apply");
      }
      else if (FilterString(filter, _tokens->map).empty()) {
        warn("gobo without a map: only its tint, intensity and exposure apply");
      }
      if (FilterFloat(filter, _tokens->blur) > 0.0f) {
        warn("gobo blur is approximated with cubic interpolation");
      }
    }
    if (filterId == _tokens->barndoor && lightType == HdPrimTypeTokens->domeLight) {
      warn("a barndoor of a dome light has no doors: only its tint, intensity and exposure apply");
    }
    if (filterId == _tokens->attenuation) {
      const std::string style = FilterString(filter, _tokens->style);
      if (style != "physical" && style != "none" && style != "half" && style != "quadratic" &&
          style != "decay" && style != "ramp")
      {
        warn("attenuation style " + style + " is not supported, the light is unchanged");
      }
    }
    /* Other lights scale their diffuse and glossy reflection. A dome light warns once in Sync(),
     * on the product with its own multipliers. */
    if (cylinder) {
      for (const TfToken &name : {_tokens->diffuse, _tokens->specular}) {
        if (FilterFloat(filter, name) != 1.0f) {
          warn("a " + name.GetString() +
               " multiplier other than 1 is not supported on cylinder and geometry lights: "
               "it is 1");
        }
      }
    }
  }

  for (const HdCyclesLightFilter &filter : filters) {
    if (filter.id == _tokens->gel &&
        int(FilterFloat(filter, _tokens->gamma) != 1.0f) +
                int(FilterFloat(filter, _tokens->contrast) != 0.0f) +
                int(FilterFloat(filter, _tokens->brightness) != 0.0f) +
                int(FilterFloat(filter, _tokens->saturation) != 1.0f) >
            1)
    {
      MaterialWarning("Light filter " + filter.path.GetString() +
                          ": the order of the gel's gamma, contrast, saturation and brightness "
                          "is approximated",
                      filter.path.GetString() + "\ngel");
    }
  }
  for (const HdCyclesLightFilter &filter : filters) {
    if (filter.linkCategory.IsEmpty()) {
      continue;
    }
    for (const TfToken &name : {_tokens->diffuse, _tokens->specular}) {
      if (FilterFloat(filter, name) != 1.0f) {
        MaterialWarning("Light filter " + filter.path.GetString() + ": its " + name.GetString() +
                            " multiplier applies to all objects, not only its linked ones",
                        filter.path.GetString() + "\nlinked " + name.GetString());
      }
    }
  }
  return filters;
}

void LinkLightFilters(HdCyclesSession *session,
                      const std::string &light,
                      const TfToken &sprimType,
                      std::vector<HdCyclesLightFilter> &filters)
{
  std::vector<TfToken> categories;
  for (const HdCyclesLightFilter &filter : filters) {
    categories.push_back(filter.linkCategory);
  }
  const std::vector<int> bits = session->SetFilterLinks(light, sprimType, categories);
  for (size_t i = 0; i < filters.size(); ++i) {
    filters[i].linkBit = bits[i];
  }
  if (session->session->params.shadingsystem == SHADINGSYSTEM_OSL &&
      std::any_of(bits.begin(), bits.end(), [](const int bit) { return bit >= 0; }))
  {
    MaterialWarning("Light " + light +
                        ": light filter linking needs SVM shading, with OSL linked filters apply "
                        "to all objects",
                    "light filter linking osl");
  }
}

/* The light (color times intensity and exposure, in USD units) through the constant parts of the
 * light filters, as measured in Karma: gels and gobos multiply it by their tint, intensity and
 * exposure. A gel first raises it to its gamma and applies its contrast around 0.5, and after
 * the tint scales its HSV saturation and adds its brightness. Connected inputs are linked in the
 * shader instead. */
static float3 ApplyFilterColors(float3 light,
                                const std::vector<HdCyclesLightFilter> &filters,
                                const HdCyclesLightFilter *linked)
{
  for (const HdCyclesLightFilter &filter : filters) {
    /* Filters linked to objects multiply the light in the shader (LightFilterTargets). */
    if (filter.linkBit >= 0 && &filter != linked) {
      continue;
    }
    /* A blocker's tint, intensity and exposure are the light inside it (BuildBlockerNodes), an
     * attenuation has none (BuildAttenuationNodes). */
    if (filter.id == _tokens->blocker || filter.id == _tokens->attenuation) {
      continue;
    }
    const auto value = [&](const TfToken &name, const float unlinked) {
      return filter.links.count(name) ? unlinked : FilterFloat(filter, name);
    };
    const bool gel = filter.id == _tokens->gel;
    /* shortcut: each correction is calibrated alone (test/lightfilters_s36), the order of gamma
     * and contrast, and of saturation and brightness, is not verified. */
    const float gamma = gel ? value(_tokens->gamma, 1.0f) : 1.0f;
    if (gamma != 1.0f) {
      light = power(max(light, zero_float3()), gamma);
    }
    const float contrast = gel ? value(_tokens->contrast, 0.0f) : 0.0f;
    if (contrast != 0.0f) {
      light = (light - make_float3(0.5f)) * (1.0f + contrast) + make_float3(0.5f);
    }
    if (!filter.links.count(_tokens->tint)) {
      light *= FilterColor(filter, _tokens->tint);
    }
    light *= value(_tokens->intensity, 1.0f) * exp2f(value(_tokens->exposure, 0.0f));
    const float saturation = gel ? value(_tokens->saturation, 1.0f) : 1.0f;
    if (saturation != 1.0f) {
      const float v = reduce_max(light);
      light = make_float3(v) + saturation * (light - make_float3(v));
    }
    if (gel) {
      light += make_float3(value(_tokens->brightness, 0.0f));
    }
  }
  return light;
}

float3 ApplyLightFilterColor(const float3 light, std::vector<HdCyclesLightFilter> &filters)
{
  const float3 unlinked = ApplyFilterColors(light, filters, nullptr);
  for (HdCyclesLightFilter &filter : filters) {
    if (filter.linkBit >= 0) {
      /* shortcut: exact for tints, intensities and exposures; a gel's gamma, contrast, saturation
       * and brightness as the factor they make of this light, 0 where it is 0 without them. */
      const float3 linked = ApplyFilterColors(light, filters, &filter);
      filter.linkFactor = make_float3(unlinked.x != 0.0f ? linked.x / unlinked.x : 0.0f,
                                      unlinked.y != 0.0f ? linked.y / unlinked.y : 0.0f,
                                      unlinked.z != 0.0f ? linked.z / unlinked.z : 0.0f);
    }
  }
  return unlinked;
}

/* The colorSpace metadata of a light's texture:file, which UsdImaging passes with the parameters
 * of the light's shader network, as for the asset inputs of materials. Empty when not authored. */
static std::string LightTextureColorSpace(const HdContainerDataSourceHandle &primDs)
{
  const HdMaterialNetworkSchema network = HdMaterialSchema::GetFromParent(primDs)
                                              .GetMaterialNetwork(TfTokenVector{_tokens->kma});
  const HdTokenDataSourceHandle nodePath =
      network.GetTerminals().Get(HdMaterialTerminalTokens->light).GetUpstreamNodePath();
  const HdMaterialNodeParameterContainerSchema params =
      network.GetNodes().Get(nodePath ? nodePath->GetTypedValue(0.0f) : TfToken()).GetParameters();
  for (const TfToken &name : {TfToken("inputs:texture:file"), HdLightTokens->textureFile}) {
    if (const HdTokenDataSourceHandle ds = params.Get(name).GetColorSpace()) {
      return ds->GetTypedValue(0.0f).GetString();
    }
  }
  return std::string();
}

/* The material if it has a Cycles network, else "" and the material in ignored. A missing material
 * (deactivated, not loaded yet) is kept: the light then renders its own shader, and the
 * material's first sync finds the light again (DeferSyncLightsOf). */
static std::string CyclesMaterial(HdSceneDelegate *sceneDelegate,
                                  const SdfPath &path,
                                  std::string &ignored)
{
  const HdSceneIndexPrim material = GetPrim(sceneDelegate, path);
  if (material.dataSource &&
      !HdMaterialSchema::GetFromParent(material.dataSource).GetMaterialNetwork(_tokens->cycles))
  {
    ignored = path.GetString();
    return "";
  }
  return path.GetString();
}

/* A material bound to the light (Assign Material) with a Cycles network, empty for none. Others
 * are skipped, so a material assigned to the whole stage does not become the world or replace the
 * shader of every light, and returned in `ignored`. */
static std::string BoundCyclesMaterial(HdSceneDelegate *sceneDelegate,
                                       const HdContainerDataSourceHandle &primDs,
                                       std::string &ignored)
{
  const HdMaterialBindingsSchema bindings = HdMaterialBindingsSchema::GetFromParent(primDs);
  HdMaterialBindingSchema binding = bindings.GetMaterialBinding(HdTokens->full);
  if (!binding) {
    binding = bindings.GetMaterialBinding();
  }
  const HdPathDataSourceHandle pathDs = binding.GetPath();
  if (!pathDs) {
    return "";
  }
  const SdfPath path = pathDs->GetTypedValue(0.0f);
  if (!path.IsPrimPath()) {
    return "";
  }
  return CyclesMaterial(sceneDelegate, path, ignored);
}

/* The inputs of a light that build its own shader (PopulateShaderGraph), which a bound material
 * replaces like Blender's light node tree: one warning lists the authored ones. */
static void WarnMaterialReplacesShading(const HdContainerDataSourceHandle &lightDs,
                                        const std::vector<HdCyclesLightFilter> &filters,
                                        const SdfPath &id)
{
  std::vector<std::string> ignored;
  const auto hasAsset = [&](const TfToken &name) {
    const auto ds = GetTypedDataSource<SdfAssetPath>(lightDs, name);
    return ds && !ds->GetTypedValue(0.0f).GetAssetPath().empty();
  };
  if (hasAsset(HdLightTokens->textureFile)) {
    ignored.push_back("texture");
  }
  if (hasAsset(HdLightTokens->shapingIesFile)) {
    ignored.push_back("IES profile");
  }
  if (GetTypedValue<float>(lightDs, HdLightTokens->shapingConeAngle, 90.0f) < 90.0f ||
      GetTypedValue<float>(lightDs, HdLightTokens->shapingConeSoftness, 0.0f) > 0.0f)
  {
    ignored.push_back("cone");
  }
  if (GetTypedValue<float>(lightDs, HdLightTokens->shapingFocus, 0.0f) > 0.0f) {
    ignored.push_back("focus");
  }
  for (const char *side : {"left", "right", "top", "bottom"}) {
    if (GetTypedValue<float>(lightDs, TfToken(std::string("barndoor") + side), 0.0f) > 1e-5f) {
      ignored.push_back("barn doors");
      break;
    }
  }
  if (!GetTypedValue<std::string>(lightDs, _tokens->falloff, "").empty()) {
    ignored.push_back("falloff");
  }
  for (const HdCyclesLightFilter &filter : filters) {
    if (filter.id == _tokens->gobo || filter.id == _tokens->barndoor ||
        filter.id == _tokens->blocker || filter.id == _tokens->attenuation ||
        !filter.links.empty() || filter.linkBit >= 0)
    {
      ignored.push_back("light filter " + filter.path.GetString());
    }
  }
  if (!ignored.empty()) {
    MaterialWarning("Light " + id.GetString() + ": a Cycles material is bound, its " +
                        TfStringJoin(ignored, ", ") +
                        " are ignored (build them as nodes in the material)",
                    id.GetString() + "\nmaterial");
  }
}

/* The rotation of a dome light's world: its transform without scale and translation, then the
 * offset (a Karma sky's domeOffset), then the Cycles tab's Rotation around its +Y. */
static Transform DomeRotation(const Object *object,
                              const float worldRotation,
                              const Transform &offset = transform_identity())
{
  Transform rotation = object->get_tfm();
  for (int i = 0; i < 3; i++) {
    transform_set_column(&rotation, i, normalize(transform_get_column(&rotation, i)));
  }
  transform_set_column(&rotation, 3, zero_float3());
  return rotation * offset * transform_rotate(worldRotation, make_float3(0.0f, 1.0f, 0.0f));
}

/* Cycles' multiple scattering sky against Karma's sky atmosphere, measured by the starforge
 * Houdini fork (Apache-2.0) on its own rig: the two are not in the same units. Hosek-Wilkie needs
 * no factor for Karma's sky dome. */
static constexpr float kKarmaAtmosphereScale = 0.0041f;

HdCyclesLight::HdCyclesLight(const SdfPath &sprimId, const TfToken &lightType)
    : HdLight(sprimId), _lightType(lightType)
{
}

HdCyclesLight::~HdCyclesLight() = default;

HdDirtyBits HdCyclesLight::GetInitialDirtyBitsMask() const
{
  return DirtyBits::DirtyTransform | DirtyBits::DirtyParams | DirtyBits::DirtyCollection;
}

void HdCyclesLight::Sync(HdSceneDelegate *sceneDelegate,
                         HdRenderParam *renderParam,
                         HdDirtyBits *dirtyBits)
{
  if (*dirtyBits == DirtyBits::Clean) {
    return;
  }

  /* An existing light does not wait for the session thread's scene update in the viewport, like
   * HdCyclesGeometry::Sync. The first sync creates the light and always waits. */
  const bool tryLock = _light &&
                       static_cast<HdCyclesSession *>(renderParam)->CanDeferSync(_deferredSince);
  Initialize(renderParam);

  const SceneLock lock(renderParam, tryLock);

  const SdfPath &id = GetId();
  if (!lock.OwnsLock()) {
    if (_deferredSince == 0.0) {
      _deferredSince = time_dt();
    }
    _deferredBits |= *dirtyBits;
    *dirtyBits = DirtyBits::Clean;
    static_cast<HdCyclesSession *>(renderParam)->DeferSync(id, _lightType);
    return;
  }
  _deferredSince = 0.0;
  *dirtyBits |= std::exchange(_deferredBits, HdDirtyBits(0));

  /* Light filter, sky and value conversion warnings in the render stats, like a material's.
   * These dirty bits read the filters and the sky again. */
  if (*dirtyBits & (DirtyBits::DirtyParams | DirtyBits::DirtyTransform)) {
    static_cast<HdCyclesSession *>(renderParam)->ClearMaterialWarnings(id.GetString());
  }
  const MaterialWarningScope warningScope(static_cast<HdCyclesSession *>(renderParam), id);

  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);
  const HdContainerDataSourceHandle &primDs = prim.dataSource;
  const HdContainerDataSourceHandle lightDs = HdLightSchema::GetFromParent(primDs).GetContainer();

  _instances.Sync(sceneDelegate, id, primDs, dirtyBits);
  if (*dirtyBits & DirtyBits::DirtyTransform) {
    _object->set_tfm(_instances.GetTransform());
  }

  // Light and shadow linking categories (HdsiLightLinkingSceneIndex), empty for all objects
  if (*dirtyBits & (DirtyBits::DirtyParams | DirtyBits::DirtyCollection)) {
    static_cast<HdCyclesSession *>(renderParam)
        ->SetLightLinks(_object->name.string(),
                        GetTypedValue<TfToken>(lightDs, HdTokens->lightLink, TfToken()),
                        GetTypedValue<TfToken>(lightDs, HdTokens->shadowLink, TfToken()));
  }

  /* A material bound to the light with a Cycles network, like in Blender: the world of a dome
   * light (the World Material setting wins), the shader of the other lights. Its shader is
   * nullptr until the material's first sync, which syncs the light again (DeferSyncLightsOf). */
  std::string material;
  Shader *materialShader = nullptr;

  /* Normalization depends on the light size in world space. */
  if (*dirtyBits & (DirtyBits::DirtyParams | DirtyBits::DirtyTransform)) {
    _filters = ReadLightFilters(sceneDelegate, lightDs, id, _lightType);
    LinkLightFilters(
        static_cast<HdCyclesSession *>(renderParam), _object->name.string(), _lightType, _filters);
    if (_lightType == HdPrimTypeTokens->domeLight) {
      ReadSky(lightDs, renderParam);
      material = GetTypedValue<std::string>(lightDs, _tokens->worldMaterial, "");
    }
    std::string ignoredMaterial;
    if (SdfPath::IsValidPathString(material) && SdfPath(material).IsPrimPath()) {
      /* Without a Cycles network the binding or the dome's own shader is the world. */
      material = CyclesMaterial(sceneDelegate, SdfPath(material), ignoredMaterial);
    }
    if (material.empty()) {
      std::string ignoredBinding;
      material = BoundCyclesMaterial(sceneDelegate, primDs, ignoredBinding);
      if (ignoredMaterial.empty()) {
        ignoredMaterial = ignoredBinding;
      }
    }
    static_cast<HdCyclesSession *>(renderParam)
        ->SetIgnoredMaterial(_light, ignoredMaterial, _lightType);
    if (!SdfPath::IsValidPathString(material)) {
      material.clear();
    }
    if (_lightType != HdPrimTypeTokens->domeLight && !material.empty()) {
      materialShader = static_cast<HdCyclesSession *>(renderParam)->FindMaterialShader(material);
      WarnMaterialReplacesShading(lightDs, _filters, id);
    }

    float3 strength = make_float3(1.0f, 1.0f, 1.0f);

    {
      const GfVec3f color = GetTypedValue<GfVec3f>(
          lightDs, HdLightTokens->color, GfVec3f(1.0f, 1.0f, 1.0f));
      strength = make_float3(color[0], color[1], color[2]);
    }

    strength *= exp2(GetTypedValue<float>(lightDs, HdLightTokens->exposure, 0.0f));
    strength *= GetTypedValue<float>(lightDs, HdLightTokens->intensity, 1.0f);
    /* The light's own shader has the color temperature as a Blackbody node, a material does not:
     * in the strength, like Blender's light temperature with a node tree. Also with light filters:
     * a gel's gamma, contrast and brightness work on the color with its temperature, as in Karma
     * (PopulateShaderGraph then adds no node). */
    if ((materialShader || !_filters.empty()) && !_sky.dome && !_sky.atmosphere &&
        GetTypedValue<bool>(lightDs, HdLightTokens->enableColorTemperature, false))
    {
      const float temperature = GetTypedValue<float>(
          lightDs, HdLightTokens->colorTemperature, 6500.0f);
      /* As BlackbodyNode::constant_fold. */
      strength *= max(lock.scene->shader_manager->rec709_to_scene_linear(
                          svm_math_blackbody_color_rec709(temperature)),
                      zero_float3());
    }
    strength = ApplyLightFilterColor(strength, _filters);

    if (_lightType != HdPrimTypeTokens->domeLight && _lightType != HdPrimTypeTokens->distantLight)
    {
      /* Convert from intensity to radiant flux. */
      strength *= M_PI_F;
    }

    /* We dont use Blender's normalization, but calculate our own values to match USDLux.
    Normalization code is taken from:
    https://openusd.org/dev/user_guides/schemas/usdLux/LightAPI.html#lightapi-inputs-normalize */
    bool normalize = GetTypedValue<bool>(lightDs, HdLightTokens->normalize, false);

    float area = 1.0f;

    _light->set_normalize(false);

    // Cycles light settings from "inputs:cycles:light:<setting>" attributes, like Blender's light
    // and object Visibility panels; unauthored settings use Blender's defaults, except that the
    // camera doesn't see lights unless asked to, like with Karma. The camera sees a dome light (the
    // world) unless told not to, like Blender's World and Karma's dome.
    static const std::pair<TfToken, uint> rayVisibility[] = {
        {TfToken("inputs:cycles:light:visible_diffuse"), PATH_RAY_VISIBILITY_DIFFUSE},
        {TfToken("inputs:cycles:light:visible_glossy"), PATH_RAY_VISIBILITY_GLOSSY},
        {TfToken("inputs:cycles:light:visible_transmission"), PATH_RAY_VISIBILITY_TRANSMIT},
        {TfToken("inputs:cycles:light:visible_volume_scatter"),
         PATH_RAY_VISIBILITY_VOLUME_SCATTER},
    };
    uint visibility = PATH_RAY_VISIBILITY_ALL & ~PATH_RAY_VISIBILITY_CAMERA;
    if (GetTypedValue<bool>(
            lightDs,
            _tokens->visibleCamera,
            GetTypedValue<bool>(
                lightDs,
                _tokens->visibleInPrimaryRay,
                GetKarmaLightValue<bool>(lightDs,
                                         _tokens->karmaRenderLightGeo,
                                         _lightType == HdPrimTypeTokens->domeLight))))
    {
      visibility |= PATH_RAY_VISIBILITY_CAMERA;
    }
    // Karma's light Contributions for the rays without a Cycles setting
    const uint karmaRays = KarmaLightContributions(lightDs);
    for (const auto &[token, ray] : rayVisibility) {
      if (!GetTypedValue<bool>(lightDs, token, (karmaRays & ray) != 0)) {
        visibility &= ~ray;
      }
    }
    /* USD's diffuse and specular multipliers, times those of the light filters. Any value, 0
     * included, scales the light's diffuse or glossy reflection in the kernel, so each lobe of a
     * mixed material converges to its own factor. Only when both are 0 the light turns off its
     * diffuse and glossy rays instead (exact without a scaled lobe left, no kernel feature). The
     * world has no multipliers: 0 turns off its rays, other values are 1. */
    float diffuse = max(GetTypedValue<float>(lightDs, HdLightTokens->diffuse, 1.0f), 0.0f);
    float specular = max(GetTypedValue<float>(lightDs, HdLightTokens->specular, 1.0f), 0.0f);
    for (const HdCyclesLightFilter &filter : _filters) {
      diffuse *= max(FilterFloat(filter, _tokens->diffuse), 0.0f);
      specular *= max(FilterFloat(filter, _tokens->specular), 0.0f);
    }
    const bool dome = _lightType == HdPrimTypeTokens->domeLight;
    if (dome &&
        ((diffuse != 0.0f && diffuse != 1.0f) || (specular != 0.0f && specular != 1.0f)))
    {
      MaterialWarning("Light " + id.GetString() +
                          ": diffuse and specular multipliers other than 0 or 1 are not "
                          "supported on a dome light: they are 1",
                      id.GetString() + "\nmultiplier");
    }
    /* Karma light settings without a Cycles counterpart, when not at Karma's default. */
    if (!dome && GetKarmaLightValue<bool>(lightDs, _tokens->karmaGeoCastsShadow, false)) {
      MaterialWarning("Light " + id.GetString() +
                          ": Karma Light Geometry Casts Shadow is not supported: Cycles lights "
                          "cast no shadows",
                      id.GetString() + "\nlightgeocastsshadow");
    }
    if ((_lightType == HdPrimTypeTokens->rectLight ||
         _lightType == HdPrimTypeTokens->diskLight) &&
        !GetKarmaLightValue<bool>(lightDs, _tokens->karmaSingleSided, true))
    {
      MaterialWarning("Light " + id.GetString() +
                          ": Karma Single Sided off is not supported: Cycles area lights emit "
                          "from their front only",
                      id.GetString() + "\nsinglesided");
    }
    if (!GetKarmaLightValue<bool>(lightDs, _tokens->karmaContributesCaustics, true)) {
      MaterialWarning("Light " + id.GetString() +
                          ": Karma Contributes to Caustics off is not supported: the light "
                          "lights caustic paths",
                      id.GetString() + "\ncontributescaustics");
    }
    if (dome || (diffuse == 0.0f && specular == 0.0f)) {
      if (diffuse == 0.0f) {
        visibility &= ~PATH_RAY_VISIBILITY_DIFFUSE;
      }
      if (specular == 0.0f) {
        visibility &= ~PATH_RAY_VISIBILITY_GLOSSY;
      }
      diffuse = specular = 1.0f;
    }
    _light->set_diffuse_factor(diffuse);
    _light->set_specular_factor(specular);
    _object->set_visibility(visibility);
    if (_lightType == HdPrimTypeTokens->domeLight && _object->visibility_is_modified()) {
      /* The world takes the dome's ray visibility in UpdateScene(). */
      static_cast<HdCyclesSession *>(renderParam)->lightsChanged = true;
    }
    const bool useMis = GetTypedValue<bool>(lightDs, _tokens->useMis, true);
    if (_lightType == HdPrimTypeTokens->domeLight) {
      static_cast<HdCyclesSession *>(renderParam)->SetDomeUseMis(_light, useMis);
    }
    else {
      _light->set_use_mis(useMis);
    }
    _light->set_use_caustics(GetTypedValue<bool>(lightDs, _tokens->useCaustics, false));
    _light->set_max_bounces(GetTypedValue<int>(lightDs, _tokens->maxBounces, 1024));

    /* Without a light group, Karma's LPE tag: light path expressions name tags as light groups. */
    std::string lightgroup = GetTypedValue<std::string>(lightDs, _tokens->lightgroup, "");
    if (lightgroup.empty()) {
      lightgroup = GetKarmaLightValue<std::string>(lightDs, _tokens->karmaLpeTag, "");
    }
    _object->set_lightgroup(lightgroup.empty() ? ustring() : ustring(lightgroup));
    /* UpdateScene() gives the world the light group of the first dome light. */

    /* Shadow Enable and Color in the kernel on the light's object (the world's for a dome),
     * instances copy it. Not Cast Shadow for Shadow Enable: with MIS it loses the light that
     * bounce rays would have brought through the blockers. */
    _object->set_shadow_color(LightShadowColor(lightDs, id, true));
    /* Shadow Distance on the light, the world takes the first visible dome's (UpdateScene). */
    _light->set_shadow_distance(LightShadowDistance(lightDs));
    if (_lightType == HdPrimTypeTokens->domeLight && _object->shadow_color_is_modified()) {
      /* A shadow-colored world samples also with Multiple Importance off, UpdateScene(). */
      static_cast<HdCyclesSession *>(renderParam)->lightsChanged = true;
    }

    /* The viewport light mix's settled weight of the light's group. */
    const float mixWeight =
        static_cast<HdCyclesSession *>(renderParam)->LightMixSceneWeight(lightgroup);

    if (_lightType == HdPrimTypeTokens->domeLight) {
      /* Blender's world Map Resolution, 0 is Auto (from the environment texture). */
      static_cast<BackgroundLight *>(_light)->set_map_resolution(
          max(GetTypedValue<int>(lightDs, _tokens->mapResolution, 0), 0));
      /* The mix weight is not in the light's strength: a world material does not use that, and at
       * weight 0 the volume of the material stays. */
      _worldStrength = exp2f(GetTypedValue<float>(lightDs, _tokens->worldExposure, 0.0f)) *
                       mixWeight;
      _worldSaturation = max(GetTypedValue<float>(lightDs, _tokens->worldSaturation, 1.0f), 0.0f);
      _worldRotation = GfDegreesToRadians(
          GetTypedValue<float>(lightDs, _tokens->worldRotation, 0.0f));
    }
    else if (_lightType == HdPrimTypeTokens->distantLight) {
      const float angleDeg = GetTypedValue<float>(lightDs, HdLightTokens->angle, 0.53f);
      const float angleRad = GfDegreesToRadians(angleDeg);
      static_cast<SunLight *>(_light)->set_angle(angleRad);

      const float max_theta = clamp(angleRad / 2.0f, 0.0f, M_PI_F);

      if (max_theta == 0.0f) {
        area = 1.0f;
      }
      else if (max_theta <= M_PI_2_F) {
        area = powf(sinf(max_theta), 2.0f) * M_PI_F;
      }
      else {
        area = (2.0f - powf(sinf(max_theta), 2.0f)) * M_PI_F;
      }
    }
    else if (_lightType == HdPrimTypeTokens->diskLight ||
             _lightType == HdPrimTypeTokens->rectLight)
    {
      AreaLight *area_light = static_cast<AreaLight *>(_light);

      /* Without a Cycles spread, Karma's 0 (parallel beams) to 1 (diffuse) as 0 to 180 degrees.
       * shortcut: linear, Karma's own curve between the ends is not documented. */
      area_light->set_spread(GfDegreesToRadians(clamp(
          GetTypedValue<float>(
              lightDs,
              _tokens->spread,
              180.0f * GetKarmaLightValue<float>(lightDs, _tokens->karmaSpread, 1.0f)),
          0.0f,
          180.0f)));
      area_light->set_is_portal(GetTypedValue<bool>(lightDs, _tokens->isPortal, false));

      /* A bound material's UV and Parametric map like texture:file and Karma, mirrored in U from
       * Blender's lamp UV: a negative size flips the U axis, the light's shape and normal stay. */
      const float mirrorU = materialShader ? -1.0f : 1.0f;
      if (_lightType == HdPrimTypeTokens->diskLight) {
        const float radius = GetTypedValue<float>(lightDs, HdLightTokens->radius, 0.5f);
        const float size = radius * 2.0f;
        area_light->set_sizeu(mirrorU * size);
        area_light->set_sizev(size);
      }
      else {
        const float width = GetTypedValue<float>(lightDs, HdLightTokens->width, 1.0f);
        const float height = GetTypedValue<float>(lightDs, HdLightTokens->height, 1.0f);
        area_light->set_sizeu(mirrorU * width);
        area_light->set_sizev(height);
      }

      area = area_light->area(_object->get_tfm());
    }
    else if (_lightType == HdPrimTypeTokens->sphereLight) {
      SpotLight *spot_light = static_cast<SpotLight *>(_light);
      const bool treatAsPoint = GetTypedValue<bool>(lightDs, UsdLuxTokens->treatAsPoint, false);
      const float radius = GetTypedValue<float>(lightDs, HdLightTokens->radius, 0.5f);

      const Transform &tfm = _object->get_tfm();
      const float scale_x = len(transform_get_column(&tfm, 0));
      const float scale_y = len(transform_get_column(&tfm, 1));
      const float scale_z = len(transform_get_column(&tfm, 2));
      const float avg_scale = (scale_x + scale_y + scale_z) / 3.0f;

      if (treatAsPoint || radius == 0.0f) {
        spot_light->set_radius(0.0f);
        area = 1.0f;
      }
      else {
        const float world_radius = radius * avg_scale;
        spot_light->set_radius(world_radius);
        area = 4.0f * M_PI_F * powf(world_radius, 2.0f);
      }

      spot_light->set_smooth(0.0f);
      /* Blender's Soft Falloff, off by default: a USD sphere light is a sphere, like in Karma. */
      spot_light->set_is_sphere(!GetTypedValue<bool>(lightDs, _tokens->softFalloff, false));
      _light->set_light_type(LIGHT_POINT);
    }

    if (normalize) {
      if (area != 0) {
        strength /= area;
      }
    }

    if (_lightType != HdPrimTypeTokens->domeLight) {
      strength *= mixWeight;
    }

    bool visible = true;
    if (auto ds = HdVisibilitySchema::GetFromParent(primDs).GetVisibility()) {
      visible = ds->GetTypedValue(0.0f);
    }
    /* Override Lighting turns every light source off, domes too (UpdateScene). */
    visible &= !_instances.IsEmpty() && !_sky.off &&
               static_cast<HdCyclesSession *>(renderParam)->GetOverrideLighting() == 0;
    /* Disable invisible lights by zeroing the strength
    So 'LightManager::test_enabled_lights' updates the enabled flag correctly */
    if (!visible) {
      strength = zero_float3();
    }

    if (_lightType == HdPrimTypeTokens->domeLight) {
      /* The world shader holds the dome's color and intensity. The kernel also multiplies the
       * light strength into sampled world light, so keep it at one (zero: hidden). */
      _domeStrength = strength;
      _light->set_strength(strength != zero_float3() ? one_float3() : zero_float3());
      if (_light->strength_is_modified() || _object->lightgroup_is_modified()) {
        /* UpdateScene() picks the visible domes and takes the light group of the first one. The
         * session thread may clear the light manager's tags before it runs. */
        static_cast<HdCyclesSession *>(renderParam)->lightsChanged = true;
      }
    }
    else {
      _light->set_strength(strength);
      if (_lightType == HdPrimTypeTokens->distantLight) {
        /* The sun of a Karma sky atmosphere: towards the light, which shines along its -Z. */
        const Transform &tfm = _object->get_tfm();
        static_cast<HdCyclesSession *>(renderParam)
            ->SetSun(GetId(),
                     safe_normalize(transform_direction(&tfm, make_float3(0.0f, 0.0f, 1.0f))),
                     /* Irradiance: strength is the disc radiance here. */
                     strength * area);
      }
    }
    _light->set_is_enabled(visible);

    _textureColorSpace = LightTextureColorSpace(primDs);
    PopulateShaderGraph(lightDs, renderParam);
  }
  /* Need to update shader graph when transform changes in case transform was baked into it */
  else if (_object->tfm_is_modified() && (_lightType == HdPrimTypeTokens->domeLight ||
                                          _shader->has_surface_spatial_varying))
  {
    PopulateShaderGraph(lightDs, renderParam);
  }

  if (*dirtyBits & (DirtyBits::DirtyTransform | DirtyBits::DirtyParams)) {
    HdCyclesSession *const session = static_cast<HdCyclesSession *>(renderParam);
    if (_lightType == HdPrimTypeTokens->domeLight) {
      /* A material as the world, like in Blender: its surface is the background, its volume
       * fills the scene. Sky and environment textures follow the light's rotation. */
      session->SetWorldMaterial(_light,
                                {material,
                                 DomeRotation(_object, _worldRotation),
                                 _shader,
                                 _worldStrength,
                                 _worldSaturation,
                                 true,
                                 _lightType,
                                 _light->get_strength() != zero_float3()});
    }
    else {
      /* The material's shader as the light's, like Blender's light node tree: the light's color,
       * intensity and size still scale it. Before the instances copy the light's shaders. */
      if (material.empty()) {
        session->RemoveWorldMaterial(_light);
      }
      else {
        session->SetWorldMaterial(
            _light, {material, transform_identity(), _shader, 1.0f, 1.0f, false, _lightType});
      }
      session->SetLightShader(_light, materialShader ? materialShader : _shader);
    }
  }

  if (_light->is_modified()) {
    _light->tag_update(lock.scene);
  }
  _instances.Update(lock.scene,
                    static_cast<HdCyclesSession *>(renderParam),
                    _object,
                    GetTypedValue<bool>(lightDs, HdLightTokens->normalize, false));
  // Light position and direction come from the object transform
  if (_object->is_modified()) {
    _object->tag_update(lock.scene);
  }

  *dirtyBits = DirtyBits::Clean;
}

static void BuildIESNodes(ShaderGraph *graph,
                          IESLightNode *iesNode,
                          float angleScale,
                          ShaderNode *outputNode)
{
  /* Transform Incoming to local light space and normalize */
  GeometryNode *geomNode = graph->create_node<GeometryNode>();
  VectorTransformNode *xformNode = graph->create_node<VectorTransformNode>();
  xformNode->set_transform_type(NODE_VECTOR_TRANSFORM_TYPE_VECTOR);
  xformNode->set_convert_from(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_WORLD);
  xformNode->set_convert_to(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_OBJECT);
  graph->connect(geomNode->output("Incoming"), xformNode->input("Vector"));

  VectorMathNode *normNode = graph->create_node<VectorMathNode>();
  normNode->set_math_type(NODE_VECTOR_MATH_NORMALIZE);
  graph->connect(xformNode->output("Vector"), normNode->input("Vector1"));

  SeparateXYZNode *sepNode = graph->create_node<SeparateXYZNode>();
  graph->connect(normNode->output("Vector"), sepNode->input("Vector"));

  ShaderOutput *outZ = sepNode->output("Z");
  ShaderOutput *iesFacOutput = iesNode->output("Fac");

  if (angleScale != 0.0f && angleScale != 1.0f) {
    /* In local light space, emission axis is -Z -> cos(theta) = -Z */
    MathNode *negZNode = graph->create_node<MathNode>();
    negZNode->set_math_type(NODE_MATH_MULTIPLY);
    negZNode->set_value2(-1.0f);
    graph->connect(sepNode->output("Z"), negZNode->input("Value1"));

    ClampNode *clampCosNode = graph->create_node<ClampNode>();
    clampCosNode->set_min(-1.0f);
    clampCosNode->set_max(1.0f);
    graph->connect(negZNode->output("Value"), clampCosNode->input("Value"));

    MathNode *acosNode = graph->create_node<MathNode>();
    acosNode->set_math_type(NODE_MATH_ARCCOSINE);
    graph->connect(clampCosNode->output("Result"), acosNode->input("Value1"));

    ShaderOutput *scaledThetaOutput = nullptr;
    if (angleScale > 0.0f) {
      MathNode *scaleThetaNode = graph->create_node<MathNode>();
      scaleThetaNode->set_math_type(NODE_MATH_MULTIPLY);
      scaleThetaNode->set_value2(1.0f / angleScale);
      graph->connect(acosNode->output("Value"), scaleThetaNode->input("Value1"));
      scaledThetaOutput = scaleThetaNode->output("Value");
    }
    else {
      MathNode *scaleThetaNode = graph->create_node<MathNode>();
      scaleThetaNode->set_math_type(NODE_MATH_MULTIPLY);
      scaleThetaNode->set_value2(1.0f / -angleScale);
      graph->connect(acosNode->output("Value"), scaleThetaNode->input("Value1"));

      MathNode *addThetaNode = graph->create_node<MathNode>();
      addThetaNode->set_math_type(NODE_MATH_ADD);
      addThetaNode->set_value2(M_PI_F * (1.0f - 1.0f / -angleScale));
      graph->connect(scaleThetaNode->output("Value"), addThetaNode->input("Value1"));
      scaledThetaOutput = addThetaNode->output("Value");
    }

    ClampNode *clampThetaNode = graph->create_node<ClampNode>();
    clampThetaNode->set_min(0.0f);
    clampThetaNode->set_max(M_PI_F - 0.005f);
    graph->connect(scaledThetaOutput, clampThetaNode->input("Value"));

    /* New Z = -cos(theta_ies) */
    MathNode *cosNode = graph->create_node<MathNode>();
    cosNode->set_math_type(NODE_MATH_COSINE);
    graph->connect(clampThetaNode->output("Result"), cosNode->input("Value1"));

    MathNode *newZNode = graph->create_node<MathNode>();
    newZNode->set_math_type(NODE_MATH_MULTIPLY);
    newZNode->set_value2(-1.0f);
    graph->connect(cosNode->output("Value"), newZNode->input("Value1"));
    outZ = newZNode->output("Value");

    /* New XY magnitude = sin(theta_ies) */
    MathNode *sinNode = graph->create_node<MathNode>();
    sinNode->set_math_type(NODE_MATH_SINE);
    graph->connect(clampThetaNode->output("Result"), sinNode->input("Value1"));

    CombineXYZNode *xyVecNode = graph->create_node<CombineXYZNode>();
    xyVecNode->set_z(0.0f);
    graph->connect(sepNode->output("X"), xyVecNode->input("X"));
    graph->connect(sepNode->output("Y"), xyVecNode->input("Y"));

    VectorMathNode *normXYNode = graph->create_node<VectorMathNode>();
    normXYNode->set_math_type(NODE_VECTOR_MATH_NORMALIZE);
    graph->connect(xyVecNode->output("Vector"), normXYNode->input("Vector1"));

    VectorMathNode *scaleXYNode = graph->create_node<VectorMathNode>();
    scaleXYNode->set_math_type(NODE_VECTOR_MATH_SCALE);
    graph->connect(normXYNode->output("Vector"), scaleXYNode->input("Vector1"));
    graph->connect(sinNode->output("Value"), scaleXYNode->input("Scale"));

    SeparateXYZNode *scaledSepNode = graph->create_node<SeparateXYZNode>();
    graph->connect(scaleXYNode->output("Vector"), scaledSepNode->input("Vector"));
    sepNode = scaledSepNode;

    if (angleScale < 0.0f) {
      /* For negative angleScale, mask out directions where scaled theta < 0 */
      MathNode *gteZeroNode = graph->create_node<MathNode>();
      gteZeroNode->set_math_type(NODE_MATH_GREATER_THAN);
      gteZeroNode->set_value2(-1e-4f);
      graph->connect(scaledThetaOutput, gteZeroNode->input("Value1"));

      MathNode *maskedFacNode = graph->create_node<MathNode>();
      maskedFacNode->set_math_type(NODE_MATH_MULTIPLY);
      graph->connect(iesNode->output("Fac"), maskedFacNode->input("Value1"));
      graph->connect(gteZeroNode->output("Value"), maskedFacNode->input("Value2"));
      iesFacOutput = maskedFacNode->output("Value");
    }
  }

  /* Align USD Lux photometric coordinate frame with Cycles IES node (Cycles: X = Y_usd, Y = X_usd,
   * Z = Z_usd) */
  CombineXYZNode *finalVecNode = graph->create_node<CombineXYZNode>();
  graph->connect(sepNode->output("Y"), finalVecNode->input("X"));
  graph->connect(sepNode->output("X"), finalVecNode->input("Y"));
  graph->connect(outZ, finalVecNode->input("Z"));

  graph->connect(finalVecNode->output("Vector"), iesNode->input("Vector"));

  ShaderInput *const strengthInput = outputNode->input("Strength");
  if (strengthInput) {
    if (strengthInput->link) {
      ShaderOutput *const previousOutput = strengthInput->link;
      graph->disconnect(strengthInput);

      MathNode *mulNode = graph->create_node<MathNode>();
      mulNode->set_math_type(NODE_MATH_MULTIPLY);
      graph->connect(previousOutput, mulNode->input("Value1"));
      graph->connect(iesFacOutput, mulNode->input("Value2"));
      graph->connect(mulNode->output("Value"), strengthInput);
    }
    else {
      graph->connect(iesFacOutput, strengthInput);
    }
  }
}

static void BuildConeShapingNodes(ShaderGraph *graph,
                                  float coneAngleDeg,
                                  float coneSoftness,
                                  ShaderNode *outputNode)
{
  const float clampedHalfAngleDeg = clamp(coneAngleDeg, 0.001f, 180.0f);
  const float thetaCutoff = GfDegreesToRadians(clampedHalfAngleDeg);
  const float clampedSoftness = clamp(coneSoftness, 0.0f, 1.0f);
  const float thetaSmoothStart = (1.0f - clampedSoftness) * thetaCutoff;

  GeometryNode *geomNode = graph->create_node<GeometryNode>();

  /* Transform Incoming from world space to object (light) space */
  VectorTransformNode *xformNode = graph->create_node<VectorTransformNode>();
  xformNode->set_transform_type(NODE_VECTOR_TRANSFORM_TYPE_VECTOR);
  xformNode->set_convert_from(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_WORLD);
  xformNode->set_convert_to(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_OBJECT);
  graph->connect(geomNode->output("Incoming"), xformNode->input("Vector"));

  VectorMathNode *normNode = graph->create_node<VectorMathNode>();
  normNode->set_math_type(NODE_VECTOR_MATH_NORMALIZE);
  graph->connect(xformNode->output("Vector"), normNode->input("Vector1"));

  SeparateXYZNode *sepNode = graph->create_node<SeparateXYZNode>();
  graph->connect(normNode->output("Vector"), sepNode->input("Vector"));

  /* In local light space, emission axis is -Z. cos(theta) = -Z */
  MathNode *negZNode = graph->create_node<MathNode>();
  negZNode->set_math_type(NODE_MATH_MULTIPLY);
  negZNode->set_value2(-1.0f);
  graph->connect(sepNode->output("Z"), negZNode->input("Value1"));

  ClampNode *clampCosNode = graph->create_node<ClampNode>();
  clampCosNode->set_min(-1.0f);
  clampCosNode->set_max(1.0f);
  graph->connect(negZNode->output("Value"), clampCosNode->input("Value"));

  MathNode *acosNode = graph->create_node<MathNode>();
  acosNode->set_math_type(NODE_MATH_ARCCOSINE);
  graph->connect(clampCosNode->output("Result"), acosNode->input("Value1"));

  ShaderOutput *coneFacOutput = nullptr;

  if (clampedSoftness > 0.0f && thetaSmoothStart < thetaCutoff) {
    MapRangeNode *mapRangeNode = graph->create_node<MapRangeNode>();
    mapRangeNode->set_range_type(NODE_MAP_RANGE_SMOOTHSTEP);
    mapRangeNode->set_from_min(thetaSmoothStart);
    mapRangeNode->set_from_max(thetaCutoff);
    mapRangeNode->set_to_min(1.0f);
    mapRangeNode->set_to_max(0.0f);
    mapRangeNode->set_clamp(true);
    graph->connect(acosNode->output("Value"), mapRangeNode->input("Value"));
    coneFacOutput = mapRangeNode->output("Result");
  }
  else {
    MathNode *compNode = graph->create_node<MathNode>();
    compNode->set_math_type(NODE_MATH_GREATER_THAN);
    compNode->set_value1(thetaCutoff + 1e-5f);
    graph->connect(acosNode->output("Value"), compNode->input("Value2"));
    coneFacOutput = compNode->output("Value");
  }

  ShaderInput *const strengthInput = outputNode->input("Strength");
  if (strengthInput) {
    if (strengthInput->link) {
      ShaderOutput *const previousOutput = strengthInput->link;
      graph->disconnect(strengthInput);

      MathNode *mulNode = graph->create_node<MathNode>();
      mulNode->set_math_type(NODE_MATH_MULTIPLY);
      graph->connect(previousOutput, mulNode->input("Value1"));
      graph->connect(coneFacOutput, mulNode->input("Value2"));
      graph->connect(mulNode->output("Value"), strengthInput);
    }
    else {
      graph->connect(coneFacOutput, strengthInput);
    }
  }
}

static void BuildFocusShapingNodes(ShaderGraph *graph,
                                   float focusShaping,
                                   float3 focusTint,
                                   ShaderNode *outputNode)
{
  GeometryNode *geometryNode = graph->create_node<GeometryNode>();

  /* Transform Incoming from world space to object (light) space */
  VectorTransformNode *xformNode = graph->create_node<VectorTransformNode>();
  xformNode->set_transform_type(NODE_VECTOR_TRANSFORM_TYPE_VECTOR);
  xformNode->set_convert_from(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_WORLD);
  xformNode->set_convert_to(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_OBJECT);
  graph->connect(geometryNode->output("Incoming"), xformNode->input("Vector"));

  /* Normalize to ensure unit length regardless of object scale. */
  VectorMathNode *normNode = graph->create_node<VectorMathNode>();
  normNode->set_math_type(NODE_VECTOR_MATH_NORMALIZE);
  graph->connect(xformNode->output("Vector"), normNode->input("Vector1"));

  SeparateXYZNode *sepNode = graph->create_node<SeparateXYZNode>();
  graph->connect(normNode->output("Vector"), sepNode->input("Vector"));

  /* UsdLux defines focus with the absolute value of the dot product, so sphere and cylinder
   * lights also emit behind the light. */
  MathNode *absoluteNode = graph->create_node<MathNode>();
  absoluteNode->set_math_type(NODE_MATH_ABSOLUTE);
  graph->connect(sepNode->output("Z"), absoluteNode->input("Value1"));

  ClampNode *clampCosNode = graph->create_node<ClampNode>();
  clampCosNode->set_min(0.0f);
  clampCosNode->set_max(1.0f);
  graph->connect(absoluteNode->output("Value"), clampCosNode->input("Value"));

  MathNode *powerNode = graph->create_node<MathNode>();
  powerNode->set_math_type(NODE_MATH_POWER);
  powerNode->set_value2(focusShaping);
  graph->connect(clampCosNode->output("Result"), powerNode->input("Value1"));

  ClampNode *clampFacNode = graph->create_node<ClampNode>();
  clampFacNode->set_min(0.0f);
  clampFacNode->set_max(1.0f);
  graph->connect(powerNode->output("Value"), clampFacNode->input("Value"));

  MixNode *mixNode = graph->create_node<MixNode>();
  mixNode->set_mix_type(NODE_MIX_BLEND);
  mixNode->set_use_clamp(true);

  graph->connect(clampFacNode->output("Result"), mixNode->input("Fac"));

  /* focusColor = lerp(focusFactor, focusTint, [1, 1, 1])
  In MixNode: result = (1 - Fac) * Color1 + Fac * Color2 */
  mixNode->set_color1(focusTint);
  mixNode->set_color2(make_float3(1.0f, 1.0f, 1.0f));

  /* Inject focusColor before outputNode's Color input (multiply by existing color) */
  ShaderInput *const targetColorInput = outputNode->input("Color");
  if (targetColorInput) {
    if (targetColorInput->link) {
      ShaderOutput *const previousOutput = targetColorInput->link;
      graph->disconnect(targetColorInput);

      VectorMathNode *mulNode = graph->create_node<VectorMathNode>();
      mulNode->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
      graph->connect(previousOutput, mulNode->input("Vector1"));
      graph->connect(mixNode->output("Color"), mulNode->input("Vector2"));
      graph->connect(mulNode->output("Vector"), targetColorInput);
    }
    else {
      graph->connect(mixNode->output("Color"), targetColorInput);
    }
  }
}

/* Multiply the color of the emission or background by `color`. */
static void SpliceColorMultiply(ShaderGraph *graph, ShaderNode *outputNode, ShaderOutput *color)
{
  ShaderInput *const colorInput = outputNode->input("Color");
  if (ShaderOutput *const previous = colorInput->link) {
    graph->disconnect(colorInput);
    VectorMathNode *multiply = graph->create_node<VectorMathNode>();
    multiply->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
    graph->connect(previous, multiply->input("Vector1"));
    graph->connect(color, multiply->input("Vector2"));
    graph->connect(multiply->output("Vector"), colorInput);
  }
  else {
    /* An emission's color is 1 (the light color is in its strength), a dome's its strength. */
    const float3 value = outputNode->get_float3(colorInput->socket_type);
    if (value == one_float3()) {
      graph->connect(color, colorInput);
      return;
    }
    VectorMathNode *multiply = graph->create_node<VectorMathNode>();
    multiply->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
    multiply->set_vector2(value);
    graph->connect(color, multiply->input("Vector1"));
    graph->connect(multiply->output("Vector"), colorInput);
  }
}

/* Where the nodes of each light filter go: the light's emission or background node, or for a
 * filter linked to objects a stand-in emission node. Finish() multiplies the light by the stand-in's
 * color and the filter's constant part (linkFactor) for the objects in its link collection only:
 * 1 + linked * (factor - 1), `linked` from LightFilterLinkNode. */
class LightFilterTargets {
 public:
  LightFilterTargets(ShaderGraph *graph, ShaderNode *outputNode)
      : _graph(graph), _outputNode(outputNode)
  {
  }

  ShaderNode *operator()(const HdCyclesLightFilter &filter)
  {
    if (filter.linkBit < 0) {
      return _outputNode;
    }
    EmissionNode *&standIn = _standIns[&filter];
    if (!standIn) {
      standIn = _graph->create_node<EmissionNode>();
      standIn->set_color(one_float3());
    }
    return standIn;
  }

  void Finish(const std::vector<HdCyclesLightFilter> &filters)
  {
    for (const HdCyclesLightFilter &filter : filters) {
      if (filter.linkBit < 0) {
        continue;
      }
      const auto it = _standIns.find(&filter);
      ShaderInput *const color = it != _standIns.end() ? it->second->input("Color") : nullptr;
      ShaderOutput *factor = color ? color->link : nullptr;
      if (!factor && filter.linkFactor == one_float3()) {
        continue;
      }
      /* factor - 1 */
      VectorMathNode *minusOne = _graph->create_node<VectorMathNode>();
      minusOne->set_math_type(NODE_VECTOR_MATH_SUBTRACT);
      minusOne->set_vector2(one_float3());
      if (factor) {
        _graph->disconnect(color);
        VectorMathNode *constant = _graph->create_node<VectorMathNode>();
        constant->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
        constant->set_vector2(filter.linkFactor);
        _graph->connect(factor, constant->input("Vector1"));
        _graph->connect(constant->output("Vector"), minusOne->input("Vector1"));
      }
      else {
        minusOne->set_vector1(filter.linkFactor);
      }
      LightFilterLinkNode *linked = _graph->create_node<LightFilterLinkNode>();
      linked->set_bit(filter.linkBit);
      VectorMathNode *mix = _graph->create_node<VectorMathNode>();
      mix->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
      mix->set_vector3(one_float3());
      _graph->connect(linked->output("Value"), mix->input("Vector1"));
      _graph->connect(minusOne->output("Vector"), mix->input("Vector2"));
      SpliceColorMultiply(_graph, _outputNode, mix->output("Vector"));
    }
  }

 private:
  ShaderGraph *_graph;
  ShaderNode *_outputNode;
  std::map<const HdCyclesLightFilter *, EmissionNode *> _standIns;
};

/* Karma's gobo light filter: its map projected from the light (kma_light_projection with the
 * light's cone, or 45 degrees), inverted and scaled by its effect, multiplies the light color. Its
 * tint, intensity and exposure are in the light strength (ApplyLightFilterColor). `local`: the
 * point or direction to project in the light's space, else the shading point. */
static void BuildGoboNodes(ShaderGraph *graph,
                           const HdCyclesLightFilter &filter,
                           const float halfAngleDeg,
                           ShaderNode *outputNode,
                           ShaderOutput *local = nullptr)
{
  std::string filename = ResolvePackagedFile(FilterString(filter, _tokens->map));
#ifdef WITH_HOUDINI_IMAGES
  filename = HdCycles::ResolveHoudiniImage(filename);
#endif
  if (filename.empty()) {
    return;
  }
  /* A missing map would load as the magenta missing texture and tint the whole light. */
  if (filename.find("<UDIM>") != std::string::npos ||
      filename.find("<UVTILE>") != std::string::npos || !path_exists(filename))
  {
    MaterialWarning("Light filter " + filter.path.GetString() + ": gobo map " + filename +
                        " not found (UDIM maps are not supported), no gobo",
                    filter.path.GetString() + "\ngobo map");
    return;
  }
  const LightProjection projection = BuildLightProjectionNodes(
      graph,
      halfAngleDeg,
      FilterFloat(filter, _tokens->uscale),
      FilterFloat(filter, _tokens->vscale),
      FilterFloat(filter, _tokens->uoffset),
      FilterFloat(filter, _tokens->voffset),
      local);

  ImageTextureNode *texture = graph->create_node<ImageTextureNode>();
  texture->set_filename(ustring(filename));
  /* Karma reads images with associated alpha and in their color space (8-bit sRGB), like the
   * surface textures (material.cpp); image nodes start with scene linear. */
  texture->set_alpha_type(IMAGE_ALPHA_AUTO_SCENE_LINEAR);
  texture->set_colorspace(u_colorspace_auto);
  const TfToken wrap(FilterString(filter, _tokens->wrap));
  const bool decal = wrap != _tokens->repeat && wrap != _tokens->streak;
  texture->set_extension(wrap == _tokens->repeat ? EXTENSION_REPEAT :
                         wrap == _tokens->streak ? EXTENSION_EXTEND :
                                                   EXTENSION_CLIP);
  if (FilterFloat(filter, _tokens->blur) > 0.0f) {
    texture->set_interpolation(INTERPOLATION_CUBIC);
  }
  graph->connect(projection.uv, texture->input("Vector"));
  ShaderOutput *color = texture->output("Color");

  /* The border color outside a decal. */
  const float3 border = FilterColor(filter, _tokens->border);
  if (decal && border != zero_float3()) {
    SeparateXYZNode *uv = graph->create_node<SeparateXYZNode>();
    graph->connect(projection.uv, uv->input("Vector"));
    ShaderOutput *inside = nullptr;
    for (const char *name : {"X", "Y"}) {
      for (const NodeMathType type : {NODE_MATH_GREATER_THAN, NODE_MATH_LESS_THAN}) {
        MathNode *compare = graph->create_node<MathNode>();
        compare->set_math_type(type);
        compare->set_value2(type == NODE_MATH_GREATER_THAN ? 0.0f : 1.0f);
        graph->connect(uv->output(name), compare->input("Value1"));
        if (inside) {
          MathNode *both = graph->create_node<MathNode>();
          both->set_math_type(NODE_MATH_MULTIPLY);
          graph->connect(inside, both->input("Value1"));
          graph->connect(compare->output("Value"), both->input("Value2"));
          inside = both->output("Value");
        }
        else {
          inside = compare->output("Value");
        }
      }
    }
    MathNode *outside = graph->create_node<MathNode>();
    outside->set_math_type(NODE_MATH_SUBTRACT);
    outside->set_value1(1.0f);
    graph->connect(inside, outside->input("Value2"));
    VectorMathNode *withBorder = graph->create_node<VectorMathNode>();
    withBorder->set_math_type(NODE_VECTOR_MATH_MULTIPLY_ADD);
    withBorder->set_vector2(border);
    graph->connect(outside->output("Value"), withBorder->input("Vector1"));
    graph->connect(color, withBorder->input("Vector3"));
    color = withBorder->output("Vector");
  }

  if (FilterFloat(filter, _tokens->invert) != 0.0f) {
    VectorMathNode *invert = graph->create_node<VectorMathNode>();
    invert->set_math_type(NODE_VECTOR_MATH_SUBTRACT);
    invert->set_vector1(one_float3());
    graph->connect(color, invert->input("Vector2"));
    color = invert->output("Vector");
  }

  /* The effect scales the map (Karma: effect 0.5 halves the lit parts). */
  const float effect = FilterFloat(filter, _tokens->effect);
  if (effect != 1.0f) {
    VectorMathNode *scale = graph->create_node<VectorMathNode>();
    scale->set_math_type(NODE_VECTOR_MATH_SCALE);
    scale->set_scale(effect);
    graph->connect(color, scale->input("Vector1"));
    color = scale->output("Vector");
  }

  /* No light behind the light. */
  VectorMathNode *front = graph->create_node<VectorMathNode>();
  front->set_math_type(NODE_VECTOR_MATH_SCALE);
  graph->connect(color, front->input("Vector1"));
  graph->connect(projection.valid, front->input("Scale"));

  SpliceColorMultiply(graph, outputNode, front->output("Vector"));
}

/* Houdini's barndoors (usd_barndoor in usd_light.h), for Karma's barndoor light filter and the
 * light's own HoudiniLightBarnDoorAPI: `doors` are left, leftedge, right, rightedge, top, topedge,
 * bottom, bottomedge in fractions of the cone. Per axis, the angle of the direction to the shading
 * point around the light's Y (X) axis is fit from one cone edge to the other to 0..1, and each
 * door cuts from its side with a smoothstep over its edge. Multiplies the light color (by 1 minus
 * the product of the doors when inverted); false when there is nothing to cut. Matched against
 * Karma CPU (test/lightfilters_s38, notes/session39/a4_barndoor.md): left cuts the light's -X,
 * right +X, top +Y, bottom -Y (mirrored from usd_barndoor as read), the edge is a smoothstep
 * inward from the door, and an area light's doors are soft by its size. */
static bool BuildBarndoorNodes(ShaderGraph *graph,
                               const std::array<float, 8> &doors,
                               const bool invert,
                               const float coneAngleDeg,
                               ShaderNode *outputNode)
{
  const auto has = [&](const int i) { return doors[i] > 1e-5f || doors[i + 1] > 1e-5f; };
  if (!has(0) && !has(2) && !has(4) && !has(6) && !invert) {
    return false;
  }
  /* The direction from the sampled point of the light to the shading point (Karma: the cut of a
   * 0.2 wide rect light ramps over 0.2 on the floor, T6), in the light's object space with its
   * scale, like usd_barndoor's vtransform to "space:object". */
  GeometryNode *geometry = graph->create_node<GeometryNode>();
  VectorTransformNode *direction = graph->create_node<VectorTransformNode>();
  direction->set_transform_type(NODE_VECTOR_TRANSFORM_TYPE_VECTOR);
  direction->set_convert_from(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_WORLD);
  direction->set_convert_to(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_OBJECT);
  graph->connect(geometry->output("Incoming"), direction->input("Vector"));
  SeparateXYZNode *local = graph->create_node<SeparateXYZNode>();
  graph->connect(direction->output("Vector"), local->input("Vector"));
  const float cone = std::max(float(GfDegreesToRadians(coneAngleDeg)), 1e-4f);

  ShaderOutput *factor = nullptr;
  const auto multiply = [&](ShaderOutput *value) {
    if (factor) {
      MathNode *product = graph->create_node<MathNode>();
      product->set_math_type(NODE_MATH_MULTIPLY);
      graph->connect(factor, product->input("Value1"));
      graph->connect(value, product->input("Value2"));
      value = product->output("Value");
    }
    factor = value;
  };
  /* VEX smooth(door, door + edge, value): a step without an edge (MapRange needs a range). */
  const auto smooth = [&](ShaderOutput *value, const float door, const float edge) {
    if (edge > 0.0f) {
      MapRangeNode *step = graph->create_node<MapRangeNode>();
      step->set_range_type(NODE_MAP_RANGE_SMOOTHSTEP);
      step->set_from_min(door);
      step->set_from_max(door + edge);
      step->set_to_min(0.0f);
      step->set_to_max(1.0f);
      graph->connect(value, step->input("Value"));
      multiply(step->output("Result"));
    }
    else {
      MathNode *step = graph->create_node<MathNode>();
      step->set_math_type(NODE_MATH_GREATER_THAN);
      step->set_value2(door);
      graph->connect(value, step->input("Value1"));
      multiply(step->output("Value"));
    }
  };
  /* nval = fit(|atan2(z, x)|, pi/2 - cone, pi/2 + cone, 0, 1) is 0 at the cone's +X edge: right
   * cuts from nval 0 and left from nval 1; on Y top from 0 and bottom from 1 (Karma T1-T6). */
  const std::tuple<const char *, int, int> axes[] = {{"X", 2, 0}, {"Y", 4, 6}};
  for (const auto &[axis, low, high] : axes) {
    if (!has(low) && !has(high)) {
      continue;
    }
    MathNode *angle = graph->create_node<MathNode>();
    angle->set_math_type(NODE_MATH_ARCTAN2);
    graph->connect(local->output("Z"), angle->input("Value1"));
    graph->connect(local->output(axis), angle->input("Value2"));
    MathNode *absolute = graph->create_node<MathNode>();
    absolute->set_math_type(NODE_MATH_ABSOLUTE);
    graph->connect(angle->output("Value"), absolute->input("Value1"));
    MapRangeNode *nval = graph->create_node<MapRangeNode>();
    nval->set_range_type(NODE_MAP_RANGE_LINEAR);
    nval->set_from_min(M_PI_2_F - cone);
    nval->set_from_max(M_PI_2_F + cone);
    nval->set_to_min(0.0f);
    nval->set_to_max(1.0f);
    nval->set_clamp(true);
    graph->connect(absolute->output("Value"), nval->input("Value"));
    if (has(low)) {
      smooth(nval->output("Result"), doors[low], doors[low + 1]);
    }
    if (has(high)) {
      MathNode *reverse = graph->create_node<MathNode>();
      reverse->set_math_type(NODE_MATH_SUBTRACT);
      reverse->set_value1(1.0f);
      graph->connect(nval->output("Result"), reverse->input("Value2"));
      smooth(reverse->output("Value"), doors[high], doors[high + 1]);
    }
  }
  /* Inverted without doors: 1 - 1, a black light, as in usd_barndoor. */
  if (invert) {
    MathNode *inverted = graph->create_node<MathNode>();
    inverted->set_math_type(NODE_MATH_SUBTRACT);
    inverted->set_value1(1.0f);
    inverted->set_value2(1.0f);
    if (factor) {
      graph->connect(factor, inverted->input("Value2"));
    }
    factor = inverted->output("Value");
  }
  SpliceColorMultiply(graph, outputNode, factor);
  return true;
}

/* Karma's blocker light filter: the light of the shading points inside its shape, centered in its
 * space, is multiplied by its tint, intensity and exposure; with Invert, of the points outside. The
 * shape is a sphere, a capsule along Y or a box with rounded corners, the falloff softens its edge.
 * Karma blocks at the shading point, not along the light's rays: the floor under a blocker stays
 * lit while a sphere inside it darkens (test/lightfilters_s38 B0).
 * The falloff is a smoothstep centered on the surface and the capsule's height is between the
 * centers of its caps, as in Karma (lightfilters_s38 B1, B3). The shading point is the Ray Origin
 * of the light shader, so it also works on dome and distant lights (as in Karma, lfilt_s59).
 * shortcut: the rounded corner as a radius is a guess; calibrate with a box of a larger corner. */
static void BuildBlockerNodes(ShaderGraph *graph,
                              const HdCyclesLightFilter &filter,
                              ShaderNode *outputNode)
{
  const float3 inside = FilterColor(filter, _tokens->tint) *
                        FilterFloat(filter, _tokens->intensity) *
                        exp2f(FilterFloat(filter, _tokens->exposure));
  if (inside == one_float3()) {
    return;
  }
  GeometryNode *geometry = graph->create_node<GeometryNode>();

  /* The shading point in the blocker's space (GfMatrix4d transforms row vectors). */
  const GfMatrix4d toSpace = filter.space.GetInverse();
  CombineXYZNode *point = graph->create_node<CombineXYZNode>();
  ShaderOutput *coordinates[3];
  for (int j = 0; j < 3; ++j) {
    VectorMathNode *dot = graph->create_node<VectorMathNode>();
    dot->set_math_type(NODE_VECTOR_MATH_DOT_PRODUCT);
    dot->set_vector2(make_float3(toSpace[0][j], toSpace[1][j], toSpace[2][j]));
    graph->connect(geometry->output("Ray Origin"), dot->input("Vector1"));
    MathNode *add = graph->create_node<MathNode>();
    add->set_math_type(NODE_MATH_ADD);
    add->set_value2(float(toSpace[3][j]));
    graph->connect(dot->output("Value"), add->input("Value1"));
    coordinates[j] = add->output("Value");
    graph->connect(coordinates[j], point->input(j == 0 ? "X" : j == 1 ? "Y" : "Z"));
  }
  /* Math of a and b, or of a and the constant c when b is null. */
  const auto math = [&](const NodeMathType type, ShaderOutput *a, ShaderOutput *b, const float c) {
    MathNode *node = graph->create_node<MathNode>();
    node->set_math_type(type);
    node->set_value2(c);
    graph->connect(a, node->input("Value1"));
    if (b) {
      graph->connect(b, node->input("Value2"));
    }
    return node->output("Value");
  };
  const auto vectorMath = [&](const NodeVectorMathType type, ShaderOutput *a, const float3 b) {
    VectorMathNode *node = graph->create_node<VectorMathNode>();
    node->set_math_type(type);
    node->set_vector2(b);
    graph->connect(a, node->input("Vector1"));
    return node;
  };

  /* The signed distance to the surface of the shape, negative inside. */
  ShaderOutput *distance;
  const std::string shape = FilterString(filter, _tokens->shape);
  if (shape == "box") {
    const float3 half = 0.5f * max(make_float3(FilterFloat(filter, _tokens->width),
                                               FilterFloat(filter, _tokens->height),
                                               FilterFloat(filter, _tokens->depth)),
                                   zero_float3());
    const float corner = clamp(FilterFloat(filter, _tokens->roundedcorner), 0.0f, reduce_min(half));
    ShaderOutput *absolute =
        vectorMath(NODE_VECTOR_MATH_ABSOLUTE, point->output("Vector"), zero_float3())
            ->output("Vector");
    ShaderOutput *q = vectorMath(NODE_VECTOR_MATH_SUBTRACT, absolute, half - make_float3(corner))
                          ->output("Vector");
    ShaderOutput *beyond = vectorMath(NODE_VECTOR_MATH_MAXIMUM, q, zero_float3())->output("Vector");
    ShaderOutput *outside =
        vectorMath(NODE_VECTOR_MATH_LENGTH, beyond, zero_float3())->output("Value");
    SeparateXYZNode *qs = graph->create_node<SeparateXYZNode>();
    graph->connect(q, qs->input("Vector"));
    ShaderOutput *largest = math(NODE_MATH_MAXIMUM,
                                 math(NODE_MATH_MAXIMUM, qs->output("X"), qs->output("Y"), 0.0f),
                                 qs->output("Z"),
                                 0.0f);
    ShaderOutput *within = math(NODE_MATH_MINIMUM, largest, nullptr, 0.0f);
    distance = math(
        NODE_MATH_SUBTRACT, math(NODE_MATH_ADD, outside, within, 0.0f), nullptr, corner);
  }
  else {
    ShaderOutput *offset = point->output("Vector");
    if (shape == "capsule") {
      /* From the nearest point of its axis segment. */
      const float half = 0.5f * std::max(FilterFloat(filter, _tokens->height), 0.0f);
      ClampNode *axis = graph->create_node<ClampNode>();
      axis->set_min(-half);
      axis->set_max(half);
      graph->connect(coordinates[1], axis->input("Value"));
      CombineXYZNode *nearest = graph->create_node<CombineXYZNode>();
      graph->connect(axis->output("Result"), nearest->input("Y"));
      VectorMathNode *subtract = vectorMath(NODE_VECTOR_MATH_SUBTRACT, offset, zero_float3());
      graph->connect(nearest->output("Vector"), subtract->input("Vector2"));
      offset = subtract->output("Vector");
    }
    ShaderOutput *length = vectorMath(NODE_VECTOR_MATH_LENGTH, offset, zero_float3())
                               ->output("Value");
    distance = math(NODE_MATH_SUBTRACT, length, nullptr, FilterFloat(filter, _tokens->radius));
  }

  /* The weight of the blocker: 1 inside (outside when inverted), 0 beyond its falloff. */
  const bool invert = FilterFloat(filter, _tokens->invert) != 0.0f;
  const float falloff = FilterFloat(filter, _tokens->falloff);
  ShaderOutput *weight;
  if (falloff > 0.0f) {
    MapRangeNode *ramp = graph->create_node<MapRangeNode>();
    ramp->set_range_type(NODE_MAP_RANGE_SMOOTHSTEP);
    ramp->set_from_min(-0.5f * falloff);
    ramp->set_from_max(0.5f * falloff);
    ramp->set_to_min(invert ? 0.0f : 1.0f);
    ramp->set_to_max(invert ? 1.0f : 0.0f);
    graph->connect(distance, ramp->input("Value"));
    weight = ramp->output("Result");
  }
  else {
    weight = math(invert ? NODE_MATH_GREATER_THAN : NODE_MATH_LESS_THAN, distance, nullptr, 0.0f);
  }
  /* 1 + weight * (inside - 1). */
  VectorMathNode *factor = vectorMath(NODE_VECTOR_MATH_MULTIPLY_ADD, weight, inside - one_float3());
  factor->set_vector3(one_float3());
  SpliceColorMultiply(graph, outputNode, factor->output("Vector"));
}

void BuildCylinderLightFilterNodes(ShaderGraph *graph,
                                   const std::vector<HdCyclesLightFilter> &filters,
                                   ShaderNode *emissionNode)
{
  LightFilterTargets target(graph, emissionNode);
  for (const HdCyclesLightFilter &filter : filters) {
    ShaderNode *const emission = target(filter);
    if (filter.id == _tokens->gobo) {
      /* From the sampled point of the tube, so the gobo softens over its length (Karma,
       * test/lfilt_s59 CG, CGl; a short tube is sharp, CGp): Incoming x Ray Length in the
       * light's space. */
      GeometryNode *geometry = graph->create_node<GeometryNode>();
      LightPathNode *lightPath = graph->create_node<LightPathNode>();
      VectorMathNode *offset = graph->create_node<VectorMathNode>();
      offset->set_math_type(NODE_VECTOR_MATH_SCALE);
      graph->connect(geometry->output("Incoming"), offset->input("Vector1"));
      graph->connect(lightPath->output("Ray Length"), offset->input("Scale"));
      VectorTransformNode *local = graph->create_node<VectorTransformNode>();
      local->set_transform_type(NODE_VECTOR_TRANSFORM_TYPE_VECTOR);
      local->set_convert_from(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_WORLD);
      local->set_convert_to(NODE_VECTOR_TRANSFORM_CONVERT_SPACE_OBJECT);
      graph->connect(offset->output("Vector"), local->input("Vector"));
      /* The field of a dome light's gobo (CGp: a quarter of the 45 degree area). */
      BuildGoboNodes(
          graph, filter, GfRadiansToDegrees(atanf(0.5f)), emission, local->output("Vector"));
    }
    else if (filter.id == _tokens->barndoor) {
      static const char *const sides[] = {"left", "right", "top", "bottom"};
      std::array<float, 8> doors;
      for (int i = 0; i < 4; ++i) {
        doors[2 * i] = FilterFloat(filter, TfToken(sides[i]));
        doors[2 * i + 1] = FilterFloat(filter, TfToken(std::string(sides[i]) + "edge"));
      }
      const bool invert = FilterFloat(filter, _tokens->invert) != 0.0f;
      BuildBarndoorNodes(graph, doors, invert, 90.0f, emission);
    }
    else if (filter.id == _tokens->blocker) {
      BuildBlockerNodes(graph, filter, emission);
    }
  }
  target.Finish(filters);
}

/* Karma's attenuation light filter (kma_lfilter_attenuation in usd_light.h): the light times
 * dist^2, which undoes the physical falloff, times f(dist), dist being the distance from the
 * point on the light to the lit point (Ray Length in a light shader). half: atten / (dist +
 * atten); quadratic: 1 / (poly0 + poly1 dist + poly2 dist^2); ramp: the ramp at dist from Ramp
 * Near to Ramp Far (SampleRamp); none: 1. decay keeps the physical falloff and fades the light
 * in smoothly over Near Falloff after Near and out over Far Falloff before Far. physical, and
 * ramp with Ramp Near not below Ramp Far, leave the light as it is. */
static void BuildAttenuationNodes(ShaderGraph *graph,
                                  const HdCyclesLightFilter &filter,
                                  ShaderNode *outputNode)
{
  const std::string style = FilterString(filter, _tokens->style);
  const float rampNear = FilterFloat(filter, _tokens->rampnear);
  const float rampFar = FilterFloat(filter, _tokens->rampfar);
  if (style != "none" && style != "half" && style != "quadratic" && style != "decay" &&
      !(style == "ramp" && rampNear < rampFar))
  {
    return;
  }
  LightPathNode *lightPath = graph->create_node<LightPathNode>();
  ShaderOutput *dist = lightPath->output("Ray Length");
  /* Math of a and b, or of a and the constant c when b is null. */
  const auto math = [&](const NodeMathType type, ShaderOutput *a, ShaderOutput *b, const float c) {
    MathNode *node = graph->create_node<MathNode>();
    node->set_math_type(type);
    node->set_value2(c);
    graph->connect(a, node->input("Value1"));
    if (b) {
      graph->connect(b, node->input("Value2"));
    }
    return node->output("Value");
  };

  if (style == "decay") {
    /* Smoothstep from `from` to `to`, rising or falling. shortcut: a falloff of 0 steps 1e-6
     * past the edge (Map Range gives 0 for an empty range). */
    const auto fade = [&](const float from, const float to, const bool rise) {
      MapRangeNode *ramp = graph->create_node<MapRangeNode>();
      ramp->set_range_type(NODE_MAP_RANGE_SMOOTHSTEP);
      ramp->set_from_min(from);
      ramp->set_from_max(to);
      ramp->set_to_min(rise ? 0.0f : 1.0f);
      ramp->set_to_max(rise ? 1.0f : 0.0f);
      graph->connect(dist, ramp->input("Value"));
      return ramp->output("Result");
    };
    const float nearEdge = FilterFloat(filter, _tokens->nearEdge);
    const float farEdge = FilterFloat(filter, _tokens->farEdge);
    const float nearFalloff = std::max(FilterFloat(filter, _tokens->nearfalloff), 1e-6f);
    const float farFalloff = std::max(FilterFloat(filter, _tokens->farfalloff), 1e-6f);
    SpliceColorMultiply(graph,
                        outputNode,
                        math(NODE_MATH_MULTIPLY,
                             fade(nearEdge, nearEdge + nearFalloff, true),
                             fade(farEdge - farFalloff, farEdge, false),
                             0.0f));
    return;
  }

  ShaderOutput *scale = math(NODE_MATH_MULTIPLY, dist, dist, 0.0f);
  if (style == "half") {
    const float atten = FilterFloat(filter, _tokens->atten);
    scale = math(NODE_MATH_DIVIDE,
                 math(NODE_MATH_MULTIPLY, scale, nullptr, atten),
                 math(NODE_MATH_ADD, dist, nullptr, atten),
                 0.0f);
  }
  else if (style == "quadratic") {
    ShaderOutput *linear = math(
        NODE_MATH_ADD,
        math(NODE_MATH_MULTIPLY, dist, nullptr, FilterFloat(filter, _tokens->poly2)),
        nullptr,
        FilterFloat(filter, _tokens->poly1));
    ShaderOutput *polynomial = math(NODE_MATH_ADD,
                                    math(NODE_MATH_MULTIPLY, linear, dist, 0.0f),
                                    nullptr,
                                    FilterFloat(filter, _tokens->poly0));
    scale = math(NODE_MATH_DIVIDE, scale, polynomial, 0.0f);
  }
  else if (style == "ramp") {
    const auto param = [&](const TfToken &name, const auto &fallback) {
      using Array = std::decay_t<decltype(fallback)>;
      const VtValue value = VtValue::Cast<Array>(filter.params.at(name));
      return value.IsHolding<Array>() ? value.UncheckedGet<Array>() : fallback;
    };
    const VtFloatArray keys = param(_tokens->ramp_keys, VtFloatArray());
    std::vector<float> values;
    for (const GfVec3f &value : param(_tokens->ramp_values, VtVec3fArray())) {
      values.insert(values.end(), {value[0], value[1], value[2]});
    }
    std::vector<std::string> bases;
    for (const TfToken &basis : param(_tokens->ramp_basis, VtTokenArray())) {
      bases.push_back(basis.GetString());
    }
    const std::vector<float> table = SampleRamp(
        std::vector<float>(keys.begin(), keys.end()), values, 3, bases);
    array<packed_float3> colors(table.size() / 3);
    array<float> alphas(colors.size());
    for (size_t i = 0; i < colors.size(); ++i) {
      colors[i] = make_float3(table[3 * i], table[3 * i + 1], table[3 * i + 2]);
      alphas[i] = 1.0f;
    }
    MapRangeNode *key = graph->create_node<MapRangeNode>();
    key->set_from_min(rampNear);
    key->set_from_max(rampFar);
    key->set_clamp(true);
    graph->connect(dist, key->input("Value"));
    RGBRampNode *ramp = graph->create_node<RGBRampNode>();
    ramp->set_ramp(colors);
    ramp->set_ramp_alpha(alphas);
    ramp->set_interpolate(true);
    graph->connect(key->output("Result"), ramp->input("Fac"));
    VectorMathNode *multiply = graph->create_node<VectorMathNode>();
    multiply->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
    graph->connect(ramp->output("Color"), multiply->input("Vector1"));
    graph->connect(scale, multiply->input("Vector2"));
    scale = multiply->output("Vector");
  }
  SpliceColorMultiply(graph, outputNode, scale);
}

void HdCyclesLight::PopulateShaderGraph(const HdContainerDataSourceHandle &lightContainer,
                                        HdRenderParam *renderParam)
{
  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
  ShaderNode *outputNode = nullptr;

  if (_lightType == HdPrimTypeTokens->domeLight) {
    BackgroundNode *bgNode = graph->create_node<BackgroundNode>();
    // Bake strength into shader graph, since only the shader is used for background lights
    if (_sky.dome || _sky.atmosphere) {
      graph->connect(SkyColor(graph.get(), static_cast<HdCyclesSession *>(renderParam)),
                     bgNode->input("Color"));
    }
    else {
      bgNode->set_color(_domeStrength);
    }

    graph->connect(bgNode->output("Background"), graph->output()->input("Surface"));

    outputNode = bgNode;
  }
  else {
    EmissionNode *emissionNode = graph->create_node<EmissionNode>();
    emissionNode->set_color(one_float3());
    emissionNode->set_strength(1.0f);

    graph->connect(emissionNode->output("Emission"), graph->output()->input("Surface"));

    if (lightContainer) {
      if (auto ds = HdStringDataSource::Cast(lightContainer->Get(_tokens->falloff))) {
        const std::string strVal = ds->GetTypedValue(0.0f);
        if (strVal == "Constant" || strVal == "Linear" || strVal == "Quadratic") {
          LightFalloffNode *lfoNode = graph->create_node<LightFalloffNode>();
          lfoNode->set_strength(1.0f);
          graph->connect(lfoNode->output(strVal.c_str()), emissionNode->input("Strength"));
        }
      }
    }

    outputNode = emissionNode;
  }

  bool hasSpatialVarying = _sky.dome || _sky.atmosphere;
  bool hasColorTemperature = false;

  if (lightContainer) {
    /* Not on a Karma sky (ReadSky warns), and with light filters it is in the strength (Sync). */
    const bool enableColorTemperature = !_sky.dome && !_sky.atmosphere && _filters.empty() &&
                                        GetTypedValue<bool>(lightContainer,
                                                            HdLightTokens->enableColorTemperature,
                                                            false);

    if (enableColorTemperature) {
      if (auto ds = HdFloatDataSource::Cast(lightContainer->Get(HdLightTokens->colorTemperature)))
      {
        BlackbodyNode *blackbodyNode = graph->create_node<BlackbodyNode>();
        blackbodyNode->set_temperature(ds->GetTypedValue(0.0f));

        if (_lightType == HdPrimTypeTokens->domeLight) {
          VectorMathNode *mathNode = graph->create_node<VectorMathNode>();
          mathNode->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
          mathNode->set_vector2(_domeStrength);

          graph->connect(blackbodyNode->output("Color"), mathNode->input("Vector1"));
          graph->connect(mathNode->output("Vector"), outputNode->input("Color"));
        }
        else {
          graph->connect(blackbodyNode->output("Color"), outputNode->input("Color"));
        }

        hasColorTemperature = true;
      }
    }

    if (auto ds = HdAssetPathDataSource::Cast(lightContainer->Get(HdLightTokens->shapingIesFile)))
    {
      const SdfAssetPath assetPath = ds->GetTypedValue(0.0f);
      std::string filename = assetPath.GetResolvedPath();
      if (filename.empty()) {
        filename = assetPath.GetAssetPath();
      }
      filename = ResolvePackagedFile(filename);

      if (!filename.empty()) {
        IESLightNode *iesNode = graph->create_node<IESLightNode>();
        iesNode->set_filename(ustring(filename));

        bool iesNormalize = false;
        if (auto ds = GetTypedDataSource<bool>(lightContainer, HdLightTokens->shapingIesNormalize))
        {
          iesNormalize = ds->GetTypedValue(false);
        }

        float iesStrength = 1.0f;
        bool didNormalize = false;

        /* USDLux requires the intensity of IES lights to be normalized
         * We calculate an iesStrength factor to use to normalize the IES light intensity
         * (total_power) 1 (normalized intensity) = 4pi (surface area of a normalized sphere) /
         * iesStrength */
        if (iesNormalize) {
          string content;
          if (path_read_text(filename, content)) {
            IESFile ies;
            if (ies.load(content)) {
              const float total_power = ies.integrate();
              if (total_power > 0.0f) {
                iesStrength = (4.0f * M_PI_F) / total_power;
                didNormalize = true;
              }
            }
          }
        }

        /* When normalization not requested or failed, invert Cycles' internal factor to use raw
         * photometric candelas */
        if (!didNormalize) {
          iesStrength = 1.0f / 0.0706650768394f;
        }

        iesNode->set_strength(iesStrength);

        float angleScale = 0.0f;
        if (auto ds = GetTypedDataSource<float>(lightContainer,
                                                HdLightTokens->shapingIesAngleScale))
        {
          angleScale = ds->GetTypedValue(0.0f);
        }

        BuildIESNodes(graph.get(), iesNode, angleScale, outputNode);

        hasSpatialVarying = true;
      }
    }

    const float coneAngle = GetTypedValue<float>(
        lightContainer, HdLightTokens->shapingConeAngle, 90.0f);

    if (auto ds = HdAssetPathDataSource::Cast(lightContainer->Get(HdLightTokens->textureFile))) {
      const SdfAssetPath assetPath = ds->GetTypedValue(0.0f);
      std::string filename = assetPath.GetResolvedPath();
      if (filename.empty()) {
        filename = assetPath.GetAssetPath();
      }
      filename = ResolvePackagedFile(filename);
#ifdef WITH_HOUDINI_IMAGES
      filename = HdCycles::ResolveHoudiniImage(filename);
#endif

      if (!filename.empty()) {
        ImageSlotTextureNode *textureNode = nullptr;
        if (_lightType == HdPrimTypeTokens->domeLight) {
          Transform tfm = _object->get_tfm();
          transform_set_column(&tfm, 3, zero_float3());  // Remove translation
          /* For DomeLight_1, UsdImaging resolves poleAxis ("scene", "Y", "Z") and the stage's
           * upAxis into a GfMatrix4d under HdLightTokens->domeOffset (+90 deg x rotation when
           * Z-up) */
          if (auto offsetDs = HdMatrixDataSource::Cast(
                  lightContainer->Get(HdLightTokens->domeOffset)))
          {
            const GfMatrix4d domeOffset = offsetDs->GetTypedValue(0.0f);

            tfm = tfm * convert_transform(domeOffset);
          }

          /* Rotate from Blender's Z-up to USD's default Y-up (cancels with domeOffset when Z-up)
           */
          tfm = tfm * transform_rotate(-M_PI_2_F, make_float3(1.0f, 0.0f, 0.0f));

          /* We then spin around Blender's Z-up to align with USDLux */
          tfm = tfm * transform_rotate(-M_PI_2_F, make_float3(0.0f, 0.0f, 1.0f));
          /* The Cycles tab's Rotation, around the texture's pole (the light's +Y). */
          tfm = tfm * transform_rotate(_worldRotation, make_float3(0.0f, 0.0f, 1.0f));

          TextureCoordinateNode *coordNode = graph->create_node<TextureCoordinateNode>();
          coordNode->set_ob_tfm(tfm);
          coordNode->set_use_transform(true);

          textureNode = graph->create_node<EnvironmentTextureNode>();
          static_cast<EnvironmentTextureNode *>(textureNode)->set_filename(ustring(filename));
          /* In the file's color space (its colorSpace metadata, else 8-bit sRGB), as in Karma;
           * image nodes start with scene linear. */
          static_cast<EnvironmentTextureNode *>(textureNode)
              ->set_colorspace(UsdImageColorSpace(_textureColorSpace));

          graph->connect(coordNode->output("Object"), textureNode->input("Vector"));

          hasSpatialVarying = true;
        }
        else {
          GeometryNode *coordNode = graph->create_node<GeometryNode>();

          MappingNode *mappingNode = graph->create_node<MappingNode>();

          /* in Blender, UV coordinates are different between lights and surfaces, while USD
           * assumes they are the same. We flip on the x for emissive area lights with textures to
           * treat it as a surface.
           */
          mappingNode->set_scale(make_float3(-1.0f, 1.0f, 1.0f));

          graph->connect(coordNode->output("Parametric"), mappingNode->input("Vector"));

          textureNode = graph->create_node<ImageTextureNode>();
          static_cast<ImageTextureNode *>(textureNode)->set_filename(ustring(filename));
          static_cast<ImageTextureNode *>(textureNode)
              ->set_colorspace(UsdImageColorSpace(_textureColorSpace));
          graph->connect(mappingNode->output("Vector"), textureNode->input("Vector"));
        }

        if (hasColorTemperature) {
          VectorMathNode *mathNode = graph->create_node<VectorMathNode>();
          mathNode->set_math_type(NODE_VECTOR_MATH_MULTIPLY);

          graph->connect(textureNode->output("Color"), mathNode->input("Vector1"));
          ShaderInput *const outputNodeInput = outputNode->input("Color");
          graph->connect(outputNodeInput->link, mathNode->input("Vector2"));
          graph->disconnect(outputNodeInput);
          graph->connect(mathNode->output("Vector"), outputNodeInput);
        }
        else if (_lightType == HdPrimTypeTokens->domeLight) {
          VectorMathNode *mathNode = graph->create_node<VectorMathNode>();
          mathNode->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
          mathNode->set_vector2(_domeStrength);

          graph->connect(textureNode->output("Color"), mathNode->input("Vector1"));
          graph->connect(mathNode->output("Vector"), outputNode->input("Color"));
        }
        else {
          graph->connect(textureNode->output("Color"), outputNode->input("Color"));
        }
      }
    }

    LightFilterTargets target(graph.get(), outputNode);
    /* Gobos project from the cone angle, or 45 degrees for none. Distant lights take barndoors
     * only: a door cuts the part of the sun's disc beyond it (Karma: left .5 halves the light). */
    if (_lightType != HdPrimTypeTokens->domeLight) {
      for (const HdCyclesLightFilter &filter : _filters) {
        if (filter.id == _tokens->gobo && _lightType != HdPrimTypeTokens->distantLight) {
          BuildGoboNodes(
              graph.get(), filter, coneAngle < 90.0f ? coneAngle : 45.0f, target(filter));
          hasSpatialVarying = true;
        }
      }
      /* Barndoors: the light's own (HoudiniLightBarnDoorAPI), then each barndoor filter. */
      const auto barndoor = [&](const auto &value, const bool invert, ShaderNode *node) {
        static const char *const sides[] = {"left", "right", "top", "bottom"};
        std::array<float, 8> doors;
        for (int i = 0; i < 4; ++i) {
          doors[2 * i] = value(std::string(sides[i]));
          doors[2 * i + 1] = value(std::string(sides[i]) + "edge");
        }
        /* No hasSpatialVarying: the nodes read the light's transform when rendering. */
        BuildBarndoorNodes(graph.get(), doors, invert, coneAngle, node);
      };
      /* shortcut: assumes Houdini's barn door API adapter gives barndoor<side> as light
       * parameters, unverified; check with a Light LOP's barn doors (lightfilters_s38 T8). */
      barndoor(
          [&](const std::string &name) {
            return GetTypedValue<float>(lightContainer, TfToken("barndoor" + name), 0.0f);
          },
          false,
          outputNode);
      for (const HdCyclesLightFilter &filter : _filters) {
        if (filter.id == _tokens->barndoor) {
          barndoor([&](const std::string &name) { return FilterFloat(filter, TfToken(name)); },
                   FilterFloat(filter, _tokens->invert) != 0.0f,
                   target(filter));
        }
        /* No hasSpatialVarying either: only the distance to the light. */
        if (filter.id == _tokens->attenuation) {
          BuildAttenuationNodes(graph.get(), filter, target(filter));
        }
      }
    }
    /* A dome light's gobo projects the direction from the light, in the light's space, like the
     * shading point of other lights: seen toward the light's +Z (Karma, test/lfilt_s59 VP). */
    if (_lightType == HdPrimTypeTokens->domeLight) {
      for (const HdCyclesLightFilter &filter : _filters) {
        if (filter.id != _tokens->gobo) {
          continue;
        }
        const Transform rotation = DomeRotation(_object, 0.0f);
        GeometryNode *geometry = graph->create_node<GeometryNode>();
        CombineXYZNode *local = graph->create_node<CombineXYZNode>();
        for (int i = 0; i < 3; ++i) {
          VectorMathNode *dot = graph->create_node<VectorMathNode>();
          dot->set_math_type(NODE_VECTOR_MATH_DOT_PRODUCT);
          dot->set_vector2(transform_get_column(&rotation, i));
          graph->connect(geometry->output("Incoming"), dot->input("Vector1"));
          graph->connect(dot->output("Value"), local->input(i == 0 ? "X" : i == 1 ? "Y" : "Z"));
        }
        /* Karma's field is narrower than for other lights without a cone: the map spans a
         * tangent of +-0.5 (VP: measured +-0.49 at its edges). */
        BuildGoboNodes(graph.get(),
                       filter,
                       GfRadiansToDegrees(atanf(0.5f)),
                       target(filter),
                       local->output("Vector"));
        hasSpatialVarying = true;
      }
    }
    /* No hasSpatialVarying: the blocker's transform is in the nodes, the light's is not. */
    for (const HdCyclesLightFilter &filter : _filters) {
      if (filter.id == _tokens->blocker) {
        BuildBlockerNodes(graph.get(), filter, target(filter));
      }
    }

#ifdef WITH_HYDRA_MATERIALX
    /* Connected tints and intensities of the light filters: MaterialX nodes of the filter's
     * network (noise, kma_light_projection, ...) that multiply the light color. */
    for (const HdCyclesLightFilter &filter : _filters) {
      std::shared_ptr<MaterialXLinkCache> cache;
      for (const auto &[name, link] : filter.links) {
        if (name != _tokens->tint && name != _tokens->intensity) {
          continue;
        }
        VectorMathNode *value = graph->create_node<VectorMathNode>();
        value->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
        value->set_vector1(one_float3());
        value->set_vector2(one_float3());
        if (LinkMaterialXNode(graph.get(),
                              filter.path,
                              HdMaterialNetworkSchema(filter.network),
                              filter.primDs,
                              link.first,
                              link.second,
                              value->input("Vector1"),
                              cache,
                              _lightType == HdPrimTypeTokens->domeLight ||
                                      _lightType == HdPrimTypeTokens->distantLight ?
                                  -1.0f :
                                  coneAngle))
        {
          SpliceColorMultiply(graph.get(), target(filter), value->output("Vector"));
          hasSpatialVarying = true;
        }
        else {
          MaterialWarning("Light filter " + filter.path.GetString() + ": the " +
                              name.GetString() +
                              " connection could not be translated, it is ignored",
                          filter.path.GetString() + "\nlink " + name.GetString());
        }
      }
    }
#endif
    target.Finish(_filters);

    /* The image textures of the filters' networks: UDIM tiles, .rat, op: and USDZ files. */
    HdCyclesMaterial::SetUdimTiles(graph.get());

    if (auto ds = GetTypedDataSource<float>(lightContainer, HdLightTokens->shapingFocus)) {
      const float focusShaping = ds->GetTypedValue(0.0f);

      if (focusShaping > 0.0f && _lightType != HdPrimTypeTokens->domeLight) {
        /* Fetch shaping:focusTint (default is black) */
        float3 focusTint = zero_float3();
        if (auto tintDs = GetTypedDataSource<GfVec3f>(lightContainer,
                                                      HdLightTokens->shapingFocusTint))
        {
          const GfVec3f tint = tintDs->GetTypedValue(0.0f);
          focusTint = make_float3(tint[0], tint[1], tint[2]);
        }

        BuildFocusShapingNodes(graph.get(), focusShaping, focusTint, outputNode);

        hasSpatialVarying = true;
      }
    }

    const float coneSoftness = clamp(
        GetTypedValue<float>(lightContainer, HdLightTokens->shapingConeSoftness, 0.0f),
        0.0f,
        1.0f);

    const bool hasConeShaping = (coneAngle < 90.0f || coneSoftness > 0.0f);
    if (hasConeShaping && _lightType != HdPrimTypeTokens->domeLight &&
        _lightType != HdPrimTypeTokens->distantLight)
    {
      BuildConeShapingNodes(graph.get(), coneAngle, coneSoftness, outputNode);
      hasSpatialVarying = true;
    }
  }

  Shader *const shader = _shader;
  if (_lightType == HdPrimTypeTokens->domeLight) {
    HdCyclesSession::AdjustWorld(graph.get(), _worldStrength, _worldSaturation);
    static_cast<HdCyclesSession *>(renderParam)->SetWorldSource(shader, *graph);
  }
  shader->set_graph(std::move(graph));
  shader->tag_update((Scene *)_light->get_owner());

  shader->has_surface_spatial_varying = hasSpatialVarying;
}

void HdCyclesLight::Finalize(HdRenderParam *renderParam)
{
  if (!_light) {
    return;
  }

  const SceneLock lock(renderParam);
  const bool keep_nodes = static_cast<const HdCyclesSession *>(renderParam)->keep_nodes;
  static_cast<HdCyclesSession *>(renderParam)->RemoveLinking(_object->name.string());
  static_cast<HdCyclesSession *>(renderParam)->RemoveWorldMaterial(_light);
  static_cast<HdCyclesSession *>(renderParam)->SetIgnoredMaterial(_light, "", _lightType);
  static_cast<HdCyclesSession *>(renderParam)->RemoveWorldSource(_shader);
  static_cast<HdCyclesSession *>(renderParam)->atmospheres.erase(this);
  static_cast<HdCyclesSession *>(renderParam)->RemoveSun(GetId());
  static_cast<HdCyclesSession *>(renderParam)->ClearMaterialWarnings(GetId().GetString());
  static_cast<HdCyclesSession *>(renderParam)->lightsChanged = true;
  _instances.Finalize(static_cast<HdCyclesSession *>(renderParam), GetId());

  if (!keep_nodes) {
    HdCyclesSession *const session = static_cast<HdCyclesSession *>(renderParam);
    session->DeleteNode(_object);
    session->DeleteNode(_light);
    session->DeleteNode(_shader);
  }

  _light = nullptr;
  _object = nullptr;
  _shader = nullptr;
}

void HdCyclesLight::SetSun(HdRenderParam *renderParam)
{
  if (_light && _sky.atmosphere) {
    /* Called from the sync of the sun (another light): warnings go under this light. */
    const MaterialWarningScope warningScope(static_cast<HdCyclesSession *>(renderParam), GetId());
    /* Not the light container: its data sources may already hold unsynced edits. _sky and
     * _domeStrength hold all a sky reads, an empty container keeps the light filters. */
    PopulateShaderGraph(HdRetainedContainerDataSource::New(), renderParam);
  }
}

/* Karma's Physical Sky reaches a dome light with "cycles:karmaSky" (dome or atmosphere, from
 * HdCyclesGeometryLightSceneIndex) or, for a sky dome, with Houdini's isKMAskyDomeLight; its
 * parameters are in the light container. Unauthored ones take the schema defaults of
 * KarmaSkyDomeLight and the Physical Sky LOP's values for the atmosphere. */
void HdCyclesLight::ReadSky(const HdContainerDataSourceHandle &lightDs, HdRenderParam *renderParam)
{
  _sky = Sky();
  const TfToken kind = GetTypedValue<TfToken>(lightDs, _tokens->karmaSky, TfToken());
  _sky.atmosphere = kind == _tokens->atmosphere;
  _sky.dome = kind == _tokens->dome ||
              GetTypedValue<bool>(lightDs, _tokens->isKMAskyDomeLight, false) ||
              GetTypedValue<int>(lightDs, _tokens->isKMAskyDomeLight, 0) != 0;
  HdCyclesSession *const session = static_cast<HdCyclesSession *>(renderParam);
  if (_sky.atmosphere) {
    session->atmospheres.insert(this);
  }
  else {
    session->atmospheres.erase(this);
  }
  if (!_sky.dome && !_sky.atmosphere) {
    return;
  }
  /* Like a texture dome: UsdImaging resolves poleAxis and the stage's upAxis into domeOffset (+90
   * degrees around X when Z-up), so the horizon stays level on a Z-up stage. */
  if (lightDs) {
    if (auto offsetDs = HdMatrixDataSource::Cast(lightDs->Get(HdLightTokens->domeOffset))) {
      _sky.offset = convert_transform(offsetDs->GetTypedValue(0.0f));
    }
  }

  const SdfPath &id = GetId();
  const auto warn = [&](const char *key, const std::string &message) {
    MaterialWarning("Karma sky " + id.GetString() + ": " + message,
                    id.GetString() + "\nsky " + key);
  };
  /* A color, or a grey float. */
  const auto color = [&](const TfToken &name, const GfVec3f &fallback) {
    const float grey = GetTypedValue<float>(lightDs, name, -1.0f);
    const GfVec3f c = GetTypedValue<GfVec3f>(
        lightDs, name, grey >= 0.0f ? GfVec3f(grey) : fallback);
    return make_float3(c[0], c[1], c[2]);
  };
  const auto differs = [&](const TfToken &name, const float karma) {
    return fabsf(GetTypedValue<float>(lightDs, name, karma) - karma) > 1e-3f * karma;
  };
  if (GetTypedValue<bool>(lightDs, HdLightTokens->enableColorTemperature, false)) {
    warn("temperature", "color temperature is not supported on the sky, ignored");
  }

  if (_sky.atmosphere) {
    _sky.off = GetTypedValue<int>(lightDs,
                                  _tokens->enableatmosphere,
                                  GetTypedValue<bool>(lightDs, _tokens->enableatmosphere, true)) ==
               0;
    /* Karma's coefficients are per metre at sea level, the densities of Cycles' model 1 for
     * Earth's: ratios on the green channel (560 nm), where the model's spectral data is. Molecular
     * scattering 1.067e-5 /m; aerosol scattering plus absorption (1.7711e-22 + 4.6168e-24) cm2
     * times 1.3681e20 /m3; ozone absorption 1.982e-6 /m at its peak
     * (third_party/sky/source/sky_multiple_scattering.cpp). Karma's defaults give 1.125, 0.342
     * and 0.95. */
    const float3 rayleigh = color(_tokens->rayleighcoeff, GfVec3f(6e-6f, 1.2e-5f, 2.7e-5f));
    const float3 mie = color(_tokens->miescattercoeff, GfVec3f(4e-6f)) +
                       color(_tokens->mieabsorpcoeff, GfVec3f(4.5e-6f));
    const float3 ozone = color(_tokens->extraabsorpcoeff, GfVec3f(6.5e-7f, 1.88e-6f, 8.6e-8f));
    _sky.air = rayleigh.y / 1.067e-5f;
    _sky.aerosol = mie.y / ((1.7711e-22f + 4.6168e-24f) * 1.3681e20f * 1e-3f);
    _sky.ozone = ozone.y / 1.982e-6f;
    const auto tinted = [](const float3 c, const float3 karma) {
      return len(c) > 0.0f && len(c / len(c) - karma / len(karma)) > 0.02f;
    };
    if (tinted(rayleigh, make_float3(6e-6f, 1.2e-5f, 2.7e-5f)) || tinted(mie, one_float3()) ||
        tinted(ozone, make_float3(6.5e-7f, 1.88e-6f, 8.6e-8f)))
    {
      warn("tint",
           "the colors of the scattering and absorption coefficients are not supported, their "
           "green channel sets the densities of Cycles' sky");
    }
    if (differs(_tokens->rayleighdist, 8000.0f) || differs(_tokens->miedist, 1200.0f) ||
        differs(_tokens->extraaltitude, 25000.0f) || differs(_tokens->extrawidth, 30000.0f))
    {
      warn("heights",
           "Cycles' sky keeps Earth's scale heights (8000 m air, 1200 m aerosols) and ozone layer "
           "(25 km, 30 km wide), the authored ones are ignored");
    }
    if (differs(_tokens->miephase, 0.8f)) {
      warn("phase", "Cycles' sky keeps the aerosol anisotropy 0.8, miephase is ignored");
    }
    return;
  }

  _sky.altitude = GetTypedValue<float>(lightDs, _tokens->solar_altitude, 45.0f);
  _sky.azimuth = GetTypedValue<float>(lightDs, _tokens->solar_azimuth, 0.0f);
  _sky.turbidity = GetTypedValue<float>(lightDs, _tokens->turbidity, 3.0f);
  if (_sky.turbidity < 1.0f || _sky.turbidity > 10.0f) {
    warn("turbidity", "turbidity is clamped to Cycles' range 1 to 10");
  }
  _sky.horizonBlur = GetTypedValue<float>(lightDs, _tokens->horizon_blur, 0.5f);
  /* Karma renders ground_color only: the Physical Sky LOP bakes its computed ground into it. */
  _sky.groundAlbedo = color(_tokens->ground_albedo, GfVec3f(0.5f));
  _sky.groundColor = color(_tokens->ground_color, GfVec3f(0.0f));
  if (!GetTypedValue<VtArray<SdfPath>>(lightDs, _tokens->portals, VtArray<SdfPath>()).empty()) {
    warn("portals", "portals are not supported on the sky, ignored");
  }
}

/* The color of a Karma sky for the dome's Background: Cycles' sky texture along the dome's
 * directions times the dome's strength. Hosek-Wilkie for the sky dome, the model of Karma's, with
 * the ground below the horizon; the multiple scattering model for the atmosphere, lit by the
 * scene's sun (HdCyclesSession::SetSun). Houdini's up is +Y, the sky's +Z: light space (x, y, z)
 * is the sky's (x, -z, y). Based on the starforge Houdini fork (Apache-2.0). */
ShaderOutput *HdCyclesLight::SkyColor(ShaderGraph *graph, const HdCyclesSession *session) const
{
  const Transform rotation = DomeRotation(_object, _worldRotation, _sky.offset);
  /* The coordinate node applies the inverse of ob_tfm: the dome's rotation undone, then the axes
   * turned. */
  TextureCoordinateNode *coord = graph->create_node<TextureCoordinateNode>();
  coord->set_ob_tfm(rotation * make_transform(1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0, 0));
  coord->set_use_transform(true);

  /* Towards the sun in light space: the sky dome's altitude and azimuth (0 at -Z, growing towards
   * +X), or the scene's sun for the atmosphere, dark without one (45 degrees up towards -Z). */
  float3 sun = make_float3(0.0f, 0.70710678f, -0.70710678f);
  float3 sunStrength = one_float3();
  if (_sky.atmosphere) {
    float3 world;
    if (session->GetSun(&world, &sunStrength)) {
      sun = safe_normalize(transform_direction_transposed(&rotation, world));
    }
  }
  else {
    const float altitude = float(GfDegreesToRadians(_sky.altitude));
    const float azimuth = float(GfDegreesToRadians(_sky.azimuth));
    sun = make_float3(
        cosf(altitude) * sinf(azimuth), sinf(altitude), -cosf(altitude) * cosf(azimuth));
  }
  const float3 sunSky = make_float3(sun.x, -sun.z, sun.y);

  SkyTextureNode *sky = graph->create_node<SkyTextureNode>();
  graph->connect(coord->output("Object"), sky->input("Vector"));
  VectorMathNode *scale = graph->create_node<VectorMathNode>();
  scale->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
  graph->connect(sky->output("Color"), scale->input("Vector1"));

  if (_sky.atmosphere) {
    sky->set_sky_type(NODE_SKY_MULTIPLE_SCATTERING);
    /* The sun is the scene's distant light. Without its disc the sky texture leaves out the sun
     * intensity, so the sun's strength scales the sky here. */
    sky->set_sun_disc(false);
    sky->set_sun_elevation(asinf(clamp(sunSky.z, -1.0f, 1.0f)));
    sky->set_sun_rotation(atan2f(-sunSky.x, sunSky.y));
    sky->set_air_density(_sky.air);
    sky->set_aerosol_density(_sky.aerosol);
    sky->set_ozone_density(_sky.ozone);
    /* At sea level: the camera's height over Karma's ground sphere is not known here. */
    sky->set_altitude(0.0f);
    scale->set_vector2(_domeStrength * (kKarmaAtmosphereScale * average(sunStrength)));
    return scale->output("Vector");
  }

  const auto hosek = [&](SkyTextureNode *node) {
    node->set_sky_type(NODE_SKY_HOSEK);
    node->set_sun_direction(sunSky);
    node->set_turbidity(clamp(_sky.turbidity, 1.0f, 10.0f));
    node->set_ground_albedo(clamp(average(_sky.groundAlbedo), 0.0f, 1.0f));
  };
  hosek(sky);
  scale->set_vector2(_domeStrength);

  /* Hosek-Wilkie stops at the horizon: below it the ground, blended in over the horizon blur. */
  SeparateXYZNode *up = graph->create_node<SeparateXYZNode>();
  graph->connect(coord->output("Object"), up->input("Vector"));
  MapRangeNode *blend = graph->create_node<MapRangeNode>();
  blend->set_range_type(NODE_MAP_RANGE_SMOOTHSTEP);
  blend->set_from_min(-sinf(float(GfDegreesToRadians(max(_sky.horizonBlur, 0.01f)))));
  blend->set_from_max(0.0f);
  blend->set_to_min(0.0f);
  blend->set_to_max(1.0f);
  graph->connect(up->output("Z"), blend->input("Value"));
  MixColorNode *mix = graph->create_node<MixColorNode>();
  mix->set_blend_type(NODE_MIX_BLEND);
  graph->connect(blend->output("Result"), mix->input("Factor"));
  graph->connect(scale->output("Vector"), mix->input("B"));
  mix->set_a(_sky.groundColor * _domeStrength);
  return mix->output("Result");
}

void HdCyclesLight::Initialize(HdRenderParam *renderParam)
{
  if (_light) {
    return;
  }

  const SceneLock lock(renderParam);
  static_cast<HdCyclesSession *>(renderParam)->lightsChanged = true;

  _object = lock.scene->create_node<Object>();
  _object->name = GetId().GetString();

  if (_lightType == HdPrimTypeTokens->domeLight) {
    _light = lock.scene->create_node<BackgroundLight>();
  }
  else if (_lightType == HdPrimTypeTokens->distantLight) {
    _light = lock.scene->create_node<SunLight>();
  }
  else if (_lightType == HdPrimTypeTokens->diskLight) {
    _light = lock.scene->create_node<AreaLight>();
    static_cast<AreaLight *>(_light)->set_ellipse(true);
  }
  else if (_lightType == HdPrimTypeTokens->rectLight) {
    _light = lock.scene->create_node<AreaLight>();
    static_cast<AreaLight *>(_light)->set_ellipse(false);
  }
  else if (_lightType == HdPrimTypeTokens->sphereLight) {
    /* We can't know in advance if this is spot light or point light, so we set to derived class
     * SpotLight and change the type later. */
    _light = lock.scene->create_node<SpotLight>();
  }

  _light->set_use_mis(true);
  _light->name = GetId().GetString();

  _object->set_geometry(_light);
  _object->set_random_id(hash_uint2(hash_string(_light->name.c_str()), 0));
  _object->set_visibility(PATH_RAY_VISIBILITY_ALL & ~PATH_RAY_VISIBILITY_CAMERA);
  /* Lights are shadow catchers like Blender's (object_init), else the Shadow Catcher pass and
   * the approximate shadow catcher see no light, so no shadow. Instances copy it. */
  _object->set_is_shadow_catcher(true);

  Shader *const shader = lock.scene->create_node<Shader>();
  _shader = shader;
  array<Node *> used_shaders;
  used_shaders.push_back_slow(shader);
  _light->set_used_shaders(used_shaders);

  /* Create default shader graph */
  PopulateShaderGraph(HdContainerDataSourceHandle(), renderParam);
}

void HdCyclesLightInstances::Sync(HdSceneDelegate *sceneDelegate,
                                  const SdfPath &id,
                                  const HdContainerDataSourceHandle &primDs,
                                  HdDirtyBits *dirtyBits)
{
  /* Lights of the scene index observer have no scene delegate: instanced only when the observer
   * owns instancers (else HdCyclesRetypeSceneIndex leaves instanced lights to the render index),
   * which then marks them DirtyInstancer on instancer edits itself. */
  if (sceneDelegate) {
    _tracker = &sceneDelegate->GetRenderIndex().GetChangeTracker();
  }
  /* Instancer changes mark the light DirtyInstancer through this dependency. */
  SdfPath instancerId;
  if (sceneDelegate) {
    instancerId = sceneDelegate->GetInstancerId(id);
  }
  else if (HdPathArrayDataSourceHandle pathsDs =
               HdInstancedBySchema::GetFromParent(primDs).GetPaths())
  {
    const VtArray<SdfPath> paths = pathsDs->GetTypedValue(0.0f);
    instancerId = paths.empty() ? SdfPath() : paths.front();
  }
  if (instancerId != _instancerId) {
    if (_tracker && !_instancerId.IsEmpty()) {
      _tracker->RemoveInstancerSprimDependency(_instancerId, id);
    }
    if (_tracker && !instancerId.IsEmpty()) {
      _tracker->AddInstancerSprimDependency(instancerId, id);
    }
    _instancerId = instancerId;
    *dirtyBits |= HdLight::DirtyTransform;
  }
  if (*dirtyBits & HdLight::DirtyInstancer) {
    *dirtyBits |= HdLight::DirtyTransform;
  }
  if (!(*dirtyBits & HdLight::DirtyTransform)) {
    return;
  }

  _xform = GfMatrix4d(1.0);
  if (auto matrixDs = HdXformSchema::GetFromParent(primDs).GetMatrix()) {
    _xform = matrixDs->GetTypedValue(0.0f);
  }
  _transforms.clear();
  if (!_instancerId.IsEmpty()) {
    HdRenderIndex *renderIndex = sceneDelegate ? &sceneDelegate->GetRenderIndex() : nullptr;
    if (renderIndex) {
      SyncInstancer(*renderIndex, _instancerId);
    }
    /* shortcut: instances at the current frame only, lights have no motion blur. */
    if (HdCyclesInstancer *instancer = FindInstancer(renderIndex, _instancerId)) {
      _transforms = instancer->ComputeInstanceTransforms(id, {}).front();
    }
  }
}

Transform HdCyclesLightInstances::GetTransform() const
{
  return convert_transform(_transforms.empty() ? _xform : _xform * _transforms.front());
}

bool HdCyclesLightInstances::IsEmpty() const
{
  return !_instancerId.IsEmpty() && _transforms.empty();
}

/* Copies the non-array sockets of `src` to `dst` (of the same type), except `skip`. */
static void CopySockets(Node *dst, const Node &src, std::initializer_list<const char *> skip)
{
  for (const SocketType &socket : src.type->inputs) {
    if (!socket.is_array() &&
        std::none_of(skip.begin(), skip.end(), [&](const char *n) { return socket.name == n; }) &&
        !dst->equals_value(src, socket))
    {
      dst->set_value(socket, src, socket);
    }
  }
}

static float AverageScale(const Transform &tfm)
{
  return (len(transform_get_column(&tfm, 0)) + len(transform_get_column(&tfm, 1)) +
          len(transform_get_column(&tfm, 2))) /
         3.0f;
}

void HdCyclesLightInstances::Update(Scene *scene,
                                    HdCyclesSession *session,
                                    const Object *object,
                                    const bool normalize)
{
  const size_t num = _transforms.empty() ? 0 : _transforms.size() - 1;
  if (num != _objects.size()) {
    session->lightsChanged = true;
  }
  for (size_t i = num; i < _objects.size(); ++i) {
    session->DeleteNode(_objects[i]);
    if (_lights[i]) {
      session->DeleteNode(_lights[i]);
    }
  }
  const size_t oldNum = std::min(num, _objects.size());
  _objects.resize(num);
  _lights.resize(num, nullptr);

  Geometry *geom = object->get_geometry();
  Light *light = geom->is_light() ? static_cast<Light *>(geom) : nullptr;
  for (size_t i = 0; i < num; ++i) {
    if (i >= oldNum) {
      _objects[i] = scene->create_node<Object>();
      /* The same name: light linking finds the instances by the light's name. */
      _objects[i]->name = object->name;
      _objects[i]->set_random_id(hash_uint2(hash_string(object->name.c_str()), uint(i + 1)));
    }
    Object *instance = _objects[i];
    CopySockets(instance, *object, {"tfm", "random_id", "geometry"});
    const Transform tfm = convert_transform(_xform * _transforms[i + 1]);
    instance->set_tfm(tfm);

    /* Cycles does not scale sphere light radii by the object, and the strength of normalized
     * lights depends on their size: instances scaled other than the first get their own light. */
    float radiusScale = 1.0f;
    float strengthScale = 1.0f;
    if (light && light->is_point_light() && static_cast<PointLight *>(light)->get_radius() > 0.0f)
    {
      radiusScale = AverageScale(tfm) / AverageScale(object->get_tfm());
      strengthScale = normalize ? 1.0f / sqr(radiusScale) : 1.0f;
    }
    else if (light && light->is_area_light() && normalize) {
      const AreaLight *areaLight = static_cast<AreaLight *>(light);
      strengthScale = areaLight->area(object->get_tfm()) / areaLight->area(tfm);
    }
    const bool ownLight = isfinite(radiusScale * strengthScale) &&
                          (fabsf(radiusScale - 1.0f) > 1e-5f ||
                           fabsf(strengthScale - 1.0f) > 1e-5f);
    if (ownLight && !_lights[i]) {
      if (light->is_point_light()) {
        _lights[i] = scene->create_node<SpotLight>();
      }
      else {
        _lights[i] = scene->create_node<AreaLight>();
      }
      _lights[i]->name = light->name;
    }
    else if (!ownLight && _lights[i]) {
      session->DeleteNode(_lights[i]);
      _lights[i] = nullptr;
    }
    if (Light *own = _lights[i]) {
      CopySockets(own, *light, {"strength", "radius"});
      /* An array socket, which CopySockets() skips. It changes when the light gets its material. */
      session->SetLightShader(own, light->get_shader());
      own->set_strength(light->get_strength() * strengthScale);
      if (light->is_point_light()) {
        static_cast<PointLight *>(own)->set_radius(static_cast<PointLight *>(light)->get_radius() *
                                                   radiusScale);
      }
      if (own->is_modified()) {
        own->tag_update(scene);
      }
    }
    instance->set_geometry(_lights[i] ? _lights[i] : object->get_geometry());
    if (instance->is_modified()) {
      instance->tag_update(scene);
    }
  }
}

void HdCyclesLightInstances::Finalize(HdCyclesSession *session, const SdfPath &id)
{
  if (_tracker && !_instancerId.IsEmpty()) {
    _tracker->RemoveInstancerSprimDependency(_instancerId, id);
  }
  _instancerId = SdfPath();
  if (!session->keep_nodes) {
    for (size_t i = 0; i < _objects.size(); ++i) {
      session->DeleteNode(_objects[i]);
      if (_lights[i]) {
        session->DeleteNode(_lights[i]);
      }
    }
  }
  _objects.clear();
  _lights.clear();
  _transforms.clear();
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
