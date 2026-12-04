/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/si_observer.h"
#include "hydra/material.h"
#include "hydra/render_delegate.h"
#include "hydra/session.h"
#include "hydra/util.h"

#include <pxr/base/tf/getenv.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/hd/dirtyBitsTranslator.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/sceneIndexPrimView.h>
#include <pxr/imaging/hd/tokens.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

TF_DEFINE_PUBLIC_TOKENS(HdCyclesPrimTypeTokens, HD_CYCLES_PRIM_TYPE_TOKENS);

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
  /* Only the moved prim types: lights and geometry are still Hydra 1.0 prims. */
  const unsigned flags = GetSceneIndexObserverFlags() & OBSERVE_MATERIALS;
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

const TfToken &HdCyclesRetypeSceneIndex::Retype(const TfToken &primType) const
{
  if ((_flags & OBSERVE_MATERIALS) && primType == HdPrimTypeTokens->material) {
    return HdCyclesPrimTypeTokens->material;
  }
  return primType;
}

HdSceneIndexPrim HdCyclesRetypeSceneIndex::GetPrim(const SdfPath &primPath) const
{
  HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(primPath);
  prim.primType = Retype(prim.primType);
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
    entry.primType = Retype(entry.primType);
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
  /* As the render index does with its sprims. */
  for (auto &[path, material] : _materials) {
    material.prim->Finalize(_session);
  }
}

void HdCyclesSceneIndexObserver::Record(const Event::Kind kind,
                                        const SdfPath &path,
                                        const HdDataSourceLocatorSet &locators)
{
  _events.push_back({kind, path, locators});
}

void HdCyclesSceneIndexObserver::PrimsAdded(const HdSceneIndexBase & /*sender*/,
                                            const AddedPrimEntries &entries)
{
  const std::lock_guard<std::mutex> lock(_mutex);
  for (const AddedPrimEntry &entry : entries) {
    if (entry.primType == HdCyclesPrimTypeTokens->material) {
      _owned.insert(entry.primPath);
      Record(Event::ADDED, entry.primPath);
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

  /* What HdSceneIndexAdapterSceneDelegate and the render index do with these notices. */
  for (const Event &event : events) {
    switch (event.kind) {
      case Event::ADDED: {
        Material &material = _materials[event.path];
        if (material.prim) {
          /* Added again: a resync of the whole prim. */
          material.dirtyBits = HdMaterial::AllDirty;
        }
        else {
          material.prim = std::make_unique<HdCyclesMaterial>(event.path);
          material.dirtyBits = material.prim->GetInitialDirtyBitsMask();
        }
        break;
      }
      case Event::REMOVED: {
        auto it = _materials.lower_bound(event.path);
        while (it != _materials.end() && it->first.HasPrefix(event.path)) {
          it->second.prim->Finalize(_session);
          it = _materials.erase(it);
        }
        break;
      }
      case Event::DIRTIED: {
        const auto it = _materials.find(event.path);
        if (it != _materials.end()) {
          it->second.dirtyBits |= HdDirtyBitsTranslator::SprimLocatorSetToDirtyBits(
              HdPrimTypeTokens->material, event.locators);
        }
        break;
      }
    }
  }

  /* Materials read their prim without a scene delegate (GetPrim). A sync that found the scene
   * locked keeps its dirty bits, like the render index does, and syncs again next time.
   * shortcut: visits every material each sync; keep a dirty list if scenes with very many
   * materials show this in the sync time. */
  if (!_sceneIndex) {
    return;
  }
  const ScopedSceneIndex scope(get_pointer(_sceneIndex));
  for (auto &[path, material] : _materials) {
    if (material.dirtyBits != HdMaterial::Clean) {
      material.prim->Sync(nullptr, _session, &material.dirtyBits);
    }
  }
}

HdCyclesMaterial *HdCyclesSceneIndexObserver::FindMaterial(const SdfPath &id) const
{
  const auto it = _materials.find(id);
  return it != _materials.end() ? it->second.prim.get() : nullptr;
}

SdfPathVector HdCyclesSceneIndexObserver::GetMaterialPaths() const
{
  SdfPathVector paths;
  paths.reserve(_materials.size());
  for (const auto &[path, material] : _materials) {
    paths.push_back(path);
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

HDCYCLES_NAMESPACE_CLOSE_SCOPE
