/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/base/tf/staticTokens.h>
#include <pxr/imaging/hd/bprim.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>
#include <pxr/imaging/hd/sceneIndexObserver.h>
#include <pxr/imaging/hd/sprim.h>
#include <pxr/imaging/hd/types.h>
#include <pxr/usd/sdf/path.h>

#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE
class HdRenderIndex;
PXR_NAMESPACE_CLOSE_SCOPE

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesField;
class HdCyclesMaterial;
class HdCyclesSession;

/* Hydra 2.0 prim management (ROADMAP 44), opt-in with the environment variable
 * HD_CYCLES_SCENE_INDEX_OBSERVER: a comma separated list of `materials`, `lights`, `geometry`, or
 * `1` for all of them; unset or `0` keeps every prim a Hydra 1.0 prim synced by the render index.
 *
 * The prim types it moves are renamed at the end of the Cycles scene index chain
 * (HdCyclesRetypeSceneIndex), so the render index no longer inserts them, and the scene index
 * observer of the render delegate creates and syncs them instead, from HdCyclesDelegate::Update()
 * at the start of each sync. Every scene index before the rename sees the real prim types.
 * Done: materials; lights with the volume fields (`lights`). Instanced lights, cameras, render
 * buffers and render settings stay Hydra 1.0 prims: instanced lights read their instancer from
 * the render index, and the render pass state and AOV bindings of USD 26.05 need the others. */
enum SceneIndexObserverFlags : unsigned {
  OBSERVE_MATERIALS = 1 << 0,
  OBSERVE_LIGHTS = 1 << 1,
  OBSERVE_GEOMETRY = 1 << 2,
};

/* The flags of HD_CYCLES_SCENE_INDEX_OBSERVER, read once per process. */
unsigned GetSceneIndexObserverFlags();

// clang-format off
#define HD_CYCLES_PRIM_TYPE_TOKENS \
    ((material, "cycles:material")) \
    ((cylinderLight, "cycles:cylinderLight")) \
    ((diskLight, "cycles:diskLight")) \
    ((distantLight, "cycles:distantLight")) \
    ((domeLight, "cycles:domeLight")) \
    ((rectLight, "cycles:rectLight")) \
    ((sphereLight, "cycles:sphereLight")) \
    ((openvdbAsset, "cycles:openvdbAsset")) \
    ((houdiniFieldAsset, "cycles:houdiniFieldAsset"))
// clang-format on

/* The prim types of the prims the scene index observer owns. */
TF_DECLARE_PUBLIC_TOKENS(HdCyclesPrimTypeTokens, HD_CYCLES_PRIM_TYPE_TOKENS);

TF_DECLARE_WEAK_AND_REF_PTRS(HdCyclesRetypeSceneIndex);

/* Renames the prim types the scene index observer owns (material -> cycles:material). Instanced
 * lights keep their type. */
class HdCyclesRetypeSceneIndex final : public PXR_NS::HdSingleInputFilteringSceneIndexBase {
 public:
  /* The input itself when the observer owns no prim type. */
  static PXR_NS::HdSceneIndexBaseRefPtr New(const PXR_NS::HdSceneIndexBaseRefPtr &input);

  PXR_NS::HdSceneIndexPrim GetPrim(const PXR_NS::SdfPath &primPath) const override;
  PXR_NS::SdfPathVector GetChildPrimPaths(const PXR_NS::SdfPath &primPath) const override;

 protected:
  HdCyclesRetypeSceneIndex(const PXR_NS::HdSceneIndexBaseRefPtr &input, unsigned flags);

  void _PrimsAdded(const PXR_NS::HdSceneIndexBase &sender,
                   const PXR_NS::HdSceneIndexObserver::AddedPrimEntries &entries) override;
  void _PrimsRemoved(const PXR_NS::HdSceneIndexBase &sender,
                     const PXR_NS::HdSceneIndexObserver::RemovedPrimEntries &entries) override;
  void _PrimsDirtied(const PXR_NS::HdSceneIndexBase &sender,
                     const PXR_NS::HdSceneIndexObserver::DirtiedPrimEntries &entries) override;

 private:
  /* `dataSource`: of the prim, read from the input when null and needed. */
  const PXR_NS::TfToken &Retype(const PXR_NS::SdfPath &primPath,
                                const PXR_NS::TfToken &primType,
                                PXR_NS::HdContainerDataSourceHandle dataSource = nullptr) const;

  unsigned _flags;
};

/* Owns the prims of the renamed types. Notices only record what changed (they can arrive on
 * another thread while the render thread syncs); Process() applies them on the render thread. */
class HdCyclesSceneIndexObserver final : public PXR_NS::HdSceneIndexObserver {
 public:
  HdCyclesSceneIndexObserver(HdCyclesSession *session,
                             const PXR_NS::HdSceneIndexBaseRefPtr &sceneIndex);
  ~HdCyclesSceneIndexObserver() override;

  /* Creates, syncs and removes the prims as recorded since the last call. */
  void Process();

  /* Syncs these prims again in the next Process() (HdCyclesDelegate::SendResync). */
  void Dirty(const DirtiedPrimEntries &entries);

  /* Only between Process() calls (rprim sync, CommitResources). */
  HdCyclesMaterial *FindMaterial(const PXR_NS::SdfPath &id) const;
  HdCyclesField *FindField(const PXR_NS::SdfPath &id) const;
  bool Owns(const PXR_NS::SdfPath &id) const;
  /* The owned prims of the Hydra prim type `primType` (material, domeLight, ...). */
  PXR_NS::SdfPathVector GetPaths(const PXR_NS::TfToken &primType) const;

  void PrimsAdded(const PXR_NS::HdSceneIndexBase &sender,
                  const AddedPrimEntries &entries) override;
  void PrimsRemoved(const PXR_NS::HdSceneIndexBase &sender,
                    const RemovedPrimEntries &entries) override;
  void PrimsDirtied(const PXR_NS::HdSceneIndexBase &sender,
                    const DirtiedPrimEntries &entries) override;
  void PrimsRenamed(const PXR_NS::HdSceneIndexBase &sender,
                    const RenamedPrimEntries &entries) override;

 private:
  struct Event {
    enum Kind { ADDED, REMOVED, DIRTIED } kind;
    PXR_NS::SdfPath path;
    PXR_NS::HdDataSourceLocatorSet locators;
    /* ADDED: the Hydra prim type. */
    PXR_NS::TfToken primType;
  };
  /* Synced in this order, like the render index syncs bprims, then lights, then materials: a
   * world material knows its dome light on its first sync, volumes find their fields synced. */
  enum Phase { FIELDS, LIGHTS, MATERIALS, NUM_PHASES };
  struct Prim {
    PXR_NS::TfToken primType;
    /* Lights and materials, or fields. */
    std::unique_ptr<PXR_NS::HdSprim> sprim;
    std::unique_ptr<PXR_NS::HdBprim> bprim;
    PXR_NS::HdDirtyBits dirtyBits = 0;
  };

  void Record(Event::Kind kind,
              const PXR_NS::SdfPath &path,
              const PXR_NS::HdDataSourceLocatorSet &locators = {},
              const PXR_NS::TfToken &primType = {});

  HdCyclesSession *_session;
  PXR_NS::HdSceneIndexBasePtr _sceneIndex;

  /* Recorded by the notices, in their order. */
  std::mutex _mutex;
  std::vector<Event> _events;
  /* Paths of the owned prims as the notices left them, to filter the notices. */
  std::set<PXR_NS::SdfPath> _owned;

  /* Render thread only, by phase. Sorted: removing a prim removes its descendants too. */
  std::map<PXR_NS::SdfPath, Prim> _prims[NUM_PHASES];
};

/* The Cycles material `id`, from the scene index observer when it owns materials, else the
 * render index's material sprim. */
HdCyclesMaterial *FindMaterial(PXR_NS::HdRenderIndex &renderIndex, const PXR_NS::SdfPath &id);

/* The volume field `id` (openvdbAsset or houdiniFieldAsset), from the scene index observer when
 * it owns lights and fields, else the render index's bprim. */
HdCyclesField *FindField(const PXR_NS::HdRenderIndex &renderIndex, const PXR_NS::SdfPath &id);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
