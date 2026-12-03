/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/output_driver.h"
#include "hydra/bake.h"
#include "hydra/render_buffer.h"
#include "hydra/session.h"
#include "integrator/path_trace_tile.h"

#include "scene/pass.h"
#include "scene/scene.h"
#include "session/session.h"
#include "util/time.h"

#include <algorithm>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

/* Cycles writes the distance along the camera axis (1e10 for background), which is the viewport's
 * "linear" depth style (UsdRenderers.json), Karma's: Houdini projects it with its own (also
 * reverse-Z) projection for the composite, tumble pivot and picking. Background is 0 there. */
void convert_depth(float *depth, const size_t num_pixels)
{
  for (size_t i = 0; i < num_pixels; ++i) {
    if (depth[i] >= 1e9f) {
      depth[i] = 0.0f;
    }
  }
}

// Karma's sample count render var
const TfToken kPixelSamples("ray:pixelsamples");
// Karma's motion vectors, from the Cycles motion pass
const TfToken kMotionVector("ray:motionvector");
// Karma's camera distance to the hit, from the Light Path node's Ray Length
const TfToken kHitDist("ray:hitdist");
// Karma's ID render vars: the ID AOVs hold the ID + 1, 0 for the background
const TfToken kKarmaPrimId("ray:primid");
const TfToken kKarmaObjectId("ray:objectid");
// Karma's element: the polygon index like ray:primid (its AOV), but 0 for curves and background
const TfToken kKarmaElement("ray:element");

/* Cycles starts camera rays on the near clip plane (kernel/camera/camera.h), so its Ray Length
 * is from there, Karma's ray:hitdist from the camera: add the distance to the near plane along
 * the pixel's ray. near / cos for perspective cameras (the ray through the pixel centre, from
 * the projection), near for orthographic and panoramic ones. Pixels without
 * a hit (0) stay 0. The NDC are of the camera's raster, in which a crop or Render Region lies at
 * the window's offset. shortcut: the lens offset of depth of field is ignored; take it from the
 * Cycles camera if a render needs it. */
void add_near_clip(float *data,
                   const OutputDriver::Tile &tile,
                   const size_t channels,
                   const HdCyclesSession::RenderCamera &camera,
                   const HdCyclesSession::RenderWindow &window,
                   const GfMatrix4d &projection)
{
  const GfMatrix4d inverse = projection.GetInverse();
  const bool hasWindow = window.size.x > 0 && window.size.y > 0;
  const int2 origin = hasWindow ? window.offset + tile.offset : tile.offset;
  const int2 full = hasWindow ? window.size : tile.full_size;
  for (int y = 0; y < tile.size.y; ++y) {
    for (int x = 0; x < tile.size.x; ++x) {
      float offset = camera.nearclip;
      if (camera.perspective) {
        const double ndcX = (origin.x + x + 0.5) / full.x * 2.0 - 1.0;
        const double ndcY = (origin.y + y + 0.5) / full.y * 2.0 - 1.0;
        /* Point on the near plane in view space, which looks down -Z. */
        const GfVec3d p = inverse.Transform(GfVec3d(ndcX, ndcY, -1.0));
        const double length = p.GetLength();
        const double cosine = length > 0.0 ? -p[2] / length : 1.0;
        offset = cosine > 0.0 ? float(camera.nearclip / cosine) : camera.nearclip;
      }
      float *pixel = data + (size_t(y) * tile.size.x + x) * channels;
      for (size_t c = 0; c < std::min<size_t>(channels, 3); ++c) {
        if (pixel[c] > 0.0f) {
          pixel[c] += offset;
        }
      }
    }
  }
}

/* Cycles' motion pass (motion blur off) holds xy = raster(t - 1) - raster(t) and
 * zw = raster(t) - raster(t + 1) in pixels, y up. Karma's motion vector is the raster
 * displacement from shutter open to close (frames), z 0: with g(s) = raster(t + s) - raster(t)
 * from the linear motion between the frames, g(close) - g(open). In place, 4 to `channels`. */
void convert_motion_vector(float *data,
                           const size_t num_pixels,
                           const size_t channels,
                           const float open,
                           const float close)
{
  for (size_t i = 0; i < num_pixels; ++i) {
    const float *in = data + i * 4;
    const auto g = [in](const float s, const int c) {
      return s >= 0.0f ? -s * in[c + 2] : -s * in[c];
    };
    const float mv[2] = {g(close, 0) - g(open, 0), g(close, 1) - g(open, 1)};
    float *out = data + i * channels;
    for (size_t c = 0; c < channels; ++c) {
      out[c] = c < 2 ? mv[c] : 0.0f;
    }
  }
}

}  // namespace

HdCyclesOutputDriver::HdCyclesOutputDriver(HdCyclesSession *renderParam)
    : _renderParam(renderParam)
{
}

void HdCyclesOutputDriver::write_render_tile(const Tile &tile)
{
  const auto bindingsLock = _renderParam->LockAovBindings();
  const unsigned int resets = _renderParam->GetConvergedResets();
  update_render_buffers(tile, true);

  // Update convergence state of all render buffers, unless the render pass reset meanwhile
  _renderParam->MarkConverged(resets);

  // A finished render no longer needs its checkpoint; a canceled one writes its tile too
  if (!_renderParam->session->progress.get_cancel() &&
      !_renderParam->session->progress.get_error() &&
      _renderParam->GetConvergedResets() == resets)
  {
    _renderParam->RemoveCheckpoint();
  }
}

void HdCyclesOutputDriver::convert_units(const HdRenderPassAovBinding &aovBinding,
                                         const Tile &tile,
                                         float *data,
                                         const size_t num_pixels,
                                         const size_t channels) const
{
  if (aovBinding.aovName == HdAovTokens->depth && channels == 1 && _renderParam->IsViewport()) {
    convert_depth(data, num_pixels);
  }
  else if ((HdCyclesSession::GetAovSourceName(aovBinding) == kKarmaPrimId ||
            HdCyclesSession::GetAovSourceName(aovBinding) == kKarmaObjectId) &&
           aovBinding.renderBuffer && aovBinding.renderBuffer->GetFormat() != HdFormatInt32)
  {
    /* The Karma LOP writes them to float images (dataType int, format float): the ID itself and
     * -1 for the background, as integer buffers get it (IdConversion). */
    for (size_t i = 0; i < num_pixels * channels; ++i) {
      data[i] = std::round(data[i]) - 1.0f;
    }
  }
  else if (HdCyclesSession::GetAovSourceName(aovBinding) == kKarmaElement) {
    for (size_t i = 0; i < num_pixels * channels; ++i) {
      data[i] = std::max(std::round(data[i]) - 1.0f, 0.0f);
    }
  }
  else if (HdCyclesSession::GetAovSourceName(aovBinding) == kHitDist) {
    add_near_clip(data,
                  tile,
                  channels,
                  _renderParam->GetRenderCamera(),
                  _renderParam->GetRenderWindow(),
                  _renderParam->GetProjectionMatrix());
  }
  else if (HdCyclesSession::IsHoldoutShadow(aovBinding)) {
    /* Karma's holdout shadow is the occluded fraction of the light, Cycles' shadow catcher pass
     * the unoccluded one (1 off catchers, above 1 with light from CG objects). */
    for (size_t i = 0; i < num_pixels; ++i) {
      for (size_t c = 0; c < std::min<size_t>(channels, 3); ++c) {
        data[i * channels + c] = std::max(0.0f, 1.0f - data[i * channels + c]);
      }
    }
  }
  else if (HdCyclesSession::GetAovSourceName(aovBinding) == kPixelSamples) {
    /* Cycles' sample count pass is the fraction of the samples rendered, Karma's the count:
     * times the samples the tile's passes are divided by. (The session progress lags one work
     * behind the tile written: husk's final tile read 1 sample.) */
    const PathTraceTile *const pathTraceTile = dynamic_cast<const PathTraceTile *>(&tile);
    const float samples = float(pathTraceTile ?
                                    pathTraceTile->get_num_samples() :
                                    _renderParam->session->progress.get_current_sample());
    for (size_t i = 0; i < num_pixels * channels; ++i) {
      data[i] = std::round(data[i] * samples);
    }
  }
}

bool HdCyclesOutputDriver::read_render_tile(const Tile &tile)
{
  /* Cycles renders without the scene lock, which Hydra holds while it resets the session (and
   * so waits for this render to stop): copy the bake target when the lock is free, otherwise
   * use the last copy of it. */
  Scene *const scene = _renderParam->session->scene.get();
  const BakeSettings bake = _renderParam->GetBake();
  std::unique_lock<thread_mutex> sceneLock(scene->mutex, std::try_to_lock);
  if (sceneLock.owns_lock()) {
    std::shared_ptr<const BakeSources> previousSources;
    {
      const std::lock_guard<std::mutex> lock(_bakeMeshMutex);
      previousSources = _bakeMesh.sources;
    }
    unsigned int sourcesVersion = 0;
    const std::vector<std::string> sourcePrims = _renderParam->GetBakeSourcePrims(sourcesVersion);
    BakeMesh mesh = SnapshotBakeMesh(scene, bake, sourcePrims, sourcesVersion, previousSources);
    sceneLock.unlock();
    const std::lock_guard<std::mutex> lock(_bakeMeshMutex);
    _bakeMesh = std::move(mesh);
    _bakeMeshSettings = bake;
  }
  const std::lock_guard<std::mutex> lock(_bakeMeshMutex);
  static const BakeMesh noMesh;
  return FillBakeTile(
      _bakeMeshSettings == bake && BakeMeshCurrent(_bakeMesh, scene) ? _bakeMesh : noMesh, tile);
}

bool HdCyclesOutputDriver::update_render_tile(const Tile &tile)
{
  update_render_buffers(tile, false);
  return true;
}

void HdCyclesOutputDriver::update_render_buffers(const Tile &tile, const bool final)
{
  // The bound render buffers stay alive and bound while this writes them
  const auto bindingsLock = _renderParam->LockAovBindings();
  std::vector<float> pixels;

  // The Cycles display driver updates the display AOV texture while rendering. Until its texture
  // holds an image (no GL context yet, render done before the first upload) the buffer gets the
  // updates. The final image also goes to the buffer, which Houdini reads for slap comps and
  // snapshots.
  const HdRenderPassAovBinding displayAovBinding = _renderParam->GetDisplayAovBinding();
  const auto *const displayBuffer = static_cast<HdCyclesRenderBuffer *>(
      displayAovBinding.renderBuffer);
  const bool skipDisplayAov = !final && displayBuffer && displayBuffer->HasResource();
  /* A viewport Render Region goes to its place in the buffers. */
  const HdCyclesSession::RenderWindow window = _renderParam->GetRenderWindow();
  const int2 offset = window.inBuffers ? window.offset + tile.offset : tile.offset;
  {
    const PathTraceTile *const pathTraceTile = dynamic_cast<const PathTraceTile *>(&tile);
    _renderParam->SetWrittenSamples(tile.full_size,
                                    pathTraceTile ?
                                        pathTraceTile->get_num_samples() :
                                        _renderParam->session->progress.get_current_sample());
  }
  /* With a dome light or a depth AOV the shown color AOV comes here instead of the display driver
   * (HdCyclesRenderPass::_Execute): it is written on every update, and depth too, which Houdini
   * may draw a buffer render with (its dome, handles and grid). The others as below. */
  const HdRenderPassAovBindingVector &aovBindings = _renderParam->GetAovBindings();
  const bool domeColor = !displayBuffer && !aovBindings.empty() &&
                         aovBindings.front().aovName == HdAovTokens->color &&
                         aovBindings.front().renderBuffer;

  /* The Houdini viewport reads the AOVs it does not display only on demand: depth for the tumble
   * pivot, IDs for picking, slap comp inputs. Reading them back takes 30-50 ms per update of a 2K
   * render, longer than the path tracing between the first updates after a reset. Depth and IDs
   * are final after the first sample, so update them once the render ran for 0.25 s (camera
   * changes of a tumble come faster, so tumbling does not wait for them), then at most once a
   * second. The final update writes all of them. */
  bool skipOtherAovs = false;
  if (!final && (skipDisplayAov || domeColor) && _renderParam->IsViewport()) {
    double totalTime, renderTime;
    _renderParam->session->progress.get_time(totalTime, renderTime);
    const double time = time_dt();
    const bool updatedSinceReset = time - _aovsUpdateTime <= renderTime;
    if (renderTime < 0.25 || (updatedSinceReset && time - _aovsUpdateTime < 1.0)) {
      skipOtherAovs = true;
    }
    else {
      _aovsUpdateTime = time;
    }
  }

  /* Texture baking: the margin around the UV islands, in every AOV but the IDs.
   * shortcut: margin x pixels work per update, so only final images and husk's progressive
   * updates get it; visit only the pixels next to the islands if it gets slow. */
  const bool useBakeMargin = final || !_renderParam->IsViewport();
  const std::vector<unsigned char> bakeCoverage = (!useBakeMargin ||
                                                   _renderParam->GetBakeObject().empty()) ?
                                                      std::vector<unsigned char>() :
                                                      BakeCoverage(tile);
  /* Baked normals in the Normal Space setting, before the margin. */
  const BakeSettings bake = _renderParam->GetBake();
  const auto bakeNormals = [&](const HdRenderPassAovBinding &aovBinding,
                               float *data,
                               const size_t channels) {
    if (bake.object.empty()) {
      return;
    }
    /* Karma Texture Baker's N is in world space and Nt in tangent space (-1..1), in one render. */
    const std::string source = HdCyclesSession::GetAovSourceName(aovBinding).GetString();
    const BakeNormalSpace setting = BakeNormalSpace(int(_renderParam->bakeNormalSpace));
    const BakeNormalSpace space = source == "N"  ? BakeNormalSpace::World :
                                  source == "Nt" ? BakeNormalSpace::TangentSigned :
                                                   setting;
    Scene *const scene = _renderParam->session->scene.get();
    const string passName = _renderParam->GetPassName(aovBinding.aovName);
    for (const Pass *pass : scene->passes) {
      if (pass->get_type() == PASS_NORMAL && pass->get_name() == passName) {
        const std::lock_guard<std::mutex> lock(_bakeMeshMutex);
        if (_bakeMeshSettings == bake) {
          ConvertBakeNormals(_bakeMesh,
                             tile,
                             data,
                             int(channels),
                             space);
        }
        /* Blender's Swizzle (R, G, B = +X ... -Z, bake.cc normal_compress), as a shift of the
         * converted normals: a negative axis of 0..1 tangent normals is 1 - value. Pixels the
         * mesh does not cover stay 0 (skipped). Karma's N and Nt have their own shift filters. */
        if (source != "N" && source != "Nt") {
          BakeShift shift;
          shift.skip = true;
          bool identity = true;
          for (int c = 0; c < 3; ++c) {
            const int axis = _renderParam->bakeNormalSwizzle[c];
            shift.swizzle[c] = axis % 3;
            shift.scale[c] = axis < 3 ? 1.0f : -1.0f;
            shift.offset[c] = (axis >= 3 && space == BakeNormalSpace::Tangent) ? 1.0f : 0.0f;
            identity &= axis == c;
          }
          if (!identity) {
            ApplyBakeShifts({shift},
                            aovBinding.aovName.GetString(),
                            false,
                            data,
                            size_t(tile.size.x) * tile.size.y,
                            int(channels));
          }
        }
        return;
      }
    }
  };
  /* Then the margin, then Karma Texture Baker's shift filters (Karma runs them last). They name
   * the AOVs by their render var's aov:name. */
  const std::vector<BakeShift> bakeShifts = _renderParam->GetBakeShifts();
  const auto bakeMargin = [&](const HdRenderPassAovBinding &aovBinding,
                              float *data,
                              const size_t channels) {
    if (!bakeCoverage.empty()) {
      ExtendBakeMargin(
          data, tile.size.x, tile.size.y, int(channels), bakeCoverage, _renderParam->bakeMargin);
    }
    if (!bakeShifts.empty()) {
      /* A string, or a token in other writers' USD. */
      const auto name = aovBinding.aovSettings.find(TfToken("driver:parameters:aov:name"));
      const std::string aov = name != aovBinding.aovSettings.end() ?
                                  VtValue::Cast<std::string>(name->second)
                                      .GetWithDefault(aovBinding.aovName.GetString()) :
                                  aovBinding.aovName.GetString();
      const string passName = _renderParam->GetPassName(aovBinding.aovName);
      const auto &passes = _renderParam->session->scene->passes;
      const bool isCryptomatte = std::any_of(passes.begin(), passes.end(), [&](const Pass *pass) {
        return pass->get_type() == PASS_CRYPTOMATTE && pass->get_name() == passName;
      });
      ApplyBakeShifts(bakeShifts,
                      aov,
                      isCryptomatte,
                      data,
                      size_t(tile.size.x) * tile.size.y,
                      int(channels));
    }
  };

  for (const HdRenderPassAovBinding &aovBinding : aovBindings) {
    if (auto *const renderBuffer = static_cast<HdCyclesRenderBuffer *>(aovBinding.renderBuffer)) {
      const bool drawnWith = domeColor && (&aovBinding == &aovBindings.front() ||
                                           aovBinding.aovName == HdAovTokens->depth);
      if (aovBinding == displayAovBinding ? skipDisplayAov : (skipOtherAovs && !drawnWith)) {
        continue;
      }

      /* Hydra must not resize the buffer between the size check and the write. LockData() is a
       * recursive mutex: Map() locks it again on this thread. */
      const auto lock = renderBuffer->LockData();
      const HdFormat format = renderBuffer->GetFormat();
      if (format == HdFormatInvalid) {
        continue;  // Skip invalid AOV bindings
      }

      /* A tile of the render from before a viewport resize: the reset that follows the resize
       * renders the new size. Writing it would overrun the buffer. */
      if (offset.x + tile.size.x > int(renderBuffer->GetWidth()) ||
          offset.y + tile.size.y > int(renderBuffer->GetHeight()))
      {
        continue;
      }

      const size_t channels = HdGetComponentCount(format);
      /* Karma's motion vectors read all 4 floats of the motion pass: with 3, the pass accessor
       * writes x, y and the next frame's x, not the vector the conversion needs. */
      const TfToken source = HdCyclesSession::GetAovSourceName(aovBinding);
      const bool motionVector = source == kMotionVector;
      const size_t readChannels = motionVector ? 4 : channels;
      // Integer buffers hold IDs (Hydra's primId/instanceId/elementId, Karma's primid)
      const bool isId = format == HdFormatInt32 && source != kPixelSamples &&
                        source != kKarmaElement;
      /* The bake margin and shifts would average or offset IDs, also in float images (husk's
       * Hydra IDs are Float32, HdCyclesRenderBuffer::Allocate). */
      const bool holdsIds = isId || source == kKarmaElement || source == kKarmaPrimId ||
                            source == kKarmaObjectId || source == HdAovTokens->primId ||
                            source == HdAovTokens->instanceId ||
                            source == HdAovTokens->elementId;
      // Avoid extra copy by mapping render buffer directly when dimensions/format match the tile
      const bool direct = !motionVector && offset.x == 0 && offset.y == 0 &&
                          tile.size.x == renderBuffer->GetWidth() &&
                          tile.size.y == renderBuffer->GetHeight() &&
                          (format >= HdFormatFloat32 && format <= HdFormatFloat32Vec4);
      float *data;
      if (direct) {
        data = static_cast<float *>(renderBuffer->Map());
      }
      else {
        pixels.resize(readChannels * tile.size.x * tile.size.y);
        data = pixels.data();
      }
      if (!tile.get_pass_pixels(_renderParam->GetPassName(aovBinding.aovName), readChannels, data))
      {
        if (direct) {
          renderBuffer->Unmap();
        }
        // Do not warn on missing elementId, which is a standard AOV but is not implemented
        if (aovBinding.aovName != HdAovTokens->elementId) {
          TF_RUNTIME_ERROR("Could not find pass for AOV '%s'", aovBinding.aovName.GetText());
        }
        continue;
      }
      if (motionVector) {
        const HdCyclesSession::RenderCamera camera = _renderParam->GetRenderCamera();
        convert_motion_vector(data,
                              size_t(tile.size.x) * tile.size.y,
                              channels,
                              camera.shutterOpen,
                              camera.shutterClose);
      }
      convert_units(aovBinding, tile, data, tile.size.x * tile.size.y, channels);
      if (!holdsIds) {
        bakeNormals(aovBinding, data, channels);
        bakeMargin(aovBinding, data, channels);
      }
      if (!direct) {
        renderBuffer->Map();
        renderBuffer->WritePixels(data,
                                  GfVec2i(offset.x, offset.y),
                                  GfVec2i(tile.size.x, tile.size.y),
                                  channels,
                                  isId);
      }
      renderBuffer->Unmap();
    }
  }
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
