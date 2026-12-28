/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* The number an integer render buffer holds for the average of a pass, and the pixels of Karma's
 * ID render vars. Without USD, so it can be checked outside the delegate. */

#include "util/math_base.h"

#include <cmath>
#include <string_view>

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

/* Several render vars may share the same pass and disagree about its background or offset.
 * Keep the source on the binding. The buffer format is known only when the tile is written. */
enum class AovIdSource { Other, Hydra, Karma, KarmaElement };

inline AovIdSource aov_id_source(const std::string_view name)
{
  if (name == "primId" || name == "instanceId" || name == "elementId") {
    return AovIdSource::Hydra;
  }
  if (name == "ray:primid" || name == "ray:objectid") {
    return AovIdSource::Karma;
  }
  return name == "ray:element" ? AovIdSource::KarmaElement : AovIdSource::Other;
}

struct AovIdRead {
  enum class Format { ScalarInt, VectorInt, Other };

  AovIdSource source;
  Format format;
  bool viewport;
  bool index_pass;

  /* No bake margin or shifts, even in float images and for the object and material indices. */
  bool holds_ids() const
  {
    return source != AovIdSource::Other || index_pass;
  }

  /* WritePixels subtracts one for picking and Karma's scalar integer IDs. Hydra IDs in husk
   * retain the pass encoding, just as in float images. */
  bool subtract_in_buffer() const
  {
    return format == Format::ScalarInt &&
           (source == AovIdSource::Karma || (source == AovIdSource::Hydra && viewport));
  }

  void convert(float *data, const size_t num_pixels, const size_t channels) const
  {
    if (source == AovIdSource::Karma && !subtract_in_buffer()) {
      karma_ids_from_pass(data, num_pixels, channels, -1.0f);
    }
    else if (source == AovIdSource::KarmaElement) {
      /* The same polygon index as ray:primid, but zero for curves and background. */
      karma_ids_from_pass(data, num_pixels, channels, 0.0f);
    }
  }

  void round_integer_ids(float *data, const size_t count) const
  {
    if (holds_ids() && format != Format::Other) {
      /* Averaging samples can leave a large polygon index just below the ID. */
      for (size_t i = 0; i < count; ++i) {
        data[i] = std::round(data[i]);
      }
    }
  }
};

CCL_NAMESPACE_END
