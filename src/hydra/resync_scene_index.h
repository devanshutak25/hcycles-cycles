/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/base/vt/array.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>
#include <pxr/usd/sdf/path.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

HDCYCLES_NAMESPACE_OPEN_SCOPE

TF_DECLARE_WEAK_AND_REF_PTRS(HdCyclesResyncSceneIndex);

/* Pass-through scene index at the end of the Cycles scene index chain. With scene indices, the
 * render index only syncs prims again when a dirty notice reaches it through the chain, and
 * HdChangeTracker::Mark*Dirty from the render delegate is dropped. Resync() sends such notices for
 * prims that need a sync because of a change only the render delegate knows about.
 *
 * New() also puts HdsiVelocityMotionResolvingSceneIndex before it: velocities, accelerations and
 * angular velocities become time samples of points and instance transforms (UsdGeom rules), so
 * prims only sample those at the motion times. That scene index takes the frame rate from the
 * scene globals, where husk has 24 whatever the stage's frame rate, so the render delegate sets
 * the one it renders with here (houdini:fps). Before that, HdsiRenderSettingsFilteringSceneIndex
 * marks the render settings prim of the scene globals active (HdRenderSettings::IsActive), which
 * nothing else does for Cycles.
 *
 * Nothing forwards an edit of a light filter to the lights that use it ("light:filters"): this
 * dirties their light, which HdCyclesLight::Sync reads the filters with. The same for the fields
 * of volumes: this dirties their field bindings, so HdCyclesVolume::Populate loads the grids
 * again. And for the material bound to a camera, which holds Karma's lens: this dirties the
 * camera, which HdCyclesCamera::Sync reads the lens with. */
class HdCyclesResyncSceneIndex final : public HdSingleInputFilteringSceneIndexBase {
 public:
  static HdCyclesResyncSceneIndexRefPtr New(const HdSceneIndexBaseRefPtr &inputSceneIndex);

  HdSceneIndexPrim GetPrim(const SdfPath &primPath) const override;
  SdfPathVector GetChildPrimPaths(const SdfPath &primPath) const override;

  void Resync(const HdSceneIndexObserver::DirtiedPrimEntries &entries);

  /* Frame rate of velocities, 0 to use the one of the scene globals. */
  void SetTimeCodesPerSecond(double timeCodesPerSecond);

  /* Nothing dirties a mesh when the indices of its geometry subsets change with the time (KI
   * #200, Karma too): after a time change, this dirties the topology of the meshes whose subset
   * indices differ from those of the last call. */
  void ResyncAnimatedSubsets();

 protected:
  HdCyclesResyncSceneIndex(const HdSceneIndexBaseRefPtr &inputSceneIndex,
                           std::shared_ptr<std::atomic<double>> timeCodesPerSecond);

  void _PrimsAdded(const HdSceneIndexBase &sender,
                   const HdSceneIndexObserver::AddedPrimEntries &entries) override;
  void _PrimsRemoved(const HdSceneIndexBase &sender,
                     const HdSceneIndexObserver::RemovedPrimEntries &entries) override;
  void _PrimsDirtied(const HdSceneIndexBase &sender,
                     const HdSceneIndexObserver::DirtiedPrimEntries &entries) override;

 private:
  using PathMap = std::unordered_map<SdfPath, SdfPathVector, SdfPath::Hash>;
  using EntriesMap =
      std::unordered_map<SdfPath, HdSceneIndexObserver::DirtiedPrimEntries, SdfPath::Hash>;

  /* Reads the light filters of a light, the fields of a volume, or the material of a camera
   * again. */
  void UpdateLightFilters(const SdfPath &light);
  void UpdateVolumeFields(const SdfPath &volume);
  void UpdateCameraMaterial(const SdfPath &camera);
  void SetDependencies(PathMap &dependencies, const SdfPath &user, SdfPathVector paths);
  /* What to dirty for a change of each light filter, field and camera material: the lights,
   * volumes and cameras using it. */
  const EntriesMap &Users();

  std::shared_ptr<std::atomic<double>> _timeCodesPerSecond;
  /* Light filters of the lights, fields of the volumes and materials of the cameras that have
   * any, and their inverse, rebuilt when invalid. */
  PathMap _lightFilters;
  PathMap _volumeFields;
  PathMap _cameraMaterials;
  /* Indices of the geometry subsets of meshes, by subset path. Locked: Houdini's viewport syncs
   * (ResyncAnimatedSubsets) on another thread than its scene notices. */
  std::mutex _subsetMutex;
  std::map<SdfPath, VtIntArray> _subsetIndices;
  EntriesMap _users;
  bool _usersValid = true;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
