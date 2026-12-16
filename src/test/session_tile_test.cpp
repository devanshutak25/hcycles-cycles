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

/* The first tile of a render in tiles, with the overscan of adaptive sampling: an AOV has the size
 * of the tile without the overscan, and nothing may be written behind it. Each channel holds its
 * pixel's place in the frame. */
static void test_tile_with_overscan(const int num_devices)
{
  ColorSpaceManager::init_fallback_config();

  const int frame_size = 32;
  const int tile_size = 16;

  Stats stats;
  Profiler profiler;
  DeviceInfo device_info;
  if (num_devices > 1) {
    device_info.multi_devices.resize(num_devices);
  }
  const unique_ptr<Device> device = Device::create(device_info, stats, profiler, true);
  Scene scene(SceneParams(), device.get());
  TileManager tile_manager;
  RenderScheduler render_scheduler(tile_manager, SessionParams());
  PathTrace path_trace(
      device.get(), device.get(), scene.film, &scene.dscene, render_scheduler, tile_manager);
  Progress progress;
  path_trace.set_progress(&progress);

  Pass *pass = scene.create_node<Pass>();
  pass->set_name(ustring("position"));
  pass->set_type(PASS_POSITION);
  pass->set_mode(PassMode::NOISY);

  BufferParams params;
  params.width = params.window_width = params.full_width = frame_size;
  params.height = params.window_height = params.full_height = frame_size;
  params.update_passes(scene.passes);

  tile_manager.reset_scheduling(params, make_int2(tile_size, tile_size));
  tile_manager.update(params, &scene);
  ASSERT_TRUE(tile_manager.next());
  ASSERT_GT(tile_manager.get_tile_overscan(), 0);

  const Tile &tile = tile_manager.get_current_tile();
  BufferParams tile_params = params;
  tile_params.width = tile.width;
  tile_params.height = tile.height;
  tile_params.window_width = tile.window_width;
  tile_params.window_height = tile.window_height;
  tile_params.update_offset_stride();
  ASSERT_GT(tile_params.width, tile_params.window_width);

  unique_ptr<RenderBuffers> buffers = make_unique<RenderBuffers>(device.get());
  buffers->reset(tile_params);
  const int position_offset = tile_params.get_pass_offset(PASS_POSITION);
  for (int y = 0; y < tile_params.height; y++) {
    for (int x = 0; x < tile_params.width; x++) {
      float *pixel = buffers->buffer.data() +
                     size_t(y * tile_params.stride + x) * tile_params.pass_stride +
                     position_offset;
      pixel[0] = x;
      pixel[1] = y;
      pixel[2] = 0.5f;
    }
  }

  /* Hand the pixels to the devices without rendering a sample. */
  path_trace.reset(params, tile_params, true);
  path_trace.set_resume_render_buffers(std::move(buffers));
  path_trace.render(RenderWork());

  const PathTraceTile output_tile(path_trace);
  ASSERT_EQ(output_tile.size, make_int2(tile_size, tile_size));

  const float canary = -12345.0f;
  const size_t num_values = size_t(tile_size) * tile_size * 4;
  for (const bool batch : {false, true}) {
    vector<float> pixels(num_values * 2, canary);
    /* The batch version needs two passes to read them together. */
    vector<float> other_pixels(pixels);
    if (batch) {
      vector<PathTraceTile::PassPixels> passes = {{"position", 4, pixels.data()},
                                                  {"position", 4, other_pixels.data()}};
      output_tile.get_passes_pixels(passes);
      EXPECT_TRUE(passes[0].read);
      EXPECT_TRUE(passes[1].read);
    }
    else {
      EXPECT_TRUE(output_tile.get_pass_pixels("position", 4, pixels.data()));
    }

    int num_wrong = 0;
    for (int i = 0; i < tile_size * tile_size; i++) {
      const float *pixel = &pixels[i * 4];
      num_wrong += pixel[0] != i % tile_size || pixel[1] != i / tile_size || pixel[2] != 0.5f ||
                   pixel[3] != 1.0f;
    }
    EXPECT_EQ(num_wrong, 0) << "pixels, batch: " << batch;

    int num_behind = 0;
    for (size_t i = num_values; i < pixels.size(); i++) {
      num_behind += pixels[i] != canary;
    }
    EXPECT_EQ(num_behind, 0) << "values behind the AOV, batch: " << batch;
  }
}

TEST(SessionTile, tile_with_overscan)
{
  test_tile_with_overscan(1);
}

TEST(SessionTile, tile_with_overscan_on_two_devices)
{
  test_tile_with_overscan(2);
}

CCL_NAMESPACE_END
