/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/si_observer.h"
#include "hydra/cylinder_light.h"
#include "hydra/field.h"
#include "hydra/light.h"
#include "hydra/material.h"
#include "hydra/render_delegate.h"
#include "hydra/session.h"
#include "hydra/util.h"

#include <pxr/base/tf/getenv.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/hd/dirtyBitsTranslator.h>
#include <pxr/imaging/hd/instancedBySchema.h>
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
 * moves it, and its phase (HdCyclesSceneIndexObserver::Phase: 0 fields, 1 lights, 2 materials). */
struct MovedType {
  TfToken primType;
  TfToken retyped;
  unsigned flag;
  int phase;
};

const std::vector<MovedType> &MovedTypes()
{
  static const std::vector<MovedType> types = {
#ifdef WITH_OPENVDB
      {_tokens->openvdbAsset, HdCyclesPrimTypeTokens->openvdbAsset, OBSERVE_LIGHTS, 0},
#endif
#ifdef WITH_HOUDINI_VOLUMES
      {_tokens->houdiniFieldAsset,
       HdCyclesPrimTypeTokens->houdiniFieldAsset,
       OBSERVE_LIGHTS,
       0},
#endif
      {HdPrimTypeTokens->cylinderLight, HdCyclesPrimTypeTokens->cylinderLight, OBSERVE_LIGHTS, 1},
      {HdPrimTypeTokens->diskLight, HdCyclesPrimTypeTokens->diskLight, OBSERVE_LIGHTS, 1},
      {HdPrimTypeTokens->distantLight, HdCyclesPrimTypeTokens->distantLight, OBSERVE_LIGHTS, 1},
      {HdPrimTypeTokens->domeLight, HdCyclesPrimTypeTokens->domeLight, OBSERVE_LIGHTS, 1},
      {HdPrimTypeTokens->rectLight, HdCyclesPrimTypeTokens->rectLight, OBSERVE_LIGHTS, 1},
      {HdPrimTypeTokens->sphereLight, HdCyclesPrimTypeTokens->sphereLight, OBSERVE_LIGHTS, 1},
      {HdPrimTypeTokens->material, HdCyclesPrimTypeTokens->material, OBSERVE_MATERIALS, 2},
  };
  return types;
}

/* The moved type of the renamed type `retyped`, null for other types. */
const MovedType *FindRetyped(const TfToken &retyped)
{
  for (const MovedType &type : MovedTypes()) {
    if (type.retyped == retyped) {
      return &type;
    }
  }
  return nullptr;
}

}  // namespace

unsigned GetSceneIndexObserverFlags()
{
  static const unsigned flags = [] {
    unsigned result = 0;
    for (const std::string &name :
         TfStringTokenize(TfGetenv("HD_CYCLES_SCENE_INDEX_OBSERVER", "0"), ", |"))
    {
      if (name == "0") {
        continue;
      }
      if (name == "1") {
        result |= OBSERVE_MATERIALS | OBSERVE_LIGHTS | OBSERVE_GEOMETRY;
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
      else {
        TF_WARN("HD_CYCLES_SCENE_INDEX_OBSERVER: unknown value '%s' (materials, lights, geometry)",
                name.c_str());
      }
    }
    /* In the husk log, to tell the two modes apart. */
    if (result) {
      printf("hdCycles: scene index observer on (HD_CYCLES_SCENE_INDEX_OBSERVER=%s)\n",
             TfGetenv("HD_CYCLES_SCENE_INDEX_OBSERVER").c_str());
    }
    return result;
  }();
  return flags;
}

/* HdCyclesRetypeSceneIndex */

HdSceneIndexBaseRefPtr HdCyclesRetypeSceneIndex::New(const HdSceneIndexBaseRefPtr &input)
{
  /* Only the moved prim types: geometry is still made of Hydra 1.0 prims. */
  const unsigned flags = GetSceneIndexObserverFlags() & (OBSERVE_MATERIALS | OBSERVE_LIGHTS);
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
    /* Instanced lights stay with the render index: they read their instancer from it
     * (HdCyclesLightInstances). */
    if (HdPrimTypeIsLight(primType)) {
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
  if (_flags & OBSERVE_LIGHTS) {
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

HdCyclesSceneIndexObserver::HdCyclesSceneIndexObserver(HdCyclesSession *session,
                                                       const HdSceneIndexBaseRefPtr &sceneIndex)
    : _session(session), _sceneIndex(sceneIndex)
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
      else {
        prim.bprim->Finalize(_session);
      }
    }
  }
}

void HdCyclesSceneIndexObserver::Record(const Event::Kind kind,
                                        const SdfPath &path,
                                        const HdDataSourceLocatorSet &locators,
                                        const TfToken &primType)
{
  _events.push_back({kind, path, locators, primType});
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
    /* Its type changed to one the render index syncs. */
    else if (_owned.erase(entry.primPath)) {
      Record(Event::REMOVED, entry.primPath);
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
  }
}

void HdCyclesSceneIndexObserver::Process()
{
  std::vector<Event> events;
  {
    const std::lock_guard<std::mutex> lock(_mutex);
    events.swap(_events);
  }

  const auto finalize = [this](Prim &prim) {
    if (prim.sprim) {
      prim.sprim->Finalize(_session);
    }
    else {
      prim.bprim->Finalize(_session);
    }
  };

  /* What HdSceneIndexAdapterSceneDelegate and the render index do with these notices. */
  for (const Event &event : events) {
    switch (event.kind) {
      case Event::ADDED: {
        static_assert(FIELDS == 0 && LIGHTS == 1 && MATERIALS == 2, "MovedTypes() phases");
        const MovedType *type = nullptr;
        for (const MovedType &moved : MovedTypes()) {
          if (moved.primType == event.primType) {
            type = &moved;
          }
        }
        /* Added again: a resync of the whole prim, a new prim if its type changed. */
        bool resync = false;
        for (std::map<SdfPath, Prim> &prims : _prims) {
          const auto it = prims.find(event.path);
          if (it == prims.end()) {
            continue;
          }
          if (it->second.primType == event.primType) {
            it->second.dirtyBits = HdChangeTracker::AllDirty;
            resync = true;
          }
          else {
            finalize(it->second);
            prims.erase(it);
          }
        }
        if (resync || !type) {
          break;
        }
        Prim &prim = _prims[type->phase][event.path];
        prim.primType = event.primType;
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
            finalize(it->second);
            it = prims.erase(it);
          }
        }
        break;
      }
      case Event::DIRTIED: {
        for (int phase = 0; phase < NUM_PHASES; ++phase) {
          const auto it = _prims[phase].find(event.path);
          if (it != _prims[phase].end()) {
            it->second.dirtyBits |=
                phase == FIELDS ?
                    HdDirtyBitsTranslator::BprimLocatorSetToDirtyBits(it->second.primType,
                                                                      event.locators) :
                    HdDirtyBitsTranslator::SprimLocatorSetToDirtyBits(it->second.primType,
                                                                      event.locators);
          }
        }
        break;
      }
    }
  }

  /* The prims read their prim without a scene delegate (GetPrim), fields, then lights, then
   * materials. A sync that found the scene locked keeps its dirty bits, like the render index
   * does, and syncs again next time.
   * shortcut: visits every prim each sync; keep a dirty list if scenes with very many materials
   * or lights show this in the sync time. */
  if (!_sceneIndex) {
    return;
  }
  const ScopedSceneIndex scope(get_pointer(_sceneIndex));
  for (std::map<SdfPath, Prim> &prims : _prims) {
    for (auto &[path, prim] : prims) {
      if (prim.dirtyBits == HdChangeTracker::Clean) {
        continue;
      }
      if (prim.sprim) {
        prim.sprim->Sync(nullptr, _session, &prim.dirtyBits);
      }
      else {
        prim.bprim->Sync(nullptr, _session, &prim.dirtyBits);
      }
    }
  }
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

bool HdCyclesSceneIndexObserver::Owns(const SdfPath &id) const
{
  return std::any_of(std::begin(_prims), std::end(_prims), [&](const auto &prims) {
    return prims.count(id) != 0;
  });
}

SdfPathVector HdCyclesSceneIndexObserver::GetPaths(const TfToken &primType) const
{
  SdfPathVector paths;
  for (const std::map<SdfPath, Prim> &prims : _prims) {
    for (const auto &[path, prim] : prims) {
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

HDCYCLES_NAMESPACE_CLOSE_SCOPE
