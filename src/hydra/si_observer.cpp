/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/si_observer.h"
#include "hydra/cylinder_light.h"
#include "hydra/field.h"
#include "hydra/instancer.h"
#include "hydra/light.h"
#include "hydra/material.h"
#include "hydra/render_delegate.h"
#include "hydra/session.h"
#include "hydra/util.h"
#include "hydra/work_lights.h"

#include <pxr/base/tf/getenv.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/base/work/loops.h>
#include <pxr/base/work/withScopedParallelism.h>
#include <pxr/imaging/hd/dirtyBitsTranslator.h>
#include <pxr/imaging/hd/instancedBySchema.h>
#include <pxr/imaging/hd/materialSchema.h>
#include <pxr/imaging/hd/materialBindingsSchema.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneIndexPrimView.h>
#include <pxr/imaging/hd/tokens.h>

#include <algorithm>

HDCYCLES_NAMESPACE_OPEN_SCOPE

TF_DEFINE_PUBLIC_TOKENS(HdCyclesPrimTypeTokens, HD_CYCLES_PRIM_TYPE_TOKENS);

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
   (openvdbAsset)
   (houdiniFieldAsset)
);
// clang-format on

namespace {

/* A prim type the scene index observer can own: its Hydra type, its renamed type, the flag that
 * moves it, and its phase (HdCyclesSceneIndexObserver::Phase: 0 instancers, 1 fields, 2 lights,
 * 3 materials, 4 geometry). Geometry keeps its type (HdCyclesHandleRprim). */
struct MovedType {
  TfToken primType;
  TfToken retyped;
  unsigned flag;
  int phase;
};

const std::vector<MovedType> &MovedTypes()
{
  static const std::vector<MovedType> types = {
      {HdPrimTypeTokens->instancer, HdCyclesPrimTypeTokens->instancer, OBSERVE_INSTANCERS, 0},
#ifdef WITH_OPENVDB
      {_tokens->openvdbAsset, HdCyclesPrimTypeTokens->openvdbAsset, OBSERVE_LIGHTS, 1},
#endif
#ifdef WITH_HOUDINI_VOLUMES
      {_tokens->houdiniFieldAsset,
       HdCyclesPrimTypeTokens->houdiniFieldAsset,
       OBSERVE_LIGHTS,
       1},
#endif
      {HdPrimTypeTokens->cylinderLight, HdCyclesPrimTypeTokens->cylinderLight, OBSERVE_LIGHTS, 2},
      {HdPrimTypeTokens->diskLight, HdCyclesPrimTypeTokens->diskLight, OBSERVE_LIGHTS, 2},
      {HdPrimTypeTokens->distantLight, HdCyclesPrimTypeTokens->distantLight, OBSERVE_LIGHTS, 2},
      {HdPrimTypeTokens->domeLight, HdCyclesPrimTypeTokens->domeLight, OBSERVE_LIGHTS, 2},
      {HdPrimTypeTokens->rectLight, HdCyclesPrimTypeTokens->rectLight, OBSERVE_LIGHTS, 2},
      {HdPrimTypeTokens->sphereLight, HdCyclesPrimTypeTokens->sphereLight, OBSERVE_LIGHTS, 2},
      {HdPrimTypeTokens->material, HdCyclesPrimTypeTokens->material, OBSERVE_MATERIALS, 3},
      {HdPrimTypeTokens->mesh, HdPrimTypeTokens->mesh, OBSERVE_GEOMETRY, 4},
      {HdPrimTypeTokens->basisCurves, HdPrimTypeTokens->basisCurves, OBSERVE_GEOMETRY, 4},
      {HdPrimTypeTokens->points, HdPrimTypeTokens->points, OBSERVE_GEOMETRY, 4},
      {HdPrimTypeTokens->particleField, HdPrimTypeTokens->particleField, OBSERVE_GEOMETRY, 4},
#ifdef WITH_OPENVDB
      {HdPrimTypeTokens->volume, HdPrimTypeTokens->volume, OBSERVE_GEOMETRY, 4},
#endif
  };
  return types;
}

/* The moved type of the renamed type `retyped`, null for other types and types not moved. */
const MovedType *FindRetyped(const TfToken &retyped)
{
  for (const MovedType &type : MovedTypes()) {
    if (type.retyped == retyped && (GetSceneIndexObserverFlags() & type.flag)) {
      return &type;
    }
  }
  return nullptr;
}

/* The instancer of `path` (the first of instancedBy, as HdSceneDelegate::GetInstancerId). */
SdfPath ReadInstancerId(const HdSceneIndexBase &sceneIndex, const SdfPath &path)
{
  const HdPathArrayDataSourceHandle pathsDs =
      HdInstancedBySchema::GetFromParent(sceneIndex.GetPrim(path).dataSource).GetPaths();
  const VtArray<SdfPath> paths = pathsDs ? pathsDs->GetTypedValue(0.0f) : VtArray<SdfPath>();
  return paths.empty() ? SdfPath() : paths.front();
}

/* The observer whose Process() syncs lights on this thread, for FindInstancer(). */
thread_local const HdCyclesSceneIndexObserver *t_observer = nullptr;

}  // namespace

unsigned GetSceneIndexObserverFlags()
{
  static const unsigned flags = [] {
    unsigned result = 0;
    for (const std::string &name :
         TfStringTokenize(TfGetenv("HD_CYCLES_SCENE_INDEX_OBSERVER", "1"), ", |"))
    {
      if (name == "0") {
        continue;
      }
      if (name == "1") {
        result |= OBSERVE_MATERIALS | OBSERVE_LIGHTS | OBSERVE_GEOMETRY | OBSERVE_INSTANCERS;
      }
      else if (name == "materials") {
        result |= OBSERVE_MATERIALS;
      }
      else if (name == "lights") {
        result |= OBSERVE_LIGHTS;
      }
      else if (name == "geometry") {
        result |= OBSERVE_GEOMETRY;
      }
      /* Every prim an instancer instances is then the observer's. */
      else if (name == "instancers") {
        result |= OBSERVE_INSTANCERS | OBSERVE_LIGHTS | OBSERVE_GEOMETRY;
      }
      else {
        TF_WARN(
            "HD_CYCLES_SCENE_INDEX_OBSERVER: unknown value '%s' (materials, lights, geometry, "
            "instancers)",
            name.c_str());
      }
    }
    return result;
  }();
  return flags;
}

/* HdCyclesRetypeSceneIndex */

HdSceneIndexBaseRefPtr HdCyclesRetypeSceneIndex::New(const HdSceneIndexBaseRefPtr &input)
{
  /* Only the renamed prim types: geometry keeps its type. */
  const unsigned flags = GetSceneIndexObserverFlags() &
                         (OBSERVE_MATERIALS | OBSERVE_LIGHTS | OBSERVE_INSTANCERS);
  if (!flags) {
    return input;
  }
  return TfCreateRefPtr(new HdCyclesRetypeSceneIndex(input, flags));
}

HdCyclesRetypeSceneIndex::HdCyclesRetypeSceneIndex(const HdSceneIndexBaseRefPtr &input,
                                                   const unsigned flags)
    : HdSingleInputFilteringSceneIndexBase(input), _flags(flags)
{
}

const TfToken &HdCyclesRetypeSceneIndex::Retype(const SdfPath &primPath,
                                                const TfToken &primType,
                                                HdContainerDataSourceHandle dataSource) const
{
  for (const MovedType &type : MovedTypes()) {
    if (type.primType != primType || !(_flags & type.flag)) {
      continue;
    }
    /* Instanced lights stay with the render index when its instancers do: they read their
     * instancer from it (HdCyclesLightInstances). */
    if (HdPrimTypeIsLight(primType) && !(_flags & OBSERVE_INSTANCERS)) {
      if (!dataSource) {
        dataSource = _GetInputSceneIndex()->GetPrim(primPath).dataSource;
      }
      const HdPathArrayDataSourceHandle instancers =
          HdInstancedBySchema::GetFromParent(dataSource).GetPaths();
      if (instancers && !instancers->GetTypedValue(0.0f).empty()) {
        return primType;
      }
    }
    return type.retyped;
  }
  return primType;
}

HdSceneIndexPrim HdCyclesRetypeSceneIndex::GetPrim(const SdfPath &primPath) const
{
  HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(primPath);
  prim.primType = Retype(primPath, prim.primType, prim.dataSource);
  return prim;
}

SdfPathVector HdCyclesRetypeSceneIndex::GetChildPrimPaths(const SdfPath &primPath) const
{
  return _GetInputSceneIndex()->GetChildPrimPaths(primPath);
}

void HdCyclesRetypeSceneIndex::_PrimsAdded(const HdSceneIndexBase & /*sender*/,
                                           const HdSceneIndexObserver::AddedPrimEntries &entries)
{
  HdSceneIndexObserver::AddedPrimEntries retyped = entries;
  for (HdSceneIndexObserver::AddedPrimEntry &entry : retyped) {
    entry.primType = Retype(entry.primPath, entry.primType);
  }
  _SendPrimsAdded(retyped);
}

void HdCyclesRetypeSceneIndex::_PrimsRemoved(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::RemovedPrimEntries &entries)
{
  _SendPrimsRemoved(entries);
}

void HdCyclesRetypeSceneIndex::_PrimsDirtied(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::DirtiedPrimEntries &entries)
{
  /* A light that became instanced or no longer is changes owner: added again with its type. */
  HdSceneIndexObserver::AddedPrimEntries readded;
  if ((_flags & OBSERVE_LIGHTS) && !(_flags & OBSERVE_INSTANCERS)) {
    for (const HdSceneIndexObserver::DirtiedPrimEntry &entry : entries) {
      if (entry.dirtyLocators.Intersects(HdInstancedBySchema::GetDefaultLocator())) {
        const HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(entry.primPath);
        if (HdPrimTypeIsLight(prim.primType)) {
          readded.emplace_back(entry.primPath,
                               Retype(entry.primPath, prim.primType, prim.dataSource));
        }
      }
    }
  }
  if (!readded.empty()) {
    _SendPrimsAdded(readded);
  }
  _SendPrimsDirtied(entries);
}

/* HdCyclesSceneIndexObserver */

HdCyclesSceneIndexObserver::HdCyclesSceneIndexObserver(HdCyclesDelegate *delegate,
                                                       HdCyclesSession *session,
                                                       const HdSceneIndexBaseRefPtr &sceneIndex)
    : _delegate(delegate), _session(session), _sceneIndex(sceneIndex)
{
  sceneIndex->AddObserver(HdSceneIndexObserverPtr(this));
  /* Like HdSceneIndexAdapterSceneDelegate: the prims already there. */
  AddedPrimEntries entries;
  for (const SdfPath &path : HdSceneIndexPrimView(sceneIndex)) {
    entries.emplace_back(path, sceneIndex->GetPrim(path).primType);
  }
  PrimsAdded(*sceneIndex, entries);
}

HdCyclesSceneIndexObserver::~HdCyclesSceneIndexObserver()
{
  if (_sceneIndex) {
    _sceneIndex->RemoveObserver(HdSceneIndexObserverPtr(this));
  }
  /* As the render index does with its prims. */
  for (int phase = NUM_PHASES - 1; phase >= 0; --phase) {
    for (auto &[path, prim] : _prims[phase]) {
      if (prim.sprim) {
        prim.sprim->Finalize(_session);
      }
      else if (prim.bprim) {
        prim.bprim->Finalize(_session);
      }
      else if (prim.instancer) {
        prim.instancer->Finalize(_session);
      }
      else {
        prim.rprim->Finalize(_session);
      }
    }
  }
}

void HdCyclesSceneIndexObserver::Record(const Event::Kind kind,
                                        const SdfPath &path,
                                        const HdDataSourceLocatorSet &locators,
                                        const TfToken &primType,
                                        const HdDirtyBits bits)
{
  _events.push_back({kind, path, locators, primType, bits});
}

void HdCyclesSceneIndexObserver::PrimsAdded(const HdSceneIndexBase & /*sender*/,
                                            const AddedPrimEntries &entries)
{
  const std::lock_guard<std::mutex> lock(_mutex);
  for (const AddedPrimEntry &entry : entries) {
    if (const MovedType *type = FindRetyped(entry.primType)) {
      _owned.insert(entry.primPath);
      Record(Event::ADDED, entry.primPath, {}, type->primType);
    }
    /* Its type changed to one the observer does not own: only this prim goes, its descendants
     * stay in the scene without new notices. */
    else if (_owned.erase(entry.primPath)) {
      Record(Event::ADDED, entry.primPath);
    }
    /* Like HdSceneIndexAdapterSceneDelegate: a geometry subset added (again) or retyped changes
     * the topology of its geometry. */
    const SdfPath parent = entry.primPath.GetParentPath();
    const bool subset = entry.primType == HdPrimTypeTokens->geomSubset;
    if (subset ? _owned.count(parent) != 0 : _subsets.erase(entry.primPath) != 0) {
      if (subset) {
        _subsets.insert(entry.primPath);
      }
      Record(Event::DIRTIED, parent, {}, {}, HdChangeTracker::DirtyTopology);
    }
  }
}

void HdCyclesSceneIndexObserver::PrimsRemoved(const HdSceneIndexBase & /*sender*/,
                                              const RemovedPrimEntries &entries)
{
  const std::lock_guard<std::mutex> lock(_mutex);
  for (const RemovedPrimEntry &entry : entries) {
    /* The prim and its descendants, which follow it in path order. */
    auto it = _owned.lower_bound(entry.primPath);
    if (it == _owned.end() || !it->HasPrefix(entry.primPath)) {
      continue;
    }
    while (it != _owned.end() && it->HasPrefix(entry.primPath)) {
      it = _owned.erase(it);
    }
    Record(Event::REMOVED, entry.primPath);
  }
  /* Geometry subsets removed from geometry that stays. */
  for (const RemovedPrimEntry &entry : entries) {
    auto it = _subsets.lower_bound(entry.primPath);
    while (it != _subsets.end() && it->HasPrefix(entry.primPath)) {
      if (_owned.count(it->GetParentPath())) {
        Record(Event::DIRTIED, it->GetParentPath(), {}, {}, HdChangeTracker::DirtyTopology);
      }
      it = _subsets.erase(it);
    }
  }
}

void HdCyclesSceneIndexObserver::PrimsDirtied(const HdSceneIndexBase & /*sender*/,
                                              const DirtiedPrimEntries &entries)
{
  Dirty(entries);
}

void HdCyclesSceneIndexObserver::PrimsRenamed(const HdSceneIndexBase &sender,
                                              const RenamedPrimEntries &entries)
{
  RemovedPrimEntries removed;
  AddedPrimEntries added;
  ConvertPrimsRenamedToRemovedAndAdded(sender, entries, &removed, &added);
  PrimsRemoved(sender, removed);
  PrimsAdded(sender, added);
}

void HdCyclesSceneIndexObserver::Dirty(const DirtiedPrimEntries &entries)
{
  const std::lock_guard<std::mutex> lock(_mutex);
  for (const DirtiedPrimEntry &entry : entries) {
    if (_owned.count(entry.primPath)) {
      Record(Event::DIRTIED, entry.primPath, entry.dirtyLocators);
    }
    else if (_subsets.count(entry.primPath)) {
      Record(Event::DIRTIED,
             entry.primPath.GetParentPath(),
             {},
             {},
             HdChangeTracker::DirtyTopology);
    }
  }
}

bool HdCyclesSceneIndexObserver::Process()
{
  static const bool native = TfGetenvBool("HD_CYCLES_NATIVE_WORK_LIGHTS", false);
  std::vector<Event> events;
  {
    const std::lock_guard<std::mutex> lock(_mutex);
    events.swap(_events);
  }
  const bool primsChanged = std::any_of(events.begin(), events.end(), [](const Event &event) {
    return event.kind != Event::DIRTIED;
  });

  const auto finalize = [this](Prim &prim) {
    if (prim.sprim) {
      prim.sprim->Finalize(_session);
    }
    else if (prim.bprim) {
      prim.bprim->Finalize(_session);
    }
    else if (prim.instancer) {
      prim.instancer->Finalize(_session);
    }
    else {
      prim.rprim->Finalize(_session);
    }
  };

  /* With `instancers`, the instancer of each instanced prim, read when the prim is added or its
   * instancedBy changes, like HdRprim::_UpdateInstancer registers it with the change tracker.
   * shortcut: one GetPrim per added light, geometry or instancer; keep the instancer path the
   * prims read in their own sync if this shows in the load time of scenes with millions of
   * prims. */
  const bool readInstancers = (GetSceneIndexObserverFlags() & OBSERVE_INSTANCERS) && _sceneIndex;
  const auto setInstancer = [&](const SdfPath &path, Prim &prim, const SdfPath &instancerId) {
    if (instancerId == prim.instancerId) {
      return false;
    }
    if (!prim.instancerId.IsEmpty()) {
      const auto it = _dependents.find(prim.instancerId);
      if (it != _dependents.end() && it->second.erase(path) && it->second.empty()) {
        _dependents.erase(it);
      }
    }
    if (!instancerId.IsEmpty()) {
      _dependents[instancerId].insert(path);
    }
    prim.instancerId = instancerId;
    return true;
  };
  const auto updateInstancer = [&](const int phase, const SdfPath &path, Prim &prim) {
    return readInstancers && (phase == INSTANCERS || phase == LIGHTS || phase == GEOMETRY) &&
           setInstancer(path, prim, ReadInstancerId(*_sceneIndex, path));
  };
  /* Instancers edited, with their dirty bits: their prims see the edit below. */
  std::map<SdfPath, HdDirtyBits> editedInstancers;

  /* What HdSceneIndexAdapterSceneDelegate and the render index do with these notices. */
  for (const Event &event : events) {
    switch (event.kind) {
      case Event::ADDED: {
        static_assert(INSTANCERS == 0 && FIELDS == 1 && LIGHTS == 2 && MATERIALS == 3 &&
                          GEOMETRY == 4,
                      "MovedTypes() phases");
        const MovedType *type = nullptr;
        for (const MovedType &moved : MovedTypes()) {
          if (moved.primType == event.primType) {
            type = &moved;
          }
        }
        /* Added again: a resync of the whole prim, a new prim if its type changed. */
        bool resync = false;
        for (int phase = 0; phase < NUM_PHASES; ++phase) {
          std::map<SdfPath, Prim> &prims = _prims[phase];
          const auto it = prims.find(event.path);
          if (it == prims.end()) {
            continue;
          }
          if (it->second.primType == event.primType) {
            it->second.dirtyBits = HdChangeTracker::AllDirty;
            resync = true;
            _dirty[phase].insert(event.path);
            updateInstancer(phase, event.path, it->second);
            if (phase == INSTANCERS) {
              editedInstancers[event.path] |= HdChangeTracker::AllDirty;
            }
          }
          else {
            setInstancer(event.path, it->second, SdfPath());
            finalize(it->second);
            prims.erase(it);
          }
        }
        if (resync || !type) {
          break;
        }
        Prim &prim = _prims[type->phase][event.path];
        prim.primType = event.primType;
        _dirty[type->phase].insert(event.path);
        updateInstancer(type->phase, event.path, prim);
        if (type->phase == INSTANCERS) {
          prim.instancer = std::make_unique<HdCyclesInstancer>(this, event.path);
          prim.dirtyBits = prim.instancer->GetInitialDirtyBitsMask();
          editedInstancers[event.path] |= prim.dirtyBits;
          break;
        }
        if (type->phase == GEOMETRY) {
          /* Synced once its handle rprim synced (SyncGeometry). */
          prim.rprim.reset(_delegate->CreateGeometry(event.primType, event.path));
          if (!prim.rprim) {
            _prims[GEOMETRY].erase(event.path);
            break;
          }
          prim.dirtyBits = prim.rprim->GetInitialDirtyBitsMask();
          break;
        }
        if (type->phase == FIELDS) {
          prim.bprim = std::make_unique<HdCyclesField>(event.path, event.primType);
          prim.dirtyBits = prim.bprim->GetInitialDirtyBitsMask();
          break;
        }
        if (type->phase == MATERIALS) {
          prim.sprim = std::make_unique<HdCyclesMaterial>(event.path);
        }
        else if (event.primType == HdPrimTypeTokens->cylinderLight) {
          prim.sprim = std::make_unique<HdCyclesCylinderLight>(event.path);
        }
        else {
          prim.sprim = std::make_unique<HdCyclesLight>(event.path, event.primType);
        }
        prim.dirtyBits = prim.sprim->GetInitialDirtyBitsMask();
        break;
      }
      case Event::REMOVED: {
        for (std::map<SdfPath, Prim> &prims : _prims) {
          auto it = prims.lower_bound(event.path);
          while (it != prims.end() && it->first.HasPrefix(event.path)) {
            setInstancer(it->first, it->second, SdfPath());
            finalize(it->second);
            it = prims.erase(it);
          }
        }
        break;
      }
      case Event::DIRTIED: {
        for (int phase = 0; phase < NUM_PHASES; ++phase) {
          const auto it = _prims[phase].find(event.path);
          if (it == _prims[phase].end()) {
            continue;
          }
          const TfToken &primType = it->second.primType;
          HdDirtyBits bits =
              event.bits |
              (phase == INSTANCERS ?
                   HdDirtyBitsTranslator::InstancerLocatorSetToDirtyBits(primType,
                                                                         event.locators) :
               phase == FIELDS ?
                   HdDirtyBitsTranslator::BprimLocatorSetToDirtyBits(primType, event.locators) :
               phase == GEOMETRY ?
                   HdDirtyBitsTranslator::RprimLocatorSetToDirtyBits(primType, event.locators) :
                   HdDirtyBitsTranslator::SprimLocatorSetToDirtyBits(primType, event.locators));
          if (native && phase == LIGHTS && _session->IsWorkLight(event.path) &&
              event.locators.Intersects(HdMaterialSchema::GetDefaultLocator()))
          {
            bits |= HdLight::DirtyParams;
          }
          if (event.locators.Intersects(HdInstancedBySchema::GetDefaultLocator()) &&
              updateInstancer(phase, event.path, it->second))
          {
            bits |= HdChangeTracker::DirtyInstancer;
          }
          /* An edit of a parent's visibility, or a frame change when it is animated, dirties all
           * instancers below: no sync of all their instances when they stay as they are. */
          if (phase == INSTANCERS && bits == HdChangeTracker::DirtyVisibility &&
              !static_cast<HdCyclesInstancer *>(it->second.instancer.get())
                   ->IsVisibilityModified())
          {
            bits = HdChangeTracker::Clean;
          }
          it->second.dirtyBits |= bits;
          if (bits) {
            _dirty[phase].insert(event.path);
          }
          if (phase == INSTANCERS && bits) {
            editedInstancers[event.path] |= bits;
          }
        }
        break;
      }
    }
  }

  /* Like HdChangeTracker::MarkInstancerDirty: the prims of an edited instancer, through nested
   * instancers, get DirtyInstancer, and DirtyInstanceIndex when its instance indices changed. */
  static_assert(HdLight::DirtyInstancer == HdChangeTracker::DirtyInstancer, "light bits");
  std::vector<std::pair<SdfPath, HdDirtyBits>> edited(editedInstancers.begin(),
                                                      editedInstancers.end());
  std::set<SdfPath> visited;
  while (!edited.empty()) {
    const auto [id, bits] = edited.back();
    edited.pop_back();
    const auto dependents = _dependents.find(id);
    if (dependents == _dependents.end()) {
      continue;
    }
    const HdDirtyBits propagate = HdChangeTracker::DirtyInstancer |
                                  (bits & HdChangeTracker::DirtyInstanceIndex);
    for (const SdfPath &path : dependents->second) {
      for (const int phase : {INSTANCERS, LIGHTS, GEOMETRY}) {
        const auto it = _prims[phase].find(path);
        if (it == _prims[phase].end()) {
          continue;
        }
        it->second.dirtyBits |= phase == LIGHTS ? HdDirtyBits(HdLight::DirtyInstancer) : propagate;
        _dirty[phase].insert(path);
        if (phase == INSTANCERS && visited.insert(path).second) {
          edited.emplace_back(path, propagate);
        }
      }
    }
  }

  /* The prims read their prim without a scene delegate (GetPrim), fields, then lights here,
   * before the render index syncs its materials; the materials in SyncMaterials(). A sync that
   * found the scene locked clears its dirty bits and asks for a sync again
   * (HdCyclesSession::DeferSync, HdCyclesDelegate::SendResync -> Dirty()). */
  if (!_sceneIndex) {
    return true;
  }
  /* Houdini can send the mode before or after replacing the temporary sprims. Recheck
   * either change before syncing lights, including transitions within one fallback mode.
   * Property and camera edits then follow the ordinary light dirty bits. */
  const int mode = _session->WorkLightMode();
  if (native && (GetSceneIndexObserverFlags() & OBSERVE_LIGHTS) &&
      (mode != _lastWorkLightMode || (mode >= 0 && primsChanged)))
  {
    _lastWorkLightMode = mode;
    WorkLights rig;
    SdfPath delegate;
    std::set<SdfPath> paths;
    static const TfToken usdInfo("__usdPrimInfo");
    for (const auto &[path, prim] : _prims[LIGHTS]) {
      if (!_session->IsViewport()) {
        break;
      }
      if (path.GetPathElementCount() != 2 ||
          !WorkLights::IsDelegate(path.GetParentPath().GetName()))
      {
        continue;
      }
      const auto ds = _sceneIndex->GetPrim(path).dataSource;
      if (!ds || ds->Get(usdInfo)) {
        continue;  // An authored USD prim, even if its name resembles the imaging delegate.
      }
      if (delegate.IsEmpty()) {
        delegate = path.GetParentPath();
      }
      rig.invalid |= delegate != path.GetParentPath() || !prim.instancerId.IsEmpty();
      rig.Add(path.GetName(),
              prim.primType == HdPrimTypeTokens->distantLight,
              prim.primType == HdPrimTypeTokens->domeLight);
      paths.insert(path);
    }
    if (_session->SetWorkLights(rig.Matches(mode) ? mode : 0, paths)) {
      for (auto &[path, prim] : _prims[LIGHTS]) {
        prim.dirtyBits |= HdLight::DirtyParams;
        _dirty[LIGHTS].insert(path);
      }
    }
  }
  _materialsPending = !_dirty[MATERIALS].empty();
  const ScopedSceneIndex scope(get_pointer(_sceneIndex));
  /* Instancers, then the lights that find them (FindInstancer). */
  t_observer = this;
  /* By type in MovedTypes() order, then by path, like the render index syncs (and so creates)
   * them: the Cycles light order changes the samples (a distant light and a dome light). */
  for (const MovedType &type : MovedTypes()) {
    if (type.phase >= MATERIALS) {
      continue;
    }
    for (const SdfPath &path : _dirty[type.phase]) {
      const auto it = _prims[type.phase].find(path);
      if (it == _prims[type.phase].end() || it->second.primType != type.primType ||
          it->second.dirtyBits == HdChangeTracker::Clean)
      {
        continue;
      }
      Prim &prim = it->second;
      if (prim.sprim) {
        prim.sprim->Sync(nullptr, _session, &prim.dirtyBits);
      }
      else if (prim.bprim) {
        prim.bprim->Sync(nullptr, _session, &prim.dirtyBits);
      }
      else {
        /* Clean afterwards, as HdInstancer::_SyncInstancerAndParents leaves it. */
        prim.instancer->Sync(nullptr, _session, &prim.dirtyBits);
        prim.dirtyBits = HdChangeTracker::Clean;
      }
    }
  }
  t_observer = nullptr;
  for (int phase = 0; phase < MATERIALS; ++phase) {
    ForgetClean(phase);
  }
  return primsChanged;
}

void HdCyclesSceneIndexObserver::ForgetClean(const int phase)
{
  for (auto it = _dirty[phase].begin(); it != _dirty[phase].end();) {
    const auto prim = _prims[phase].find(*it);
    if (prim == _prims[phase].end() || prim->second.dirtyBits == HdChangeTracker::Clean) {
      it = _dirty[phase].erase(it);
    }
    else {
      ++it;
    }
  }
}

void HdCyclesSceneIndexObserver::SyncMaterials()
{
  if (!_materialsPending) {
    return;
  }
  const std::lock_guard<std::mutex> lock(_materialsMutex);
  if (!_materialsPending) {
    return;
  }
  /* On an rprim sync thread, a wait inside a material sync must not take another rprim sync,
   * which would wait for this lock. */
  WorkWithScopedParallelism(
      [&] {
        const ScopedSceneIndex scope(get_pointer(_sceneIndex));
        for (const SdfPath &path : _dirty[MATERIALS]) {
          const auto it = _prims[MATERIALS].find(path);
          if (it != _prims[MATERIALS].end() && it->second.dirtyBits != HdChangeTracker::Clean) {
            it->second.sprim->Sync(nullptr, _session, &it->second.dirtyBits);
          }
        }
      },
      false);
  ForgetClean(MATERIALS);
  _materialsPending = false;
}

HdCyclesMaterial *HdCyclesSceneIndexObserver::FindMaterial(const SdfPath &id) const
{
  const auto it = _prims[MATERIALS].find(id);
  return it != _prims[MATERIALS].end() ? static_cast<HdCyclesMaterial *>(it->second.sprim.get()) :
                                         nullptr;
}

HdCyclesField *HdCyclesSceneIndexObserver::FindField(const SdfPath &id) const
{
  const auto it = _prims[FIELDS].find(id);
  return it != _prims[FIELDS].end() ? static_cast<HdCyclesField *>(it->second.bprim.get()) :
                                      nullptr;
}

HdCyclesInstancer *HdCyclesSceneIndexObserver::FindInstancer(const SdfPath &id) const
{
  const auto it = _prims[INSTANCERS].find(id);
  return it != _prims[INSTANCERS].end() ?
             static_cast<HdCyclesInstancer *>(it->second.instancer.get()) :
             nullptr;
}

void HdCyclesSceneIndexObserver::HandleSynced(const SdfPath &id,
                                              HdSceneDelegate *sceneDelegate,
                                              const int32_t primId,
                                              const HdDirtyBits dirtyBits)
{
  const std::lock_guard<std::mutex> lock(_mutex);
  _handleSyncs.push_back({id, sceneDelegate, primId, dirtyBits});
}

void HdCyclesSceneIndexObserver::SyncGeometry()
{
  std::vector<HandleSync> handleSyncs;
  {
    const std::lock_guard<std::mutex> lock(_mutex);
    handleSyncs.swap(_handleSyncs);
  }
  std::map<SdfPath, Prim> &geometry = _prims[GEOMETRY];
  for (const HandleSync &handle : handleSyncs) {
    const auto it = geometry.find(handle.path);
    if (it == geometry.end()) {
      continue;
    }
    Prim &prim = it->second;
    prim.sceneDelegate = handle.sceneDelegate;
    prim.dirtyBits |= handle.dirtyBits;
    /* The primId AOV is the handle's, which Houdini resolves to the prim path. */
    if (prim.rprim->GetPrimId() != handle.primId) {
      prim.rprim->SetPrimId(handle.primId);
      prim.dirtyBits |= HdChangeTracker::DirtyPrimID;
    }
    _dirty[GEOMETRY].insert(handle.path);
  }

  /* Geometry whose handle did not sync yet is of a render tag not drawn, like a Hydra 1.0 rprim
   * the render index does not sync: it syncs with all its dirty bits when its handle does. */
  std::vector<Prim *> dirty;
  for (auto it = _dirty[GEOMETRY].begin(); it != _dirty[GEOMETRY].end();) {
    const auto prim = geometry.find(*it);
    if (prim != geometry.end() && prim->second.sceneDelegate &&
        prim->second.dirtyBits != HdChangeTracker::Clean)
    {
      dirty.push_back(&prim->second);
    }
    it = _dirty[GEOMETRY].erase(it);
  }
  /* In parallel like the render index's rprim sync: the Cycles part of each sync takes the scene
   * lock. The scene delegate is the render index's: it reads the terminal scene index. */
  WorkParallelForN(dirty.size(), [&](const size_t begin, const size_t end) {
    for (size_t i = begin; i < end; ++i) {
      Prim &prim = *dirty[i];
      /* Like the render index: a new topology clears the geometry, which then needs its points,
       * normals and primvars again (HdCyclesMesh::_PropagateDirtyBits). */
      prim.dirtyBits = prim.rprim->PropagateRprimDirtyBits(prim.dirtyBits);
      prim.rprim->Sync(prim.sceneDelegate, _session, &prim.dirtyBits, TfToken());
    }
  });
  /* A sync that found the scene locked keeps its bits itself and asks for a resync
   * (HdCyclesSession::DeferSync, HdCyclesDelegate::SendResync -> Dirty()). */
  for (Prim *prim : dirty) {
    if (prim->dirtyBits != HdChangeTracker::Clean) {
      _dirty[GEOMETRY].insert(prim->rprim->GetId());
    }
  }
}

HdCyclesRenderTagVisibility *HdCyclesSceneIndexObserver::FindGeometry(const SdfPath &id) const
{
  const auto it = _prims[GEOMETRY].find(id);
  return it != _prims[GEOMETRY].end() ?
             dynamic_cast<HdCyclesRenderTagVisibility *>(it->second.rprim.get()) :
             nullptr;
}

bool HdCyclesSceneIndexObserver::Owns(const SdfPath &id) const
{
  return std::any_of(std::begin(_prims), std::end(_prims), [&](const auto &prims) {
    return prims.count(id) != 0;
  });
}

SdfPathVector HdCyclesSceneIndexObserver::GetPaths(const TfToken &primType) const
{
  SdfPathVector paths;
  for (int phase = 0; phase < GEOMETRY; ++phase) {
    for (const auto &[path, prim] : _prims[phase]) {
      if (prim.primType == primType) {
        paths.push_back(path);
      }
    }
  }
  return paths;
}

HdCyclesMaterial *FindMaterial(HdRenderIndex &renderIndex, const SdfPath &id)
{
  if (const HdCyclesSceneIndexObserver *observer =
          static_cast<HdCyclesDelegate *>(renderIndex.GetRenderDelegate())
              ->GetSceneIndexObserver())
  {
    if (HdCyclesMaterial *material = observer->FindMaterial(id)) {
      return material;
    }
  }
  return static_cast<HdCyclesMaterial *>(renderIndex.GetSprim(HdPrimTypeTokens->material, id));
}

SdfPath GetMaterialBindingPath(const HdContainerDataSourceHandle &primDs)
{
  const HdMaterialBindingsSchema bindings = HdMaterialBindingsSchema::GetFromParent(primDs);
  HdMaterialBindingSchema binding = bindings.GetMaterialBinding(HdTokens->full);
  if (!binding) {
    binding = bindings.GetMaterialBinding();
  }
  const HdPathDataSourceHandle pathDs = binding.GetPath();
  return pathDs ? pathDs->GetTypedValue(0.0f) : SdfPath();
}

HdCyclesField *FindField(const HdRenderIndex &renderIndex, const SdfPath &id)
{
  if (const HdCyclesSceneIndexObserver *observer =
          static_cast<HdCyclesDelegate *>(renderIndex.GetRenderDelegate())
              ->GetSceneIndexObserver())
  {
    if (HdCyclesField *field = observer->FindField(id)) {
      return field;
    }
  }
  if (HdBprim *field = renderIndex.GetBprim(_tokens->openvdbAsset, id)) {
    return static_cast<HdCyclesField *>(field);
  }
  return static_cast<HdCyclesField *>(renderIndex.GetBprim(_tokens->houdiniFieldAsset, id));
}

/* Whether the render delegate of `renderIndex` has an observer that owns instancers. */
static const HdCyclesSceneIndexObserver *InstancerObserver(const HdRenderIndex &renderIndex)
{
  if (!(GetSceneIndexObserverFlags() & OBSERVE_INSTANCERS)) {
    return nullptr;
  }
  return static_cast<HdCyclesDelegate *>(renderIndex.GetRenderDelegate())->GetSceneIndexObserver();
}

void SyncInstancer(HdRenderIndex &renderIndex, const SdfPath &id)
{
  if (!InstancerObserver(renderIndex)) {
    HdInstancer::_SyncInstancerAndParents(renderIndex, id);
  }
}

HdCyclesInstancer *FindInstancer(const HdRenderIndex *renderIndex, const SdfPath &id)
{
  if (!renderIndex) {
    return t_observer ? t_observer->FindInstancer(id) : nullptr;
  }
  if (const HdCyclesSceneIndexObserver *observer = InstancerObserver(*renderIndex)) {
    return observer->FindInstancer(id);
  }
  return static_cast<HdCyclesInstancer *>(renderIndex->GetInstancer(id));
}

void SyncObserverMaterials(HdRenderIndex &renderIndex)
{
  if (HdCyclesSceneIndexObserver *observer =
          static_cast<HdCyclesDelegate *>(renderIndex.GetRenderDelegate())
              ->GetSceneIndexObserver())
  {
    observer->SyncMaterials();
  }
}

/* HdCyclesHandleRprim */

HdCyclesHandleRprim::HdCyclesHandleRprim(const SdfPath &id, HdCyclesDelegate *delegate)
    : HdRprim(id), _delegate(delegate)
{
}

HdDirtyBits HdCyclesHandleRprim::GetInitialDirtyBitsMask() const
{
  return HdChangeTracker::DirtyPrimID | HdChangeTracker::DirtyVisibility |
         HdChangeTracker::DirtyInstancer;
}

HdDirtyBits HdCyclesHandleRprim::_PropagateDirtyBits(const HdDirtyBits bits) const
{
  return bits;
}

void HdCyclesHandleRprim::_InitRepr(const TfToken & /*reprToken*/, HdDirtyBits * /*dirtyBits*/) {}

const TfTokenVector &HdCyclesHandleRprim::GetBuiltinPrimvarNames() const
{
  static const TfTokenVector names;
  return names;
}

void HdCyclesHandleRprim::Sync(HdSceneDelegate *sceneDelegate,
                               HdRenderParam * /*renderParam*/,
                               HdDirtyBits *dirtyBits,
                               const TfToken & /*reprToken*/)
{
  /* Registers this prim with its instancer in the change tracker, which then dirties it
   * (DirtyInstancer) when the instancer changes: the only notice of that for the geometry.
   * Removing the handle removes the dependency. */
  const HdDirtyBits instancerBits = *dirtyBits & (HdChangeTracker::DirtyInstancer |
                                                  HdChangeTracker::DirtyInstanceIndex);
  _UpdateInstancer(sceneDelegate, dirtyBits);
  /* For whoever reads the render index's rprims (Houdini's selection). */
  _UpdateVisibility(sceneDelegate, dirtyBits);
  *dirtyBits = HdChangeTracker::Clean;

  HdCyclesSceneIndexObserver *observer = _delegate->GetSceneIndexObserver();
  if (!observer || (_reported && !instancerBits && _reportedPrimId == GetPrimId())) {
    return;
  }
  _reported = true;
  _reportedPrimId = GetPrimId();
  observer->HandleSynced(GetId(), sceneDelegate, GetPrimId(), instancerBits);
}

void HdCyclesHandleRprim::SetRenderTagVisible(Scene *scene, const bool visible)
{
  if (HdCyclesSceneIndexObserver *observer = _delegate->GetSceneIndexObserver()) {
    if (HdCyclesRenderTagVisibility *geometry = observer->FindGeometry(GetId())) {
      geometry->SetRenderTagVisible(scene, visible);
    }
  }
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
