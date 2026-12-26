/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/resync_scene_index.h"
#include "hydra/mesh_light.h"
#include "hydra/si_observer.h"
#include "hydra/util.h"

#include <algorithm>
#include <optional>

#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/hd/cameraSchema.h>
#include <pxr/imaging/hd/geomSubsetSchema.h>
#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/materialBindingsSchema.h>
#include <pxr/imaging/hd/meshSchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/primvarSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneGlobalsSchema.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/volumeFieldBindingSchema.h>
#include <pxr/imaging/hd/volumeFieldSchema.h>
#include <pxr/imaging/hdsi/renderSettingsFilteringSceneIndex.h>
#include <pxr/imaging/hd/visibilitySchema.h>
#include <pxr/imaging/hdsi/velocityMotionResolvingSceneIndex.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

/* Karma's Velocity Blur of geometry and of the instances of point instancers (Render Geometry
 * Settings LOP), as the velocity motion mode of HdsiVelocityMotionResolvingSceneIndex. */
const TfToken &VelocityBlurPrimvar(const TfToken &primType)
{
  static const TfToken vblur("karma:object:vblur");
  static const TfToken instanceVblur("karma:object:instance_vblur");
  return primType == HdPrimTypeTokens->instancer ? instanceVblur : vblur;
}

HdContainerDataSourceHandle VelocityMotionMode(const HdSceneIndexPrim &prim)
{
  const HdSampledDataSourceHandle ds = HdPrimvarsSchema::GetFromParent(prim.dataSource)
                                           .GetPrimvar(VelocityBlurPrimvar(prim.primType))
                                           .GetPrimvarValue();
  const int mode = ds ? VelocityBlurMode(ds->GetValue(0.0f)) : -1;
  if (mode < 0) {
    return nullptr;
  }
  /* Karma without velocity blur interpolates the time samples, Velocity Blur ignores the
   * accelerations. */
  const TfToken &token = mode == 0 ? HdsiVelocityMotionResolvingSceneIndexTokens->ignore :
                         mode == 1 ? HdsiVelocityMotionResolvingSceneIndexTokens->noAcceleration :
                                     HdsiVelocityMotionResolvingSceneIndexTokens->enable;
  const HdTokenDataSourceHandle tokenDs = HdRetainedTypedSampledDataSource<TfToken>::New(token);
  const TfToken &name = HdsiVelocityMotionResolvingSceneIndexTokens->velocityMotionMode;
  /* shortcut: authored both as a constant primvar and as a prim-level data source, the header
   * does not say which one the scene index reads; drop the unused one once tested. */
  return HdRetainedContainerDataSource::New(
      HdPrimvarsSchema::GetSchemaToken(),
      HdRetainedContainerDataSource::New(
          name,
          HdPrimvarSchema::Builder()
              .SetPrimvarValue(tokenDs)
              .SetInterpolation(
                  HdPrimvarSchema::BuildInterpolationDataSource(HdPrimvarSchemaTokens->constant))
              .Build()),
      name,
      tokenDs);
}

/* Sets the frame rate in the scene globals of the root prim to the render delegate's, and the
 * velocity motion mode of prims with Karma's Velocity Blur. */
class SceneGlobalsSceneIndex final : public HdSingleInputFilteringSceneIndexBase {
 public:
  static TfRefPtr<SceneGlobalsSceneIndex> New(
      const HdSceneIndexBaseRefPtr &inputSceneIndex,
      std::shared_ptr<const std::atomic<double>> timeCodesPerSecond)
  {
    return TfCreateRefPtr(
        new SceneGlobalsSceneIndex(inputSceneIndex, std::move(timeCodesPerSecond)));
  }

  HdSceneIndexPrim GetPrim(const SdfPath &primPath) const override
  {
    HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(primPath);
    const double timeCodesPerSecond = *_timeCodesPerSecond;
    if (primPath.IsAbsoluteRootPath() && timeCodesPerSecond > 0.0) {
      prim.dataSource = HdOverlayContainerDataSource::OverlayedContainerDataSources(
          HdRetainedContainerDataSource::New(
              HdSceneGlobalsSchema::GetSchemaToken(),
              HdSceneGlobalsSchema::Builder()
                  .SetTimeCodesPerSecond(
                      HdRetainedTypedSampledDataSource<double>::New(timeCodesPerSecond))
                  .Build()),
          prim.dataSource);
    }
    if (const HdContainerDataSourceHandle mode = VelocityMotionMode(prim)) {
      prim.dataSource = HdOverlayContainerDataSource::OverlayedContainerDataSources(
          mode, prim.dataSource);
    }
    return prim;
  }

  SdfPathVector GetChildPrimPaths(const SdfPath &primPath) const override
  {
    return _GetInputSceneIndex()->GetChildPrimPaths(primPath);
  }

 protected:
  SceneGlobalsSceneIndex(const HdSceneIndexBaseRefPtr &inputSceneIndex,
                         std::shared_ptr<const std::atomic<double>> timeCodesPerSecond)
      : HdSingleInputFilteringSceneIndexBase(inputSceneIndex),
        _timeCodesPerSecond(std::move(timeCodesPerSecond))
  {
  }

  void _PrimsAdded(const HdSceneIndexBase & /*sender*/,
                   const HdSceneIndexObserver::AddedPrimEntries &entries) override
  {
    _SendPrimsAdded(entries);
  }

  void _PrimsRemoved(const HdSceneIndexBase & /*sender*/,
                     const HdSceneIndexObserver::RemovedPrimEntries &entries) override
  {
    _SendPrimsRemoved(entries);
  }

  void _PrimsDirtied(const HdSceneIndexBase & /*sender*/,
                     const HdSceneIndexObserver::DirtiedPrimEntries &entries) override
  {
    /* A changed Velocity Blur changes the velocity motion mode. */
    static const HdDataSourceLocator modeLocator = HdPrimvarsSchema::GetDefaultLocator().Append(
        HdsiVelocityMotionResolvingSceneIndexTokens->velocityMotionMode);
    std::optional<HdSceneIndexObserver::DirtiedPrimEntries> mapped;
    for (size_t i = 0; i < entries.size(); ++i) {
      const HdDataSourceLocatorSet &locators = entries[i].dirtyLocators;
      for (const TfToken &primType : {HdPrimTypeTokens->mesh, HdPrimTypeTokens->instancer}) {
        if (locators.Intersects(
                HdPrimvarsSchema::GetDefaultLocator().Append(VelocityBlurPrimvar(primType))))
        {
          if (!mapped) {
            mapped = entries;
          }
          (*mapped)[i].dirtyLocators.insert(modeLocator);
          (*mapped)[i].dirtyLocators.insert(HdDataSourceLocator(
              HdsiVelocityMotionResolvingSceneIndexTokens->velocityMotionMode));
        }
      }
    }
    _SendPrimsDirtied(mapped ? *mapped : entries);
  }

 private:
  std::shared_ptr<const std::atomic<double>> _timeCodesPerSecond;
};

VtIntArray SubsetIndices(const HdSceneIndexBase &sceneIndex, const SdfPath &subset)
{
  const HdIntArrayDataSourceHandle ds =
      HdGeomSubsetSchema::GetFromParent(sceneIndex.GetPrim(subset).dataSource).GetIndices();
  return ds ? ds->GetTypedValue(0.0f) : VtIntArray();
}

}  // namespace

HdCyclesResyncSceneIndexRefPtr HdCyclesResyncSceneIndex::New(
    const HdSceneIndexBaseRefPtr &inputSceneIndex)
{
  auto timeCodesPerSecond = std::make_shared<std::atomic<double>>(0.0);
  return TfCreateRefPtr(new HdCyclesResyncSceneIndex(
      HdsiVelocityMotionResolvingSceneIndex::New(HdsiRenderSettingsFilteringSceneIndex::New(
          SceneGlobalsSceneIndex::New(inputSceneIndex, timeCodesPerSecond), nullptr)),
      timeCodesPerSecond));
}

HdCyclesResyncSceneIndex::HdCyclesResyncSceneIndex(
    const HdSceneIndexBaseRefPtr &inputSceneIndex,
    std::shared_ptr<std::atomic<double>> timeCodesPerSecond)
    : HdSingleInputFilteringSceneIndexBase(inputSceneIndex),
      _timeCodesPerSecond(std::move(timeCodesPerSecond))
{
}

void HdCyclesResyncSceneIndex::SetTimeCodesPerSecond(const double timeCodesPerSecond)
{
  *_timeCodesPerSecond = timeCodesPerSecond;
}

void HdCyclesResyncSceneIndex::ResyncAnimatedSubsets()
{
  HdSceneIndexObserver::DirtiedPrimEntries entries;
  {
    const std::lock_guard<std::mutex> lock(_subsetMutex);
    for (auto &[subset, indices] : _subsetIndices) {
      VtIntArray now = SubsetIndices(*_GetInputSceneIndex(), subset);
      if (now != indices) {
        indices = std::move(now);
        entries.emplace_back(subset.GetParentPath(), HdMeshSchema::GetTopologyLocator());
      }
    }
  }
  if (!entries.empty()) {
    _SendPrimsDirtied(entries);
  }
}

HdSceneIndexPrim HdCyclesResyncSceneIndex::GetPrim(const SdfPath &primPath) const
{
  return _GetInputSceneIndex()->GetPrim(primPath);
}

SdfPathVector HdCyclesResyncSceneIndex::GetChildPrimPaths(const SdfPath &primPath) const
{
  return _GetInputSceneIndex()->GetChildPrimPaths(primPath);
}

void HdCyclesResyncSceneIndex::Resync(const HdSceneIndexObserver::DirtiedPrimEntries &entries)
{
  _SendPrimsDirtied(entries);
}

void HdCyclesResyncSceneIndex::UpdateLightFilters(const SdfPath &light)
{
  SetDependencies(_lightFilters,
                  light,
                  LightFilterPaths(HdLightSchema::GetFromParent(
                                       _GetInputSceneIndex()->GetPrim(light).dataSource)
                                       .GetContainer()));
}

void HdCyclesResyncSceneIndex::UpdateVolumeFields(const SdfPath &volume)
{
  const HdVolumeFieldBindingSchema bindings = HdVolumeFieldBindingSchema::GetFromParent(
      _GetInputSceneIndex()->GetPrim(volume).dataSource);
  SdfPathVector fields;
  for (const TfToken &name : bindings.GetVolumeFieldBindingNames()) {
    if (const HdPathDataSourceHandle path = bindings.GetVolumeFieldBinding(name)) {
      fields.push_back(path->GetTypedValue(0.0f));
    }
  }
  SetDependencies(_volumeFields, volume, std::move(fields));
}

void HdCyclesResyncSceneIndex::UpdateCameraMaterial(const SdfPath &camera)
{
  const SdfPath material = GetMaterialBindingPath(
      _GetInputSceneIndex()->GetPrim(camera).dataSource);
  SetDependencies(
      _cameraMaterials, camera, material.IsEmpty() ? SdfPathVector() : SdfPathVector{material});
}

void HdCyclesResyncSceneIndex::SetDependencies(PathMap &dependencies,
                                               const SdfPath &user,
                                               SdfPathVector paths)
{
  const auto it = dependencies.find(user);
  if (paths.empty()) {
    if (it != dependencies.end()) {
      dependencies.erase(it);
      _usersValid = false;
    }
  }
  else if (it == dependencies.end() || it->second != paths) {
    dependencies[user] = std::move(paths);
    _usersValid = false;
  }
}

const HdCyclesResyncSceneIndex::EntriesMap &HdCyclesResyncSceneIndex::Users()
{
  if (!_usersValid) {
    _users.clear();
    for (const auto &[light, filters] : _lightFilters) {
      for (const SdfPath &filter : filters) {
        _users[filter].emplace_back(light, HdLightSchema::GetDefaultLocator());
        /* The light of a geometry light has no sync of its own: the material of its gprim
         * (HdCyclesGeometryLight). */
        if (light.GetNameToken() == GeometryLightChildName()) {
          _users[filter].emplace_back(light.GetParentPath(),
                                      HdMaterialBindingsSchema::GetDefaultLocator());
        }
      }
    }
    for (const auto &[volume, fields] : _volumeFields) {
      for (const SdfPath &field : fields) {
        _users[field].emplace_back(volume, HdVolumeFieldBindingSchema::GetDefaultLocator());
      }
    }
    for (const auto &[camera, materials] : _cameraMaterials) {
      for (const SdfPath &material : materials) {
        _users[material].emplace_back(camera, HdCameraSchema::GetDefaultLocator());
      }
    }
    _usersValid = true;
  }
  return _users;
}

void HdCyclesResyncSceneIndex::_PrimsAdded(const HdSceneIndexBase & /*sender*/,
                                           const HdSceneIndexObserver::AddedPrimEntries &entries)
{
  /* The lights, volumes and cameras first, so a batch of interleaved lights and filters rebuilds
   * the users of the filters once. */
  for (const HdSceneIndexObserver::AddedPrimEntry &entry : entries) {
    if (HdPrimTypeIsLight(entry.primType)) {
      UpdateLightFilters(entry.primPath);
    }
    else if (_lightFilters.erase(entry.primPath)) {
      _usersValid = false;
    }
    if (entry.primType == HdPrimTypeTokens->volume) {
      UpdateVolumeFields(entry.primPath);
    }
    else if (_volumeFields.erase(entry.primPath)) {
      _usersValid = false;
    }
    if (entry.primType == HdPrimTypeTokens->camera) {
      UpdateCameraMaterial(entry.primPath);
    }
    else if (_cameraMaterials.erase(entry.primPath)) {
      _usersValid = false;
    }
  }
  {
    const std::lock_guard<std::mutex> lock(_subsetMutex);
    for (const HdSceneIndexObserver::AddedPrimEntry &entry : entries) {
      if (entry.primType == HdPrimTypeTokens->geomSubset &&
          _GetInputSceneIndex()->GetPrim(entry.primPath.GetParentPath()).primType ==
              HdPrimTypeTokens->mesh)
      {
        _subsetIndices[entry.primPath] = SubsetIndices(*_GetInputSceneIndex(), entry.primPath);
      }
      else {
        _subsetIndices.erase(entry.primPath);
      }
    }
  }
  /* The lights of a filter added at a path sync again, whatever its type now: it may replace a
   * removed filter, or a prim retyped to or from a light filter. The same for the volumes of a
   * field and the cameras of a material. */
  HdSceneIndexObserver::DirtiedPrimEntries dirtied;
  const EntriesMap &users = Users();
  if (!users.empty()) {
    for (const HdSceneIndexObserver::AddedPrimEntry &entry : entries) {
      const auto it = users.find(entry.primPath);
      if (it != users.end()) {
        dirtied.insert(dirtied.end(), it->second.begin(), it->second.end());
      }
    }
  }
  _SendPrimsAdded(entries);
  if (!dirtied.empty()) {
    _SendPrimsDirtied(dirtied);
  }
}

void HdCyclesResyncSceneIndex::_PrimsRemoved(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::RemovedPrimEntries &entries)
{
  /* Removed lights, volumes and cameras are forgotten, the remaining users of removed light
   * filters, fields and materials sync again. */
  for (PathMap *dependencies : {&_lightFilters, &_volumeFields, &_cameraMaterials}) {
    for (const HdSceneIndexObserver::RemovedPrimEntry &entry : entries) {
      for (auto it = dependencies->begin(); it != dependencies->end();) {
        if (it->first.HasPrefix(entry.primPath)) {
          it = dependencies->erase(it);
          _usersValid = false;
        }
        else {
          ++it;
        }
      }
    }
  }
  {
    const std::lock_guard<std::mutex> lock(_subsetMutex);
    for (const HdSceneIndexObserver::RemovedPrimEntry &entry : entries) {
      auto it = _subsetIndices.lower_bound(entry.primPath);
      while (it != _subsetIndices.end() && it->first.HasPrefix(entry.primPath)) {
        it = _subsetIndices.erase(it);
      }
    }
  }
  HdSceneIndexObserver::DirtiedPrimEntries dirtied;
  for (const auto &[dependency, users] : Users()) {
    for (const HdSceneIndexObserver::RemovedPrimEntry &entry : entries) {
      if (dependency.HasPrefix(entry.primPath)) {
        dirtied.insert(dirtied.end(), users.begin(), users.end());
        break;
      }
    }
  }
  _SendPrimsRemoved(entries);
  if (!dirtied.empty()) {
    _SendPrimsDirtied(dirtied);
  }
}

/* True for a locator of a Cycles camera setting ("primvars:cycles:camera:<setting>") or of a
 * decal ("primvars:cycles:decal:<setting>"). */
static bool IsCameraSettingLocator(const HdDataSourceLocator &locator)
{
  if (locator.GetElementCount() < 2 ||
      locator.GetFirstElement() != HdPrimvarsSchema::GetSchemaToken())
  {
    return false;
  }
  const std::string &name = locator.GetElement(1).GetString();
  return TfStringStartsWith(name, "cycles:camera:") || TfStringStartsWith(name, "cycles:decal:");
}

void HdCyclesResyncSceneIndex::_PrimsDirtied(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::DirtiedPrimEntries &entries)
{
  /* Hydra maps no primvar of a camera to its dirty bits: dirty its parameters for the Cycles
   * camera settings, so HdCyclesCamera::Sync reads them again. */
  std::optional<HdSceneIndexObserver::DirtiedPrimEntries> mapped;
  for (size_t i = 0; i < entries.size(); ++i) {
    const HdDataSourceLocatorSet &locators = entries[i].dirtyLocators;
    /* Nor light filters to their lights: dirty the lights for any change of a filter (its
     * material network, or another locator its adapter reports). */
    if (locators.Intersects(HdLightSchema::GetDefaultLocator())) {
      UpdateLightFilters(entries[i].primPath);
    }
    /* Nor fields to their volumes: only a change of the grid they name. A field also moves with
     * its volume, which needs no other grid then. */
    if (locators.Intersects(HdVolumeFieldBindingSchema::GetDefaultLocator())) {
      UpdateVolumeFields(entries[i].primPath);
    }
    const EntriesMap &users = Users();
    if (const auto it = users.find(entries[i].primPath); it != users.end()) {
      const bool gridChanged = locators.Intersects(HdVolumeFieldSchema::GetDefaultLocator());
      for (const HdSceneIndexObserver::DirtiedPrimEntry &user : it->second) {
        if (gridChanged ||
            !user.dirtyLocators.Contains(HdVolumeFieldBindingSchema::GetDefaultLocator()))
        {
          if (!mapped) {
            mapped = entries;
          }
          mapped->push_back(user);
        }
      }
    }
    /* Nor the light of geometry lights: dirty the material of the gprim for a change of its
     * light or of its light links (HdCyclesGeometryLight). */
    if (entries[i].primPath.GetNameToken() == GeometryLightChildName() &&
        locators.Intersects(HdLightSchema::GetDefaultLocator()))
    {
      if (!mapped) {
        mapped = entries;
      }
      mapped->emplace_back(entries[i].primPath.GetParentPath(),
                           HdMaterialBindingsSchema::GetDefaultLocator());
    }
    /* Nor material bindings of lights: dirty a light's parameters for a material bound to it as
     * the world or the light's shader (HdCyclesLight::Sync), and a camera for its lens. */
    if (locators.Intersects(HdMaterialBindingsSchema::GetDefaultLocator())) {
      const TfToken primType = _GetInputSceneIndex()->GetPrim(entries[i].primPath).primType;
      const bool camera = primType == HdPrimTypeTokens->camera;
      if (camera) {
        UpdateCameraMaterial(entries[i].primPath);
      }
      if (camera || HdPrimTypeIsLight(primType)) {
        if (!mapped) {
          mapped = entries;
        }
        (*mapped)[i].dirtyLocators.insert(camera ? HdCameraSchema::GetDefaultLocator() :
                                                   HdLightSchema::GetDefaultLocator());
      }
    }
    /* Nor the visibility of cameras, which shows and hides decals. */
    if (locators.Intersects(HdVisibilitySchema::GetDefaultLocator()) &&
        _GetInputSceneIndex()->GetPrim(entries[i].primPath).primType == HdPrimTypeTokens->camera)
    {
      if (!mapped) {
        mapped = entries;
      }
      (*mapped)[i].dirtyLocators.insert(HdCameraSchema::GetDefaultLocator());
      continue;
    }
    if (!locators.Intersects(HdPrimvarsSchema::GetDefaultLocator())) {
      continue;
    }
    /* All primvars (added or removed ones): only cameras, which this asks the scene for. */
    const bool allPrimvars = locators.Contains(HdPrimvarsSchema::GetDefaultLocator());
    if (allPrimvars ? _GetInputSceneIndex()->GetPrim(entries[i].primPath).primType !=
                          HdPrimTypeTokens->camera :
                      std::none_of(locators.begin(), locators.end(), IsCameraSettingLocator))
    {
      continue;
    }
    if (!mapped) {
      mapped = entries;
    }
    (*mapped)[i].dirtyLocators.insert(HdCameraSchema::GetDefaultLocator());
  }
  _SendPrimsDirtied(mapped ? *mapped : entries);
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
