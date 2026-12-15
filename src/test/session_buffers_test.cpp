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

CCL_NAMESPACE_BEGIN

namespace {

void add_pass(Scene &scene,
              const char *name,
              const PassType type,
              const PassMode mode,
              const char *lightgroup,
              const char *lpe)
{
  Pass *pass = scene.create_node<Pass>();
  pass->set_name(ustring(name));
  pass->set_type(type);
  pass->set_mode(mode);
  pass->set_lightgroup(ustring(lightgroup));
  pass->set_lpe(ustring(lpe));
}

}  // namespace

/* Until the first denoise, the output driver reads the noisy pass of a denoised pass. The noisy
 * passes have no name, like the ones that the film adds for the denoiser. */
TEST(SessionBuffers, noisy_fallback_of_denoised_pass)
{
  ColorSpaceManager::init_fallback_config();

  Stats stats;
  Profiler profiler;
  DeviceInfo device_info;
  const unique_ptr<Device> device = Device::create(device_info, stats, profiler, true);
  Scene scene(SceneParams(), device.get());
  TileManager tile_manager;
  RenderScheduler render_scheduler(tile_manager, SessionParams());
  PathTrace path_trace(
      device.get(), device.get(), scene.film, &scene.dscene, render_scheduler, tile_manager);
  Progress progress;
  path_trace.set_progress(&progress);

  add_pass(scene, "", PASS_COMBINED, PassMode::NOISY, "key", "");
  add_pass(scene, "group", PASS_COMBINED, PassMode::DENOISED, "key", "");
  add_pass(scene, "", PASS_LPE, PassMode::NOISY, "", "C<RD>.*L");
  add_pass(scene, "expression", PASS_LPE, PassMode::DENOISED, "", "C<RD>.*L");
  add_pass(scene, "other_expression", PASS_LPE, PassMode::DENOISED, "", "C<RG>.*L");

  BufferParams params;
  params.width = params.window_width = params.full_width = 1;
  params.height = params.window_height = params.full_height = 1;
  params.update_passes(scene.passes);
  path_trace.reset(params, params, true);

  /* Allocate the buffers without rendering a sample: only whether there is a pass to read
   * counts. */
  RenderWork render_work;
  render_work.init_render_buffers = true;
  path_trace.render(render_work);

  const PathTraceTile tile(path_trace);
  float pixels[4] = {};
  EXPECT_TRUE(tile.get_pass_pixels("group", 3, pixels));
  EXPECT_TRUE(tile.get_pass_pixels("expression", 3, pixels));
  /* No noisy pass of this expression: not the pixels of another one. */
  EXPECT_FALSE(tile.get_pass_pixels("other_expression", 3, pixels));
}

CCL_NAMESPACE_END
