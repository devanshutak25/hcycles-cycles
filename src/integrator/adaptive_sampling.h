/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "util/vector.h"

CCL_NAMESPACE_BEGIN

class AdaptiveSampling {
 public:
  AdaptiveSampling();

  /* Align number of samples so that they align with the adaptive filtering.
   *
   * Returns the new value for the `num_samples` so that after rendering so many samples on top
   * of `start_sample` filtering is required.
   *
   * The alignment happens in a way that allows to render as many samples as possible without
   * missing any filtering point. This means that the result is "clamped" by the nearest sample
   * at which filtering is needed. This is part of mechanism which ensures that all devices will
   * perform same exact filtering and adaptive sampling, regardless of their performance.
   *
   * `start_sample` is the 0-based index of sample.
   *
   * NOTE: The start sample is included into the number of samples to render. This means that
   * if the number of samples is 1, then the path tracer will render samples [align_samples],
   * if the number of samples is 2, then the path tracer will render samples [align_samples,
   * align_samples + 1] and so on. */
  int align_samples(const int start_sample, const int num_samples) const;

  /* Check whether adaptive sampling filter should happen at this sample.
   * Returns false if the adaptive sampling is not use.
   *
   * `sample` is the 0-based index of sample. */
  bool need_filter(const int sample) const;

  bool use = false;
  int adaptive_step = 0;
  int min_samples = 0;
  float threshold = 0.0f;
  /* Stop sampling when the estimated relative error of the denoised image is below this
   * threshold, zero when not used. See `adaptive_sampling_denoised_error()`. */
  float denoised_threshold = 0.0f;
};

/* Estimate the relative error of a denoised image from the denoised images of two independent
 * halves of its samples, given as RGBA pixels.
 *
 * Half the difference of the halves is the error estimate of the full image, as in the per-pixel
 * convergence check. It is averaged over square blocks and divided by the block's mean intensity,
 * normalized like the convergence check. Block averaging and taking a high percentile of the
 * blocks instead of the maximum follow "Practical Error Estimation for Denoised Monte Carlo Image
 * Synthesis" (Firmino et al. 2024).
 *
 * Returns the block error which 99.9 % of the blocks are below. The error of each block, row by
 * row, goes to `block_errors` when given. */
float adaptive_sampling_denoised_error(const float *half_a,
                                       const float *half_b,
                                       const int width,
                                       const int height,
                                       vector<float> *block_errors = nullptr);

/* Size of the square blocks of `adaptive_sampling_denoised_error()`. */
constexpr int ADAPTIVE_SAMPLING_DENOISED_BLOCK_SIZE = 8;

CCL_NAMESPACE_END
