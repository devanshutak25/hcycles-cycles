/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace HdCycles {

/* Requests can come from parallel prim syncs. The delegate serializes dispatches, but sending
 * notices can itself queue work. Never hold the queue lock across Hydra or render buffer calls.
 * A deferred prim is opaque here (path and sprim type in the delegate). */
template<typename DeferredPrim> class ResyncQueue {
 public:
  struct Batch {
    bool materials = false;
    bool rprims = false;
    std::set<std::string> materialIds;
    std::vector<DeferredPrim> deferred;
    std::set<std::string> rebinds;

    bool NeedsReset() const
    {
      return materials || rprims || !materialIds.empty() || !rebinds.empty();
    }

    bool Empty() const
    {
      return !NeedsReset() && deferred.empty();
    }
  };

  /* The first sync already visits materials and geometry after settings and cameras. */
  void Enable()
  {
    _enabled = true;
  }

  void SetSceneIndexFound(const bool found)
  {
    _sceneIndexFound = found;
  }

  bool CanDefer() const
  {
    return _enabled && _sceneIndexFound;
  }

  /* True asks the session to clear convergence after releasing the queue lock. */
  bool Request(const bool materials, const bool rprims)
  {
    if (!_enabled) {
      return false;
    }
    const std::lock_guard lock(_mutex);
    _queued.materials |= materials;
    /* Materials and cameras precede geometry. If every rprim is already due to sync, a
     * request for its attributes would just read everything again and reset twice. */
    _queued.rprims |= rprims && !_syncingRprims;
    return true;
  }

  bool RequestMaterial(const std::string &id)
  {
    if (!_enabled || id.empty()) {
      return false;
    }
    const std::lock_guard lock(_mutex);
    _queued.materialIds.insert(id);
    return true;
  }

  void RequestRebind(const std::string &id)
  {
    const std::lock_guard lock(_mutex);
    _queued.rebinds.insert(id);
  }

  bool Defer(DeferredPrim prim)
  {
    const std::lock_guard lock(_mutex);
    _queued.deferred.push_back(std::move(prim));
    return _queued.deferred.size() == 1;
  }

  /* Expand a light request into deferred prims before looking up the scene index. */
  void RequestLights()
  {
    _lights = true;
  }

  bool TakeLights()
  {
    return _lights.exchange(false);
  }

  bool LightsQueued() const
  {
    return _lights;
  }

  /* Only dispatch once the scene index is available. Later requests stay in the next batch.
   * A deferred-only batch keeps the render unconverged until Update, but the prim edit itself
   * causes its reset. Multiple dispatches before Update share a single reset. */
  Batch TakeBatch()
  {
    const std::lock_guard lock(_mutex);
    /* Publish before releasing the queue: convergence must not slip between taking a batch
     * and sending the notices. SyncAll will consume it even if some notices fail. */
    _syncingMaterials |= _queued.materials;
    _syncingRprims |= _queued.rprims;
    _pending |= !_queued.Empty();
    _reset |= _queued.NeedsReset();
    return std::exchange(_queued, {});
  }

  /* The standalone file reader has no render pass. It retries lights directly, leaving every
   * other request alone, and needs no render reset or convergence tracking. */
  std::vector<DeferredPrim> TakeDeferredForFileReader()
  {
    const std::lock_guard lock(_mutex);
    return std::exchange(_queued.deferred, {});
  }

  bool IsPending() const
  {
    const std::lock_guard lock(_mutex);
    return _lights || !_queued.Empty() || _pending;
  }

  /* Called by Update at the start of SyncAll. True if this sync needs a render reset. */
  bool BeginSync()
  {
    const std::lock_guard lock(_mutex);
    _pending = false;
    return std::exchange(_reset, false);
  }

  bool SyncingMaterials() const
  {
    const std::lock_guard lock(_mutex);
    return _syncingMaterials;
  }

  void EndSync()
  {
    const std::lock_guard lock(_mutex);
    _syncingRprims = false;
    _syncingMaterials = false;
  }

 private:
  std::atomic<bool> _enabled = false;
  std::atomic<bool> _sceneIndexFound = false;
  std::atomic<bool> _lights = false;
  mutable std::mutex _mutex;
  Batch _queued;
  bool _pending = false;
  bool _reset = false;
  bool _syncingRprims = false;
  bool _syncingMaterials = false;
};

}  // namespace HdCycles
