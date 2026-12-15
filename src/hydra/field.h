/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "scene/image.h"

#include <pxr/imaging/hd/field.h>

#include <map>
#include <string>
#include <tuple>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesField final : public PXR_NS::HdField {
 public:
  HdCyclesField(const PXR_NS::SdfPath &bprimId, const PXR_NS::TfToken &typeId);
  ~HdCyclesField() override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            PXR_NS::HdRenderParam *renderParam,
            PXR_NS::HdDirtyBits *dirtyBits) override;

  /* The field's image with Blender's volume Clipping and Precision (NanoVDB bits: 32 full, 16
   * half, 0 variable) of the volume reading it, loaded once per combination the volumes use.
   * Combinations no volume holds any more are released. Empty without a file. Called with the
   * scene locked. Resolution is Blender's Simplify Volume Resolution (1 for full resolution). */
  CCL_NS::ImageHandle GetImageHandle(CCL_NS::Scene *scene,
                                     float clipping,
                                     int precision,
                                     float resolution);

  /* An image frees its grid once it is converted for the device. ReloadGrid loads the grid of an
   * image from GetImageHandle again and returns true if it did, then FreeGrid frees it. Called
   * with the scene locked. */
  static bool ReloadGrid(const CCL_NS::ImageHandle &handle);
  static void FreeGrid(const CCL_NS::ImageHandle &handle);

 private:
  std::string _filename;
  std::string _gridName;
  int _fieldIndex = -1;
  std::map<std::tuple<float, int, float>, CCL_NS::ImageHandle> _handles;
  bool _houdiniField;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
