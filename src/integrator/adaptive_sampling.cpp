/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "integrator/adaptive_sampling.h"

#include "util/algorithm.h"
#include "util/math.h"

CCL_NAMESPACE_BEGIN

AdaptiveSampling::AdaptiveSampling() = default;

int AdaptiveSampling::align_samples(const int start_sample, const int num_samples) const
{
  if (!use) {
    return num_samples;
  }

  /*
   * The naive implementation goes as following:
   *
   *   int count = 1;
   *   while (!need_filter(start_sample + count - 1) && count < num_samples) {
   *     ++count;
   *   }
   *   return count;
   */

  /* 0-based sample index at which first filtering will happen. */
  const int first_filter_sample = (min_samples + 1) | (adaptive_step - 1);

  /* Allow as many samples as possible until the first filter sample. */
  if (start_sample + num_samples <= first_filter_sample) {
    return num_samples;
  }

  const int next_filter_sample = max(first_filter_sample, start_sample | (adaptive_step - 1));

  const int num_samples_until_filter = next_filter_sample - start_sample + 1;

  return min(num_samples_until_filter, num_samples);
}

bool AdaptiveSampling::need_filter(const int sample) const
{
  if (!use) {
    return false;
  }

  if (sample <= min_samples) {
    return false;
  }

  return (sample & (adaptive_step - 1)) == (adaptive_step - 1);
}

float adaptive_sampling_denoised_error(const float *half_a,
                                       const float *half_b,
                                       const int width,
                                       const int height,
                                       vector<float> *block_errors_out)
{
  constexpr int block_size = ADAPTIVE_SAMPLING_DENOISED_BLOCK_SIZE;
  constexpr float percentile = 0.999f;

  vector<float> block_errors;
  for (int block_y = 0; block_y < height; block_y += block_size) {
    for (int block_x = 0; block_x < width; block_x += block_size) {
      float error_sum = 0.0f;
      float intensity_sum = 0.0f;
      const int num_x = min(block_size, width - block_x);
      const int num_y = min(block_size, height - block_y);
      for (int y = block_y; y < block_y + num_y; y++) {
        for (int x = block_x; x < block_x + num_x; x++) {
          const float *a = half_a + (size_t(y) * width + x) * 4;
          const float *b = half_b + (size_t(y) * width + x) * 4;
          for (int c = 0; c < 3; c++) {
            error_sum += fabsf(a[c] - b[c]) * 0.5f;
            intensity_sum += (a[c] + b[c]) * 0.5f;
          }
        }
      }
      const float num_pixels = float(num_x * num_y);
      const float error = error_sum / num_pixels;
      const float intensity = max(intensity_sum / num_pixels, 0.0f);
      const float error_normalize = (intensity < 1.0f) ? sqrtf(intensity) : intensity;
      block_errors.push_back(error / (0.0001f + error_normalize));
    }
  }

  if (block_errors_out) {
    *block_errors_out = block_errors;
  }

  if (block_errors.empty()) {
    return 0.0f;
  }

  const size_t index = min(block_errors.size() - 1, size_t(block_errors.size() * percentile));
  std::nth_element(block_errors.begin(), block_errors.begin() + index, block_errors.end());
  return block_errors[index];
}

CCL_NAMESPACE_END
