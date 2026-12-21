/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* Glinty GGX: the smooth GGX distribution replaced by the distribution of a finite number of
 * microfacets inside the pixel footprint, following the counting method of
 *
 * Real-Time Rendering of Glinty Appearances using Distributed Binomial Laws on Anisotropic Grids
 * X. Deliot and L. Belcour, Computer Graphics Forum 42(8), 2023
 *
 * The footprint is split over the cells of a virtual grid in texture space (two levels of detail,
 * bilinear weights), the projected hemisphere of microfacet normals over a grid of angular cells.
 * Every (spatial cell, angular cell) pair draws the number of its microfacets that face the half
 * vector from a binomial law, approximated by a gated Gaussian with the exact conditional mean
 * and variance. The expected value of the glinty distribution is the smooth GGX distribution, so
 * sampling, MIS and energy compensation stay those of GGX: only the evaluation is scaled. */

#pragma once

#include "kernel/closure/bsdf_microfacet.h"

#include "util/hash.h"
#include "util/math_fast.h"

CCL_NAMESPACE_BEGIN

struct MicrofacetGlint {
  /* Texture coordinate and its screen space derivatives. */
  float2 uv, duv_dx, duv_dy;
  /* Expected number of microfacets per unit area of texture space. */
  float density;
  /* Side of an angular cell on the projected hemisphere of normals. */
  float cell_size;
  /* Random variation of the microfacet count from cell to cell, 0..1. */
  float randomness;
};

/* One extra closure slot, see ShaderGraph::get_num_closures(). */
static_assert(sizeof(MicrofacetGlint) <= sizeof(ShaderClosure), "MicrofacetGlint is too large!");

/* Number of successes of a binomial law with `n` (fractional) trials of probability `p`,
 * from two uniform random numbers. */
ccl_device_forceinline float microfacet_glint_binomial(const float n,
                                                       const float p,
                                                       const float u_gate,
                                                       const float u_count)
{
  const float mean = n * p;
  /* Probability of at least one success, 1 - (1 - p)^n, with series for small p and n * p where
   * the direct form loses all precision. */
  float p_any = 1.0f;
  if (p < 1.0f) {
    const float x = n * ((p < 1e-3f) ? -p * (1.0f + 0.5f * p) : logf(1.0f - p));
    p_any = (x > -1e-3f) ? -x * (1.0f + 0.5f * x) : 1.0f - expf(x);
  }
  if (mean <= p_any) {
    /* Fewer than one success on average: zero or one, with the right mean. */
    return (u_gate < mean) ? 1.0f : 0.0f;
  }
  if (u_gate >= p_any) {
    return 0.0f;
  }
  /* Gaussian with the mean and variance of the count conditioned on at least one success. */
  const float cond_mean = mean / p_any;
  const float cond_var = fmaxf((mean * (1.0f - p) + sqr(mean)) / p_any - sqr(cond_mean), 0.0f);
  const float gauss = M_SQRT2_F * fast_ierff(clamp(2.0f * u_count - 1.0f, -0.99999f, 0.99999f));
  return fmaxf(cond_mean + sqrtf(cond_var) * gauss, 0.0f);
}

/* Ratio of the glinty distribution to the smooth one for the half vector `local_H` (in the
 * shading frame), with `D` the smooth GGX distribution at it. */
ccl_device float microfacet_glint_ratio(const ccl_private MicrofacetGlint *glint,
                                        const float3 local_H,
                                        const float D)
{
  const float cell_area_angular = sqr(glint->cell_size);
  /* Probability of a microfacet normal to fall in the angular cell around H. */
  const float p = D * cell_area_angular;
  if (!(p > 0.0f)) {
    return 0.0f;
  }
  if (p >= 1.0f) {
    return 1.0f;
  }

  /* Footprint area in texture space, at least the area of one microfacet. */
  const float footprint = fabsf(glint->duv_dx.x * glint->duv_dy.y -
                                glint->duv_dx.y * glint->duv_dy.x);
  const float area = fmaxf(footprint, 1.0f / glint->density);
  const float n_total = glint->density * area;

  /* Two levels of the virtual grid, with cells as large as the footprint between them.
   * shortcut: isotropic grid sized by the footprint area, no anisotropic grids of the paper;
   * upgrade if glints smear at grazing angles. */
  const float lod = 0.5f * log2f(area);
  const float lod_lo = floorf(lod);
  const float size_lo = exp2f(lod_lo);
  const float w_hi = exp2f(lod - lod_lo) - 1.0f;

  /* Angular cells of the projected hemisphere around H, bilinear weights. */
  const float2 a = make_float2(local_H.x, local_H.y) / glint->cell_size - make_float2(0.5f, 0.5f);
  const float2 a_floor = floor(a);
  const float2 a_frac = a - a_floor;
  const int ax = int(a_floor.x);
  const int ay = int(a_floor.y);

  float count = 0.0f;
  for (int level = 0; level < 2; level++) {
    const float size = level ? 2.0f * size_lo : size_lo;
    const float w_level = level ? w_hi : 1.0f - w_hi;
    if (w_level <= 0.0f) {
      continue;
    }
    const uint level_id = uint(int(lod_lo) + level + 256);

    const float2 c = glint->uv / size - make_float2(0.5f, 0.5f);
    const float2 c_floor = floor(c);
    const float2 c_frac = c - c_floor;
    const int cx = int(c_floor.x);
    const int cy = int(c_floor.y);

    for (int i = 0; i < 4; i++) {
      const int dx = i & 1;
      const int dy = i >> 1;
      const float w_cell = (dx ? c_frac.x : 1.0f - c_frac.x) * (dy ? c_frac.y : 1.0f - c_frac.y);
      float n = w_level * w_cell * n_total;
      if (n <= 0.0f) {
        continue;
      }
      const uint cell_hash = hash_uint3(uint(cx + dx), uint(cy + dy), level_id);
      if (glint->randomness > 0.0f) {
        n *= 1.0f + glint->randomness * (2.0f * hash_uint_to_float(cell_hash) - 1.0f);
      }

      for (int j = 0; j < 4; j++) {
        const int ex = j & 1;
        const int ey = j >> 1;
        const float w_angle = (ex ? a_frac.x : 1.0f - a_frac.x) *
                              (ey ? a_frac.y : 1.0f - a_frac.y);
        const uint h = hash_uint3(cell_hash, uint(ax + ex), uint(ay + ey));
        count += w_angle *
                 microfacet_glint_binomial(n, p, uint_to_float_excl(h), hash_uint_to_float(h));
      }
    }
  }

  return count / (n_total * p);
}

ccl_device_inline float bsdf_microfacet_glint_ratio(const ccl_private MicrofacetBsdf *bsdf,
                                                    const float3 wi,
                                                    const float3 wo)
{
  const float3 H = safe_normalize(wi + wo);
  float3 X;
  float3 Y;
  if (is_zero(bsdf->T)) {
    make_orthonormals(bsdf->N, &X, &Y);
  }
  else {
    make_orthonormals_tangent(bsdf->N, bsdf->T, &X, &Y);
  }
  const float3 local_H = make_float3(dot(X, H), dot(Y, H), dot(bsdf->N, H));
  const float D = bsdf_aniso_D<MicrofacetType::GGX>(bsdf->alpha_x, bsdf->alpha_y, local_H);
  return microfacet_glint_ratio((const ccl_private MicrofacetGlint *)bsdf->fresnel, local_H, D);
}

ccl_device Spectrum bsdf_microfacet_glint_eval(KernelGlobals kg,
                                               const ccl_private ShaderClosure *sc,
                                               const float3 wi,
                                               const float3 wo,
                                               ccl_private float *pdf)
{
  const Spectrum eval = bsdf_microfacet_ggx_eval(kg, sc, wi, wo, pdf);
  if (is_zero(eval)) {
    return eval;
  }
  return eval * bsdf_microfacet_glint_ratio((const ccl_private MicrofacetBsdf *)sc, wi, wo);
}

ccl_device int bsdf_microfacet_glint_sample(KernelGlobals kg,
                                            const ccl_private ShaderClosure *sc,
                                            const float3 Ng,
                                            const float3 wi,
                                            const float3 rand,
                                            ccl_private Spectrum *eval,
                                            ccl_private float3 *wo,
                                            ccl_private float *pdf,
                                            ccl_private float2 *sampled_roughness,
                                            ccl_private float *eta)
{
  const int label = bsdf_microfacet_ggx_sample(
      kg, sc, Ng, wi, rand, eval, wo, pdf, sampled_roughness, eta);
  if (label & LABEL_GLOSSY) {
    *eval *= bsdf_microfacet_glint_ratio((const ccl_private MicrofacetBsdf *)sc, wi, *wo);
  }
  return label;
}

/* Turn a GGX closure set up by bsdf_microfacet_ggx_setup() into GGX with glints, before its
 * Fresnel setup. The glint data takes the place of the Fresnel data: the closure has a constant
 * Fresnel (color in the weight), so the Fresnel pointer is free. Retroreflection is not
 * supported: the glints are looked up with the half vector of the actual directions. */
ccl_device void bsdf_microfacet_glint_setup(ccl_private MicrofacetBsdf *bsdf,
                                            ccl_private MicrofacetGlint *glint)
{
  kernel_assert(bsdf->fresnel_type == MicrofacetFresnel::NONE);
  bsdf->type = CLOSURE_BSDF_MICROFACET_GGX_GLINT_ID;
  bsdf->retroreflectivity = 0.0f;
  bsdf->fresnel = glint;
}

CCL_NAMESPACE_END
