/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/base/gf/rect2i.h>
#include <pxr/imaging/hd/renderPass.h>
#include <pxr/usd/sdf/path.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesRenderPass final : public PXR_NS::HdRenderPass {
 public:
  HdCyclesRenderPass(PXR_NS::HdRenderIndex *index,
                     const PXR_NS::HdRprimCollection &collection,
                     HdCyclesSession *renderParam);
  ~HdCyclesRenderPass() override;

  bool IsConverged() const override;

 private:
  void _Execute(const PXR_NS::HdRenderPassStateSharedPtr &renderPassState,
                const PXR_NS::TfTokenVector &renderTags) override;

  void _MarkCollectionDirty() override;

  HdCyclesSession *_renderParam;
  unsigned int _lastSettingsVersion = 0;
  bool _errorReported = false;
  // Render tags drawn by the last execute, and the version of the prims' render tags then
  PXR_NS::TfTokenVector _lastRenderTags;
  unsigned int _lastRenderTagVersion = ~0u;
  // The last execute found another thread syncing or setting a setting (TryLockSync): what reads
  // the prims waits for the next one
  bool _syncRunning = false;
  // Whether the scene had a dome light then
  bool _hasDomeLight = false;
  // Selected to Active sources resolved last, and the scene state version then
  std::string _lastBakeSources;
  unsigned int _lastBakeSourcesVersion = ~0u;
  // Camera prim of the last execute with one, a camera cut resets the DLSS history
  PXR_NS::SdfPath _lastCameraId;
  // Whether the last execute's camera had the interactive motion pass (no motion blur)
  bool _lastInteractiveMotion = false;
  // Data window of the last reset: a new Render Region restarts the render
  PXR_NS::GfRect2i _lastDataWindow;
  // Restarts for the update tags alone while the session thread loads kernels (0 while it does not)
  int _kernelLoadResets = 0;
  // Click-to-focus: the last click's version, and the size of the box rendered first (0 for none)
  unsigned int _lastFocusVersion = 0;
  PXR_NS::GfVec2i _focusBox{0};
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
