/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "integrator/render_scheduler.h"
#include "session/session.h"
#include "session/tile.h"

CCL_NAMESPACE_BEGIN

namespace {

void set_up_dlss_render(RenderScheduler &scheduler, const int num_samples)
{
  DenoiseParams denoise_params;
  denoise_params.use = true;
  denoise_params.type = DENOISER_DLSS;
  scheduler.set_denoiser_params(denoise_params);
  scheduler.set_sample_params(num_samples, false, 0, 0);

  BufferParams buffer_params;
  buffer_params.width = 640;
  buffer_params.height = 480;
  scheduler.reset(buffer_params);
}

/* Slow samples, so that each work has one. */
RenderWork render_next_work(RenderScheduler &scheduler)
{
  const RenderWork work = scheduler.get_render_work();
  scheduler.report_path_trace_time(work, 2.0 * work.path_trace.num_samples, false);
  return work;
}

}  // namespace

TEST(IntegratorRenderScheduler, calculate_resolution_divider_for_resolution)
{
  EXPECT_EQ(calculate_resolution_divider_for_resolution(1920, 1080, 1920), 1);
  EXPECT_EQ(calculate_resolution_divider_for_resolution(1920, 1080, 960), 2);
  EXPECT_EQ(calculate_resolution_divider_for_resolution(1920, 1080, 480), 4);
}

TEST(IntegratorRenderScheduler, calculate_resolution_for_divider)
{
  EXPECT_EQ(calculate_resolution_for_divider(1920, 1080, 1), 1440);
  EXPECT_EQ(calculate_resolution_for_divider(1920, 1080, 2), 720);
  EXPECT_EQ(calculate_resolution_for_divider(1920, 1080, 4), 360);
}

/* hdCycles: A final render with DLSS accumulates its samples like with any other denoiser. */
TEST(IntegratorRenderScheduler, dlss_background_accumulates_samples)
{
  TileManager tile_manager;
  SessionParams params;
  params.background = true;
  RenderScheduler scheduler(tile_manager, params);
  set_up_dlss_render(scheduler, 4);

  for (int sample = 0; sample < 4; sample++) {
    const RenderWork work = render_next_work(scheduler);
    EXPECT_EQ(work.path_trace.start_sample, sample);
    EXPECT_EQ(work.path_trace.num_samples, 1);
    EXPECT_EQ(work.init_render_buffers, sample == 0);
    EXPECT_EQ(work.tile.denoise, sample == 3);
  }
  EXPECT_TRUE(scheduler.done());
  EXPECT_EQ(scheduler.get_num_rendered_samples(), 4);
}

/* In the viewport every work is a new frame for DLSS, which accumulates them itself. */
TEST(IntegratorRenderScheduler, dlss_viewport_restarts_each_work)
{
  TileManager tile_manager;
  const SessionParams params;
  RenderScheduler scheduler(tile_manager, params);
  set_up_dlss_render(scheduler, 4);

  for (int i = 0; i < 4; i++) {
    const RenderWork work = render_next_work(scheduler);
    EXPECT_EQ(work.path_trace.start_sample, 0);
    EXPECT_EQ(work.path_trace.num_samples, 1);
    EXPECT_TRUE(work.init_render_buffers);
    EXPECT_TRUE(work.tile.denoise);
  }
  EXPECT_TRUE(scheduler.done());
  EXPECT_EQ(scheduler.get_num_rendered_samples(), 1);
}

CCL_NAMESPACE_END
