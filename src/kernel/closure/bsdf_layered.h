/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* Exact layered BSDF: a rough dielectric coat over a Lambert or rough conductor base, with an
 * absorbing and scattering medium in between. The BSDF value is estimated without bias by a
 * position-free random walk through the layers:
 *
 * "Position-Free Monte Carlo Simulation for Arbitrary Layered BSDFs"
 * Yu Guo, Milos Hasan, Ling-Qi Yan, Shuang Zhao. ACM Trans. Graph. 37(6), 2018.
 *
 * The walk follows the structure of pbrt-v4's LayeredBxDF (next event estimation at every vertex,
 * power heuristic, Russian roulette). Sampling uses a deterministic proxy mixture, so the pdf of a
 * sampled direction is exactly the pdf returned by the evaluation, which MIS requires. */

#include "kernel/closure/alloc.h"
#include "kernel/closure/bsdf_microfacet.h"
#include "kernel/closure/bsdf_util.h"
#include "kernel/sample/lcg.h"
#include "kernel/sample/mapping.h"
#include "kernel/sample/mis.h"

#include "util/hash.h"

CCL_NAMESPACE_BEGIN

/* Longest random walk inside the layers (interface and medium events). Russian roulette ends most
 * walks within a few events; the bound only cuts long diffusion in thick white media. The walk
 * length grows with the square of the scattering depth, which is clamped to 4 so the cut energy
 * stays below 1 % (white base, white medium). */
#define LAYERED_MAX_DEPTH 256

struct LayeredBsdf {
  SHADER_CLOSURE_BASE;

  /* Lambert albedo, or the normal incidence reflectance of the (Schlick) conductor. */
  Spectrum base_color;
  /* Absorption of the layer medium, as optical depth at normal incidence (-log of the tint). */
  Spectrum sigma_a;
  /* GGX alpha and relative IOR of the coat interface. */
  float coat_alpha;
  float coat_ior;
  /* GGX alpha of the conductor base. A negative value selects the Lambert base. */
  float base_alpha;
  /* Grey isotropic scattering of the layer medium, as optical depth at normal incidence. */
  float sigma_s;
};

static_assert(sizeof(ShaderClosure) >= sizeof(LayeredBsdf), "LayeredBsdf is too large!");

/* All functions below work in the local frame of the closure (z = normal, +z = outside). The
 * direction arguments follow pbrt: `wo` towards the viewer, `wi` towards the light, both pointing
 * away from the interface they touch. */

ccl_device_inline float2 layered_rand2(ccl_private uint *rng)
{
  const float x = lcg_step_float(rng);
  const float y = lcg_step_float(rng);
  return make_float2(x, y);
}

/* Transmittance through the layer for a vertical distance `dz` along `w`. */
ccl_device_inline Spectrum layered_tr(const Spectrum sigma, const float dz, const float3 w)
{
  return exp(-sigma * (fabsf(dz) / fmaxf(fabsf(w.z), 1e-6f)));
}

/* Fresnel with `eta` = inside / outside IOR, for a cosine measured on either side. */
ccl_device_inline float layered_fresnel(const float cos_theta, const float eta)
{
  return fresnel_dielectric_cos(cos_theta, (cos_theta < 0.0f) ? 1.0f / eta : eta);
}

/* Density of the visible normal `wm` seen from `w`. */
ccl_device_inline float layered_ggx_vis_pdf(const float alpha2, const float3 w, const float3 wm)
{
  return bsdf_G<MicrofacetType::GGX>(alpha2, w.z) / fabsf(w.z) *
         bsdf_D<MicrofacetType::GGX>(alpha2, wm.z) * fabsf(dot(w, wm));
}

/* Sample a visible normal (upper hemisphere) for `w` on either side. */
ccl_device_inline float3 layered_ggx_sample_wm(const float alpha, const float3 w, const float2 rand)
{
  return microfacet_ggx_sample_vndf((w.z < 0.0f) ? -w : w, alpha, alpha, rand);
}

/* Pdf of a GGX reflection sampled from the visible normals of `wo`, both above the surface. */
ccl_device_inline float layered_ggx_reflect_pdf(const float alpha, const float3 wo, const float3 wi)
{
  const float3 wm = normalize(wo + wi);
  return layered_ggx_vis_pdf(sqr(alpha), wo, wm) / (4.0f * dot(wo, wm));
}

ccl_device_inline bool layered_refract(const float3 w,
                                       float3 n,
                                       float eta,
                                       ccl_private float *etap,
                                       ccl_private float3 *wt)
{
  float cos_i = dot(n, w);
  if (cos_i < 0.0f) {
    eta = 1.0f / eta;
    cos_i = -cos_i;
    n = -n;
  }
  const float sin2_t = fmaxf(0.0f, 1.0f - sqr(cos_i)) / sqr(eta);
  if (sin2_t >= 1.0f) {
    return false;
  }
  const float cos_t = safe_sqrtf(1.0f - sin2_t);
  *wt = -w / eta + (cos_i / eta - cos_t) * n;
  *etap = eta;
  return true;
}

/* Rough dielectric coat (GGX), value for reflection and transmission. `radiance` selects the
 * radiance transport mode (1 / etap^2 scaling of transmission), else importance. */
ccl_device float layered_coat_f(
    const float alpha2, const float eta, const float3 wo, const float3 wi, const bool radiance)
{
  const float cos_o = wo.z;
  const float cos_i = wi.z;
  if (cos_i == 0.0f || cos_o == 0.0f) {
    return 0.0f;
  }
  const bool reflect = cos_i * cos_o > 0.0f;
  const float etap = reflect ? 1.0f : ((cos_o > 0.0f) ? eta : 1.0f / eta);
  float3 wm = wi * etap + wo;
  if (len_squared(wm) == 0.0f) {
    return 0.0f;
  }
  wm = normalize(wm);
  if (wm.z < 0.0f) {
    wm = -wm;
  }
  if (dot(wm, wi) * cos_i < 0.0f || dot(wm, wo) * cos_o < 0.0f) {
    return 0.0f;
  }
  const float F = layered_fresnel(dot(wo, wm), eta);
  const float DG = bsdf_D<MicrofacetType::GGX>(alpha2, wm.z) *
                   bsdf_G<MicrofacetType::GGX>(alpha2, cos_o, cos_i);
  if (reflect) {
    return DG * F / fabsf(4.0f * cos_i * cos_o);
  }
  const float denom = sqr(dot(wi, wm) + dot(wo, wm) / etap) * cos_i * cos_o;
  const float ft = DG * (1.0f - F) * fabsf(dot(wi, wm) * dot(wo, wm) / denom);
  return radiance ? ft / sqr(etap) : ft;
}

/* Pdf of sampling the transmitted direction `wi` from `wo` with layered_coat_sample(). */
ccl_device float layered_coat_pdf_transmit(const float alpha2,
                                           const float eta,
                                           const float3 wo,
                                           const float3 wi)
{
  const float cos_o = wo.z;
  const float cos_i = wi.z;
  if (cos_i * cos_o >= 0.0f) {
    return 0.0f;
  }
  const float etap = (cos_o > 0.0f) ? eta : 1.0f / eta;
  float3 wm = wi * etap + wo;
  if (len_squared(wm) == 0.0f) {
    return 0.0f;
  }
  wm = normalize(wm);
  if (wm.z < 0.0f) {
    wm = -wm;
  }
  if (dot(wm, wi) * cos_i < 0.0f || dot(wm, wo) * cos_o < 0.0f) {
    return 0.0f;
  }
  if (layered_fresnel(dot(wo, wm), eta) >= 1.0f) {
    return 0.0f;
  }
  const float denom = sqr(dot(wi, wm) + dot(wo, wm) / etap);
  return layered_ggx_vis_pdf(alpha2, wo, wm) * fabsf(dot(wi, wm)) / denom;
}

/* Sample only the reflection or only the transmission of the coat. Returns the BSDF value (no
 * cosine) and the solid angle pdf. */
ccl_device bool layered_coat_sample(const float alpha,
                                    const float eta,
                                    const float3 wo,
                                    const float2 rand,
                                    const bool radiance,
                                    const bool transmit,
                                    ccl_private float *f,
                                    ccl_private float3 *wi,
                                    ccl_private float *pdf)
{
  if (wo.z == 0.0f) {
    return false;
  }
  const float alpha2 = sqr(alpha);
  const float3 wm = layered_ggx_sample_wm(alpha, wo, rand);
  const float cos_om = dot(wo, wm);
  const float R = layered_fresnel(cos_om, eta);

  if (!transmit) {
    *wi = 2.0f * cos_om * wm - wo;
    if (wi->z * wo.z <= 0.0f || cos_om == 0.0f) {
      return false;
    }
    *pdf = layered_ggx_vis_pdf(alpha2, wo, wm) / (4.0f * fabsf(cos_om));
    *f = bsdf_D<MicrofacetType::GGX>(alpha2, wm.z) *
         bsdf_G<MicrofacetType::GGX>(alpha2, wo.z, wi->z) * R / (4.0f * fabsf(wi->z * wo.z));
    return *pdf > 0.0f;
  }

  if (R >= 1.0f) {
    return false;
  }
  float etap;
  if (!layered_refract(wo, wm, eta, &etap, wi) || wi->z * wo.z >= 0.0f) {
    return false;
  }
  const float denom = sqr(dot(*wi, wm) + cos_om / etap);
  *pdf = layered_ggx_vis_pdf(alpha2, wo, wm) * fabsf(dot(*wi, wm)) / denom;
  const float ft = (1.0f - R) * bsdf_D<MicrofacetType::GGX>(alpha2, wm.z) *
                   bsdf_G<MicrofacetType::GGX>(alpha2, wo.z, wi->z) *
                   fabsf(dot(*wi, wm) * cos_om / (wi->z * wo.z * denom));
  *f = radiance ? ft / sqr(etap) : ft;
  return *pdf > 0.0f;
}

ccl_device_inline Spectrum layered_schlick(const Spectrum F0, const float cos_theta)
{
  const float m = 1.0f - saturatef(cos_theta);
  const float m2 = sqr(m);
  return F0 + (one_spectrum() - F0) * (m2 * m2 * m);
}

/* Base value (no cosine) and pdf, for `wo` and `wi` above the base. */
ccl_device Spectrum layered_base_eval(const ccl_private LayeredBsdf *bsdf,
                                      const float3 wo,
                                      const float3 wi,
                                      ccl_private float *pdf)
{
  *pdf = 0.0f;
  if (wo.z <= 0.0f || wi.z <= 0.0f) {
    return zero_spectrum();
  }
  if (bsdf->base_alpha < 0.0f) {
    *pdf = wi.z * M_1_PI_F;
    return bsdf->base_color * M_1_PI_F;
  }
  const float alpha2 = sqr(bsdf->base_alpha);
  const float3 wm = normalize(wo + wi);
  *pdf = layered_ggx_vis_pdf(alpha2, wo, wm) / (4.0f * dot(wo, wm));
  return layered_schlick(bsdf->base_color, dot(wo, wm)) *
         (bsdf_D<MicrofacetType::GGX>(alpha2, wm.z) *
          bsdf_G<MicrofacetType::GGX>(alpha2, wo.z, wi.z) / (4.0f * wo.z * wi.z));
}

ccl_device bool layered_base_sample(const ccl_private LayeredBsdf *bsdf,
                                    const float3 wo,
                                    const float2 rand,
                                    ccl_private Spectrum *f,
                                    ccl_private float3 *wi,
                                    ccl_private float *pdf)
{
  if (wo.z <= 0.0f) {
    return false;
  }
  if (bsdf->base_alpha < 0.0f) {
    const float2 d = sample_uniform_disk(rand);
    *wi = make_float3(d.x, d.y, safe_sqrtf(1.0f - len_squared(d)));
  }
  else {
    const float3 wm = layered_ggx_sample_wm(bsdf->base_alpha, wo, rand);
    *wi = 2.0f * dot(wo, wm) * wm - wo;
  }
  *f = layered_base_eval(bsdf, wo, *wi, pdf);
  return *pdf > 0.0f;
}

/* Unbiased one-sample estimate of the layered BSDF value (no cosine) for `wo` and `wi` above the
 * surface. Not inlined, so the walk does not raise the register count of the callers. */
ccl_device_noinline Spectrum bsdf_layered_f(const ccl_private LayeredBsdf *bsdf,
                                            const float3 wo,
                                            const float3 wi,
                                            uint rng)
{
  const float alpha = bsdf->coat_alpha;
  const float alpha2 = sqr(alpha);
  const float eta = bsdf->coat_ior;
  const float sigma_s = bsdf->sigma_s;
  const Spectrum sigma_a = bsdf->sigma_a;
  const Spectrum sigma_t = sigma_a + make_spectrum(sigma_s);
  /* Isotropic phase function value, equal to its sampling pdf. */
  const float phase = 0.25f * M_1_PI_F;

  /* Reflection at the top interface. */
  Spectrum f = make_spectrum(layered_coat_f(alpha2, eta, wo, wi, true));

  /* Refraction into the layer from the viewer, and from the light (as a virtual light source for
   * next event estimation; importance mode makes its value the radiance mode exit value). */
  float f_o, pdf_o, f_l, pdf_l;
  float3 w, w_l;
  if (!layered_coat_sample(alpha, eta, wo, layered_rand2(&rng), true, true, &f_o, &w, &pdf_o) ||
      !layered_coat_sample(alpha, eta, wi, layered_rand2(&rng), false, true, &f_l, &w_l, &pdf_l))
  {
    return f;
  }
  const float light_weight = f_l / pdf_l;

  Spectrum beta = make_spectrum(f_o * fabsf(w.z) / pdf_o);
  float z = 1.0f;

  for (int depth = 0; depth < LAYERED_MAX_DEPTH; depth++) {
    /* Russian roulette. */
    const float beta_max = reduce_max(beta);
    if (depth > 3 && beta_max < 0.25f) {
      const float q = fmaxf(0.0f, 1.0f - beta_max);
      if (lcg_step_float(&rng) < q) {
        break;
      }
      beta /= 1.0f - q;
    }

    if (sigma_s > 0.0f) {
      /* Free flight in the grey scattering medium, absorption as a weight. */
      const float dz = sample_exponential_distribution(lcg_step_float(&rng),
                                                       sigma_s / fmaxf(fabsf(w.z), 1e-6f));
      const float zp = (w.z > 0.0f) ? z + dz : z - dz;
      if (zp > 0.0f && zp < 1.0f) {
        beta *= layered_tr(sigma_a, zp - z, w);

        /* Next event through the top along the presampled light refraction. */
        f += beta * (phase * power_heuristic(pdf_l, phase) * light_weight) *
             layered_tr(sigma_t, 1.0f - zp, w_l);

        /* Sample the phase function (value / pdf = 1). */
        w = sample_uniform_sphere(layered_rand2(&rng));
        z = zp;

        /* Exit through the top along the sampled direction. */
        if (w.z > 0.0f) {
          const float f_exit = layered_coat_f(alpha2, eta, -w, wi, true);
          if (f_exit > 0.0f) {
            const float mis = power_heuristic(phase,
                                              layered_coat_pdf_transmit(alpha2, eta, wi, -w));
            f += beta * layered_tr(sigma_t, 1.0f - zp, w) * (f_exit * mis);
          }
        }
        continue;
      }
      const float zb = (w.z > 0.0f) ? 1.0f : 0.0f;
      beta *= layered_tr(sigma_a, zb - z, w);
      z = zb;
    }
    else {
      beta *= layered_tr(sigma_a, 1.0f, w);
      z = (z == 1.0f) ? 0.0f : 1.0f;
    }

    if (z == 1.0f) {
      /* Internal reflection at the coat, including total internal reflection. */
      float f_r, pdf_r;
      float3 w_r;
      if (!layered_coat_sample(
              alpha, eta, -w, layered_rand2(&rng), true, false, &f_r, &w_r, &pdf_r))
      {
        break;
      }
      beta *= f_r * fabsf(w_r.z) / pdf_r;
      w = w_r;
    }
    else {
      /* Next event at the base along the presampled light refraction. */
      float pdf_b;
      const Spectrum f_b = layered_base_eval(bsdf, -w, -w_l, &pdf_b);
      if (pdf_b > 0.0f) {
        f += beta * f_b *
             (fabsf(w_l.z) * power_heuristic(pdf_l, pdf_b) * light_weight) *
             layered_tr(sigma_t, 1.0f, w_l);
      }

      /* Sample the base. */
      Spectrum f_s;
      float pdf_s;
      float3 w_s;
      if (!layered_base_sample(bsdf, -w, layered_rand2(&rng), &f_s, &w_s, &pdf_s)) {
        break;
      }
      beta *= f_s * (w_s.z / pdf_s);
      w = w_s;

      /* Exit through the top along the sampled direction. */
      const float f_exit = layered_coat_f(alpha2, eta, -w, wi, true);
      if (f_exit > 0.0f) {
        const float mis = power_heuristic(pdf_s, layered_coat_pdf_transmit(alpha2, eta, wi, -w));
        f += beta * layered_tr(sigma_t, 1.0f, w) * (f_exit * mis);
      }
    }
  }

  return f;
}

/* Lobe probabilities of the proxy sampling distribution (x: coat reflection, y: conductor base,
 * z: cosine) and the alpha of the conductor base lobe (w). Deterministic, so the sampling pdf can
 * be evaluated exactly. */
ccl_device_inline float4 layered_proxy_lobes(const ccl_private LayeredBsdf *bsdf, const float cos_o)
{
  const float F = fresnel_dielectric_cos(cos_o, bsdf->coat_ior);
  const float base = (1.0f - F) * average(bsdf->base_color) * average(exp(-bsdf->sigma_a));
  const float scatter = 1.0f - expf(-2.0f * bsdf->sigma_s);
  float c_base = 0.0f;
  float c_cos = base;
  float alpha = 1.0f;
  if (bsdf->base_alpha >= 0.0f) {
    c_base = base * (1.0f - scatter);
    c_cos = base * scatter;
    alpha = clamp(sqrtf(sqr(bsdf->coat_ior * bsdf->base_alpha) + 2.0f * sqr(bsdf->coat_alpha)),
                  1e-3f,
                  1.0f);
  }
  /* Defensive cosine lobe: full support for multiple scattering and total internal reflection. */
  c_cos += 0.1f * (F + c_base + c_cos) + 1e-3f;
  const float inv_sum = 1.0f / (F + c_base + c_cos);
  return make_float4(F * inv_sum, c_base * inv_sum, c_cos * inv_sum, alpha);
}

ccl_device_inline float layered_proxy_pdf(const ccl_private LayeredBsdf *bsdf,
                                          const float4 lobes,
                                          const float3 wo,
                                          const float3 wi)
{
  float pdf = lobes.x * layered_ggx_reflect_pdf(bsdf->coat_alpha, wo, wi) +
              lobes.z * wi.z * M_1_PI_F;
  if (lobes.y > 0.0f) {
    pdf += lobes.y * layered_ggx_reflect_pdf(lobes.w, wo, wi);
  }
  return pdf;
}

ccl_device_inline uint layered_seed(const uint lcg_state, const float3 wo)
{
  return hash_uint3(
      lcg_state, __float_as_uint(wo.x), __float_as_uint(wo.y) ^ __float_as_uint(wo.z));
}

/* Rough estimate of the directional albedo, for the closure sample weight and passes. */
ccl_device_inline Spectrum bsdf_layered_albedo(const ccl_private LayeredBsdf *bsdf, const float3 wi)
{
  const float F = fresnel_dielectric_cos(dot(bsdf->N, wi), bsdf->coat_ior);
  return make_spectrum(F) + (1.0f - F) * bsdf->base_color * exp(-bsdf->sigma_a);
}

/* Parameters are clamped to the range the walk handles. `coat_tint` is the transmittance of the
 * layer at normal incidence, `coat_scatter` the scattering optical depth. */
ccl_device int bsdf_layered_setup(ccl_private LayeredBsdf *bsdf,
                                  const float3 wi,
                                  const Spectrum base_color,
                                  const bool base_metal,
                                  const float base_roughness,
                                  const float coat_roughness,
                                  const float coat_ior,
                                  const Spectrum coat_tint,
                                  const float coat_scatter)
{
  bsdf->type = CLOSURE_BSDF_LAYERED_ID;
  bsdf->base_color = saturate(base_color);
  /* shortcut: no delta lobes, roughness below ~0.03 (alpha 1e-3) renders as 0.03; upgrade with a
   * singular coat branch if exact mirror coats are needed. */
  bsdf->coat_alpha = fmaxf(sqr(saturatef(coat_roughness)), 1e-3f);
  bsdf->base_alpha = base_metal ? fmaxf(sqr(saturatef(base_roughness)), 1e-3f) : -1.0f;
  /* An IOR close to 1 makes the refraction half vector degenerate. */
  bsdf->coat_ior = clamp(coat_ior, 1.05f, 4.0f);
  bsdf->sigma_a = -log(clamp(coat_tint, make_spectrum(1e-4f), one_spectrum()));
  bsdf->sigma_s = clamp(coat_scatter, 0.0f, 4.0f);

  bsdf->sample_weight *= average(bsdf_layered_albedo(bsdf, wi));

  return SR_BSDF | SR_BSDF_HAS_EVAL;
}

ccl_device Spectrum bsdf_layered_eval(const ccl_private ShaderClosure *sc,
                                      const float3 wi,
                                      const float3 wo,
                                      const uint lcg_state,
                                      ccl_private float *pdf)
{
  const ccl_private LayeredBsdf *bsdf = (const ccl_private LayeredBsdf *)sc;
  float3 X, Y;
  make_orthonormals(bsdf->N, &X, &Y);
  const float3 local_o = to_local(wi, X, Y, bsdf->N);
  const float3 local_i = to_local(wo, X, Y, bsdf->N);
  if (local_o.z <= 0.0f || local_i.z <= 0.0f) {
    *pdf = 0.0f;
    return zero_spectrum();
  }

  *pdf = layered_proxy_pdf(bsdf, layered_proxy_lobes(bsdf, local_o.z), local_o, local_i);
  return bsdf_layered_f(bsdf, local_o, local_i, layered_seed(lcg_state, wo)) * local_i.z;
}

ccl_device int bsdf_layered_sample(const ccl_private ShaderClosure *sc,
                                   const float3 Ng,
                                   const float3 wi,
                                   const float3 rand,
                                   const uint lcg_state,
                                   ccl_private Spectrum *eval,
                                   ccl_private float3 *wo,
                                   ccl_private float *pdf)
{
  const ccl_private LayeredBsdf *bsdf = (const ccl_private LayeredBsdf *)sc;
  float3 X, Y;
  make_orthonormals(bsdf->N, &X, &Y);
  const float3 local_o = to_local(wi, X, Y, bsdf->N);
  if (local_o.z <= 0.0f) {
    return LABEL_NONE;
  }

  const float4 lobes = layered_proxy_lobes(bsdf, local_o.z);
  const float2 rand_xy = make_float2(rand);
  float3 local_i;
  if (rand.z < lobes.x + lobes.y) {
    const float alpha = (rand.z < lobes.x) ? bsdf->coat_alpha : lobes.w;
    const float3 wm = microfacet_ggx_sample_vndf(local_o, alpha, alpha, rand_xy);
    local_i = 2.0f * dot(local_o, wm) * wm - local_o;
  }
  else {
    const float2 d = sample_uniform_disk(rand_xy);
    local_i = make_float3(d.x, d.y, safe_sqrtf(1.0f - len_squared(d)));
  }

  *wo = to_global(local_i, X, Y, bsdf->N);
  if (local_i.z <= 0.0f || dot(Ng, *wo) <= 0.0f) {
    return LABEL_NONE;
  }

  /* Same projection as bsdf_layered_eval(), so both return the same pdf and value. */
  const float3 local_e = to_local(*wo, X, Y, bsdf->N);
  if (local_e.z <= 0.0f) {
    return LABEL_NONE;
  }
  *pdf = layered_proxy_pdf(bsdf, lobes, local_o, local_e);
  *eval = bsdf_layered_f(bsdf, local_o, local_e, layered_seed(lcg_state, *wo)) * local_e.z;
  return LABEL_REFLECT | LABEL_GLOSSY;
}

CCL_NAMESPACE_END
