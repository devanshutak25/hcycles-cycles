/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <algorithm>
#include <cmath>

#include <gtest/gtest.h>

#include "kernel/device/cpu/compat.h"
#include "kernel/device/cpu/globals.h"

#include "kernel/integrator/haze.h"

CCL_NAMESPACE_BEGIN

/* Sum over many steps of a density that is constant below the ground. */
static float mean_density(const float start, const float end, const float ground)
{
  const int num = 200000;
  double sum = 0.0;
  for (int i = 0; i < num; i++) {
    const double h = start + (double(end) - start) * (i + 0.5) / num;
    sum += std::exp(-std::max(h, double(ground)) / HAZE_AEROSOL_SCALE_HEIGHT);
  }
  return float(sum / num);
}

TEST(Haze, mean_density)
{
  /* Level, both sides of the limit of the series, steep, both directions, through the ground. */
  const float ends[] = {0.0f, 1e-6f, 0.01f, 0.364f, 0.366f, 2.0f, 50.0f, -0.05f, -0.3f, -4.0f};
  for (const float start : ends) {
    for (const float end : ends) {
      const float expected = mean_density(start, end, -0.1f);
      EXPECT_NEAR(
          haze_mean_density(start, end, -0.1f, HAZE_AEROSOL_SCALE_HEIGHT) / expected, 1.0f, 2e-4f)
          << start << " to " << end;
    }
  }
}

TEST(Haze, scatter_fraction)
{
  EXPECT_EQ(haze_scatter_fraction(0.0f, 1.0f), 1.0f);
  for (const float x : {1e-6f, 0.0199f, 0.0201f, 1.0f, 100.0f}) {
    EXPECT_NEAR(
        haze_scatter_fraction(x, expf(-x)) / float(-std::expm1(-double(x)) / x), 1.0f, 1e-5f);
  }
}

CCL_NAMESPACE_END
