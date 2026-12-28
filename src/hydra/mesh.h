/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/geometry.h"
#include "hydra/triangulate.h"

#include <pxr/imaging/hd/mesh.h>
#include <pxr/imaging/hd/meshUtil.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesMesh final : public HdCyclesGeometry<PXR_NS::HdMesh, CCL_NS::Mesh> {
 public:
  HdCyclesMesh(const PXR_NS::SdfPath &rprimId);
  ~HdCyclesMesh() override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

  void Finalize(PXR_NS::HdRenderParam *renderParam) override;

  static bool RediceEnabled();
  static void RediceForCamera(CCL_NS::Scene *scene);

 private:
  PXR_NS::HdDirtyBits _PropagateDirtyBits(PXR_NS::HdDirtyBits bits) const override;

  void Populate(PXR_NS::HdSceneDelegate *sceneDelegate,
                PXR_NS::HdDirtyBits dirtyBits,
                bool &rebuild) override;

  void PopulateSubsets(PXR_NS::HdSceneDelegate *sceneDelegate,
                       PXR_NS::HdDirtyBits dirtyBits) override;

  void PopulatePoints(PXR_NS::HdSceneDelegate *sceneDelegate, const PXR_NS::VtValue &points);
  void PopulateNormals(PXR_NS::HdSceneDelegate *sceneDelegate);

  void PopulatePrimvars(PXR_NS::HdSceneDelegate *sceneDelegate);

  void PopulateTopology(PXR_NS::HdSceneDelegate *sceneDelegate, const PXR_NS::VtValue &points);
  /* The faces the triangles of HdMeshUtil are wrong for, with these positions. */
  std::vector<CCL_NS::ConcavePolygon> FindConcavePolygons(const PXR_NS::VtValue &points) const;
  // Blender's Adaptive Subdivision setting of the object
  bool IsAdaptiveSubdivision(PXR_NS::HdSceneDelegate *sceneDelegate) const;

  PXR_NS::HdMeshUtil _util;
  bool _adaptiveSubdivision = false;
  // Simplify lowered the refine level: Simplify changes need a new topology
  bool _simplified = false;
  /* The mesh has Generated coordinates over its bounds, not Cycles' own (the positions). */
  bool _generatedBounds = false;
  bool _flatShading = false;
  /* The faces did not fit the points: the mesh is empty until new points or a new topology. */
  bool _invalidTopology = false;
  /* Karma's Cusp Angle, for meshes without normals. */
  float _cuspAngle = 60.0f;
  PXR_NS::HdMeshTopology _topology;
  /* Face subsets of the mesh, and the index of the used shader of each. */
  PXR_NS::HdGeomSubsets _geomSubsets;
  std::vector<int> _subsetShaders;
  PXR_NS::VtIntArray _primitiveParams;
  /* Their triangles replace those of _util everywhere. */
  std::vector<CCL_NS::ConcavePolygon> _concavePolygons;
  /* The triangle corners of each vertex, for cusped normals. Empty until a topology needs them. */
  std::vector<int> _vertexCornersStart;
  std::vector<int> _vertexCorners;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
