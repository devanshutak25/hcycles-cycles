/* SPDX-FileCopyrightText: 2021-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "integrator/pass_accessor.h"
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

  /* hdCycles: the fewest channels a pass can be read with, the accessor writes that many floats.
   * get_pass_pixels() fails below it. */
  static int get_min_channels(const PassType type);

  /* Number of samples the passes of the tile are divided by (get_pass_pixels). */
  int get_num_samples() const;

  /* hdCycles: several passes at once, in one sweep over the render buffers (100 LPE AOVs: ~4x
   * faster than one get_pass_pixels() per pass). `read` is set like get_pass_pixels()'s result. */
  struct PassPixels {
    string pass_name;
    int num_channels = 0;
    float *pixels = nullptr;
    bool read = false;
  };
  void get_passes_pixels(vector<PassPixels> &passes) const;

  /* hdCycles: copy the render buffers from the device now (once per tile; the pass reads do it on
   * demand), so the output driver does it before it locks the Hydra render buffers. */
  void copy_from_device() const;

 private:
  /* The access to a pass of the tile, false if there is none. `low_resolution`: read at the lower
   * resolution the pass has (denoiser upscale, Pixel Size, start resolution divider) and scale
   * up. */
  bool get_pass_access_info(const string_view pass_name,
                            const int num_channels,
                            PassAccessor::PassAccessInfo &pass_access_info,
                            bool &low_resolution) const;

  PathTrace &path_trace_;
  mutable bool copied_from_device_;
  /* hdCycles: a pass at the lower resolution of the denoiser upscale, reused by the tile's passes. */
  mutable vector<float> low_pixels_;
};

CCL_NAMESPACE_END
