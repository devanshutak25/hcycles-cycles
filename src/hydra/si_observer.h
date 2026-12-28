/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/geometry.h"

#include <pxr/base/tf/staticTokens.h>
#include <pxr/imaging/hd/bprim.h>
#include <pxr/imaging/hd/rprim.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>
#include <pxr/imaging/hd/instancer.h>
#include <pxr/imaging/hd/sceneIndexObserver.h>
#include <pxr/imaging/hd/sprim.h>
#include <pxr/imaging/hd/types.h>
#include <pxr/usd/sdf/path.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE
class HdRenderIndex;
PXR_NAMESPACE_CLOSE_SCOPE

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesDelegate;
class HdCyclesField;
class HdCyclesInstancer;
class HdCyclesMaterial;
class HdCyclesSession;

/* Hydra 2.0 prim management (ROADMAP 44), on by default. The environment variable
 * HD_CYCLES_SCENE_INDEX_OBSERVER picks what it manages: a comma separated list of `materials`,
 * `lights`, `geometry`, `instancers` (which turns on lights and geometry too), or `1` for all of
 * them (the default when unset); `0` keeps every prim a Hydra 1.0 prim synced by the render
 * index.
 *
 * The prim types it moves are renamed at the end of the Cycles scene index chain
 * (HdCyclesRetypeSceneIndex), so the render index no longer inserts them, and the scene index
 * observer of the render delegate creates and syncs them instead, from HdCyclesDelegate::Update()
 * at the start of each sync. Every scene index before the rename sees the real prim types.
 * Done: materials; lights with the volume fields (`lights`); meshes, curves, points and volumes
 * (`geometry`), which keep a handle rprim in the render index (HdCyclesHandleRprim) instead of
 * a new type; instancers, and with them instanced lights (`instancers`, ROADMAP 44 option B):
 * the observer passes instancer edits on to the prims they instance, as the change tracker does
 * for Hydra 1.0 instancers. Without `instancers`, instancers and instanced lights stay Hydra 1.0
 * prims. Cameras, render buffers and render settings stay Hydra 1.0 prims: the render pass state
 * and AOV bindings of USD 26.05 need them. */
enum SceneIndexObserverFlags : unsigned {
  OBSERVE_MATERIALS = 1 << 0,
  OBSERVE_LIGHTS = 1 << 1,
  OBSERVE_GEOMETRY = 1 << 2,
  /* Always with OBSERVE_LIGHTS and OBSERVE_GEOMETRY: the observer owns every prim an instancer
   * instances. */
  OBSERVE_INSTANCERS = 1 << 3,
};

/* The flags of HD_CYCLES_SCENE_INDEX_OBSERVER, read once per process. */
unsigned GetSceneIndexObserverFlags();

// clang-format off
#define HD_CYCLES_PRIM_TYPE_TOKENS \
    ((instancer, "cycles:instancer")) \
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
 * lights keep their type unless the observer owns instancers, and geometry always does
 * (HdCyclesHandleRprim). */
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
  HdCyclesSceneIndexObserver(HdCyclesDelegate *delegate,
                             HdCyclesSession *session,
                             const PXR_NS::HdSceneIndexBaseRefPtr &sceneIndex);
  ~HdCyclesSceneIndexObserver() override;

  /* Creates, syncs and removes the prims as recorded since the last call; geometry is created
   * and removed here, synced by SyncGeometry(), materials are synced by SyncMaterials().
   * Returns whether prims were added or removed. */
  bool Process();

  /* Syncs the materials Process() left dirty, once per sync: after the render index synced its
   * bprims and sprims, before any geometry binds them, like the render index syncs materials
   * after render settings and lights (a world material knows its dome light, the material
   * override skips it, primvar AOVs are known). Called by HdCyclesDelegate::Update() when the
   * render index has none of these to sync, else by the first geometry sync
   * (HdCyclesGeometry::Sync, on any rprim sync thread; the others wait), else by
   * HdCyclesDelegate::CommitResources. */
  void SyncMaterials();

  /* Syncs the geometry in parallel, after the render index synced its prims
   * (HdCyclesDelegate::CommitResources, or Update() when it has none to sync), like the render
   * index syncs rprims after sprims. Only geometry whose handle rprim synced once: the render
   * index syncs only rprims of the drawn render tags. */
  void SyncGeometry();

  /* From HdCyclesHandleRprim::Sync, on any thread: the handle of `id` synced, with its scene
   * delegate, its primId and the dirty bits notices do not give (instancer edits). */
  void HandleSynced(const PXR_NS::SdfPath &id,
                    PXR_NS::HdSceneDelegate *sceneDelegate,
                    int32_t primId,
                    PXR_NS::HdDirtyBits dirtyBits);

  /* Syncs these prims again in the next Process() (HdCyclesDelegate::SendResync). */
  void Dirty(const DirtiedPrimEntries &entries);

  /* Only between Process() calls (rprim sync, CommitResources). */
  HdCyclesMaterial *FindMaterial(const PXR_NS::SdfPath &id) const;
  HdCyclesField *FindField(const PXR_NS::SdfPath &id) const;
  HdCyclesInstancer *FindInstancer(const PXR_NS::SdfPath &id) const;
  /* The terminal scene index, which the observer's instancers read. */
  const PXR_NS::HdSceneIndexBase *GetSceneIndex() const
  {
    return get_pointer(_sceneIndex);
  }
  bool Owns(const PXR_NS::SdfPath &id) const;
  /* The owned prims of the Hydra prim type `primType` (material, domeLight, ...), not geometry. */
  PXR_NS::SdfPathVector GetPaths(const PXR_NS::TfToken &primType) const;
  /* The owned geometry `id`, null if not owned. */
  HdCyclesRenderTagVisibility *FindGeometry(const PXR_NS::SdfPath &id) const;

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
    /* ADDED: the Hydra prim type, empty if the observer no longer owns the prim. */
    PXR_NS::TfToken primType;
    /* DIRTIED: bits to add to those of the locators (geometry subsets: DirtyTopology). */
    PXR_NS::HdDirtyBits bits = 0;
  };
  /* Synced in this order, like the render index syncs bprims, then lights, then materials, then
   * rprims: a world material knows its dome light on its first sync, volumes find their fields
   * synced, geometry its materials. Instancers first, as a Hydra 1.0 prim syncs its instancer
   * before itself. */
  enum Phase { INSTANCERS, FIELDS, LIGHTS, MATERIALS, GEOMETRY, NUM_PHASES };
  struct Prim {
    PXR_NS::TfToken primType;
    /* Lights and materials, or fields, or geometry, or an instancer. */
    std::unique_ptr<PXR_NS::HdSprim> sprim;
    std::unique_ptr<PXR_NS::HdBprim> bprim;
    std::unique_ptr<PXR_NS::HdRprim> rprim;
    std::unique_ptr<PXR_NS::HdInstancer> instancer;
    PXR_NS::HdDirtyBits dirtyBits = 0;
    /* Geometry: the scene delegate of its handle rprim, null until the handle synced. */
    PXR_NS::HdSceneDelegate *sceneDelegate = nullptr;
    /* With `instancers`: the instancer of this prim (instancedBy), empty if not instanced. */
    PXR_NS::SdfPath instancerId;
  };
  struct HandleSync {
    PXR_NS::SdfPath path;
    PXR_NS::HdSceneDelegate *sceneDelegate;
    int32_t primId;
    PXR_NS::HdDirtyBits dirtyBits;
  };

  /* Removes the prims of `phase` that are synced or gone from _dirty. */
  void ForgetClean(int phase);

  void Record(Event::Kind kind,
              const PXR_NS::SdfPath &path,
              const PXR_NS::HdDataSourceLocatorSet &locators = {},
              const PXR_NS::TfToken &primType = {},
              PXR_NS::HdDirtyBits bits = 0);

  HdCyclesDelegate *_delegate;
  HdCyclesSession *_session;
  PXR_NS::HdSceneIndexBasePtr _sceneIndex;

  /* Recorded by the notices, in their order. */
  std::mutex _mutex;
  std::vector<Event> _events;
  /* Paths of the owned prims as the notices left them, to filter the notices. */
  std::set<PXR_NS::SdfPath> _owned;
  /* Geometry subsets of owned geometry: their notices dirty the topology of their parent. */
  std::set<PXR_NS::SdfPath> _subsets;
  /* From HandleSynced(). */
  std::vector<HandleSync> _handleSyncs;

  /* Render thread only, by phase. Sorted: removing a prim removes its descendants too. */
  std::map<PXR_NS::SdfPath, Prim> _prims[NUM_PHASES];
  int _lastWorkLightMode = -1;
  /* Prims that may need a sync, by phase. Process() syncs those before materials, SyncMaterials()
   * the materials, SyncGeometry() the geometry. */
  std::set<PXR_NS::SdfPath> _dirty[NUM_PHASES];
  /* With `instancers`: the owned prims of each instancer path (Prim::instancerId), which its
   * edits dirty, like the instancer dependencies of the change tracker. */
  std::map<PXR_NS::SdfPath, std::set<PXR_NS::SdfPath>> _dependents;
  /* Set by Process() when a material is dirty, cleared by SyncMaterials(), which the mutex makes
   * run once. */
  std::atomic<bool> _materialsPending = false;
  std::mutex _materialsMutex;
};

/* The render index rprim of a mesh, curves, points or volume prim that the scene index observer
 * owns (`geometry`, ROADMAP 44 M4). Houdini resolves the primId AOV to prim paths through the
 * rprims of the render index (viewport picking and selection), the render pass hides the
 * geometry of render tags it does not draw through them, and the render index tells which
 * render tags are drawn by syncing only their rprims. The handle keeps that working without
 * the geometry being a Hydra 1.0 prim: its sync only passes its primId and scene delegate to the
 * observer, and the instancer edits that the change tracker propagates to it. */
class HdCyclesHandleRprim final : public PXR_NS::HdRprim, public HdCyclesRenderTagVisibility {
 public:
  HdCyclesHandleRprim(const PXR_NS::SdfPath &id, HdCyclesDelegate *delegate);

  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            PXR_NS::HdRenderParam *renderParam,
            PXR_NS::HdDirtyBits *dirtyBits,
            const PXR_NS::TfToken &reprToken) override;
  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;
  const PXR_NS::TfTokenVector &GetBuiltinPrimvarNames() const override;

  /* Of the observer's geometry. */
  void SetRenderTagVisible(CCL_NS::Scene *scene, bool visible) override;

 protected:
  PXR_NS::HdDirtyBits _PropagateDirtyBits(PXR_NS::HdDirtyBits bits) const override;
  void _InitRepr(const PXR_NS::TfToken &reprToken, PXR_NS::HdDirtyBits *dirtyBits) override;

 private:
  HdCyclesDelegate *_delegate;
  /* Whether the observer has this handle's scene delegate and primId. */
  bool _reported = false;
  int32_t _reportedPrimId = -1;
};

/* The Cycles material `id`, from the scene index observer when it owns materials, else the
 * render index's material sprim. */
HdCyclesMaterial *FindMaterial(PXR_NS::HdRenderIndex &renderIndex, const PXR_NS::SdfPath &id);

/* The material bound to a prim (or geometry subset) for #HdCyclesDelegate::GetMaterialBindingPurpose
 * ("full"), else its all-purpose binding, as USD resolves purposes. Empty without a binding. */
PXR_NS::SdfPath GetMaterialBindingPath(const PXR_NS::HdContainerDataSourceHandle &primDs);

/* The volume field `id` (openvdbAsset or houdiniFieldAsset), from the scene index observer when
 * it owns lights and fields, else the render index's bprim. */
HdCyclesField *FindField(const PXR_NS::HdRenderIndex &renderIndex, const PXR_NS::SdfPath &id);

/* HdInstancer::_SyncInstancerAndParents for a prim that uses the instancer `id`, unless the
 * scene index observer owns instancers (it syncs them in Process()). */
void SyncInstancer(PXR_NS::HdRenderIndex &renderIndex, const PXR_NS::SdfPath &id);

/* The Cycles instancer `id`, from the scene index observer when it owns instancers, else the
 * render index's. Without a render index (a light the observer syncs): from the observer whose
 * Process() runs on this thread. */
HdCyclesInstancer *FindInstancer(const PXR_NS::HdRenderIndex *renderIndex,
                                 const PXR_NS::SdfPath &id);

/* HdCyclesSceneIndexObserver::SyncMaterials() when the render delegate has an observer. */
void SyncObserverMaterials(PXR_NS::HdRenderIndex &renderIndex);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
