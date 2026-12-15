/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/geometry.h"
#include "scene/image.h"

#include <pxr/imaging/hd/volume.h>

#include <array>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesVolume final : public HdCyclesGeometry<PXR_NS::HdVolume, CCL_NS::Volume> {
 public:
  HdCyclesVolume(const PXR_NS::SdfPath &rprimId);
  ~HdCyclesVolume() override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

 private:
  void Populate(PXR_NS::HdSceneDelegate *sceneDelegate,
                PXR_NS::HdDirtyBits dirtyBits,
                bool &rebuild) override;

  /* Merges the velocity of native volumes, three scalar fields, into one grid. */
  void MergeVelocity(CCL_NS::Scene *scene);

  // Clipping, precision and Simplify resolution the field images were loaded with
  float _clipping = 0.001f;
  int _precision = 16;
  float _resolution = 1.0f;

  /* The last merged velocity and the x, y and z images it is from: while these are the same, it is
   * not merged again, for which their grids would have to be loaded again. */
  std::array<CCL_NS::ImageHandle, 3> _velocityComponents;
  CCL_NS::ImageHandle _mergedVelocity;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
