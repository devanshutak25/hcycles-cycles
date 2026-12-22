/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/base/tf/token.h>
#include <pxr/usd/sdf/path.h>

#include <functional>
#include <map>
#include <set>
#include <unordered_map>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* The prims that sync again when a material they are bound to comes, or gains or loses its Cycles
 * network. Hydra does not always sync them: it knows the binding, not whether the prim found the
 * material. Compares what each prim took from a material with what the material offers now:
 *
 *   The prim took     | synced with a network | synced without one | removed
 *   MATERIAL_MISSING  | wake                  | wake               | -
 *   MATERIAL_SKIPPED  | wake                  | -                  | -
 *   MATERIAL_USED     | -                     | wake               | -
 *
 * Nobody wakes when a material is removed: the session gives its users another shader then
 * (HdCyclesSession::ReleaseWorldShader and FlushDeletedNodes, which records the geometry here).
 *
 * Invariants:
 * - A wake forgets what the prim took from that material, its next sync records it again. So a
 *   prim wakes once per change, however often the material syncs before the prim does.
 * - Every sync that reads the bindings of a prim calls Remove() first, then Set() for each
 *   material, and Finalize() calls Remove(): no wake for a prim that is gone or bound elsewhere.
 * - Geometry records only MATERIAL_MISSING: one with its material costs no entry.
 * - A material is offered from its first sync until its Finalize(), which are also the moments
 *   when prims can and can no longer find its shader. Else a prim would wake in every sync.
 *
 * Only for prims that need the Cycles shader. Those that read the data of a material (the lens of
 * a camera) are in HdCyclesResyncSceneIndex, the worlds of dome lights in HdCyclesSession.
 *
 * Threads: no lock of its own, all calls with the scene locked (Scene::mutex). Prims sync on any
 * thread, one at a time under that lock. A sync that is deferred because the scene is locked
 * returns before it calls anything here and keeps its record. The wake function runs inside the
 * call: it may only queue the prim (with a leaf lock) and must not call back. */
class HdCyclesMaterialUsers {
 public:
  /* What the last sync of a prim took from a material. */
  enum Use {
    MATERIAL_MISSING, /* Nothing, there was no shader. */
    MATERIAL_SKIPPED, /* Nothing, it has no Cycles network. */
    MATERIAL_USED,    /* Its Cycles network. A dome light also before the shader exists, which
                       * HdCyclesSession::UpdateScene() finds. */
  };
  /* Asks for a sync of a prim, with its sprim type (empty for geometry). */
  using Wake = std::function<void(const PXR_NS::SdfPath &user, const PXR_NS::TfToken &sprimType)>;

  explicit HdCyclesMaterialUsers(Wake wake);

  /* Wakes the user at once when the material is missing for it and offered: it came back before
   * the deletion of its old shader was flushed (an undo while the commit was deferred). */
  void Set(const PXR_NS::SdfPath &user,
           const PXR_NS::TfToken &sprimType,
           const PXR_NS::SdfPath &material,
           Use use);
  /* Forgets the user. */
  void Remove(const PXR_NS::SdfPath &user);

  /* After each sync of a material, once its shader can be found. */
  void MaterialSynced(const PXR_NS::SdfPath &material, bool hasCyclesNetwork);
  void MaterialRemoved(const PXR_NS::SdfPath &material);

 private:
  struct Record {
    PXR_NS::TfToken sprimType;
    Use use;
  };
  template<typename T>
  using PathMap = std::unordered_map<PXR_NS::SdfPath, T, PXR_NS::SdfPath::Hash>;

  Wake _wake;
  /* By material, then by user: sorted, so that they wake in the same order in every run. */
  PathMap<std::map<PXR_NS::SdfPath, Record>> _users;
  /* The materials of each user in _users. */
  PathMap<std::set<PXR_NS::SdfPath>> _materials;
  /* The materials that exist, and whether they have a Cycles network. */
  PathMap<bool> _offered;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
