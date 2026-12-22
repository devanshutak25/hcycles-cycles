/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* The number an integer render buffer holds for the average of a pass, and the pixels of Karma's
 * ID render vars. Without USD, so it can be checked outside the delegate. */

#include "util/math_base.h"

#include <cmath>

CCL_NAMESPACE_BEGIN

/* Truncated, as Karma does, but not where only the averaging missed an integer: the mean of 82
 * samples of 7 is 6.9999995. The error grows with the samples and the value, from 5e-6 of the
 * value at 300 samples to 5e-5 at 3000. So from 10000 on, where the error can reach half an
 * integer, every value goes to the nearest one. The depth of the background is above the range of
 * the integers. */
inline int32_t int_pixel_from_float(float value)
{
  if (isnan_safe(value)) {
    return 0;
  }
  const float nearest = roundf(value);
  if (fabsf(value - nearest) <= 5e-5f * fabsf(nearest)) {
    value = nearest;
  }
  return static_cast<int32_t>(clamp(value, -2147483648.0f, 2147483520.0f));
}

/* Karma's ID render vars from an ID pass, which holds the ID + 1 and 0 for none: the ID (`none`
 * where there is none) in the first channel and 0 in the others, in place. */
inline void karma_ids_from_pass(float *data,
                                const size_t num_pixels,
                                const size_t channels,
                                const float none)
{
  for (size_t i = 0; i < num_pixels; ++i) {
    for (size_t c = 0; c < channels; ++c) {
      float &value = data[i * channels + c];
      value = c == 0 ? max(std::round(value) - 1.0f, none) : 0.0f;
    }
  }
}

CCL_NAMESPACE_END
