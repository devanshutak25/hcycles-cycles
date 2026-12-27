/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "kernel/types.h"

#include "kernel/svm/decal.h"

CCL_NAMESPACE_BEGIN

static float radians(const float degrees)
{
  return degrees * (M_PI_F / 180.0f);
}

static float angle_mask(const float degrees, const bool both_sides = false)
{
  return decal_mask(0.5f,
                    cosf(radians(degrees)),
                    0.1f,
                    cosf(radians(80.0f)),
                    cosf(radians(70.0f)),
                    both_sides);
}

TEST(Decal, angle)
{
  EXPECT_EQ(angle_mask(0.0f), 1.0f);
  EXPECT_EQ(angle_mask(69.0f), 1.0f);
  EXPECT_GT(angle_mask(75.0f), 0.1f);
  EXPECT_LT(angle_mask(75.0f), 0.9f);
  EXPECT_EQ(angle_mask(81.0f), 0.0f);
  EXPECT_EQ(angle_mask(180.0f), 0.0f);
  EXPECT_EQ(angle_mask(180.0f, true), 1.0f);
}

TEST(Decal, depth)
{
  const auto mask = [](const float depth, const float fade) {
    return decal_mask(depth, 1.0f, fade, 0.0f, 0.0f, false);
  };
  EXPECT_EQ(mask(0.0f, 0.1f), 0.0f);
  EXPECT_NEAR(mask(0.05f, 0.1f), 0.5f, 1e-5f);
  EXPECT_NEAR(mask(0.95f, 0.1f), 0.5f, 1e-5f);
  EXPECT_EQ(mask(0.5f, 0.1f), 1.0f);
  /* Without a fade the whole box is covered, its ends too. */
  EXPECT_EQ(mask(0.0f, 0.0f), 1.0f);
  EXPECT_EQ(mask(1.0f, 0.0f), 1.0f);
}

TEST(Decal, tangents)
{
  const float3 X = make_float3(2.0f, 0.0f, 0.0f);
  const float3 Y = make_float3(0.0f, 3.0f, 0.0f);
  float3 T, B;

  /* The image is upright on faces to the projector and on faces away from it. */
  for (const float side : {1.0f, -1.0f}) {
    decal_tangents(X, Y, make_float3(0.0f, 0.0f, side), &T, &B);
    EXPECT_NEAR(len(T - make_float3(1.0f, 0.0f, 0.0f)), 0.0f, 1e-6f);
    EXPECT_NEAR(len(B - make_float3(0.0f, 1.0f, 0.0f)), 0.0f, 1e-6f);
  }

  /* Perpendicular to the normal of a tilted face. */
  const float3 N = normalize(make_float3(0.5f, 0.3f, 1.0f));
  decal_tangents(X, Y, N, &T, &B);
  EXPECT_NEAR(dot(T, N), 0.0f, 1e-6f);
  EXPECT_NEAR(dot(B, N), 0.0f, 1e-6f);
  EXPECT_NEAR(dot(T, B), 0.0f, 1e-6f);
  EXPECT_GT(dot(T, X), 0.0f);
  EXPECT_GT(dot(B, Y), 0.0f);
}

CCL_NAMESPACE_END
