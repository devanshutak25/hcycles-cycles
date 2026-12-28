/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/curves.h"
#include "hydra/geometry.inl"
#include "hydra/util.h"
#include "scene/hair.h"
#include "util/hash.h"
#include "util/types_float3.h"

#include <pxr/imaging/hd/basisCurvesSchema.h>
#include <pxr/imaging/hd/basisCurvesTopologySchema.h>

#include <array>
#include <cmath>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

bool StableCurveNormals(const Hair &hair)
{
  static const bool enabled = TfGetenvBool("HD_CYCLES_STABLE_CURVE_NORMALS", false);
  return enabled && hair.curve_shape != CURVE_RIBBON && !hair.curve_oriented;
}

/* Minimal rotation between successive tangents. At a reversal keep the axis itself. */
float3 TransportAxis(const float3 axis, const float3 from, const float3 to)
{
  const float d = 1.0f + dot(from, to);
  const float3 rotated = d > 1e-5f ? axis - (from + to) * (dot(axis, to) / d) : axis;
  return safe_normalize(rotated - to * dot(rotated, to));
}

void RepairCurveNormals(const packed_float3 *points, GfVec3f *normals, const int count)
{
  const auto tangent = [&](const int i) {
    const float3 a = make_float3(points[std::max(i - 1, 0)]);
    const float3 b = make_float3(points[std::min(i + 1, count - 1)]);
    const float3 delta = b - a;
    if (len_squared(delta) > 0.0f) {
      return safe_normalize(delta);
    }
    return safe_normalize_fallback(b - make_float3(points[i]), make_float3(0, 0, 1));
  };
  const auto read = [&](const int i) {
    return make_float3(normals[i][0], normals[i][1], normals[i][2]);
  };
  const auto write = [&](const int i, const float3 n) { normals[i] = GfVec3f(n.x, n.y, n.z); };

  int last = -1;
  float3 axis = zero_float3();
  for (int i = 0; i < count; ++i) {
    const float3 t = tangent(i);
    const float3 n = read(i);
    const float3 projected = n - t * dot(n, t);
    /* Treat alignment within about 0.06 degrees as degenerate, independent of magnitude. */
    if (!isfinite_safe(projected) || !(len_squared(projected) > 1e-6f * len_squared(n))) {
      if (last >= 0) {
        axis = TransportAxis(axis, tangent(i - 1), t);
        write(i, axis);
      }
      continue;
    }

    const float3 target = safe_normalize(projected);
    if (last < 0) {
      /* Leading gap. */
      axis = target;
      for (int j = i - 1; j >= 0; --j) {
        axis = TransportAxis(axis, tangent(j + 1), tangent(j));
        write(j, axis);
      }
    }
    else if (i > last + 1) {
      /* Spread the remaining signed twist over the gap, leaving both anchors untouched. */
      axis = TransportAxis(axis, tangent(i - 1), t);
      const float twist = std::atan2(dot(t, cross(axis, target)), dot(axis, target));
      for (int j = last + 1; j < i; ++j) {
        const float angle = twist * float(j - last) / float(i - last);
        const float3 a = read(j);
        write(j, a * std::cos(angle) + cross(tangent(j), a) * std::sin(angle));
      }
    }
    last = i;
    axis = target;
  }

  if (last < 0 && count > 0) {
    /* No anchors. Choose one frame for the entire strand. */
    float3 unused;
    make_orthonormals(tangent(0), &axis, &unused);
    write(0, axis);
    for (int i = 1; i < count; ++i) {
      axis = TransportAxis(axis, tangent(i - 1), tangent(i));
      write(i, axis);
    }
  }
}

template<typename T> VtValue ApplyKeyMap(const HdCyclesCurveKeyMap &map, const VtArray<T> &values)
{
  VtArray<T> keys(map.size());
  for (size_t key = 0; key < map.size(); ++key) {
    T sum(0.0f);
    for (int i = map.start[key]; i < map.start[key + 1]; ++i) {
      if (size_t(map.terms[i].first) < values.size()) {
        sum += values[map.terms[i].first] * map.terms[i].second;
      }
    }
    keys[key] = sum;
  }
  return VtValue(std::move(keys));
}

/* Weights of the 4 control points of a cubic segment at t. */
std::array<float, 4> CubicWeights(const TfToken &basis, const float t)
{
  const float s = 1.0f - t;
  if (basis == HdTokens->bspline) {
    return {s * s * s / 6.0f,
            (3.0f * t * t * t - 6.0f * t * t + 4.0f) / 6.0f,
            (-3.0f * t * t * t + 3.0f * t * t + 3.0f * t + 1.0f) / 6.0f,
            t * t * t / 6.0f};
  }
  if (basis == HdTokens->catmullRom) {
    return {0.5f * (-t * t * t + 2.0f * t * t - t),
            0.5f * (3.0f * t * t * t - 5.0f * t * t + 2.0f),
            0.5f * (-3.0f * t * t * t + 4.0f * t * t + t),
            0.5f * (t * t * t - t * t)};
  }
  /* Bezier (also the fallback for Hydra's unsupported bases). */
  return {s * s * s, 3.0f * t * s * s, 3.0f * t * t * s, t * t * t};
}

class KeyMapBuilder {
 public:
  explicit KeyMapBuilder(HdCyclesCurveKeyMap &map) : _map(map)
  {
    _map = HdCyclesCurveKeyMap();
  }
  void AddTerm(const int index, const float weight)
  {
    if (weight != 0.0f) {
      _map.terms.emplace_back(index, weight);
    }
  }
  void EndKey()
  {
    if (_map.start.empty()) {
      _map.start.push_back(0);
    }
    _map.start.push_back(int(_map.terms.size()));
  }

 private:
  HdCyclesCurveKeyMap &_map;
};

}  // namespace

VtValue HdCyclesCurveKeyMap::Apply(const VtValue &value) const
{
  if (empty() || value.GetArraySize() != sourceSize) {
    return value;
  }
  if (value.IsHolding<VtFloatArray>()) {
    return ApplyKeyMap(*this, value.UncheckedGet<VtFloatArray>());
  }
  if (value.IsHolding<VtVec2fArray>()) {
    return ApplyKeyMap(*this, value.UncheckedGet<VtVec2fArray>());
  }
  if (value.IsHolding<VtVec3fArray>()) {
    return ApplyKeyMap(*this, value.UncheckedGet<VtVec3fArray>());
  }
  if (value.IsHolding<VtVec4fArray>()) {
    return ApplyKeyMap(*this, value.UncheckedGet<VtVec4fArray>());
  }
  return value;
}

HdCyclesCurves::HdCyclesCurves(const SdfPath &rprimId) : HdCyclesGeometry(rprimId) {}

HdCyclesCurves::~HdCyclesCurves() = default;

HdDirtyBits HdCyclesCurves::GetInitialDirtyBitsMask() const
{
  HdDirtyBits bits = HdCyclesGeometry::GetInitialDirtyBitsMask();
  bits |= HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyWidths |
          HdChangeTracker::DirtyPrimvar | HdChangeTracker::DirtyNormals |
          HdChangeTracker::DirtyTopology;
  return bits;
}

HdDirtyBits HdCyclesCurves::_PropagateDirtyBits(HdDirtyBits bits) const
{
  if (bits & (HdChangeTracker::DirtyTopology)) {
    // Changing topology clears the geometry, so need to populate everything again
    bits |= HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyWidths |
            HdChangeTracker::DirtyPrimvar;
  }
  /* Only the primvars that the material reads are exported. */
  if (bits & HdChangeTracker::DirtyMaterialId) {
    bits |= HdChangeTracker::DirtyPrimvar;
  }

  return bits;
}

void HdCyclesCurves::Populate(HdSceneDelegate *sceneDelegate, HdDirtyBits dirtyBits, bool &rebuild)
{
  /* Normals edits only dirty the normals; PopulatePrimvars reads them (oriented ribbons, shaders). */
  if (dirtyBits & HdChangeTracker::DirtyNormals) {
    dirtyBits |= HdChangeTracker::DirtyPrimvar;
  }
  /* The curve shape and Karma's Width Scale are constant primvars, whose edits only dirty the
   * primvars: a new shape builds the curves again, a new scale the radii. */
  if (dirtyBits & HdChangeTracker::DirtyPrimvar) {
    const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(
        GetPrim(sceneDelegate, GetId()).dataSource);
    bool oriented;
    bool flat;
    const int shape = GetCurveShape(primvars, oriented, flat);
    if (shape != _curveShape || oriented != _geom->curve_oriented ||
        flat != _geom->curve_flat_normals)
    {
      dirtyBits |= HdChangeTracker::DirtyTopology | HdChangeTracker::DirtyPoints |
                   HdChangeTracker::DirtyWidths;
    }
    const float widthScale = KarmaWidthScale(primvars);
    if (widthScale != _widthScale) {
      _widthScale = widthScale;
      dirtyBits |= HdChangeTracker::DirtyWidths;
    }
  }

  if (HdChangeTracker::IsTopologyDirty(dirtyBits, GetId())) {
    PopulateTopology(sceneDelegate);
  }

  if (dirtyBits & HdChangeTracker::DirtyPoints) {
    PopulatePoints(sceneDelegate);
  }

  /* Also with new points: the radii have the motion steps of the points. */
  if (dirtyBits & (HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyWidths)) {
    PopulateWidths(sceneDelegate);
  }

  if (dirtyBits & HdChangeTracker::DirtyPrimvar) {
    PopulatePrimvars(sceneDelegate);
  }
  else if ((dirtyBits & HdChangeTracker::DirtyPoints) && StableCurveNormals(*_geom) &&
           _geom->attributes.find(ATTR_STD_VERTEX_NORMAL))
  {
    /* Recompute from authored normals when only the tangents changed. */
    PopulatePrimvars(sceneDelegate);
  }

  if (dirtyBits & (HdChangeTracker::DirtyTopology | HdChangeTracker::DirtyPoints |
                   HdChangeTracker::DirtyPrimvar))
  {
    PopulateCurveAttributes();
  }

  rebuild = (_geom->position_is_modified()) || (_geom->radius_is_modified());
  /* Embree copies the normals of oriented ribbons: rebuild their BVH, with the geometry tagged
   * modified (an attribute edit alone builds no BVH).
   * shortcut: rebuild on every primvar edit of oriented ribbons; refit if that is slow. */
  if (_geom->traced_oriented() &&
      (dirtyBits & (HdChangeTracker::DirtyPrimvar | HdChangeTracker::DirtyNormals)))
  {
    rebuild = true;
    _geom->tag_modified();
  }
  /* An attribute-only edit changes no socket, so Sync would not tag the geometry. It needs no BVH
   * update, like a mesh's. */
  if ((dirtyBits & HdChangeTracker::DirtyPrimvar) && !_geom->is_modified()) {
    _geom->tag_update((Scene *)_geom->get_owner(), false);
  }
}

/* Curves Info Intercept, Length and Random, like Blender: the key's length along the curve
 * divided by the curve length, the length of the polyline through the keys, a hash of the curve
 * index. */
void HdCyclesCurves::PopulateCurveAttributes()
{
  Scene *const scene = (Scene *)_geom->get_owner();
  const AttributeStandard standards[] = {
      ATTR_STD_CURVE_INTERCEPT, ATTR_STD_CURVE_LENGTH, ATTR_STD_CURVE_RANDOM};
  float *data[3] = {};
  for (int i = 0; i < 3; ++i) {
    if (_geom->need_attribute(scene, standards[i])) {
      Attribute *const attr = _geom->attributes.add(standards[i]);
      data[i] = attr->data_for_write<float>();
      attr->modified = true;
    }
    else {
      _geom->attributes.remove(standards[i]);
    }
  }
  float *intercept = data[0];
  float *length = data[1];
  float *random = data[2];

  const Attribute *attr_P = _geom->attributes.find(ATTR_STD_POSITION);
  const packed_float3 *keys = attr_P ? attr_P->data<packed_float3>() : nullptr;
  for (size_t curve = 0; curve < _geom->num_curves(); ++curve) {
    if (random) {
      random[curve] = hash_uint2_to_float(uint(curve), 0);
    }
    if (!(intercept || length) || !keys) {
      continue;
    }
    const Hair::Curve c = _geom->get_curve(curve);
    float total = 0.0f;
    for (int k = 0; k < c.num_keys; ++k) {
      const int key = c.first_key + k;
      if (k > 0) {
        total += len(make_float3(keys[key]) - make_float3(keys[key - 1]));
      }
      if (intercept) {
        intercept[key] = total;
      }
    }
    if (intercept && total > 0.0f) {
      for (int k = 1; k < c.num_keys; ++k) {
        intercept[c.first_key + k] /= total;
      }
    }
    if (length) {
      length[curve] = total;
    }
  }
}

void HdCyclesCurves::PopulatePoints(HdSceneDelegate *sceneDelegate)
{
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  const VtValue value = ReadPrimvar(primvars, HdTokens->points);
  Attribute *attr_P = _geom->attributes.add(ATTR_STD_POSITION);

  /* The key map needs all control points. */
  _pointsCollapsed = !value.IsHolding<VtVec3fArray>() ||
                     (_vertexMap.empty() ? value.GetArraySize() < _geom->num_keys() :
                                           value.GetArraySize() != _numControlPoints);
  if (_pointsCollapsed) {
    TF_WARN("Invalid points data for %s", GetId().GetText());
    /* The keys are already allocated and not initialized: collapse the curves, with radius 0 from
     * PopulateWidths, as round curves of any radius would still show. */
    attr_P->remove_motion();
    _positionTimes.clear();
    std::fill_n(
        attr_P->data_for_write<packed_float3>(), _geom->num_keys(), packed_float3(zero_float3()));
    _geom->tag_position_modified();
    return;
  }

  const auto &points = value.UncheckedGet<VtVec3fArray>();

  /* Radius has no motion steps, Cycles uses the center one for all. */
  if (!_vertexMap.empty()) {
    SetPositions(attr_P,
                 primvars,
                 points,
                 _geom->num_keys(),
                 [this](const VtVec3fArray &controlPoints) {
                   return _vertexMap.Apply(VtValue(controlPoints)).UncheckedGet<VtVec3fArray>();
                 });
    return;
  }

  SetPositions(attr_P, primvars, points, _geom->num_keys());
}

void HdCyclesCurves::PopulateWidths(HdSceneDelegate *sceneDelegate)
{
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  const VtValue value = ReadPrimvar(primvars, HdTokens->widths);
  const HdInterpolation widthsInterpolation = ReadPrimvarInterpolation(primvars, HdTokens->widths);
  Attribute *attr_R = _geom->attributes.add(ATTR_STD_RADIUS);

  if (_pointsCollapsed) {
    attr_R->remove_motion();
    std::fill_n(_geom->get_radius_for_write(), _geom->num_keys(), 0.0f);
    return;
  }
  if (!value.IsHolding<VtFloatArray>()) {
    /* Without widths, width 1 like Karma and Storm. */
    if (!value.IsEmpty()) {
      TF_WARN("Invalid widths data for %s", GetId().GetText());
    }
    attr_R->remove_motion();
    std::fill_n(_geom->get_radius_for_write(), _geom->num_keys(), 0.5f * _widthScale);
    return;
  }

  /* Radii at the keys: vertex widths follow the curve basis, varying ones are linear. Times
   * Karma's Width Scale. */
  const float halfScale = 0.5f * _widthScale;
  const auto setRadius = [&](const VtValue &widthsValue, float *radius) {
    if (!widthsValue.IsHolding<VtFloatArray>()) {
      return false;
    }
    /* One value is the width of every curve, whatever its interpolation. */
    const HdInterpolation interpolation = widthsValue.GetArraySize() == 1 ?
                                              HdInterpolationConstant :
                                              widthsInterpolation;
    const VtValue keyValue = (interpolation == HdInterpolationVertex) ?
                                 _vertexMap.Apply(widthsValue) :
                             (interpolation == HdInterpolationVarying ||
                              interpolation == HdInterpolationFaceVarying) ?
                                 _varyingMap.Apply(widthsValue) :
                                 widthsValue;
    const auto &widths = keyValue.UncheckedGet<VtFloatArray>();

    if (interpolation == HdInterpolationConstant && !widths.empty()) {
      std::fill_n(radius, _geom->num_keys(), widths[0] * halfScale);
    }
    else if (interpolation == HdInterpolationUniform) {
      if (widths.size() != _geom->num_curves()) {
        return false;
      }
      for (size_t curve = 0; curve < _geom->num_curves(); ++curve) {
        const Hair::Curve c = _geom->get_curve(curve);
        std::fill_n(radius + c.first_key, c.num_keys, widths[curve] * halfScale);
      }
    }
    else if (widths.size() == _geom->num_keys()) {
      for (size_t i = 0; i < _geom->num_keys(); ++i) {
        radius[i] = widths[i] * halfScale;
      }
    }
    else {
      return false;
    }
    return true;
  };

  if (!setRadius(value, _geom->get_radius_for_write())) {
    TF_WARN("Invalid widths data for %s", GetId().GetText());
    attr_R->remove_motion();
    std::fill_n(_geom->get_radius_for_write(), _geom->num_keys(), halfScale);
    return;
  }

  /* Motion blur: radii at the motion steps of the points, when the widths are animated. Cycles
   * reads the radius steps with the position steps, so they need the same number. */
  const Attribute *attr_P = _geom->attributes.find(ATTR_STD_POSITION);
  const HdSampledDataSourceHandle widthsDs =
      primvars.GetPrimvar(HdTokens->widths).GetFlattenedPrimvarValue();
  const int numSteps = int(_geom->get_motion_steps());
  if (!attr_P || !attr_P->has_motion() || !MovesOver(widthsDs, _positionTimes)) {
    attr_R->remove_motion();
    return;
  }
  attr_R->add_motion(_geom);
  for (int step = 0; step < numSteps; ++step) {
    const int attrStep = attr_R->time_step_to_attr_step(step, numSteps);
    if (attrStep != 0 && !setRadius(widthsDs->GetValue(_positionTimes[step]),
                                    attr_R->data_for_write<float>(attrStep)))
    {
      attr_R->remove_motion(); /* Changing topology. */
      break;
    }
  }
  _geom->tag_radius_modified();
}

void HdCyclesCurves::PopulatePrimvars(HdSceneDelegate *sceneDelegate)
{
  Scene *const scene = (Scene *)_geom->get_owner();

  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  const TfToken uvName = FindUVPrimvar(primvars);

  const std::pair<HdInterpolation, AttributeElement> interpolations[] = {
      std::make_pair(HdInterpolationVertex, ATTR_ELEMENT_CURVE_KEY),
      std::make_pair(HdInterpolationVarying, ATTR_ELEMENT_CURVE_KEY),
      std::make_pair(HdInterpolationFaceVarying, ATTR_ELEMENT_CURVE_KEY),
      std::make_pair(HdInterpolationUniform, ATTR_ELEMENT_CURVE),
      std::make_pair(HdInterpolationConstant, ATTR_ELEMENT_OBJECT),
  };

  for (const auto &interpolation : interpolations) {
    for (const TfToken &primvarName : PrimvarNamesAtInterpolation(primvars, interpolation.first)) {
      // Skip special primvars that are handled separately
      if (primvarName == HdTokens->points || primvarName == HdTokens->widths) {
        continue;
      }

      VtValue value = PrimvarAsFloats(ReadPrimvar(primvars, primvarName));
      if (value.IsEmpty()) {
        continue;
      }
      const auto toKeys = [&](const VtValue &controlPoints) {
        return interpolation.first == HdInterpolationVertex ? _vertexMap.Apply(controlPoints) :
               interpolation.first == HdInterpolationUniform ||
                       interpolation.first == HdInterpolationConstant ?
                                                              controlPoints :
                                                              _varyingMap.Apply(controlPoints);
      };
      value = toKeys(value);

      AttributeStandard std = PrimvarStandard(primvars, primvarName, uvName);
      /* Oriented ribbons face their normals, varying ones too. */
      if (primvarName == HdTokens->normals &&
          (interpolation.first == HdInterpolationVertex ||
           (_geom->curve_oriented && interpolation.first == HdInterpolationVarying)))
      {
        std = ATTR_STD_VERTEX_NORMAL;
      }
      else if (std == ATTR_STD_VERTEX_COLOR && interpolation.first == HdInterpolationConstant) {
        SetInstanceColor(value);
      }
      else if (primvarName == HdTokens->displayOpacity &&
               interpolation.first == HdInterpolationConstant)
      {
        SetInstanceAlpha(value);
      }

      // Skip attributes that are not needed
      std::vector<ustring> names = RequestedPrimvarNames(_geom, scene, primvars, primvarName, std);
      const ustring ownName(primvarName.GetString());
      if (std == ATTR_STD_VERTEX_NORMAL && _geom->curve_oriented &&
          std::find(names.begin(), names.end(), ownName) == names.end())
      {
        names.push_back(ownName);
      }
      if (names.empty()) {
        continue;
      }

      std::vector<VtValue> steps = std == ATTR_STD_VERTEX_NORMAL ?
                                       std::vector<VtValue>() :
                                       ReadPrimvarSteps(primvars, primvarName);
      for (VtValue &step : steps) {
        step = toKeys(step);
      }
      if (!steps.empty()) {
        value = steps[steps.size() / 2];
      }

      AttributeElement elem = interpolation.second;
      if (std == ATTR_STD_VERTEX_NORMAL) {
        elem = ATTR_ELEMENT_CURVE_KEY_NORMAL;
        if (StableCurveNormals(*_geom) && interpolation.first == HdInterpolationVertex &&
            value.IsHolding<VtVec3fArray>() && value.GetArraySize() == _geom->num_keys())
        {
          const Attribute *position = _geom->attributes.find(ATTR_STD_POSITION);
          if (position && !_pointsCollapsed && _geom->num_keys() > 0) {
            const packed_float3 *points = position->data<packed_float3>();
            VtVec3fArray normals = value.UncheckedGet<VtVec3fArray>();
            GfVec3f *data = normals.data();
            for (size_t curve = 0; curve < _geom->num_curves(); ++curve) {
              const Hair::Curve c = _geom->get_curve(curve);
              RepairCurveNormals(points + c.first_key, data + c.first_key, c.num_keys);
            }
            value = VtValue(std::move(normals));
          }
        }
      }
      else if (std == ATTR_STD_UV) {
        value = PrimvarAsFloat2(value); /* Cycles stores UVs as float2. */
        for (VtValue &step : steps) {
          step = PrimvarAsFloat2(step);
        }
      }

      for (const ustring &name : names) {
        SetPrimvarAttribute(_geom->attributes,
                            name,
                            value,
                            elem,
                            name == ownName ? std : ATTR_STD_NONE,
                            false,
                            steps);
      }
    }
  }

  RemoveStalePrimvarAttributes(_geom->attributes);

  /* Oriented ribbons without normals face the object's +Z axis, like Karma's. */
  if (_geom->curve_oriented && !_geom->attributes.find(ATTR_STD_VERTEX_NORMAL)) {
    Attribute *const attr_N = _geom->attributes.add(ATTR_STD_VERTEX_NORMAL);
    std::fill_n(attr_N->data_for_write<packed_normal>(),
                _geom->num_keys(),
                packed_normal(make_float3(0.0f, 0.0f, 1.0f)));
    /* Until a later sync has authored normals. */
    _primvarAttributes.emplace_back(attr_N->name, attr_N->std);
  }
}

void HdCyclesCurves::PopulateTopology(HdSceneDelegate *sceneDelegate)
{
  // Clear geometry before populating it again with updated topology
  _geom->clear(true);

  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  bool oriented;
  bool flat;
  _curveShape = GetCurveShape(HdPrimvarsSchema::GetFromParent(prim.dataSource), oriented, flat);
  _geom->curve_shape = CurveShapeType(_curveShape);
  _geom->curve_oriented = oriented;
  _geom->curve_flat_normals = flat;
  const HdBasisCurvesTopologySchema topoSchema =
      HdBasisCurvesSchema::GetFromParent(prim.dataSource).GetTopology();

  TfToken curveType = HdTokens->linear;
  if (auto ds = topoSchema.GetType()) {
    curveType = ds->GetTypedValue(0.0f);
  }
  TfToken curveBasis = HdTokens->bezier;
  if (auto ds = topoSchema.GetBasis()) {
    curveBasis = ds->GetTypedValue(0.0f);
  }
  TfToken curveWrap = HdTokens->nonperiodic;
  if (auto ds = topoSchema.GetWrap()) {
    curveWrap = ds->GetTypedValue(0.0f);
  }
  VtIntArray curveVertexCounts;
  if (auto ds = topoSchema.GetCurveVertexCounts()) {
    curveVertexCounts = ds->GetTypedValue(0.0f);
  }
  VtIntArray curveIndices;
  if (auto ds = topoSchema.GetCurveIndices()) {
    curveIndices = ds->GetTypedValue(0.0f);
  }
  size_t numIndices = 0;
  for (const int count : std::as_const(curveVertexCounts)) {
    numIndices += size_t(std::max(count, 0));
  }
  const bool indexed = !curveIndices.empty();
  if (indexed && (numIndices > curveIndices.size() ||
                  *std::ranges::min_element(std::as_const(curveIndices)) < 0))
  {
    TF_WARN("Invalid curve indices for %s", GetId().GetText());
    curveVertexCounts = VtIntArray();
  }
  /* USD's bounds and origin draw modes send indexed segments: every two indices are a line of its
   * own. shortcut: no uniform primvars on segments, split those too when a client sends them. */
  else if (curveType == HdTokens->linear && curveWrap == HdTokens->segmented) {
    curveVertexCounts = VtIntArray(numIndices / 2, 2);
  }
  const HdBasisCurvesTopology topology(
      curveType, curveBasis, curveWrap, curveVertexCounts, curveIndices);

  const VtIntArray vertCounts = topology.GetCurveVertexCounts();
  const bool cubic = curveType == HdTokens->cubic;
  const bool periodic = curveWrap == HdTokens->periodic;
  const bool pinned = curveWrap == HdTokens->pinned;

  /* Linear curves are Cycles' linear 3D curves (ribbons are always Catmull-Rom). */
  if (!cubic && _geom->curve_shape == CURVE_THICK) {
    _geom->curve_shape = CURVE_THICK_LINEAR;
  }

  /* Cycles' Catmull-Rom keys: the curve sampled 2 (B-spline, Catmull-Rom) or 3 (Bezier) times
   * per segment, which also keeps the end tangents of Catmull-Rom curves (Cycles' own end keys
   * are doubled). Periodic curves end with their first key again. Pinned B-spline and
   * Catmull-Rom curves get phantom end points (2 P0 - P1). */
  const TfToken basis = (curveBasis == HdTokens->bspline || curveBasis == HdTokens->catmullRom) ?
                            curveBasis :
                            HdTokens->bezier;
  /* A curve without control points gets one zero key from the key map: Cycles counts a segment
   * less than keys per curve. */
  const bool identity = !cubic && !periodic && !indexed &&
                        std::ranges::all_of(vertCounts, [](const int count) { return count > 0; });
  _numControlPoints = 0;
  for (const int count : vertCounts) {
    _numControlPoints += size_t(std::max(count, 0));
  }
  std::vector<int> keyCounts;
  for (const int count : vertCounts) {
    keyCounts.push_back(std::max(count, 0));
  }

  if (identity) {
    _vertexMap = HdCyclesCurveKeyMap();
    _varyingMap = HdCyclesCurveKeyMap();
  }
  else {
    KeyMapBuilder vertex(_vertexMap);
    KeyMapBuilder varying(_varyingMap);
    const int samples = !cubic ? 1 : basis == HdTokens->bezier ? 3 : 2;
    const int vstep = (cubic && basis == HdTokens->bezier) ? 3 : 1;
    size_t cvOffset = 0;
    size_t varyingOffset = 0;
    for (size_t curve = 0; curve < vertCounts.size(); ++curve) {
      const int n = std::max(vertCounts[curve], 0);
      /* Segments and the control point index of each segment's first point. */
      int numSegments = 0;
      int firstPoint = 0;
      if (!cubic) {
        numSegments = periodic ? n : n - 1;
      }
      else if (basis == HdTokens->bezier) {
        numSegments = periodic ? n / 3 : (n - 1) / 3;
      }
      else {
        numSegments = periodic ? n : pinned ? n - 1 : n - 3;
        firstPoint = pinned ? -1 : 0;
      }
      const int numVarying = !cubic ? n : periodic ? numSegments : numSegments + 1;

      const auto addPoint = [&](const int i, const float weight) {
        if (periodic) {
          vertex.AddTerm(int(cvOffset) + (i % n + n) % n, weight);
        }
        else if (i < 0) { /* Pinned phantom points. */
          vertex.AddTerm(int(cvOffset), 2.0f * weight);
          vertex.AddTerm(int(cvOffset) + 1, -weight);
        }
        else if (i >= n) {
          vertex.AddTerm(int(cvOffset) + n - 1, 2.0f * weight);
          vertex.AddTerm(int(cvOffset) + n - 2, -weight);
        }
        else {
          vertex.AddTerm(int(cvOffset) + i, weight);
        }
      };
      const auto addKey = [&](const int segment, const float t) {
        if (!cubic) {
          addPoint(segment + (t > 0.0f ? 1 : 0), 1.0f);
        }
        else {
          const std::array<float, 4> weights = CubicWeights(basis, t);
          for (int j = 0; j < 4; ++j) {
            addPoint(firstPoint + segment * vstep + j, weights[j]);
          }
        }
        vertex.EndKey();
        const int v0 = segment % std::max(numVarying, 1);
        const int v1 = (segment + 1) % std::max(numVarying, 1);
        varying.AddTerm(int(varyingOffset) + v0, 1.0f - t);
        varying.AddTerm(int(varyingOffset) + v1, t);
        varying.EndKey();
      };

      if (numSegments < 1 || n < (cubic ? (basis == HdTokens->bezier ? 4 : 2) : 2)) {
        /* Not a valid curve: its control points as keys (one zero key without any). */
        for (int i = 0; i < std::max(n, 1); ++i) {
          if (n > 0) {
            vertex.AddTerm(int(cvOffset) + std::min(i, n - 1), 1.0f);
          }
          vertex.EndKey();
          if (numVarying > 0) {
            varying.AddTerm(int(varyingOffset) + std::min(i, numVarying - 1), 1.0f);
          }
          varying.EndKey();
        }
        keyCounts[curve] = std::max(n, 1);
      }
      else {
        for (int segment = 0; segment < numSegments; ++segment) {
          for (int sample = 0; sample < samples; ++sample) {
            addKey(segment, float(sample) / float(samples));
          }
        }
        /* The end of the last segment; periodic curves end at their start. */
        if (periodic) {
          addKey(0, 0.0f);
        }
        else {
          addKey(numSegments - 1, 1.0f);
        }
        keyCounts[curve] = numSegments * samples + 1;
      }
      cvOffset += n;
      varyingOffset += std::max(numVarying, 0);
    }
    _vertexMap.sourceSize = _numControlPoints;
    _varyingMap.sourceSize = varyingOffset;
    if (indexed && _numControlPoints > 0) {
      /* The control points, and the varying values of linear curves, are in index order. */
      const VtIntArray &indices = topology.GetCurveIndices();
      _numControlPoints = size_t(*std::ranges::max_element(indices)) + 1;
      const auto applyIndices = [&](HdCyclesCurveKeyMap &map) {
        for (auto &term : map.terms) {
          term.first = indices[term.first];
        }
        map.sourceSize = _numControlPoints;
      };
      applyIndices(_vertexMap);
      if (!cubic) {
        applyIndices(_varyingMap);
      }
    }
  }

  size_t numKeys = 0;
  for (const int count : keyCounts) {
    numKeys += count;
  }
  _geom->resize_curves(topology.GetNumCurves(), numKeys);

  int *curve_first_key = _geom->get_curve_first_key().data();

  for (int curve = 0, key = 0; curve < topology.GetNumCurves(); ++curve) {
    // Always reference shader at index zero, which is the primitive material
    curve_first_key[curve] = key;

    key += keyCounts[curve];
  }

  std::ranges::fill(_geom->get_curve_shader(), 0);

  _geom->tag_curve_first_key_modified();
  _geom->tag_curve_shader_modified();
}

int HdCyclesCurves::GetCurveShape(const HdPrimvarsSchema &primvars,
                                  bool &oriented,
                                  bool &flat) const
{
  /* Vertex or varying normals (PopulatePrimvars). */
  const HdInterpolation normals = ReadPrimvarInterpolation(primvars, HdTokens->normals);
  const bool hasNormals = normals == HdInterpolationVertex || normals == HdInterpolationVarying;
  oriented = false;
  flat = false;
  /* Blender's Curves Shape for this object ("ribbon", "thick" or "thick_linear"), or "oriented":
   * ribbons facing the normals. */
  const VtValue cycles = GetObjectSetting(primvars, "curve_shape");
  const std::string shape = cycles.IsHolding<TfToken>() ?
                                cycles.UncheckedGet<TfToken>().GetString() :
                                VtValue::Cast<std::string>(cycles).GetWithDefault(std::string());
  if (shape == "ribbon" || shape == "thick" || shape == "thick_linear" || shape == "oriented") {
    oriented = shape == "oriented";
    return shape == "thick"        ? CURVE_THICK :
           shape == "thick_linear" ? CURVE_THICK_LINEAR :
                                     CURVE_RIBBON;
  }
  /* Karma's Render Curves As of the object, else of the render settings unless a Cycles Shape is
   * authored (its Flat Ribbons shade flat), else the scene's shape (with Cycles' rounded
   * normals). */
  static const TfToken karmaCurveStyle("karma:object:curve_style");
  VtValue karmaStyle = ReadPrimvar(primvars, karmaCurveStyle);
  if (karmaStyle.IsEmpty()) {
    karmaStyle = _session->GetKarmaCurveStyle();
  }
  const int karma = KarmaCurveShape(karmaStyle, hasNormals, oriented);
  if (karma >= 0) {
    flat = KarmaFlatRibbons(karmaStyle);
    return karma;
  }
  return static_cast<const Scene *>(_geom->get_owner())->params.hair_shape;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
