/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/resolved_settings.h"
#include "hydra/resync_scene_index.h"

#include <pxr/imaging/hd/renderDelegate.h>
#include <pxr/imaging/hgi/hgi.h>

#include <atomic>
#include <climits>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace CCL_NS {
class Integrator;
}  // namespace CCL_NS

HDCYCLES_NAMESPACE_OPEN_SCOPE

// clang-format off
/* stageMetersPerUnit and stageUpAxis are not part of the USD standard and are set by 
 * Cycles standalone app when loading USD files. */
#define HD_CYCLES_RENDER_SETTINGS_TOKENS \
    (stageMetersPerUnit) \
    (stageUpAxis) \
    ((device, "cycles:device")) \
    ((useCpuToo, "cycles:use_cpu_too")) \
    ((gpuDevices, "cycles:gpu_devices")) \
    ((threads, "cycles:threads")) \
    ((shadingSystem, "cycles:shading_system")) \
    ((useResolutionDivider, "cycles:use_resolution_divider")) \
    ((navigationResolution, "cycles:navigation_resolution")) \
    ((curveShape, "cycles:curve_shape")) \
    ((useTextureCache, "cycles:use_texture_cache")) \
    ((autoTextureCache, "cycles:auto_texture_cache")) \
    ((textureCachePath, "cycles:texture_cache_path")) \
    ((textureLimit, "cycles:texture_limit")) \
    ((tileSize, "cycles:tile_size")) \
    ((pixelSize, "cycles:pixel_size")) \
    ((useSpatialSplits, "cycles:use_spatial_splits")) \
    ((useCompactBvh, "cycles:use_compact_bvh")) \
    ((curveSubdivisions, "cycles:curve_subdivisions")) \
    ((useSimplify, "cycles:use_simplify")) \
    ((textureResolution, "cycles:texture_resolution")) \
    ((textureResolutionRender, "cycles:texture_resolution_render")) \
    ((bvhTimeSteps, "cycles:bvh_time_steps")) \
    ((useCurvesBvh, "cycles:use_curves_bvh")) \
    ((simplifySubdivision, "cycles:simplify_subdivision")) \
    ((simplifySubdivisionRender, "cycles:simplify_subdivision_render")) \
    ((volumeResolution, "cycles:volume_resolution")) \
    ((useCameraCull, "cycles:use_camera_cull")) \
    ((useDistanceCull, "cycles:use_distance_cull")) \
    ((cameraCullMargin, "cycles:camera_cull_margin")) \
    ((distanceCullMargin, "cycles:distance_cull_margin")) \
    ((timeLimit, "cycles:time_limit")) \
    ((samples, "cycles:samples")) \
    ((sampleOffset, "cycles:sample_offset")) \
    ((transparentBackground, "cycles:background:transparent")) \
    ((fastGi, "cycles:fast_gi")) \
    ((fastGiMethod, "cycles:fast_gi_method")) \
    ((aoBounces, "cycles:ao_bounces")) \
    ((aoFactor, "cycles:ao_factor")) \
    ((houdiniFrame, "houdini:frame")) \
    ((samplingPattern, "cycles:integrator:sampling_pattern")) \
    ((scramblingDistance, "cycles:integrator:scrambling_distance")) \
    ((seed, "cycles:integrator:seed")) \
    ((autoScramblingDistance, "cycles:auto_scrambling_distance")) \
    ((previewScramblingDistance, "cycles:preview_scrambling_distance")) \
    ((useAdaptiveSampling, "cycles:integrator:use_adaptive_sampling")) \
    ((adaptiveThreshold, "cycles:integrator:adaptive_threshold")) \
    ((adaptiveMinSamples, "cycles:integrator:adaptive_min_samples")) \
    ((usePreviewAdaptiveSampling, "cycles:use_preview_adaptive_sampling")) \
    ((previewAdaptiveThreshold, "cycles:preview_adaptive_threshold")) \
    ((previewAdaptiveMinSamples, "cycles:preview_adaptive_min_samples")) \
    ((useAnimatedSeed, "cycles:use_animated_seed")) \
    ((denoisingInputPasses, "cycles:denoising_input_passes")) \
    ((denoisingTemporal, "cycles:denoising_temporal")) \
    ((denoisingDlssFinal, "cycles:denoising_dlss_final")) \
    ((denoisingDlssFinalUpscale, "cycles:denoising_dlss_final_upscale")) \
    ((denoisingDlssFinalUpscaleFilter, "cycles:denoising_dlss_final_upscale_filter")) \
    ((previewDenoisingInputPasses, "cycles:preview_denoising_input_passes")) \
    ((previewDenoisingPrefilter, "cycles:preview_denoising_prefilter")) \
    ((previewDenoisingQuality, "cycles:preview_denoising_quality")) \
    ((previewDenoisingUpscaleQuality, "cycles:preview_denoising_upscale_quality")) \
    ((houdiniViewport, "houdini:viewport")) \
    (resolution) \
    (dataWindowNDC) \
    (viewerMouseClick) \
    (pixelAspectRatio) \
    (aspectRatioConformPolicy) \
    (renderMode) \
    ((houdiniFps, "houdini:fps")) \
    (disableMotionBlur) \
    (instantaneousShutter) \
    (disableDepthOfField) \
    ((motionSteps, "cycles:motion_steps"))     ((dicingRate, "cycles:dicing_rate"))     ((previewDicingRate, "cycles:preview_dicing_rate"))     ((previewFreezeDicing, "cycles:preview_freeze_dicing"))     ((maxSubdivisions, "cycles:max_subdivisions"))     ((maxSubdivisionTriangles, "cycles:max_subdivision_triangles"))     ((offscreenDicingScale, "cycles:offscreen_dicing_scale"))     ((dicingCamera, "cycles:dicing_camera"))     ((bakeObject, "cycles:bake_object"))     ((bakeInstance, "cycles:bake_instance"))     ((bakeUVMap, "cycles:bake_uv_map"))     ((bakeSelectedToActive, "cycles:bake_use_selected_to_active"))     ((bakeSource, "cycles:bake_source"))     ((bakeCageObject, "cycles:bake_cage_object"))     ((bakeCageExtrusion, "cycles:bake_cage_extrusion"))     ((bakeMaxRayDistance, "cycles:bake_max_ray_distance"))     ((bakeUdim, "cycles:bake_udim"))     ((bakeMargin, "cycles:bake_margin"))     ((bakeNormalSpace, "cycles:bake_normal_space")) \
    ((bakeNormalR, "cycles:bake_normal_r")) \
    ((bakeNormalG, "cycles:bake_normal_g")) \
    ((bakeNormalB, "cycles:bake_normal_b")) \
    ((abortNoGpu, "cycles:abort_no_gpu")) \
    ((abortMissingTexture, "cycles:abort_missing_texture")) \
    ((materialOverride, "cycles:material_override")) \
    ((fakeCaustics, "cycles:fake_caustics")) \
    ((overrideLighting, "cycles:override_lighting")) \
    ((lightingMode, "lighting_mode")) \
    ((viewportStudioLight, "cycles:viewport_studio_light")) \
    ((viewportStudioFile, "cycles:viewport_studio_file")) \
    ((viewportStudioStrength, "cycles:viewport_studio_strength")) \
    ((viewportStudioRotation, "cycles:viewport_studio_rotation")) \
    ((viewportStudioOpacity, "cycles:viewport_studio_opacity")) \
    ((viewportLightMix, "cycles:viewport_light_mix")) \
    ((viewportLightMixWeights, "cycles:viewport_light_mix_weights")) \
    ((instanceArrays, "cycles:instance_arrays")) \
    ((instanceArrayMin, "cycles:instance_array_min")) \
    ((shutterOpen, "shutter:open")) \
    ((shutterClose, "shutter:close"))

/* Karma's Outlines as Cycles settings. A list of their own: with them the one above would nest more
 * macros than MSVC allows. */
#define HD_CYCLES_OUTLINE_SETTINGS_TOKENS \
    ((enable, "cycles:outline:enable")) \
    ((apply, "cycles:outline:apply")) \
    ((linesAovs, "cycles:outline:lines_aovs")) \
    ((radius, "cycles:outline:radius")) \
    ((primary, "cycles:outline:primary")) \
    ((primarySamples, "cycles:outline:primary_samples")) \
    ((primaryStencils, "cycles:outline:primary_stencils")) \
    ((secondary, "cycles:outline:secondary")) \
    ((secondarySamples, "cycles:outline:secondary_samples")) \
    ((secondaryStencils, "cycles:outline:secondary_stencils")) \
    ((mode, "cycles:outline:mode")) \
    ((intensity, "cycles:outline:intensity")) \
    ((fitMin, "cycles:outline:fit_min")) \
    ((fitMax, "cycles:outline:fit_max")) \
    ((depthBlend, "cycles:outline:depth_blend")) \
    ((depthThreshold, "cycles:outline:depth_threshold")) \
    ((color, "cycles:outline:color")) \
    ((debug, "cycles:outline:debug"))
// clang-format on

TF_DECLARE_PUBLIC_TOKENS(HdCyclesRenderSettingsTokens, HD_CYCLES_RENDER_SETTINGS_TOKENS);
TF_DECLARE_PUBLIC_TOKENS(HdCyclesOutlineSettingsTokens, HD_CYCLES_OUTLINE_SETTINGS_TOKENS);

/* A render setting as text, `defaultValue` when it has none. Houdini sends menu values as tokens,
 * while other clients may use strings. */
inline std::string GetStringSetting(const PXR_NS::VtValue &value, const std::string &defaultValue)
{
  if (value.IsHolding<PXR_NS::TfToken>()) {
    return value.UncheckedGet<PXR_NS::TfToken>().GetString();
  }
  return PXR_NS::VtValue::Cast<std::string>(value).GetWithDefault(defaultValue);
}

/* The cycles:override_lighting tokens, by HdCyclesSession::OverrideLighting mode, Karma's order. */
inline constexpr const char *OverrideLightingModes[] = {"off", "emissive", "headlight", "dome"};

struct SceneLock;
class HdCyclesSceneIndexObserver;

class HdCyclesDelegate final : public PXR_NS::HdRenderDelegate {
 public:
  HdCyclesDelegate(const PXR_NS::HdRenderSettingsMap &settingsMap,
                   CCL_NS::Session *session_ = nullptr,
                   const bool keep_nodes = false);
  ~HdCyclesDelegate() override;

  void SetDrivers(const PXR_NS::HdDriverVector &drivers) override;

  bool IsDisplaySupported() const;

  PXR_NS::Hgi *GetHgi() const
  {
    return _hgi;
  }

  const PXR_NS::TfTokenVector &GetSupportedRprimTypes() const override;
  const PXR_NS::TfTokenVector &GetSupportedSprimTypes() const override;
  const PXR_NS::TfTokenVector &GetSupportedBprimTypes() const override;

  PXR_NS::HdRenderParam *GetRenderParam() const override;

  PXR_NS::HdResourceRegistrySharedPtr GetResourceRegistry() const override;

  PXR_NS::HdRenderSettingDescriptorList GetRenderSettingDescriptors() const override;

  bool IsPauseSupported() const override;

  bool Pause() override;
  bool Resume() override;

  PXR_NS::HdRenderPassSharedPtr CreateRenderPass(
      PXR_NS::HdRenderIndex *index, const PXR_NS::HdRprimCollection &collection) override;

  PXR_NS::HdInstancer *CreateInstancer(PXR_NS::HdSceneDelegate *delegate,
                                       const PXR_NS::SdfPath &id) override;
  void DestroyInstancer(PXR_NS::HdInstancer *instancer) override;

  /* A handle rprim (HdCyclesHandleRprim) when the scene index observer owns geometry. */
  PXR_NS::HdRprim *CreateRprim(const PXR_NS::TfToken &typeId,
                               const PXR_NS::SdfPath &rprimId) override;
  /* The Cycles mesh, curves, points or volume prim. */
  PXR_NS::HdRprim *CreateGeometry(const PXR_NS::TfToken &typeId, const PXR_NS::SdfPath &rprimId);
  void DestroyRprim(PXR_NS::HdRprim *rPrim) override;

  PXR_NS::HdSprim *CreateSprim(const PXR_NS::TfToken &typeId,
                               const PXR_NS::SdfPath &sprimId) override;
  PXR_NS::HdSprim *CreateFallbackSprim(const PXR_NS::TfToken &typeId) override;
  void DestroySprim(PXR_NS::HdSprim *sPrim) override;

  PXR_NS::HdBprim *CreateBprim(const PXR_NS::TfToken &typeId,
                               const PXR_NS::SdfPath &bprimId) override;
  PXR_NS::HdBprim *CreateFallbackBprim(const PXR_NS::TfToken &typeId) override;
  void DestroyBprim(PXR_NS::HdBprim *bPrim) override;

  void CommitResources(PXR_NS::HdChangeTracker *tracker) override;

  /* Observes it with HdCyclesSceneIndexObserver unless HD_CYCLES_SCENE_INDEX_OBSERVER is 0. */
  void SetTerminalSceneIndex(const PXR_NS::HdSceneIndexBaseRefPtr &terminalSceneIndex) override;

  void Update() override;

  /* Null when HD_CYCLES_SCENE_INDEX_OBSERVER is 0. */
  const HdCyclesSceneIndexObserver *GetSceneIndexObserver() const
  {
    return _observer.get();
  }
  HdCyclesSceneIndexObserver *GetSceneIndexObserver()
  {
    return _observer.get();
  }

  /* Mark the prims that HdCyclesSession::RequestResync asked for dirty, so that the next sync
   * syncs them. Scene indices must not send notices during a sync: called after setting changes,
   * after a sync (CommitResources) and after the render pass. While another thread syncs the
   * requests stay queued for its CommitResources or the next execute, IsConverged stays false. */
  void SendResync();
  /* Sync every light again, for settings their sync reads: Override Lighting, the light mix
   * weights. Only a request for SendResync(): the render pass calls it with the scene locked. */
  void ResyncLights();
  /* Holds back syncs of other threads, which change the prims of the scene index observer. Not
   * owned while one runs or sets a setting. Never waits: the scene may be locked, which the sync
   * waits for. */
  std::unique_lock<std::recursive_mutex> TryLockSync();
  /* The light mix of every viewport delegate, from any thread: on / off (enable 1 / 0, -1 keeps
   * it) and the weights string (nullptr keeps them), like the display options set them. For the
   * Cycles Light Mixer panel (HdCyclesSetViewportLightMix), as Houdini's Python cannot set display
   * options. Returns the number of viewport delegates. */
  static int SetViewportLightMix(int enable, const char *weights);
  /* The number of delegates created so far: the panel sends its mix again to new renders. */
  static int CreatedDelegates();

  PXR_NS::TfToken GetMaterialBindingPurpose() const override;

  PXR_NS::TfTokenVector GetMaterialRenderContexts() const override;

  PXR_NS::VtDictionary GetRenderStats() const override;

  PXR_NS::HdAovDescriptor GetDefaultAovDescriptor(const PXR_NS::TfToken &name) const override;

  void SetRenderSetting(const PXR_NS::TfToken &key, const PXR_NS::VtValue &value) override;

  PXR_NS::VtValue GetRenderSetting(const PXR_NS::TfToken &key) const override;

  // The render settings as text, which a checkpoint must match to resume (HdCyclesSession)
  std::string GetCheckpointSettings() const;

  PXR_NS::HdCommandDescriptors GetCommandDescriptors() const override;
  bool InvokeCommand(const PXR_NS::TfToken &command, const PXR_NS::HdCommandArgs &args) override;

  /* Read colors and images again when the host changed the OpenColorIO configuration (Houdini's
   * OCIO settings). Called without the scene lock. */
  void RefreshColorConfig();

 private:
  PXR_NS::Hgi *_hgi = nullptr;
  std::unique_ptr<HdCyclesSession> _renderParam;
  /* After _renderParam: its prims finalize with the session. */
  std::unique_ptr<HdCyclesSceneIndexObserver> _observer;
  /* The resync scene index of the render index, once the render pass is created. */
  HdCyclesResyncSceneIndexPtr GetResyncSceneIndex();

  PXR_NS::HdRenderIndex *_renderIndex = nullptr;
  HdCyclesResyncSceneIndexPtr _resyncSceneIndex;

  /* SetRenderSetting() on the thread that syncs, or while there is no sync. */
  void ApplyRenderSetting(const PXR_NS::TfToken &key, const PXR_NS::VtValue &value);
  /* What _settingsMap, the settings as authored, resolves to. */
  ResolvedSettings _resolved;

  /* The part of CommitResources that needs the scene lock: COP images, UpdateScene. */
  void CommitLocked(const SceneLock &lock);

  /* The settings a session of this delegate is created from. */
  PXR_NS::HdRenderSettingsMap GetSessionSettings(const ResolvedSettings &settings) const;
  /* Has the session made again, or warns when it is too late, if the settings change it. */
  void OutdateSession(const ResolvedSettings &settings);
  /* Make the session again when session settings changed since it was created. A new session
   * creates its device again, so this is not done for each setting, but once when the host goes
   * on: it creates prims, the render pass or syncs. Houdini creates its render buffers first, on
   * the thread that also reads the render stats. The first session, which has no device, is
   * only made again by the sync (sync true). */
  void UpdateSession(bool sync = false);
  std::atomic<bool> _sessionOutdated = false;
  /* The device the constructor's settings choose, which the render stats and the device setting
   * show while the first session has none. Not changed after the constructor. */
  std::string _firstDevice;
  PXR_NS::TfToken _firstDeviceType;

  /* Set the sockets that differ from _resolved, all of them on the scene of a new session. Returns
   * whether the render must restart. */
  bool ApplySockets(const ResolvedSettings &settings, bool newSession);
  /* Set the integrator's denoising sockets from the settings, with what DLSS needs when it
   * denoises, or another denoiser when it cannot. Returns whether they changed. */
  bool UpdateDenoiser(const ResolvedSettings &settings);
  /* The same on a scratch integrator, which UpdateDenoiser copies with the scene locked. */
  void SetDenoiserSockets(CCL_NS::Integrator *integrator, const ResolvedSettings &settings);
  bool _dlssWarned = false;

  /* Set the integrator's adaptive sampling, sampling pattern, scrambling distance and seed from
   * the settings, like Blender's sync (viewport adaptive sampling, Automatic pattern, automatic
   * scrambling distance, animated seed). Returns whether they changed. Call after
   * UpdateDenoiser (DLSS turns scrambling off). */
  bool UpdateSampling(const ResolvedSettings &settings);

  /* Resolve _settingsMap and apply it, as far as `apply` says.
   *
   * Not inside itself: applying takes locks, sends notices and warns, and code of the host that
   * runs meanwhile on this thread may set a setting (_syncMutex is recursive for it). Such a
   * setting only enters _settingsMap here, and the call that is running resolves and applies again
   * when it is done, until nothing is left. So a setting counts when the outer call returns, not
   * the inner one. After 16 rounds it stops with a warning: the next setting applies the rest. */
  enum class Apply {
    Changes,
    NewSession, /* Also all that is in the Cycles session, which was made again. */
    /* Also all that HdCyclesSession keeps. The host set up the Cycles session: what is authored at
     * its default leaves that alone. */
    HostSession,
    All
  };
  void ApplySettings(Apply apply);
  bool _applying = false;
  /* What ApplySettings() still has to do. */
  std::optional<Apply> _applyNext;
  /* Give the session the groups of `settings` that differ from _resolved, which they become. Never
   * compared with the session: the Light Mixer panel and the render pass change it too. */
  void ApplyGroups(const ResolvedSettings &settings, Apply apply);

  /* Farm aborts of GetRenderStats: the texture files last checked, the first of them missing,
   * and whether the abort was reported. */
  mutable std::mutex _abortMutex;
  mutable std::vector<std::string> _checkedTextures;
  mutable std::string _missingTexture;
  mutable std::atomic<bool> _abortReported = false;

  /* The scene counts of the render report (GetRenderStats), counted once per final render:
   * the ConvergedResets() of the render counted, and the counts. */
  mutable std::mutex _sceneCountsMutex;
  mutable unsigned int _sceneCountsResets = UINT_MAX;
  mutable PXR_NS::VtDictionary _objectCounts;
  mutable PXR_NS::VtDictionary _lightTypes;
  mutable PXR_NS::VtDictionary _geometryCounts;

  /* The Cryptomatte metadata of GetRenderStats, for the ConvergedResets() of its render: the
   * manifests of 100 000 objects take about 80 ms, and the stats are polled. */
  mutable std::mutex _cryptomatteMutex;
  mutable unsigned int _cryptomatteResets = UINT_MAX;
  mutable PXR_NS::VtDictionary _cryptomatteStats;

  /* The thread of the last sync, from its Update() to CommitResources(), else none, and the
   * settings the host sent on another thread meanwhile. Setting the thread applies them. The
   * mutex is held while the host sets a setting, before the scene is locked, never the other
   * way, except by TryLockSync(), which does not wait. Recursive: a thread that waits for TBB
   * meanwhile can take up another task of the host. */
  void SetSyncThread(std::thread::id thread);
  /* Whether another thread syncs now. With _syncMutex held, a sync that starts later waits for it
   * in SetSyncThread(). */
  bool SyncsElsewhere() const;
  std::recursive_mutex _syncMutex;
  std::atomic<std::thread::id> _syncThread = std::thread::id();
  std::vector<std::pair<PXR_NS::TfToken, PXR_NS::VtValue>> _syncSettings;
  /* The OpenColorIO configuration the scene was synced with. */
  std::string _colorConfig;
  /* Reload Textures arrived meanwhile. */
  bool _syncReload = false;
  /* The resolved values between SetRenderSetting() and GetRenderSetting(), nothing else is locked
   * meanwhile. */
  mutable std::mutex _settingsMutex;

  /* houdini:cop_texture_changed arrived: the next CommitResources converts the op: images
   * again. */
  std::atomic<bool> _copTexturesChanged = false;

  /* houdini:frame changed: the next Update() looks for animated geometry subset indices, when
   * the stage has the new time. */
  std::atomic<bool> _frameChanged = false;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
