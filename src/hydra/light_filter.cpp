/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/light_filter.h"
#include "hydra/material.h"
#ifdef WITH_HYDRA_MATERIALX
#  include "hydra/materialx.h"
#endif
#include "hydra/node_util.h"
#include "hydra/session.h"
#include "hydra/util.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "session/session.h"
#include "util/colorspace.h"
#include "util/path.h"

#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/base/vt/value.h>
#include <pxr/imaging/hd/light.h>
#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/materialConnectionSchema.h>
#include <pxr/imaging/hd/materialNetworkSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/xformSchema.h>
#include <pxr/usd/sdf/assetPath.h>

#include <algorithm>
#include <array>
#include <map>
#include <tuple>
#include <utility>

HDCYCLES_NAMESPACE_OPEN_SCOPE

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
    (falloff)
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
);
// clang-format on

/* A filter as read (Sync). */
struct HdCyclesLightFilter {
  SdfPath path;
  TfToken id;
  /* Authored values over the schema defaults. */
  std::map<TfToken, VtValue> params;
  /* Connected inputs: upstream node and output. */
  std::map<TfToken, std::pair<TfToken, TfToken>> links;
  /* Material network of the filter and its prim, for the connected inputs. */
  HdContainerDataSourceHandle network, primDs;
  /* A blocker's space: the world transform of the prim its shape is in. */
  GfMatrix4d space = GfMatrix4d(1.0);
  /* Linked to objects (filterLink): the link category (HdsiLightLinkingSceneIndex, empty for
   * all objects), its bit of Object::filter_link_bits (Sync, -1 for all objects) and
   * the filter's constant part as a factor of the light (ApplyColor). */
  TfToken linkCategory;
  int linkBit = -1;
  float3 linkFactor = one_float3();
};

/* Cylinder lights (HdCyclesCylinderLight) and geometry lights (HdCyclesGeometryLight) are emissive
 * meshes: no attenuation, constant tints and intensities, no cone and no barn doors of their own.
 */
static bool IsEmissiveMesh(const TfToken &lightType)
{
  return lightType == HdPrimTypeTokens->cylinderLight || lightType == HdPrimTypeTokens->meshLight;
}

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
static std::vector<HdCyclesLightFilter> ReadLightFilters(
    HdSceneDelegate *sceneDelegate,
    const HdContainerDataSourceHandle &lightDs,
    const SdfPath &id,
    const TfToken &lightType)
{
  std::vector<HdCyclesLightFilter> filters;
  const bool emissiveMesh = IsEmissiveMesh(lightType);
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
    /* Their distance is infinite (dome, distant) or not in the mesh's shader. */
    if (filterId == _tokens->attenuation &&
        (lightType == HdPrimTypeTokens->domeLight || lightType == HdPrimTypeTokens->distantLight ||
         emissiveMesh))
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
      /* MaterialX nodes in the light shader (BuildNodes). */
      if ((link.first == _tokens->tint || link.first == _tokens->intensity) && !emissiveMesh &&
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
    /* Other lights scale their diffuse and glossy reflection. A dome light warns once in its
     * Sync(), on the product with its own multipliers. */
    if (emissiveMesh) {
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

HdCyclesLightFilters::HdCyclesLightFilters() = default;

HdCyclesLightFilters::~HdCyclesLightFilters() = default;

void HdCyclesLightFilters::Sync(HdCyclesSession *session,
                                HdSceneDelegate *sceneDelegate,
                                const SdfPath &id,
                                const TfToken &lightType,
                                const HdContainerDataSourceHandle &light)
{
  _lightType = lightType;
  _filters = ReadLightFilters(sceneDelegate, light, id, lightType);

  std::vector<TfToken> categories;
  for (const HdCyclesLightFilter &filter : _filters) {
    categories.push_back(filter.linkCategory);
  }
  /* A geometry light is no sprim. */
  const std::vector<int> bits = session->SetFilterLinks(
      id.GetString(),
      lightType == HdPrimTypeTokens->meshLight ? TfToken() : lightType,
      categories);
  for (size_t i = 0; i < _filters.size(); ++i) {
    _filters[i].linkBit = bits[i];
  }
  if (session->session->params.shadingsystem == SHADINGSYSTEM_OSL &&
      std::any_of(bits.begin(), bits.end(), [](const int bit) { return bit >= 0; }))
  {
    MaterialWarning("Light " + id.GetString() +
                        ": light filter linking needs SVM shading, with OSL linked filters apply "
                        "to all objects",
                    "light filter linking osl");
  }
}

bool HdCyclesLightFilters::IsEmpty() const
{
  return _filters.empty();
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

float3 HdCyclesLightFilters::ApplyColor(const float3 light)
{
  const float3 unlinked = ApplyFilterColors(light, _filters, nullptr);
  for (HdCyclesLightFilter &filter : _filters) {
    if (filter.linkBit >= 0) {
      /* shortcut: exact for tints, intensities and exposures; a gel's gamma, contrast, saturation
       * and brightness as the factor they make of this light, 0 where it is 0 without them. */
      const float3 linked = ApplyFilterColors(light, _filters, &filter);
      filter.linkFactor = make_float3(unlinked.x != 0.0f ? linked.x / unlinked.x : 0.0f,
                                      unlinked.y != 0.0f ? linked.y / unlinked.y : 0.0f,
                                      unlinked.z != 0.0f ? linked.z / unlinked.z : 0.0f);
    }
  }
  return unlinked;
}

std::vector<std::string> HdCyclesLightFilters::GetShaderFilters() const
{
  std::vector<std::string> paths;
  for (const HdCyclesLightFilter &filter : _filters) {
    if (filter.id == _tokens->gobo || filter.id == _tokens->barndoor ||
        filter.id == _tokens->blocker || filter.id == _tokens->attenuation ||
        !filter.links.empty() || filter.linkBit >= 0)
    {
      paths.push_back(filter.path.GetString());
    }
  }
  return paths;
}

float HdCyclesLightFilters::ApplyMultiplier(const TfToken &name, float value) const
{
  for (const HdCyclesLightFilter &filter : _filters) {
    value *= max(FilterFloat(filter, name), 0.0f);
  }
  return value;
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
 * tint, intensity and exposure are in the light strength (ApplyColor). `local`: the
 * point or direction to project in the light's space, else the shading point. */
static void BuildGoboNodes(ShaderGraph *graph,
                           const HdCyclesLightFilter &filter,
                           const float halfAngleDeg,
                           ShaderNode *outputNode,
                           ShaderOutput *local = nullptr)
{
  const std::string filename = ResolveImageFile(FilterString(filter, _tokens->map));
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

/* The gobo, barndoor and blocker filters of a cylinder or geometry light as nodes that multiply
 * the color of its emission node: as for a light without a cone, along its -Z. */
static void BuildCylinderLightFilterNodes(ShaderGraph *graph,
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

bool HdCyclesLightFilters::BuildNodes(ShaderGraph *graph,
                                      ShaderNode *outputNode,
                                      const HdContainerDataSourceHandle &light,
                                      const Transform &rotation) const
{
  if (IsEmissiveMesh(_lightType)) {
    BuildCylinderLightFilterNodes(graph, _filters, outputNode);
    return false;
  }
  bool hasSpatialVarying = false;
  const float coneAngle = GetTypedValue<float>(light, HdLightTokens->shapingConeAngle, 90.0f);
  LightFilterTargets target(graph, outputNode);
  /* Gobos project from the cone angle, or 45 degrees for none. Distant lights take barndoors
   * only: a door cuts the part of the sun's disc beyond it (Karma: left .5 halves the light). */
  if (_lightType != HdPrimTypeTokens->domeLight) {
    for (const HdCyclesLightFilter &filter : _filters) {
      if (filter.id == _tokens->gobo && _lightType != HdPrimTypeTokens->distantLight) {
        BuildGoboNodes(graph, filter, coneAngle < 90.0f ? coneAngle : 45.0f, target(filter));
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
      BuildBarndoorNodes(graph, doors, invert, coneAngle, node);
    };
    /* shortcut: assumes Houdini's barn door API adapter gives barndoor<side> as light
     * parameters, unverified; check with a Light LOP's barn doors (lightfilters_s38 T8). */
    barndoor(
        [&](const std::string &name) {
          return GetTypedValue<float>(light, TfToken("barndoor" + name), 0.0f);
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
        BuildAttenuationNodes(graph, filter, target(filter));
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
      BuildGoboNodes(
          graph, filter, GfRadiansToDegrees(atanf(0.5f)), target(filter), local->output("Vector"));
      hasSpatialVarying = true;
    }
  }
  /* No hasSpatialVarying: the blocker's transform is in the nodes, the light's is not. */
  for (const HdCyclesLightFilter &filter : _filters) {
    if (filter.id == _tokens->blocker) {
      BuildBlockerNodes(graph, filter, target(filter));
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
      if (LinkMaterialXNode(graph,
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
        SpliceColorMultiply(graph, target(filter), value->output("Vector"));
        hasSpatialVarying = true;
      }
      else {
        MaterialWarning("Light filter " + filter.path.GetString() + ": the " + name.GetString() +
                            " connection could not be translated, it is ignored",
                        filter.path.GetString() + "\nlink " + name.GetString());
      }
    }
  }
#endif
  target.Finish(_filters);
  return hasSpatialVarying;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
