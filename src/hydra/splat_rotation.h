/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* Rotation of the spherical harmonics of Gaussian splats, after SplatHarmonicRotation of Cycles
 * for Houdini (https://github.com/karlisstigis/Cycles-for-Houdini, src/core/gaussian_splats.h,
 * Apache-2.0). Without USD, so it can be checked outside the delegate. */

#include "util/math_quaternion.h"
#include "util/math_spherical_harmonics.h"

#include <algorithm>
#include <cmath>

CCL_NAMESPACE_BEGIN

/* a * b: the rotation b, then a. */
inline Quaternion splat_quaternion_multiply(const Quaternion a, const Quaternion b)
{
  return make_quaternion(a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
                         a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                         a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                         a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w);
}

/* The rotation that turned a splat from `rest` to `orient`, with a positive w. */
inline Quaternion splat_rotation_between(const Quaternion rest, const Quaternion orient)
{
  const Quaternion q = normalized(splat_quaternion_multiply(
      orient, make_quaternion(rest.w, -rest.x, -rest.y, -rest.z)));
  return (q.w < 0.0f) ? -q : q;
}

/* Turns the coefficients of the bands 1 to 3, in the order of PackedSphericalHarmonicsRest. */
class SplatHarmonicsRotation {
 public:
  static constexpr int NUM = PackedSphericalHarmonicsRest::MAX_COEFFICIENTS;

  /* The matrix of the rotation. Its elements are integrals of products of two harmonics over the
   * sphere, for which 4 Gauss-Legendre heights with 8 angles each are exact up to band 3. */
  explicit SplatHarmonicsRotation(const Quaternion rotation) : rotation_(rotation)
  {
    static constexpr float heights[4] = {
        -0.8611363115940526f, -0.3399810435848563f, 0.3399810435848563f, 0.8611363115940526f};
    static constexpr float weights[4] = {
        0.3478548451374538f, 0.6521451548625461f, 0.6521451548625461f, 0.3478548451374538f};
    const float3 axis = make_float3(rotation.x, rotation.y, rotation.z);
    for (int i = 0; i < 4 * 8; i++) {
      const float z = heights[i / 8];
      const float angle = M_2PI_F * float(i % 8) / 8.0f;
      const float r = sqrtf(1.0f - z * z);
      const float3 direction = make_float3(r * cosf(angle), r * sinf(angle), z);
      /* Turned back. */
      const float3 t = -2.0f * cross(axis, direction);
      const float3 source = direction + rotation.w * t - cross(axis, t);

      float to[NUM];
      float from[NUM];
      basis(direction, to);
      basis(source, from);
      const float weight = weights[i / 8] * M_2PI_F / 8.0f;
      for (int band = 1; band <= 3; band++) {
        for (int m = band * band - 1; m < (band + 1) * (band + 1) - 1; m++) {
          for (int n = band * band - 1; n < (band + 1) * (band + 1) - 1; n++) {
            matrix_[m][n] += weight * to[m] * from[n];
          }
        }
      }
    }
  }

  /* Whether this is the matrix of the rotation, up to rounding far below the 8 bits that the
   * coefficients are stored with. */
  bool is_for(const Quaternion rotation) const
  {
    const Quaternion d = rotation - rotation_;
    return dot(d, d) < 1e-12f;
  }

  void apply(const float3 *coefficients, float3 *result) const
  {
    for (int band = 1; band <= 3; band++) {
      for (int m = band * band - 1; m < (band + 1) * (band + 1) - 1; m++) {
        result[m] = zero_float3();
        for (int n = band * band - 1; n < (band + 1) * (band + 1) - 1; n++) {
          result[m] += matrix_[m][n] * coefficients[n];
        }
      }
    }
  }

  static void basis(const float3 v, float *result)
  {
    const float values[NUM] = {spherical_harmonics_polynomial_form<1, -1>(v),
                               spherical_harmonics_polynomial_form<1, 0>(v),
                               spherical_harmonics_polynomial_form<1, 1>(v),
                               spherical_harmonics_polynomial_form<2, -2>(v),
                               spherical_harmonics_polynomial_form<2, -1>(v),
                               spherical_harmonics_polynomial_form<2, 0>(v),
                               spherical_harmonics_polynomial_form<2, 1>(v),
                               spherical_harmonics_polynomial_form<2, 2>(v),
                               spherical_harmonics_polynomial_form<3, -3>(v),
                               spherical_harmonics_polynomial_form<3, -2>(v),
                               spherical_harmonics_polynomial_form<3, -1>(v),
                               spherical_harmonics_polynomial_form<3, 0>(v),
                               spherical_harmonics_polynomial_form<3, 1>(v),
                               spherical_harmonics_polynomial_form<3, 2>(v),
                               spherical_harmonics_polynomial_form<3, 3>(v)};
    std::copy_n(values, NUM, result);
  }

 private:
  Quaternion rotation_;
  float matrix_[NUM][NUM] = {};
};

CCL_NAMESPACE_END
