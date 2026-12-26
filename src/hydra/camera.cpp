/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/camera.h"
#include "hydra/decal.h"
#include "hydra/node_util.h"
#include "device/device.h"
#include "hydra/session.h"
#include "hydra/util.h"
#include "scene/camera.h"
#include "scene/scene.h"
#include "session/session.h"
#include "util/path.h"

#include <pxr/base/gf/frustum.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/hd/cameraSchema.h>
#include <pxr/imaging/hd/materialBindingSchema.h>
#include <pxr/imaging/hd/materialBindingsSchema.h>
#include <pxr/imaging/hd/materialNetworkSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/xformSchema.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usdGeom/tokens.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <mutex>

HDCYCLES_NAMESPACE_OPEN_SCOPE

extern Transform convert_transform(const GfMatrix4d &matrix);
/* USD cameras look along -Z. Cycles' panoramic projections look along +X (the mirror ball along
 * -Y), rotate them onto -Z like Blender's blender_camera_matrix. Needs the camera type set. */
static Transform convert_camera_transform(const GfMatrix4d &matrix, const Camera *cam)
{
  const Transform t = convert_transform(matrix);
  if (cam->get_camera_type() != CAMERA_PANORAMA) {
    return t * transform_scale(1.0f, 1.0f, -1.0f);
  }
  if (cam->get_panorama_type() == PANORAMA_MIRRORBALL) {
    return t *
           make_transform(1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);
  }
  return t *
         make_transform(0.0f, -1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, -1.0f, 0.0f, 0.0f, 0.0f);
}

/* Like Blender's viewport (two camera motion steps), an interactive motion pass (the DLSS guides)
 * moves the render camera from where the previous render saw it: Camera::update_interactive_motion
 * stores that transform in motion[0] after each device update. A static camera has no motion.
 * Final renders (MOTION_PASS) and motion blur keep the USD transform samples. Needs the matrix set. */
static bool SetInteractiveCameraMotion(Scene *scene, Camera *cam)
{
  if (cam != scene->camera || scene->need_motion() != Scene::MOTION_PASS_INTERACTIVE) {
    return false;
  }
  array<Transform> motion(2);
  motion[0] = cam->get_motion().size() == 2 ? cam->get_motion()[0] : cam->get_matrix();
  motion[1] = cam->get_matrix();
  cam->set_motion(motion);
  return true;
}

namespace {

/* A "<ns>:<rest>" camera attribute outside the camera schema, empty if not authored: attributes
 * outside the camera schema are in its namespaced properties, by namespace. */
VtValue GetCameraAttribute(const HdContainerDataSourceHandle &primDs,
                           const std::string &ns,
                           const std::string &rest)
{
  const TfToken name(ns + ":" + rest);
  const HdCameraSchema cameraSchema = HdCameraSchema::GetFromParent(primDs);
  if (const HdContainerDataSourceHandle cameraDs = cameraSchema.GetContainer()) {
    if (auto ds = HdSampledDataSource::Cast(cameraDs->Get(name))) {
      return ds->GetValue(0.0f);
    }
  }
  const HdSampledDataSourceContainerContainerSchema namespaces =
      cameraSchema.GetNamespacedProperties();
  for (const TfToken &nsName : {TfToken(ns), name}) {
    const HdSampledDataSourceContainerSchema properties = namespaces.Get(nsName);
    if (!properties) {
      continue;
    }
    for (const TfToken &key : {name, TfToken(rest)}) {
      if (auto ds = properties.Get(key)) {
        return ds->GetValue(0.0f);
      }
    }
  }
  return VtValue();
}

/* Value of a Cycles camera setting, empty if not authored: the "primvars:cycles:camera:<setting>"
 * primvar the Camera LOP authors, or a "cycles:camera:<setting>" attribute (earlier builds; these
 * do not update a running render: UsdImaging dirties no camera locator for them). */
VtValue GetCameraSettingAt(const HdContainerDataSourceHandle &primDs,
                           const std::string &setting,
                           const float time)
{
  const TfToken name("cycles:camera:" + setting);
  if (auto ds = HdPrimvarsSchema::GetFromParent(primDs).GetPrimvar(name).GetPrimvarValue()) {
    return ds->GetValue(time);
  }
  return GetCameraAttribute(primDs, "cycles", "camera:" + setting);
}

VtValue GetCameraSetting(const HdContainerDataSourceHandle &primDs, const std::string &setting)
{
  return GetCameraSettingAt(primDs, setting, 0.0f);
}

template<typename T>
T GetCameraSetting(const HdContainerDataSourceHandle &primDs,
                   const std::string &setting,
                   const T &fallback)
{
  return VtValue::Cast<T>(GetCameraSetting(primDs, setting)).GetWithDefault(fallback);
}

std::string GetCameraStringSetting(const HdContainerDataSourceHandle &primDs,
                                   const std::string &setting,
                                   const std::string &fallback)
{
  const VtValue value = GetCameraSetting(primDs, setting);
  if (value.IsHolding<TfToken>()) {
    return value.UncheckedGet<TfToken>().GetString();
  }
  return value.IsHolding<std::string>() ? value.UncheckedGet<std::string>() : fallback;
}

/* Resolved path of a file setting, a string setting as it is. */
std::string GetCameraFileSetting(const HdContainerDataSourceHandle &primDs,
                                 const std::string &setting)
{
  const VtValue value = GetCameraSetting(primDs, setting);
  if (value.IsHolding<SdfAssetPath>()) {
    const SdfAssetPath &path = value.UncheckedGet<SdfAssetPath>();
    return path.GetResolvedPath().empty() ? path.GetAssetPath() : path.GetResolvedPath();
  }
  return GetCameraStringSetting(primDs, setting, "");
}

HdCyclesCamera::CyclesLensSettings ReadLensSettings(const HdContainerDataSourceHandle &primDs,
                                                    const float time)
{
  HdCyclesCamera::CyclesLensSettings lens;
  const auto read = [&](const std::string &setting, float &value) {
    value = VtValue::Cast<float>(GetCameraSettingAt(primDs, setting, time)).GetWithDefault(value);
  };
  read("blades_rotation", lens.bladesRotation);
  read("aperture_ratio", lens.apertureRatio);
  read("fisheye_fov", lens.fisheyeFov);
  read("fisheye_lens", lens.fisheyeLens);
  read("latitude_min", lens.latitudeMin);
  read("latitude_max", lens.latitudeMax);
  read("longitude_min", lens.longitudeMin);
  read("longitude_max", lens.longitudeMax);
  for (int i = 0; i < 5; ++i) {
    read("fisheye_polynomial_k" + std::to_string(i), lens.fisheyePolynomial[i]);
  }
  read("central_cylindrical_range_u_min", lens.centralCylindricalRangeUMin);
  read("central_cylindrical_range_u_max", lens.centralCylindricalRangeUMax);
  read("central_cylindrical_range_v_min", lens.centralCylindricalRangeVMin);
  read("central_cylindrical_range_v_max", lens.centralCylindricalRangeVMax);
  return lens;
}

/* Blender's Shutter Curve from the "shutter_curve" ramp of the Camera LOP, in Houdini's ramp
 * convention: the values, with their positions in "shutter_curve_pos" and interpolation in
 * "shutter_curve_basis". Values without positions are evenly spaced. Empty when not authored. */
std::vector<float> ReadShutterCurve(const HdContainerDataSourceHandle &primDs)
{
  const VtValue valuesValue = VtValue::Cast<VtFloatArray>(
      GetCameraSetting(primDs, "shutter_curve"));
  if (valuesValue.IsEmpty() || valuesValue.UncheckedGet<VtFloatArray>().empty()) {
    return {};
  }
  const VtFloatArray &values = valuesValue.UncheckedGet<VtFloatArray>();
  const size_t count = values.size();
  VtFloatArray positions = VtValue::Cast<VtFloatArray>(
                               GetCameraSetting(primDs, "shutter_curve_pos"))
                               .GetWithDefault(VtFloatArray());
  std::vector<std::string> bases(count, "linear");
  const VtValue basisValue = GetCameraSetting(primDs, "shutter_curve_basis");
  if (basisValue.IsHolding<VtTokenArray>() && basisValue.GetArraySize() == count) {
    for (size_t i = 0; i < count; ++i) {
      bases[i] = basisValue.UncheckedGet<VtTokenArray>()[i].GetString();
    }
  }
  else if (basisValue.IsHolding<VtStringArray>() && basisValue.GetArraySize() == count) {
    bases.assign(basisValue.UncheckedGet<VtStringArray>().begin(),
                 basisValue.UncheckedGet<VtStringArray>().end());
  }
  else if (basisValue.IsHolding<TfToken>() || basisValue.IsHolding<std::string>()) {
    bases.assign(count,
                 basisValue.IsHolding<TfToken>() ? basisValue.UncheckedGet<TfToken>().GetString() :
                                                   basisValue.UncheckedGet<std::string>());
  }
  std::vector<float> curve = SampleRamp(
      std::vector<float>(positions.begin(), positions.end()),
      std::vector<float>(values.begin(), values.end()),
      1,
      bases);
  /* A weight: never negative. */
  for (float &weight : curve) {
    weight = std::max(weight, 0.0f);
  }
  return curve;
}

/* Parameters of a custom lens script from primvar values. */
class ScriptParamQuery final : public OSLCameraParamQuery {
 public:
  explicit ScriptParamQuery(const std::map<std::string, VtValue> &params) : _params(params) {}

  bool get_float(ustring name, vector<float> &data) override
  {
    const VtValue value = Find(name);
    if (value.IsHolding<double>()) {
      data = {float(value.UncheckedGet<double>())};
      return true;
    }
    const VtValue floats = PrimvarAsFloats(value);
    if (floats.IsEmpty()) {
      return false;
    }
    const float *begin = static_cast<const float *>(HdGetValueData(floats));
    const HdTupleType tuple = HdGetValueTupleType(floats);
    data.assign(begin, begin + tuple.count * HdGetComponentCount(tuple.type));
    return true;
  }

  bool get_int(ustring name, vector<int> &data) override
  {
    const VtValue value = Find(name);
    if (value.IsHolding<int>()) {
      data = {value.UncheckedGet<int>()};
    }
    else if (value.IsHolding<bool>()) {
      data = {int(value.UncheckedGet<bool>())};
    }
    else if (value.IsHolding<VtIntArray>()) {
      data.assign(value.UncheckedGet<VtIntArray>().begin(),
                  value.UncheckedGet<VtIntArray>().end());
    }
    else {
      return false;
    }
    return true;
  }

  bool get_string(ustring name, std::string &data) override
  {
    const VtValue value = Find(name);
    if (value.IsHolding<std::string>()) {
      data = value.UncheckedGet<std::string>();
    }
    else if (value.IsHolding<TfToken>()) {
      data = value.UncheckedGet<TfToken>().GetString();
    }
    else if (value.IsHolding<SdfAssetPath>()) {
      const SdfAssetPath &path = value.UncheckedGet<SdfAssetPath>();
      data = path.GetResolvedPath().empty() ? path.GetAssetPath() : path.GetResolvedPath();
    }
    else {
      return false;
    }
    return true;
  }

 private:
  VtValue Find(const ustring &name) const
  {
    const auto it = _params.find(name.string());
    return it == _params.end() ? VtValue() : it->second;
  }

  const std::map<std::string, VtValue> &_params;
};

/* Karma Physical Lens (kma_physicallens), not its Core node. */
bool IsPhysicalLens(const std::string &shader)
{
  return TfStringContains(shader, "physicallens") && !TfStringContains(shader, "physicallenscore");
}

/* Arguments of a VEX shader string ("<shader> name value... name value..."): names are unquoted
 * words, values numbers (vectors as several) or quoted strings. */
std::map<std::string, VtValue> ParseShaderStringArguments(const std::string &text,
                                                          std::string &shader)
{
  std::vector<std::pair<std::string, bool>> words; /* Text, quoted. */
  for (size_t i = 0; i < text.size();) {
    if (std::isspace(static_cast<unsigned char>(text[i]))) {
      ++i;
      continue;
    }
    std::string word;
    const char quote = (text[i] == '"' || text[i] == '\'') ? text[i] : 0;
    if (quote) {
      for (++i; i < text.size() && text[i] != quote; ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
          ++i;
        }
        word += text[i];
      }
      ++i;
    }
    else {
      for (; i < text.size() && !std::isspace(static_cast<unsigned char>(text[i])); ++i) {
        word += text[i];
      }
    }
    words.emplace_back(word, quote != 0);
  }

  std::map<std::string, VtValue> arguments;
  shader = words.empty() ? "" : words[0].first;
  const auto number = [](const std::string &word, double &value) {
    char *end = nullptr;
    value = std::strtod(word.c_str(), &end);
    return !word.empty() && end == word.c_str() + word.size();
  };
  for (size_t i = 1; i < words.size();) {
    double value;
    const std::string &name = words[i++].first;
    std::vector<double> numbers;
    std::vector<std::string> strings;
    while (i < words.size() && (words[i].second || number(words[i].first, value))) {
      if (words[i].second) {
        strings.push_back(words[i].first);
      }
      else {
        numbers.push_back(value);
      }
      ++i;
    }
    if (!strings.empty()) {
      arguments[name] = VtValue(strings[0]);
    }
    else if (numbers.size() == 1) {
      arguments[name] = VtValue(numbers[0]);
    }
    else if (numbers.size() == 3) {
      arguments[name] = VtValue(GfVec3f(float(numbers[0]), float(numbers[1]), float(numbers[2])));
    }
  }
  return arguments;
}

static bool UseLensShader(const HdContainerDataSourceHandle &primDs)
{
  return VtValue::Cast<bool>(GetCameraAttribute(primDs, "karma", "camera:use_lensshader"))
      .GetWithDefault(false);
}

/* Karma lens parameters of a camera with Use Lens Shader on (Camera LOP Karma tab): the
 * kma_physicallens or kma_roomlens node of the bound Lens Material, else the arguments of the
 * lens shader string of the Lens Shader VOP (kma_physicallens, kma_roomlens or kma_uvlens). The
 * lens is "physicallens", "roomlens" or "uvlens". False when the camera uses none of them. */
bool ReadKarmaLens(HdSceneDelegate *sceneDelegate,
                   const HdContainerDataSourceHandle &primDs,
                   std::map<std::string, VtValue> &lens,
                   bool &lensMaterial,
                   std::string &lensType)
{
  if (!UseLensShader(primDs)) {
    return false;
  }

  const HdMaterialBindingsSchema bindings = HdMaterialBindingsSchema::GetFromParent(primDs);
  HdMaterialBindingSchema binding = bindings.GetMaterialBinding(HdTokens->full);
  if (!binding) {
    binding = bindings.GetMaterialBinding();
  }
  const HdPathDataSourceHandle pathDs = binding.GetPath();
  const SdfPath path = pathDs ? pathDs->GetTypedValue(0.0f) : SdfPath();
  const HdMaterialSchema material = HdMaterialSchema::GetFromParent(
      path.IsPrimPath() ? GetPrim(sceneDelegate, path).dataSource : nullptr);
  if (const HdContainerDataSourceHandle networks = material.GetContainer()) {
    for (const TfToken &context : networks->GetNames()) {
      const HdMaterialNodeContainerSchema nodes = material.GetMaterialNetwork(context).GetNodes();
      for (const TfToken &nodeName : nodes.GetNames()) {
        const HdMaterialNodeSchema node = nodes.Get(nodeName);
        std::vector<HdTokenDataSourceHandle> ids = {node.GetNodeIdentifier()};
        if (const HdContainerDataSourceHandle contextIds = node.GetRenderContextNodeIdentifiers())
        {
          for (const TfToken &name : contextIds->GetNames()) {
            ids.push_back(HdTokenDataSource::Cast(contextIds->Get(name)));
          }
        }
        std::string type;
        for (const HdTokenDataSourceHandle &ds : ids) {
          const std::string id = ds ? ds->GetTypedValue(0.0f).GetString() : "";
          if (IsPhysicalLens(id)) {
            type = "physicallens";
          }
          else if (TfStringContains(id, "kma_roomlens")) {
            type = "roomlens";
          }
        }
        if (type.empty()) {
          continue;
        }
        const HdMaterialNodeParameterContainerSchema parameters = node.GetParameters();
        for (const TfToken &name : parameters.GetNames()) {
          if (auto ds = parameters.Get(name).GetValue()) {
            lens[name.GetString()] = ds->GetValue(0.0f);
          }
        }
        lensMaterial = true;
        lensType = type;
        return true;
      }
    }
  }

  const VtValue text = GetCameraAttribute(primDs, "karma", "camera:lensshader");
  std::string shader;
  lens = ParseShaderStringArguments(
      text.IsHolding<std::string>() ?
          text.UncheckedGet<std::string>() :
          VtValue::Cast<TfToken>(text).GetWithDefault(TfToken()).GetString(),
      shader);
  lensMaterial = false;
  lensType = IsPhysicalLens(shader)                  ? "physicallens" :
             TfStringContains(shader, "kma_roomlens") ? "roomlens" :
             TfStringContains(shader, "kma_uvlens")   ? "uvlens" :
                                                        "";
  return !lensType.empty();
}

/* Parameters of the shipped OSL camera for Karma Physical Lens parameters (see
 * hdcycles_physical_lens.osl). False when the lens does nothing it implements, or has another
 * projection (rendered with the camera's own then). Warns about the effects it leaves out. */
bool MapKarmaPhysicalLens(const std::map<std::string, VtValue> &lens,
                          const bool lensMaterial,
                          const GfCamera &camera,
                          const SdfPath &id,
                          std::map<std::string, VtValue> &script)
{
  const auto num = [&](const char *name, const double fallback) {
    const auto it = lens.find(name);
    return it == lens.end() ? fallback :
                              VtValue::Cast<double>(it->second).GetWithDefault(fallback);
  };
  const auto str = [&](const char *name, const char *fallback) {
    const auto it = lens.find(name);
    std::string value = fallback;
    if (it != lens.end() && it->second.IsHolding<TfToken>()) {
      value = it->second.UncheckedGet<TfToken>().GetString();
    }
    else if (it != lens.end() && it->second.IsHolding<std::string>()) {
      value = it->second.UncheckedGet<std::string>();
    }
    return TfStringToLower(value);
  };
  const auto vec = [&](const char *name) {
    const auto it = lens.find(name);
    return it == lens.end() ? GfVec3f(1.0f) :
                              VtValue::Cast<GfVec3f>(it->second).GetWithDefault(GfVec3f(1.0f));
  };

  const std::string projection = str("lens_projection", "perspective");
  if (projection != "perspective") {
    TF_WARN(
        "Camera %s: Karma Physical Lens projection '%s' is not supported, rendering with the "
        "camera's projection",
        id.GetText(),
        projection.c_str());
    return false;
  }

  std::vector<std::string> unsupported;
  const auto check = [&](const bool active, const char *name) {
    if (active) {
      unsupported.emplace_back(name);
    }
  };
  const std::string bokeh = str("bokeh_shape", "circle");
  check(bokeh != "circle" && bokeh != "circular", "bokeh shape");
  check(num("anisotropy", 0.0) != 0.0, "anisotropy");
  check(num("aberration", 0.0) > 0.0, "chromatic aberration");
  check(str("rollingshutter", "none") != "none", "rolling shutter");
  check(num("scurve_enabled", 0.0) != 0.0 || num("tscale", 1.0) != 1.0, "shutter");
  for (const char *map : {"bokeh_map",
                          "anisotropy_map",
                          "curv_map",
                          "tint_map",
                          "fstop_map",
                          "focus_map",
                          "toffset_map",
                          "tscale_map"})
  {
    check(!str(map, "").empty(), map);
  }

  std::string curvType = str("curv_type", "none");
  check(curvType != "none" && curvType != "quadratic" && curvType != "cubic", "curvature map");
  const double curvature = num("curvature", 0.0);
  if (curvType != "quadratic" && curvType != "cubic") {
    curvType = "none";
  }
  const bool opencv = num("opencv_enabled", 0.0) != 0.0;
  const GfVec3f tint = GfCompMult(vec("lens_addtint"), vec("addtint"));
  const double exposure = num("lens_exposure", 0.0) + num("exposure", 0.0);
  if (!unsupported.empty()) {
    TF_WARN("Camera %s: Karma Physical Lens %s not supported by Cycles",
            id.GetText(),
            TfStringJoin(unsupported, ", ").c_str());
  }

  script["focal_length"] = VtValue(double(camera.GetFocalLength()));
  script["aperture_offset_x"] = VtValue(double(camera.GetHorizontalApertureOffset()));
  script["aperture_offset_y"] = VtValue(double(camera.GetVerticalApertureOffset()));
  script["opencv_enabled"] = VtValue(int(opencv));
  script["opencv_aspect"] = VtValue(int(lensMaterial));
  bool active = false;
  for (const char *name : {"opencv_k1",
                           "opencv_k2",
                           "opencv_k3",
                           "opencv_k4",
                           "opencv_k5",
                           "opencv_k6",
                           "opencv_p1",
                           "opencv_p2"})
  {
    script[name] = VtValue(num(name, 0.0));
    active |= opencv && num(name, 0.0) != 0.0;
  }
  script["curv_type"] = VtValue(curvType);
  script["curvature"] = VtValue(curvature);
  active |= curvType != "none" && curvature != 0.0;
  for (const char *name : {"tiltx", "tilty", "shiftx", "shifty"}) {
    script[name] = VtValue(num(name, 0.0));
    active |= num(name, 0.0) != 0.0;
  }
  script["addtint"] = VtValue(tint);
  script["intensity"] = VtValue(num("intensity", 1.0));
  script["exposure"] = VtValue(exposure);
  script["vignetting"] = VtValue(num("vignetting", 0.0));
  active |= tint != GfVec3f(1.0f) || num("intensity", 1.0) != 1.0 || exposure != 0.0 ||
            num("vignetting", 0.0) > 0.0;
  return active;
}

/* Parameters of the shipped OSL camera for Karma Room Lens parameters (see
 * hdcycles_room_lens.osl), with kma_roomlens' defaults. */
std::map<std::string, VtValue> MapKarmaRoomLens(const std::map<std::string, VtValue> &lens)
{
  std::map<std::string, VtValue> script;
  for (const auto &[name, fallback] : std::initializer_list<std::pair<const char *, double>>{
           {"xmin", -1.0},
           {"xmax", 1.0},
           {"ymin", -1.0},
           {"ymax", 1.0},
           {"zmin", 0.0},
           {"zmax", 1.0},
           {"slice_fov", 10.0},
           {"slize_zmax", -10.0},
           {"slice_cut_1", 0.3},
           {"slice_cut_2", 0.6},
           {"slice_cut_3", 0.9}})
  {
    const auto it = lens.find(name);
    script[name] = VtValue(it == lens.end() ?
                               fallback :
                               VtValue::Cast<double>(it->second).GetWithDefault(fallback));
  }
  const auto mode = lens.find("mode");
  script["mode"] = VtValue(
      mode == lens.end() ? 0 : int(VtValue::Cast<double>(mode->second).GetWithDefault(0.0)));
  return script;
}

/* Devices that run OSL cameras: the CPU and OptiX (other GPUs render black). */
bool RunsOslCamera(const DeviceInfo &info)
{
  if (info.type == DEVICE_MULTI) {
    return std::all_of(info.multi_devices.begin(), info.multi_devices.end(), RunsOslCamera);
  }
  return info.type == DEVICE_CPU || info.type == DEVICE_OPTIX;
}

}  // namespace

HdCyclesCamera::HdCyclesCamera(const SdfPath &sprimId) : HdCamera(sprimId)
{
  // Synchronize default values
  _horizontalAperture = _data.GetHorizontalAperture() * GfCamera::APERTURE_UNIT;
  _verticalAperture = _data.GetVerticalAperture() * GfCamera::APERTURE_UNIT;
  _horizontalApertureOffset = _data.GetHorizontalApertureOffset() * GfCamera::APERTURE_UNIT;
  _verticalApertureOffset = _data.GetVerticalApertureOffset() * GfCamera::APERTURE_UNIT;
  _focalLength = _data.GetFocalLength() * GfCamera::FOCAL_LENGTH_UNIT;
  _clippingRange = _data.GetClippingRange();
  _fStop = _data.GetFStop();
  _focusDistance = _data.GetFocusDistance();
}

HdCyclesCamera::~HdCyclesCamera() = default;

bool HdCyclesCamera::UseLensShaderChanged(const HdSceneIndexBaseRefPtr &sceneIndex) const
{
  return sceneIndex && UseLensShader(sceneIndex->GetPrim(GetId()).dataSource) != _useLensShader;
}

HdDirtyBits HdCyclesCamera::GetInitialDirtyBitsMask() const
{
  return DirtyBits::AllDirty;
}

void HdCyclesCamera::Sync(HdSceneDelegate *sceneDelegate,
                          HdRenderParam *renderParam,
                          HdDirtyBits *dirtyBits)
{
  if (*dirtyBits == DirtyBits::Clean) {
    return;
  }

  const SdfPath &id = GetId();
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);
  const HdContainerDataSourceHandle &primDs = prim.dataSource;

  HdCameraSchema cameraSchema = HdCameraSchema::GetFromParent(primDs);
  HdContainerDataSourceHandle cameraDs = cameraSchema.GetContainer();

  /* The render pass syncs the camera again for a switched Use Lens Shader (no notice). */
  if (UseLensShader(primDs) != _useLensShader) {
    _useLensShader = !_useLensShader;
    *dirtyBits |= DirtyBits::DirtyParams;
  }

  /* Read the shutter window from the camera prim so animated transforms can
   * be sampled across it for motion blur. */
  float shutterOpen = 0.0f;
  float shutterClose = 0.0f;
  if (auto ds = cameraSchema.GetShutterOpen()) {
    shutterOpen = float(ds->GetTypedValue(0.0f));
  }
  if (auto ds = cameraSchema.GetShutterClose()) {
    shutterClose = float(ds->GetTypedValue(0.0f));
  }
  _shutterOpen = shutterOpen;
  _shutterClose = shutterClose;

  auto *const session = static_cast<HdCyclesSession *>(renderParam);
  std::optional<HdCyclesDecal> decal = HdCyclesDecal::Read(id, primDs);
  /* Decals are not rendered from: their shutter is not that of the scene. */
  _isDecal = HdCyclesDecal::IsDecal(primDs);
  if (!_isDecal) {
    const std::vector<float> motionTimes = session->GetMotionTimes();
    session->SetCameraShutter(shutterOpen, shutterClose);
    if (session->GetMotionTimes() != motionTimes) {
      session->RequestResync(false, true);
      session->UpdateDecals();
    }
  }
  session->SetDecal(id, std::move(decal));

  /* Zoom blur, focus pulls and iris changes (and zoom in the motion pass): the lens attributes at
   * the motion steps (the shutter, or the previous and next frame), kept only when one differs
   * from the frame, so a lens that does not change renders as without samples. */
  {
    const std::vector<float> times = session->GetMotionTimes(shutterOpen, shutterClose);
    const auto sampleValues = [&](const auto &valueAt, auto &values) {
      values.clear();
      if (times.size() < 2) {
        return;
      }
      const auto frameValue = valueAt(0.0f);
      bool changes = false;
      for (const float time : times) {
        values.push_back(valueAt(time));
        changes = changes || !(values.back() == frameValue);
      }
      if (!changes) {
        values.clear();
      }
    };
    const auto sample = [&](const auto &ds, auto &values) {
      values.clear();
      if (ds) {
        sampleValues([&](const float time) { return ds->GetTypedValue(time); }, values);
      }
    };
    sample(cameraSchema.GetFocalLength(), _lensSamples.focalLength);
    sample(cameraSchema.GetFStop(), _lensSamples.fStop);
    sample(cameraSchema.GetFocusDistance(), _lensSamples.focusDistance);
    sample(cameraSchema.GetHorizontalAperture(), _lensSamples.horizontalAperture);
    sample(cameraSchema.GetVerticalAperture(), _lensSamples.verticalAperture);
    sample(cameraSchema.GetClippingRange(), _lensSamples.clippingRange);
    sampleValues([&](const float time) { return ReadLensSettings(primDs, time); },
                 _lensSamples.cycles);
  }

  if (*dirtyBits & DirtyBits::DirtyTransform) {
    HdXformSchema xformSchema = HdXformSchema::GetFromParent(primDs);
    if (auto matrixDs = xformSchema.GetMatrix()) {
      // Motion blur: transforms at the evenly spaced motion steps, rendered at the center one
      std::vector<float> times = session->GetMotionTimes(shutterOpen, shutterClose);
      if (times.empty()) {
        times.push_back(0.0f);
      }
      _transformSamples.Resize(times.size());
      for (size_t i = 0; i < times.size(); ++i) {
        _transformSamples.times[i] = times[i];
        _transformSamples.values[i] = matrixDs->GetTypedValue(times[i]);
      }
      _transform = _transformSamples.values[times.size() / 2];
      _data.SetTransform(_transform);
    }
  }

  if (*dirtyBits & DirtyBits::DirtyWindowPolicy) {
    /* The window policy is not part of the camera schema; it lives on the
     * legacy data source. Leave the default of `CameraUtilFit`. */
  }

  if (*dirtyBits & DirtyBits::DirtyClipPlanes) {
    if (auto ds = cameraSchema.GetClippingPlanes()) {
      const VtArray<GfVec4d> clipPlanes = ds->GetTypedValue(0.0f);
      _clipPlanes.assign(clipPlanes.cbegin(), clipPlanes.cend());
    }
  }

  if (*dirtyBits & DirtyBits::DirtyParams) {
    if (auto ds = cameraSchema.GetProjection()) {
      const TfToken projection = ds->GetTypedValue(0.0f);
      _projection = (projection == HdCameraSchemaTokens->orthographic) ? Orthographic :
                                                                         Perspective;
      _data.SetProjection(_projection != Orthographic ? GfCamera::Perspective :
                                                        GfCamera::Orthographic);
    }

    if (auto ds = cameraSchema.GetHorizontalAperture()) {
      const float horizontalAperture = ds->GetTypedValue(0.0f);
      _horizontalAperture = horizontalAperture;
      _data.SetHorizontalAperture(horizontalAperture / GfCamera::APERTURE_UNIT);
    }

    if (auto ds = cameraSchema.GetVerticalAperture()) {
      const float verticalAperture = ds->GetTypedValue(0.0f);
      _verticalAperture = verticalAperture;
      _data.SetVerticalAperture(verticalAperture / GfCamera::APERTURE_UNIT);
    }

    if (auto ds = cameraSchema.GetHorizontalApertureOffset()) {
      const float horizontalApertureOffset = ds->GetTypedValue(0.0f);
      _horizontalApertureOffset = horizontalApertureOffset;
      _data.SetHorizontalApertureOffset(horizontalApertureOffset / GfCamera::APERTURE_UNIT);
    }

    if (auto ds = cameraSchema.GetVerticalApertureOffset()) {
      const float verticalApertureOffset = ds->GetTypedValue(0.0f);
      _verticalApertureOffset = verticalApertureOffset;
      _data.SetVerticalApertureOffset(verticalApertureOffset / GfCamera::APERTURE_UNIT);
    }

    if (auto ds = cameraSchema.GetFocalLength()) {
      const float focalLength = ds->GetTypedValue(0.0f);
      _focalLength = focalLength;
      _data.SetFocalLength(focalLength / GfCamera::FOCAL_LENGTH_UNIT);
    }

    if (auto ds = cameraSchema.GetClippingRange()) {
      const GfVec2f range = ds->GetTypedValue(0.0f);
      const GfRange1f clippingRange(range[0], range[1]);
      _clippingRange = clippingRange;
      _data.SetClippingRange(clippingRange);
    }

    if (auto ds = cameraSchema.GetFStop()) {
      const float fStop = ds->GetTypedValue(0.0f);
      _fStop = fStop;
      _data.SetFStop(fStop);
    }

    if (auto ds = cameraSchema.GetFocusDistance()) {
      const float focusDistance = ds->GetTypedValue(0.0f);
      _focusDistance = focusDistance;
      _data.SetFocusDistance(focusDistance);
    }

    /* USD exposure (exposure, exposure:time/iso/fStop/responsivity) like Karma applies it. */
    _exposureScale = 1.0f;
    if (auto ds = cameraSchema.GetLinearExposureScale()) {
      _exposureScale = ds->GetTypedValue(0.0f);
    }
    else if (auto ds = cameraSchema.GetExposure()) {
      _exposureScale = exp2f(ds->GetTypedValue(0.0f));
    }

    const CyclesSettings defaults;
    CyclesSettings &settings = _settings;
    settings.blades = std::max(0, GetCameraSetting(primDs, "blades", defaults.blades));
    settings.apertureImage = GetCameraFileSetting(primDs, "aperture_image");
    settings.apertureImageColor = GetCameraSetting(
        primDs, "aperture_image_color", defaults.apertureImageColor);
    static_cast<CyclesLensSettings &>(settings) = ReadLensSettings(primDs, 0.0f);
    _lensSamples.frameCycles = settings;
    settings.rollingShutterType = GetCameraStringSetting(
        primDs, "rolling_shutter_type", defaults.rollingShutterType);
    settings.rollingShutterDuration = GetCameraSetting(
        primDs, "rolling_shutter_duration", defaults.rollingShutterDuration);
    settings.panoramaType = GetCameraStringSetting(primDs, "panorama_type", defaults.panoramaType);
    settings.stereoEye = GetCameraStringSetting(primDs, "stereo_eye", defaults.stereoEye);
    settings.interocularDistance = GetCameraSetting(
        primDs, "interocular_distance", defaults.interocularDistance);
    settings.convergenceDistance = GetCameraSetting(
        primDs, "convergence_distance", defaults.convergenceDistance);
    settings.convergenceMode = GetCameraStringSetting(
        primDs, "convergence_mode", defaults.convergenceMode);
    settings.usePoleMerge = GetCameraSetting(primDs, "use_pole_merge", defaults.usePoleMerge);
    settings.poleMergeAngleFrom = GetCameraSetting(
        primDs, "pole_merge_angle_from", defaults.poleMergeAngleFrom);
    settings.poleMergeAngleTo = GetCameraSetting(
        primDs, "pole_merge_angle_to", defaults.poleMergeAngleTo);
    settings.customScript = GetCameraFileSetting(primDs, "custom_script");
    settings.shutterCurve = ReadShutterCurve(primDs);
    settings.scriptParams.clear();
    const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(primDs);
    static const std::string scriptPrefix = "cycles:camera:script:";
    for (const TfToken &name : primvars.GetPrimvarNames()) {
      if (TfStringStartsWith(name.GetString(), scriptPrefix)) {
        if (auto ds = primvars.GetPrimvar(name).GetPrimvarValue()) {
          settings.scriptParams[name.GetString().substr(scriptPrefix.size())] = ds->GetValue(0.0f);
        }
      }
    }

    /* Karma's Physical Lens and Room Lens as the shipped OSL cameras, unless the camera has a
     * Cycles custom lens or panorama. HdCyclesResyncSceneIndex dirties the camera for edits of
     * the lens material. */
    settings.karmaLens = false;
    std::map<std::string, VtValue> lens, script;
    bool lensMaterial = false;
    std::string lensType;
    if (settings.customScript.empty() && settings.panoramaType == "none" &&
        ReadKarmaLens(sceneDelegate, primDs, lens, lensMaterial, lensType))
    {
      if (lensType == "roomlens") {
        script = MapKarmaRoomLens(lens);
      }
      if (!script.empty() || (lensType == "physicallens" &&
                              MapKarmaPhysicalLens(lens, lensMaterial, _data, id, script)))
      {
        settings.customScript = path_join(path_get("shader"),
                                          lensType == "roomlens" ? "hdcycles_room_lens.osl" :
                                                                   "hdcycles_physical_lens.osl");
        settings.scriptParams = std::move(script);
        settings.karmaLens = true;
      }
      /* Karma's UV lens renders a UV unwrap (texture baking), which an OSL camera cannot. */
      if (lensType == "uvlens" &&
          static_cast<HdCyclesSession *>(renderParam)->GetBake().object.empty())
      {
        static std::once_flag warned;
        std::call_once(warned, [] {
          TF_WARN("kma_uvlens is not supported: Cycles bakes from the Karma Texture Baker "
                  "settings or cycles:bake_object");
        });
      }
    }
  }

  *dirtyBits = DirtyBits::Clean;
}

void HdCyclesCamera::Finalize(HdRenderParam *renderParam)
{
  static_cast<HdCyclesSession *>(renderParam)->SetDecal(GetId(), std::nullopt);
  HdCamera::Finalize(renderParam);
}

void HdCyclesCamera::ApplyCameraSettings(HdRenderParam *renderParam,
                                         Camera *cam,
                                         CameraUtilConformWindowPolicy windowPolicy,
                                         float aspectRatio) const
{
  Scene *const scene = static_cast<HdCyclesSession *>(renderParam)->session->scene.get();
  const bool panorama = ApplyCyclesSettings(_settings, cam, scene);
  ApplyCameraSettings(
      renderParam, _data, windowPolicy, cam, aspectRatio, panorama, &_lensSamples);

  if (!SetInteractiveCameraMotion(scene, cam)) {
    array<Transform> motion(_transformSamples.count);
    for (size_t i = 0; i < _transformSamples.count; ++i) {
      motion[i] = convert_camera_transform(_transformSamples.values[i], cam);
    }
    cam->set_motion(motion);
  }

  // Motion steps are evenly spaced over the camera shutter (in frames)
  if (_shutterClose > _shutterOpen) {
    cam->set_shuttertime(float(_shutterClose - _shutterOpen));
    /* Only volume velocity blur uses these, to move the density from the frame time. The motion
     * steps of everything else are sampled at their times over the shutter. */
    cam->set_motion_position(MOTION_POSITION_CENTER);
    cam->set_motion_time_offset(float(-_shutterOpen / (_shutterClose - _shutterOpen)));
  }
  else {
    // Cycles' defaults, not the shutter of the camera rendered before
    cam->set_shuttertime(1.0f);
    cam->set_motion_position(MOTION_POSITION_CENTER);
    cam->set_motion_time_offset(FLT_MAX);
  }
}

void HdCyclesCamera::ApplyCameraSettings(HdRenderParam *renderParam,
                                         const GfCamera &dataUnconformedWindow,
                                         CameraUtilConformWindowPolicy windowPolicy,
                                         Camera *cam,
                                         float aspectRatio,
                                         const bool panorama,
                                         const LensSamples *lensSamples)
{
  const float width = cam->get_full_width();
  const float height = cam->get_full_height();

  auto data = dataUnconformedWindow;
  CameraUtilConformWindow(
      &data, windowPolicy, (aspectRatio != 0.0f) ? aspectRatio : width / height);

  // Each socket is set once per render pass: a value changed back still restarts the render
  if (panorama) {
    // Set by ApplyCyclesSettings
  }
  else if (data.GetProjection() == GfCamera::Orthographic) {
    cam->set_camera_type(CAMERA_ORTHOGRAPHIC);
  }
  else {
    cam->set_camera_type(CAMERA_PERSPECTIVE);
  }

  const float metersPerUnit = static_cast<HdCyclesSession *>(renderParam)->GetStageMetersPerUnit();
  /* The interactive motion pass (DLSS guides) moves the render camera from the previous render,
   * so its zoom is too: Camera::update_interactive_motion owns fov_pre, like Blender's viewport.
   * No focal samples there, so the static motion pass path also gives viewplane and border
   * changes. */
  const Scene *const scene = static_cast<HdCyclesSession *>(renderParam)->session->scene.get();
  const bool interactiveMotion = cam == scene->camera &&
                                 scene->need_motion() == Scene::MOTION_PASS_INTERACTIVE;

  auto viewplane = data.GetFrustum().GetWindow();
  auto focalLength = 1.0f;
  if (data.GetProjection() == GfCamera::Perspective) {
    viewplane *= 2.0 / viewplane.GetSize()[1];  // Normalize viewplane
    focalLength = data.GetFocalLength() * GfCamera::FOCAL_LENGTH_UNIT;

    const float fov = GfDegreesToRadians(data.GetFieldOfView(GfCamera::FOVVertical));
    cam->set_fov(fov);
    /* Zoom is in the intrinsic motion below, not in Cycles' fov_pre/fov_post blend. */
    if (!interactiveMotion) {
      cam->set_fov_pre(fov);
    }
    cam->set_fov_post(fov);
  }
  cam->set_use_perspective_motion(false);

  /* Lens properties are in tenths of a scene unit, convert sensor size to meters. Panoramic
   * fisheye lenses use the sensor (the aperture conformed to the image) in the unit of the
   * aperture and their lens, which Houdini authors in millimeters like Blender's. */
  const float sensorScale = panorama ? 1.0f : GfCamera::APERTURE_UNIT * metersPerUnit;
  cam->set_sensorwidth(data.GetHorizontalAperture() * sensorScale);
  cam->set_sensorheight(data.GetVerticalAperture() * sensorScale);

  cam->set_nearclip(data.GetClippingRange().GetMin());
  cam->set_farclip(data.GetClippingRange().GetMax());

  // The view plane of panoramic cameras is the whole image
  cam->set_viewplane_left(panorama ? 0.0f : viewplane.GetMin()[0]);
  cam->set_viewplane_right(panorama ? 1.0f : viewplane.GetMax()[0]);
  cam->set_viewplane_bottom(panorama ? 0.0f : viewplane.GetMin()[1]);
  cam->set_viewplane_top(panorama ? 1.0f : viewplane.GetMax()[1]);

  if (data.GetFStop() != 0.0f &&
      !static_cast<HdCyclesSession *>(renderParam)->depthOfFieldDisabled)
  {
    cam->set_focaldistance(data.GetFocusDistance());
    cam->set_aperturesize(focalLength / (2.0f * data.GetFStop()));
  }
  else {
    cam->set_aperturesize(0.0f);  // No depth of field, also after a camera with it
  }

  /* Lens attributes over the motion steps. Empty arrays (no samples) when they do not change, so
   * those cameras render exactly as without them, and a camera without a prim clears the ones of
   * the camera rendered before. */
  const LensSamples noSamples;
  const LensSamples &lens = lensSamples ? *lensSamples : noSamples;
  const size_t numSteps = std::max({lens.focalLength.size(),
                                    lens.fStop.size(),
                                    lens.focusDistance.size(),
                                    lens.horizontalAperture.size(),
                                    lens.verticalAperture.size(),
                                    lens.clippingRange.size(),
                                    lens.cycles.size()});
  const auto valueAt = [&](const std::vector<float> &values, const size_t i, const float frame) {
    return values.empty() ? frame : values[i];
  };

  const bool perspective = !panorama && data.GetProjection() == GfCamera::Perspective;
  const bool zooms = perspective && !lens.focalLength.empty() && focalLength > 0.0f &&
                     std::all_of(lens.focalLength.begin(),
                                 lens.focalLength.end(),
                                 [](const float f) { return f > 0.0f; });
  const bool apertureChanges = !lens.horizontalAperture.empty() || !lens.verticalAperture.empty();

  /* Zoom and lens changes, as samples of KernelCameraIntrinsic: the projection (near, far,
   * tan(fov / 2), orthographic scale), the fisheye lens (field of view, lens, sensor), the ranges
   * and the polynomial, packed like in Camera::update. The Cycles field of view is the vertical
   * one, its tangent scales with the inverse focal length, which does not change panoramic and
   * orthographic projections. */
  array<float> intrinsicMotion;
  if (!interactiveMotion && (zooms || apertureChanges || !lens.clippingRange.empty() ||
                             (panorama && !lens.cycles.empty())))
  {
    const float tanHalfFov = tanf(cam->get_fov() * 0.5f);
    intrinsicMotion.resize(numSteps * 24);
    std::fill(intrinsicMotion.begin(), intrinsicMotion.end(), 0.0f);
    for (size_t i = 0; i < numSteps; ++i) {
      float *sample = intrinsicMotion.data() + i * 24;
      sample[0] = lens.clippingRange.empty() ? cam->get_nearclip() : lens.clippingRange[i][0];
      sample[1] = lens.clippingRange.empty() ? cam->get_farclip() : lens.clippingRange[i][1];
      /* The frame focal went through the GfCamera unit round trip: snap its ratio to 1, so the
       * frame sample equals the static projection. */
      const float zoom = zooms ? focalLength / lens.focalLength[i] : 1.0f;
      sample[2] = (fabsf(zoom - 1.0f) <= 4.0f * FLT_EPSILON) ? tanHalfFov : tanHalfFov * zoom;
      sample[3] = cam->get_viewplane_top() - cam->get_viewplane_bottom();

      sample[6] = cam->get_sensorwidth();
      sample[7] = cam->get_sensorheight();
      if (apertureChanges) {
        /* The window conformed to the image like the frame's.
         * shortcut: the kernel scales the aperture offset with the aperture, sample the offset if
         * someone animates the aperture of a shifted lens. */
        GfCamera step = dataUnconformedWindow;
        if (!lens.horizontalAperture.empty()) {
          step.SetHorizontalAperture(lens.horizontalAperture[i] / GfCamera::APERTURE_UNIT);
        }
        if (!lens.verticalAperture.empty()) {
          step.SetVerticalAperture(lens.verticalAperture[i] / GfCamera::APERTURE_UNIT);
        }
        CameraUtilConformWindow(
            &step, windowPolicy, (aspectRatio != 0.0f) ? aspectRatio : width / height);
        const float scale = step.GetVerticalAperture() / data.GetVerticalAperture();
        sample[2] *= scale;
        sample[3] *= scale;
        sample[6] = step.GetHorizontalAperture() * sensorScale;
        sample[7] = step.GetVerticalAperture() * sensorScale;
      }

      if (panorama) {
        const CyclesLensSettings &s = lens.cycles.empty() ? lens.frameCycles : lens.cycles[i];
        const float longitudeMin = GfDegreesToRadians(s.longitudeMin);
        const float latitudeMin = GfDegreesToRadians(s.latitudeMin);
        sample[4] = GfDegreesToRadians(s.fisheyeFov);
        sample[5] = s.fisheyeLens;
        sample[8] = longitudeMin - float(GfDegreesToRadians(s.longitudeMax));
        sample[9] = -longitudeMin;
        sample[10] = latitudeMin - float(GfDegreesToRadians(s.latitudeMax));
        sample[11] = -latitudeMin + M_PI_2_F;
        sample[12] = -GfDegreesToRadians(s.centralCylindricalRangeUMin);
        sample[13] = -GfDegreesToRadians(s.centralCylindricalRangeUMax);
        sample[14] = s.centralCylindricalRangeVMin;
        sample[15] = s.centralCylindricalRangeVMax;
        std::copy_n(s.fisheyePolynomial + 1, 4, sample + 16);
        sample[20] = s.fisheyePolynomial[0];
      }
    }
  }
  cam->set_intrinsic_motion(intrinsicMotion);

  /* Focus pull, iris and bokeh shape: aperture size (from the focal length and f-stop, as above), focus
   * distance, blade rotation and aperture ratio at each motion step. */
  array<float> dofMotion;
  if (numSteps > 1 && !static_cast<HdCyclesSession *>(renderParam)->depthOfFieldDisabled &&
      (!lens.fStop.empty() || !lens.focusDistance.empty() || !lens.cycles.empty() ||
       (!lens.focalLength.empty() && data.GetProjection() == GfCamera::Perspective)))
  {
    const float frameFocal = focalLength;
    const bool usesFocal = data.GetProjection() == GfCamera::Perspective;
    dofMotion.resize(numSteps * 4);
    bool changes = false;
    for (size_t i = 0; i < numSteps; ++i) {
      const float focal = usesFocal ? valueAt(lens.focalLength, i, frameFocal) : frameFocal;
      const float fStop = valueAt(lens.fStop, i, data.GetFStop());
      const float aperture = (fStop != 0.0f) ? focal / (2.0f * fStop) : 0.0f;
      const float focus = valueAt(lens.focusDistance, i, data.GetFocusDistance());
      dofMotion[i * 4 + 0] = aperture;
      dofMotion[i * 4 + 1] = focus;
      /* As in ApplyCyclesSettings. */
      dofMotion[i * 4 + 2] = lens.cycles.empty() ?
                                 cam->get_bladesrotation() :
                                 float(GfDegreesToRadians(lens.cycles[i].bladesRotation));
      dofMotion[i * 4 + 3] = lens.cycles.empty() ? cam->get_aperture_ratio() :
                                                   std::max(lens.cycles[i].apertureRatio, 0.01f);
      /* The focus distance only matters with an aperture (it is not set without one). */
      changes = changes || aperture != cam->get_aperturesize() ||
                (aperture > 0.0f && (focus != cam->get_focaldistance() ||
                                     dofMotion[i * 4 + 2] != cam->get_bladesrotation() ||
                                     dofMotion[i * 4 + 3] != cam->get_aperture_ratio()));
    }
    if (!changes) {
      dofMotion.clear();
    }
  }
  cam->set_dof_motion(dofMotion);

  cam->set_matrix(convert_camera_transform(data.GetTransform(), cam));
}

void HdCyclesCamera::ApplyCameraSettings(HdRenderParam *renderParam,
                                         const GfMatrix4d &worldToViewMatrix,
                                         const GfMatrix4d &projectionMatrix,
                                         const std::vector<GfVec4d> & /*clipPlanes*/,
                                         Camera *cam,
                                         float aspectRatio)
{
  GfCamera data;
  data.SetFromViewAndProjectionMatrix(worldToViewMatrix, projectionMatrix);

  Scene *const scene = static_cast<HdCyclesSession *>(renderParam)->session->scene.get();
  ApplyCyclesSettings(CyclesSettings(), cam, scene);
  ApplyCameraSettings(renderParam, data, CameraUtilFit, cam, aspectRatio);

  // No camera prim: no motion blur, not the transforms and shutter of the camera rendered before
  if (!SetInteractiveCameraMotion(scene, cam)) {
    array<Transform> noMotion;
    cam->set_motion(noMotion);
  }
  cam->set_use_perspective_motion(false);
  cam->set_shuttertime(1.0f);
  cam->set_motion_position(MOTION_POSITION_CENTER);
  cam->set_motion_time_offset(FLT_MAX);
}

bool HdCyclesCamera::ApplyCyclesSettings(const CyclesSettings &settings, Camera *cam, Scene *scene)
{
  // Bokeh shape of the depth of field
  cam->set_blades(uint(settings.blades));
  cam->set_bladesrotation(GfDegreesToRadians(settings.bladesRotation));
  cam->set_aperture_ratio(std::max(settings.apertureRatio, 0.01f));
  /* Resolved in every render pass: an op: image gets another file when its COP changed. */
  cam->set_aperture_image(ustring(
      settings.apertureImage.empty() ? std::string() : ResolveImageFile(settings.apertureImage)));
  cam->set_aperture_image_color(settings.apertureImageColor && !settings.apertureImage.empty());

  cam->set_rolling_shutter_type(settings.rollingShutterType == "top" ?
                                    Camera::ROLLING_SHUTTER_TOP :
                                    Camera::ROLLING_SHUTTER_NONE);
  cam->set_rolling_shutter_duration(std::clamp(settings.rollingShutterDuration, 0.0f, 1.0f));

  /* Constant (Cycles' default) without a curve, not the curve of the camera rendered before. */
  array<float> shutterCurve(RAMP_TABLE_SIZE);
  for (int i = 0; i < RAMP_TABLE_SIZE; ++i) {
    shutterCurve[i] = settings.shutterCurve.empty() ? 1.0f : settings.shutterCurve[i];
  }
  cam->set_shutter_curve(shutterCurve);

  /* Blender's Spherical Stereo: every pixel's ray starts from an eye turned around the middle of
   * the eyes, for VR panoramas, one eye per render. Only panoramic cameras: Cycles offsets
   * perspective rays in world space around world +Z, which is not up in Y-up stages (Houdini's
   * stereo camera rigs render perspective stereo), and custom cameras in camera space around
   * their view axis (+Z), which offsets the eyes along the wrong axis. Set once, see
   * ApplyCameraSettings. */
  cam->set_interocular_distance(std::max(settings.interocularDistance, 0.0f));
  cam->set_convergence_distance(settings.convergenceMode == "parallel" ?
                                    FLT_MAX :
                                    std::max(settings.convergenceDistance, 1e-5f));
  cam->set_use_pole_merge(settings.usePoleMerge);
  cam->set_pole_merge_angle_from(GfDegreesToRadians(settings.poleMergeAngleFrom));
  cam->set_pole_merge_angle_to(GfDegreesToRadians(settings.poleMergeAngleTo));
  const auto setStereo = [&](const bool spherical) {
    const Camera::StereoEye eye = !spherical                     ? Camera::STEREO_NONE :
                                  settings.stereoEye == "left"  ? Camera::STEREO_LEFT :
                                  settings.stereoEye == "right" ? Camera::STEREO_RIGHT :
                                                                  Camera::STEREO_NONE;
    cam->set_stereo_eye(eye);
    cam->set_use_spherical_stereo(eye != Camera::STEREO_NONE);
  };

  /* A custom lens (OSL camera shader, CPU and OptiX) replaces the projection, like Blender's
   * Custom camera type. Only the render camera, the dicing camera keeps the projection. */
  if (scene && cam == scene->camera) {
    /* Karma's lens falls back to the camera's projection on devices without OSL cameras. */
    if (settings.karmaLens && !RunsOslCamera(scene->device->info)) {
      static std::once_flag warned;
      std::call_once(warned, [] {
        TF_WARN("Karma lens shader needs the CPU or OptiX device, rendering without it");
      });
      if (!cam->script_name.empty()) {
        cam->clear_osl_camera(scene);
      }
    }
    else if (!settings.customScript.empty()) {
      ScriptParamQuery params(settings.scriptParams);
      cam->set_osl_camera(scene, params, settings.customScript);
      if (!cam->script_name.empty()) {
        cam->set_camera_type(CAMERA_CUSTOM);
        /* The OSL camera handles stereo itself, if at all. */
        setStereo(false);
        return true;
      }
    }
    else if (!cam->script_name.empty()) {
      cam->clear_osl_camera(scene);
    }
  }

  /* Panoramic cameras replace the USD projection. Their view plane is the whole image, the
   * sensor (aperture) is used by the fisheye lens types. */
  const SocketType *panoramaSocket = Camera::get_node_type()->find_input(ustring("panorama_type"));
  const ustring panoramaType(settings.panoramaType);
  if (settings.panoramaType == "none" || !panoramaSocket->enum_values->exists(panoramaType)) {
    setStereo(false);
    return false;
  }
  setStereo(true);
  cam->set_camera_type(CAMERA_PANORAMA);
  cam->set_panorama_type(PanoramaType((*panoramaSocket->enum_values)[panoramaType]));
  cam->set_fisheye_fov(GfDegreesToRadians(settings.fisheyeFov));
  cam->set_fisheye_lens(settings.fisheyeLens);
  cam->set_latitude_min(GfDegreesToRadians(settings.latitudeMin));
  cam->set_latitude_max(GfDegreesToRadians(settings.latitudeMax));
  cam->set_longitude_min(GfDegreesToRadians(settings.longitudeMin));
  cam->set_longitude_max(GfDegreesToRadians(settings.longitudeMax));
  cam->set_fisheye_polynomial_k0(settings.fisheyePolynomial[0]);
  cam->set_fisheye_polynomial_k1(settings.fisheyePolynomial[1]);
  cam->set_fisheye_polynomial_k2(settings.fisheyePolynomial[2]);
  cam->set_fisheye_polynomial_k3(settings.fisheyePolynomial[3]);
  cam->set_fisheye_polynomial_k4(settings.fisheyePolynomial[4]);
  cam->set_central_cylindrical_range_u_min(
      GfDegreesToRadians(settings.centralCylindricalRangeUMin));
  cam->set_central_cylindrical_range_u_max(
      GfDegreesToRadians(settings.centralCylindricalRangeUMax));
  cam->set_central_cylindrical_range_v_min(settings.centralCylindricalRangeVMin);
  cam->set_central_cylindrical_range_v_max(settings.centralCylindricalRangeVMax);
  return true;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
