/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "integrator/adaptive_sampling.h"
#include "util/vector.h"

CCL_NAMESPACE_BEGIN

TEST(AdaptiveSampling, schedule_samples)
{
  AdaptiveSampling adaptive_sampling;
  adaptive_sampling.use = true;
  adaptive_sampling.min_samples = 0;
  adaptive_sampling.adaptive_step = 4;

  for (int sample = 2; sample < 32; ++sample) {
    for (int num_samples = 8; num_samples < 32; ++num_samples) {
      const int num_samples_aligned = adaptive_sampling.align_samples(sample, num_samples);
      /* NOTE: `sample + num_samples_aligned` is the number of samples after rendering, so need
       * to convert this to the 0-based index of the last sample. */
      EXPECT_TRUE(adaptive_sampling.need_filter(sample + num_samples_aligned - 1));
    }
  }
}

TEST(AdaptiveSampling, align_samples)
{
  AdaptiveSampling adaptive_sampling;
  adaptive_sampling.use = true;
  adaptive_sampling.min_samples = 11 /* Rounded result of `sqrt(128)`. */;
  adaptive_sampling.adaptive_step = 4;

  /* Filtering will happen at the following samples:
   * 15, 19, 23, 27, 31, 35, 39, 43 */

  /* Requested sample and number of samples will result in number of samples lower than
   * `min_samples`. */
  EXPECT_EQ(adaptive_sampling.align_samples(0, 4), 4);
  EXPECT_EQ(adaptive_sampling.align_samples(0, 7), 7);

  /* Request number of samples higher than the minimum samples before filter, but prior to the
   * first sample at which filtering will happen. */
  EXPECT_EQ(adaptive_sampling.align_samples(0, 15), 15);

  /* When rendering many samples from the very beginning, limit number of samples by the first
   * sample at which filtering is to happen. */
  EXPECT_EQ(adaptive_sampling.align_samples(0, 16), 16);
  EXPECT_EQ(adaptive_sampling.align_samples(0, 17), 16);
  EXPECT_EQ(adaptive_sampling.align_samples(0, 20), 16);
  EXPECT_EQ(adaptive_sampling.align_samples(0, 60), 16);

  /* Similar to above, but start sample is not 0. */
  EXPECT_EQ(adaptive_sampling.align_samples(9, 8), 7);
  EXPECT_EQ(adaptive_sampling.align_samples(9, 20), 7);
  EXPECT_EQ(adaptive_sampling.align_samples(9, 60), 7);

  /* Start sample is past the minimum required samples, but prior to the first filter sample. */
  EXPECT_EQ(adaptive_sampling.align_samples(12, 6), 4);
  EXPECT_EQ(adaptive_sampling.align_samples(12, 20), 4);
  EXPECT_EQ(adaptive_sampling.align_samples(12, 60), 4);

  /* Start sample is the sample which is to be filtered. */
  EXPECT_EQ(adaptive_sampling.align_samples(15, 4), 1);
  EXPECT_EQ(adaptive_sampling.align_samples(15, 6), 1);
  EXPECT_EQ(adaptive_sampling.align_samples(15, 10), 1);
  EXPECT_EQ(adaptive_sampling.align_samples(58, 2), 2);

  /* Start sample is past the sample which is to be filtered. */
  EXPECT_EQ(adaptive_sampling.align_samples(16, 3), 3);
  EXPECT_EQ(adaptive_sampling.align_samples(16, 4), 4);
  EXPECT_EQ(adaptive_sampling.align_samples(16, 5), 4);
  EXPECT_EQ(adaptive_sampling.align_samples(16, 10), 4);

  /* Should never exceed requested number of samples. */
  EXPECT_EQ(adaptive_sampling.align_samples(15, 2), 1);
  EXPECT_EQ(adaptive_sampling.align_samples(16, 2), 2);
  EXPECT_EQ(adaptive_sampling.align_samples(17, 2), 2);
  EXPECT_EQ(adaptive_sampling.align_samples(18, 2), 2);
}

TEST(AdaptiveSampling, need_filter)
{
  AdaptiveSampling adaptive_sampling;
  adaptive_sampling.use = true;
  adaptive_sampling.min_samples = 11 /* Rounded result of `sqrt(128)`. */;
  adaptive_sampling.adaptive_step = 4;

  const vector<int> expected_samples_to_filter = {
      {15, 19, 23, 27, 31, 35, 39, 43, 47, 51, 55, 59}};

  vector<int> actual_samples_to_filter;
  for (int sample = 0; sample < 60; ++sample) {
    if (adaptive_sampling.need_filter(sample)) {
      actual_samples_to_filter.push_back(sample);
    }
  }

  EXPECT_EQ(actual_samples_to_filter, expected_samples_to_filter);
}

TEST(AdaptiveSampling, denoised_error)
{
  /* 80 x 25 blocks of 8 x 8 pixels: the 99.9th percentile is the second largest block error. */
  const int width = 640;
  const int height = 200;
  vector<float> half_a(width * height * 4, 0.5f);
  vector<float> half_b(width * height * 4, 0.5f);

  /* Equal halves have no error. */
  EXPECT_EQ(adaptive_sampling_denoised_error(half_a.data(), half_b.data(), width, height), 0.0f);

  /* Half the difference of the halves over the intensity (sum of RGB 1.5, above 1). */
  for (int i = 0; i < width * height; i++) {
    for (int c = 0; c < 3; c++) {
      half_a[i * 4 + c] = 0.51f;
      half_b[i * 4 + c] = 0.49f;
    }
  }
  const float expected = 0.03f / (0.0001f + 1.5f);
  EXPECT_NEAR(adaptive_sampling_denoised_error(half_a.data(), half_b.data(), width, height),
              expected,
              1e-5f);

  /* One noisy block is ignored by the percentile, two are not. */
  const auto set_block_noisy = [&](const int block_x) {
    for (int y = 0; y < 8; y++) {
      for (int x = block_x * 8; x < block_x * 8 + 8; x++) {
        half_a[(y * width + x) * 4] = 1.5f;
      }
    }
  };
  set_block_noisy(0);
  EXPECT_NEAR(adaptive_sampling_denoised_error(half_a.data(), half_b.data(), width, height),
              expected,
              1e-5f);
  set_block_noisy(1);
  vector<float> block_errors;
  EXPECT_GT(
      adaptive_sampling_denoised_error(half_a.data(), half_b.data(), width, height, &block_errors),
      10.0f * expected);

  /* The error of each block, row by row. */
  ASSERT_EQ(block_errors.size(), 80 * 25);
  EXPECT_GT(block_errors[0], 10.0f * expected);
  EXPECT_GT(block_errors[1], 10.0f * expected);
  EXPECT_NEAR(block_errors[2], expected, 1e-5f);
  EXPECT_NEAR(block_errors[80], expected, 1e-5f);
}

CCL_NAMESPACE_END
