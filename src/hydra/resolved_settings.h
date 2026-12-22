/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/bake.h"
#include "hydra/config.h"
#include "hydra/session.h"
#include "session/session.h"

#include <pxr/imaging/hd/renderDelegate.h>

#include <array>
#include <climits>
#include <optional>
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

  /* No value: one that cannot be converted, or none was ever set. The render keeps what it has. */
  std::optional<double> metersPerUnit;
  std::optional<PXR_NS::TfToken> upAxis;

  /* No value: one that cannot be converted, the render keeps what it has. */
  std::optional<int> samples = CCL_NS::SessionParams().samples;
  std::optional<double> timeLimit = CCL_NS::SessionParams().time_limit;
  /* The samples to render: cycles:sample_offset above 0, else the sample subset sockets. */
  struct SampleSubset {
    bool use = false;
    int offset = 0;
    int length = CCL_NS::SessionParams().sample_subset_length;
    bool operator==(const SampleSubset &other) const = default;
  };
  SampleSubset sampleSubset;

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

  /* HdCyclesSession::GetOverrideLighting modes, and Houdini's viewport Lighting buttons as one. */
  int overrideLighting = 0;
  int viewportLighting = 0;
  /* The light of the viewport's Dome Light Only: a studio HDRI, "file" or "white". */
  struct StudioLight {
    std::string light = "forest";
    std::string file;
    float strength = 1.0f;
    float rotation = 0.0f; /* Degrees. */
    float opacity = 0.0f;
    bool operator==(const StudioLight &other) const = default;
  };
  StudioLight studioLight;
  bool lightMix = false;
  /* As text: bad entries warn when it is parsed. */
  std::string lightMixWeights;
  /* No value: transparent without a dome light. */
  std::optional<bool> transparentBackground;

  bool depthOfFieldDisabled = false;
  bool instanceArrays = true;
  int instanceArrayMin = 1024;
  double framesPerSecond = 0.0;
  /* Karma's Render Curves As and Render Points As, empty when a Cycles Curve Shape counts. */
  PXR_NS::VtValue karmaCurveStyle;
  PXR_NS::VtValue karmaPointStyle;

  PXR_NS::VtValue dataWindow;
  /* Karma's image filters as text (ParseKarmaImageFilters). */
  std::string imageFilters;
  /* husk's products (ParseDelegateRenderProducts). */
  PXR_NS::VtValue renderProducts;
  bool deepExcludeHoldouts = false;

  bool temporalDenoise = false;
  PXR_NS::VtValue frame;
  /* HdCyclesSession::temporalDenoiseFrame and temporalDenoiseBetweenFrames. */
  int denoiseFrame = INT_MIN;
  bool denoiseBetweenFrames = false;
};

/* The settings with a Cycles value for each of Karma's (GetKarmaFallbacks). An authored Cycles
 * setting wins. */
PXR_NS::HdRenderSettingsMap ResolveKarmaSettings(const PXR_NS::HdRenderSettingsMap &authored);

ResolvedSettings ResolveRenderSettings(const PXR_NS::HdRenderSettingsMap &authored);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
