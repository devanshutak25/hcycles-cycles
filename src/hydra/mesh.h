/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/geometry.h"
#include "util/types_normal.h"

#include <pxr/imaging/hd/mesh.h>
#include <pxr/imaging/hd/meshUtil.h>

#include <memory>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesMesh final : public HdCyclesGeometry<PXR_NS::HdMesh, CCL_NS::Mesh> {
 public:
  HdCyclesMesh(const PXR_NS::SdfPath &rprimId);
  ~HdCyclesMesh() override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

  void Finalize(PXR_NS::HdRenderParam *renderParam) override;

 private:
  PXR_NS::HdDirtyBits _PropagateDirtyBits(PXR_NS::HdDirtyBits bits) const override;

  void Populate(PXR_NS::HdSceneDelegate *sceneDelegate,
                PXR_NS::HdDirtyBits dirtyBits,
                bool &rebuild) override;
  bool Stage(PXR_NS::HdSceneDelegate *sceneDelegate, PXR_NS::HdDirtyBits dirtyBits) override;

  void PopulatePoints(PXR_NS::HdSceneDelegate *sceneDelegate);
  void PopulateNormals(PXR_NS::HdSceneDelegate *sceneDelegate);

  void PopulatePrimvars(PXR_NS::HdSceneDelegate *sceneDelegate);

  void PopulateTopology(PXR_NS::HdSceneDelegate *sceneDelegate);
  // Blender's Adaptive Subdivision setting of the object
  bool IsAdaptiveSubdivision(PXR_NS::HdSceneDelegate *sceneDelegate) const;

  PXR_NS::HdMeshUtil _util;
  bool _adaptiveSubdivision = false;
  // Simplify lowered the refine level: Simplify changes need a new topology
  bool _simplified = false;
  bool _flatShading = false;
  PXR_NS::HdMeshTopology _topology;
  PXR_NS::VtIntArray _primitiveParams;
  // The triangles of the topology (not subdivided), kept for Stage: the mesh's own copy belongs
  // to the scene. Empty in batch renders and with HD_CYCLES_NARROW_SYNC_LOCK=0.
  PXR_NS::VtVec3iArray _triangles;
  // Points and normals of a points edit, staged without the scene lock (Stage)
  struct Staged {
    bool valid = false;
    PXR_NS::VtVec3fArray points;
    std::vector<PXR_NS::VtVec3fArray> motionPoints;
    bool smooth = true;
    // Normals turned towards the winding, per vertex or per corner, null for none
    bool cornerNormals = false;
    std::unique_ptr<CCL_NS::packed_normal[]> normals;
    size_t numNormals = 0;
  };
  Staged _staged;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
