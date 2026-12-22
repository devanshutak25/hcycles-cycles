/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/util.h"
#ifdef WITH_HOUDINI_IMAGES
#  include "hydra/houdini_image.h"
#endif
#include "hydra/material.h"
#include "kernel/svm/math_util.h"
#include "kernel/types.h"
#include "scene/attribute.h"
#include "scene/geometry.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "util/colorspace.h"
#include "util/md5.h"

#include <pxr/base/gf/half.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/base/vt/array.h>
#include <pxr/imaging/hd/light.h>
#include <pxr/imaging/hd/primvarSchema.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/sceneGlobalsSchema.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/usd/ar/asset.h>
#include <pxr/usd/ar/packageUtils.h>
#include <pxr/usd/ar/resolvedPath.h>
#include <pxr/usd/ar/resolver.h>

#include <OpenImageIO/filesystem.h>

#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>

HDCYCLES_NAMESPACE_OPEN_SCOPE

static thread_local const HdSceneIndexBase *t_sceneIndex = nullptr;

ScopedSceneIndex::ScopedSceneIndex(const HdSceneIndexBase *sceneIndex)
    : _previous(std::exchange(t_sceneIndex, sceneIndex))
{
}

ScopedSceneIndex::~ScopedSceneIndex()
{
  t_sceneIndex = _previous;
}

HdSceneIndexPrim GetPrim(HdSceneDelegate *delegate, const SdfPath &id)
{
  if (!delegate) {
    return t_sceneIndex ? t_sceneIndex->GetPrim(id) : HdSceneIndexPrim();
  }
  HdSceneIndexBaseRefPtr si = delegate->GetRenderIndex().GetTerminalSceneIndex();
  if (!si) {
    return {};
  }
  return si->GetPrim(id);
}

bool MovesOver(const HdSampledDataSourceHandle &ds, const std::vector<float> &times)
{
  std::vector<float> sampleTimes;
  return ds && !times.empty() &&
         ds->GetContributingSampleTimesForInterval(times.front(), times.back(), &sampleTimes);
}

double GetFrameRate(const HdRenderIndex &renderIndex)
{
  const HdDoubleDataSourceHandle ds = HdSceneGlobalsSchema::GetFromSceneIndex(
                                          renderIndex.GetTerminalSceneIndex())
                                          .GetTimeCodesPerSecond();
  const double fps = ds ? ds->GetTypedValue(0.0f) : 0.0;
  return fps > 0.0 ? fps : 24.0;
}

VtValue ReadPrimvar(const HdPrimvarsSchema &primvars, const TfToken &name)
{
  if (!primvars) {
    return {};
  }
  HdSampledDataSourceHandle ds = primvars.GetPrimvar(name).GetFlattenedPrimvarValue();
  return ds ? ds->GetValue(0.0f) : VtValue();
}

HdInterpolation ReadPrimvarInterpolation(const HdPrimvarsSchema &primvars, const TfToken &name)
{
  if (!primvars) {
    return HdInterpolationCount;
  }
  HdTokenDataSourceHandle ds = primvars.GetPrimvar(name).GetInterpolation();
  if (!ds) {
    return HdInterpolationCount;
  }
  const TfToken token = ds->GetTypedValue(0.0f);
  if (token == HdPrimvarSchemaTokens->constant) {
    return HdInterpolationConstant;
  }
  if (token == HdPrimvarSchemaTokens->uniform) {
    return HdInterpolationUniform;
  }
  if (token == HdPrimvarSchemaTokens->varying) {
    return HdInterpolationVarying;
  }
  if (token == HdPrimvarSchemaTokens->vertex) {
    return HdInterpolationVertex;
  }
  if (token == HdPrimvarSchemaTokens->faceVarying) {
    return HdInterpolationFaceVarying;
  }
  if (token == HdPrimvarSchemaTokens->instance) {
    return HdInterpolationInstance;
  }
  return HdInterpolationCount;
}

TfToken ReadPrimvarRole(const HdPrimvarsSchema &primvars, const TfToken &name)
{
  if (!primvars) {
    return {};
  }
  HdTokenDataSourceHandle ds = primvars.GetPrimvar(name).GetRole();
  return ds ? ds->GetTypedValue(0.0f) : TfToken();
}

TfTokenVector PrimvarNamesAtInterpolation(const HdPrimvarsSchema &primvars,
                                          HdInterpolation interpolation)
{
  TfTokenVector result;
  if (!primvars) {
    return result;
  }
  for (const TfToken &name : primvars.GetPrimvarNames()) {
    if (ReadPrimvarInterpolation(primvars, name) == interpolation) {
      result.push_back(name);
    }
  }
  return result;
}

static float ComponentAsFloat(const char *data, const HdType type)
{
  switch (type) {
    case HdTypeBool:
      return *reinterpret_cast<const bool *>(data) ? 1.0f : 0.0f;
    case HdTypeUInt8:
      return float(*reinterpret_cast<const uint8_t *>(data));
    case HdTypeUInt16:
      return float(*reinterpret_cast<const uint16_t *>(data));
    case HdTypeInt8:
      return float(*reinterpret_cast<const int8_t *>(data));
    case HdTypeInt16:
      return float(*reinterpret_cast<const int16_t *>(data));
    case HdTypeInt32:
      return float(*reinterpret_cast<const int32_t *>(data));
    case HdTypeUInt32:
      return float(*reinterpret_cast<const uint32_t *>(data));
    case HdTypeFloat:
      return *reinterpret_cast<const float *>(data);
    case HdTypeDouble:
      return float(*reinterpret_cast<const double *>(data));
    case HdTypeHalfFloat:
      return float(*reinterpret_cast<const GfHalf *>(data));
    default:
      return 0.0f;
  }
}

VtValue PrimvarAsFloats(const VtValue &value)
{
  if (value.IsHolding<VtFloatArray>() || value.IsHolding<VtVec2fArray>() ||
      value.IsHolding<VtVec3fArray>() || value.IsHolding<VtVec4fArray>())
  {
    return value;
  }
  if (value.IsHolding<VtBoolArray>()) {
    /* Hydra has no tuple type for bool arrays. */
    const VtBoolArray &bools = value.UncheckedGet<VtBoolArray>();
    VtFloatArray result(bools.size());
    std::transform(bools.begin(), bools.end(), result.begin(), [](bool b) { return float(b); });
    return VtValue(std::move(result));
  }
  if (value.IsHolding<VtInt64Array>()) {
    /* Nor for int64 arrays, like the ids of USD points. */
    const VtInt64Array &ints = value.UncheckedGet<VtInt64Array>();
    VtFloatArray result(ints.size());
    std::transform(ints.begin(), ints.end(), result.begin(), [](int64_t i) { return float(i); });
    return VtValue(std::move(result));
  }

  /* Scalars have a count of 1, so they become 1-element arrays like constant array primvars. */
  const HdTupleType tupleType = HdGetValueTupleType(value);
  const char *data = static_cast<const char *>(HdGetValueData(value));
  if (!data || tupleType.type == HdTypeInvalid) {
    return {}; /* Strings, tokens and types Hydra does not know, like int64. */
  }
  const HdType componentType = HdGetComponentType(tupleType.type);
  const size_t numComponents = HdGetComponentCount(tupleType.type);
  if (numComponents < 1 || numComponents > 4 || componentType == HdTypeInt32_2_10_10_10_REV) {
    return {}; /* Matrices and packed normals. */
  }

  const size_t stride = HdDataSizeOfType(componentType);
  const auto convert = [&](auto array) {
    float *result = reinterpret_cast<float *>(array.data());
    for (size_t i = 0; i < tupleType.count * numComponents; ++i) {
      result[i] = ComponentAsFloat(data + i * stride, componentType);
    }
    return VtValue(std::move(array));
  };
  switch (numComponents) {
    case 1:
      return convert(VtFloatArray(tupleType.count));
    case 2:
      return convert(VtVec2fArray(tupleType.count));
    case 3:
      return convert(VtVec3fArray(tupleType.count));
    default:
      return convert(VtVec4fArray(tupleType.count));
  }
}

VtVec2fArray PrimvarAsFloat2(const VtValue &value)
{
  const HdTupleType tupleType = HdGetValueTupleType(value);
  const size_t numComponents = HdGetComponentCount(tupleType.type);
  const float *data = static_cast<const float *>(HdGetValueData(value));
  VtVec2fArray result(tupleType.count, GfVec2f(0.0f));
  for (size_t i = 0; i < result.size(); ++i) {
    for (size_t c = 0; c < std::min<size_t>(numComponents, 2); ++c) {
      result[i][c] = data[i * numComponents + c];
    }
  }
  return result;
}

TfToken FindUVPrimvar(const HdPrimvarsSchema &primvars)
{
  static const TfToken st("st"), uv("uv");
  if (primvars.GetPrimvar(st)) {
    return st;
  }
  if (primvars.GetPrimvar(uv)) {
    return uv;
  }
  for (const TfToken &name : primvars.GetPrimvarNames()) {
    if (ReadPrimvarRole(primvars, name) == HdPrimvarRoleTokens->textureCoordinate) {
      return name;
    }
  }
  return {};
}

AttributeStandard PrimvarStandard(const HdPrimvarsSchema &primvars,
                                  const TfToken &name,
                                  const TfToken &uvName)
{
  static const TfToken Cd("Cd");
  if (name == uvName) {
    return ATTR_STD_UV;
  }
  if (name == HdTokens->displayColor ||
      (name == Cd && !primvars.GetPrimvar(HdTokens->displayColor)))
  {
    return ATTR_STD_VERTEX_COLOR;
  }
  /* The Attribute node requests these names as standard attributes. */
  const AttributeStandard std = Attribute::name_standard(ustring(name.GetString()));
  return (std >= ATTR_STD_VOLUME_DENSITY && std <= ATTR_STD_VOLUME_VELOCITY) ? std : ATTR_STD_NONE;
}

std::vector<ustring> RequestedPrimvarNames(Geometry *geom,
                                           Scene *scene,
                                           const HdPrimvarsSchema &primvars,
                                           const TfToken &name,
                                           const AttributeStandard std)
{
  return RequestedPrimvarNames(
      geom,
      scene,
      [&](const TfToken &primvarName) { return bool(primvars.GetPrimvar(primvarName)); },
      name,
      std);
}

std::vector<ustring> RequestedPrimvarNames(Geometry *geom,
                                           Scene *scene,
                                           const std::function<bool(const TfToken &)> &hasPrimvar,
                                           const TfToken &name,
                                           const AttributeStandard std)
{
  /* Houdini SOP Import renames these attributes to the USD names. */
  static const std::pair<TfToken, TfToken> aliases[] = {
      {HdTokens->displayColor, TfToken("Cd")},
      {HdTokens->displayOpacity, TfToken("Alpha")},
      {TfToken("st"), TfToken("uv")},
      {HdTokens->velocities, TfToken("v")},
      {HdTokens->accelerations, TfToken("accel")},
  };

  std::vector<ustring> names;
  const ustring ownName(name.GetString());
  if (geom->need_attribute(scene, ownName) || geom->need_attribute(scene, std)) {
    names.push_back(ownName);
  }
  for (const auto &[usdName, houdiniName] : aliases) {
    const TfToken alias = (name == usdName)     ? houdiniName :
                          (name == houdiniName) ? usdName :
                                                  TfToken();
    if (!alias.IsEmpty() && !hasPrimvar(alias) &&
        geom->need_attribute(scene, ustring(alias.GetString())))
    {
      names.emplace_back(alias.GetString());
    }
  }
  const ustring prefixedName("primvars:" + name.GetString());
  if (geom->need_attribute(scene, prefixedName)) {
    names.push_back(prefixedName);
  }
  return names;
}

void SetObjectAttribute(Object *object, const ustring &name, const VtValue &value)
{
  if (value.GetArraySize() != 1) {
    return;
  }
  SetObjectAttribute(object,
                     name,
                     HdGetComponentCount(HdGetValueTupleType(value).type),
                     static_cast<const float *>(HdGetValueData(value)));
}

void SetObjectAttribute(Object *object, const ustring &name, size_t width, const float *data)
{
  static const TypeDesc types[] = {TypeFloat, TypeFloat2, TypeVector, TypeFloat4};
  const ParamValue param(name, types[width - 1], 1, data);

  for (ParamValue &attribute : object->attributes) {
    if (attribute.name() == name) {
      attribute = param;
      return;
    }
  }
  object->attributes.push_back(param);
}

void ApplyPrimvars(AttributeSet &attributes,
                   const ustring &name,
                   VtValue value,
                   AttributeElement elem,
                   AttributeStandard std,
                   const bool dropExtraValues)
{
  /* Wrong counts would overflow or underfill the attribute, e.g. Houdini array attributes or
   * cubic curve varying data. */
  const size_t expected = Attribute::element_size(attributes.geometry, elem, attributes.prim);
  if (value.GetArraySize() != expected && !(dropExtraValues && value.GetArraySize() > expected)) {
    TF_WARN(
        "Primvar %s has %zu values, expected %zu", name.c_str(), value.GetArraySize(), expected);
    return;
  }

  const void *data = HdGetValueData(value);
  size_t size = expected;

  const HdType valueType = HdGetValueTupleType(value).type;

  TypeDesc attrType = CCL_NS::TypeUnknown;
  switch (valueType) {
    case HdTypeFloat:
      attrType = CCL_NS::TypeFloat;
      size *= sizeof(float);
      break;
    case HdTypeFloatVec2:
      attrType = CCL_NS::TypeFloat2;
      size *= sizeof(float2);
      static_assert(sizeof(GfVec2f) == sizeof(float2));
      break;
    case HdTypeFloatVec3: {
      const auto &valueData = value.Get<VtVec3fArray>();

      if (elem & ATTR_ELEMENT_IS_NORMAL) {
        attrType = CCL_NS::TypeNormal;

        VtArray<packed_normal> valueConverted;
        valueConverted.reserve(size);
        for (size_t i = 0; i < size; ++i) {
          const GfVec3f &vec = valueData[i];
          valueConverted.push_back(packed_normal(make_float3(vec[0], vec[1], vec[2])));
        }
        size *= sizeof(packed_normal);
        data = valueConverted.data();
        value = std::move(valueConverted);
      }
      else {
        attrType = CCL_NS::TypeVector;
        size *= sizeof(packed_float3);
        static_assert(sizeof(GfVec3f) == sizeof(packed_float3));
      }
      break;
    }
    case HdTypeFloatVec4:
      attrType = CCL_NS::TypeFloat4;
      size *= sizeof(float4);
      static_assert(sizeof(GfVec4f) == sizeof(float4));
      break;
    default:
      TF_WARN("Unsupported attribute type %d", static_cast<int>(valueType));
      return;
  }

  Attribute *const attr = attributes.add(name, attrType, elem);
  attr->std = std;

  assert(size == attr->data_sizeof() * attr->size);
  std::memcpy(attr->data_for_write(), data, size);
}

float3 LightRadiance(const HdContainerDataSourceHandle &light,
                     Scene *scene,
                     const bool temperature)
{
  const GfVec3f color = GetTypedValue<GfVec3f>(light, HdLightTokens->color, GfVec3f(1.0f));
  float3 radiance = make_float3(color[0], color[1], color[2]);
  radiance *= exp2f(GetTypedValue<float>(light, HdLightTokens->exposure, 0.0f));
  radiance *= GetTypedValue<float>(light, HdLightTokens->intensity, 1.0f);
  if (temperature && GetTypedValue<bool>(light, HdLightTokens->enableColorTemperature, false)) {
    const float kelvin = GetTypedValue<float>(light, HdLightTokens->colorTemperature, 6500.0f);
    /* As BlackbodyNode::constant_fold. */
    radiance *= max(
        scene->shader_manager->rec709_to_scene_linear(svm_math_blackbody_color_rec709(kelvin)),
        zero_float3());
  }
  return radiance;
}

float3 LightShadowColor(const HdContainerDataSourceHandle &light,
                        const SdfPath &id,
                        const bool withShadowDistance)
{
  if (!withShadowDistance && LightShadowDistance(light) != FLT_MAX) {
    MaterialWarning("Light " + id.GetString() +
                        ": shadow distance is not supported on geometry and cylinder lights, "
                        "shadows are unlimited",
                    id.GetString() + "\nshadow distance");
  }
  /* -1 is no falloff. */
  if (GetTypedValue<float>(light, HdLightTokens->shadowFalloff, -1.0f) > 0.0f) {
    MaterialWarning("Light " + id.GetString() +
                        ": shadow falloff is not supported, shadows do not fade with distance",
                    id.GetString() + "\nshadow falloff");
  }
  if (!GetTypedValue<bool>(light, HdLightTokens->shadowEnable, true)) {
    return one_float3();
  }
  const GfVec3f color = GetTypedValue<GfVec3f>(light, HdLightTokens->shadowColor, GfVec3f(0.0f));
  return max(make_float3(color[0], color[1], color[2]), zero_float3());
}

float LightShadowDistance(const HdContainerDataSourceHandle &light)
{
  /* -1 is no limit. */
  const float distance = GetTypedValue<float>(light, HdLightTokens->shadowDistance, -1.0f);
  return distance >= 0.0f ? distance : FLT_MAX;
}

SdfPathVector LightFilterPaths(const HdContainerDataSourceHandle &light)
{
  const HdSampledDataSourceHandle ds = light ? HdSampledDataSource::Cast(
                                                   light->Get(HdTokens->filters)) :
                                               nullptr;
  const VtValue value = ds ? ds->GetValue(0.0f) : VtValue();
  if (value.IsHolding<SdfPathVector>()) {
    return value.UncheckedGet<SdfPathVector>();
  }
  if (value.IsHolding<VtArray<SdfPath>>()) {
    const VtArray<SdfPath> &paths = value.UncheckedGet<VtArray<SdfPath>>();
    return SdfPathVector(paths.begin(), paths.end());
  }
  return {};
}

static bool KarmaRayVisible(const std::string &pattern, const std::string &ray)
{
  const auto trim = [](std::string text) {
    const size_t begin = text.find_first_not_of(" \t");
    const size_t end = text.find_last_not_of(" \t");
    return begin == std::string::npos ? std::string() : text.substr(begin, end - begin + 1);
  };
  /* An empty expression makes the object unrenderable, like in Karma. */
  if (trim(pattern).empty()) {
    return false;
  }
  /* Alternatives ("|") of terms that must all hold ("&"). */
  size_t start = 0;
  while (start <= pattern.size()) {
    const size_t bar = std::min(pattern.find('|', start), pattern.size());
    const std::string alternative = pattern.substr(start, bar - start);
    bool all = true;
    size_t termStart = 0;
    while (termStart <= alternative.size()) {
      const size_t amp = std::min(alternative.find('&', termStart), alternative.size());
      std::string term = trim(alternative.substr(termStart, amp - termStart));
      bool negate = false;
      while (!term.empty() && (term[0] == '-' || term[0] == '!' || term[0] == '+')) {
        negate ^= term[0] != '+';
        term = trim(term.substr(1));
      }
      const bool match = term == "*" || term == ray;
      all = all && (negate ? !match : match);
      termStart = amp + 1;
    }
    if (all) {
      return true;
    }
    start = bar + 1;
  }
  return false;
}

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
      /* No conversion: right only when scene linear is Rec.709. */
      if (std::string(ColorSpaceManager::get_scene_linear_interop_id()) != colorSpace) {
        static std::once_flag warned;
        std::call_once(warned, [] {
          TF_WARN("Image color space lin_rec709_scene is not in the OpenColorIO configuration, "
                  "whose scene linear is not Rec.709: read as scene linear");
        });
      }
      return u_colorspace_scene_linear;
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
        TF_WARN("Image color space %s is not in the OpenColorIO configuration: read as scene "
                "linear",
                colorSpace.c_str());
      }
    }
  }
  return ustring(colorSpace);
}

unsigned int KarmaRenderVisibility(const std::string &pattern)
{
  static const std::pair<const char *, unsigned int> rays[] = {
      {"primary", PATH_RAY_VISIBILITY_CAMERA},
      {"shadow", PATH_RAY_VISIBILITY_SHADOW},
      {"diffuse", PATH_RAY_VISIBILITY_DIFFUSE},
      {"reflect", PATH_RAY_VISIBILITY_GLOSSY},
      {"refract", PATH_RAY_VISIBILITY_TRANSMIT},
      {"volume", PATH_RAY_VISIBILITY_VOLUME_SCATTER},
  };
  unsigned int visibility = 0;
  for (const auto &[ray, bit] : rays) {
    if (KarmaRayVisible(pattern, ray)) {
      visibility |= bit;
    }
  }
  return visibility;
}

/* Index of a Karma menu setting from the index (geometry settings) or its label (render
 * settings), -1 when empty or unknown. */
static int KarmaMenuIndex(const VtValue &value, const std::initializer_list<const char *> labels)
{
  if (value.IsHolding<TfToken>() || value.IsHolding<std::string>()) {
    const std::string label = value.IsHolding<TfToken>() ?
                                  value.UncheckedGet<TfToken>().GetString() :
                                  value.UncheckedGet<std::string>();
    const auto it = std::find(labels.begin(), labels.end(), label);
    return it == labels.end() ? -1 : int(it - labels.begin());
  }
  const int index = VtValue::Cast<int>(value).GetWithDefault(-1);
  return index >= 0 && index < int(labels.size()) ? index : -1;
}

int VelocityBlurMode(const VtValue &value)
{
  return KarmaMenuIndex(value, {"No Velocity Blur", "Velocity Blur", "Acceleration Blur"});
}

/* Once per prim and setting (MaterialWarning keys), or once per process without a prim. */
static void KarmaObjectWarning(const SdfPath &id, const char *setting, const std::string &message)
{
  if (id.IsEmpty()) {
    MaterialWarning(message);
  }
  else {
    MaterialWarning("Object " + id.GetString() + ": " + message,
                    id.GetString() + "\n" + setting);
  }
}

static int KarmaCurveStyle(const VtValue &value)
{
  return KarmaMenuIndex(
      value, {"Flat Ribbons", "Rounded Curves", "Oriented Ribbons", "USD Default Behaviour"});
}

int KarmaCurveShape(const VtValue &value)
{
  const int style = KarmaCurveStyle(value);
  return style == 0 ? CURVE_RIBBON : style > 0 ? CURVE_THICK : -1;
}

bool KarmaFlatRibbons(const VtValue &value)
{
  return KarmaCurveStyle(value) == 0;
}

int KarmaCurveShape(const VtValue &value, const bool hasNormals, bool &oriented)
{
  const int style = KarmaCurveStyle(value);
  oriented = style == 2 || (style == 3 && hasNormals);
  return (style == 0 || oriented) ? CURVE_RIBBON : style > 0 ? CURVE_THICK : -1;
}

PointShapeType KarmaPointShape(const VtValue &value, const bool hasNormals, const SdfPath &id)
{
  const int style = KarmaMenuIndex(value, {"Discs", "Spheres", "Oriented Discs"});
  if (style == 2 && !hasNormals) {
    KarmaObjectWarning(id,
                       "point_style",
                       "Karma Render Points As Oriented Discs needs normals: rendered as discs "
                       "facing the ray");
  }
  return style == 0 ? POINT_DISC :
         style == 2 ? (hasNormals ? POINT_DISC_ORIENTED : POINT_DISC) :
                      POINT_SPHERE;
}

float KarmaWidthScale(const HdPrimvarsSchema &primvars)
{
  static const TfToken widthScale("karma:object:width_scale");
  return std::max(
      VtValue::Cast<float>(ReadPrimvar(primvars, widthScale)).GetWithDefault(1.0f), 0.0f);
}

static const TfToken &KarmaCullBackface()
{
  static const TfToken name("karma:object:cull_backface");
  return name;
}

static const TfToken &KarmaThinWallAtLimit()
{
  static const TfToken name("karma:object:thinwallatrefractlimit");
  return name;
}

bool IsUnsupportedKarmaSetting(const TfToken &name)
{
  return name == KarmaCullBackface() || name == KarmaThinWallAtLimit();
}

bool WarnUnsupportedKarmaSetting(const TfToken &name, const VtValue &value, const SdfPath &id)
{
  if (name == KarmaCullBackface() &&
      KarmaMenuIndex(value, {"Off", "Cull Backface", "Cull Frontface"}) > 0)
  {
    KarmaObjectWarning(id, "cull_backface", "Karma Cull Backface is not supported: ignored");
    return true;
  }
  if (name == KarmaThinWallAtLimit() && !value.IsEmpty() && !id.IsEmpty()) {
    KarmaObjectWarning(id,
                       "thinwallatrefractlimit",
                       "Karma Thinwall at Refract Limit per object is not supported: the render "
                       "setting applies to all objects");
    return true;
  }
  return false;
}

unsigned int KarmaTraceSetBits(const VtValue &names)
{
  std::vector<std::string> lists;
  if (names.IsHolding<std::string>()) {
    lists.push_back(names.UncheckedGet<std::string>());
  }
  else if (names.IsHolding<TfToken>()) {
    lists.push_back(names.UncheckedGet<TfToken>().GetString());
  }
  else if (names.IsHolding<VtStringArray>()) {
    lists.assign(names.UncheckedGet<VtStringArray>().begin(),
                 names.UncheckedGet<VtStringArray>().end());
  }
  else if (names.IsHolding<VtTokenArray>()) {
    for (const TfToken &list : names.UncheckedGet<VtTokenArray>()) {
      lists.push_back(list.GetString());
    }
  }

  /* Material and rprim syncs run in parallel. The bits of a name stay the same for the process,
   * so shaders and objects agree whatever syncs first.
   * shortcut: names are never freed, 31 for the process; free them per session if users run out. */
  static std::mutex mutex;
  static std::unordered_map<std::string, unsigned int> bits;
  unsigned int mask = 0;
  for (const std::string &list : lists) {
    for (const std::string &name : TfStringTokenize(list, " \t,")) {
      if (name == "*") {
        continue;
      }
      const std::lock_guard lock(mutex);
      auto it = bits.find(name);
      if (it == bits.end()) {
        if (bits.size() >= 31) {
          MaterialWarning("More than 31 Karma trace sets: " + name + " and later sets are ignored",
                          "karma trace sets");
          continue;
        }
        it = bits.emplace(name, 1u << bits.size()).first;
      }
      mask |= it->second;
    }
  }
  return mask;
}

/* Diffuse, glossy, transmission and volume scatter ray visibility of a light from Karma's light
 * Contributions ("inputs:karma:light:contribs", components diffuse, reflect, coat, refract,
 * volume, sss in a Render Visibility pattern). All of them when it is not authored. */
static unsigned int KarmaLightContributions(const HdContainerDataSourceHandle &light)
{
  static const TfToken contribs("inputs:karma:light:contribs");
  const std::string pattern = GetKarmaLightValue<std::string>(light, contribs, "*");
  /* Coat is a Cycles glossy closure; SSS has no light ray type in Cycles. */
  static const std::pair<const char *, unsigned int> components[] = {
      {"diffuse", PATH_RAY_VISIBILITY_DIFFUSE},
      {"reflect", PATH_RAY_VISIBILITY_GLOSSY},
      {"coat", PATH_RAY_VISIBILITY_GLOSSY},
      {"refract", PATH_RAY_VISIBILITY_TRANSMIT},
      {"volume", PATH_RAY_VISIBILITY_VOLUME_SCATTER},
  };
  unsigned int visibility = 0;
  for (const auto &[component, bit] : components) {
    if (KarmaRayVisible(pattern, component)) {
      visibility |= bit;
    }
  }
  return visibility;
}

unsigned int LightRayVisibility(const HdContainerDataSourceHandle &light, const bool camera)
{
  static const std::pair<TfToken, unsigned int> rays[] = {
      {TfToken("inputs:cycles:light:visible_diffuse"), PATH_RAY_VISIBILITY_DIFFUSE},
      {TfToken("inputs:cycles:light:visible_glossy"), PATH_RAY_VISIBILITY_GLOSSY},
      {TfToken("inputs:cycles:light:visible_transmission"), PATH_RAY_VISIBILITY_TRANSMIT},
      {TfToken("inputs:cycles:light:visible_volume_scatter"), PATH_RAY_VISIBILITY_VOLUME_SCATTER},
  };
  static const TfToken visibleCamera("inputs:cycles:light:visible_camera");
  static const TfToken visibleInPrimaryRay("visibleInPrimaryRay");
  static const TfToken renderLightGeo("inputs:karma:light:renderlightgeo");

  unsigned int visibility = PATH_RAY_VISIBILITY_ALL;
  if (!GetTypedValue<bool>(
          light,
          visibleCamera,
          GetTypedValue<bool>(light,
                              visibleInPrimaryRay,
                              GetKarmaLightValue<bool>(light, renderLightGeo, camera))))
  {
    visibility &= ~PATH_RAY_VISIBILITY_CAMERA;
  }
  const unsigned int karmaRays = KarmaLightContributions(light);
  for (const auto &[token, ray] : rays) {
    if (!GetTypedValue<bool>(light, token, (karmaRays & ray) != 0)) {
      visibility &= ~ray;
    }
  }
  return visibility;
}

std::string LightGroupName(const HdContainerDataSourceHandle &light, bool *isTag)
{
  static const TfToken lightgroup("inputs:cycles:light:lightgroup");
  static const TfToken lpeTag("inputs:karma:light:lpetag");
  const std::string group = GetTypedValue<std::string>(light, lightgroup, "");
  if (isTag) {
    *isTag = group.empty();
  }
  return group.empty() ? GetKarmaLightValue<std::string>(light, lpeTag, "") : group;
}

/* Write the packaged file at path to destination, unless it is there already. Other threads and
 * processes may write the same file: write a file of our own, then move it. */
static bool ExtractPackagedFile(const std::string &path, const std::filesystem::path &destination)
{
  std::error_code ec;
  if (std::filesystem::exists(destination, ec)) {
    return true;
  }
  /* No ArResolverContextBinder: the context only affects Resolve, OpenAsset reads an already
   * resolved path (ArResolver::OpenAsset, ArPackageResolver::OpenAsset take no context); the
   * outer package opens through the primary resolver, the inner file through the usdz one. */
  const std::shared_ptr<ArAsset> asset = ArGetResolver().OpenAsset(ArResolvedPath(path));
  const std::shared_ptr<const char> buffer = asset ? asset->GetBuffer() : nullptr;
  if (!buffer) {
    return false;
  }
  std::filesystem::create_directories(destination.parent_path(), ec);
  const std::filesystem::path temporary = OIIO::Filesystem::unique_path(
      destination.string() + ".%%%%%%%%.tmp");
  /* Closed and checked before the move: a short write (disk full) must not become the copy. */
  std::ofstream file(temporary, std::ios::binary);
  file.write(buffer.get(), std::streamsize(asset->GetSize()));
  file.close();
  if (!file) {
    std::filesystem::remove(temporary, ec);
    return false;
  }
  std::filesystem::rename(temporary, destination, ec);
  if (ec) {
    std::filesystem::remove(temporary, ec);
    return std::filesystem::exists(destination, ec);
  }
  return true;
}

/* Copies rather than an ImageLoader reading through the resolver: Cycles' OIIO loader then
 * handles these files like any other (color space, UDIM tiles, texture cache, IES and gobo files
 * read by name), and houdini_image.cpp converts the .rat files of a package the same way (from
 * the copy, to its own hdCycles_houdini_images directory). Reload Textures reaches this through
 * HdCyclesMaterial::ResolveTextures on every shader, which copies a changed package again. */
std::string ResolvePackagedFile(const std::string &filename)
{
  /* Source of each copy, so that resolving a copy again (Reload Textures) copies a changed
   * package again; also skips probing the tiles of a pattern again. Copies that failed, so that
   * every sync does not open the package again (and warn), until the package changes. */
  static std::mutex mutex;
  static std::unordered_map<std::string, std::string> sources;
  static std::unordered_set<std::string> failed;
  std::string source = filename;
  {
    const std::lock_guard<std::mutex> lock(mutex);
    if (const auto it = sources.find(filename); it != sources.end()) {
      source = it->second;
    }
  }
  if (!ArIsPackageRelativePath(source)) {
    return filename;
  }

  /* Named by the path and the outermost package's size and time, so a changed package is copied
   * again. */
  const std::filesystem::path package(ArSplitPackageRelativePathOuter(source).first);
  std::error_code ec;
  const auto size = std::filesystem::file_size(package, ec);
  const auto mtime = std::filesystem::last_write_time(package, ec).time_since_epoch().count();
  MD5Hash md5;
  md5.append(source + "|" + std::to_string(size) + "|" + std::to_string(mtime));
  const std::filesystem::path temp = std::filesystem::temp_directory_path(ec);
  if (ec || temp.empty()) {
    TF_WARN("No temporary directory to copy %s from its package to", source.c_str());
    return filename;
  }
  const std::filesystem::path directory = temp / "hdcycles_usdz" / md5.get_hex();
  const std::string name =
      std::filesystem::path(ArSplitPackageRelativePathInner(source).second).filename().string();
  const std::string resolved = (directory / name).string();
  const bool udim = name.find("<UDIM>") != std::string::npos;
  const std::string token = udim ? "<UDIM>" : "<UVTILE>";
  const bool tiles = udim || name.find(token) != std::string::npos;
  {
    const std::lock_guard<std::mutex> lock(mutex);
    if (failed.count(resolved)) {
      return filename;
    }
    /* Copied before and still there (a pattern: its directory), else copied again. */
    if (sources.count(resolved) && std::filesystem::exists(tiles ? directory : resolved, ec)) {
      return resolved;
    }
  }

  bool found = false;
  if (tiles) {
    /* The token of the innermost file name is the last one of the path.
     * shortcut: probes tiles 1001-1100 (u1-u10, v1-v10) like UsdImaging's UDIM resolve, list the
     * package's files when a scene has more. */
    const size_t inPath = source.rfind(token);
    const size_t inName = name.find(token);
    for (int i = 0; i < 100; i++) {
      const std::string tile = udim ? std::to_string(1001 + i) :
                                      "u" + std::to_string(i % 10 + 1) + "_v" +
                                          std::to_string(i / 10 + 1);
      const std::string tileSource = std::string(source).replace(inPath, token.size(), tile);
      const std::string tileName = std::string(name).replace(inName, token.size(), tile);
      found |= ExtractPackagedFile(tileSource, directory / tileName);
    }
  }
  else {
    found = ExtractPackagedFile(source, directory / name);
  }
  const std::lock_guard<std::mutex> lock(mutex);
  if (!found) {
    TF_WARN("Could not read %s from its package to %s",
            source.c_str(),
            directory.string().c_str());
    failed.insert(resolved);
    return filename;
  }
  sources[resolved] = source;
  return resolved;
}

std::string ResolveImageFile(const std::string &filename)
{
  const std::string file = ResolvePackagedFile(filename);
#ifdef WITH_HOUDINI_IMAGES
  return HdCycles::ResolveHoudiniImage(file);
#else
  return file;
#endif
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
