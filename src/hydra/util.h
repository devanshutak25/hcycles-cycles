/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "scene/attribute.h"

#include <pxr/base/vt/types.h>
#include <pxr/base/vt/value.h>
#include <pxr/imaging/hd/dataSource.h>
#include <pxr/imaging/hd/enums.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/sceneIndex.h>
#include <pxr/imaging/hd/timeSampleArray.h>
#include <pxr/imaging/hd/types.h>
#include <pxr/usd/sdf/path.h>

#include <algorithm>
#include <functional>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE
class HdRenderIndex;
class HdSceneDelegate;
class SdfPath;
class TfToken;
PXR_NAMESPACE_CLOSE_SCOPE

CCL_NAMESPACE_BEGIN
class Geometry;
class Object;
class Scene;
CCL_NAMESPACE_END

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Prim data source from the scene index, or empty if none is reachable. Without a scene
 * delegate: from the scene index of the current ScopedSceneIndex. */
PXR_NS::HdSceneIndexPrim GetPrim(PXR_NS::HdSceneDelegate *delegate, const PXR_NS::SdfPath &id);

/* The scene index GetPrim() reads without a scene delegate on this thread while in scope: prims
 * of the scene index observer (si_observer.h) sync without one. */
class ScopedSceneIndex {
 public:
  explicit ScopedSceneIndex(const PXR_NS::HdSceneIndexBase *sceneIndex);
  ~ScopedSceneIndex();
  ScopedSceneIndex(const ScopedSceneIndex &) = delete;
  ScopedSceneIndex &operator=(const ScopedSceneIndex &) = delete;

 private:
  const PXR_NS::HdSceneIndexBase *_previous;
};

/* Typed child data source, or null if missing or of a different type. */
template<typename T>
typename PXR_NS::HdTypedSampledDataSource<T>::Handle GetTypedDataSource(
    const PXR_NS::HdContainerDataSourceHandle &container, const PXR_NS::TfToken &name)
{
  if (!container) {
    return nullptr;
  }
  return PXR_NS::HdTypedSampledDataSource<T>::Cast(container->Get(name));
}

/* Typed value at shutter offset 0, or `fallback` if missing or of a different type. */
template<typename T>
T GetTypedValue(const PXR_NS::HdContainerDataSourceHandle &container,
                const PXR_NS::TfToken &name,
                const T &fallback = T())
{
  if (!container) {
    return fallback;
  }
  const auto base = container->Get(name);
  if (const auto typed = PXR_NS::HdTypedSampledDataSource<T>::Cast(base)) {
    return typed->GetTypedValue(0.0f);
  }
  if (const auto sampled = PXR_NS::HdSampledDataSource::Cast(base)) {
    PXR_NS::VtValue v = sampled->GetValue(0.0f);
    if (v.IsHolding<T>()) {
      return v.UncheckedGet<T>();
    }
  }
  return fallback;
}

/* Karma light setting `name` = "inputs:karma:light:<x>", or the older "karma:light:<x>" outside
 * the inputs namespace (Houdini's shipped USD scenes), which Karma reads too. The old name goes
 * first: with KarmaLightAPI applied, the inputs: name always has a value (the schema fallback). */
template<typename T>
T GetKarmaLightValue(const PXR_NS::HdContainerDataSourceHandle &light,
                     const PXR_NS::TfToken &name,
                     const T &fallback = T())
{
  const PXR_NS::TfToken old(name.GetString().substr(sizeof("inputs:") - 1));
  return GetTypedValue<T>(light, old, GetTypedValue<T>(light, name, fallback));
}

/* Whether the value changes over these motion times. Not without a value or times. */
bool MovesOver(const PXR_NS::HdSampledDataSourceHandle &ds, const std::vector<float> &times);

/* Sample a typed data source over the shutter into `out`. */
template<typename T, unsigned int Capacity>
void SampleTyped(const typename PXR_NS::HdTypedSampledDataSource<T>::Handle &ds,
                 float shutterOpen,
                 float shutterClose,
                 PXR_NS::HdTimeSampleArray<T, Capacity> *out)
{
  if (!ds) {
    out->Resize(0);
    return;
  }
  std::vector<float> times;
  const bool hasSamples = ds->GetContributingSampleTimesForInterval(
      shutterOpen, shutterClose, &times);
  if (!hasSamples || times.empty()) {
    out->Resize(1);
    out->times[0] = 0.0f;
    out->values[0] = ds->GetTypedValue(0.0f);
    return;
  }
  out->Resize(times.size());
  for (size_t i = 0; i < times.size(); ++i) {
    out->times[i] = times[i];
    out->values[i] = ds->GetTypedValue(times[i]);
  }
}

/* Frames per second of the scene globals (Houdini's frame rate or the stage's time codes per
 * second), which velocities and ages in seconds use. 24 when missing or not positive. */
double GetFrameRate(const PXR_NS::HdRenderIndex &renderIndex);

/* Read a primvar's value at shutter offset 0. */
PXR_NS::VtValue ReadPrimvar(const PXR_NS::HdPrimvarsSchema &primvars, const PXR_NS::TfToken &name);

/* Read a primvar's interpolation. */
PXR_NS::HdInterpolation ReadPrimvarInterpolation(const PXR_NS::HdPrimvarsSchema &primvars,
                                                 const PXR_NS::TfToken &name);

/* Read a primvar's role token. */
PXR_NS::TfToken ReadPrimvarRole(const PXR_NS::HdPrimvarsSchema &primvars,
                                const PXR_NS::TfToken &name);

/* Enumerate primvar names whose interpolation matches. */
PXR_NS::TfTokenVector PrimvarNamesAtInterpolation(const PXR_NS::HdPrimvarsSchema &primvars,
                                                  PXR_NS::HdInterpolation interpolation);

/* Primvar value as a float, float2, float3 or float4 array (scalars become 1-element arrays), or
 * empty for values without a float conversion, like matrices and strings. */
PXR_NS::VtValue PrimvarAsFloats(const PXR_NS::VtValue &value);

/* Float array primvar value as float2 array, dropping or zero-filling components. */
PXR_NS::VtVec2fArray PrimvarAsFloat2(const PXR_NS::VtValue &value);

/* The primvar Cycles uses as the UV map: "st", else "uv", else the first texture coordinate. */
PXR_NS::TfToken FindUVPrimvar(const PXR_NS::HdPrimvarsSchema &primvars);

/* Standard attribute of a primvar: the UV map, displayColor (or Cd without a displayColor) as the
 * vertex color, and names that shaders request as volume standard attributes (color, density). */
CCL_NS::AttributeStandard PrimvarStandard(const PXR_NS::HdPrimvarsSchema &primvars,
                                          const PXR_NS::TfToken &name,
                                          const PXR_NS::TfToken &uvName);

/* Attribute names a primvar is exported as, only those that shaders request: its own name (also
 * when its standard attribute is requested), its Houdini name or USD name (Cd and displayColor,
 * Alpha, uv, v, accel) when no primvar has that name, and its name with a "primvars:" prefix. */
std::vector<CCL_NS::ustring> RequestedPrimvarNames(CCL_NS::Geometry *geom,
                                                   CCL_NS::Scene *scene,
                                                   const PXR_NS::HdPrimvarsSchema &primvars,
                                                   const PXR_NS::TfToken &name,
                                                   CCL_NS::AttributeStandard std);

/* Same, with `hasPrimvar` telling which primvar names exist. */
std::vector<CCL_NS::ustring> RequestedPrimvarNames(
    CCL_NS::Geometry *geom,
    CCL_NS::Scene *scene,
    const std::function<bool(const PXR_NS::TfToken &)> &hasPrimvar,
    const PXR_NS::TfToken &name,
    CCL_NS::AttributeStandard std);

/* Set an object attribute (replacing one of the same name) from a 1-element float array primvar
 * value. Shaders read it when the geometry has no attribute of that name. */
void SetObjectAttribute(CCL_NS::Object *object,
                        const CCL_NS::ustring &name,
                        const PXR_NS::VtValue &value);

/* Same, from `width` (1 to 4) floats, at each of the motion `steps` with the center first. */
void SetObjectAttribute(CCL_NS::Object *object,
                        const CCL_NS::ustring &name,
                        size_t width,
                        const float *data,
                        int steps = 1);

/* Convert a float array primvar value to a Cycles attribute, if it has the attribute's size.
 * With `dropExtraValues`, values after the attribute's size are left out. */
void ApplyPrimvars(CCL_NS::AttributeSet &attributes,
                   const CCL_NS::ustring &name,
                   PXR_NS::VtValue value,
                   CCL_NS::AttributeElement elem,
                   CCL_NS::AttributeStandard std,
                   bool dropExtraValues = false);

/* Radiance of a light before its filters, its size and its shape: color times 2^exposure times
 * intensity. With `temperature`, also times the color temperature, for lights that have no
 * Blackbody node for it. The defaults for a null container. Called with the scene locked. */
CCL_NS::float3 LightRadiance(const PXR_NS::HdContainerDataSourceHandle &light,
                             CCL_NS::Scene *scene,
                             bool temperature = true);

/* Ray visibility of a light: Cycles' ray settings of the light ("inputs:cycles:light:visible_*"),
 * else Karma's light Contributions for diffuse, glossy, transmission and volume scatter rays, and
 * for the camera USD's visibleInPrimaryRay, then Karma's Render Light Geometry, then `camera`. */
unsigned int LightRayVisibility(const PXR_NS::HdContainerDataSourceHandle &light,
                                bool camera = false);

/* Whether a light is part of the shadow catcher's image without objects
 * ("inputs:cycles:light:is_shadow_catcher"). Off, all its light on a catcher is added light. */
bool LightIsShadowCatcher(const PXR_NS::HdContainerDataSourceHandle &light);

/* The Cycles light group of a light, else Karma's LPE tag (`isTag` true, also when that is empty):
 * light path expressions name tags as light groups. */
std::string LightGroupName(const PXR_NS::HdContainerDataSourceHandle &light,
                           bool *isTag = nullptr);

/* Shadow color of a light for the kernel (Object Shadow Color) from UsdLux shadow:color, black
 * being a regular shadow. With shadow:enable off: white, which is exactly no shadow (also with
 * MIS, unlike Cast Shadow off). Warns once about shadow:falloff, and about shadow:distance
 * unless `withShadowDistance` (the caller maps it with LightShadowDistance). */
CCL_NS::float3 LightShadowColor(const PXR_NS::HdContainerDataSourceHandle &light,
                                const PXR_NS::SdfPath &id,
                                bool withShadowDistance = false);

/* Cycles Light Shadow Distance of UsdLux shadow:distance: only blockers this close cast shadows.
 * FLT_MAX (all blockers) unless 0 or more, Karma's -1 default being no limit. */
float LightShadowDistance(const PXR_NS::HdContainerDataSourceHandle &light);

/* Paths of the light filters of a light ("light:filters", HdTokens->filters), in order. */
PXR_NS::SdfPathVector LightFilterPaths(const PXR_NS::HdContainerDataSourceHandle &light);

/* Cycles ray visibility of Karma's object Render Visibility ("karma:object:rendervisibility"):
 * ray types (primary, shadow, diffuse, reflect, refract, volume, sss) or "*" combined with "|"
 * (or), "&" (and) and a "-" or "!" prefix (not), e.g. "-shadow" or "primary|shadow"; empty is
 * invisible to all rays. The result has the camera, shadow, diffuse, glossy, transmission and
 * volume scatter bits. */
unsigned int KarmaRenderVisibility(const std::string &pattern);

/* Cycles nested dielectric priority of Karma's Dielectric Priority (karma:object:dielectricpriority,
 * karma:dielectricpriority): Karma's 0 is the highest and larger numbers are lower, Cycles' larger
 * numbers are higher and 0 is none. Karma 999 and above all become the lowest priority 1. */
inline int KarmaDielectricPriority(const int priority)
{
  return std::max(1, 1000 - priority);
}

/* The .rat file or op: path that ResolveImageFile() made `filename` from, else `filename`: file
 * rules and formats go by the name in the scene. */
std::string ImageFileSource(const std::string &filename);

/* Karma's Velocity Blur (karma:object:vblur, karma:object:instance_vblur): 0 none, 1 velocity,
 * 2 acceleration blur, from the menu index (geometry settings) or its label (render settings);
 * -1 when empty or unknown. */
int VelocityBlurMode(const PXR_NS::VtValue &value);

/* Cycles curve shape (CurveShapeType) of the scene for Karma's Render Curves As
 * (karma:object:curve_style) as a render setting, from the menu index or its label like
 * VelocityBlurMode: Flat Ribbons are ribbons, Rounded Curves, Oriented Ribbons and USD Default
 * Behaviour are 3D curves (curves without their own style take it per object, which has oriented
 * ribbons). -1 when empty or unknown. */
int KarmaCurveShape(const PXR_NS::VtValue &value);

/* The same for curves, which have oriented ribbons: Oriented Ribbons, and USD Default Behaviour
 * with normals, are ribbons facing the normals (`oriented`; without normals, the object's +Z
 * axis, like Karma). */
int KarmaCurveShape(const PXR_NS::VtValue &value, bool hasNormals, bool &oriented);

/* Whether Karma's Render Curves As is Flat Ribbons, which shade flat (not rounded). */
bool KarmaFlatRibbons(const PXR_NS::VtValue &value);

/* Cycles point shape of Karma's Render Points As (karma:object:point_style), from the menu index
 * or its label: Discs face the ray, Oriented Discs their normals (without normals they face the
 * ray, warned once per prim `id`), the rest are spheres. */
CCL_NS::PointShapeType KarmaPointShape(const PXR_NS::VtValue &value,
                                       bool hasNormals,
                                       const PXR_NS::SdfPath &id);

/* Karma's Width Scale of point and curve widths (constant "karma:object:width_scale"), 1 when
 * not authored, at least 0. */
float KarmaWidthScale(const PXR_NS::HdPrimvarsSchema &primvars);

/* Warns once per prim `id` (once without one, for render settings) for each Karma object setting
 * without a Cycles counterpart, when it is not at Karma's default: Cull Backface
 * (karma:object:cull_backface). Thinwall at Refract Limit
 * (karma:object:thinwallatrefractlimit) warns when authored on a prim, Cycles' being a render
 * setting. Other settings are ignored. Returns whether the value is such a setting. */
bool WarnUnsupportedKarmaSetting(const PXR_NS::TfToken &name,
                                 const PXR_NS::VtValue &value,
                                 const PXR_NS::SdfPath &id = PXR_NS::SdfPath());
/* The settings it warns about, which change no object. */
bool IsUnsupportedKarmaSetting(const PXR_NS::TfToken &name);

/* Cycles trace set bits (Object::trace_set_membership, trace_set_mask of the AO, Bevel and Raycast
 * nodes) of Karma trace set names: a string, token or array of them, each a list separated by
 * spaces or commas. Each new name takes the next bit, "*" and no name are 0 (no set). Past 31
 * names the others are ignored, warned once. */
unsigned int KarmaTraceSetBits(const PXR_NS::VtValue &names);

/* A file inside a USDZ package (the resolved path of a packaged texture or IES profile,
 * "scene.usdz[maps/a.exr]"), which OpenImageIO cannot open: the file read through the asset
 * resolver and written once to a cache directory, with the same file name (format and color space
 * rules key on it). A <UDIM> or <UVTILE> name writes every tile found in the package and gives the
 * pattern of the copies. Other file names, and files that fail to read, are returned as they
 * are. Thread safe. */
std::string ResolvePackagedFile(const std::string &filename);

/* An image file as OpenImageIO can open it: ResolvePackagedFile(), then ResolveHoudiniImage()
 * (houdini_image.h) in builds with Houdini's image library. Thread safe. */
std::string ResolveImageFile(const std::string &filename);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
