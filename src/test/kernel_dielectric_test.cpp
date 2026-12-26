/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "kernel/types.h"

#include "kernel/closure/bsdf_microfacet.h"

CCL_NAMESPACE_BEGIN

/* The random number that gives a wavelength (um). */
static float rand_for_wavelength(const float wavelength)
{
  float low = 0.0f;
  float high = 1.0f;
  const bool increasing = sample_wavelength(0.9f) > sample_wavelength(0.1f);
  for (int i = 0; i < 40; i++) {
    const float middle = 0.5f * (low + high);
    ((sample_wavelength(middle) < wavelength) == increasing ? low : high) = middle;
  }
  return low;
}

/* Relative IOR of glass (1.5, Abbe number 20) with a medium outside, seen from either side. */
static float glass_ior(const float outside, const float wavelength, const bool backfacing)
{
  ShaderData sd = {};
  sd.shader_flag = SD_REQUIRES_WAVELENGTH;
  sd.runtime_flag = backfacing ? SR_BACKFACING : 0;
  sd.opposite_ior = outside;
  sd.rand_wavelength = rand_for_wavelength(wavelength);
  const float ior = 1.5f / outside;
  const float result = bsdf_glass_ior(&sd, backfacing ? 1.0f / ior : ior, 1.0f / 20.0f);
  EXPECT_TRUE(sd.runtime_flag & SR_BSDF_HAS_DISPERSION);
  return backfacing ? 1.0f / result : result;
}

TEST(Dielectric, dispersion_in_a_medium)
{
  for (const float outside : {1.0f, 1.33f, 1.7f}) {
    for (const bool backfacing : {false, true}) {
      const float n_d = glass_ior(outside, 0.5876f, backfacing) * outside;
      const float n_F = glass_ior(outside, 0.4861f, backfacing) * outside;
      const float n_C = glass_ior(outside, 0.6563f, backfacing) * outside;
      EXPECT_NEAR(n_d, 1.5f, 1e-4f);
      /* The definition of the Abbe number, for the IOR against air. */
      EXPECT_NEAR((n_d - 1.0f) / (n_F - n_C), 20.0f, 0.1f);

      /* The angle between blue and red after a refraction at 40 degrees, by Snell's law. */
      const float sin_i = sinf(40.0f * M_PI_F / 180.0f);
      const float angle = asinf(sin_i * outside / n_C) - asinf(sin_i * outside / n_F);
      const float expected = asinf(sin_i * outside / (1.5f - 0.0075f)) -
                             asinf(sin_i * outside / (1.5f + 0.0175f));
      EXPECT_NEAR(angle / expected, 1.0f, 0.03f);
    }
  }
}

CCL_NAMESPACE_END
