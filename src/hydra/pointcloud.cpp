/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/pointcloud.h"
#include "hydra/geometry.inl"
#include "hydra/material.h"
#include "hydra/splat_rotation.h"
#include "hydra/util.h"
#include "scene/pointcloud.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "util/color.h"
#include "util/colorspace.h"
#include "util/hash.h"
#include "util/tbb.h"
#include "util/types_spherical_harmonics.h"

#include <pxr/base/gf/quatf.h>
#include <pxr/base/gf/quath.h>

#include <algorithm>
#include <cfloat>
#include <cmath>

HDCYCLES_NAMESPACE_OPEN_SCOPE

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
    (ids)
    (age)
    (life)
    (positions)
    (orientations)
    (scales)
    (opacities)
    ((radianceSphericalHarmonicsCoefficients, "radiance:sphericalHarmonicsCoefficients"))
    ((radianceSphericalHarmonicsDegree, "radiance:sphericalHarmonicsDegree"))
    ((gsplatRelight, "cycles:gsplat:relight"))
    ((gsplatEmission, "cycles:gsplat:emission"))
    ((gsplatAlbedo, "gsplat_albedo"))
    (restorient)
);
// clang-format on

namespace {

/* Primvars of a particle field: float or half arrays (Hydra keeps the names of the float
 * attributes for both), at a shutter time for the motion steps. */
VtValue ReadSplatPrimvar(const HdPrimvarsSchema &primvars, const TfToken &name, const float time)
{
  const HdSampledDataSourceHandle ds = primvars ?
                                           primvars.GetPrimvar(name).GetFlattenedPrimvarValue() :
                                           nullptr;
  return ds ? ds->GetValue(time) : VtValue();
}

VtVec3fArray ReadSplatFloat3(const HdPrimvarsSchema &primvars,
                             const TfToken &name,
                             const float time = 0.0f)
{
  const VtValue value = PrimvarAsFloats(ReadSplatPrimvar(primvars, name, time));
  return value.IsHolding<VtVec3fArray>() ? value.UncheckedGet<VtVec3fArray>() : VtVec3fArray();
}

VtFloatArray ReadSplatFloat(const HdPrimvarsSchema &primvars,
                            const TfToken &name,
                            const float time = 0.0f)
{
  const VtValue value = PrimvarAsFloats(ReadSplatPrimvar(primvars, name, time));
  return value.IsHolding<VtFloatArray>() ? value.UncheckedGet<VtFloatArray>() : VtFloatArray();
}

std::vector<Quaternion> ReadSplatOrientations(const HdPrimvarsSchema &primvars,
                                              const float time = 0.0f)
{
  const VtValue value = ReadSplatPrimvar(primvars, _tokens->orientations, time);
  std::vector<Quaternion> result;
  const auto add = [&](const auto &quats) {
    result.reserve(quats.size());
    for (const auto &q : quats) {
      const auto &i = q.GetImaginary();
      result.push_back(make_quaternion(float(q.GetReal()), float(i[0]), float(i[1]), float(i[2])));
    }
  };
  if (value.IsHolding<VtQuatfArray>()) {
    add(value.UncheckedGet<VtQuatfArray>());
  }
  else if (value.IsHolding<VtQuathArray>()) {
    add(value.UncheckedGet<VtQuathArray>());
  }
  return result;
}

}  // namespace

HdCyclesPoints::HdCyclesPoints(const SdfPath &rprimId, const bool gaussianSplats)
    : HdCyclesGeometry(rprimId), _gaussianSplats(gaussianSplats)
{
}

HdCyclesPoints::~HdCyclesPoints() = default;

HdDirtyBits HdCyclesPoints::GetInitialDirtyBitsMask() const
{
  HdDirtyBits bits = HdCyclesGeometry::GetInitialDirtyBitsMask();
  bits |= HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyWidths |
          HdChangeTracker::DirtyPrimvar | HdChangeTracker::DirtyNormals;
  return bits;
}

HdDirtyBits HdCyclesPoints::_PropagateDirtyBits(HdDirtyBits bits) const
{
  // Points and widths always have to be updated together
  if (bits & (HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyWidths)) {
    bits |= HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyWidths;
  }
  /* Only the primvars that the material reads are exported, for splats also gsplat_albedo. */
  if (bits & HdChangeTracker::DirtyMaterialId) {
    bits |= HdChangeTracker::DirtyPrimvar;
  }

  return bits;
}

void HdCyclesPoints::Populate(HdSceneDelegate *sceneDelegate, HdDirtyBits dirtyBits, bool &rebuild)
{
  /* Normals edits only dirty the normals; PopulatePrimvars reads them (oriented discs, shaders). */
  if (dirtyBits & HdChangeTracker::DirtyNormals) {
    dirtyBits |= HdChangeTracker::DirtyPrimvar;
  }
  /* An attribute-only edit (age and life, the lifetime) changes no socket, so Sync would not tag
   * the geometry. It needs no BVH update, like a mesh's. */
  const auto tagAttributeEdit = [&]() {
    if ((dirtyBits & HdChangeTracker::DirtyPrimvar) && !_geom->is_modified()) {
      _geom->tag_update((Scene *)_geom->get_owner(), false);
    }
  };
  if (_gaussianSplats) {
    if (dirtyBits & HdChangeTracker::DirtyPrimvar) {
      UpdateRelightShader(sceneDelegate);
    }
    /* The splat data are primvars ("positions" is not Hydra's points). */
    if (dirtyBits & (HdChangeTracker::DirtyPrimvar | HdChangeTracker::DirtyPoints |
                     HdChangeTracker::DirtyWidths))
    {
      const size_t numPoints = _geom->num_points();
      PopulateGaussianSplats(sceneDelegate);
      PopulatePrimvars(sceneDelegate);
      PopulateLifetime(sceneDelegate);
      rebuild = _geom->num_points() != numPoints;
    }
    tagAttributeEdit();
    return;
  }

  const PointShapeType shape = _geom->traced_point_shape();
  /* Karma's Width Scale is a constant primvar, whose edits only dirty the primvars. */
  if (dirtyBits & HdChangeTracker::DirtyPrimvar) {
    const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(
        GetPrim(sceneDelegate, GetId()).dataSource);
    const float widthScale = KarmaWidthScale(primvars);
    if (widthScale != _widthScale) {
      _widthScale = widthScale;
      dirtyBits |= HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyWidths;
    }
    /* Karma's Render Points As of the object, else of the render settings. */
    static const TfToken pointStyle("karma:object:point_style");
    VtValue style = ReadPrimvar(primvars, pointStyle);
    if (style.IsEmpty()) {
      style = _session->GetKarmaPointStyle();
    }
    const HdInterpolation normals = ReadPrimvarInterpolation(primvars, HdTokens->normals);
    _geom->set_point_shape(
        KarmaPointShape(style,
                        normals == HdInterpolationVertex || normals == HdInterpolationVarying,
                        GetId()));
  }

  if (dirtyBits & (HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyWidths)) {
    const size_t numPoints = _geom->num_points();

    PopulatePoints(sceneDelegate);
    PopulateWidths(sceneDelegate);

    rebuild = _geom->num_points() != numPoints;
    if (rebuild) {
      /* The resized attributes have no values for new points. */
      dirtyBits |= HdChangeTracker::DirtyPrimvar;
    }

    array<int> shaders;
    shaders.reserve(_geom->num_points());
    for (size_t i = 0; i < _geom->num_points(); ++i) {
      shaders.push_back_reserved(0);
    }

    _geom->set_shader(shaders);
  }

  if (dirtyBits & HdChangeTracker::DirtyPrimvar) {
    PopulatePrimvars(sceneDelegate);
  }

  if (dirtyBits & (HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyPrimvar)) {
    PopulatePointRandom(sceneDelegate);
    PopulateLifetime(sceneDelegate);
  }
  /* A new shape is a new Embree geometry type, and Embree copies the normals of oriented discs:
   * rebuild, with the geometry tagged modified (an attribute edit alone builds no BVH).
   * shortcut: rebuild on every primvar edit of oriented discs; refit if that is slow. */
  if (_geom->traced_point_shape() != shape ||
      (shape == POINT_DISC_ORIENTED &&
       (dirtyBits & (HdChangeTracker::DirtyPrimvar | HdChangeTracker::DirtyNormals))))
  {
    rebuild = true;
    _geom->tag_modified();
  }
  tagAttributeEdit();
}

/* Point Info Random, like Blender: a hash of the point id (the ids of USD points, which stay
 * with a point when the points are reordered), else of the point index. */
void HdCyclesPoints::PopulatePointRandom(HdSceneDelegate *sceneDelegate)
{
  if (!_geom->need_attribute((Scene *)_geom->get_owner(), ATTR_STD_POINT_RANDOM)) {
    _geom->attributes.remove(ATTR_STD_POINT_RANDOM);
    return;
  }
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const VtValue value = ReadPrimvar(HdPrimvarsSchema::GetFromParent(prim.dataSource),
                                    _tokens->ids);
  const VtInt64Array *ids = value.IsHolding<VtInt64Array>() &&
                                    value.UncheckedGet<VtInt64Array>().size() ==
                                        _geom->num_points() ?
                                &value.UncheckedGet<VtInt64Array>() :
                                nullptr;
  Attribute *const attr = _geom->attributes.add(ATTR_STD_POINT_RANDOM);
  float *random = attr->data_for_write<float>();
  attr->modified = true;
  for (size_t i = 0; i < _geom->num_points(); ++i) {
    random[i] = hash_uint2_to_float(ids ? uint((*ids)[i]) : uint(i), 0);
  }
}

/* Particle lifetime from Houdini's age and life primvars (seconds, at the current frame): a
 * particle exists from its birth, age seconds ago, to its death, life - age seconds on. With motion
 * blur, particles born or dying inside the shutter are only intersected while they exist, so they
 * blur in or out. Without motion blur, or when every particle lives over the whole shutter, there
 * is no attribute and nothing changes. A shutter or frame rate change resyncs the points. */
void HdCyclesPoints::PopulateLifetime(HdSceneDelegate *sceneDelegate)
{
  /* Removing or adding the attribute reallocates every float2 attribute of the scene: keep it when
   * it stays (remove does nothing without it). */
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  /* The Cycles shutter times 0 to 1 are the first and last motion time (frames). */
  if (_positionTimes.size() < 2 || !_session->session->scene->integrator->get_motion_blur()) {
    _geom->attributes.remove(ATTR_STD_POINT_LIFETIME);
    return;
  }
  const VtValue ageValue = PrimvarAsFloats(ReadPrimvar(primvars, _tokens->age));
  const VtValue lifeValue = PrimvarAsFloats(ReadPrimvar(primvars, _tokens->life));
  const size_t n = _geom->num_points();
  /* Per point, or constant (one value). */
  const auto valid = [n](const VtValue &value) {
    return value.IsHolding<VtFloatArray>() &&
           (value.GetArraySize() == n || value.GetArraySize() == 1);
  };
  if (n == 0 || !valid(ageValue) || !valid(lifeValue)) {
    _geom->attributes.remove(ATTR_STD_POINT_LIFETIME);
    return;
  }
  const VtFloatArray &age = ageValue.UncheckedGet<VtFloatArray>();
  const VtFloatArray &life = lifeValue.UncheckedGet<VtFloatArray>();

  /* Seconds to frames: Houdini's frame rate (houdini:fps) or the stage's, as for velocities. */
  const double fps = GetFrameRate(sceneDelegate->GetRenderIndex());

  const double open = _positionTimes.front();
  const double duration = _positionTimes.back() - _positionTimes.front();
  std::vector<float2> lifetime(n);
  bool clipped = false;
  for (size_t i = 0; i < n; ++i) {
    const double a = age[age.size() == 1 ? 0 : i];
    const double l = life[life.size() == 1 ? 0 : i];
    /* No life (Houdini fills a missing life with 0 when it merges points, Karma shows them):
     * always there, as for values that are not finite. */
    if (!std::isfinite(a) || !std::isfinite(l) || !(l > 0.0)) {
      lifetime[i] = make_float2(-FLT_MAX, FLT_MAX); /* Always there. */
      continue;
    }
    lifetime[i] = make_float2(float((-a * fps - open) / duration),
                              float(((l - a) * fps - open) / duration));
    clipped |= lifetime[i].x > 0.0f || lifetime[i].y < 1.0f;
  }
  if (!clipped) {
    _geom->attributes.remove(ATTR_STD_POINT_LIFETIME);
    return;
  }
  /* add() returns the attribute it has; an unchanged one is not even copied again. */
  Attribute *attr = _geom->attributes.add(ATTR_STD_POINT_LIFETIME);
  if (!std::equal(lifetime.begin(), lifetime.end(), attr->data<float2>())) {
    std::copy(lifetime.begin(), lifetime.end(), attr->data_for_write<float2>());
  }
}

void HdCyclesPoints::PopulatePoints(HdSceneDelegate *sceneDelegate)
{
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  const VtValue value = ReadPrimvar(primvars, HdTokens->points);

  /* Missing points are no points. */
  if (!value.IsHolding<VtVec3fArray>()) {
    TF_WARN("Invalid points data for %s", GetId().GetText());
  }
  const VtVec3fArray points = value.GetWithDefault<VtVec3fArray>();

  _geom->resize(int(points.size()));

  /* Radius has no motion steps, Cycles uses the center one for all. */
  SetPositions(_geom->attributes.add(ATTR_STD_POSITION), primvars, points, points.size());
}

void HdCyclesPoints::PopulateWidths(HdSceneDelegate *sceneDelegate)
{
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  const VtValue value = ReadPrimvar(primvars, HdTokens->widths);
  const HdInterpolation interpolation = ReadPrimvarInterpolation(primvars, HdTokens->widths);

  /* Times Karma's Width Scale. */
  const float halfScale = 0.5f * _widthScale;
  if (!value.IsHolding<VtFloatArray>()) {
    /* Without widths, width 1 like Karma and Storm. */
    if (!value.IsEmpty()) {
      TF_WARN("Invalid widths data for %s", GetId().GetText());
    }
    std::fill_n(_geom->get_radius_for_write(), _geom->num_points(), halfScale);
    return;
  }

  const auto &widths = value.UncheckedGet<VtFloatArray>();
  float *radius = _geom->get_radius_for_write();

  if (interpolation == HdInterpolationConstant && !widths.empty()) {
    const float constantRadius = widths[0] * halfScale;

    for (size_t i = 0; i < _geom->num_points(); ++i) {
      radius[i] = constantRadius;
    }
  }
  else if (widths.size() == _geom->num_points()) {
    /* Vertex, or varying which is the same for points. */
    for (size_t i = 0; i < _geom->num_points(); ++i) {
      radius[i] = widths[i] * halfScale;
    }
  }
  else {
    TF_WARN("Invalid widths data for %s", GetId().GetText());
    std::fill_n(radius, _geom->num_points(), halfScale);
  }
}

void HdCyclesPoints::PopulatePrimvars(HdSceneDelegate *sceneDelegate)
{
  Scene *const scene = (Scene *)_geom->get_owner();

  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  const TfToken uvName = FindUVPrimvar(primvars);

  const std::pair<HdInterpolation, AttributeElement> interpolations[] = {
      std::make_pair(HdInterpolationVertex, ATTR_ELEMENT_VERTEX),
      std::make_pair(HdInterpolationVarying, ATTR_ELEMENT_VERTEX),
      std::make_pair(HdInterpolationFaceVarying, ATTR_ELEMENT_VERTEX),
      std::make_pair(HdInterpolationUniform, ATTR_ELEMENT_OBJECT),
      std::make_pair(HdInterpolationConstant, ATTR_ELEMENT_OBJECT),
  };

  for (const auto &interpolation : interpolations) {
    for (const TfToken &primvarName : PrimvarNamesAtInterpolation(primvars, interpolation.first)) {
      // Skip special primvars that are handled separately
      if (primvarName == HdTokens->points || primvarName == HdTokens->widths ||
          (_gaussianSplats &&
           (primvarName == _tokens->positions || primvarName == _tokens->orientations ||
            primvarName == _tokens->scales || primvarName == _tokens->opacities ||
            primvarName == _tokens->radianceSphericalHarmonicsCoefficients ||
            primvarName == _tokens->radianceSphericalHarmonicsDegree)))
      {
        continue;
      }

      VtValue value = PrimvarAsFloats(ReadPrimvar(primvars, primvarName));
      if (value.IsEmpty()) {
        continue;
      }

      AttributeStandard std = PrimvarStandard(primvars, primvarName, uvName);
      /* Oriented discs face their normals, varying ones too. */
      const bool discNormals = primvarName == HdTokens->normals &&
                               _geom->get_point_shape() == POINT_DISC_ORIENTED &&
                               interpolation.first == HdInterpolationVarying;
      if ((primvarName == HdTokens->normals && interpolation.first == HdInterpolationVertex) ||
          discNormals)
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
      std::vector<ustring> names = RequestedPrimvarNames(
          _geom, scene, primvars, primvarName, std);
      const ustring ownName(primvarName.GetString());
      if (std == ATTR_STD_VERTEX_NORMAL && _geom->get_point_shape() == POINT_DISC_ORIENTED &&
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
      if (!steps.empty()) {
        value = steps[steps.size() / 2];
      }
      if (std == ATTR_STD_UV) {
        value = PrimvarAsFloat2(value); /* Cycles stores UVs as float2. */
        for (VtValue &step : steps) {
          step = PrimvarAsFloat2(step);
        }
      }

      for (const ustring &name : names) {
        SetPrimvarAttribute(_geom->attributes,
                            name,
                            value,
                            interpolation.second,
                            name == ownName ? std : ATTR_STD_NONE,
                            false,
                            steps);
      }
    }
  }

  RemoveStalePrimvarAttributes(_geom->attributes);
}

Shader *HdCyclesPoints::GetDefaultShader(Scene *scene) const
{
  if (_gaussianSplats) {
    return _relight && _relitShader ? _relitShader : scene->default_gsplat;
  }
  return HdCyclesGeometry::GetDefaultShader(scene);
}

void HdCyclesPoints::Finalize(HdRenderParam *renderParam)
{
  HdCyclesGeometry::Finalize(renderParam);
  if (_relitShader) {
    const SceneLock lock(renderParam);
    auto *const session = static_cast<HdCyclesSession *>(renderParam);
    if (!session->keep_nodes) {
      session->DeleteNode(_relitShader);
    }
    _relitShader = nullptr;
  }
}

/* Relighting (primvars:cycles:gsplat:relight): splats lit by the scene's lights, their albedo
 * (gsplat_albedo, view independent) into a Diffuse BSDF, plus their captured radiance times
 * primvars:cycles:gsplat:emission as emission. Replaces the default splat shader, not a bound
 * material. Relit splats are hit stochastically, they are not depth peeled. */
void HdCyclesPoints::UpdateRelightShader(HdSceneDelegate *sceneDelegate)
{
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(
      GetPrim(sceneDelegate, GetId()).dataSource);
  const bool relight =
      VtValue::Cast<bool>(ReadPrimvar(primvars, _tokens->gsplatRelight)).GetWithDefault(false);
  const float emission = std::max(
      VtValue::Cast<float>(ReadPrimvar(primvars, _tokens->gsplatEmission)).GetWithDefault(0.0f),
      0.0f);
  if (relight == _relight &&
      (!relight || (emission == _relightEmission && _relightAovs == _session->GetPrimvarAovs() &&
                    _relightAovPasses == _session->GetAovPassLayout())))
  {
    return;
  }

  Scene *const scene = (Scene *)_geom->get_owner();
  Shader *const oldDefault = GetDefaultShader(scene);
  if (relight) {
    if (!_relitShader) {
      _relitShader = scene->create_node<Shader>();
      _relitShader->name = GetId().GetString() + ":gsplat_relight";
    }
    unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
    AttributeNode *albedo = graph->create_node<AttributeNode>();
    albedo->set_attribute(ustring(_tokens->gsplatAlbedo.GetString()));
    DiffuseBsdfNode *diffuse = graph->create_node<DiffuseBsdfNode>();
    graph->connect(albedo->output("Color"), diffuse->input("Color"));
    ShaderOutput *surface = diffuse->output("BSDF");
    if (emission > 0.0f) {
      AttributeNode *radiance = graph->create_node<AttributeNode>();
      radiance->set_attribute(ustring("radiance"));
      EmissionNode *emit = graph->create_node<EmissionNode>();
      emit->set_strength(emission);
      graph->connect(radiance->output("Color"), emit->input("Color"));
      AddClosureNode *add = graph->create_node<AddClosureNode>();
      graph->connect(surface, add->input("Closure1"));
      graph->connect(emit->output("Emission"), add->input("Closure2"));
      surface = add->output("Closure");
    }
    graph->connect(surface, graph->output()->input("Surface"));
    /* Like every material. The default splat shader writes no AOVs: peeled splats are composited
     * without evaluating it. */
    _relightAovs = _session->GetPrimvarAovs();
    _relightAovPasses = _session->GetAovPassLayout();
    HdCyclesMaterial::FinishGraph(graph.get(),
                                  *_session,
                                  HdCyclesMaterial::GraphRole::SURFACE_WITHOUT_OUTLINE,
                                  KarmaFakeCaustics());
    _relitShader->set_graph(std::move(graph));
    _relitShader->tag_update(scene);
  }
  _relight = relight;
  _relightEmission = emission;

  /* Without a bound material, the geometry uses the new default now (a material binding picks it
   * in HdCyclesGeometry::Sync). */
  Shader *const newDefault = GetDefaultShader(scene);
  const array<Node *> &used = _geom->get_used_shaders();
  if (used.size() == 1 && used[0] == oldDefault && newDefault != oldDefault) {
    array<Node *> usedShaders(1);
    usedShaders[0] = newDefault;
    newDefault->tag_used(scene);
    _geom->set_used_shaders(usedShaders);
  }
}

/* USD ParticleField3DGaussianSplat: linear opacities and scales, (real, imaginary) orientations,
 * spherical harmonics coefficients per particle in the 3DGS (PLY) order, the first one the DC
 * term. Cycles' radiance base is the DC coefficient with the opacity, the other coefficients go
 * to the packed (8 bit, [-1, 1]) degree 1 to 3 attribute. */
void HdCyclesPoints::PopulateGaussianSplats(HdSceneDelegate *sceneDelegate)
{
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);

  const VtVec3fArray positions = ReadSplatFloat3(primvars, _tokens->positions);
  const size_t n = positions.size();

  _geom->clear(true);
  _primvarAttributes.clear(); /* The albedo below can have the name of a former primvar. */
  _geom->set_render_as(PointCloud::RENDER_AS_GSPLATS);
  _geom->resize(int(n));
  Attribute *attr_P = _geom->attributes.add(ATTR_STD_POSITION);
  SetPositions(attr_P, primvars, positions, n, {}, _tokens->positions);
  std::fill_n(_geom->get_radius_for_write(), n, 0.0f); /* Cycles bounds the splats. */

  /* Motion blur of the scales, orientations and opacities like Karma, at the motion steps of the
   * positions (static positions get steps when only the other splat data are animated). */
  const auto moves = [&](const TfToken &name) {
    return MovesOver(primvars.GetPrimvar(name).GetFlattenedPrimvarValue(), _positionTimes);
  };
  const bool scalesMotion = moves(_tokens->scales);
  const bool orientationsMotion = moves(_tokens->orientations);
  const bool opacitiesMotion = moves(_tokens->opacities);
  if (!attr_P->has_motion() && (scalesMotion || orientationsMotion || opacitiesMotion)) {
    _geom->set_use_motion_blur(_session->session->scene->integrator->get_motion_blur());
    _geom->set_motion_steps(uint(_positionTimes.size()));
    attr_P->add_motion(_geom);
    for (int step = 1; step < attr_P->num_motion_steps(); ++step) {
      std::copy_n(attr_P->data<packed_float3>(), n, attr_P->data_for_write<packed_float3>(step));
    }
  }
  const int numSteps = attr_P->has_motion() ? int(_geom->get_motion_steps()) : 0;

  const VtVec3fArray sh = ReadSplatFloat3(primvars,
                                          _tokens->radianceSphericalHarmonicsCoefficients);
  int degree = VtValue::Cast<int>(ReadPrimvar(primvars, _tokens->radianceSphericalHarmonicsDegree))
                   .GetWithDefault(-1);
  if (degree < 0 && n > 0) {
    degree = int(std::lround(std::sqrt(double(sh.size() / n)))) - 1;
  }
  const size_t coefficients = size_t(std::max(degree + 1, 0)) * size_t(std::max(degree + 1, 0));
  /* Ignored when too short, like USD says. */
  const bool hasSH = coefficients > 0 && sh.size() >= n * coefficients;

  Attribute *attr_base = _geom->attributes.add(ATTR_STD_GSPLAT_RADIANCE_BASE);
  Attribute *attr_scale = _geom->attributes.add(ATTR_STD_GSPLAT_SCALE);
  Attribute *attr_rotation = _geom->attributes.add(ATTR_STD_GSPLAT_ROTATION);
  PackedSphericalHarmonicsRest *rest = nullptr;
  if (hasSH && coefficients > 1) {
    rest = _geom->attributes.add(ATTR_STD_GSPLAT_RADIANCE_SPHERICAL_HARMONICS_REST)
               ->data_for_write<PackedSphericalHarmonicsRest>();
  }
  if (numSteps > 0) {
    if (scalesMotion || opacitiesMotion) {
      _geom->attributes.find(ATTR_STD_RADIUS)->add_motion(_geom); /* Bounds of every step. */
    }
    for (const auto &[attr, animated] : {std::pair{attr_base, opacitiesMotion},
                                         std::pair{attr_scale, scalesMotion},
                                         std::pair{attr_rotation, orientationsMotion}})
    {
      if (animated) {
        attr->add_motion(_geom);
      }
    }
  }

  /* Without coefficients, the display color like Karma: Houdini's SOP Import of a Bake GSplats SOP
   * (Compute SPH Coefficients off by default) writes only the color, as primvars:displayColor
   * (scene linear). Cycles reads 0.5 + C0 * DC as sRGB Rec.709, so a non-Rec.709 scene linear
   * (ACEScg) is converted to Rec.709 first; colors outside Rec.709 clip at 0. Else a 0 DC
   * coefficient (0.5, USD). The spherical harmonics are not blurred: every step has the frame's
   * DC. */
  const VtVec3fArray displayColor = hasSH ? VtVec3fArray() :
                                            ReadSplatFloat3(primvars, HdTokens->displayColor);
  const bool sceneIsRec709 = std::string(ColorSpaceManager::get_scene_linear_interop_id()) ==
                             "lin_rec709_scene";
  const Transform sceneToRec709 = ColorSpaceManager::get_xyz_to_rec709() *
                                  transform_inverse(
                                      ColorSpaceManager::get_xyz_to_scene_linear_rgb());
  const auto fillBase = [&](const VtFloatArray &opacities, float4 *base) {
    for (size_t i = 0; i < n; ++i) {
      float3 dc = zero_float3();
      if (hasSH) {
        dc = make_float3(sh[i * coefficients][0], sh[i * coefficients][1], sh[i * coefficients][2]);
      }
      else if (!displayColor.empty()) {
        const GfVec3f &c = displayColor[displayColor.size() == n ? i : 0];
        float3 linear = make_float3(c[0], c[1], c[2]);
        if (!sceneIsRec709) {
          linear = transform_direction(&sceneToRec709, linear);
        }
        dc = (color_linear_to_srgb_v3(linear) - make_float3(0.5f)) / 0.28209479177387814f;
      }
      base[i] = make_float4(dc.x, dc.y, dc.z, i < opacities.size() ? opacities[i] : 1.0f);
    }
  };
  const auto fillScale = [&](const VtVec3fArray &scales, packed_float3 *scale) {
    for (size_t i = 0; i < n; ++i) {
      scale[i] = i < scales.size() ? make_float3(scales[i][0], scales[i][1], scales[i][2]) :
                                     PointCloud::DEFAULT_GSPLAT_SCALE;
    }
  };
  const auto fillRotation = [&](const std::vector<Quaternion> &orientations,
                                Quaternion *rotation) {
    for (size_t i = 0; i < n; ++i) {
      rotation[i] = i < orientations.size() ? orientations[i] : identity_quaternion();
    }
  };
  fillBase(ReadSplatFloat(primvars, _tokens->opacities), attr_base->data_for_write<float4>());
  /* View independent albedo for relighting: the DC term only, decoded like the radiance and back
   * in scene linear (the authored display color for the display color path), at most 1. Only when
   * a shader reads it and no primvar of that name is authored. */
  const ustring albedoName(_tokens->gsplatAlbedo.GetString());
  if (_geom->need_attribute((Scene *)_geom->get_owner(), albedoName) &&
      ReadPrimvar(primvars, _tokens->gsplatAlbedo).IsEmpty())
  {
    const Transform rec709ToScene = transform_inverse(sceneToRec709);
    const float4 *base = attr_base->data<float4>();
    packed_float3 *albedo = _geom->attributes.add(albedoName, TypeColor, ATTR_ELEMENT_VERTEX)
                                ->data_for_write<packed_float3>();
    for (size_t i = 0; i < n; ++i) {
      float3 linear = color_srgb_to_linear_v3(
          saturate(make_float3(base[i]) * 0.28209479177387814f + make_float3(0.5f)));
      if (!sceneIsRec709) {
        linear = transform_direction(&rec709ToScene, linear);
      }
      albedo[i] = saturate(linear);
    }
  }
  fillScale(ReadSplatFloat3(primvars, _tokens->scales),
            attr_scale->data_for_write<packed_float3>());
  fillRotation(ReadSplatOrientations(primvars), attr_rotation->data_for_write<Quaternion>());
  for (int step = 0; step < numSteps; ++step) {
    const float time = _positionTimes[step];
    if (opacitiesMotion) {
      fillBase(
          ReadSplatFloat(primvars, _tokens->opacities, time),
          attr_base->data_for_write<float4>(attr_base->time_step_to_attr_step(step, numSteps)));
    }
    if (scalesMotion) {
      fillScale(ReadSplatFloat3(primvars, _tokens->scales, time),
                attr_scale->data_for_write<packed_float3>(
                    attr_scale->time_step_to_attr_step(step, numSteps)));
    }
    if (orientationsMotion) {
      fillRotation(ReadSplatOrientations(primvars, time),
                   attr_rotation->data_for_write<Quaternion>(
                       attr_rotation->time_step_to_attr_step(step, numSteps)));
    }
  }

  if (rest) {
    const size_t numRest = std::min<size_t>(coefficients - 1,
                                            PackedSphericalHarmonicsRest::MAX_COEFFICIENTS);
    /* Splats that were turned in SOPs after Bake GSplats: SOPs turn the orientation only and keep
     * the baked one in restorient (x, y, z, w), so the harmonics have to follow. */
    const VtVec4fArray restOrientations =
        VtValue::Cast<VtVec4fArray>(ReadPrimvar(primvars, _tokens->restorient))
            .GetWithDefault(VtVec4fArray());
    const Quaternion *rotation = attr_rotation->data<Quaternion>();
    const bool turned = restOrientations.size() == n;

    const auto fill = [&](const blocked_range<size_t> &range) {
      SplatHarmonicsRotation harmonics(identity_quaternion());
      for (size_t i = range.begin(); i != range.end(); ++i) {
        float3 values[SplatHarmonicsRotation::NUM] = {};
        for (size_t c = 0; c < numRest; ++c) {
          const GfVec3f &v = sh[i * coefficients + 1 + c];
          values[c] = make_float3(v[0], v[1], v[2]);
        }
        if (turned) {
          const GfVec4f &r = restOrientations[i];
          const Quaternion baked = make_quaternion(r[3], r[0], r[1], r[2]);
          const Quaternion turn = dot(baked, baked) > 0.0f ?
                                      splat_rotation_between(baked, rotation[i]) :
                                      identity_quaternion();
          const Quaternion offset = turn - identity_quaternion();
          if (dot(offset, offset) > 1e-12f) {
            /* Mostly all splats of a scan are turned together. */
            if (!harmonics.is_for(turn)) {
              harmonics = SplatHarmonicsRotation(turn);
            }
            float3 result[SplatHarmonicsRotation::NUM];
            harmonics.apply(values, result);
            std::copy_n(result, SplatHarmonicsRotation::NUM, values);
          }
        }
        spherical_harmonics_rest_fill_zero(rest[i]);
        const size_t num = turned ? size_t(SplatHarmonicsRotation::NUM) : numRest;
        for (size_t c = 0; c < num; ++c) {
          spherical_harmonics_rest_set_coefficient(rest[i], int(c), values[c]);
        }
      }
    };
    /* Isolated like HdCyclesMesh::FindConcavePolygons, this thread holds the scene lock. */
    isolate_task([&] { parallel_for(blocked_range<size_t>(0, n, 4096), fill); });
  }

  array<int> shaders;
  shaders.resize(n);
  std::fill(shaders.begin(), shaders.end(), 0);
  _geom->set_shader(shaders);
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
