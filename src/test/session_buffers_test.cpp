/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "device/device.h"

#include "integrator/path_trace.h"
#include "integrator/path_trace_tile.h"
#include "integrator/render_scheduler.h"

#include "scene/pass.h"
#include "scene/scene.h"

#include "session/buffers.h"
#include "session/session.h"
#include "session/tile.h"

#include "util/colorspace.h"
#include "util/profiling.h"
#include "util/progress.h"
#include "util/stats.h"

#include <algorithm>

CCL_NAMESPACE_BEGIN

namespace {

/* Render buffers of one pixel with the added passes, to read through a PathTraceTile. */
class SessionBuffers : public ::testing::Test {
 protected:
  Stats stats;
  Profiler profiler;
  DeviceInfo device_info;
  const unique_ptr<Device> device = Device::create(device_info, stats, profiler, true);
  Scene scene{SceneParams(), device.get()};
  TileManager tile_manager;
  RenderScheduler render_scheduler{tile_manager, SessionParams()};
  PathTrace path_trace{
      device.get(), device.get(), scene.film, &scene.dscene, render_scheduler, tile_manager};
  Progress progress;

  static void SetUpTestSuite()
  {
    ColorSpaceManager::init_fallback_config();
  }

  void add_pass(const char *name,
                const PassType type,
                const PassMode mode,
                const char *lightgroup = "",
                const char *lpe = "")
  {
    Pass *pass = scene.create_node<Pass>();
    pass->set_name(ustring(name));
    pass->set_type(type);
    pass->set_mode(mode);
    pass->set_lightgroup(ustring(lightgroup));
    pass->set_lpe(ustring(lpe));
  }

  /* Allocate the buffers without rendering a sample: only whether there is a pass to read
   * counts. */
  void allocate()
  {
    BufferParams params;
    params.width = params.window_width = params.full_width = 1;
    params.height = params.window_height = params.full_height = 1;
    params.update_passes(scene.passes);
    path_trace.set_progress(&progress);
    path_trace.reset(params, params, true);

    RenderWork render_work;
    render_work.init_render_buffers = true;
    path_trace.render(render_work);
  }
};

}  // namespace

/* Until the first denoise, the output driver reads the noisy pass of a denoised pass. The noisy
 * passes have no name, like the ones that the film adds for the denoiser. */
TEST_F(SessionBuffers, noisy_fallback_of_denoised_pass)
{
  add_pass("", PASS_COMBINED, PassMode::NOISY, "key");
  add_pass("group", PASS_COMBINED, PassMode::DENOISED, "key");
  add_pass("", PASS_LPE, PassMode::NOISY, "", "C<RD>.*L");
  add_pass("expression", PASS_LPE, PassMode::DENOISED, "", "C<RD>.*L");
  add_pass("other_expression", PASS_LPE, PassMode::DENOISED, "", "C<RG>.*L");
  allocate();

  const PathTraceTile tile(path_trace);
  float pixels[4] = {};
  EXPECT_TRUE(tile.get_pass_pixels("group", 3, pixels));
  EXPECT_TRUE(tile.get_pass_pixels("expression", 3, pixels));
  /* No noisy pass of this expression: not the pixels of another one. */
  EXPECT_FALSE(tile.get_pass_pixels("other_expression", 3, pixels));
}

/* A host can ask for a pass with the channels of its next render, in which the name belongs to
 * another kind of pass. Reading the old one must not write more than was asked for. */
TEST_F(SessionBuffers, pass_with_too_few_channels)
{
  add_pass("beauty", PASS_COMBINED, PassMode::NOISY);
  add_pass("normal", PASS_NORMAL, PassMode::NOISY);
  add_pass("depth", PASS_DEPTH, PassMode::NOISY);
  add_pass("motion", PASS_MOTION, PassMode::NOISY);
  allocate();

  const PathTraceTile tile(path_trace);
  const auto written_channels = [&](const char *name, const int num_channels) {
    float pixels[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
    const bool read = tile.get_pass_pixels(name, num_channels, pixels);
    const int written = int(4 - std::count(pixels, pixels + 4, -1.0f));
    EXPECT_EQ(read, written > 0);
    return written;
  };
  EXPECT_EQ(written_channels("beauty", 1), 0);
  EXPECT_EQ(written_channels("beauty", 2), 0);
  EXPECT_EQ(written_channels("beauty", 3), 3);
  EXPECT_EQ(written_channels("beauty", 4), 4);
  EXPECT_EQ(written_channels("normal", 1), 0);
  EXPECT_EQ(written_channels("normal", 3), 3);
  EXPECT_EQ(written_channels("depth", 1), 1);
  EXPECT_EQ(written_channels("depth", 3), 3);

  float pixels[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
  EXPECT_FALSE(tile.get_pass_pixels("motion", 3, pixels));

  /* Several passes at once. */
  vector<PathTraceTile::PassPixels> passes = {{"depth", 1, pixels}, {"normal", 1, pixels + 1}};
  tile.get_passes_pixels(passes);
  EXPECT_TRUE(passes[0].read);
  EXPECT_FALSE(passes[1].read);
  EXPECT_EQ(std::count(pixels, pixels + 4, -1.0f), 3);
}

CCL_NAMESPACE_END
