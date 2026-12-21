/* SPDX-FileCopyrightText: 2021-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "integrator/path_trace_tile.h"
#include "integrator/pass_accessor_cpu.h"
#include "integrator/path_trace.h"

#include "scene/pass.h"
#include "session/buffers.h"

#include "util/tbb.h"

#include <algorithm>

CCL_NAMESPACE_BEGIN

PathTraceTile::PathTraceTile(PathTrace &path_trace)
    : OutputDriver::Tile(path_trace.get_render_tile_offset(),
                         path_trace.get_render_tile_size(),
                         path_trace.get_render_size(),
                         path_trace.get_render_tile_params().layer,
                         path_trace.get_render_tile_params().view),
      path_trace_(path_trace),
      copied_from_device_(false)
{
}

void PathTraceTile::copy_from_device() const
{
  /* NOTE: The code relies on a fact that session is fully update and no scene/buffer modification
   * is happening while this function runs. */

  if (!copied_from_device_) {
    /* Copy from device on demand. */
    path_trace_.copy_render_tile_from_device();
    copied_from_device_ = true;
  }
}

bool PathTraceTile::set_read_on_device(const bool read_on_device) const
{
  read_on_device_ = read_on_device && path_trace_.can_read_render_tile_on_device();
  return read_on_device_;
}

float *PathTraceTile::read_pixels_on_device(const PassAccessor::PassAccessInfo &pass_access_info,
                                            const int num_channels,
                                            const bool use_effective_params) const
{
  if (!read_on_device_ || copied_from_device_) {
    return nullptr;
  }
  return path_trace_.get_render_tile_pixels_on_device(
      pass_access_info,
      path_trace_.get_render_tile_params().exposure,
      path_trace_.get_num_render_tile_samples(),
      num_channels,
      use_effective_params);
}

bool PathTraceTile::read_pixels(const PassAccessor::PassAccessInfo &pass_access_info,
                                const PassAccessor::Destination &destination,
                                const bool use_effective_params) const
{
  const int num_channels = destination.num_components;
  if (const float *pixels = read_pixels_on_device(
          pass_access_info, num_channels, use_effective_params))
  {
    const BufferParams &params = !use_effective_params ?
                                     path_trace_.get_render_tile_params() :
                                 (pass_access_info.mode == PassMode::DENOISED) ?
                                     path_trace_.get_effective_denoised_render_tile_params() :
                                     path_trace_.get_effective_render_tile_params();
    const size_t num_floats = size_t(params.window_width) * params.window_height * num_channels;
    const size_t block = 1 << 16;
    parallel_for(size_t(0), (num_floats + block - 1) / block, [&](const size_t i) {
      std::copy_n(pixels + i * block,
                  std::min(block, num_floats - i * block),
                  destination.pixels + i * block);
    });
    return true;
  }

  copy_from_device();

  const PassAccessorCPU pass_accessor(pass_access_info,
                                      path_trace_.get_render_tile_params().exposure,
                                      path_trace_.get_num_render_tile_samples());
  return path_trace_.get_render_tile_pixels(pass_accessor, destination, use_effective_params);
}

float *PathTraceTile::get_pass_pixels_on_device(const string_view pass_name,
                                                const int num_channels) const
{
  PassAccessor::PassAccessInfo pass_access_info;
  bool low_resolution = false;
  if (!get_pass_access_info(pass_name, num_channels, pass_access_info, low_resolution) ||
      low_resolution)
  {
    return nullptr;
  }
  return read_pixels_on_device(pass_access_info, num_channels, false);
}

int PathTraceTile::get_min_channels(const PassType type)
{
  if (type == PASS_MOTION || type == PASS_CRYPTOMATTE || type == PASS_CRYPTOMATTE_REFRACT ||
      type == PASS_DEEP)
  {
    return 4;
  }
  const bool scalar = Pass::get_info(type).num_components == 1 && !is_volume_guiding_pass(type);
  return scalar ? 1 : 3;
}

bool PathTraceTile::get_pass_access_info(const string_view pass_name,
                                         const int num_channels,
                                         PassAccessor::PassAccessInfo &pass_access_info,
                                         bool &low_resolution) const
{
  const BufferParams &buffer_params = path_trace_.get_render_tile_params();

  const BufferPass *pass = buffer_params.find_pass(pass_name);
  if (pass == nullptr) {
    return false;
  }
  /* hdCycles: the host may already ask for the passes of its next render, in which the name
   * belongs to another kind of pass. */
  if (num_channels < get_min_channels(pass->type)) {
    return false;
  }
  /* hdCycles: the noisy fallback below is read with the albedo setting of the requested pass. */
  const bool include_albedo = pass->include_albedo;

  const bool has_denoised_result = path_trace_.has_denoised_result() ||
                                   is_volume_guiding_pass(pass->type);
  if (pass->mode == PassMode::DENOISED && !has_denoised_result) {
    /* hdCycles: the noisy pass of the same light group or light path expression, not the combined
     * pass. */
    pass = buffer_params.find_pass(pass->type, PassMode::NOISY, pass->lightgroup, pass->lpe);
    if (pass == nullptr) {
      /* Happens when denoised result pass is requested but is never written by the kernel. */
      return false;
    }
  }

  pass = buffer_params.get_actual_display_pass(pass);
  if (pass == nullptr) {
    /* Happens when interactive session changes display pass but render
     * buffer does not contain it yet. */
    return false;
  }

  pass_access_info = PassAccessor::PassAccessInfo(*pass);
  pass_access_info.include_albedo = include_albedo;
  pass_access_info.use_approximate_shadow_catcher = buffer_params.use_approximate_shadow_catcher;
  pass_access_info.use_approximate_shadow_catcher_background =
      pass_access_info.use_approximate_shadow_catcher && !buffer_params.use_transparent_background;

  /* hdCycles: with the denoiser upscale (DLSS) the noisy passes are rendered at a lower
   * resolution than the denoised ones, and with a Pixel Size or a start resolution divider
   * (viewport) both are, packed at the start of the buffers. Scale them up to the tile's
   * (nearest pixel: IDs stay exact). Upstream Blender only shows the display pass, through the
   * display driver. The volume guiding passes are denoised in place, at the noisy resolution. */
  const BufferParams &noisy_params = path_trace_.get_effective_render_tile_params();
  const BufferParams &denoised_params = path_trace_.get_effective_denoised_render_tile_params();
  const bool denoised = pass->mode == PassMode::DENOISED && !is_volume_guiding_pass(pass->type);

  if (denoised && noisy_params.window_width > 0 && noisy_params.window_height > 0 &&
      (noisy_params.window_width != denoised_params.window_width ||
       noisy_params.window_height != denoised_params.window_height))
  {
    /* Like the display (PathTraceWork::get_display_pass_access_info): the upscaled denoised
     * pixels are already normalized, and the sample count pass is at the lower resolution. */
    pass_access_info.use_sample_count = false;
    pass_access_info.use_approximate_shadow_catcher_background = false;
  }

  const BufferParams &low_params = denoised ? denoised_params : noisy_params;
  low_resolution = low_params.window_width > 0 && low_params.window_height > 0 &&
                   (low_params.window_width != buffer_params.window_width ||
                    low_params.window_height != buffer_params.window_height);
  return true;
}

bool PathTraceTile::get_pass_pixels(const string_view pass_name,
                                    const int num_channels,
                                    float *pixels) const
{
  PassAccessor::PassAccessInfo pass_access_info;
  bool low_resolution = false;
  if (!get_pass_access_info(pass_name, num_channels, pass_access_info, low_resolution)) {
    return false;
  }

  const BufferParams &buffer_params = path_trace_.get_render_tile_params();
  const PassAccessor::Destination destination(pixels, num_channels);

  if (!low_resolution) {
    return read_pixels(pass_access_info, destination, false);
  }

  const BufferParams &low_params = (pass_access_info.mode == PassMode::DENOISED &&
                                    !is_volume_guiding_pass(pass_access_info.type)) ?
                                       path_trace_.get_effective_denoised_render_tile_params() :
                                       path_trace_.get_effective_render_tile_params();
  const int64_t low_width = low_params.window_width;
  const int64_t low_height = low_params.window_height;
  const int64_t width = buffer_params.window_width;
  const int64_t height = buffer_params.window_height;

  /* Rows of the window width. The buffer can be larger than its window. */
  low_pixels_.resize(size_t(std::max<int64_t>(low_params.width, low_width)) *
                     std::max<int64_t>(low_params.height, low_height) * num_channels);
  if (!read_pixels(
          pass_access_info, PassAccessor::Destination(low_pixels_.data(), num_channels), true))
  {
    return false;
  }
  /* Motion vectors are in pixels of the rendered resolution: scale them to the tile's (x and y
   * alternate: pre, post). */
  const bool is_motion = pass_access_info.type == PASS_MOTION;
  const float motion_scale[2] = {float(width) / float(low_width),
                                 float(height) / float(low_height)};
  parallel_for(int64_t(0), height, [&](const int64_t y) {
    const float *low_row = low_pixels_.data() +
                           (y * low_height / height) * low_width * num_channels;
    float *row = pixels + y * width * num_channels;
    for (int64_t x = 0; x < width; x++) {
      std::copy_n(low_row + (x * low_width / width) * num_channels, num_channels, row);
      if (is_motion) {
        for (int c = 0; c < num_channels; c++) {
          row[c] *= motion_scale[c % 2];
        }
      }
      row += num_channels;
    }
  });
  return true;
}

void PathTraceTile::get_passes_pixels(vector<PassPixels> &passes) const
{
  if (read_on_device_ && !copied_from_device_) {
    for (PassPixels &pass : passes) {
      pass.read = get_pass_pixels(pass.pass_name, pass.num_channels, pass.pixels);
    }
    return;
  }

  copy_from_device();

  const BufferParams &buffer_params = path_trace_.get_render_tile_params();
  const float exposure = buffer_params.exposure;
  const int num_samples = path_trace_.get_num_render_tile_samples();

  vector<PassAccessorCPU> accessors;
  vector<PassAccessor::Destination> destinations;
  vector<PassPixels *> batch;
  accessors.reserve(passes.size());
  for (PassPixels &pass : passes) {
    PassAccessor::PassAccessInfo pass_access_info;
    bool low_resolution = false;
    pass.read = false;
    if (!get_pass_access_info(pass.pass_name, pass.num_channels, pass_access_info, low_resolution))
    {
      continue;
    }
    if (low_resolution) {
      pass.read = get_pass_pixels(pass.pass_name, pass.num_channels, pass.pixels);
      continue;
    }
    accessors.emplace_back(pass_access_info, exposure, num_samples);
    destinations.emplace_back(pass.pixels, pass.num_channels);
    batch.push_back(&pass);
  }

  vector<const PassAccessor *> accessor_pointers;
  for (const PassAccessorCPU &accessor : accessors) {
    accessor_pointers.push_back(&accessor);
  }
  if (path_trace_.get_render_tile_pixels(accessor_pointers, destinations)) {
    for (PassPixels *pass : batch) {
      pass->read = true;
    }
  }
}

int PathTraceTile::get_num_samples() const
{
  return path_trace_.get_num_render_tile_samples();
}

bool PathTraceTile::set_pass_pixels(const string_view pass_name,
                                    const int num_channels,
                                    const float *pixels) const
{
  /* NOTE: The code relies on a fact that session is fully update and no scene/buffer modification
   * is happening while this function runs. */

  const BufferParams &buffer_params = path_trace_.get_render_tile_params();
  const BufferPass *pass = buffer_params.find_pass(pass_name);
  if (!pass) {
    return false;
  }
  if (pass->offset == PASS_UNUSED) {
    /* Happens when attempting to set pixels of a pass with compositing when baking. */
    return false;
  }

  const float exposure = buffer_params.exposure;
  const int num_samples = 1;

  const PassAccessor::PassAccessInfo pass_access_info(*pass);
  PassAccessorCPU pass_accessor(pass_access_info, exposure, num_samples);
  const PassAccessor::Source source(pixels, num_channels);

  return path_trace_.set_render_tile_pixels(pass_accessor, source);
}

CCL_NAMESPACE_END
