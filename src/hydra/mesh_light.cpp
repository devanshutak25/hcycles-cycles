/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/mesh_light.h"
#include "hydra/light.h"
#include "hydra/material.h"
#include "hydra/session.h"
#include "hydra/util.h"
#include "kernel/types.h"
#include "scene/geometry.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "util/transform.h"

#include <pxr/base/tf/getenv.h>
#include <pxr/imaging/hd/collectionsSchema.h>
#include <pxr/imaging/hd/light.h>
#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/materialNetworkSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/meshSchema.h>
#include <pxr/imaging/hd/meshTopologySchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/tokens.h>

#include <algorithm>
#include <cstdio>

HDCYCLES_NAMESPACE_OPEN_SCOPE

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
    ((childName, "__cyclesGeometryLight"))
    (noMaterialResponse)
    ((lightgroup, "inputs:cycles:light:lightgroup"))
    ((karmaLpeTag, "inputs:karma:light:lpetag"))
    ((useMis, "inputs:cycles:light:use_mis"))
    (kma)
    (KMAskyDomeLight)
    (karmaSkyAtmosphere)
    ((karmaSky, "cycles:karmaSky"))
    (dome)
    (atmosphere)
    (isKMAskyDomeLight)
);
// clang-format on

namespace {

/* The light of a geometry light, null for other prims. */
HdContainerDataSourceHandle GetGeometryLight(const HdSceneIndexPrim &prim)
{
  if (!prim.dataSource || !HdPrimTypeIsGprim(prim.primType)) {
    return nullptr;
  }
  return HdLightSchema::GetFromParent(prim.dataSource).GetContainer();
}

/* The light container of Karma's Physical Sky as a dome light (HdCyclesLight::ReadSky), null for
 * other prims. Its sky dome reaches Hydra as a generic light whose parameters, even the
 * intensity, are only on the KMAskyDomeLight node of its kma network; its atmosphere as a prim of
 * its own type with constant primvars. "cycles:karmaSky" says which. Houdini's own scene index
 * may instead give a dome light with isKMAskyDomeLight, which needs nothing from here. */
HdContainerDataSourceHandle KarmaSky(const HdSceneIndexPrim &prim)
{
  if (!prim.dataSource) {
    return nullptr;
  }
  std::vector<TfToken> names;
  std::vector<HdDataSourceBaseHandle> values;
  if (prim.primType == HdPrimTypeTokens->light) {
    const HdMaterialNodeContainerSchema nodes = HdMaterialSchema::GetFromParent(prim.dataSource)
                                                    .GetMaterialNetwork(TfTokenVector{_tokens->kma})
                                                    .GetNodes();
    for (const TfToken &nodeName : nodes.GetNames()) {
      const HdMaterialNodeSchema node = nodes.Get(nodeName);
      const HdTokenDataSourceHandle id = node.GetNodeIdentifier();
      if ((id ? id->GetTypedValue(0.0f) : TfToken()) != _tokens->KMAskyDomeLight &&
          GetTypedValue<TfToken>(node.GetRenderContextNodeIdentifiers(), _tokens->kma) !=
              _tokens->KMAskyDomeLight)
      {
        continue;
      }
      const HdMaterialNodeParameterContainerSchema params = node.GetParameters();
      for (const TfToken &name : params.GetNames()) {
        if (const HdSampledDataSourceHandle value = params.Get(name).GetValue()) {
          /* Without the "inputs:" of USD, like the names of the light container. */
          const std::string &text = name.GetString();
          names.push_back(text.rfind("inputs:", 0) == 0 ? TfToken(text.substr(7)) : name);
          values.push_back(value);
        }
      }
      names.push_back(_tokens->karmaSky);
      values.push_back(HdRetainedTypedSampledDataSource<TfToken>::New(_tokens->dome));
      break;
    }
  }
  else if (prim.primType == _tokens->karmaSkyAtmosphere) {
    const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
    for (const char *name : {"enableatmosphere",
                             "rayleighcoeff",
                             "rayleighdist",
                             "miescattercoeff",
                             "mieabsorpcoeff",
                             "miedist",
                             "miephase",
                             "extraabsorpcoeff",
                             "extraaltitude",
                             "extrawidth"})
    {
      const VtValue value = ReadPrimvar(primvars, TfToken(name));
      if (!value.IsEmpty()) {
        names.emplace_back(name);
        values.push_back(HdRetainedSampledDataSource::New(value));
      }
    }
    names.push_back(_tokens->karmaSky);
    values.push_back(HdRetainedTypedSampledDataSource<TfToken>::New(_tokens->atmosphere));
  }
  if (names.empty()) {
    return nullptr;
  }
  return HdRetainedContainerDataSource::New(names.size(), names.data(), values.data());
}

/* HD_CYCLES_DEBUG_SKY: how a light reaches Hydra, to tell the forms of Karma's sky apart. */
void PrintSkyForm(const SdfPath &path, const HdSceneIndexPrim &prim, const bool sky)
{
  std::string light;
  const HdContainerDataSourceHandle lightDs =
      HdLightSchema::GetFromParent(prim.dataSource).GetContainer();
  if (lightDs) {
    for (const TfToken &name : lightDs->GetNames()) {
      light += " " + name.GetString();
    }
  }
  // A bool or an int, as HdCyclesLight::ReadSky reads it
  const bool skyDome = GetTypedValue<bool>(lightDs, _tokens->isKMAskyDomeLight, false) ||
                       GetTypedValue<int>(lightDs, _tokens->isKMAskyDomeLight, 0) != 0;
  printf("hdCycles sky: %s type %s: %s, isKMAskyDomeLight %d, light:%s\n",
         path.GetText(),
         prim.primType.GetText(),
         sky ? "Karma sky, now a domeLight" : "not retyped",
         int(skyDome),
         light.c_str());
  fflush(stdout);
}

/* World space area of the triangles, or of the faces of a subdivision mesh. Hole faces count,
 * like Karma: a hole does not brighten the rest of a normalized light. */
float WorldArea(const Geometry *geom, const Transform &tfm, const HdContainerDataSourceHandle &primDs)
{
  if (!geom->is_mesh()) {
    return 0.0f;
  }
  const Mesh *mesh = static_cast<const Mesh *>(geom);
  /* Subdivision meshes have their cage positions in the subd attributes, the triangles and their
   * positions only exist after tessellation. */
  const bool subdivision = mesh->get_num_subd_faces() > 0;
  const Attribute *attr_P = (subdivision ? mesh->subd_attributes : mesh->attributes)
                                .find(ATTR_STD_POSITION);
  if (!attr_P) {
    return 0.0f;
  }
  const packed_float3 *verts = attr_P->data<packed_float3>();
  const size_t numVerts = verts ? size_t(attr_P->size) : 0;
  const auto point = [&](const int i) { return transform_point(&tfm, float3(verts[i])); };
  const auto triangleArea = [&](const int a, const int b, const int c) {
    if (a < 0 || b < 0 || c < 0 || size_t(std::max({a, b, c})) >= numVerts) {
      return 0.0f;
    }
    const float3 pa = point(a);
    return 0.5f * len(cross(point(b) - pa, point(c) - pa));
  };
  float area = 0.0f;
  if (!subdivision) {
    const array<int> &triangles = mesh->get_triangles();
    for (size_t i = 0; i + 2 < triangles.size(); i += 3) {
      area += triangleArea(triangles[i], triangles[i + 1], triangles[i + 2]);
    }
    /* The triangulation left the hole faces out: add them, a fan per face (the points are the
     * mesh vertices). */
    const HdMeshTopologySchema topo = HdMeshSchema::GetFromParent(primDs).GetTopology();
    const auto holesDs = topo.GetHoleIndices();
    const VtIntArray holes = holesDs ? holesDs->GetTypedValue(0.0f) : VtIntArray();
    if (holes.empty() || !topo.GetFaceVertexCounts() || !topo.GetFaceVertexIndices()) {
      return area;
    }
    const VtIntArray counts = topo.GetFaceVertexCounts()->GetTypedValue(0.0f);
    const VtIntArray indices = topo.GetFaceVertexIndices()->GetTypedValue(0.0f);
    std::vector<size_t> start(counts.size() + 1, 0);
    for (size_t f = 0; f < counts.size(); ++f) {
      start[f + 1] = start[f] + std::max(0, counts[f]);
    }
    if (start.back() > indices.size()) {
      return area;
    }
    for (const int f : holes) {
      if (f < 0 || size_t(f) >= counts.size()) {
        continue;
      }
      for (size_t c = start[f] + 2; c < start[f + 1]; ++c) {
        area += triangleArea(indices[start[f]], indices[c - 1], indices[c]);
      }
    }
    return area;
  }
  /* The control cage of subdivision meshes, a fan per face. Hole faces count too: Karma
   * normalizes by the area with the holes, so a hole does not brighten the rest of the light. */
  const array<int> &corners = mesh->get_subd_face_corners();
  for (size_t f = 0; f < mesh->get_num_subd_faces(); ++f) {
    const Mesh::SubdFace face = mesh->get_subd_face(f);
    for (int c = 2; c < face.num_corners; ++c) {
      area += triangleArea(corners[face.start_corner],
                           corners[face.start_corner + c - 1],
                           corners[face.start_corner + c]);
    }
  }
  return area;
}

}  // namespace

const TfToken &GeometryLightChildName()
{
  return _tokens->childName;
}

HdCyclesGeometryLightSceneIndexRefPtr HdCyclesGeometryLightSceneIndex::New(
    const HdSceneIndexBaseRefPtr &inputSceneIndex)
{
  return TfCreateRefPtr(new HdCyclesGeometryLightSceneIndex(inputSceneIndex));
}

HdCyclesGeometryLightSceneIndex::HdCyclesGeometryLightSceneIndex(
    const HdSceneIndexBaseRefPtr &inputSceneIndex)
    : HdSingleInputFilteringSceneIndexBase(inputSceneIndex)
{
}

HdSceneIndexPrim HdCyclesGeometryLightSceneIndex::GetPrim(const SdfPath &primPath) const
{
  if (primPath.IsPrimPath() && primPath.GetNameToken() != _tokens->childName) {
    HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(primPath);
    if (const HdContainerDataSourceHandle sky = KarmaSky(prim)) {
      /* Over the prim's own light container, if any. */
      return {HdPrimTypeTokens->domeLight,
              HdOverlayContainerDataSource::New(
                  HdRetainedContainerDataSource::New(HdLightSchema::GetSchemaToken(), sky),
                  prim.dataSource)};
    }
    return prim;
  }
  if (primPath.IsPrimPath()) {
    const HdSceneIndexPrim parent = _GetInputSceneIndex()->GetPrim(primPath.GetParentPath());
    if (const HdContainerDataSourceHandle light = GetGeometryLight(parent)) {
      const HdContainerDataSourceHandle collections =
          HdCollectionsSchema::GetFromParent(parent.dataSource).GetContainer();
      return {HdPrimTypeTokens->light,
              collections ?
                  HdRetainedContainerDataSource::New(HdLightSchema::GetSchemaToken(),
                                                     light,
                                                     HdCollectionsSchema::GetSchemaToken(),
                                                     collections) :
                  HdRetainedContainerDataSource::New(HdLightSchema::GetSchemaToken(), light)};
    }
  }
  return _GetInputSceneIndex()->GetPrim(primPath);
}

SdfPathVector HdCyclesGeometryLightSceneIndex::GetChildPrimPaths(const SdfPath &primPath) const
{
  SdfPathVector children = _GetInputSceneIndex()->GetChildPrimPaths(primPath);
  if (GetGeometryLight(_GetInputSceneIndex()->GetPrim(primPath))) {
    children.push_back(primPath.AppendChild(_tokens->childName));
  }
  return children;
}

void HdCyclesGeometryLightSceneIndex::_PrimsAdded(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::AddedPrimEntries &entries)
{
  static const bool debugSky = TfGetenvBool("HD_CYCLES_DEBUG_SKY", false);
  HdSceneIndexObserver::AddedPrimEntries lights;
  HdSceneIndexObserver::RemovedPrimEntries removed;
  std::vector<size_t> skies;
  for (size_t i = 0; i < entries.size(); ++i) {
    const HdSceneIndexObserver::AddedPrimEntry &entry = entries[i];
    if (entry.primType == HdPrimTypeTokens->light ||
        entry.primType == _tokens->karmaSkyAtmosphere ||
        (debugSky && entry.primType == HdPrimTypeTokens->domeLight))
    {
      const HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(entry.primPath);
      const bool sky = KarmaSky(prim) != nullptr;
      if (sky) {
        skies.push_back(i);
      }
      if (debugSky) {
        PrintSkyForm(entry.primPath, prim, sky);
      }
    }
    if (skies.empty() || skies.back() != i) {
      _skies.erase(entry.primPath);
    }
    if (HdPrimTypeIsGprim(entry.primType) &&
        GetGeometryLight(_GetInputSceneIndex()->GetPrim(entry.primPath)))
    {
      _lights.insert(entry.primPath);
      lights.emplace_back(entry.primPath.AppendChild(_tokens->childName), HdPrimTypeTokens->light);
    }
    else if (_lights.erase(entry.primPath)) {
      /* Added again, no longer a light. */
      removed.emplace_back(entry.primPath.AppendChild(_tokens->childName));
    }
  }
  if (lights.empty() && skies.empty()) {
    _SendPrimsAdded(entries);
  }
  else {
    HdSceneIndexObserver::AddedPrimEntries added = entries;
    for (const size_t i : skies) {
      added[i].primType = HdPrimTypeTokens->domeLight;
      _skies.insert(added[i].primPath);
    }
    added.insert(added.end(), lights.begin(), lights.end());
    _SendPrimsAdded(added);
  }
  if (!removed.empty()) {
    _SendPrimsRemoved(removed);
  }
}

void HdCyclesGeometryLightSceneIndex::_PrimsRemoved(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::RemovedPrimEntries &entries)
{
  /* Removing a prim removes its subtree, the child lights too. */
  for (const HdSceneIndexObserver::RemovedPrimEntry &entry : entries) {
    for (SdfPathSet *paths : {&_lights, &_skies}) {
      for (auto it = paths->lower_bound(entry.primPath);
           it != paths->end() && it->HasPrefix(entry.primPath);)
      {
        it = paths->erase(it);
      }
    }
  }
  _SendPrimsRemoved(entries);
}

void HdCyclesGeometryLightSceneIndex::_PrimsDirtied(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::DirtiedPrimEntries &entries)
{
  static const HdDataSourceLocatorSet childLocators = {HdLightSchema::GetDefaultLocator(),
                                                       HdCollectionsSchema::GetDefaultLocator()};
  /* The parameters of a Karma sky are in its light container here. */
  static const HdDataSourceLocatorSet skyLocators = {HdMaterialSchema::GetDefaultLocator(),
                                                     HdPrimvarsSchema::GetDefaultLocator()};
  static const HdDataSourceLocatorSet lightLocator = {HdLightSchema::GetDefaultLocator()};
  HdSceneIndexObserver::DirtiedPrimEntries lights;
  for (const HdSceneIndexObserver::DirtiedPrimEntry &entry : entries) {
    if (entry.dirtyLocators.Intersects(childLocators) && _lights.count(entry.primPath)) {
      lights.emplace_back(entry.primPath.AppendChild(_tokens->childName), childLocators);
    }
    if (entry.dirtyLocators.Intersects(skyLocators) && _skies.count(entry.primPath)) {
      lights.emplace_back(entry.primPath, lightLocator);
    }
  }
  if (lights.empty()) {
    _SendPrimsDirtied(entries);
    return;
  }
  HdSceneIndexObserver::DirtiedPrimEntries dirtied = entries;
  dirtied.insert(dirtied.end(), lights.begin(), lights.end());
  _SendPrimsDirtied(dirtied);
}

bool HdCyclesGeometryLight::Sync(HdCyclesSession *session,
                                 Scene *scene,
                                 HdSceneDelegate *sceneDelegate,
                                 const SdfPath &id,
                                 const HdContainerDataSourceHandle &primDs,
                                 Geometry *geom,
                                 const std::vector<Object *> &instances,
                                 const HdCyclesInstancer::Primvar *instanceGroups)
{
  /* The child light also has the light link categories (HdCyclesGeometryLightSceneIndex). */
  HdContainerDataSourceHandle lightDs = HdLightSchema::GetFromParent(primDs).GetContainer();
  if (lightDs) {
    if (HdContainerDataSourceHandle childDs =
            HdLightSchema::GetFromParent(
                GetPrim(sceneDelegate, id.AppendChild(_tokens->childName)).dataSource)
                .GetContainer())
    {
      lightDs = std::move(childDs);
    }
  }

  const bool isLight = lightDs != nullptr;
  /* Shadow Color in the kernel, for the light shader or the material's emission, whichever the
   * mesh emits. An emissive mesh has no Cast Shadow: Shadow Enable off is white. */
  const float3 shadowColor = isLight ? LightShadowColor(lightDs, id) : zero_float3();
  /* Karma's CL, not CO: the camera sees a light (the material's emission too). */
  for (Object *instance : instances) {
    if (instance->get_is_geometry_light() != isLight ||
        !isequal(instance->get_shadow_color(), shadowColor))
    {
      instance->set_is_geometry_light(isLight);
      instance->set_shadow_color(shadowColor);
      instance->tag_update(scene);
    }
  }
  if (isLight != _isLight) {
    _isLight = isLight;
    /* A light: no default lighting (HdCyclesSession::UpdateScene). */
    session->meshLights += isLight ? 1 : -1;
    session->lightsChanged = true;
    if (!isLight) {
      session->SetLightLinks(id.GetString(), TfToken(), TfToken());
    }
  }
  /* Light filters like a cylinder light's, in the emission shader. */
  std::vector<HdCyclesLightFilter> filters;
  if (isLight) {
    session->SetLightLinks(id.GetString(),
                           GetTypedValue<TfToken>(lightDs, HdTokens->lightLink, TfToken()),
                           GetTypedValue<TfToken>(lightDs, HdTokens->shadowLink, TfToken()));
    filters = ReadLightFilters(sceneDelegate, lightDs, id, HdPrimTypeTokens->meshLight);
  }
  LinkLightFilters(session, id.GetString(), TfToken(), filters);

  /* The materials of the geometry, as set before the light shader replaced them. */
  array<Node *> shaders = geom->get_used_shaders();
  _materialShaders.resize(shaders.size(), nullptr);
  for (size_t i = 0; i < shaders.size(); ++i) {
    if (shaders[i] != _shader) {
      _materialShaders[i] = shaders[i];
    }
  }
  const bool hasMaterial = std::any_of(
      _materialShaders.begin(), _materialShaders.end(), [&](const Node *shader) {
        return shader && shader != scene->default_surface;
      });

  /* Like Karma's Material Sync Mode: No Material Response emits the light instead of the
   * material. The other modes keep the material: its emission lights the scene. A geometry light
   * without a material emits the light. Volumes keep their shader. */
  const TfToken mode = GetTypedValue<TfToken>(lightDs, HdTokens->materialSyncMode, TfToken());
  const bool emit = isLight && !geom->is_volume() &&
                    (mode == _tokens->noMaterialResponse || !hasMaterial);
  if (!emit && !filters.empty() && !_warnedFilters) {
    _warnedFilters = true;
    TF_WARN(
        "Geometry light %s: light filters apply only when the light emits instead of the "
        "material (Material Sync Mode No Material Response), ignored",
        id.GetText());
  }

  if (emit) {
    /* Radiance like the other USD lights. */
    const GfVec3f color = GetTypedValue<GfVec3f>(lightDs, HdLightTokens->color, GfVec3f(1.0f));
    float3 strength = make_float3(color[0], color[1], color[2]) *
                      exp2f(GetTypedValue<float>(lightDs, HdLightTokens->exposure, 0.0f)) *
                      GetTypedValue<float>(lightDs, HdLightTokens->intensity, 1.0f);
    if (GetTypedValue<bool>(lightDs, HdLightTokens->normalize, false)) {
      /* shortcut: all instances are normalized by the area of the first one (the shader is
       * shared), give scaled instances shaders of their own if needed. Curves and points are not
       * normalized. */
      /* A static BVH (final renders) moved the positions to world space. */
      const float area = WorldArea(geom,
                                   instances.empty() || geom->transform_applied ?
                                       transform_identity() :
                                       instances[0]->get_tfm(),
                                   primDs);
      if (area > 0.0f) {
        strength /= area;
      }
    }
    strength = ApplyLightFilterColor(strength, filters);
    const float temperature =
        GetTypedValue<bool>(lightDs, HdLightTokens->enableColorTemperature, false) ?
            GetTypedValue<float>(lightDs, HdLightTokens->colorTemperature, 6500.0f) :
            0.0f;
    const bool useMis = GetTypedValue<bool>(lightDs, _tokens->useMis, true);
    const float key[5] = {strength.x, strength.y, strength.z, temperature, useMis ? 1.0f : 0.0f};

    if (!_shader) {
      _shader = scene->create_node<Shader>();
      _shader->name = id.GetString();
    }
    /* shortcut: a light with filters rebuilds its shader on every sync (filters have no key). */
    if (!std::equal(std::begin(key), std::end(key), std::begin(_key)) ||
        _aovs != session->GetPrimvarAovs() || !filters.empty() || _hadFilters)
    {
      _hadFilters = !filters.empty();
      std::copy(std::begin(key), std::end(key), std::begin(_key));
      _aovs = session->GetPrimvarAovs();
      unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
      EmissionNode *emission = graph->create_node<EmissionNode>();
      emission->set_color(strength);
      emission->set_strength(1.0f);
      if (temperature > 0.0f) {
        /* Color Temperature multiplies the color, like the other lights. */
        BlackbodyNode *blackbody = graph->create_node<BlackbodyNode>();
        blackbody->set_temperature(temperature);
        VectorMathNode *multiply = graph->create_node<VectorMathNode>();
        multiply->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
        multiply->set_vector2(strength);
        graph->connect(blackbody->output("Color"), multiply->input("Vector1"));
        graph->connect(multiply->output("Vector"), emission->input("Color"));
      }
      BuildCylinderLightFilterNodes(graph.get(), filters, emission);
      graph->connect(emission->output("Emission"), graph->output()->input("Surface"));
      /* The ID, primvar and geometry AOVs, like every material writes them. */
      HdCyclesMaterial::AddIdAOVs(graph.get());
      HdCyclesMaterial::AddPrimvarAOVs(graph.get(), _aovs);
      _shader->set_emission_sampling_method(useMis ? EMISSION_SAMPLING_AUTO :
                                                     EMISSION_SAMPLING_NONE);
      _shader->set_graph(std::move(graph));
      _shader->tag_update(scene);
    }
    _shader->tag_used(scene);
  }

  bool changed = false;
  for (size_t i = 0; i < shaders.size(); ++i) {
    Node *const shader = emit ? _shader : _materialShaders[i];
    if (shader && shaders[i] != shader) {
      shaders[i] = shader;
      static_cast<Shader *>(shader)->tag_used(scene);
      changed = true;
    }
  }
  if (changed) {
    geom->set_used_shaders(shaders);
  }

  /* The light's light group (Cycles tab of the light) over the object's; Karma's LPE tag of the
   * light only when the object or the instance has no Cycles light group (a Cycles group beats a
   * Karma tag). */
  std::string lightgroup = isLight ? GetTypedValue<std::string>(
                                         lightDs, _tokens->lightgroup, std::string()) :
                                     std::string();
  const bool useTag = lightgroup.empty();
  if (isLight && useTag) {
    const VtValue objectGroup = ReadPrimvar(HdPrimvarsSchema::GetFromParent(primDs),
                                            TfToken("cycles:object:lightgroup"));
    const std::string group = objectGroup.IsHolding<VtStringArray>() &&
                                      !objectGroup.UncheckedGet<VtStringArray>().empty() ?
                                  objectGroup.UncheckedGet<VtStringArray>()[0] :
                                  VtValue::Cast<std::string>(objectGroup).GetWithDefault(
                                      std::string());
    if (group.empty()) {
      lightgroup = GetKarmaLightValue<std::string>(lightDs, _tokens->karmaLpeTag, std::string());
    }
  }
  const bool restoreObjectSettings = lightgroup.empty() && _lightGroup;
  if (!lightgroup.empty()) {
    for (size_t i = 0; i < instances.size(); ++i) {
      const std::string group = useTag && instanceGroups ?
                                    VtValue::Cast<std::string>(instanceGroups->Element(i))
                                        .GetWithDefault(std::string()) :
                                    std::string();
      instances[i]->set_lightgroup(ustring(group.empty() ? lightgroup : group));
    }
  }
  _lightGroup = !lightgroup.empty();
  return restoreObjectSettings;
}

void HdCyclesGeometryLight::Finalize(HdCyclesSession *session, const bool keepNodes)
{
  if (_isLight) {
    --session->meshLights;
    session->lightsChanged = true;
    _isLight = false;
  }
  if (_shader && !keepNodes) {
    session->DeleteNode(_shader);
    /* Cycles keeps deleted shaders: without its name, FindMaterialShader() does not find it for a
     * material created later at this path (as in HdCyclesMaterial::Finalize). */
    _shader->name = ustring();
  }
  _shader = nullptr;
  _materialShaders.clear();
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
