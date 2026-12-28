/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/light.h"
#include "hydra/color_space.h"
#include "hydra/instancer.h"
#include "hydra/material.h"
#include "hydra/session.h"
#include "hydra/si_observer.h"
#include "hydra/util.h"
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
#include "util/ies.h"
#include "util/path.h"
#include "util/thread.h"
#include "util/time.h"
#include "util/transform.h"

#include <pxr/base/tf/getenv.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/hd/instancedBySchema.h>
#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/materialConnectionSchema.h>
#include <pxr/imaging/hd/materialNetworkSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/visibilitySchema.h>
#include <pxr/imaging/hd/xformSchema.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usdLux/tokens.h>

#include <algorithm>
#include <set>

HDCYCLES_NAMESPACE_OPEN_SCOPE

extern Transform convert_transform(const GfMatrix4d &matrix);

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
    ((karmaSpread, "inputs:karma:light:spread"))
    ((karmaSingleSided, "inputs:karma:light:singlesided"))
    ((karmaGeoCastsShadow, "inputs:karma:light:lightgeocastsshadow"))
    ((karmaContributesCaustics, "inputs:karma:light:contributescaustics"))
    (falloff)
    ((useMis, "inputs:cycles:light:use_mis"))
    ((useCaustics, "inputs:cycles:light:use_caustics"))
    ((maxBounces, "inputs:cycles:light:max_bounces"))
    ((worldMaterial, "inputs:cycles:light:world_material"))
    ((spread, "inputs:cycles:light:spread"))
    ((spotCosine, "inputs:cycles:light:spot_cosine"))
    ((isPortal, "inputs:cycles:light:is_portal"))
    ((twoSided, "inputs:cycles:light:two_sided"))
    ((softFalloff, "inputs:cycles:light:use_soft_falloff"))
    ((mapResolution, "inputs:cycles:light:map_resolution"))
    ((worldExposure, "inputs:cycles:light:world_exposure"))
    ((worldSaturation, "inputs:cycles:light:world_saturation"))
    ((worldRotation, "inputs:cycles:light:world_rotation"))
    ((haze, "inputs:cycles:light:haze"))
    (cycles)
    (kma)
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
 * material's first sync finds the light again (HdCyclesMaterialUsers). */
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
  const SdfPath path = GetMaterialBindingPath(primDs);
  if (!path.IsPrimPath()) {
    return "";
  }
  return CyclesMaterial(sceneDelegate, path, ignored);
}

/* The inputs of a light that build its own shader (PopulateShaderGraph), which a bound material
 * replaces like Blender's light node tree: one warning lists the authored ones. */
static void WarnMaterialReplacesShading(const HdContainerDataSourceHandle &lightDs,
                                        const HdCyclesLightFilters &filters,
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
  for (const std::string &filter : filters.GetShaderFilters()) {
    ignored.push_back("light filter " + filter);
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

/* Houdini's temporary sprims carry their values on the universal light terminal. Keep
 * the light container too (cameraVisibility), and use the prim xform for orientation. */
static HdContainerDataSourceHandle WorkLightParameters(const HdContainerDataSourceHandle &prim,
                                                       const HdContainerDataSourceHandle &light)
{
  const auto network = HdMaterialSchema::GetFromParent(prim).GetMaterialNetwork();
  const auto path =
      network.GetTerminals().Get(HdMaterialTerminalTokens->light).GetUpstreamNodePath();
  if (!path) {
    return light;
  }
  const auto params = network.GetNodes().Get(path->GetTypedValue(0.0f)).GetParameters();
  std::vector<TfToken> names;
  std::vector<HdDataSourceBaseHandle> values;
  for (const TfToken &name : params.GetNames()) {
    if (const auto value = params.Get(name).GetValue()) {
      names.push_back(name);
      /* Material parameters may be untyped sampled sources. The dome shader reads a
       * typed asset source, so preserve a generated sky map even in that case. */
      if (name == HdLightTokens->textureFile && !HdAssetPathDataSource::Cast(value)) {
        const VtValue asset = value->GetValue(0.0f);
        if (asset.IsHolding<SdfAssetPath>()) {
          values.push_back(HdRetainedTypedSampledDataSource<SdfAssetPath>::New(
              asset.UncheckedGet<SdfAssetPath>()));
          continue;
        }
      }
      values.push_back(value);
    }
  }
  return HdOverlayContainerDataSource::New(
      HdRetainedContainerDataSource::New(names.size(), names.data(), values.data()), light);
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
  auto container = HdLightSchema::GetFromParent(primDs).GetContainer();
  if (static_cast<HdCyclesSession *>(renderParam)->IsWorkLight(id)) {
    container = WorkLightParameters(primDs, container);
  }
  const HdContainerDataSourceHandle lightDs = SceneLinearLight(primDs, container);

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
   * nullptr until the material's first sync, which syncs the light again
   * (HdCyclesMaterialUsers). */
  std::string material;
  Shader *materialShader = nullptr;

  /* Normalization depends on the light size in world space. */
  if (*dirtyBits & (DirtyBits::DirtyParams | DirtyBits::DirtyTransform)) {
    _filters.Sync(
        static_cast<HdCyclesSession *>(renderParam), sceneDelegate, id, _lightType, lightDs);
    if (_lightType == HdPrimTypeTokens->domeLight) {
      ReadSky(lightDs, renderParam);
      material = GetTypedValue<std::string>(lightDs, _tokens->worldMaterial, "");
    }
    std::vector<std::string> ignoredMaterials(2);
    if (SdfPath::IsValidPathString(material) && SdfPath(material).IsPrimPath()) {
      /* Without a Cycles network the binding or the dome's own shader is the world. */
      material = CyclesMaterial(sceneDelegate, SdfPath(material), ignoredMaterials[0]);
    }
    if (material.empty()) {
      material = BoundCyclesMaterial(sceneDelegate, primDs, ignoredMaterials[1]);
    }
    HdCyclesMaterialUsers &users = static_cast<HdCyclesSession *>(renderParam)->materialUsers;
    users.Remove(id);
    for (const std::string &path : ignoredMaterials) {
      if (!path.empty()) {
        users.Set(id, _lightType, SdfPath(path), HdCyclesMaterialUsers::MATERIAL_SKIPPED);
      }
    }
    if (!SdfPath::IsValidPathString(material)) {
      material.clear();
    }
    if (_lightType != HdPrimTypeTokens->domeLight && !material.empty()) {
      materialShader = static_cast<HdCyclesSession *>(renderParam)->FindMaterialShader(material);
      WarnMaterialReplacesShading(lightDs, _filters, id);
    }
    if (!material.empty()) {
      users.Set(id,
                _lightType,
                SdfPath(material),
                materialShader || _lightType == HdPrimTypeTokens->domeLight ?
                    HdCyclesMaterialUsers::MATERIAL_USED :
                    HdCyclesMaterialUsers::MATERIAL_MISSING);
    }

    /* The light's own shader has the color temperature as a Blackbody node, a material does not:
     * in the strength, like Blender's light temperature with a node tree. Also with light filters:
     * a gel's gamma, contrast and brightness work on the color with its temperature, as in Karma
     * (PopulateShaderGraph then adds no node). */
    float3 strength = LightRadiance(lightDs,
                                    lock.scene,
                                    (materialShader || !_filters.IsEmpty()) && !_sky.dome &&
                                        !_sky.atmosphere);
    strength = _filters.ApplyColor(strength);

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
    uint visibility = LightRayVisibility(lightDs, _lightType == HdPrimTypeTokens->domeLight);
    /* USD's diffuse and specular multipliers, times those of the light filters. Any value, 0
     * included, scales the light's diffuse or glossy reflection in the kernel, so each lobe of a
     * mixed material converges to its own factor. Only when both are 0 the light turns off its
     * diffuse and glossy rays instead (exact without a scaled lobe left, no kernel feature). The
     * world has no multipliers: 0 turns off its rays, other values are 1. */
    float diffuse = _filters.ApplyMultiplier(
        HdLightTokens->diffuse,
        max(GetTypedValue<float>(lightDs, HdLightTokens->diffuse, 1.0f), 0.0f));
    float specular = _filters.ApplyMultiplier(
        HdLightTokens->specular,
        max(GetTypedValue<float>(lightDs, HdLightTokens->specular, 1.0f), 0.0f));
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
    /* A portal emits nothing and faces one way. */
    const bool areaLight = _lightType == HdPrimTypeTokens->rectLight ||
                           _lightType == HdPrimTypeTokens->diskLight;
    _twoSided = areaLight && GetTypedValue<bool>(lightDs, _tokens->twoSided, false) &&
                !GetTypedValue<bool>(lightDs, _tokens->isPortal, false);
    if (areaLight && !_twoSided &&
        !GetKarmaLightValue<bool>(lightDs, _tokens->karmaSingleSided, true))
    {
      MaterialWarning("Light " + id.GetString() +
                          ": Karma Single Sided off is ignored, the light emits from its front "
                          "only: turn on Two-Sided in its Cycles tab",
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
    /* Lights are shadow catchers like Blender's (object_init), else the Shadow Catcher pass and
     * the approximate shadow catcher see no light, so no shadow. Instances copy it. */
    _object->set_is_shadow_catcher(LightIsShadowCatcher(lightDs));
    if (_lightType == HdPrimTypeTokens->domeLight &&
        (_object->visibility_is_modified() || _object->is_shadow_catcher_is_modified()))
    {
      /* The world takes the dome's ray visibility in UpdateScene(). */
      static_cast<HdCyclesSession *>(renderParam)->lightsChanged = true;
    }
    const bool useMis = GetTypedValue<bool>(lightDs, _tokens->useMis, true);
    if (_lightType == HdPrimTypeTokens->domeLight) {
      static_cast<HdCyclesSession *>(renderParam)->SetDomeUseMis(_light, useMis);
      static_cast<HdCyclesSession *>(renderParam)
          ->SetDomeHaze(_light,
                        clamp(GetTypedValue<float>(lightDs, _tokens->haze, 0.0f), 0.0f, 1e6f));
    }
    else {
      _light->set_use_mis(useMis);
    }
    _light->set_use_caustics(GetTypedValue<bool>(lightDs, _tokens->useCaustics, false));
    _light->set_max_bounces(GetTypedValue<int>(lightDs, _tokens->maxBounces, 1024));

    const std::string lightgroup = LightGroupName(lightDs);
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

      /* The area of one side, also for a two-sided light: as in Karma, each side is as bright as
       * the light with one. */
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
      static const bool ellipsoids = TfGetenvBool("HD_CYCLES_ELLIPSOID_LIGHTS", false);
      spot_light->set_local_radius(ellipsoids && !treatAsPoint && spot_light->get_is_sphere() ?
                                       radius :
                                       0.0f);
      if (normalize && spot_light->ellipsoid_bound(tfm) > 0.0f) {
        area = spot_light->area(tfm);
      }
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
    /* An active viewport work rig replaces the fallback and excludes authored lights. */
    visible &= !_instances.IsEmpty() && !_sky.off &&
               static_cast<HdCyclesSession *>(renderParam)->LightVisible(id);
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
                    GetTypedValue<bool>(lightDs, HdLightTokens->normalize, false),
                    _twoSided);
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
                                  bool spotCosine,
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
    /* Imported Blender spots interpolate in cosine space between the same cone edges. */
    mapRangeNode->set_from_min(spotCosine ? cosf(thetaCutoff) : thetaSmoothStart);
    mapRangeNode->set_from_max(spotCosine ? cosf(thetaSmoothStart) : thetaCutoff);
    mapRangeNode->set_to_min(spotCosine ? 0.0f : 1.0f);
    mapRangeNode->set_to_max(spotCosine ? 1.0f : 0.0f);
    mapRangeNode->set_clamp(true);
    graph->connect(spotCosine ? clampCosNode->output("Result") : acosNode->output("Value"),
                   mapRangeNode->input("Value"));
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
    const bool enableColorTemperature = !_sky.dome && !_sky.atmosphere && _filters.IsEmpty() &&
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

    hasSpatialVarying |= _filters.BuildNodes(
        graph.get(), outputNode, lightContainer, DomeRotation(_object, 0.0f));

    /* The light's texture and the images of the filters' networks: UDIM tiles, .rat, op: and USDZ
     * files. */
    HdCyclesMaterial::ResolveTextures(graph.get());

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
      const bool spotCosine = GetTypedValue<bool>(lightContainer, _tokens->spotCosine, false);
      BuildConeShapingNodes(graph.get(), coneAngle, coneSoftness, spotCosine, outputNode);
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
  static_cast<HdCyclesSession *>(renderParam)->materialUsers.Remove(GetId());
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

static float AverageScale(const Transform &tfm, bool &nonUniform)
{
  const float x = len(transform_get_column(&tfm, 0));
  const float y = len(transform_get_column(&tfm, 1));
  const float z = len(transform_get_column(&tfm, 2));
  const float largest = max(x, max(y, z));
  nonUniform |= largest - min(x, min(y, z)) > 1e-5f * largest;
  return (x + y + z) / 3.0f;
}

void HdCyclesLightInstances::Update(Scene *scene,
                                    HdCyclesSession *session,
                                    const Object *object,
                                    const bool normalize,
                                    const bool twoSided)
{
  /* Every instance, the first is `object`. */
  std::vector<Transform> transforms = {object->get_tfm()};
  for (size_t i = 1; i < _transforms.size(); ++i) {
    transforms.push_back(convert_transform(_xform * _transforms[i]));
  }
  if (twoSided) {
    /* The back of every light: the same light with its Z axis, the direction it emits to, turned
     * around. X and Y stay, so that both sides show the same texture in the same place. */
    const Transform flip = transform_scale(1.0f, 1.0f, -1.0f);
    for (size_t i = 0, front = transforms.size(); i < front; ++i) {
      transforms.push_back(transforms[i] * flip);
    }
  }
  const size_t num = transforms.size() - 1;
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
  /* Cycles has one radius per sphere light. Check all instances, including the first, but
   * report the approximation only once for the USD prim. */
  const bool scaledRadius = light && light->is_point_light() &&
                            static_cast<PointLight *>(light)->get_radius() > 0.0f;
  bool nonUniform = false;
  const float firstScale = scaledRadius ? AverageScale(object->get_tfm(), nonUniform) : 1.0f;
  const PointLight *point = scaledRadius ? static_cast<PointLight *>(light) : nullptr;
  const bool localSphere = point && point->get_local_radius() > 0.0f;
  if (localSphere && point->ellipsoid_bound(object->get_tfm()) > 0.0f) {
    nonUniform = false;
  }
  const float firstArea = localSphere && normalize && num > 0 ? point->area(object->get_tfm()) :
                                                              0.0f;
  for (size_t i = 0; i < num; ++i) {
    if (i >= oldNum) {
      _objects[i] = scene->create_node<Object>();
      /* The same name: light linking finds the instances by the light's name. */
      _objects[i]->name = object->name;
      _objects[i]->set_random_id(hash_uint2(hash_string(object->name.c_str()), uint(i + 1)));
    }
    Object *instance = _objects[i];
    CopySockets(instance, *object, {"tfm", "random_id", "geometry"});
    const Transform &tfm = transforms[i + 1];
    instance->set_tfm(tfm);

    /* Cycles does not scale sphere light radii by the object, and the strength of normalized
     * lights depends on their size: instances scaled other than the first get their own light. */
    float radiusScale = 1.0f;
    float strengthScale = 1.0f;
    if (scaledRadius) {
      bool stretched = false;
      radiusScale = AverageScale(tfm, stretched) / firstScale;
      strengthScale = normalize ? 1.0f / sqr(radiusScale) : 1.0f;
      const bool ellipsoid = localSphere && point->ellipsoid_bound(tfm) > 0.0f;
      nonUniform |= stretched && !ellipsoid;
      if (localSphere && normalize) {
        const float area = ellipsoid ? point->area(tfm) :
                                       4.0f * M_PI_F * sqr(point->get_radius() * radiusScale);
        strengthScale = firstArea / area;
      }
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
  if (nonUniform) {
    MaterialWarning("Non-uniform sphere light scale: Cycles scales the radius by the mean of "
                    "the three axis lengths",
                    "sphereScale");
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
