/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/bake.h"
#include "hydra/config.h"
#include "hydra/decal.h"
#include "hydra/material_users.h"
#include "device/denoise.h"
#include "scene/pass.h"
#include "session/buffers.h"
#include "util/boundbox.h"
#include "util/set.h"
#include "util/thread.h"
#include "util/transform.h"

#include <pxr/base/tf/token.h>
#include <pxr/base/vt/value.h>
#include <pxr/imaging/hd/renderDelegate.h>
#include <pxr/usd/sdf/path.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesLight;
class HdCyclesSession;

/* Karma's fake caustics properties (rm41): refractive surfaces cast tinted see-through shadows
 * instead of real caustics. Unset values come from the next level: the object's primvars, then
 * the material's Karma Material Properties, then the render settings, then Karma's defaults. */
struct KarmaFakeCaustics {
  std::optional<bool> caustics;          /* causticsenable: real caustics, as Cycles renders. */
  std::optional<bool> bsdf;              /* fakecausticsbsdfenable: the BSDF tints the shadow. */
  std::optional<CCL_NS::float3> color;   /* fakecausticscolor: darkens. */
  std::optional<CCL_NS::float3> opacity; /* fakecausticsopacity: lightens. */
  std::optional<float> fresnelDarken;    /* fakecausticsfresneldarken */

  /* The object attribute that tells shaders whether an object has fake caustics: 0 yes, 1 no
   * (real caustics), -1 as the material's causticsenable; none (the default) as the material.
   * Set by the object settings, read by AddFakeCaustics (material.cpp). */
  static constexpr const char *objectAttribute = "hdcycles:fake_caustics";

  /* Karma's Render Settings LOP always authors causticsenable (its default 0): leave it out to
   * know whether the fake caustics values were authored. */
  bool Authored(const bool withCaustics = true) const
  {
    return (withCaustics && caustics) || bsdf || color || opacity || fresnelDarken;
  }
  /* These values, unset ones from `fallback`. */
  KarmaFakeCaustics Over(const KarmaFakeCaustics &fallback) const
  {
    return {caustics ? caustics : fallback.caustics,
            bsdf ? bsdf : fallback.bsdf,
            color ? color : fallback.color,
            opacity ? opacity : fallback.opacity,
            fresnelDarken ? fresnelDarken : fallback.fresnelDarken};
  }
  bool operator==(const KarmaFakeCaustics &other) const = default;
};

/* Outlines on every surface (rm40 M2), like Karma's: the cycles:outline:* render settings, with
 * Karma's karma:global:outline_* settings as fallbacks. */
struct OutlineSettings {
  bool enable = false;
  bool apply = true;     /* Draw the lines in the beauty, else only in the outline AOV. */
  bool linesAovs = false; /* Also the outline_contour, outline_crease and outline_depth AOVs. */
  float radius = 1.0f;   /* Scale of the objects' radius (karma:object:outline_radius). */
  bool primary = true;
  int primarySamples = 4;
  int primaryStencils = 1;
  bool secondary = true;
  int secondarySamples = 4;
  int secondaryStencils = 1;
  bool random = false; /* Karma's Random mode, else Determined. */
  float intensity = 1.0f;
  float fitMin = 0.0f;
  float fitMax = 1.0f;
  float depthBlend = 0.0f;
  float depthThreshold = 1.0f; /* Scale of the objects' depth threshold. */
  CCL_NS::float3 color = CCL_NS::zero_float3();
  bool debug = false; /* Karma's Debug: the export_outline_id, _thickness and _color AOVs. */
  bool operator==(const OutlineSettings &other) const = default;
};

/* The OS id of the calling thread (Windows' GetCurrentThreadId, Python's
 * threading.get_native_id), for the HD_CYCLES_TIMING_LOCK lines. */
unsigned long NativeThreadId();

struct SceneLock {
  /* tryLock: return without the lock (OwnsLock() false) while another thread holds it. */
  SceneLock(const PXR_NS::HdRenderParam *renderParam, bool tryLock = false);
  ~SceneLock();

  bool OwnsLock() const
  {
    return sceneLock.owns_lock();
  }

  CCL_NS::Scene *scene;
  /* Time waited for the lock, with HD_CYCLES_TIMING_LOCK. */
  double waitedMs = 0.0;

 private:
  HdCyclesSession *session;
  CCL_NS::thread_scoped_lock sceneLock;
};

class HdCyclesSession final : public PXR_NS::HdRenderParam {
 public:
  HdCyclesSession(CCL_NS::Session *session_, const bool keep_nodes);
  HdCyclesSession(const CCL_NS::SessionParams &params, const CCL_NS::SceneParams &scene_params);
  ~HdCyclesSession() override;

  /* Queue node for deletion on the next UpdateScene(). Must be called with the scene locked. */
  void DeleteNode(CCL_NS::Object *node);
  void DeleteNode(CCL_NS::Geometry *node);
  void DeleteNode(CCL_NS::Shader *node);

  void UpdateScene();

  // Cycles pass for a Hydra AOV or Cycles pass name, PASS_NONE if there is none
  static CCL_NS::PassType GetPassType(const PXR_NS::TfToken &aovName);
  /* Passes that need the scene at the motion times: the motion pass, and the denoising motion
   * vectors. */
  static bool IsMotionPass(CCL_NS::PassType type);
  // Source name of a render var (its AOV name without one)
  static PXR_NS::TfToken GetAovSourceName(const PXR_NS::HdRenderPassAovBinding &aovBinding);
  // Karma's holdout shadow LPE ("holdouts;shadow;CDL", or "holdout;shadow;X")
  static bool IsHoldoutShadow(const PXR_NS::HdRenderPassAovBinding &aovBinding);

  // Override the automatic background transparency, which depends on presence of a dome light
  void SetTransparentBackground(const std::optional<bool> transparent);
  // The ray visibility and light group of the default world. A dome light gives the world its own
  void SetBackground(const unsigned int visibility, const CCL_NS::ustring lightgroup);

  // Light and shadow linking: the link categories of each light and the categories each object
  // belongs to (from HdsiLightLinkingSceneIndex), by object name. UpdateScene turns them into
  // Cycles light and shadow sets. Called with the scene locked.
  void SetLightLinks(const std::string &light,
                     const PXR_NS::TfToken &lightLink,
                     const PXR_NS::TfToken &shadowLink);
  void SetCategories(const std::string &object,
                     const PXR_NS::VtArray<PXR_NS::TfToken> &categories);
  // Categories the instances of a prototype get from their instancers (native instances, point
  // instancers), on top of the prototype's own: a VtArray<TfToken> per instance, none removes
  // them. `instances` is the prototype's list, read until RemoveLinking(prototype).
  void SetInstanceCategories(const std::string &prototype,
                             const std::vector<CCL_NS::Object *> &instances,
                             const std::vector<PXR_NS::VtValue> *categories);
  // Light filter linking: the link categories of a light's filters (empty for unlinked ones).
  // Returns the bit of Object::filter_link_bits of each, kept while a light uses its category,
  // -1 for unlinked filters and when all 32 bits are taken: a light waiting for a bit syncs again
  // (DeferSync with its sprim type) when one gets free. Called with the scene locked.
  std::vector<int> SetFilterLinks(const std::string &light,
                                  const PXR_NS::TfToken &sprimType,
                                  const std::vector<PXR_NS::TfToken> &categories);
  void RemoveLinking(const std::string &name);
  // Objects were added: they need their sets
  void TagLightLinking()
  {
    _lightLinkingDirty = true;
  }

  // Nested dielectrics: whether a prim (an rprim or a material) uses a Karma Dielectric Priority.
  // While any prim does, dielectrics without a priority take Karma's default 0, the highest
  // priority, as in Karma, unless the cycles:integrator:dielectric_default_priority render setting
  // is authored. Called with the scene locked.
  void SetKarmaDielectricPriority(const PXR_NS::SdfPath &id, bool used);
  // Karma trace sets (rm38b) work on the CPU and OptiX with SVM: a warning, once per process, when
  // an object uses them on another device or with OSL, where they are ignored
  void WarnIfTraceSetsIgnored() const;
  void SetDielectricDefaultAuthored(bool authored);

  double GetStageMetersPerUnit() const
  {
    return _stageMetersPerUnit;
  }

  void SetStageMetersPerUnit(const double stageMetersPerUnit)
  {
    lightsChanged |= !_domeHaze.empty() && _stageMetersPerUnit != stageMetersPerUnit;
    _stageMetersPerUnit = stageMetersPerUnit;
  }

  // Projection of the camera being rendered, for the near clip offset of Karma's ray:hitdist
  PXR_NS::GfMatrix4d GetProjectionMatrix() const
  {
    const CCL_NS::thread_scoped_lock lock(_projectionMutex);
    return _projectionMatrix;
  }

  void SetProjectionMatrix(const PXR_NS::GfMatrix4d &projectionMatrix)
  {
    const CCL_NS::thread_scoped_lock lock(_projectionMutex);
    _projectionMatrix = projectionMatrix;
  }

  /* The camera being rendered, for the output driver: Cycles starts camera rays on its near
   * clip plane (Karma's ray:hitdist), and Karma's motion vectors span its shutter in frames (the
   * shutter:open/close render settings, else the camera's). Set by the render pass on every
   * render, read on the render thread. */
  struct RenderCamera {
    bool perspective = false;
    float nearclip = 0.0f;
    float shutterOpen = 0.0f;
    float shutterClose = 0.0f;
    /* For the image metadata (GetRenderStats). */
    float farclip = 0.0f;
    PXR_NS::GfMatrix4d worldToCamera = PXR_NS::GfMatrix4d(1.0);
    /* The camera prim (empty without one), for the render report. */
    PXR_NS::SdfPath path;
  };
  RenderCamera GetRenderCamera() const
  {
    const CCL_NS::thread_scoped_lock lock(_projectionMutex);
    return _renderCamera;
  }

  void SetRenderCamera(const RenderCamera &camera)
  {
    const CCL_NS::thread_scoped_lock lock(_projectionMutex);
    _renderCamera = camera;
  }

  /* Where the render buffer lies in the camera's raster: the offset of the data window (a crop,
   * or the viewport's Render Region) and the raster size. In the viewport the bound render
   * buffers hold the whole raster, so the output driver writes at the offset (inBuffers). Set by
   * the render pass at each reset. */
  struct RenderWindow {
    CCL_NS::int2 offset = CCL_NS::make_int2(0, 0);
    CCL_NS::int2 size = CCL_NS::make_int2(0, 0);
    bool inBuffers = false;
  };
  RenderWindow GetRenderWindow() const
  {
    const CCL_NS::thread_scoped_lock lock(_projectionMutex);
    return _renderWindow;
  }
  void SetRenderWindow(const RenderWindow &window)
  {
    const CCL_NS::thread_scoped_lock lock(_projectionMutex);
    _renderWindow = window;
  }

  /* Click-to-focus (the viewerMouseClick render setting): the clicked pixel of the render
   * buffers (y up), negative for none, and a version each click bumps. The render pass renders a
   * box around it first. */
  void SetFocus(const CCL_NS::int2 pixel)
  {
    const CCL_NS::thread_scoped_lock lock(_projectionMutex);
    _focus = pixel;
    ++_focusVersion;
  }
  std::pair<CCL_NS::int2, unsigned int> GetFocus() const
  {
    const CCL_NS::thread_scoped_lock lock(_projectionMutex);
    return {_focus, _focusVersion};
  }
  /* The size of the render and the samples of the last update the output driver wrote: the
   * render pass sees when the focus box has its samples. */
  void SetWrittenSamples(const CCL_NS::int2 size, const int samples)
  {
    const CCL_NS::thread_scoped_lock lock(_projectionMutex);
    _writtenSize = size;
    _writtenSamples = samples;
  }
  std::pair<CCL_NS::int2, int> GetWrittenSamples() const
  {
    const CCL_NS::thread_scoped_lock lock(_projectionMutex);
    return {_writtenSize, _writtenSamples};
  }

  // The shutter:open/close render settings (frames), if set
  std::optional<std::pair<float, float>> GetShutterSetting() const
  {
    const CCL_NS::thread_scoped_lock lock(_shutterMutex);
    if (!_shutterOpenSetting && !_shutterCloseSetting) {
      return std::nullopt;
    }
    return std::pair(_shutterOpenSetting.value_or(0.0f), _shutterCloseSetting.value_or(0.0f));
  }

  // Shutter interval in frames, relative to the current frame: from the shutter:open/close render
  // settings (the Houdini viewport and husk), else from the first camera with an open shutter,
  // since geometry is synced before the render pass knows its camera.
  void SetShutterSetting(const bool close, const std::optional<float> value)
  {
    const CCL_NS::thread_scoped_lock lock(_shutterMutex);
    (close ? _shutterCloseSetting : _shutterOpenSetting) = value;
  }

  void SetCameraShutter(const float open, const float close)
  {
    const CCL_NS::thread_scoped_lock lock(_shutterMutex);
    if (!(_cameraShutterClose > _cameraShutterOpen)) {
      _cameraShutterOpen = open;
      _cameraShutterClose = close;
    }
  }

  void SetMotionBlurDisabled(const bool disabled)
  {
    _motionBlurDisabled = disabled;
  }

  bool IsMotionBlurDisabled() const
  {
    return _motionBlurDisabled;
  }

  // Blender's motion steps of objects: 2^steps + 1 motion times over the shutter
  void SetMotionSteps(const int steps)
  {
    _motionSteps = std::clamp(steps, 1, 7);
  }

  // Frame rate from the application (houdini:fps), 0 if it is unknown
  void SetFramesPerSecond(const double fps)
  {
    _framesPerSecond = std::max(fps, 0.0);
  }

  double GetFramesPerSecond() const
  {
    return _framesPerSecond;
  }

  // Times in frames of the motion steps over the shutter when rendering with motion blur, else
  // empty. The steps are evenly spaced, as Cycles expects, the center one at mid-shutter. Without
  // motion blur, the motion pass needs the previous and next frame.
  std::vector<float> GetMotionTimes() const
  {
    const auto [open, close] = GetShutter();
    return GetMotionTimes(open, close);
  }
  // With motion blur, objects can have their own motion steps (0 is the Motion Steps setting),
  // or a number of motion samples (Karma's time samples, 0 uses the steps; 1 is no motion blur),
  // rounded up to an odd number so that one sample is at mid-shutter
  std::vector<float> GetMotionTimes(const int steps, const int samples = 0) const
  {
    const auto [open, close] = GetShutter();
    return GetMotionTimes(open, close, steps, samples);
  }
  std::vector<float> GetMotionTimes(float shutterOpen,
                                    float shutterClose,
                                    int steps = 0,
                                    int samples = 0) const;

  // Blender's Subdivision render settings: dicing rate in pixels (viewport and final renders),
  // max subdivision level of adaptive subdivision, offscreen dicing scale and the dicing camera
  // (camera prim path, empty for the render camera). Also Blender's Simplify Max Subdivision
  // (final renders and viewport): the highest refine level of meshes while Simplify is on, and
  // Simplify Volume Resolution (viewport only, like Blender's).
  struct DicingSettings {
    float rate = 1.0f;
    float previewRate = 8.0f;
    /* Viewport: meshes dice for the camera at the time this was turned on. */
    bool previewFreeze = false;
    int maxLevel = 12;
    /* Of one mesh, 0 for no limit. */
    int maxTriangles = 0;
    float offscreenScale = 4.0f;
    std::string camera;
    bool simplify = false;
    int simplifyLevel = 6;
    int previewSimplifyLevel = 6;
    float previewVolumeResolution = 1.0f;
    bool operator==(const DicingSettings &other) const = default;
  };
  const DicingSettings &GetDicing() const
  {
    return _dicing;
  }
  /* Texture baking (bake.h): the bake settings, the prim path of the bake target empty when not
   * baking. Changing them rebuilds the passes (HdCyclesRenderPass) and resyncs the geometry for
   * the UV map. */
  std::string GetBakeObject() const
  {
    const std::lock_guard<std::mutex> lock(_bakeMutex);
    return _bake.object;
  }
  BakeSettings GetBake() const
  {
    const std::lock_guard<std::mutex> lock(_bakeMutex);
    return _bake;
  }
  void SetBake(const BakeSettings &bake)
  {
    bool bakingChanged;
    {
      const std::lock_guard<std::mutex> lock(_bakeMutex);
      if (bake == _bake) {
        return;
      }
      bakingChanged = bake.object.empty() != _bake.object.empty();
      _bake = bake;
    }
    if (bakingChanged) {
      /* UpdateScene() makes the background transparent while baking. */
      const SceneLock lock(this);
      lightsChanged = true;
    }
    bakeChanged = true;
    RequestResync(false, true);
  }
  /* Selected to Active: the rprims the bake sources match, resolved by the render pass, and the
   * scene state version (HdChangeTracker) they were resolved at. */
  std::vector<std::string> GetBakeSourcePrims(unsigned int &version) const
  {
    const std::lock_guard<std::mutex> lock(_bakeMutex);
    version = _bakeSourcesVersion;
    return _bakeSourcePrims;
  }
  void SetBakeSourcePrims(std::vector<std::string> prims, const unsigned int version)
  {
    const std::lock_guard<std::mutex> lock(_bakeMutex);
    _bakeSourcePrims = std::move(prims);
    _bakeSourcesVersion = version;
  }
  /* Karma Texture Baker's shift image filters, applied to the output. False when unchanged. */
  bool SetBakeShifts(std::vector<BakeShift> shifts)
  {
    const std::lock_guard<std::mutex> lock(_bakeMutex);
    if (shifts == _bakeShifts) {
      return false;
    }
    _bakeShifts = std::move(shifts);
    return true;
  }
  std::vector<BakeShift> GetBakeShifts() const
  {
    const std::lock_guard<std::mutex> lock(_bakeMutex);
    return _bakeShifts;
  }
  /* Material translation warnings (MaterialWarning) of each material for the render stats: the
   * sync of a material replaces its warnings (ClearMaterialWarnings first), its deletion removes
   * them. Keeps 64 messages of all materials (cut to 120 characters) and counts the rest.
   * The suffix (where, after the message) is kept whole.
   * Returns whether the key is new to the console, printed once until the scene is recreated.
   * Material syncs and the render stats poll call these from different threads. */
  bool AddMaterialWarning(const std::string &material,
                          const std::string &key,
                          const std::string &message,
                          const std::string &suffix = std::string())
  {
    const std::lock_guard<std::mutex> lock(_materialWarningsMutex);
    MaterialWarnings &warnings = _materialWarnings[material];
    if (!warnings.messages.count(key)) {
      if (_storedMaterialWarnings < 64) {
        /* Cut in the middle: the kind of warning and the reason stay, a deep path goes. A long
         * suffix still leaves 80 characters of the message. */
        const size_t room = std::max<size_t>(120 - std::min<size_t>(suffix.size(), 120), 80);
        warnings.messages.emplace(key,
                                  (message.size() <= room ?
                                       message :
                                       message.substr(0, 40) + "..." +
                                           message.substr(message.size() - (room - 43))) +
                                      suffix);
        _storedMaterialWarnings++;
      }
      else {
        warnings.more++;
      }
    }
    /* Bounded too: past 1024 keys, warnings print again. */
    if (_printedMaterialWarnings.size() >= 1024) {
      _printedMaterialWarnings.clear();
    }
    return _printedMaterialWarnings.insert(key).second;
  }
  void ClearMaterialWarnings(const std::string &material)
  {
    const std::lock_guard<std::mutex> lock(_materialWarningsMutex);
    const auto it = _materialWarnings.find(material);
    if (it != _materialWarnings.end()) {
      _storedMaterialWarnings -= it->second.messages.size();
      _materialWarnings.erase(it);
    }
  }
  /* The number of warnings of all materials (a kept key once), and the first few of them. */
  size_t GetMaterialWarnings(std::vector<std::string> &first) const
  {
    const std::lock_guard<std::mutex> lock(_materialWarningsMutex);
    std::set<std::string> keys;
    size_t more = 0;
    first.clear();
    for (const auto &[material, warnings] : _materialWarnings) {
      for (const auto &[key, message] : warnings.messages) {
        if (keys.insert(key).second && first.size() < 3) {
          first.push_back(message);
        }
      }
      more += warnings.more;
    }
    return keys.size() + more;
  }
  std::atomic<bool> bakeChanged = false;
  /* Whether the bake target is made a shadow catcher: the Shadow Catcher pass is baked. */
  bool BakesShadowCatcher() const
  {
    return _bakeShadowCatcher;
  }
  /* Bake margin in pixels (Blender's Extend margin). */
  std::atomic<int> bakeMargin = 0;
  /* Space of baked normals (BakeNormalSpace: 0 world, 1 object, 2 tangent). */
  std::atomic<int> bakeNormalSpace = 0;
  /* Axis of the baked normals in R, G and B (Blender's Swizzle: 0..2 +X..+Z, 3..5 -X..-Z). */
  std::atomic<int> bakeNormalSwizzle[3] = {};

  // The cycles:material_override render setting: empty, "clay" or the path of the material that
  // every material renders as. Set outside of syncs, read by material syncs.
  void SetMaterialOverride(const std::string &materialOverride)
  {
    bool toggled = false;
    {
      const std::lock_guard<std::mutex> lock(_materialOverrideMutex);
      if (materialOverride == _materialOverride) {
        return;
      }
      toggled = materialOverride.empty() != _materialOverride.empty();
      _materialOverride = materialOverride;
    }
    bool objects = false;
    {
      /* Prims without a material render with the default surface (the override material's sync
       * sets its graph there). */
      const SceneLock lock(this);
      UpdateDefaultSurface();
      objects = toggled && !_hideOnMaterialOverridePrims.empty();
    }
    RequestResync(true, objects);
  }
  std::string GetMaterialOverride() const
  {
    const std::lock_guard<std::mutex> lock(_materialOverrideMutex);
    return _materialOverride;
  }
  /* Whether an rprim or its instances author cycles:object:hide_on_material_override: the rprims
   * are synced again when the override is turned on or off. Called with the scene locked. */
  void SetHideOnMaterialOverride(const PXR_NS::SdfPath &id, const bool authored)
  {
    if (authored) {
      _hideOnMaterialOverridePrims.insert(id);
    }
    else {
      _hideOnMaterialOverridePrims.erase(id);
    }
  }

  /* Fake caustics render settings (rm41): the cycles:fake_caustics mode and Karma's fake
   * caustics properties of the render settings (karma:object:causticsenable, ...). Set outside
   * of syncs, read by material syncs. */
  struct FakeCausticsSettings {
    /* 0 Off, 1 Karma properties only (where one is authored, so scenes without them keep their
     * look), 2 On (every refractive surface, Karma's default). */
    int mode = 1;
    KarmaFakeCaustics global;
    /* Whether an rprim authors Karma's fake caustics primvars (GetFakeCaustics). */
    bool objects = false;
    bool operator==(const FakeCausticsSettings &other) const = default;
  };
  void SetFakeCaustics(const FakeCausticsSettings &settings)
  {
    {
      const std::lock_guard<std::mutex> lock(_materialOverrideMutex);
      if (settings == _fakeCaustics) {
        return;
      }
      _fakeCaustics = settings;
    }
    RequestResync(true, false);
  }
  /* Outlines on every surface (OutlineSettings). Set outside of syncs, read by material syncs
   * and the default surface. */
  void SetOutlines(const OutlineSettings &settings)
  {
    {
      const std::lock_guard<std::mutex> lock(_materialOverrideMutex);
      if (settings == _outlines) {
        return;
      }
      _outlines = settings;
    }
    {
      const SceneLock lock(this);
      UpdateDefaultSurface();
    }
    RequestResync(true, false);
  }
  OutlineSettings GetOutlines() const
  {
    const std::lock_guard<std::mutex> lock(_materialOverrideMutex);
    return _outlines;
  }

  /* Decals of the scene, by the camera that projects them (none removes it). Set in camera syncs,
   * read by material syncs and the default surface. */
  void SetDecal(const PXR_NS::SdfPath &id, std::optional<HdCyclesDecal> &&decal);
  HdCyclesDecals GetDecals() const
  {
    const std::lock_guard<std::mutex> lock(_materialOverrideMutex);
    return _decals;
  }
  /* Set the projection of the decals in the shaders, at the center of the shutter. */
  void UpdateDecals();
  /* A material was translated with the decals of now: a later change needs a resync. */
  std::atomic<bool> decalsTranslated = false;
  /* Rebuild the default surface once for all decals that changed, with the scene locked. Before
   * geometry uses it, which exports the primvars it reads, and at the end of a sync. */
  std::atomic<bool> defaultSurfaceStale = false;
  void UpdateStaleDefaultSurface()
  {
    if (defaultSurfaceStale) {
      UpdateDefaultSurface();
    }
  }

  /* With the scene locked. */
  FakeCausticsSettings GetFakeCaustics() const
  {
    const std::lock_guard<std::mutex> lock(_materialOverrideMutex);
    FakeCausticsSettings settings = _fakeCaustics;
    settings.objects = !_fakeCausticsPrims.empty();
    return settings;
  }
  /* Whether an rprim authors Karma's fake caustics primvars (karma:object:causticsenable, ...).
   * While any does, the shaders with fake caustics read them, and materials without fake caustics
   * properties get them where an object authors them. Called with the scene locked. */
  void SetKarmaFakeCaustics(const PXR_NS::SdfPath &id, const bool authored)
  {
    if (authored ? _fakeCausticsPrims.insert(id).second && _fakeCausticsPrims.size() == 1 :
                   _fakeCausticsPrims.erase(id) != 0 && _fakeCausticsPrims.empty())
    {
      RequestResync(true, false);
    }
  }

  /* Karma's Render Curves As and Render Points As render settings (karma:object:curve_style,
   * point_style): the shape of the curves and points without their own. Set outside of syncs
   * (empty when not used), read by rprim syncs. Returns whether they changed. */
  bool SetKarmaObjectStyles(const PXR_NS::VtValue &curveStyle, const PXR_NS::VtValue &pointStyle)
  {
    {
      const std::lock_guard<std::mutex> lock(_materialOverrideMutex);
      if (curveStyle == _karmaCurveStyle && pointStyle == _karmaPointStyle) {
        return false;
      }
      _karmaCurveStyle = curveStyle;
      _karmaPointStyle = pointStyle;
    }
    RequestResync(false, true);
    return true;
  }
  PXR_NS::VtValue GetKarmaCurveStyle() const
  {
    const std::lock_guard<std::mutex> lock(_materialOverrideMutex);
    return _karmaCurveStyle;
  }
  PXR_NS::VtValue GetKarmaPointStyle() const
  {
    const std::lock_guard<std::mutex> lock(_materialOverrideMutex);
    return _karmaPointStyle;
  }

  /* Karma's Override Lighting (cycles:override_lighting): 0 Off, 1 Emissive Objects (no light
   * sources, a black world), 2 Headlight (also a distant light from the camera), 3 Dome Light (a
   * white world instead). Light syncs read it, UpdateScene() sets the world and the headlight. */
  int GetOverrideLighting() const
  {
    const int authored = _overrideLighting;
    return authored != 0 || !_viewport ? authored : _viewportLighting.load();
  }
  /* Houdini's viewport Lighting buttons (the lighting_mode render setting) as an Override
   * Lighting mode, 0 for normal lighting. An authored Override Lighting wins. Viewport only. */
  void SetViewportLighting(const int mode)
  {
    if (_viewportLighting.exchange(mode) != mode) {
      const SceneLock lock(this);
      lightsChanged = true;
    }
  }
  /* The studio HDRI the viewport's Dome Light Only lights with (Blender's viewport studio light,
   * the cycles:viewport_studio_* settings): the image, its strength, its rotation around the
   * pole (radians), and how much the camera sees of it (0 transparent). No file: the white world
   * of Override Lighting Dome Light. */
  struct StudioLight {
    std::string file;
    float strength = 1.0f;
    float rotation = 0.0f;
    float opacity = 0.0f;
    bool operator==(const StudioLight &other) const = default;
  };
  void SetStudioLight(const StudioLight &light)
  {
    const SceneLock lock(this);
    if (light != _studioLight) {
      _studioLight = light;
      lightsChanged = true;
    }
  }
  /* Interactive light mix (rm78), viewport only: the shown beauty plus (weight - 1) times each
   * light group, so all weights 1 is the beauty. Turning it on adds a noisy pass per light group
   * of the scene (SyncAovBindings, one restart); weight changes rewrite the shown image from the
   * last passes read (LightMixCache) without a restart. */
  // Whether it changed
  bool SetLightMix(const bool enable)
  {
    if (_lightMix.exchange(enable) == enable) {
      return false;
    }
    lightMixChanged = true;
    return true;
  }
  bool GetLightMix() const
  {
    return _lightMix && _viewport;
  }
  void SetLightMixWeights(std::map<std::string, float> weights);
  /* The weights by light group name relative to the ones the lights render with (the mix
   * factors of the shown render), and their version. */
  std::pair<std::map<std::string, float>, unsigned int> GetLightMixWeights() const;
  /* Once weight edits settle for half a second, the lights render with the weights: one restart
   * gives a clean (denoised) render of the mix, the remix shows the edits in between. Only groups
   * of lights (domes included): emissive objects have no strength to scale, their groups stay
   * remixed. */
  // The weight a light of the group renders with
  float LightMixSceneWeight(const std::string &group) const;
  // Weights not given to the lights yet: the render pass keeps executing until they are
  bool LightMixRestartPending() const;
  /* Give the settled weights to the lights, scene locked. Whether the lights need to sync again
   * (HdCyclesDelegate::ResyncLights), which restarts the render. */
  bool ApplyLightMixScene(const CCL_NS::Scene *scene);
  // Mix off: the lights back to their own strength. Whether they need to sync again.
  bool ClearLightMixScene();
  // At a render reset: the weights the lights render with from now on (once they synced them)
  void LightMixSceneRendered();
  // The lights sync the applied weights now (HdCyclesDelegate::Update, before the syncs)
  void LightMixLightsSynced()
  {
    const std::lock_guard<std::mutex> lock(_lightMixMutex);
    _lightMixLightsPending = false;
  }
  // Weights not written to the shown image yet: the render pass writes them (WriteLightMix)
  bool LightMixPending() const
  {
    const std::lock_guard<std::mutex> lock(_lightMixMutex);
    return lightMixActive && _lightMixVersion != _lightMixApplied;
  }
  void SetLightMixApplied(const unsigned int version)
  {
    const std::lock_guard<std::mutex> lock(_lightMixMutex);
    _lightMixApplied = version;
  }
  // The light groups of the scene changed since the mix passes were made. Scene locked.
  bool LightMixGroupsChanged() const;
  // Set when the light mix is turned on or off: the render pass syncs the AOV bindings again
  std::atomic<bool> lightMixChanged = false;
  // The mix is on and has passes: the shown color AOV goes through the output driver
  std::atomic<bool> lightMixActive = false;
  /* (light group, Cycles pass name) of the mix, from SyncAovBindings, and the last pixels read of
   * the shown beauty and of each group (resets: GetConvergedResets() when read). Guarded by
   * LockAovBindings(). */
  std::vector<std::pair<std::string, std::string>> lightMixPasses;
  // The light groups of the scene when the mix passes were made, also those past the limit
  std::set<std::string> lightMixGroups;
  struct LightMixCache {
    unsigned int resets = ~0u;
    CCL_NS::int2 offset = CCL_NS::make_int2(0, 0);
    CCL_NS::int2 size = CCL_NS::make_int2(0, 0);
    size_t channels = 0;
    double groupsTime = 0.0;
    std::vector<float> combined;
    std::vector<std::vector<float>> groups;
  };
  LightMixCache lightMixCache;

  void SetOverrideLighting(const int mode)
  {
    if (_overrideLighting.exchange(mode) != mode) {
      const SceneLock lock(this);
      lightsChanged = true;
    }
  }
  // Points the headlight along the render camera. Called with the scene locked after the render
  // pass set the camera.
  void UpdateHeadlight(CCL_NS::Scene *scene);

  /* Blender's Camera Culling and Distance Culling: the ray visibility of a geometry instance and
   * whether it may be culled (its use_camera_cull / use_distance_cull object settings).
   * CullObjects() hides the culled ones for the render camera, after every sync. Lights are never
   * culled. Called with the scene locked. */
  void SetObjectVisibility(CCL_NS::Object *object,
                           unsigned int visibility,
                           bool cameraCull,
                           bool distanceCull);
  void CullObjects(CCL_NS::Scene *scene);

  /* Point instancer prototypes with `count` instances may be one instance array object (render
   * settings cycles:instance_arrays and cycles:instance_array_min, overridden by the env
   * HD_CYCLES_INSTANCE_ARRAYS: 0 never, 1 from one instance), on devices whose BVH has them
   * (Embree, OptiX, multi OptiX). The prototype checks its own conditions (HdCyclesGeometry). */
  bool UseInstanceArray(size_t count) const;
  // True when changed: the rprims must sync again
  bool SetInstanceArrays(bool use, int minimum)
  {
    if (use == _instanceArrays && minimum == _instanceArrayMin) {
      return false;
    }
    _instanceArrays = use;
    _instanceArrayMin = minimum;
    return true;
  }

  // Simplify's Camera Culling and Distance Culling settings (final renders), read by CullObjects
  struct CullSettings {
    bool simplify = false;
    bool useCameraCull = false;
    bool useDistanceCull = false;
    float cameraCullMargin = 0.1f;
    float distanceCullMargin = 50.0f;
    bool operator==(const CullSettings &other) const = default;
  };
  // A change restarts the render, which culls again
  void SetCulling(const CullSettings &culling)
  {
    if (culling == _culling) {
      return;
    }
    const SceneLock lock(this);
    const bool camera = CanCull(true, false);
    const bool distance = CanCull(false, true);
    _culling = culling;
    sceneChanged = true;
    if (camera != CanCull(true, false) || distance != CanCull(false, true)) {
      /* Prototypes choose again between an instance array and objects. */
      RequestResync(false, true);
    }
  }
  /* Whether the scene culls objects with these object settings at all. */
  bool CanCull(bool cameraCull, bool distanceCull) const;

  /* The scene's dicing camera is a camera that was rendered, which Freeze Dicing can keep. */
  bool dicingCameraSet = false;

  void SetDicing(const DicingSettings &dicing)
  {
    if (!(dicing == _dicing)) {
      _dicing = dicing;
      // Subdivision meshes dice again when their primvars are read again
      RequestResync(false, true);
    }
  }

  // Film exposure from the render settings, multiplied by the exposure of the camera rendered
  float GetFilmExposure() const
  {
    return _filmExposure;
  }
  void SetFilmExposure(const float exposure)
  {
    _filmExposure = exposure;
  }

  // Rendering for the Houdini viewport: it reads the depth AOV as linear camera-axis z with 0 for
  // the background (UsdRenderers.json depthstyle) and needs integer IDs, final renders keep the
  // distance (1e10 for the background) and float IDs
  bool IsViewport() const
  {
    return _viewport;
  }

  void SetViewport(const bool viewport)
  {
    _viewport = viewport;
  }

  /* The Cycles session thread writes the AOVs (output driver) while Hydra changes the bindings
   * and deletes render buffers: the output driver holds this while using the bound buffers.
   *
   * It holds it for a whole update (30-60 ms with a dome light), so Houdini's UI thread
   * (IsConverged, Execute, the display driver's draw) must not wait for it. The bindings are
   * also guarded by a short lock (_aovBindingsReadMutex): changing them (SyncAovBindings,
   * RemoveAovBinding, SetDisplayAovBinding) takes this lock and then the short one, reading
   * them takes either one. GetAovBindings(), GetDisplayAovBinding(), AovBindingsConverged() and
   * ResetConverged() take only the short one. Lock order: the scene mutex, this one, the short
   * one, a render buffer's LockData(); nothing takes this one while it holds the short one. */
  std::unique_lock<std::recursive_mutex> LockAovBindings() const
  {
    return std::unique_lock(_aovBindingsMutex);
  }
  // For the UI thread: not owned while the output driver writes
  std::unique_lock<std::recursive_mutex> TryLockAovBindings() const
  {
    return std::unique_lock(_aovBindingsMutex, std::try_to_lock);
  }

  PXR_NS::TfToken GetStageUpAxis() const
  {
    return _stageUpAxis;
  }

  /* Build the studio light again. Called with the scene locked. */
  void StudioLightChanged()
  {
    _studioBuilt = StudioLight(); /* Never equal to a light in use, which has a file. */
    lightsChanged = true;
  }

  void SetStageUpAxis(const PXR_NS::TfToken stageUpAxis)
  {
    if (stageUpAxis != _stageUpAxis) {
      const SceneLock lock(this);
      _stageUpAxis = stageUpAxis;
      StudioLightChanged();
    }
  }

  PXR_NS::HdRenderPassAovBinding GetDisplayAovBinding() const
  {
    const std::lock_guard<std::mutex> lock(_aovBindingsReadMutex);
    return _displayAovBinding;
  }

  void SetDisplayAovBinding(const PXR_NS::HdRenderPassAovBinding &aovBinding)
  {
    const auto lock = LockAovBindings();
    const std::lock_guard<std::mutex> readLock(_aovBindingsReadMutex);
    _displayAovBinding = aovBinding;
  }

  PXR_NS::HdRenderPassAovBindingVector GetAovBindings() const
  {
    const std::lock_guard<std::mutex> lock(_aovBindingsReadMutex);
    return _aovBindings;
  }

  // Calls fn with every binding under the short lock, so its render buffer can be used
  template<typename Fn> void ForEachAovBinding(Fn &&fn) const
  {
    const std::lock_guard<std::mutex> lock(_aovBindingsReadMutex);
    for (const PXR_NS::HdRenderPassAovBinding &aovBinding : _aovBindings) {
      fn(aovBinding);
    }
  }

  // Whether every bound render buffer is converged
  bool AovBindingsConverged() const;

  // Returns true when the primvar AOVs changed: materials then need to be rebuilt, and geometry
  // to export the primvars.
  bool SyncAovBindings(const PXR_NS::HdRenderPassAovBindingVector &aovBindings);
  // Whether the denoising the AOV bindings were last synced with changed (the pass modes depend
  // on it). Called with the scene locked, like SyncAovBindings.
  bool AovDenoiseChanged() const;

  /* OptiX temporal denoising of frame sequences (cycles:denoising_temporal) and the frame it is
   * for (houdini:frame rounded, INT_MIN when not set), from the render settings. */
  std::atomic<bool> temporalDenoise = false;
  std::atomic<int> temporalDenoiseFrame = INT_MIN;
  /* houdini:frame is not a whole number (husk --frame-inc 0.5): the motion pass holds the motion
   * of a whole frame, so the frame before is no history. */
  std::atomic<bool> temporalDenoiseBetweenFrames = false;
  /* Whether the temporal denoiser runs: final renders with the OptiX denoiser, a frame and no
   * motion blur (no motion pass then). Warns once when it is on but cannot run. Called with the
   * scene locked. */
  bool UseTemporalDenoise() const;
  /* Whether DLSS denoises this final render (cycles:denoising_dlss_final, the delegate keeps
   * DLSS only then): its motion guides need the motion samples, and it keeps the history of the
   * frame before. Warns once when that history cannot be used. Called with the scene locked. */
  bool UseDlssFinal() const;

  // Primvar AOVs as (AOV name, primvar name): every shader writes the primvar to the AOV's pass
  // (HdCyclesMaterial::GetPrimvarPassName)
  const std::vector<std::pair<std::string, std::string>> &GetPrimvarAovs() const
  {
    return _primvarAovs;
  }

  /* The AOV passes (type, name) whose offsets the shaders resolve when they are built, unset
   * before the first sync of the AOV bindings. */
  const std::optional<std::vector<std::pair<int, std::string>>> &GetAovPassLayout() const
  {
    return _aovPassLayout;
  }

  // Primvar AOVs of a render settings prim, synced before shaders are built, with the scene
  // locked. The active render settings are used, or all of them when none is active (husk).
  void SetRenderSettingsPrimvarAovs(
      const PXR_NS::SdfPath &id,
      bool active,
      std::vector<std::pair<std::string, std::string>> &&primvarAovs);

  // Rebuild the default surface shader with the primvar AOVs, with the scene locked: the graph
  // of the material override if given (not finished yet, HdCyclesMaterial::FinishGraph) with its
  // fake caustics properties, else clay for the "clay" override, else displayColor
  void UpdateDefaultSurface();
  void UpdateDefaultSurface(std::unique_ptr<CCL_NS::ShaderGraph> graph,
                            const KarmaFakeCaustics &fakeCaustics);

  // Whether a render settings prim has a motion pass render var, synced before geometry so that
  // it is sampled at the motion pass times, with the scene locked. Like the primvar AOVs, only the
  // active render settings count, or all of them when none is active.
  void SetRenderSettingsMotionPass(const PXR_NS::SdfPath &id, bool active, bool motionPass);

  // Primvar a render var reads: source type "primvar" or a "primvars:<name>" source name, unless
  // it is a Cycles pass (Karma's "st" is the UV pass), or a Karma geometry value shaders compute
  // (HdCyclesMaterial::IsGeometryAOV). Empty if none.
  static std::string GetPrimvar(const std::string &sourceName, const PXR_NS::TfToken &sourceType);
  // Karma's stat:cputime and stat:indirectraycount, which Karma writes per sample: the output
  // driver divides their Cycles pass (a sum) by the pixel's samples, from this sample count pass
  static bool IsPerSampleAov(const PXR_NS::TfToken &sourceName);
  const std::string &GetPerSampleCountPass() const
  {
    return _perSampleCountPass;
  }

  /* Where the pixels of a bound AOV come from. The passes can be shared with other AOVs. */
  struct AovSource {
    /* The Cycles pass to read. Empty: none, the AOV stays black. */
    std::string pass;
    /* Karma's `shadow;X`, whose `pass` is X's: the pass of `unoccluded;X`, else empty. */
    std::string unoccluded;
    /* Karma's `holdout;X` in 4 channels: the pass of its alpha, else empty. */
    std::string holdoutCoverage;
    /* Karma's `!X`: written as 1 - X. */
    bool negated = false;
  };
  /* Every AOV of GetAovBindings() has one. Valid while LockAovBindings() is held, which guards it.
   */
  const AovSource &GetAovSource(const PXR_NS::TfToken &aovName) const;

  // World material of a dome light ("inputs:cycles:light:world_material", empty for none), the
  // light's own shader and its rotation. UpdateScene() uses the material's shader as background
  // and light shader, like a Blender world: Cycles builds the world volume from the shaders of
  // the background light. Called with the scene locked.
  // A dome light's world: its material ("" for the light's own shader), the light's rotation
  // and the factors on its strength (exposure of its Cycles tab times the viewport light mix's
  // weight) and saturation
  struct WorldMaterial {
    std::string material;
    CCL_NS::Transform rotation;
    CCL_NS::Shader *lightShader;
    float strength = 1.0f;
    float saturation = 1.0f;
    // False for the material bound to another light: its shader, not a world
    bool world = true;
    // The light's sprim type, to sync it again when the material's shader is deleted
    PXR_NS::TfToken sprimType;
    // Whether the light is on: its own world is that of the material's shader
    bool visible = true;
  };
  void SetWorldMaterial(CCL_NS::Light *light, const WorldMaterial &world);
  void RemoveWorldMaterial(CCL_NS::Light *light);
  // Stop using the shader of a material as world or light shader, before it is deleted
  void ReleaseWorldShader(CCL_NS::Shader *shader);
  /* Sync the world materials again, in the same sync as the lights: one synced after them shows
   * its old strength for a moment. */
  void ResyncWorldMaterials();
  /* The dome lights that use the material as world, the visible ones first, then by path. The
   * material's shader is the world of the first, the others have a world source of their own
   * (SetWorldSource) for the combined world. */
  std::vector<std::pair<CCL_NS::Light *, WorldMaterial>> GetWorldsOf(
      const std::string &material) const;
  // Whether a non-dome light uses the material as its shader
  bool IsLightMaterial(const std::string &material) const;
  /* The lights and geometry that sync again when a material comes or changes. Geometry restarts
   * the render (RequestRebind), lights do so in their sync. Scene locked. */
  HdCyclesMaterialUsers materialUsers{
      [this](const PXR_NS::SdfPath &user, const PXR_NS::TfToken &sprimType) {
        if (sprimType.IsEmpty()) {
          RequestRebind(user);
        }
        else {
          DeferSync(user, sprimType);
        }
      }};
  // The shader of the material at a path, nullptr before its first sync. Scene locked.
  CCL_NS::Shader *FindMaterialShader(const std::string &material) const;
  /* Karma's stencil maps (HdCyclesGeometry): a copy of a shader whose surface is transparent where
   * the map, read at the UV map, is not above the threshold. `shader` may be such a copy, of which
   * the original is used. No map gives the original. Scene locked. */
  CCL_NS::Shader *StencilShader(CCL_NS::Shader *shader, const std::string &map, float threshold);
  /* Builds the stencil copies of a material's shader again from its new, not yet compiled graph
   * (HdCyclesMaterial::Sync), and removes them with the shader. Scene locked. */
  void UpdateStencilShaders(CCL_NS::Shader *shader);
  void RemoveStencilShaders(CCL_NS::Shader *shader, bool keepNodes);
  void SetLightShader(CCL_NS::Light *light, CCL_NS::Shader *shader);
  // Scales the strength and the saturation of the Background and Emission nodes of the surface
  // of a world shader graph
  static void AdjustWorld(CCL_NS::ShaderGraph *graph, float strength, float saturation);
  // Replaces the Dome Texture nodes of a world material's graph by a copy of its dome light's
  // color (texture times color and intensity, without the quick adjustments)
  void ExpandDomeTextures(CCL_NS::ShaderGraph *graph, const WorldMaterial &world);
  // Copy of a world shader's graph (a dome light's own shader or a world material) before
  // Cycles finalizes it, to add several dome lights into one world. Called with the scene locked.
  void SetWorldSource(const CCL_NS::Node *shader, CCL_NS::ShaderGraph &graph);
  void RemoveWorldSource(const CCL_NS::Node *shader);
  // The dome light's Multiple Importance setting. Only the first dome light samples the world,
  // UpdateScene() applies it.
  void SetDomeUseMis(CCL_NS::Light *light, bool useMis);
  // The dome light's distance haze, 0 for none. The first dome light with haze gives it to the
  // world in UpdateScene().
  void SetDomeHaze(CCL_NS::Light *light, float haze);
  /* The sun of a Karma sky atmosphere: each distant light sets the direction towards it and its
   * strength (zero when hidden) as it syncs, and is removed when deleted. The sun is the
   * brightest visible one, the first by path on a tie; a change of it rebuilds the skies of the
   * atmospheres. Scene locked. */
  void SetSun(const PXR_NS::SdfPath &id,
              const CCL_NS::float3 &direction,
              const CCL_NS::float3 &strength);
  void RemoveSun(const PXR_NS::SdfPath &id);
  // False, a zero strength, without a visible distant light: like Karma, the atmosphere is dark
  bool GetSun(CCL_NS::float3 *direction, CCL_NS::float3 *strength) const;
  // The dome lights rendering a Karma sky atmosphere (HdCyclesLight::SetSun)
  std::set<HdCyclesLight *> atmospheres;

  void RemoveAovBinding(PXR_NS::HdRenderBuffer *renderBuffer);

  // Mark the render buffers as not converged, so that the render pass is executed again
  void ResetConverged();
  // The number of ResetConverged() calls so far, for MarkConverged()
  unsigned int GetConvergedResets() const;
  /* Mark the render buffers as converged, unless ResetConverged() ran after `resets` was read:
   * it does not wait for the output driver's final write. */
  void MarkConverged(unsigned int resets);
  /* The render's total time when the output driver first wrote pixels (Karma's ttfp stat),
   * unless ResetConverged() ran after `resets` was read. Negative until then. */
  void MarkFirstPixel(unsigned int resets, double totalTime);
  double GetFirstPixelTime() const;

  /* A checkpoint render product (husk's delegateRenderProducts): final renders save themselves
   * to `path` every `interval` seconds (0: never), and with `resume` continue from a file whose
   * render settings match. No path: off. */
  struct Checkpoint {
    std::string path;
    double interval = 0.0;
    bool resume = false;
  };
  void SetCheckpoint(const Checkpoint &checkpoint);
  /* At each reset of a final render, before Session::reset, with the scene locked: `settings`
   * (HdCyclesDelegate::GetCheckpointSettings) go into the checkpoints and must match to resume. */
  void UpdateCheckpoint(const std::string &settings);
  // After a final render finished: its checkpoint is no longer needed (Karma deletes it too)
  void RemoveCheckpoint();

  /* A deep render product (husk's delegateRenderProducts): final renders write a deep EXR to
   * `path` (deep_output.cpp) from `slots` deep slots per pixel. No slots: off. */
  struct DeepOutput {
    std::string path;
    int slots = 0;
    float zTolerance = 1e-3f;
    // Karma's DCM Z-Bias: absolute depth buckets when > 0
    float zBias = 0.0f;
    bool excludeHoldouts = false;
    // Depth range of world volumes (nothing behind) in mean free paths
    float worldDepth = 3.0f;
    // Karma's DCM Of Size 3: colour opacity channels RA GA BA (all equal to A)
    bool colorOpacity = false;
    // husk's source / output colour space of the product or its first render var, else empty
    std::string sourceColorSpace;
    std::string outputColorSpace;
  };
  void SetDeepOutput(const DeepOutput &deep)
  {
    const std::lock_guard<std::mutex> lock(_deepMutex);
    if (deep.slots != _deep.slots || deep.zTolerance != _deep.zTolerance ||
        deep.zBias != _deep.zBias || deep.excludeHoldouts != _deep.excludeHoldouts ||
        deep.worldDepth != _deep.worldDepth)
    {
      deepChanged = true;
    }
    _deep = deep;
  }
  DeepOutput GetDeepOutput() const
  {
    const std::lock_guard<std::mutex> lock(_deepMutex);
    return _deep;
  }
  /* Set when the deep passes change: the render pass syncs the AOV bindings again. A new path
   * per frame does not. */
  std::atomic<bool> deepChanged = false;
  // The deep slots of the passes, the sample count pass they are divided by and the beauty pass
  // whose alpha gives shadow catchers their coverage (SyncAovBindings)
  int GetDeepSlots() const
  {
    return _deepSlots;
  }
  const std::string &GetDeepSampleCountPass() const
  {
    return _deepSampleCountPass;
  }
  const std::string &GetDeepBeautyPass() const
  {
    return _deepBeautyPass;
  }

  // With scene indices, Hydra only syncs a prim again when the scene changes it, not when the
  // render delegate marks it dirty. Changes only the delegate knows about request a sync here,
  // sent by HdCyclesDelegate::SendResync() outside of syncs, for the next sync: materials are
  // rebuilt, rprims and cameras read their transforms and primvars again.
  void RequestResync(bool materials, bool rprims);
  // The same for one material (a world material), by its path
  void RequestMaterialResync(const std::string &material);
  // The materials RequestMaterialResync() asked for since the last call, for SendResync()
  std::set<std::string> TakeMaterialResyncs();
  /* Sync the material binding of geometry again (materialUsers), like RequestResync(). */
  void RequestRebind(const PXR_NS::SdfPath &geometry);
  // The geometry RequestRebind() asked for since the last call, for SendResync()
  std::set<std::string> TakeRebinds();

  /* Whether a viewport sync of an existing prim may skip it while the session thread holds the
   * scene lock, and sync it again later (DeferSync), like Blender's viewport sync: not in batch
   * renders, only with HD_CYCLES_DEFER_SYNC=1, not before the resync scene index was found
   * (resyncSceneIndexFound), and not once deferred for 2 s already (since
   * `deferredSince`, the time_dt() of the first deferral or 0), so edits do not retry forever. */
  bool CanDeferSync(double deferredSince) const;
  // Sync a prim again that skipped its sync (CanDeferSync), by SendResync(): an rprim for an
  // empty `sprimType`, else a light of that type. The prim keeps its own dirty bits.
  void DeferSync(const PXR_NS::SdfPath &id, const PXR_NS::TfToken &sprimType);
  // The prims DeferSync() asked for since the last call, for SendResync()
  std::vector<std::pair<PXR_NS::SdfPath, PXR_NS::TfToken>> TakeDeferredSyncs();

  // Requests before the first render pass come from the first sync, which syncs the prims they
  // concern after them (render settings, cameras and materials before geometry)
  void EnableResync()
  {
    _resyncEnabled = true;
  }
  bool IsResyncEnabled() const
  {
    return _resyncEnabled;
  }

  // Settings fixed when the Cycles session is created can arrive after the render delegate was
  // created (Houdini's viewport). Replace the session for them while nothing uses it yet.
  bool IsSessionUnused() const;
  void RecreateSession(const CCL_NS::SessionParams &params,
                       const CCL_NS::SceneParams &scene_params);

  /* Also for the session that RecreateSession() may make meanwhile. */
  void SetPause(bool pause);

  /* RecreateSession() replaces it during a sync. Other threads read it without a lock, so the
   * sessions before it live as long as this one. */
  CCL_NS::Session *session;
  /* The scene outlives its prims (HdCyclesFileReader): finalizing them must not change it. */
  bool keep_nodes;

  std::atomic<bool> resyncMaterials = false;
  std::atomic<bool> resyncRprims = false;
  // Every light, see HdCyclesDelegate::ResyncLights()
  std::atomic<bool> resyncLights = false;
  // Set from HdCyclesDelegate::SendResync() to CommitResources() when the next sync syncs every
  // rprim again: the materials and cameras synced before them need no other rprim sync
  std::atomic<bool> rprimsResyncing = false;
  // The same for every material
  std::atomic<bool> materialsResyncing = false;
  // Prims were marked dirty for the next sync, which restarts the render
  std::atomic<bool> resyncPending = false;
  // Deferred prims (DeferSync) were marked dirty for the next sync. No restart: their sync
  // resets the render like any edit (sceneChanged), this only keeps it unconverged until then.
  std::atomic<bool> deferredPending = false;
  // Scene changes the render was not reset for yet, set by SceneLock with the scene locked. The
  // session thread updates the device and clears the update tags whenever it gets the lock, also
  // between a sync and the render pass that resets the render for it.
  std::atomic<bool> sceneChanged = false;
  // HD_CYCLES_TIMING_LOCK: when a SceneLock first set sceneChanged since the render pass last
  // reset the render (time_dt, 0: none). Scene mutex.
  double sceneChangedTime = 0.0;
  // HD_CYCLES_RESET_AT_SYNC: the buffer of the render pass's last viewport reset. A SceneLock
  // that changed the scene resets the render with it at once, instead of the next redraw, and
  // sets syncReset for the render pass instead of sceneChanged. Scene mutex.
  std::optional<CCL_NS::BufferParams> syncResetBuffer;
  bool syncReset = false;
  // A SceneLock was taken since the last full CommitResources, which then has work to do. Also
  // set for a new scene, whose default world UpdateScene sets up.
  std::atomic<bool> lockedSinceCommit = true;
  // CommitResources found the scene locked by the session thread and retries at the next sync
  std::atomic<bool> commitDeferred = false;
  // HD_CYCLES_TIMING_LOCK: SceneLock waits since the last CommitResources (count, sum, max)
  std::atomic<int> lockWaits = 0;
  std::atomic<int64_t> lockWaitUs = 0;
  std::atomic<int64_t> lockWaitMaxUs = 0;
  // The OS thread id of the longest wait (NativeThreadId)
  std::atomic<unsigned long> lockWaitMaxThread = 0;
  // HD_CYCLES_TIMING_LOCK: syncs that found the scene locked and were deferred (SceneLock), and
  // syncs of deferred prims that ran again (CanDeferSync), since the last CommitResources
  std::atomic<int> deferredSyncs = 0;
  mutable std::atomic<int> deferredRetries = 0;
  // HdCyclesDelegate::GetResyncSceneIndex() found the resync scene index, so a deferred sync can
  // be sent again (CanDeferSync). Without it a deferred prim would wait for its next edit.
  std::atomic<bool> resyncSceneIndexFound = false;
  // HD_CYCLES_TIMING_LOCK: how long geometry syncs held the scene lock since the last
  // CommitResources, indexed by CCL_NS::Geometry::Type (mesh, hair, volume, pointcloud), and how
  // many of them staged their arrays before taking it (HD_CYCLES_NARROW_SYNC_LOCK)
  struct SyncHold {
    std::atomic<int> syncs = 0;
    std::atomic<int64_t> heldUs = 0;
    std::atomic<int64_t> heldMaxUs = 0;
    std::atomic<int> staged = 0;
    std::atomic<int64_t> stagedUs = 0;
  };
  SyncHold syncHolds[4];
  // A light was added or removed since the last UpdateScene(), set with the scene locked
  bool lightsChanged = false;
  // Lights made of mesh objects (cylinder lights): they count as lights for the default world
  int meshLights = 0;
  // disableDepthOfField render setting: cameras render without depth of field
  std::atomic<bool> depthOfFieldDisabled = false;
  /* Karma's background image filter with the shadow catcher on (Add Holdout Shadows To Beauty):
   * the beauty alpha keeps the holdout shadows, read when the passes are created.
   * shortcut: its shadowcatcheralpha strength is taken as 1, scale the alpha if one needs less. */
  std::atomic<bool> holdoutShadowAlpha = false;
  /* The AOVs Karma's denoise image filter names (its "aovs" list): SyncAovBindings denoises the
   * light groups among them. Returns whether they changed. */
  bool SetDenoiseAovs(std::vector<std::string> aovs)
  {
    const std::lock_guard<std::mutex> lock(_denoiseAovsMutex);
    if (aovs == _denoiseAovs) {
      return false;
    }
    _denoiseAovs = std::move(aovs);
    denoiseAovsChanged = true;
    return true;
  }
  std::vector<std::string> GetDenoiseAovs() const
  {
    const std::lock_guard<std::mutex> lock(_denoiseAovsMutex);
    return _denoiseAovs;
  }
  /* Set when the denoise AOVs or holdoutShadowAlpha change: the render pass syncs the AOV bindings
   * again. */
  std::atomic<bool> denoiseAovsChanged = false;

  // Whether a requested re-sync has not reached the render yet
  bool IsResyncing() const
  {
    const std::lock_guard<CCL_NS::thread_mutex> lock(_resyncMaterialIdsMutex);
    return resyncMaterials || resyncRprims || resyncLights || resyncPending || deferredPending ||
           !_resyncMaterialIds.empty() || !_deferredSyncs.empty() || !_rebinds.empty();
  }

 private:
  void CreateSession(const CCL_NS::SessionParams &params, const CCL_NS::SceneParams &scene_params);
  void UpdateLightLinking();

  std::pair<float, float> GetShutter() const
  {
    if (const auto setting = GetShutterSetting()) {
      return *setting;
    }
    const CCL_NS::thread_scoped_lock lock(_shutterMutex);
    return {_cameraShutterOpen, _cameraShutterClose};
  }

  std::unordered_map<std::string, std::pair<PXR_NS::TfToken, PXR_NS::TfToken>> _lightLinks;
  std::unordered_map<std::string, PXR_NS::VtArray<PXR_NS::TfToken>> _categories;
  // Sprim type (empty for rprims) and link categories of the filters of each light, and the
  // filter_link_bits bit of each category
  std::unordered_map<std::string, std::pair<PXR_NS::TfToken, std::vector<PXR_NS::TfToken>>>
      _filterLinks;
  std::map<PXR_NS::TfToken, int> _filterLinkBits;
  /* Stencil copies by original shader, map and threshold, and the original of each copy. */
  std::map<CCL_NS::Shader *, std::map<std::pair<std::string, float>, CCL_NS::Shader *>> _stencils;
  std::unordered_map<const CCL_NS::Shader *, CCL_NS::Shader *> _stencilOriginals;
  // Per prototype, not per instance: each distinct category list of its instances once, and
  // which one each instance has (none: all have the first). Instances from `count` on have only
  // those of the prototype.
  struct InstanceCategories {
    const std::vector<CCL_NS::Object *> *instances = nullptr;
    std::vector<PXR_NS::VtArray<PXR_NS::TfToken>> categories;
    std::vector<uint32_t> index;
    size_t count = 0;
  };
  std::unordered_map<std::string, InstanceCategories> _instanceCategories;
  bool _lightLinkingDirty = false;
  // The last UpdateLightLinking pass had links, so objects may have non-default link sockets
  bool _lightLinkingApplied = false;
  void UpdateDielectricDefault();
  std::set<PXR_NS::SdfPath> _karmaPriorityPrims;
  bool _dielectricDefaultAuthored = false;
  std::map<CCL_NS::Light *, WorldMaterial> _worldMaterials;
  CCL_NS::Shader *GetWorldShader(CCL_NS::Light *light) const;
  CCL_NS::Shader *UpdateCombinedWorld(const std::vector<CCL_NS::Light *> &domes);
  // Creates or deletes the Override Lighting headlight. Scene locked.
  void UpdateHeadlightNode(CCL_NS::Scene *scene, bool enable);
  // Creates, updates or deletes the studio HDRI world and its light. Scene locked.
  void UpdateStudioLight(CCL_NS::Scene *scene, bool enable);

  struct WorldSource {
    std::shared_ptr<CCL_NS::ShaderGraph> graph;
    uint64_t version;
  };
  // By shader, and by light for the dome lights that share a world material (GetWorldsOf)
  std::map<const CCL_NS::Node *, WorldSource> _worldSources;
  // World materials with Dome Texture nodes: rebuilt when their dome light's shader changes
  std::set<std::string> _domeTextureMaterials;
  uint64_t _worldSourceVersion = 0;
  /* UpdateScene: the scene has lights, or (without lights) emissive objects (HasEmissiveObjects),
   * either of which turns off the grey default world. */
  bool _haveLights = false;
  bool _emissiveObjects = false;
  std::map<const CCL_NS::Light *, bool> _domeUseMis;
  std::map<const CCL_NS::Light *, float> _domeHaze;
  void UpdateSun();
  struct Sun {
    CCL_NS::float3 direction;
    CCL_NS::float3 strength;
  };
  std::map<PXR_NS::SdfPath, Sun> _suns;
  CCL_NS::float3 _sunDirection = CCL_NS::zero_float3();
  CCL_NS::float3 _sunStrength = CCL_NS::zero_float3();
  // Background shader adding the shaders of several dome lights, and what it was built from
  CCL_NS::Shader *_combinedWorld = nullptr;
  std::vector<uint64_t> _combinedWorldKey;

  size_t _numDefaultShaders = 0;
  std::atomic<bool> _resyncEnabled = false;
  std::set<std::string> _resyncMaterialIds;
  // DeferSync(): prim and sprim type (empty for rprims). Rprims sync in parallel on TBB workers.
  std::vector<std::pair<PXR_NS::SdfPath, PXR_NS::TfToken>> _deferredSyncs;
  // The geometry of RequestRebind()
  std::set<std::string> _rebinds;
  // Guards _resyncMaterialIds, _deferredSyncs and _rebinds
  mutable CCL_NS::thread_mutex _resyncMaterialIdsMutex;
  const bool _ownCyclesSession;
  std::atomic<bool> _paused = false;
  /* Unused and idle, normally only the first one on the dummy device. */
  std::vector<std::unique_ptr<CCL_NS::Session>> _retiredSessions;
  double _stageMetersPerUnit = 0.01;
  PXR_NS::GfMatrix4d _projectionMatrix = PXR_NS::GfMatrix4d(1.0);
  RenderCamera _renderCamera;
  RenderWindow _renderWindow;
  CCL_NS::int2 _focus = CCL_NS::make_int2(-1, -1);
  unsigned int _focusVersion = 0;
  CCL_NS::int2 _writtenSize = CCL_NS::make_int2(0, 0);
  int _writtenSamples = 0;
  mutable CCL_NS::thread_mutex _projectionMutex;
  bool _viewport = false;
  /* The shutter is set from render settings (the application's thread, also while a sync runs)
   * and from camera syncs, and read by syncs and the render pass. */
  mutable CCL_NS::thread_mutex _shutterMutex;
  std::optional<float> _shutterOpenSetting;
  std::optional<float> _shutterCloseSetting;
  float _cameraShutterOpen = 0.0f;
  float _cameraShutterClose = 0.0f;
  std::atomic<bool> _motionBlurDisabled = false;
  /* Render settings start as ResolvedSettings has them, set by the delegate. */
  int _motionSteps = 0;
  DicingSettings _dicing;
  mutable std::mutex _denoiseAovsMutex;
  mutable std::mutex _deepMutex;
  DeepOutput _deep;
  int _deepSlots = 0;
  std::string _deepSampleCountPass;
  std::string _deepBeautyPass;
  std::vector<std::string> _denoiseAovs;
  /* The denoising the last SyncAovBindings applied: compared locally, the integrator modified
   * flags may clear before the render pass reads them. */
  bool _syncedUseDenoise = false;
  bool _syncedLightgroupDenoise = false;
  bool _syncedLightgroupWantsDenoise = false;
  bool _syncedTemporalDenoise = false;
  mutable bool _temporalDenoiseWarned = false;
  bool _syncedDlssFinal = false;
  mutable bool _dlssFinalWarned = false;
  std::string _perSampleCountPass;
  mutable std::mutex _bakeMutex;
  BakeSettings _bake;
  std::vector<std::string> _bakeSourcePrims;
  unsigned int _bakeSourcesVersion = 0;
  std::vector<BakeShift> _bakeShifts;
  std::atomic<bool> _bakeShadowCatcher = false;
  mutable std::mutex _materialOverrideMutex;
  std::string _materialOverride;
  FakeCausticsSettings _fakeCaustics;
  OutlineSettings _outlines;
  HdCyclesDecals _decals;
  std::set<PXR_NS::SdfPath> _fakeCausticsPrims;
  std::set<PXR_NS::SdfPath> _hideOnMaterialOverridePrims;
  PXR_NS::VtValue _karmaCurveStyle;
  PXR_NS::VtValue _karmaPointStyle;
  std::atomic<int> _overrideLighting = 0;
  std::atomic<int> _viewportLighting = 0;
  // The session's distant light of Override Lighting Headlight, nullptr in the other modes
  CCL_NS::Object *_headlight = nullptr;
  // The studio HDRI: settings, the settings its nodes were made with, its world and its light
  StudioLight _studioLight;
  StudioLight _studioBuilt;
  CCL_NS::Shader *_studioWorld = nullptr;
  CCL_NS::Object *_studioObject = nullptr;
  // The light mix: on, weights, their version and the version shown
  std::atomic<bool> _lightMix = false;
  mutable std::mutex _lightMixMutex;
  std::map<std::string, float> _lightMixWeights;
  unsigned int _lightMixVersion = 0;
  unsigned int _lightMixApplied = 0;
  // When the weights last changed (time_dt)
  double _lightMixEditTime = 0.0;
  /* The weights given to the lights (those != 1 of groups of lights only), the weights they came
   * from, the ones the current render uses, and whether the lights still have to sync them. */
  std::map<std::string, float> _lightMixScene;
  std::map<std::string, float> _lightMixSceneSource;
  std::map<std::string, float> _lightMixRendered;
  bool _lightMixLightsPending = false;
  mutable std::mutex _materialWarningsMutex;
  /* The warnings of the last sync of a material. */
  struct MaterialWarnings {
    std::map<std::string, std::string> messages; /* Key to message. */
    /* Past the cap: counted, not kept. shortcut: a key repeated past the cap counts again,
     * keep its keys if the cap is reached in practice. */
    size_t more = 0;
  };
  /* Material path to its warnings. */
  std::map<std::string, MaterialWarnings> _materialWarnings;
  size_t _storedMaterialWarnings = 0;
  std::set<std::string> _printedMaterialWarnings;
  float _filmExposure = 1.0f;
  double _framesPerSecond = 0.0;
  std::optional<bool> _transparentBackground;
  unsigned int _backgroundVisibility = CCL_NS::PATH_RAY_VISIBILITY_ALL;
  CCL_NS::ustring _backgroundLightgroup;
  mutable std::recursive_mutex _aovBindingsMutex;
  // Guards _aovBindings, _displayAovBinding, _convergedResets and _firstPixelTime (see
  // LockAovBindings)
  mutable std::mutex _aovBindingsReadMutex;
  // The checkpoint, also read by the session thread (Session::checkpoint_cb)
  std::mutex _checkpointMutex;
  Checkpoint _checkpoint;
  std::string _checkpointSettings;
  CCL_NS::DenoiseParams _checkpointDenoise;
  // This render wrote its own checkpoint: no longer resume from the file
  bool _checkpointWritten = false;
  unsigned int _convergedResets = 0;
  double _firstPixelTime = -1.0;
  PXR_NS::HdRenderPassAovBindingVector _aovBindings;
  std::unordered_map<PXR_NS::TfToken, AovSource, PXR_NS::TfToken::HashFunctor> _aovSources;
  std::vector<std::pair<std::string, std::string>> _primvarAovs;
  /* The AOV passes (type, name) the shaders were last built for, none before the first sync. */
  std::optional<std::vector<std::pair<int, std::string>>> _aovPassLayout;
  std::map<PXR_NS::SdfPath, std::pair<bool, std::vector<std::pair<std::string, std::string>>>>
      _renderSettingsPrimvarAovs;
  // Render settings prim: (active, has a motion pass)
  std::map<PXR_NS::SdfPath, std::pair<bool, bool>> _motionPassSettings;
  bool _motionPassBound = false;
  PXR_NS::HdRenderPassAovBinding _displayAovBinding;
  PXR_NS::TfToken _stageUpAxis = PXR_NS::TfToken("Y");
  struct CullState {
    unsigned int visibility = 0;
    bool camera = false;
    bool distance = false;
    bool culled = false;
  };
  std::unordered_map<CCL_NS::Object *, CullState> _cullObjects;
  // Bounds of the geometry of culled objects, settled once computed from device updated points
  struct CullBounds {
    CCL_NS::BoundBox box = CCL_NS::BoundBox(CCL_NS::BoundBox::empty);
    bool transformApplied = false;
    bool settled = false;
    uint64_t pass = 0;
  };
  std::unordered_map<const CCL_NS::Geometry *, CullBounds> _cullBounds;
  uint64_t _cullPass = 0;
  // Written and read with the scene locked
  CullSettings _culling;
  // UseInstanceArray()
  bool _instanceArrays = false;
  int _instanceArrayMin = 0;
  CCL_NS::set<CCL_NS::Object *> _deletedObjects;
  CCL_NS::set<CCL_NS::Geometry *> _deletedGeometry;
  // With their name when deleted: the path of their material
  std::map<CCL_NS::Shader *, std::string> _deletedShaders;

  /* Scene node counts at the end of the last UpdateScene(), to see additions. */
  size_t _lastObjectCount = 0;
  size_t _lastGeometryCount = 0;

  void FlushDeletedNodes();
  /* Puts the geometry and objects in a reproducible order (prim path, instance). */
  void SortSceneNodes();
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
