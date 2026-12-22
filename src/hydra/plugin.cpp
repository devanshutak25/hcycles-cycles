/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/plugin.h"
#include "hydra/implicit_mesh.h"
#include "hydra/mesh_light.h"
#include "hydra/render_delegate.h"
#include "hydra/render_pass_scene_index.h"
#include "hydra/resync_scene_index.h"
#include "hydra/si_observer.h"
#include "util/log.h"
#include "util/path.h"
#include "util/tbb.h"

#include <pxr/base/arch/export.h>
#include <pxr/base/arch/fileSystem.h>
#include <pxr/base/plug/plugin.h>
#include <pxr/base/plug/thisPlugin.h>
#include <pxr/base/tf/envSetting.h>
#include <pxr/imaging/hd/rendererPluginRegistry.h>
#if PXR_VERSION >= 2408
#  include <pxr/imaging/hd/retainedDataSource.h>
#  include <pxr/imaging/hd/sceneIndexPluginRegistry.h>
#  include <pxr/imaging/hd/tokens.h>
#  include <pxr/imaging/hdGp/generativeProceduralResolvingSceneIndex.h>
#  include <pxr/imaging/hdsi/lightLinkingSceneIndex.h>
#  include <pxr/imaging/hdsi/nurbsApproximatingSceneIndex.h>
#  include <pxr/imaging/hdsi/renderPassPruneSceneIndex.h>
#  include <pxr/imaging/hdsi/tetMeshConversionSceneIndex.h>
#endif

#include <atomic>
#ifdef _WIN32
#  include <process.h>
#endif

PXR_NAMESPACE_OPEN_SCOPE

TF_DEFINE_ENV_SETTING(CYCLES_LOGGING, false, "Enable Cycles logging")
TF_DEFINE_ENV_SETTING(CYCLES_LOGGING_LEVEL, "warning", "Cycles logging level")

HdCyclesPlugin::HdCyclesPlugin()
{
  const PlugPluginPtr plugin = PLUG_THIS_PLUGIN;
  // Initialize Cycles paths relative to the plugin resource path
  const std::string rootPath = PXR_NS::ArchAbsPath(plugin->GetResourcePath());
  CCL_NS::path_init(std::move(rootPath));

  if (TfGetEnvSetting(CYCLES_LOGGING)) {
    CCL_NS::log_level_set(TfGetEnvSetting(CYCLES_LOGGING_LEVEL));
  }
}

HdCyclesPlugin::~HdCyclesPlugin() {}

#if PXR_VERSION >= 2511
bool HdCyclesPlugin::IsSupported(HdRendererCreateArgs const & /*rendererCreateArgs*/,
                                 std::string * /*reasonWhyNot*/) const
{
  return true;
}
#endif
#if PXR_VERSION < 2608
bool HdCyclesPlugin::IsSupported(bool /*gpuEnabled*/) const
{
  return true;
}
#endif

HdRenderDelegate *HdCyclesPlugin::CreateRenderDelegate()
{
  return CreateRenderDelegate({});
}

#ifdef _WIN32
/* USD frees its last layers with a TBB task while the process exits. The host's thread limit
 * (husk --threads) is gone by then, so TBB may start another thread for the task, which Windows
 * refuses at that point: TBB throws in a destructor and the process aborts after the image was
 * saved. So bring the limit of the last render back from the start of exit() on. */
static void HoldThreadLimitAtExit()
{
  using tbb::global_control;
  static std::atomic<size_t> limit = 0;
  limit = global_control::active_value(global_control::max_allowed_parallelism);
  /* The callbacks of the process: those of std::atexit() run when this library unloads. */
  [[maybe_unused]] static const int registered = _crt_atexit([] {
    /* Never freed: it must outlive the static objects of all libraries. */
    new global_control(global_control::max_allowed_parallelism, limit);
  });
}
#endif

HdRenderDelegate *HdCyclesPlugin::CreateRenderDelegate(const HdRenderSettingsMap &settingsMap)
{
#ifdef _WIN32
  HoldThreadLimitAtExit();
#endif
  return new HD_CYCLES_NS::HdCyclesDelegate(settingsMap);
}

void HdCyclesPlugin::DeleteRenderDelegate(HdRenderDelegate *renderDelegate)
{
  delete renderDelegate;
}

// USD's type system accounts for namespace, so we'd have to register our name as
// HdCycles::HdCyclesPlugin in plugInfo.json, which isn't all that bad for JSON,
// but those colons may cause issues for any USD specific tooling. So just put our
// plugin class in the pxr namespace (which USD's type system will elide).
TF_REGISTRY_FUNCTION(TfType)
{
  HdRendererPluginRegistry::Define<PXR_NS::HdCyclesPlugin>();
#if PXR_VERSION >= 2408
  HdSceneIndexPluginRegistry::Define<PXR_NS::HdCycles_ImplicitSurfaceSceneIndexPlugin>();
#endif
}

#if PXR_VERSION >= 2408
HdSceneIndexBaseRefPtr HdCycles_ImplicitSurfaceSceneIndexPlugin::_AppendSceneIndex(
    const HdSceneIndexBaseRefPtr &inputScene, const HdContainerDataSourceHandle & /*inputArgs*/)
{
  return HD_CYCLES_NS::HdCyclesImplicitMeshSceneIndex::New(inputScene);
}

// Cycles has no implicit surfaces, so turn USD Sphere, Cube, Cone, Cylinder, Capsule and Plane
// into meshes before they reach the render delegate.
TF_REGISTRY_FUNCTION(HdSceneIndexPlugin)
{
  HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
      "Cycles",
      TfToken("HdCycles_ImplicitSurfaceSceneIndexPlugin"),
      nullptr,
      0,
      HdSceneIndexPluginRegistry::InsertionOrderAtStart);

  /* Nor tetrahedral meshes (their surface triangles as a mesh) or NURBS (curves approximated as
   * basis curves, patches as meshes), like Storm. Registered before the procedurals at the start
   * of the phase: after them in the chain, so procedurals can make these too. */
  HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
      "Cycles",
      [](const std::string & /*renderInstanceId*/,
         const HdSceneIndexBaseRefPtr &inputScene,
         const HdContainerDataSourceHandle & /*inputArgs*/) -> HdSceneIndexBaseRefPtr {
        return HdsiNurbsApproximatingSceneIndex::New(
            HdsiTetMeshConversionSceneIndex::New(inputScene));
      },
      nullptr,
      0,
      HdSceneIndexPluginRegistry::InsertionOrderAtStart);

  /* The active UsdRenderPass (husk --pass): husk only makes it the scene globals'
   * activeRenderPassPrim, the render delegate applies its prune, renderVisibility,
   * cameraVisibility and matte collections. After the procedurals, so their prims are in the
   * pass. Then Karma's trace set collections (karma:traceset:<set>). */
  HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
      "Cycles",
      [](const std::string & /*renderInstanceId*/,
         const HdSceneIndexBaseRefPtr &inputScene,
         const HdContainerDataSourceHandle & /*inputArgs*/) -> HdSceneIndexBaseRefPtr {
        return HD_CYCLES_NS::HdCyclesTraceSetSceneIndex::New(
            HD_CYCLES_NS::HdCyclesRenderPassSceneIndex::New(
                HdsiRenderPassPruneSceneIndex::New(inputScene)));
      },
      nullptr,
      0,
      HdSceneIndexPluginRegistry::InsertionOrderAtEnd);

  /* Light prims for the geometry lights, so the light linking below computes their links. */
  HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
      "Cycles",
      [](const std::string & /*renderInstanceId*/,
         const HdSceneIndexBaseRefPtr &inputScene,
         const HdContainerDataSourceHandle & /*inputArgs*/) -> HdSceneIndexBaseRefPtr {
        return HD_CYCLES_NS::HdCyclesGeometryLightSceneIndex::New(inputScene);
      },
      nullptr,
      0,
      HdSceneIndexPluginRegistry::InsertionOrderAtEnd);

  /* Light and shadow linking: categories of the light linking collections on lights, and the
   * categories each geometry prim belongs to. */
  const VtArray<TfToken> lightTypes(HdLightPrimTypeTokens().begin(),
                                    HdLightPrimTypeTokens().end());
  const VtArray<TfToken> geometryTypes = {HdPrimTypeTokens->mesh,
                                          HdPrimTypeTokens->basisCurves,
                                          HdPrimTypeTokens->points,
                                          HdPrimTypeTokens->particleField,
                                          HdPrimTypeTokens->volume};
  HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
      "Cycles",
      [](const std::string & /*renderInstanceId*/,
         const HdSceneIndexBaseRefPtr &inputScene,
         const HdContainerDataSourceHandle &inputArgs) -> HdSceneIndexBaseRefPtr {
        return HdsiLightLinkingSceneIndex::New(inputScene, inputArgs);
      },
      HdRetainedContainerDataSource::New(
          HdsiLightLinkingSceneIndexTokens->lightPrimTypes,
          HdRetainedTypedSampledDataSource<VtArray<TfToken>>::New(lightTypes),
          HdsiLightLinkingSceneIndexTokens->lightFilterPrimTypes,
          HdRetainedTypedSampledDataSource<VtArray<TfToken>>::New(
              VtArray<TfToken>{HdPrimTypeTokens->lightFilter}),
          HdsiLightLinkingSceneIndexTokens->geometryPrimTypes,
          HdRetainedTypedSampledDataSource<VtArray<TfToken>>::New(geometryTypes)),
      0,
      HdSceneIndexPluginRegistry::InsertionOrderAtEnd);

  /* Hydra generative procedurals (hdGp plugins), which USD only resolves for every renderer
   * with HDGP_INCLUDE_DEFAULT_RESOLVER; resolving procedurals twice finds none the second time. */
  HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
      "Cycles",
      [](const std::string & /*renderInstanceId*/,
         const HdSceneIndexBaseRefPtr &inputScene,
         const HdContainerDataSourceHandle & /*inputArgs*/) -> HdSceneIndexBaseRefPtr {
        return HdGpGenerativeProceduralResolvingSceneIndex::New(inputScene);
      },
      nullptr,
      /* Registered after the implicit surfaces at the start of the same phase: first in the
       * chain, so the shapes procedurals make become meshes too. */
      0,
      HdSceneIndexPluginRegistry::InsertionOrderAtStart);

  /* Last in the chain, after every scene index that adds prims, so that the render delegate can
   * have any prim synced again (HdCyclesDelegate::Update), and the velocities of all prims are
   * resolved, also of prims added by procedurals. After it, the prim types the scene index
   * observer owns get renamed (HD_CYCLES_SCENE_INDEX_OBSERVER): the render index then leaves
   * those prims to the observer, and the scene indices before still see their real types. */
  HdSceneIndexPluginRegistry::GetInstance().RegisterSceneIndexForRenderer(
      "Cycles",
      [](const std::string & /*renderInstanceId*/,
         const HdSceneIndexBaseRefPtr &inputScene,
         const HdContainerDataSourceHandle & /*inputArgs*/) -> HdSceneIndexBaseRefPtr {
        return HD_CYCLES_NS::HdCyclesRetypeSceneIndex::New(
            HD_CYCLES_NS::HdCyclesResyncSceneIndex::New(inputScene));
      },
      nullptr,
      1000,
      HdSceneIndexPluginRegistry::InsertionOrderAtEnd);
}
#endif

PXR_NAMESPACE_CLOSE_SCOPE

/* The Cycles Light Mixer panel (Houdini plugin, cycles_lightmixer.py) calls this through ctypes:
 * Houdini's Python cannot set a render delegate's display options. The viewport light mix on /
 * off (1 / 0, -1 keeps it) and its weights string (NULL keeps them). Returns the number of
 * viewport render delegates. */
extern "C" ARCH_EXPORT int HdCyclesSetViewportLightMix(const int enable, const char *weights)
{
  return HD_CYCLES_NS::HdCyclesDelegate::SetViewportLightMix(enable, weights);
}

/* The number of render delegates created so far: the Light Mixer panel sends its mix again when
 * it grows, as a new viewport render starts without it. */
extern "C" ARCH_EXPORT int HdCyclesCreatedDelegates()
{
  return HD_CYCLES_NS::HdCyclesDelegate::CreatedDelegates();
}
