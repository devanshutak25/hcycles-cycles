/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "hydra/splat_rotation.h"

CCL_NAMESPACE_BEGIN

static Quaternion axis_angle(const float3 axis, const float angle)
{
  const float3 v = normalize(axis) * sinf(angle * 0.5f);
  return make_quaternion(cosf(angle * 0.5f), v.x, v.y, v.z);
}

static float3 rotate(const Quaternion q, const float3 v)
{
  const float3 axis = make_float3(q.x, q.y, q.z);
  return rotate_around_axis(v, normalize(axis), 2.0f * atan2f(len(axis), q.w));
}

static float evaluate(const float3 *coefficients, const float3 direction)
{
  float basis[SplatHarmonicsRotation::NUM];
  SplatHarmonicsRotation::basis(direction, basis);
  float sum = 0.0f;
  for (int i = 0; i < SplatHarmonicsRotation::NUM; i++) {
    sum += basis[i] * coefficients[i].x;
  }
  return sum;
}

/* The turned function in a turned direction is the function in the direction. */
TEST(hydra_splat_rotation, turned_direction)
{
  float3 coefficients[SplatHarmonicsRotation::NUM];
  for (int i = 0; i < SplatHarmonicsRotation::NUM; i++) {
    coefficients[i] = make_float3(sinf(float(3 * i + 1)));
  }
  for (const float angle : {0.0f, 0.3f, M_PI_2_F, 2.5f, M_PI_F}) {
    const Quaternion q = axis_angle(make_float3(0.3f, -1.0f, 0.5f), angle);
    float3 turned[SplatHarmonicsRotation::NUM];
    SplatHarmonicsRotation(q).apply(coefficients, turned);
    for (int i = 0; i < 20; i++) {
      const float3 d = normalize(
          make_float3(sinf(float(i)), cosf(float(2 * i)), sinf(float(5 * i) + 1.0f)));
      const float3 turned_d = (angle == 0.0f) ? d : rotate(q, d);
      EXPECT_NEAR(evaluate(turned, turned_d), evaluate(coefficients, d), 1e-5f);
    }
  }
}

TEST(hydra_splat_rotation, between)
{
  const Quaternion rest = axis_angle(make_float3(1.0f, 2.0f, 0.0f), 0.7f);
  const Quaternion turn = axis_angle(make_float3(0.0f, 1.0f, 1.0f), 1.1f);
  const Quaternion orient = splat_quaternion_multiply(turn, rest);
  EXPECT_TRUE(SplatHarmonicsRotation(turn).is_for(splat_rotation_between(rest, orient)));
  /* The negated quaternion is the same rotation. */
  EXPECT_TRUE(SplatHarmonicsRotation(turn).is_for(splat_rotation_between(-rest, orient)));
  EXPECT_FALSE(SplatHarmonicsRotation(turn).is_for(splat_rotation_between(rest, rest)));
}

CCL_NAMESPACE_END
