/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/bake.h"
#include "hydra/config.h"
#include "hydra/int_pixel.h"
#include "session/output_driver.h"

#include <pxr/base/tf/token.h>
#include <pxr/imaging/hd/aov.h>

#include <mutex>
#include <string>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesOutputDriver final : public CCL_NS::OutputDriver {
 public:
  HdCyclesOutputDriver(HdCyclesSession *renderParam);

 private:
  void write_render_tile(const Tile &tile) override;
  bool update_render_tile(const Tile &tile) override;
  bool read_render_tile(const Tile &tile) override;

  void update_render_buffers(const Tile &tile, bool final);
  // The light mix into the shown beauty (`data`), keeping the passes read for WriteLightMix
  void update_light_mix(
      const Tile &tile, CCL_NS::int2 offset, bool final, float *data, size_t channels);
  // Warns once when the last rank of a refracted Cryptomatte layer holds an ID somewhere
  void warn_cryptomatte_refract_full(const std::string &passName,
                                     const float *data,
                                     size_t num_pixels) const;
  // The viewport depth with 0 for the background, Karma's pixel samples as a count
  void convert_units(const PXR_NS::HdRenderPassAovBinding &aovBinding,
                     const CCL_NS::AovIdRead &ids,
                     const Tile &tile,
                     float *data,
                     size_t num_pixels,
                     size_t channels) const;

  HdCyclesSession *const _renderParam;
  // Copy of the bake target, read while Cycles renders (bake.h)
  std::mutex _bakeMeshMutex;
  BakeMesh _bakeMesh;
  BakeSettings _bakeMeshSettings;
  // Time of the last progressive viewport update of the AOVs that are not displayed, or of the
  // last batch render update of all AOVs
  double _aovsUpdateTime = 0.0;
  // How long the last batch render update of all AOVs took
  double _aovsUpdateCost = 0.0;
  // The light mix weights version last checked for unknown group names
  unsigned int _lightMixWarned = 0;
  // The pixels of an AOV that is not written into its buffer directly, kept between updates: a
  // new 2K color AOV (35 MB) took about 5 ms per update to allocate and fill
  std::vector<float> _pixels;
};

/* The viewport light mix (rm78): the shown color AOV again from the last passes the output driver
 * read, with the current weights, for weights changed after the last update. The caller holds
 * the AOV bindings lock. */
void WriteLightMix(HdCyclesSession *session);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
