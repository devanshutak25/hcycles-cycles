/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "kernel/device/cpu/compat.h"
#include "kernel/device/cpu/globals.h"

#include "kernel/closure/bsdf_microfacet_glint.h"

#include "util/hash.h"

CCL_NAMESPACE_BEGIN

namespace {

/* Mean of the glint ratio over many footprints at random places of texture space, for one half
 * vector. The glinty distribution averages to the smooth one, so the mean is one. */
double glint_mean_ratio(const float density,
                        const float footprint_side,
                        const float cell_size,
                        const float randomness,
                        const float3 local_H,
                        const float D,
                        const int count)
{
  MicrofacetGlint glint;
  glint.duv_dx = make_float2(footprint_side, 0.0f);
  glint.duv_dy = make_float2(0.0f, footprint_side);
  glint.density = density;
  glint.cell_size = cell_size;
  glint.randomness = randomness;

  double sum = 0.0;
  for (int i = 0; i < count; i++) {
    glint.uv = make_float2(hash_uint2_to_float(i, 1), hash_uint2_to_float(i, 2)) * 1000.0f;
    sum += microfacet_glint_ratio(&glint, local_H, D);
  }
  return sum / count;
}

}  // namespace

/* The binomial approximation keeps the mean count n * p, from less than one trial to many. */
TEST(KernelMicrofacetGlint, binomial_mean)
{
  const float trials[] = {0.3f, 1.0f, 2.0f, 3.0f, 10.0f, 100.0f, 1e5f};
  const float probabilities[] = {1e-4f, 0.01f, 0.3f, 0.9f};
  const int count = 200000;
  for (const float n : trials) {
    for (const float p : probabilities) {
      double sum = 0.0;
      for (int i = 0; i < count; i++) {
        sum += microfacet_glint_binomial(
            n, p, hash_uint2_to_float(i, 3), hash_uint2_to_float(i, 4));
      }
      const double mean = sum / count;
      const double expected = double(n) * p;
      /* Five standard deviations of the estimate, plus 2 % for the Gaussian tail clamp. */
      const double sigma = sqrt(expected * (1.0 - p) / count + sqr(expected) / count);
      EXPECT_NEAR(mean, expected, 5.0 * sigma + 0.02 * expected) << "n " << n << " p " << p;
    }
  }
}

/* Sparse glints (less than one microfacet per footprint) up to dense ones: mean one. */
TEST(KernelMicrofacetGlint, ratio_mean_is_one)
{
  const float alpha = 0.3f;
  const float3 H_normal = make_float3(0.0f, 0.0f, 1.0f);
  const float3 H_tilted = normalize(make_float3(0.2f, -0.1f, 1.0f));
  for (const float3 H : {H_normal, H_tilted}) {
    const float D = bsdf_aniso_D<MicrofacetType::GGX>(alpha, alpha, H);
    for (const float density : {1e4f, 1e6f, 1e8f}) {
      for (const float randomness : {0.0f, 1.0f}) {
        const double mean = glint_mean_ratio(density, 1e-3f, 0.04f, randomness, H, D, 400000);
        EXPECT_NEAR(mean, 1.0, 0.05) << "density " << density << " randomness " << randomness;
      }
    }
  }
}

/* A footprint between two grid levels blends them and keeps the mean. */
TEST(KernelMicrofacetGlint, ratio_mean_between_levels)
{
  const float alpha = 0.2f;
  const float3 H = normalize(make_float3(0.05f, 0.1f, 1.0f));
  const float D = bsdf_aniso_D<MicrofacetType::GGX>(alpha, alpha, H);
  for (const float side : {1.4e-3f, 2.9e-3f, 5e-3f}) {
    EXPECT_NEAR(glint_mean_ratio(1e7f, side, 0.02f, 0.0f, H, D, 400000), 1.0, 0.05)
        << "side " << side;
  }
}

/* Dense microfacets in a large footprint converge to the smooth distribution in every pixel. */
TEST(KernelMicrofacetGlint, dense_is_smooth)
{
  MicrofacetGlint glint;
  glint.uv = make_float2(0.3f, 0.7f);
  glint.duv_dx = make_float2(0.01f, 0.0f);
  glint.duv_dy = make_float2(0.0f, 0.01f);
  glint.density = 1e12f;
  glint.cell_size = 0.05f;
  glint.randomness = 0.0f;
  const float3 H = normalize(make_float3(0.1f, 0.0f, 1.0f));
  const float D = bsdf_aniso_D<MicrofacetType::GGX>(0.3f, 0.3f, H);
  EXPECT_NEAR(microfacet_glint_ratio(&glint, H, D), 1.0f, 0.01f);
}

CCL_NAMESPACE_END
