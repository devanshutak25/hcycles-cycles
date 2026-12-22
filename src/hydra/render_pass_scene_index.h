/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/imaging/hd/collectionExpressionEvaluator.h>
#include <pxr/imaging/hd/filteringSceneIndex.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

TF_DECLARE_WEAK_AND_REF_PTRS(HdCyclesRenderPassSceneIndex);

/* Collections of the active UsdRenderPass (husk --pass, the scene globals' activeRenderPassPrim).
 * Geometry and lights not in renderVisibility become invisible, geometry not in cameraVisibility
 * gets cycles:object:visible_camera off, and geometry in matte cycles:object:use_holdout on.
 * The prune collection is HdsiRenderPassPruneSceneIndex's. */
class HdCyclesRenderPassSceneIndex final : public HdSingleInputFilteringSceneIndexBase {
 public:
  static HdCyclesRenderPassSceneIndexRefPtr New(const HdSceneIndexBaseRefPtr &inputSceneIndex);

  HdSceneIndexPrim GetPrim(const SdfPath &primPath) const override;
  SdfPathVector GetChildPrimPaths(const SdfPath &primPath) const override;

 protected:
  HdCyclesRenderPassSceneIndex(const HdSceneIndexBaseRefPtr &inputSceneIndex);

  void _PrimsAdded(const HdSceneIndexBase &sender,
                   const HdSceneIndexObserver::AddedPrimEntries &entries) override;
  void _PrimsRemoved(const HdSceneIndexBase &sender,
                     const HdSceneIndexObserver::RemovedPrimEntries &entries) override;
  void _PrimsDirtied(const HdSceneIndexBase &sender,
                     const HdSceneIndexObserver::DirtiedPrimEntries &entries) override;

 private:
  struct Collection {
    std::optional<SdfPathExpression> expression; /* Unset: the pass has no such collection. */
    std::optional<HdCollectionExpressionEvaluator> evaluator;
  };
  struct Collections {
    Collection renderVisibility;
    Collection cameraVisibility;
    Collection matte;
    /* Any of them needs evaluation. */
    bool Evaluate() const
    {
      return renderVisibility.evaluator || cameraVisibility.evaluator || matte.evaluator;
    }
  };

  /* Reads the active pass and its collections again, and dirties all geometry and lights when
   * they changed. */
  void UpdatePass();

  /* Collection membership bits of a prim, evaluated once per path until the scene or the pass
   * changes (GetPrim is called many times per prim and sync, from several threads). */
  uint8_t GetMembership(const SdfPath &primPath) const;
  void ClearMembership();
  mutable std::shared_mutex _membershipMutex;
  mutable std::unordered_map<SdfPath, uint8_t, SdfPath::Hash> _membership;
  /* Raised when _membership is cleared: results evaluated before that are not cached. */
  unsigned int _membershipVersion = 0;

  /* Houdini's viewport syncs (GetPrim) on another thread than its scene notices, which replace
   * the collections: guarded by _membershipMutex, but evaluated without it, as that asks the input
   * scene index. Only the notices write them, so these read them without the lock. */
  std::shared_ptr<const Collections> _collections = std::make_shared<Collections>();
  /* _collections->Evaluate(), without the lock: most scenes have no pass. */
  std::atomic<bool> _evaluate = false;
  /* Notices only. */
  SdfPath _passPath;
};

TF_DECLARE_WEAK_AND_REF_PTRS(HdCyclesTraceSetSceneIndex);

/* Karma's trace set collections "karma:traceset:<set>" on any prim, as Karma's
 * BRAY_HdCollectionTracesetSceneIndexPlugin: the geometry in them gets their sets as its
 * karma:object:custom_tracesets primvar, which replaces the prim's own, as in Karma. */
class HdCyclesTraceSetSceneIndex final : public HdSingleInputFilteringSceneIndexBase {
 public:
  static HdCyclesTraceSetSceneIndexRefPtr New(const HdSceneIndexBaseRefPtr &inputSceneIndex);

  HdSceneIndexPrim GetPrim(const SdfPath &primPath) const override;
  SdfPathVector GetChildPrimPaths(const SdfPath &primPath) const override;

 protected:
  HdCyclesTraceSetSceneIndex(const HdSceneIndexBaseRefPtr &inputSceneIndex);

  void _PrimsAdded(const HdSceneIndexBase &sender,
                   const HdSceneIndexObserver::AddedPrimEntries &entries) override;
  void _PrimsRemoved(const HdSceneIndexBase &sender,
                     const HdSceneIndexObserver::RemovedPrimEntries &entries) override;
  void _PrimsDirtied(const HdSceneIndexBase &sender,
                     const HdSceneIndexObserver::DirtiedPrimEntries &entries) override;

 private:
  struct Collection {
    SdfPath primPath;
    std::string set;
    HdCollectionExpressionEvaluator evaluator;
  };

  /* Reads the trace set collections of a prim again, false if it has and had none. */
  bool UpdateCollections(const SdfPath &primPath);
  /* Dirties the trace sets of all geometry. */
  void DirtyGeometry();

  /* Trace sets of a prim from collections, cached per path like the render pass membership. */
  VtStringArray GetSets(const SdfPath &primPath) const;
  /* Clears that cache, and gives GetSets() the collections when they changed. */
  void ClearSets(bool changed);
  mutable std::shared_mutex _setsMutex;
  mutable std::unordered_map<SdfPath, VtStringArray, SdfPath::Hash> _sets;
  unsigned int _setsVersion = 0;
  /* Copy of _collections for GetSets(), guarded by _setsMutex but evaluated without it, like the
   * collections of the render pass, and whether it has any. */
  std::shared_ptr<const std::vector<Collection>> _evaluated;
  std::atomic<bool> _evaluate = false;

  /* Notices only. */
  std::vector<Collection> _collections;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
