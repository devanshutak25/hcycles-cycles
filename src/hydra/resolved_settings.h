/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/bake.h"
#include "hydra/config.h"
#include "hydra/session.h"
#include "kernel/types.h"
#include "session/session.h"

#include <pxr/imaging/hd/renderDelegate.h>

#include <array>
#include <climits>
#include <map>
#include <optional>
#include <string>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* What the authored render settings ask for, as plain values. The same settings give the same
 * values, in whatever order they were set.
 *
 * The initial values here, and those of the structs used here, are what a setting nobody authored
 * stands for. SESSION_SETTINGS of the plugin's rendersettings2ds.py has the same ones for the user
 * interface.
 *
 * The resolve functions read only their argument: no scene, session, device or lock, on any
 * thread. HdCyclesDelegate applies the result. */
struct ResolvedSettings {
  /* The authored settings, with Karma's for the Cycles settings nobody authored. */
  PXR_NS::HdRenderSettingsMap values;

  /* Houdini's viewport. It has settings of its own for the denoiser and for adaptive sampling. */
  bool viewport = false;
  /* 0: all threads. */
  int threads = 0;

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

  /* The sockets of the integrator, film and background by setting, "cycles:integrator:max_bounce".
   * The values are as authored, for SetNodeValue(). A socket that is left out has its default. Not
   * those of the denoiser and of the sampling below, nor those that the session decides. */
  std::map<std::string, PXR_NS::VtValue> sockets;
  /* Blender's Fast GI settings. When one of them is authored, they are in `sockets` as the
   * integrator's three AO sockets. */
  struct FastGi {
    bool enable = false;
    std::string method = "replace";
    int bounces = 1;
    float factor = 1.0f;
  };
  FastGi fastGi;

  bool motionBlurDisabled = false;
  int motionSteps = 1;
  /* No value: the shutter of the camera counts. */
  std::optional<float> shutterOpen;
  std::optional<float> shutterClose;

  struct Denoiser {
    /* Blender's viewport defaults, unlike those of the sockets. */
    static constexpr const char *previewPrefilter = "fast";
    static constexpr const char *previewQuality = "balanced";
    static constexpr const char *previewPasses = "albedo";
    static constexpr const char *passes = "albedo_normal";
    /* The integrator's denoiser sockets by name, as `sockets` above. */
    std::map<std::string, PXR_NS::VtValue> sockets;
    /* The upscale menu, and whether DLSS Super Resolution upscales for the other denoisers. */
    std::string upscale = "none";
    bool superResolution = false;
    /* Whether DLSS may denoise final renders. */
    bool dlssFinal = false;
    bool operator==(const Denoiser &other) const = default;
  };
  Denoiser denoiser;

  struct Sampling {
    /* Blender's viewport default, there is no socket for it. */
    static constexpr float previewAdaptiveThreshold = 0.1f;
    /* The integrator's three adaptive sampling sockets by name, as `sockets` above. */
    std::map<std::string, PXR_NS::VtValue> adaptive;
    CCL_NS::SamplingPattern pattern = CCL_NS::SAMPLING_PATTERN_BLUE_NOISE_PURE;
    /* Whether samples are scrambled, by the distance, and by the sample count too. */
    bool scrambling = false;
    float scramblingDistance = 1.0f;
    bool autoScrambling = false;
    /* That of the frame with Animated Seed. */
    int seed = 0;
    bool operator==(const Sampling &other) const = default;
  };
  Sampling sampling;

  HdCyclesSession::DicingSettings dicing;
  HdCyclesSession::CullSettings culling;

  BakeSettings bake;
  int bakeMargin = 16;
  /* HdCyclesSession::bakeNormalSpace and bakeNormalSwizzle. */
  int bakeNormalSpace = 2;
  std::array<int, 3> bakeNormalSwizzle = {0, 1, 2};

  std::string materialOverride;
  HdCyclesSession::FakeCausticsSettings fakeCaustics;
  bool shadowCaustics = false;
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
  /* Only for a world without a dome light. */
  unsigned int backgroundVisibility = CCL_NS::PATH_RAY_VISIBILITY_ALL;
  CCL_NS::ustring backgroundLightgroup;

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

/* The integrator's sockets that ResolvedSettings::Denoiser has, and HdCyclesDelegate sets with
 * what DLSS needs. */
inline constexpr const char *kDenoiserSockets[] = {
    "denoiser_type",
    "denoiser_passes",
    "denoise_start_sample",
    "denoiser_prefilter",
    "denoiser_quality",
    "denoiser_upscale_factor",
#ifdef WITH_DLSS
    "denoiser_super_resolution",
#endif
};

/* The settings with a Cycles value for each of Karma's (GetKarmaFallbacks). An authored Cycles
 * setting wins. */
PXR_NS::HdRenderSettingsMap ResolveKarmaSettings(const PXR_NS::HdRenderSettingsMap &authored);

ResolvedSettings ResolveRenderSettings(const PXR_NS::HdRenderSettingsMap &authored);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
