/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/bake.h"
#include "hydra/config.h"
#include "hydra/session.h"

#include <pxr/imaging/hd/renderDelegate.h>

#include <array>
#include <string>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* What the authored render settings ask for, as plain values. The same settings give the same
 * values, in whatever order they were set, and the initial values here are what a setting nobody
 * authored stands for.
 *
 * The resolve functions read only their argument: no scene, session, device or lock, on any
 * thread. HdCyclesDelegate applies the result. */
struct ResolvedSettings {
  /* The authored settings, with Karma's for the Cycles settings nobody authored. */
  PXR_NS::HdRenderSettingsMap values;

  HdCyclesSession::DicingSettings dicing;
  HdCyclesSession::CullSettings culling;

  BakeSettings bake;
  int bakeMargin = 16;
  /* HdCyclesSession::bakeNormalSpace and bakeNormalSwizzle. */
  int bakeNormalSpace = 2;
  std::array<int, 3> bakeNormalSwizzle = {0, 1, 2};

  std::string materialOverride;
  HdCyclesSession::FakeCausticsSettings fakeCaustics;
  OutlineSettings outlines;
};

/* The settings with a Cycles value for each of Karma's (GetKarmaFallbacks). An authored Cycles
 * setting wins. */
PXR_NS::HdRenderSettingsMap ResolveKarmaSettings(const PXR_NS::HdRenderSettingsMap &authored);

ResolvedSettings ResolveRenderSettings(const PXR_NS::HdRenderSettingsMap &authored);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
