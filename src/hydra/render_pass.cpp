/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/render_pass.h"
#include "hydra/bake.h"
#include "hydra/camera.h"
#include "hydra/geometry.h"
#include "hydra/mesh.h"
#include "hydra/output_driver.h"
#include "hydra/render_buffer.h"
#include "hydra/render_delegate.h"
#include "hydra/session.h"
#include "hydra/si_observer.h"

#ifdef WITH_HYDRA_DISPLAY_DRIVER
#  include "hydra/display_driver.h"
#endif

#include "scene/background.h"
#include "scene/bake.h"
#include "scene/camera.h"
#include "scene/film.h"
#include "scene/geometry.h"
#include "scene/image.h"
#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/object.h"
#include "scene/particles.h"
#include "scene/procedural.h"
#include "scene/scene.h"
#include "scene/scene_attributes.h"
#include "scene/shader.h"
#include "scene/tables.h"

#include "session/session.h"

#include "util/log.h"
#include "util/time.h"

#include <pxr/base/tf/getenv.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/renderPassState.h>
#include <pxr/imaging/hd/utils.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <optional>
#include <tuple>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

/* Compare the resolved dicing camera. Copying the render camera before applying an
 * explicit Dicing Camera can mark sockets modified even when the result is unchanged. */
auto DicingProjection(const Camera *camera)
{
  return std::make_tuple(camera->get_matrix(),
                         camera->get_camera_type(),
                         camera->get_fov(),
                         camera->get_viewplane_left(),
                         camera->get_viewplane_right(),
                         camera->get_viewplane_bottom(),
                         camera->get_viewplane_top(),
                         camera->get_full_width(),
                         camera->get_full_height(),
                         camera->get_nearclip(),
                         camera->get_farclip(),
                         camera->get_offscreen_dicing_scale(),
                         camera->get_intrinsic_motion());
}

/* Point `index` (from 1) of the Halton (2, 3) sequence, in [0, 1). */
float2 HaltonPoint(const unsigned index)
{
  const auto radicalInverse = [](unsigned i, const unsigned base) {
    float result = 0.0f;
    float scale = 1.0f;
    for (; i != 0; i /= base) {
      scale /= float(base);
      result += scale * float(i % base);
    }
    return result;
  };
  return make_float2(radicalInverse(index, 2), radicalInverse(index, 3));
}

/* Names of the modified sockets of a node. */
std::string ModifiedSockets(const Node *node)
{
  std::string result;
  for (const SocketType &socket : node->type->inputs) {
    if (node->socket_is_modified(socket)) {
      result += " " + socket.name.string();
    }
  }
  return result;
}

/* Number of modified nodes, with the first one and its modified sockets. */
template<typename T> std::string ModifiedNodes(const T &nodes)
{
  int count = 0;
  std::string first;
  for (const Node *node : nodes) {
    if (node->is_modified() && count++ == 0) {
      first = " first " + node->name.string() + ":" + ModifiedSockets(node);
    }
  }
  return count ? " (" + std::to_string(count) + first + ")" : std::string();
}

/* HD_CYCLES_DEBUG_RESTART: why the render pass resets the session, in the Cycles log (husk
 * prints it, not TF warnings). Call it before the reset clears the update tags. */
void LogRestart(Scene *scene,
                const bool sceneChanged,
                const bool settingsChanged,
                const bool displayChanged)
{
  std::string parts;
  const auto add = [&](const bool modified, const char *name, const std::string &detail = {}) {
    if (modified) {
      parts += std::string(" ") + name + detail;
    }
  };
  const auto sockets = [](const Node *node) { return " (" + ModifiedSockets(node) + " )"; };
  add(scene->camera->is_modified(), "camera", sockets(scene->camera));
  add(scene->film->is_modified(), "film", sockets(scene->film));
  add(scene->integrator->is_modified(), "integrator", sockets(scene->integrator));
  add(scene->background->is_modified(), "background", sockets(scene->background));
  add(scene->scene_attribute->is_modified(), "scene_attributes");
  add(scene->object_manager->need_update(), "objects", ModifiedNodes(scene->objects));
  add(scene->geometry_manager->need_update(), "geometry", ModifiedNodes(scene->geometry));
  add(scene->light_manager->need_update(), "lights");
  add(scene->shader_manager->need_update(), "shaders", ModifiedNodes(scene->shaders));
  add(scene->image_manager->need_update(), "images");
  add(scene->lookup_tables->need_update(), "lookup_tables");
  add(scene->particle_system_manager->need_update(), "particles");
  add(scene->bake_manager->need_update(), "bake");
  add(scene->procedural_manager->need_update(), "procedurals");
  LOG_WARNING << "HD_CYCLES_DEBUG_RESTART: reset by"
              << (scene->need_reset() ? " need_reset" : "")
              << (sceneChanged ? " sceneChanged" : "") << (settingsChanged ? " settings" : "")
              << (displayChanged ? " display" : "")
              << "; modified:" << (parts.empty() ? std::string(" none") : parts);
}

}  // namespace

HdCyclesRenderPass::HdCyclesRenderPass(HdRenderIndex *index,
                                       const HdRprimCollection &collection,
                                       HdCyclesSession *renderParam)
    : HdRenderPass(index, collection), _renderParam(renderParam)
{
  Session *const session = _renderParam->session;
  // Reset cancel state so session thread can continue rendering
  session->progress.reset();

  _renderParam->resync.Enable();

  session->set_output_driver(make_unique<HdCyclesOutputDriver>(renderParam));

  const auto *const renderDelegate = static_cast<const HdCyclesDelegate *>(
      GetRenderIndex()->GetRenderDelegate());
  if (renderDelegate->IsDisplaySupported()) {
#ifdef WITH_HYDRA_DISPLAY_DRIVER
    session->set_display_driver(
        make_unique<HdCyclesDisplayDriver>(renderParam, renderDelegate->GetHgi()));
#endif
  }
}

HdCyclesRenderPass::~HdCyclesRenderPass()
{
  Session *const session = _renderParam->session;
  session->cancel(true);
}

bool HdCyclesRenderPass::IsConverged() const
{
  /* A batch render that failed (e.g. kernels or OSL shaders the device could not load) never
   * writes its result: it is done, so husk finishes instead of waiting for it forever. */
  const Session *const session = _renderParam->session;
  if (session->params.background && session->progress.get_error()) {
    return true;
  }

  /* Changed settings or re-synced prims restart the render at the next execute, a deferred
   * CommitResources runs at the next sync. */
  if (GetRenderIndex()->GetRenderDelegate()->GetRenderSettingsVersion() != _lastSettingsVersion ||
      _renderParam->resync.IsPending() || _renderParam->sceneChanged || _renderParam->commitDeferred)
  {
    return false;
  }
  if (_syncRunning) {
    return false;
  }
  /* Other passes for the image filter or the deep product, which the next execute makes. */
  if (_renderParam->denoiseAovsChanged || _renderParam->deepChanged) {
    return false;
  }
  /* A click, or the focus box, which the whole image follows at an execute. */
  if (_focusBox != GfVec2i(0) || _renderParam->GetFocus().second != _lastFocusVersion) {
    return false;
  }
  /* New light mix weights, which the next execute shows, and gives to the lights once settled,
   * or the mix turned on or off. */
  if (_renderParam->LightMixPending() || _renderParam->LightMixRestartPending() ||
      _renderParam->lightMixChanged)
  {
    return false;
  }

  /* The viewport does not wait for the AOV bindings lock, which the output driver holds for a
   * whole update. husk does: the final write marks the buffers converged under it, so _Execute
   * cannot see a render that is being written as unconverged and start() it again once done. */
  std::unique_lock<std::recursive_mutex> bindingsLock;
  if (session->params.background) {
    bindingsLock = _renderParam->LockAovBindings();
  }
  return _renderParam->AovBindingsConverged();
}

void HdCyclesRenderPass::_Execute(const HdRenderPassStateSharedPtr &renderPassState,
                                  const TfTokenVector &renderTags)
{
  Scene *const scene = _renderParam->session->scene.get();
  Session *const session = _renderParam->session;

  /* Before the return below: an error also cancels the session. */
  if (session->progress.get_error() && !_errorReported) {
    _errorReported = true;
    TF_RUNTIME_ERROR("Cycles render failed: %s", session->progress.get_error_message().c_str());
  }

  if (session->progress.get_cancel()) {
    return;  // Something went wrong and cannot continue without recreating the session
  }

  /* husk's configuration does not change. */
  if (!session->params.background) {
    static_cast<HdCyclesDelegate *>(GetRenderIndex()->GetRenderDelegate())->RefreshColorConfig();
  }

  if (scene->mutex.try_lock()) {
    auto *const renderDelegate = static_cast<HdCyclesDelegate *>(
        GetRenderIndex()->GetRenderDelegate());
    /* Houdini's viewport can sync on another thread meanwhile. */
    const std::unique_lock<std::recursive_mutex> syncLock = renderDelegate->TryLockSync();
    _syncRunning = !syncLock;
    /* A sync reset the render for its scene changes since the last execute
     * (HD_CYCLES_RESET_AT_SYNC). */
    const bool syncReset = std::exchange(_renderParam->syncReset, false);

    const unsigned int settingsVersion = renderDelegate->GetRenderSettingsVersion();

    // Hydra syncs only the prims of the drawn render tags: hide the others, which keep their
    // Cycles objects (a prim whose purpose became guide, the viewer's purpose toggles). An empty
    // list draws every tag.
    HdRenderIndex *const renderIndex = GetRenderIndex();
    const HdChangeTracker &tracker = renderIndex->GetChangeTracker();
    const unsigned int renderTagVersion = tracker.GetRenderTagVersion();
    if (syncLock && (renderTags != _lastRenderTags || renderTagVersion != _lastRenderTagVersion)) {
      bool tagsDirty = false;
      for (const SdfPath &id : renderIndex->GetRprimIds()) {
        // The render index hands out const prims, the Cycles objects are this delegate's
        if (auto *const prim = dynamic_cast<HdCyclesRenderTagVisibility *>(
                const_cast<HdRprim *>(renderIndex->GetRprim(id))))
        {
          const TfToken tag = renderIndex->GetRenderTag(id);
          tagsDirty |= (tracker.GetRprimDirtyBits(id) & HdChangeTracker::DirtyRenderTag) != 0;
          prim->SetRenderTagVisible(
              scene,
              renderTags.empty() ||
                  std::find(renderTags.begin(), renderTags.end(), tag) != renderTags.end());
        }
      }
      _lastRenderTags = renderTags;
      /* The version rises with the edit, but the next sync reads the new tags: again after it. */
      if (!tagsDirty) {
        _lastRenderTagVersion = renderTagVersion;
      }
      /* The default world is grey or black by the visible emissive objects. No commit follows. */
      _renderParam->UpdateScene();
    }

    // Update requested AOV bindings
    const HdRenderPassAovBindingVector &aovBindings = renderPassState->GetAovBindings();
    const bool bakeChanged = _renderParam->bakeChanged.exchange(false);
    const bool denoiseAovsChanged = _renderParam->denoiseAovsChanged.exchange(false);
    const bool deepChanged = _renderParam->deepChanged.exchange(false);
    /* The light mix turned on or off, or a light group added or renamed while it is on (an edit,
     * which restarts the render anyway). */
    const bool lightMixChanged = _renderParam->lightMixChanged.exchange(false) ||
                                 ((_renderParam->sceneChanged || syncReset ||
                                   scene->need_reset()) &&
                                  _renderParam->LightMixGroupsChanged());
    if (_renderParam->GetAovBindings() != aovBindings ||
        // Need to resync passes when denoising is enabled or disabled to update the pass mode
        // (also of the light groups, which DLSS and the denoiser upscale leave noisy)
        _renderParam->AovDenoiseChanged() ||
        // and for the bake input passes, and the light groups Karma's denoise filter names
        bakeChanged || denoiseAovsChanged || lightMixChanged ||
        // and for the deep output passes
        deepChanged)
    {
      if (_renderParam->SyncAovBindings(aovBindings)) {
        // Every shader writes the primvar AOVs: rebuild the shaders, then export the primvars
        // the geometry did not need before.
        _renderParam->RequestResync(true, true);
        _renderParam->UpdateDefaultSurface();
      }
    }

    /* Texture baking: the bake target among the objects of this sync. */
    const BakeSettings bake = _renderParam->GetBake();
    if (!bake.object.empty() || scene->bake_manager->get_baking()) {
      SetBakeTarget(scene, bake);
      /* Again after scene changes: the version also stamps the sources' ray tracing BVH, which
       * the output driver keeps while it stays the same.
       * shortcut: collection edits on prims outside the render index bump no version; they apply
       * with the next scene change. */
      const unsigned int sceneVersion = renderIndex->GetChangeTracker().GetSceneStateVersion();
      const std::string sources = bake.useSources() ? bake.sources : std::string();
      if (sources != _lastBakeSources || sceneVersion != _lastBakeSourcesVersion) {
        std::vector<std::string> prims;
        if (!sources.empty()) {
          prims = ResolveBakeSources(renderIndex, sources, renderIndex->GetRprimIds());
          /* Collection membership can change without dirtying a hidden prototype. SetBake
           * already requests a resync when the source setting itself changes. */
          if (sources == _lastBakeSources && sources.find(".collection:") != std::string::npos) {
            unsigned int previousVersion;
            if (prims != _renderParam->GetBakeSourcePrims(previousVersion)) {
              _renderParam->RequestResync(false, true);
            }
          }
        }
        _lastBakeSources = sources;
        _lastBakeSourcesVersion = sceneVersion;
        _renderParam->SetBakeSourcePrims(std::move(prims), sceneVersion);
      }
    }

    /* Houdini's Render Region tool sets the data window in the viewport: NDC of the render
     * buffers (y up), clamped to them. */
    GfVec4f region(0.0f, 0.0f, 1.0f, 1.0f);
    if (_renderParam->IsViewport()) {
      const GfVec4f ndc = renderDelegate
                              ->GetRenderSetting(HdCyclesRenderSettingsTokens->dataWindowNDC)
                              .GetWithDefault<GfVec4f>(region);
      const GfVec4f clamped(std::max(ndc[0], 0.0f),
                            std::max(ndc[1], 0.0f),
                            std::min(ndc[2], 1.0f),
                            std::min(ndc[3], 1.0f));
      if (clamped[2] > clamped[0] && clamped[3] > clamped[1]) {
        region = clamped;
      }
    }
    const bool hasRegion = region != GfVec4f(0.0f, 0.0f, 1.0f, 1.0f);

    /* Click-to-focus: a box around the clicked pixel renders first, until it has the samples of
     * a quick preview (or is done), then the whole region again. Cycles renders all pixels at
     * once, so it cannot render the clicked area first within one render like Karma's buckets.
     * The box's samples are not kept. */
    const auto [focusPixel, focusVersion] = _renderParam->GetFocus();
    bool focus = _focusBox != GfVec2i(0);
    if (focusVersion != _lastFocusVersion) {
      _lastFocusVersion = focusVersion;
      focus = _renderParam->IsViewport() && focusPixel.x >= 0 && focusPixel.y >= 0;
      _renderParam->SetWrittenSamples(make_int2(0, 0), 0);  // Not the last box's
    }
    else if (focus) {
      const auto [writtenSize, writtenSamples] = _renderParam->GetWrittenSamples();
      focus = !_renderParam->AovBindingsConverged() &&
              !(writtenSize.x == _focusBox[0] && writtenSize.y == _focusBox[1] &&
                writtenSamples >= std::min(16, session->params.samples));
    }
    _focusBox = GfVec2i(0);

    bool displayChanged = false;
    if (renderDelegate->IsDisplaySupported()) {
      /* The display driver draws the first requested color AOV into an OpenGL texture. Houdini
       * draws the environment map of a dome light over AOVs given as textures (its viewport
       * shows only the dome then), so with a dome light the output driver writes that AOV
       * like the others, as Houdini expects from Karma. Houdini also composites a color texture
       * without the depth AOV (light guides and the grid drawn over the render), so with depth
       * bound the output driver writes both. A Render Region or focus box goes there too: the
       * display driver draws only a render of the whole buffer. So does the light mix, which
       * adds the light group passes to it. */
      // From the render index: the scene's light state lags one reset behind
      const HdCyclesSceneIndexObserver *observer = renderDelegate->GetSceneIndexObserver();
      if (syncLock) {
        _hasDomeLight = !GetRenderIndex()
                             ->GetSprimSubtree(HdPrimTypeTokens->domeLight,
                                               SdfPath::AbsoluteRootPath())
                             .empty() ||
                        (observer && !observer->GetPaths(HdPrimTypeTokens->domeLight).empty());
      }
      const bool hasDepthAov = std::any_of(
          aovBindings.begin(), aovBindings.end(), [](const HdRenderPassAovBinding &aovBinding) {
            return aovBinding.aovName == HdAovTokens->depth && aovBinding.renderBuffer;
          });
      HdRenderPassAovBinding displayAovBinding;
      if (!aovBindings.empty() && aovBindings.front().aovName == HdAovTokens->color &&
          aovBindings.front().renderBuffer && !_hasDomeLight && !hasDepthAov && !hasRegion &&
          !focus && !_renderParam->lightMixActive)
      {
        displayAovBinding = aovBindings.front();
      }
      const HdRenderPassAovBinding previous = _renderParam->GetDisplayAovBinding();
      if (displayAovBinding != previous) {
        if (auto *const renderBuffer = static_cast<HdCyclesRenderBuffer *>(previous.renderBuffer))
        {
          renderBuffer->SetResource(VtValue());
        }
        _renderParam->SetDisplayAovBinding(displayAovBinding);
        // The new target got none of the updates so far (black once the render converged)
        displayChanged = true;
      }
    }

    /* A final render whose render settings camera does not exist (husk then sends none) looked
     * through an identity view with inverted clipping: every image and AOV black. Like Karma,
     * render through a camera of the scene instead (the first by path), with a warning. Decals are
     * projected by cameras too, but never rendered through in final renders. */
    const auto isDecal = [](const HdSprim *camera) {
      return camera && static_cast<const HdCyclesCamera *>(camera)->IsDecal();
    };
    if (!_renderParam->IsViewport() &&
        (!renderPassState->GetCamera() || isDecal(renderPassState->GetCamera())))
    {
      SdfPathVector cameras = renderIndex->GetSprimSubtree(HdPrimTypeTokens->camera,
                                                           SdfPath::AbsoluteRootPath());
      std::erase_if(cameras, [&](const SdfPath &path) {
        return isDecal(renderIndex->GetSprim(HdPrimTypeTokens->camera, path));
      });
      if (!cameras.empty()) {
        const std::string message = std::string("The render camera ") +
                                    (renderPassState->GetCamera() ? "is a decal" :
                                                                    "does not exist") +
                                    ": rendering through " + cameras.front().GetString();
        renderPassState->SetCamera(static_cast<const HdCamera *>(
            renderIndex->GetSprim(HdPrimTypeTokens->camera, cameras.front())));
        if (_renderParam->AddMaterialWarning("Render camera", message, message)) {
          TF_WARN("%s", message.c_str());
          /* husk hides TF warnings, the Cycles log reaches its output. */
          LOG_WARNING << message;
        }
      }
    }

    // Update camera dimensions to the viewport size
    CameraUtilFraming framing = renderPassState->GetFraming();
    // husk passes no framing: its viewport is the data window (dataWindowNDC) inside the render
    // settings resolution, in OpenGL's convention (y up), and the render buffers have its size.
    const GfVec2i resolution = renderDelegate
                                   ->GetRenderSetting(HdCyclesRenderSettingsTokens->resolution)
                                   .GetWithDefault<GfVec2i>(GfVec2i(0));
    if (!framing.IsValid() && !_renderParam->IsViewport() && resolution[0] > 0 &&
        resolution[1] > 0)
    {
      const GfVec4f vp = renderPassState->GetViewport();
      if (vp[2] > 0.0f && vp[3] > 0.0f) {
        const GfVec2i size{int(vp[2]), int(vp[3])};
        framing = CameraUtilFraming(
            GfRange2f(GfVec2f(0.0f), GfVec2f(resolution)),
            GfRect2i(GfVec2i(int(vp[0]), resolution[1] - int(vp[1]) - size[1]), size[0], size[1]),
            renderDelegate->GetRenderSetting(HdCyclesRenderSettingsTokens->pixelAspectRatio)
                .GetWithDefault<float>(1.0f));
      }
    }

    float aspectRatio = 0.0f;
    if (!framing.IsValid()) {
      const GfVec4f vp = renderPassState->GetViewport();
      GfVec2i size(static_cast<int>(vp[2]), static_cast<int>(vp[3]));

      // The render buffers can have a different size than the viewport. Houdini binds buffers
      // the size of the whole viewer while looking through a camera, sets the viewport to the
      // size of the camera gate, and stretches the buffers over the gate. Render at the buffer
      // size, since the display only draws into a buffer of the same size as the render, with
      // the camera window conformed to the aspect ratio of the viewport.
      for (const HdRenderPassAovBinding &aovBinding : aovBindings) {
        if (aovBinding.renderBuffer && aovBinding.renderBuffer->GetWidth() != 0 &&
            aovBinding.renderBuffer->GetHeight() != 0)
        {
          const GfVec2i bufferSize(int(aovBinding.renderBuffer->GetWidth()),
                                   int(aovBinding.renderBuffer->GetHeight()));
          if (bufferSize != size && vp[2] > 0.0f && vp[3] > 0.0f) {
            aspectRatio = vp[2] / vp[3];
            size = bufferSize;
          }
          break;
        }
      }

      // The Render Region's pixels, y down like the framing's windows
      GfRect2i dataWindow(GfVec2i(0), size[0], size[1]);
      if (hasRegion && size[0] > 0 && size[1] > 0) {
        const int x0 = int(std::floor(region[0] * size[0]));
        const int x1 = std::max(int(std::ceil(region[2] * size[0])), x0 + 1);
        const int y0 = int(std::floor((1.0f - region[3]) * size[1]));
        const int y1 = std::max(int(std::ceil((1.0f - region[1]) * size[1])), y0 + 1);
        dataWindow = GfRect2i(GfVec2i(x0, y0), x1 - x0, y1 - y0);
      }
      // The focus box: half the region's width and height around the click, inside the region
      if (focus && size[0] > 0 && size[1] > 0) {
        _focusBox = GfVec2i(std::max(dataWindow.GetWidth() / 2, 1),
                            std::max(dataWindow.GetHeight() / 2, 1));
        const int x = std::clamp(focusPixel.x - _focusBox[0] / 2,
                                 dataWindow.GetMinX(),
                                 dataWindow.GetMaxX() + 1 - _focusBox[0]);
        const int y = std::clamp(size[1] - 1 - focusPixel.y - _focusBox[1] / 2,
                                 dataWindow.GetMinY(),
                                 dataWindow.GetMaxY() + 1 - _focusBox[1]);
        dataWindow = GfRect2i(GfVec2i(x, y), _focusBox[0], _focusBox[1]);
      }
      framing = CameraUtilFraming(GfRange2f(GfVec2f(0.0f), GfVec2f(size)), dataWindow, 1.0f);
    }
    else {
      // The camera window is conformed to the display window, with non-square pixels
      aspectRatio = framing.pixelAspectRatio * framing.displayWindow.GetSize()[0] /
                    framing.displayWindow.GetSize()[1];
    }

    // The camera spans the display window, the render covers the data window (crop) inside it
    const GfVec2i displaySize(int(framing.displayWindow.GetSize()[0]),
                              int(framing.displayWindow.GetSize()[1]));
    scene->camera->set_full_width(displaySize[0]);
    scene->camera->set_full_height(displaySize[1]);

    float exposureScale = 1.0f;
    if (const auto *const camera = static_cast<const HdCyclesCamera *>(
            renderPassState->GetCamera()))
    {
      // husk sends the render settings' aspectRatioConformPolicy as a setting, unless the host
      // overrides the window policy of the camera
      CameraUtilConformWindowPolicy windowPolicy = renderPassState->GetWindowPolicy();
      const VtValue conform = renderDelegate->GetRenderSetting(
          HdCyclesRenderSettingsTokens->aspectRatioConformPolicy);
      if (!renderPassState->GetOverrideWindowPolicy() && !_renderParam->IsViewport()) {
        const TfToken policy = conform.IsHolding<TfToken>() ?
                                   conform.UncheckedGet<TfToken>() :
                                   TfToken(conform.GetWithDefault<std::string>(""));
        if (!policy.IsEmpty()) {
          windowPolicy = HdUtils::ToConformWindowPolicy(policy);
        }
      }
      camera->ApplyCameraSettings(_renderParam, scene->camera, windowPolicy, aspectRatio);
      exposureScale = camera->GetExposureScale();
      if (camera->UseLensShaderChanged(GetRenderIndex()->GetTerminalSceneIndex())) {
        _renderParam->DeferSync(camera->GetId(), HdPrimTypeTokens->camera);
      }
    }
    else {
      HdCyclesCamera::ApplyCameraSettings(_renderParam,
                                          renderPassState->GetWorldToViewMatrix(),
                                          renderPassState->GetProjectionMatrix(),
                                          renderPassState->GetClipPlanes(),
                                          scene->camera,
                                          aspectRatio);
    }

    scene->film->set_exposure(_renderParam->GetFilmExposure() * exposureScale);

    /* Another camera prim is a cut: DLSS drops the history of the previous view. A pass without
     * a camera prim is not one: it keeps the last camera, so a host that sends one in between
     * does not reset every frame. */
    bool cameraCut = false;
    if (const HdCamera *const passCamera = renderPassState->GetCamera()) {
      if (passCamera->GetId() != _lastCameraId) {
        cameraCut = !_lastCameraId.IsEmpty();
        _lastCameraId = passCamera->GetId();
        ++scene->integrator->denoise_history_id;
      }
    }
    /* OptiX temporal denoising and DLSS in final renders: the frame whose result the denoiser
     * keeps for the next one. With motion blur the motion vectors come from the shutter. */
    const bool dlssFinal = _renderParam->UseDlssFinal();
    /* Not with DLSS Super Resolution: it upscales the image of OptiX, temporal only when asked. */
    scene->integrator->denoise_temporal = _renderParam->UseTemporalDenoise() ||
                                          (dlssFinal && scene->integrator->get_denoiser_type() ==
                                                            DENOISER_DLSS);
    scene->integrator->denoise_frame = _renderParam->temporalDenoiseBetweenFrames ?
                                           INT_MIN :
                                           int(_renderParam->temporalDenoiseFrame);
    /* DLSS upscaling a final render: every sample of a frame at one sub-pixel offset, which
     * moves from frame to frame (Halton, 8 x factor^2 phases as NVIDIA advises) so DLSS gathers
     * the detail of the full resolution over the sequence. From the frame number, so a frame
     * renders the same alone. The viewport jitters every sample (Integrator::device_update). */
    if (!_renderParam->IsViewport()) {
      Integrator *const integrator = scene->integrator;
      const float factor = integrator->get_denoiser_upscale_factor();
      const bool jitter = dlssFinal && factor != 1.0f;
      if (jitter) {
        const int64_t phases = int64_t(std::ceil(8.0f * factor * factor));
        const int frame = _renderParam->temporalDenoiseFrame == INT_MIN ?
                              0 :
                              int(_renderParam->temporalDenoiseFrame);
        /* Same convention as the viewport's: the pixel centre is at +0.5. */
        const float2 offset = HaltonPoint(unsigned(1 + (frame % phases + phases) % phases)) -
                              make_float2(0.5f, 0.5f);
        array<float> sample(2);
        sample[0] = offset.x;
        sample[1] = offset.y;
        integrator->set_custom_pixel_jitter_sample(sample);
      }
      integrator->set_use_pixel_jitter(jitter);
      integrator->set_use_custom_pixel_jitter_sample(jitter);
      /* Final Upscale Filter: a point at the offset (default), or the pixel filter around it. */
      const VtValue filter = renderDelegate->GetRenderSetting(
          HdCyclesRenderSettingsTokens->denoisingDlssFinalUpscaleFilter);
      integrator->custom_pixel_jitter_filter =
          (filter.IsHolding<TfToken>() ? filter.UncheckedGet<TfToken>().GetString() :
                                         filter.GetWithDefault<std::string>("")) == "pixel_filter";
    }
    /* The interactive motion pass moves the camera from motion[0]: after a cut that is the other
     * camera, after motion blur a shutter sample. Start without camera motion then. */
    const bool interactiveMotion = scene->need_motion() == Scene::MOTION_PASS_INTERACTIVE;
    if (interactiveMotion && (cameraCut || !_lastInteractiveMotion)) {
      array<Transform> motion(2);
      motion[0] = motion[1] = scene->camera->get_matrix();
      scene->camera->set_motion(motion);
      scene->camera->set_fov_pre(scene->camera->get_fov());
    }
    _lastInteractiveMotion = interactiveMotion;

    /* Adaptive subdivision dices in pixels of the render camera, like Blender's default dicing
     * camera, or of the Dicing Camera setting's camera (with the render resolution). Only
     * tessellation reads it, so changes do not restart the render. Frozen, edits in the viewport
     * dice for the camera of before, so their triangles stay the same while the camera moves. */
    std::optional<decltype(DicingProjection(scene->dicing_camera))> previousProjection;
    if (HdCyclesMesh::RediceEnabled() && !_renderParam->IsViewport() &&
        _renderParam->dicingCameraSet)
    {
      previousProjection = DicingProjection(scene->dicing_camera);
    }
    if (!(_renderParam->IsViewport() && _renderParam->GetDicing().previewFreeze &&
          _renderParam->dicingCameraSet))
    {
      for (const SocketType &socket : scene->camera->type->inputs) {
        // Setting an array takes it from the camera; dicing needs none (motion, shutter curve)
        if (!socket.is_array()) {
          scene->dicing_camera->set_value(socket, *scene->camera, socket);
        }
      }
      // Dice for the most zoomed-in focal sample; a copy, because the setter takes the array. This
      // also clears samples a Dicing Camera prim left when it is no longer set.
      array<float> intrinsicMotion = scene->camera->get_intrinsic_motion();
      scene->dicing_camera->set_intrinsic_motion(intrinsicMotion);
      const std::string &dicingCameraPath = _renderParam->GetDicing().camera;
      if (!dicingCameraPath.empty() && SdfPath::IsValidPathString(dicingCameraPath)) {
        if (const auto *const dicingCamera = static_cast<const HdCyclesCamera *>(
                GetRenderIndex()->GetSprim(HdPrimTypeTokens->camera, SdfPath(dicingCameraPath))))
        {
          dicingCamera->ApplyCameraSettings(
              _renderParam, scene->dicing_camera, CameraUtilFit, aspectRatio);
        }
      }
      _renderParam->dicingCameraSet = true;
    }
    scene->dicing_camera->set_offscreen_dicing_scale(_renderParam->GetDicing().offscreenScale);
    if (previousProjection && *previousProjection != DicingProjection(scene->dicing_camera)) {
      HdCyclesMesh::RediceForCamera(scene);
    }

    _renderParam->SetProjectionMatrix(renderPassState->GetProjectionMatrix());
    HdCyclesSession::RenderCamera renderCamera;
    renderCamera.perspective = scene->camera->get_camera_type() == CAMERA_PERSPECTIVE;
    renderCamera.nearclip = scene->camera->get_nearclip();
    renderCamera.farclip = scene->camera->get_farclip();
    renderCamera.worldToCamera = renderPassState->GetWorldToViewMatrix();
    if (const auto shutter = _renderParam->GetShutterSetting()) {
      renderCamera.shutterOpen = shutter->first;
      renderCamera.shutterClose = shutter->second;
    }
    else if (const HdCamera *const camera = renderPassState->GetCamera()) {
      renderCamera.shutterOpen = float(camera->GetShutterOpen());
      renderCamera.shutterClose = float(camera->GetShutterClose());
    }
    if (const HdCamera *const camera = renderPassState->GetCamera()) {
      renderCamera.path = camera->GetId();
    }
    _renderParam->SetRenderCamera(renderCamera);

    /* Light mix weights that settled: the lights sync them, and the render restarts after. Mix
     * off: the lights back to their own strength. */
    if (_renderParam->GetLightMix() ? _renderParam->ApplyLightMixScene(scene) :
                                      _renderParam->ClearLightMixScene())
    {
      renderDelegate->ResyncLights();
      _renderParam->ResyncWorldMaterials();
    }

    // Reset session if the session, scene, camera or AOV bindings changed. The session thread may
    // have updated the scene since the sync changed it (sceneChanged).
    const bool sceneChanged = _renderParam->sceneChanged.exchange(false);
    /* The session thread loads kernels with the scene unlocked, the update tags it applies still
     * set: no new change. Resetting for them restarted the render at every redraw until the
     * kernels loaded (minutes for the first OptiX shader raytrace kernel, e.g. outlines). The
     * update applies the changes of this execute again after loading. The first three restarts of
     * a load still happen: without them at the viewport start (a short load of cached kernels)
     * Houdini did not report edits of the COPs of op: images (houdini:cop_texture_changed). */
    bool needReset = scene->need_reset();
    bool deferredForKernels = false;
    if (!scene->loading_kernels) {
      _kernelLoadResets = 0;
    }
    else if (needReset && ++_kernelLoadResets > 3) {
      scene->scene_updated_while_loading_kernels = true;
      needReset = false;
      deferredForKernels = true;
    }
    /* The light mix on or off also from the Cycles Light Mixer panel, which bumps no settings
     * version. */
    bool reset = needReset || sceneChanged || settingsVersion != _lastSettingsVersion ||
                 displayChanged || framing.dataWindow != _lastDataWindow || lightMixChanged;
    const bool checkSyncReset = syncReset && !reset;
    /* Apply camera changes even when the update will finish after kernel loading. The scene
     * stays locked through the reset, so one culling pass covers all overlapping reasons. */
    const bool cameraDependentsUpdated = deferredForKernels || checkSyncReset;
    if (cameraDependentsUpdated) {
      _renderParam->CullObjects(scene);
      _renderParam->UpdateHeadlight(scene);
    }
    if (checkSyncReset) {
      /* A sync already restarted the render. Check for changes from culling or the headlight. */
      _renderParam->LightMixSceneRendered();
      reset = scene->need_reset();
    }
    if (reset) {
      static const bool debugRestart = TfGetenvBool("HD_CYCLES_DEBUG_RESTART", false);
      if (debugRestart) {
        LogRestart(
            scene, sceneChanged, settingsVersion != _lastSettingsVersion, displayChanged);
      }
      _lastSettingsVersion = settingsVersion;
      _lastDataWindow = framing.dataWindow;

      /* HD_CYCLES_TIMING_LOCK: how long the render went on after a sync changed the scene. */
      static const bool timeLock = TfGetenvBool("HD_CYCLES_TIMING_LOCK", false);
      if (timeLock && _renderParam->sceneChangedTime != 0.0) {
        printf("hdCycles timing: reset %.3f ms after the sync changed the scene\n",
               (time_dt() - _renderParam->sceneChangedTime) * 1000.0);
      }
      _renderParam->sceneChangedTime = 0.0;

      /* The scene stays locked through the reset. A kernel load or sync check above may
       * already have applied this camera to object visibility and the headlight. */
      if (!cameraDependentsUpdated) {
        _renderParam->CullObjects(scene);
        _renderParam->UpdateHeadlight(scene);
      }

      // Reset convergence state of all render buffers
      _renderParam->ResetConverged();
      _renderParam->LightMixSceneRendered();

      // The buffer holds the data window, placed at its offset in the camera's raster (the
      // display window). The window is the whole buffer: Cycles' window is the part of the
      // buffer that is not overscan.
      BufferParams buffer_params;
      buffer_params.full_x = framing.dataWindow.GetMinX() -
                             static_cast<int>(framing.displayWindow.GetMin()[0]);
      // Cycles' raster y goes up, the windows' y goes down
      buffer_params.full_y = displaySize[1] - framing.dataWindow.GetHeight() -
                             (framing.dataWindow.GetMinY() -
                              static_cast<int>(framing.displayWindow.GetMin()[1]));
      buffer_params.full_width = displaySize[0];
      buffer_params.full_height = displaySize[1];

      buffer_params.window_x = 0;
      buffer_params.window_y = 0;
      buffer_params.window_width = framing.dataWindow.GetWidth();
      buffer_params.window_height = framing.dataWindow.GetHeight();

      buffer_params.width = buffer_params.window_width;
      buffer_params.height = buffer_params.window_height;

      _renderParam->SetRenderWindow({make_int2(buffer_params.full_x, buffer_params.full_y),
                                     make_int2(displaySize[0], displaySize[1]),
                                     _renderParam->IsViewport()});

      // A checkpoint product's interval, and the file to resume from, before the reset applies them
      if (session->params.background) {
        _renderParam->UpdateCheckpoint(renderDelegate->GetCheckpointSettings());
      }
      session->reset(session->params, buffer_params);
      if (_renderParam->IsViewport()) {
        _renderParam->syncResetBuffer = buffer_params;
      }
      // Background sessions do not restart the clock at a reset (total time per husk frame)
      if (session->params.background) {
        session->progress.set_start_time();
      }
    }

    scene->mutex.unlock();

    /* New light mix weights without a restart: the shown image again from the last passes read.
     * While the output driver writes, it applies them itself. */
    if (_renderParam->LightMixPending()) {
      const auto bindingsLock = _renderParam->TryLockAovBindings();
      if (bindingsLock.owns_lock()) {
        WriteLightMix(_renderParam);
      }
    }

    // Start Cycles render thread if not already running. A background session's thread stops
    // when the render is done: start it again only until the new render is done (restarting a
    // finished one resets its progress). Not just at the reset: the thread may have been
    // finishing the previous render then.
    if (!session->params.background || reset || !IsConverged()) {
      session->start();
    }

    renderDelegate->SendResync();
  }

  session->draw();
}

void HdCyclesRenderPass::_MarkCollectionDirty() {}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
