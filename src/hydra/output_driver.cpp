/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/output_driver.h"
#include "hydra/bake.h"
#include "hydra/deep_output.h"
#include "hydra/int_pixel.h"
#include "hydra/render_buffer.h"
#include "hydra/session.h"
#include "integrator/path_trace_tile.h"

#include "scene/film.h"
#include "scene/pass.h"
#include "scene/scene.h"
#include "session/session.h"
#include "util/log.h"
#include "util/tbb.h"
#include "util/time.h"
#include "util/windows.h"

#include <algorithm>
#include <cstdio>
#include <mutex>

#ifndef _WIN32
#  include <unistd.h>
#endif

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

/* A deep EXR that could not be written fails the husk job, but only once husk saved the flat
 * products: a delegate abort (huskErrorStatus) would stop it before the save, and the stats after
 * the last frame do not change its exit code. So the process exit code changes when this library
 * unloads, at the end of the process, which a fast exit (husk --fast-exit 1) also reaches.
 * shortcut: assumes the library is not unloaded before the process ends, as Hydra plugins are. */
class DeepOutputFailure {
 public:
  void set(const std::string &error)
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (error_.empty()) {
      error_ = error;
    }
  }

  ~DeepOutputFailure()
  {
    if (error_.empty()) {
      return;
    }
    fprintf(stderr, "Cycles: exit code 1, %s\n", error_.c_str());
    fflush(nullptr);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), 1);
#else
    _exit(1);
#endif
  }

 private:
  std::mutex mutex_;
  std::string error_;
};

DeepOutputFailure deep_output_failure;

/* Cycles writes the distance along the camera axis (1e10 for background), which is the viewport's
 * "linear" depth style (UsdRenderers.json), Karma's: Houdini projects it with its own (also
 * reverse-Z) projection for the composite, tumble pivot and picking. Background is 0 there. */
void convert_depth(float *depth, const size_t num_pixels)
{
  /* In parallel: a 2K depth AOV took about 2 ms of each viewport update on one thread. */
  parallel_for(blocked_range<size_t>(0, num_pixels), [&](const blocked_range<size_t> &range) {
    for (size_t i = range.begin(); i < range.end(); ++i) {
      if (depth[i] >= 1e9f) {
        depth[i] = 0.0f;
      }
    }
  });
}

/* The light mix: combined + sum (w_i - 1) * group_i into `out`, in the color channels (alpha
 * stays combined's: light groups hold light only). Unweighted groups add nothing. */
void MixLightGroups(const HdCyclesSession::LightMixCache &cache,
                    const std::vector<std::pair<std::string, std::string>> &passes,
                    const std::map<std::string, float> &weights,
                    float *out,
                    const bool containsCombined = false)
{
  struct Contribution {
    const float *pixels;
    float factor;
  };
  std::vector<Contribution> active;
  for (size_t g = 0; g < passes.size(); ++g) {
    const auto weight = weights.find(passes[g].first);
    if (weight != weights.end() && weight->second != 1.0f) {
      active.push_back({cache.groups[g].data(), weight->second - 1.0f});
    }
  }
  if (active.empty()) {
    if (!containsCombined) {
      std::copy(cache.combined.begin(), cache.combined.end(), out);
    }
    return;
  }

  /* Keep the destination block hot across groups. Each worker owns whole pixels and
   * accumulates in pass order, leaving alpha untouched. */
  const size_t channels = cache.channels;
  const size_t numPixels = cache.combined.size() / channels;
  parallel_for(blocked_range<size_t>(0, numPixels, 1024), [&](const blocked_range<size_t> &range) {
    const size_t begin = range.begin() * channels;
    const size_t end = range.end() * channels;
    if (!containsCombined) {
      std::copy(cache.combined.data() + begin, cache.combined.data() + end, out + begin);
    }
    for (const Contribution &group : active) {
      const float *rgb = group.pixels + range.begin() * 3;
      for (size_t i = begin; i < end; i += channels, rgb += 3) {
        out[i] += group.factor * rgb[0];
        out[i + 1] += group.factor * rgb[1];
        out[i + 2] += group.factor * rgb[2];
      }
    }
  });
}

/* Weights of groups the mix does not have: warned once per weights. */
void WarnLightMixWeights(const std::vector<std::pair<std::string, std::string>> &passes,
                         const std::set<std::string> &groups,
                         const std::map<std::string, float> &weights)
{
  for (const auto &[name, weight] : weights) {
    if (std::any_of(passes.begin(), passes.end(), [&](const auto &pass) {
          return pass.first == name;
        }))
    {
      continue;
    }
    if (groups.count(name)) {
      TF_WARN("Light mix weight for %s: the light mix uses the first %d light groups only",
              name.c_str(),
              int(passes.size()));
    }
    else {
      TF_WARN("Light mix weight for %s: the scene has no light group of that name", name.c_str());
    }
  }
}

// Karma's sample count render var
const TfToken kPixelSamples("ray:pixelsamples");
// Karma's motion vectors, from the Cycles motion pass
const TfToken kMotionVector("ray:motionvector");
// Karma's camera distance to the hit, from the Light Path node's Ray Length
const TfToken kHitDist("ray:hitdist");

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

/* Cycles' motion pass holds xy = raster(t - 1) - raster(t) and zw = raster(t) - raster(t + 1)
 * in pixels, y up (with motion blur: the motion over the shutter scaled to one frame, in both).
 * Karma's motion vector is the raster displacement from shutter open to close (frames), z 0:
 * with g(s) = raster(t + s) - raster(t) from the linear motion between the frames,
 * g(close) - g(open). In place, 4 to `channels`. */
/* Karma's per sample AOVs: the Cycles pass (a sum over the samples) divided by the pixel's
 * samples, which the sample count pass holds as a fraction of the tile's. In place. */
void convert_per_sample(const OutputDriver::Tile &tile,
                        const string &sampleCountPass,
                        float *data,
                        const size_t num_pixels,
                        const size_t channels)
{
  const PathTraceTile *pathTraceTile = dynamic_cast<const PathTraceTile *>(&tile);
  std::vector<float> samples(num_pixels);
  if (!pathTraceTile || sampleCountPass.empty() ||
      !tile.get_pass_pixels(sampleCountPass, 1, samples.data()))
  {
    return;
  }
  const float tileSamples = float(pathTraceTile->get_num_samples());
  for (size_t i = 0; i < num_pixels; i++) {
    const float count = std::round(samples[i] * tileSamples);
    for (size_t c = 0; c < channels; c++) {
      data[i * channels + c] = count > 0.0f ? data[i * channels + c] / count : 0.0f;
    }
  }
}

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

/* Karma's `shadow;X`: the part of the light the shadows take, 1 - X / unoccluded;X per color
 * channel (measured with husk: 0 lit, 1 in full shadow, unclamped), 0 where nothing is lit. In
 * place on X, alpha kept. */
void convert_lpe_shadow(float *data,
                        const float *unoccluded,
                        const size_t num_pixels,
                        const size_t channels)
{
  for (size_t i = 0; i < num_pixels * channels; ++i) {
    if (i % channels < 3) {
      data[i] = unoccluded[i] != 0.0f ? 1.0f - data[i] / unoccluded[i] : 0.0f;
    }
  }
}

/* Karma's `holdout;X` in 4 channels: alpha = the coverage of holdouts (the average of the coverage
 * pass), not the beauty's (lpeprobe_impl.md P2). In place. */
void convert_lpe_holdout_alpha(float *data, const float *coverage, const size_t num_pixels)
{
  for (size_t i = 0; i < num_pixels; ++i) {
    data[i * 4 + 3] = (coverage[i * 3] + coverage[i * 3 + 1] + coverage[i * 3 + 2]) / 3.0f;
  }
}

/* Karma's `!X`: 1 - X per color channel, unclamped, and the alpha inverted too (measured with
 * husk, notes/session59/lpeprobe_impl.md P1). In place. */
void convert_lpe_negate(float *data, const size_t num_pixels, const size_t channels)
{
  for (size_t i = 0; i < num_pixels * channels; ++i) {
    data[i] = 1.0f - data[i];
  }
}

/* Channels to read a pass with for a buffer of `channels`: the pass accessor writes 3 or 4 floats
 * of a color or vector pass, also where a pixel has fewer (kernel/film/read.h), and always 4 of
 * the passes below. Karma's 3 channel motion vectors need all 4 for their conversion. */
size_t pass_read_channels(const Pass *pass, const size_t channels)
{
  if (!pass) {
    return channels;
  }
  const size_t minChannels = PathTraceTile::get_min_channels(pass->get_type());
  /* The accessor fills up the channels of a scalar pass from 3 on. In 2 the second one is 0, as in
   * Karma: WritePixels() adds it. */
  return minChannels == 1 && channels == 2 ? 1 : std::max(channels, minChannels);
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

  /* An error of the last work, like a failed denoiser. The session reports it only after this
   * write: too late for the checkpoint, and for husk, which may save the frame before that. */
  Session *const session = _renderParam->session;
  if (session->device->have_error()) {
    session->progress.set_error(session->device->error_message());
  }

  // A finished final render writes its deep product, a canceled one does not
  const HdCyclesSession::DeepOutput deep = _renderParam->GetDeepOutput();
  const int deepSlots = _renderParam->GetDeepSlots();
  bool deepFailed = false;
  if (deepSlots > 0 && !deep.path.empty() &&
      !_renderParam->session->progress.get_cancel() &&
      !_renderParam->session->progress.get_error())
  {
    /* The tile's place in the camera's raster, as for add_near_clip. */
    const HdCyclesSession::RenderWindow window = _renderParam->GetRenderWindow();
    const bool hasWindow = window.size.x > 0 && window.size.y > 0;
    if (!WriteDeepOutput(tile,
                         deepSlots,
                         _renderParam->GetDeepSampleCountPass(),
                         _renderParam->GetDeepBeautyPass(),
                         _renderParam->session->scene->film->get_exposure(),
                         hasWindow ? window.offset + tile.offset : tile.offset,
                         hasWindow ? window.size : tile.full_size,
                         deep.colorOpacity,
                         deep.sourceColorSpace,
                         deep.outputColorSpace,
                         deep.path))
    {
      /* husk saves the flat products of the frame first. The checkpoint stays for a retry. */
      const std::string error = "deep output " + deep.path + " could not be written";
      LOG_ERROR << "Cycles: " << error << ", the job fails at its end";
      deep_output_failure.set(error);
      deepFailed = true;
    }
  }

  // Update convergence state of all render buffers, unless the render pass reset meanwhile
  _renderParam->MarkConverged(resets);

  // A finished render no longer needs its checkpoint; a canceled one writes its tile too
  if (!_renderParam->session->progress.get_cancel() &&
      !_renderParam->session->progress.get_error() &&
      !deepFailed &&
      _renderParam->GetConvergedResets() == resets)
  {
    _renderParam->RemoveCheckpoint();
  }
}

void HdCyclesOutputDriver::convert_units(const HdRenderPassAovBinding &aovBinding,
                                         const AovIdRead &ids,
                                         const Tile &tile,
                                         float *data,
                                         const size_t num_pixels,
                                         const size_t channels) const
{
  if (aovBinding.aovName == HdAovTokens->depth && channels == 1 && _renderParam->IsViewport()) {
    convert_depth(data, num_pixels);
  }
  else if (HdCyclesSession::GetAovSourceName(aovBinding) == kHitDist) {
    add_near_clip(data,
                  tile,
                  channels,
                  _renderParam->GetRenderCamera(),
                  _renderParam->GetRenderWindow(),
                  _renderParam->GetProjectionMatrix());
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
  else {
    ids.convert(data, num_pixels, channels);
  }
  ids.round_integer_ids(data, num_pixels * channels);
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
  std::vector<float> &pixels = _pixels;

  // The render report's time to first pixel
  double totalTime;
  double renderTime;
  _renderParam->session->progress.get_time(totalTime, renderTime);
  _renderParam->MarkFirstPixel(_renderParam->GetConvergedResets(), totalTime);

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
  const PathTraceTile *const pathTraceTile = dynamic_cast<const PathTraceTile *>(&tile);
  _renderParam->SetWrittenSamples(tile.full_size,
                                  pathTraceTile ?
                                      pathTraceTile->get_num_samples() :
                                      _renderParam->session->progress.get_current_sample());
  /* With a dome light or a depth AOV the shown color AOV comes here instead of the display driver
   * (HdCyclesRenderPass::_Execute): it is written on every update, and depth too, which Houdini
   * may draw a buffer render with (its dome, handles and grid). The others as below. */
  const HdRenderPassAovBindingVector &aovBindings = _renderParam->GetAovBindings();
  /* The light mix replaces the shown beauty (the first color AOV, display driver off). */
  const bool lightMix = _renderParam->lightMixActive && !displayBuffer && !aovBindings.empty() &&
                        aovBindings.front().aovName == HdAovTokens->color;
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
  /* Batch renders (husk: MPlay, snapshots) read back every AOV on each update: 100 LPE AOVs at
   * 640x480 take 0.1 s. The AOVs but the first (the beauty) update at most every 10 times as
   * long as their last update took, so they cost at most about 10 % of the render time. The
   * first update and the final image write all of them. */
  const bool batch = !_renderParam->IsViewport();
  if (!final && batch && time_dt() - _aovsUpdateTime < 10.0 * _aovsUpdateCost) {
    skipOtherAovs = true;
  }
  const double updateStart = time_dt();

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
    const string &passName = _renderParam->GetAovSource(aovBinding.aovName).pass;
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
                              const size_t channels,
                              const bool isCryptomatte) {
    /* The average of hashes is the hash of nothing. */
    if (!bakeCoverage.empty() && !isCryptomatte) {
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
      ApplyBakeShifts(bakeShifts,
                      aov,
                      isCryptomatte,
                      data,
                      size_t(tile.size.x) * tile.size.y,
                      int(channels));
    }
  };

  /* The AOVs to read, each with its buffer locked and, if written directly, mapped. */
  struct AovRead {
    const HdRenderPassAovBinding *aovBinding;
    HdCyclesRenderBuffer *renderBuffer;
    std::unique_lock<std::recursive_mutex> lock;
    string passName;
    /* Read from the pass, the buffer may have fewer. */
    size_t channels;
    TfToken source;
    bool motionVector;
    AovIdRead ids;
    bool isCryptomatte;
    bool direct;
    float *data;
    /* Houdini maps it on every redraw: the shown AOV, depth and the picking IDs. */
    bool drawn;
  };
  const auto skipped = [&](const HdRenderPassAovBinding &aovBinding) {
    const bool drawnWith = (domeColor || batch) && (&aovBinding == &aovBindings.front() ||
                                                    aovBinding.aovName == HdAovTokens->depth);
    return aovBinding == displayAovBinding ? skipDisplayAov : (skipOtherAovs && !drawnWith);
  };
  /* An update of a running viewport render that reads only color and depth reads these two
   * passes on the GPU and copies only them, not the whole render buffers (2K: 135 MB, about
   * 10 ms). Other AOVs, the light mix and baking read the copied render buffers. */
  bool readOnDevice = pathTraceTile && !final && !batch && !lightMix && bake.object.empty();
  for (const HdRenderPassAovBinding &aovBinding : aovBindings) {
    if (readOnDevice && aovBinding.renderBuffer && !skipped(aovBinding)) {
      const HdCyclesSession::AovSource &aovSource = _renderParam->GetAovSource(aovBinding.aovName);
      readOnDevice = (aovBinding.aovName == HdAovTokens->color ||
                      aovBinding.aovName == HdAovTokens->depth) &&
                     !HdCyclesSession::IsPerSampleAov(
                         HdCyclesSession::GetAovSourceName(aovBinding)) &&
                     aovSource.unoccluded.empty() && aovSource.holdoutCoverage.empty();
    }
  }
  /* Several devices and the CPU read the copied render buffers. */
  if (pathTraceTile) {
    readOnDevice = pathTraceTile->set_read_on_device(readOnDevice);
  }

  std::vector<AovRead> reads;
  reads.reserve(aovBindings.size());
  for (const HdRenderPassAovBinding &aovBinding : aovBindings) {
    if (auto *const renderBuffer = static_cast<HdCyclesRenderBuffer *>(aovBinding.renderBuffer)) {
      if (skipped(aovBinding)) {
        continue;
      }
      /* A render var SyncAovBindings made no pass for, such as one whose light path expression the
       * engine cannot write: it stays black (HdCyclesSession::SyncAovBindings warned). */
      const HdCyclesSession::AovSource &aovSource = _renderParam->GetAovSource(aovBinding.aovName);
      const string &passName = aovSource.pass;
      if (passName.empty()) {
        continue;
      }
      /* The device to host copy (OptiX: the whole render buffer) before the first buffer lock:
       * Houdini's Map() of the drawn AOVs waits for these locks. */
      if (pathTraceTile && !readOnDevice) {
        pathTraceTile->copy_from_device();
      }
      /* Hydra must not resize the buffer between the size check and the write. LockData() is a
       * recursive mutex: Map() locks it again on this thread. */
      auto lock = renderBuffer->LockData();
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

      const size_t bufferChannels = HdGetComponentCount(format);
      const Pass *const pass = Pass::find(_renderParam->session->scene->passes, passName);
      const PassType passType = pass ? pass->get_type() : PASS_NONE;
      const size_t channels = pass_read_channels(pass, bufferChannels);
      const TfToken source = HdCyclesSession::GetAovSourceName(aovBinding);
      const bool motionVector = source == kMotionVector;
      const AovIdRead ids = aovSource.IdRead(format, passType, _renderParam->IsViewport());
      // Avoid extra copy by mapping render buffer directly when dimensions/format match the tile
      const bool direct = channels == bufferChannels && !motionVector && offset.x == 0 &&
                          offset.y == 0 && tile.size.x == renderBuffer->GetWidth() &&
                          tile.size.y == renderBuffer->GetHeight() &&
                          (format >= HdFormatFloat32 && format <= HdFormatFloat32Vec4);
      reads.push_back({&aovBinding,
                       renderBuffer,
                       std::move(lock),
                       passName,
                       channels,
                       source,
                       motionVector,
                       ids,
                       passType == PASS_CRYPTOMATTE || passType == PASS_CRYPTOMATTE_REFRACT,
                       direct,
                       direct ? static_cast<float *>(renderBuffer->Map()) : nullptr,
                       &aovBinding == &aovBindings.front() || aovBinding == displayAovBinding ||
                           aovBinding.aovName == HdAovTokens->depth ||
                           aovBinding.aovName == HdAovTokens->primId ||
                           aovBinding.aovName == HdAovTokens->instanceId ||
                           aovBinding.aovName == HdAovTokens->elementId});
    }
  }
  /* The drawn AOVs are read, written and unlocked first, in a sweep of their own: with every AOV
   * bound, the sweep over all of them held their locks for 100-450 ms (2K, 76 AOVs), and
   * Houdini's Map() of them on each redraw waited for it. */
  const size_t numDrawn = std::stable_partition(reads.begin(),
                                                reads.end(),
                                                [](const AovRead &read) { return read.drawn; }) -
                          reads.begin();

  /* The AOVs written into their buffers directly are read in one sweep over the render buffers,
   * not one per AOV (100 LPE AOVs at 640x480: ~60 -> ~15 ms per update). */
  std::vector<bool> readDirect(reads.size(), false);
  const auto readSweep = [&](const size_t begin, const size_t end) {
    if (!pathTraceTile) {
      return;
    }
    CCL_NS::vector<PathTraceTile::PassPixels> passes;
    std::vector<size_t> passReads;
    for (size_t i = begin; i < end; ++i) {
      if (reads[i].direct) {
        passes.push_back({reads[i].passName, int(reads[i].channels), reads[i].data});
        passReads.push_back(i);
      }
    }
    if (!passes.empty()) {
      pathTraceTile->get_passes_pixels(passes);
      for (size_t p = 0; p < passes.size(); ++p) {
        readDirect[passReads[p]] = passes[p].read;
      }
    }
  };

  for (size_t readIndex = 0; readIndex < reads.size(); ++readIndex) {
    if (readIndex == 0) {
      readSweep(0, numDrawn);
    }
    if (readIndex == numDrawn) {
      readSweep(numDrawn, reads.size());
    }
    AovRead &read = reads[readIndex];
    {
      /* Each buffer is unlocked once it is written, not after the last AOV's conversion. */
      const std::unique_lock<std::recursive_mutex> lock = std::move(read.lock);
      const HdRenderPassAovBinding &aovBinding = *read.aovBinding;
      HdCyclesRenderBuffer *const renderBuffer = read.renderBuffer;
      const string &passName = read.passName;
      const size_t channels = read.channels;
      const TfToken &source = read.source;
      const bool motionVector = read.motionVector;
      const bool direct = read.direct;
      float *data = read.data;
      /* Read on the GPU: the pixels stay where the device copied them to, until the next read. */
      bool readFromDevice = false;
      if (!direct) {
        data = readOnDevice ? pathTraceTile->get_pass_pixels_on_device(passName, int(channels)) :
                              nullptr;
        readFromDevice = data != nullptr;
        if (!readFromDevice) {
          pixels.resize(channels * tile.size.x * tile.size.y);
          data = pixels.data();
        }
      }
      if (!(readFromDevice ||
            (pathTraceTile && direct ? readDirect[readIndex] :
                                       tile.get_pass_pixels(passName, channels, data))))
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
      if (HdCyclesSession::IsPerSampleAov(source)) {
        convert_per_sample(tile,
                           _renderParam->GetPerSampleCountPass(),
                           data,
                           size_t(tile.size.x) * tile.size.y,
                           channels);
      }
      const HdCyclesSession::AovSource &aovSource = _renderParam->GetAovSource(aovBinding.aovName);
      if (!aovSource.unoccluded.empty()) {
        std::vector<float> unoccluded(channels * tile.size.x * tile.size.y);
        if (tile.get_pass_pixels(aovSource.unoccluded, channels, unoccluded.data())) {
          convert_lpe_shadow(data, unoccluded.data(), tile.size.x * tile.size.y, channels);
        }
      }
      if (!aovSource.holdoutCoverage.empty() && channels == 4) {
        std::vector<float> coverage(3 * tile.size.x * tile.size.y);
        if (tile.get_pass_pixels(aovSource.holdoutCoverage, 3, coverage.data())) {
          convert_lpe_holdout_alpha(data, coverage.data(), tile.size.x * tile.size.y);
        }
      }
      if (aovSource.negated) {
        convert_lpe_negate(data, tile.size.x * tile.size.y, channels);
      }
      if (motionVector) {
        const HdCyclesSession::RenderCamera camera = _renderParam->GetRenderCamera();
        convert_motion_vector(data,
                              size_t(tile.size.x) * tile.size.y,
                              channels,
                              camera.shutterOpen,
                              camera.shutterClose);
      }
      convert_units(aovBinding, read.ids, tile, data, tile.size.x * tile.size.y, channels);
      if (final && read.isCryptomatte && channels == 4) {
        warn_cryptomatte_refract_full(passName, data, size_t(tile.size.x) * tile.size.y);
      }
      if (!read.ids.holds_ids()) {
        bakeNormals(aovBinding, data, channels);
        bakeMargin(aovBinding, data, channels, read.isCryptomatte);
      }
      if (lightMix && &aovBinding == &aovBindings.front() && channels >= 3) {
        update_light_mix(tile, offset, final, data, channels);
      }
      if (!direct) {
        renderBuffer->Map();
        renderBuffer->WritePixels(data,
                                  GfVec2i(offset.x, offset.y),
                                  GfVec2i(tile.size.x, tile.size.y),
                                  channels,
                                  read.ids.subtract_in_buffer());
      }
      renderBuffer->Unmap();
    }
  }
  if (batch && !skipOtherAovs) {
    _aovsUpdateTime = time_dt();
    _aovsUpdateCost = _aovsUpdateTime - updateStart;
  }
}

/* The kernel adds the weight of IDs past the last rank to the last rank's ID
 * (film/cryptomatte_passes.h), so an ID in the last rank of a pixel can mean more IDs than ranks
 * there. The refracted Cryptomatte sees more objects per pixel (through glass) than the first-hit
 * one. */
void HdCyclesOutputDriver::warn_cryptomatte_refract_full(const string &passName,
                                                         const float *data,
                                                         const size_t num_pixels) const
{
  const int depth = _renderParam->session->scene->film->get_cryptomatte_refract_depth();
  if (depth == 0 || !string_endswith(passName, string_printf("Refract%02d", depth - 1))) {
    return;
  }
  const string layer = passName.substr(0, passName.size() - 2);
  for (size_t i = 0; i < num_pixels; i++) {
    if (data[i * 4 + 3] > 0.0f) {
      const string message = layer + ": some pixels fill all " + std::to_string(depth * 2) +
                             " ranks, IDs past them are merged into the last; raise the levels";
      if (_renderParam->AddMaterialWarning(layer, layer, message)) {
        TF_WARN("%s", message.c_str());
        LOG_WARNING << message;
      }
      return;
    }
  }
  /* An edit can clear it too. Final renders can have several tiles: one of them warned. */
  if (!_renderParam->session->params.background) {
    _renderParam->ClearMaterialWarnings(layer);
  }
}

void HdCyclesOutputDriver::update_light_mix(const Tile &tile,
                                            const int2 offset,
                                            const bool final,
                                            float *data,
                                            const size_t channels)
{
  HdCyclesSession::LightMixCache &cache = _renderParam->lightMixCache;
  const auto &passes = _renderParam->lightMixPasses;
  const size_t size = channels * tile.size.x * tile.size.y;
  /* The bindings lock covers both cache writers and readers. Publish combined only
   * after every group was read from this same tile, including progressive updates. */
  cache.combined.clear();
  cache.groups.resize(passes.size());
  CCL_NS::vector<PathTraceTile::PassPixels> reads;
  reads.reserve(passes.size());
  for (size_t g = 0; g < passes.size(); ++g) {
    /* Light groups carry RGB only. Avoid expanding them to the beauty's RGBA stride. */
    cache.groups[g].resize(size_t(3) * tile.size.x * tile.size.y);
    reads.push_back({passes[g].second, 3, cache.groups[g].data()});
  }
  if (const auto *pathTraceTile = dynamic_cast<const PathTraceTile *>(&tile)) {
    /* Convert all groups together while each block of render buffers is in cache. */
    pathTraceTile->get_passes_pixels(reads);
  }
  for (const auto &read : reads) {
    if (!read.read && !tile.get_pass_pixels(read.pass_name, read.num_channels, read.pixels)) {
      /* Leave the unmixed beauty on screen instead of publishing a partial mix. */
      if (final) {
        TF_WARN("Could not read light mix pass '%s'", read.pass_name.c_str());
      }
      return;
    }
  }
  cache.resets = _renderParam->GetConvergedResets();
  cache.offset = offset;
  cache.size = tile.size;
  cache.channels = channels;
  cache.combined.assign(data, data + size);
  const auto [weights, version] = _renderParam->GetLightMixWeights();
  MixLightGroups(cache, passes, weights, data, true);
  if (_lightMixWarned != version) {
    _lightMixWarned = version;
    WarnLightMixWeights(passes, _renderParam->lightMixGroups, weights);
  }
  _renderParam->SetLightMixApplied(version);
}

void WriteLightMix(HdCyclesSession *session)
{
  const auto [weights, version] = session->GetLightMixWeights();
  const HdCyclesSession::LightMixCache &cache = session->lightMixCache;
  const HdRenderPassAovBindingVector aovBindings = session->GetAovBindings();
  /* No pixels of this render yet: the output driver's next update shows the weights. */
  auto *const renderBuffer = aovBindings.empty() ? nullptr :
                                                   static_cast<HdCyclesRenderBuffer *>(
                                                       aovBindings.front().renderBuffer);
  if (renderBuffer && aovBindings.front().aovName == HdAovTokens->color &&
      cache.resets == session->GetConvergedResets() && !cache.combined.empty() &&
      cache.groups.size() == session->lightMixPasses.size())
  {
    const auto window = session->GetRenderWindow();
    const auto lock = renderBuffer->LockData();
    const bool resized = window.inBuffers && (window.size.x != int(renderBuffer->GetWidth()) ||
                                              window.size.y != int(renderBuffer->GetHeight()));
    if (!resized && renderBuffer->GetFormat() != HdFormatInvalid &&
        HdGetComponentCount(renderBuffer->GetFormat()) <= cache.channels &&
        cache.offset.x + cache.size.x <= int(renderBuffer->GetWidth()) &&
        cache.offset.y + cache.size.y <= int(renderBuffer->GetHeight()))
    {
      const HdFormat format = renderBuffer->GetFormat();
      const bool direct = HdGetComponentCount(format) == cache.channels &&
                          (format == HdFormatFloat32Vec3 || format == HdFormatFloat32Vec4) &&
                          cache.offset.x == 0 && cache.offset.y == 0 &&
                          cache.size.x == renderBuffer->GetWidth() &&
                          cache.size.y == renderBuffer->GetHeight();
      if (direct) {
        float *const data = static_cast<float *>(renderBuffer->Map());
        MixLightGroups(cache, session->lightMixPasses, weights, data);
      }
      else {
        /* WritePixels consumes its const input synchronously. A reset can use the owned
         * beauty directly, even when the destination needs conversion or an offset. */
        const float *source = cache.combined.data();
        std::vector<float> pixels;
        if (!weights.empty()) {
          pixels.resize(cache.combined.size());
          MixLightGroups(cache, session->lightMixPasses, weights, pixels.data());
          source = pixels.data();
        }
        renderBuffer->Map();
        renderBuffer->WritePixels(source,
                                  GfVec2i(cache.offset.x, cache.offset.y),
                                  GfVec2i(cache.size.x, cache.size.y),
                                  cache.channels,
                                  false);
      }
      renderBuffer->Unmap();
    }
  }
  session->SetLightMixApplied(version);
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
