/* SPDX-FileCopyrightText: 2021-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "session/output_driver.h"

#include "util/vector.h"

CCL_NAMESPACE_BEGIN

/* PathTraceTile
 *
 * Implementation of OutputDriver::Tile interface for path tracer. */

class PathTrace;

class PathTraceTile : public OutputDriver::Tile {
 public:
  PathTraceTile(PathTrace &path_trace);

  bool get_pass_pixels(const string_view pass_name,
                       const int num_channels,
                       float *pixels) const override;
  bool set_pass_pixels(const string_view pass_name,
                       const int num_channels,
                       const float *pixels) const override;

  /* Number of samples the passes of the tile are divided by (get_pass_pixels). */
  int get_num_samples() const;

 private:
  PathTrace &path_trace_;
  mutable bool copied_from_device_;
  /* hdCycles: a pass at the lower resolution of the denoiser upscale, reused by the tile's passes. */
  mutable vector<float> low_pixels_;
};

CCL_NAMESPACE_END
