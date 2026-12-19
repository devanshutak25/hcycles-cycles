/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* Exact layered BSDF: a rough dielectric coat over a diffuse (Lambert or Oren-Nayar) or rough
 * conductor base, with an absorbing and scattering medium in between. The BSDF value is estimated
 * without bias by a position-free random walk through the layers:
 *
 * "Position-Free Monte Carlo Simulation for Arbitrary Layered BSDFs"
 * Yu Guo, Milos Hasan, Ling-Qi Yan, Shuang Zhao. ACM Trans. Graph. 37(6), 2018.
 *
 * The walk follows the structure of pbrt-v4's LayeredBxDF (next event estimation at every vertex,
 * power heuristic, Russian roulette). Sampling uses a deterministic proxy mixture, so the pdf of a
 * sampled direction is exactly the pdf returned by the evaluation, which MIS requires. */

#include "kernel/closure/alloc.h"
#include "kernel/closure/bsdf_microfacet.h"
#include "kernel/closure/bsdf_oren_nayar.h"
#include "kernel/closure/bsdf_util.h"
#include "kernel/sample/lcg.h"
#include "kernel/sample/mapping.h"
#include "kernel/sample/mis.h"

#include "kernel/util/lookup_table.h"

#include "util/hash.h"

CCL_NAMESPACE_BEGIN

/* Longest random walk inside the layers (interface and medium events). Russian roulette ends most
 * walks within a few events; the bound only cuts long diffusion in thick white media. The walk
 * length grows with the square of the scattering depth, which is clamped to 4 so the cut energy
 * stays below 1 % (white base, white medium). */
#define LAYERED_MAX_DEPTH 256

struct LayeredBsdf {
  SHADER_CLOSURE_BASE;

  /* Diffuse albedo, or the normal incidence reflectance of the (Schlick) conductor. */
  Spectrum base_color;
  /* Absorption of the layer medium, as optical depth at normal incidence (-log of the tint). */
  Spectrum sigma_a;
  /* GGX alpha and relative IOR of the coat interface. A negative IOR selects the multiple
   * scattering energy compensation of the coat and of the conductor base. */
  float coat_alpha;
  float coat_ior;
  /* GGX alpha of the conductor base. A negative value selects the diffuse base, with Oren-Nayar
   * roughness -1 - base_alpha (-1: Lambert). */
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

/* Cosine weighted integral of the energy missing from the single scattering conductor base,
 * pi (1 - E_avg), when the energy compensation is on (negative coat IOR), else 0. Same GGX albedo
 * tables as the Metallic BSDF's multiple scattering. A near smooth base loses nothing; the table
 * noise must not blow up the lobe. */
ccl_device_inline float layered_base_missing_avg(KernelGlobals kg,
                                                 const ccl_private LayeredBsdf *bsdf)
{
  if (bsdf->coat_ior > 0.0f || bsdf->base_alpha < 0.0f) {
    return 0.0f;
  }
  const float a = M_PI_F * (1.0f - lookup_table_read(kg,
                                                     sqrtf(bsdf->base_alpha),
                                                     kernel_data.tables.ggx_Eavg,
                                                     GGX_E_RES_ROUGH));
  return (a > 1e-4f) ? a : 0.0f;
}

/* Energy missing from the single scattering conductor base for a direction above it. */
ccl_device_inline float layered_base_missing(KernelGlobals kg,
                                             const ccl_private LayeredBsdf *bsdf,
                                             const float cos_theta)
{
  return fmaxf(0.0f,
               1.0f - lookup_table_read_2D(kg,
                                           sqrtf(bsdf->base_alpha),
                                           mu_to_y_index(cos_theta),
                                           kernel_data.tables.ggx_E,
                                           GGX_E_RES_ROUGH,
                                           GGX_E_RES_MU));
}

/* Base value (no cosine) and pdf, for `wo` and `wi` above the base. With the energy compensation
 * the conductor gets the multiple scattering lobe of Kulla and Conty (see below at the coat),
 * F_ms (1 - E(wo)) (1 - E(wi)) / (pi (1 - E_avg)), sampled with probability 1 - E(wo). */
ccl_device Spectrum layered_base_eval(KernelGlobals kg,
                                      const ccl_private LayeredBsdf *bsdf,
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
    const float roughness = -1.0f - bsdf->base_alpha;
    if (diffuse_roughness_is_almost_zero(roughness)) {
      return bsdf->base_color * M_1_PI_F;
    }
    /* Oren-Nayar of the Diffuse BSDF, with its multiple scattering term when the energy
     * compensation is on, else MaterialX's uncompensated model. Reciprocal, cosine sampled. */
    const float3 n = make_float3(0.0f, 0.0f, 1.0f);
    const OrenNayarParam param = bsdf_oren_nayar_param(
        bsdf->base_color, wo.z, roughness, bsdf->coat_ior < 0.0f);
    return bsdf->base_color * bsdf_oren_nayar_intensity(param, n, wo, wi) / wi.z;
  }
  const float alpha2 = sqr(bsdf->base_alpha);
  const float3 wm = normalize(wo + wi);
  *pdf = layered_ggx_vis_pdf(alpha2, wo, wm) / (4.0f * dot(wo, wm));
  Spectrum f = layered_schlick(bsdf->base_color, dot(wo, wm)) *
               (bsdf_D<MicrofacetType::GGX>(alpha2, wm.z) *
                bsdf_G<MicrofacetType::GGX>(alpha2, wo.z, wi.z) / (4.0f * wo.z * wi.z));

  const float a = layered_base_missing_avg(kg, bsdf);
  if (a > 0.0f) {
    /* Hemispherical average of the Schlick Fresnel, and the colour of the multiple scattering. */
    const Spectrum F_avg = bsdf->base_color + (one_spectrum() - bsdf->base_color) / 21.0f;
    const float E_avg = 1.0f - a * M_1_PI_F;
    const Spectrum F_ms = sqr(F_avg) * E_avg / (one_spectrum() - F_avg * (1.0f - E_avg));
    const float m_o = layered_base_missing(kg, bsdf, wo.z);
    f += F_ms * (m_o * layered_base_missing(kg, bsdf, wi.z) / a);
    *pdf = (1.0f - m_o) * *pdf + m_o * wi.z * M_1_PI_F;
  }
  return f;
}

ccl_device bool layered_base_sample(KernelGlobals kg,
                                    const ccl_private LayeredBsdf *bsdf,
                                    const float3 wo,
                                    float2 rand,
                                    ccl_private Spectrum *f,
                                    ccl_private float3 *wi,
                                    ccl_private float *pdf)
{
  if (wo.z <= 0.0f) {
    return false;
  }
  /* Cosine sampling with probability m (diffuse, or the compensation lobe of the conductor),
   * reusing rand.x. */
  float m = 1.0f;
  if (bsdf->base_alpha >= 0.0f) {
    m = (layered_base_missing_avg(kg, bsdf) > 0.0f) ? layered_base_missing(kg, bsdf, wo.z) : 0.0f;
  }
  if (rand.x < m) {
    rand.x /= m;
    const float2 d = sample_uniform_disk(rand);
    *wi = make_float3(d.x, d.y, safe_sqrtf(1.0f - len_squared(d)));
  }
  else {
    rand.x = (rand.x - m) / (1.0f - m);
    const float3 wm = layered_ggx_sample_wm(bsdf->base_alpha, wo, rand);
    *wi = 2.0f * dot(wo, wm) * wm - wo;
  }
  *f = layered_base_eval(kg, bsdf, wo, *wi, pdf);
  return *pdf > 0.0f;
}

/* Coat interface with its optional multiple scattering energy compensation, in the style of
 * "Revisiting Physically Based Shading at Imageworks" (Kulla, Conty 2017): the GGX coat loses the
 * energy of light that bounces more than once between its microfacets, at every coat event of the
 * walk. The compensation adds cosine lobes k (1 - E(wo)) (1 - E(wi)) for the four side pairs,
 * with E the dielectric albedo tables (both sides) that Cycles' glass already uses. The
 * coefficients make every incident direction lossless on both sides and keep the reciprocity of
 * refraction (k_io = k_oi / eta^2). The transmitted share of the missing energy from outside is
 * the hemispherical average of the smooth Fresnel transmittance. */
struct LayeredCoat {
  float alpha;
  float alpha2;
  float eta;
  bool ms;
  /* Lobe coefficients in importance mode: outside-outside, inside-inside, outside-inside and
   * inside-outside (first index: side of `wo`). */
  float k_oo, k_ii, k_oi, k_io;
  /* Roughness and IOR coordinates of the lookup tables. */
  float rough;
  float z;
};

/* Energy missing from the single scattering coat for a direction on either side. */
ccl_device_inline float layered_coat_missing(KernelGlobals kg,
                                             const ccl_private LayeredCoat *coat,
                                             const float cos_theta)
{
  const int ofs = (cos_theta > 0.0f) ? kernel_data.tables.ggx_glass_E :
                                       kernel_data.tables.ggx_glass_inv_E;
  return fmaxf(0.0f,
               1.0f - lookup_table_read_3D(kg,
                                           coat->rough,
                                           mu_to_y_index(fabsf(cos_theta)),
                                           coat->z,
                                           ofs,
                                           GGX_GLASS_E_RES_ROUGH,
                                           GGX_GLASS_E_RES_MU,
                                           GGX_GLASS_E_RES_IOR));
}

ccl_device LayeredCoat layered_coat_init(KernelGlobals kg, const ccl_private LayeredBsdf *bsdf)
{
  LayeredCoat coat;
  coat.alpha = bsdf->coat_alpha;
  coat.alpha2 = sqr(bsdf->coat_alpha);
  coat.eta = fabsf(bsdf->coat_ior);
  coat.ms = false;
  coat.k_oo = coat.k_ii = coat.k_oi = coat.k_io = 0.0f;
  coat.rough = sqrtf(bsdf->coat_alpha);
  coat.z = ior_to_z_index(coat.eta);
  if (bsdf->coat_ior > 0.0f) {
    return coat;
  }

  /* Cosine weighted integrals of the missing energy, pi (1 - E_avg), outside and inside. */
  const float a_o = M_PI_F * (1.0f - lookup_table_read_2D(kg,
                                                          coat.rough,
                                                          coat.z,
                                                          kernel_data.tables.ggx_glass_Eavg,
                                                          GGX_GLASS_E_RES_ROUGH,
                                                          GGX_GLASS_E_RES_IOR));
  const float a_i = M_PI_F * (1.0f - lookup_table_read_2D(kg,
                                                          coat.rough,
                                                          coat.z,
                                                          kernel_data.tables.ggx_glass_inv_Eavg,
                                                          GGX_GLASS_E_RES_ROUGH,
                                                          GGX_GLASS_E_RES_IOR));
  /* A near smooth coat loses nothing; the table noise must not blow up the coefficients. */
  if (a_o < 1e-4f || a_i < 1e-4f) {
    return coat;
  }
  /* Average Fresnel reflectance of the smooth interface (Kulla-Conty fit), bounded so that the
   * inside-inside lobe stays non-negative. */
  const float F_avg = (coat.eta - 1.0f) / (4.08567f + 1.00071f * coat.eta);
  const float t = fminf(1.0f - F_avg, sqr(coat.eta) * a_i / a_o);
  coat.ms = true;
  coat.k_oo = (1.0f - t) / a_o;
  coat.k_oi = t / a_i;
  coat.k_io = coat.k_oi / sqr(coat.eta);
  coat.k_ii = (1.0f - coat.k_io * a_o) / a_i;
  return coat;
}

/* Value of the multiple scattering lobes (see layered_coat_f() for the transport modes). */
ccl_device float layered_coat_ms(KernelGlobals kg,
                                 const ccl_private LayeredCoat *coat,
                                 const float3 wo,
                                 const float3 wi,
                                 const bool radiance)
{
  if (!coat->ms || wo.z == 0.0f || wi.z == 0.0f) {
    return 0.0f;
  }
  const bool o_out = wo.z > 0.0f;
  const bool i_out = wi.z > 0.0f;
  /* Radiance mode transmission is the importance mode value with swapped directions. */
  const float k = (o_out == i_out) ? (o_out ? coat->k_oo : coat->k_ii) :
                                     ((o_out != radiance) ? coat->k_oi : coat->k_io);
  return k * layered_coat_missing(kg, coat, wo.z) * layered_coat_missing(kg, coat, wi.z);
}

/* Full coat value: single scattering GGX plus the compensation. */
ccl_device_inline float layered_coat_full_f(KernelGlobals kg,
                                            const ccl_private LayeredCoat *coat,
                                            const float3 wo,
                                            const float3 wi,
                                            const bool radiance)
{
  return layered_coat_f(coat->alpha2, coat->eta, wo, wi, radiance) +
         layered_coat_ms(kg, coat, wo, wi, radiance);
}

/* Pdf of a transmitted direction `wi` sampled from `wo` with layered_coat_full_sample(). */
ccl_device float layered_coat_full_pdf_transmit(KernelGlobals kg,
                                                const ccl_private LayeredCoat *coat,
                                                const float3 wo,
                                                const float3 wi)
{
  const float pdf = layered_coat_pdf_transmit(coat->alpha2, coat->eta, wo, wi);
  if (!coat->ms) {
    return pdf;
  }
  const float p = layered_coat_missing(kg, coat, wo.z);
  return (1.0f - p) * pdf + p * fabsf(wi.z) * M_1_PI_F;
}

/* Sample only the reflection or only the transmission of the coat, including the compensation:
 * a mixture of the GGX lobe and a cosine lobe chosen with the missing energy of `wo`. */
ccl_device bool layered_coat_full_sample(KernelGlobals kg,
                                         const ccl_private LayeredCoat *coat,
                                         const float3 wo,
                                         ccl_private uint *rng,
                                         const bool radiance,
                                         const bool transmit,
                                         ccl_private float *f,
                                         ccl_private float3 *wi,
                                         ccl_private float *pdf)
{
  const float2 rand = layered_rand2(rng);
  if (!coat->ms) {
    return layered_coat_sample(coat->alpha, coat->eta, wo, rand, radiance, transmit, f, wi, pdf);
  }
  const float p = layered_coat_missing(kg, coat, wo.z);
  if (lcg_step_float(rng) < p) {
    const float2 d = sample_uniform_disk(rand);
    const float z = safe_sqrtf(1.0f - len_squared(d));
    *wi = make_float3(d.x, d.y, (transmit == (wo.z > 0.0f)) ? -z : z);
  }
  else if (!layered_coat_sample(
               coat->alpha, coat->eta, wo, rand, radiance, transmit, f, wi, pdf))
  {
    return false;
  }
  const float pdf_ggx = transmit ? layered_coat_pdf_transmit(coat->alpha2, coat->eta, wo, *wi) :
                                   layered_ggx_reflect_pdf(coat->alpha, wo, *wi);
  *pdf = (1.0f - p) * pdf_ggx + p * fabsf(wi->z) * M_1_PI_F;
  *f = layered_coat_full_f(kg, coat, wo, *wi, radiance);
  return *pdf > 0.0f;
}

/* Unbiased one-sample estimate of the layered BSDF value (no cosine) for `wo` and `wi` above the
 * surface. Not inlined, so the walk does not raise the register count of the callers. */
ccl_device_noinline Spectrum bsdf_layered_f(KernelGlobals kg,
                                            const ccl_private LayeredBsdf *bsdf,
                                            const float3 wo,
                                            const float3 wi,
                                            uint rng)
{
  const LayeredCoat coat = layered_coat_init(kg, bsdf);
  const float sigma_s = bsdf->sigma_s;
  const Spectrum sigma_a = bsdf->sigma_a;
  const Spectrum sigma_t = sigma_a + make_spectrum(sigma_s);
  /* Isotropic phase function value, equal to its sampling pdf. */
  const float phase = 0.25f * M_1_PI_F;

  /* Reflection at the top interface. The split closure leaves the single scattering part to its
   * coat closure, see bsdf_layered_split_coat(). */
  Spectrum f = make_spectrum(bsdf->type == CLOSURE_BSDF_LAYERED_DIFFUSE_ID ?
                                 layered_coat_ms(kg, &coat, wo, wi, true) :
                                 layered_coat_full_f(kg, &coat, wo, wi, true));

  /* Refraction into the layer from the viewer, and from the light (as a virtual light source for
   * next event estimation; importance mode makes its value the radiance mode exit value). */
  float f_o, pdf_o, f_l, pdf_l;
  float3 w, w_l;
  if (!layered_coat_full_sample(kg, &coat, wo, &rng, true, true, &f_o, &w, &pdf_o) ||
      !layered_coat_full_sample(kg, &coat, wi, &rng, false, true, &f_l, &w_l, &pdf_l))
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
          const float f_exit = layered_coat_full_f(kg, &coat, -w, wi, true);
          if (f_exit > 0.0f) {
            const float mis = power_heuristic(phase,
                                              layered_coat_full_pdf_transmit(kg, &coat, wi, -w));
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
      if (!layered_coat_full_sample(kg, &coat, -w, &rng, true, false, &f_r, &w_r, &pdf_r))
      {
        break;
      }
      beta *= f_r * fabsf(w_r.z) / pdf_r;
      w = w_r;
    }
    else {
      /* Next event at the base along the presampled light refraction. */
      float pdf_b;
      const Spectrum f_b = layered_base_eval(kg, bsdf, -w, -w_l, &pdf_b);
      if (pdf_b > 0.0f) {
        f += beta * f_b *
             (fabsf(w_l.z) * power_heuristic(pdf_l, pdf_b) * light_weight) *
             layered_tr(sigma_t, 1.0f, w_l);
      }

      /* Sample the base. */
      Spectrum f_s;
      float pdf_s;
      float3 w_s;
      if (!layered_base_sample(kg, bsdf, -w, layered_rand2(&rng), &f_s, &w_s, &pdf_s)) {
        break;
      }
      beta *= f_s * (w_s.z / pdf_s);
      w = w_s;

      /* Exit through the top along the sampled direction. */
      const float f_exit = layered_coat_full_f(kg, &coat, -w, wi, true);
      if (f_exit > 0.0f) {
        const float mis = power_heuristic(pdf_s,
                                          layered_coat_full_pdf_transmit(kg, &coat, wi, -w));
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
  const float eta = fabsf(bsdf->coat_ior);
  const float F = fresnel_dielectric_cos(cos_o, eta);
  const float base = (1.0f - F) * average(bsdf->base_color) * average(exp(-bsdf->sigma_a));
  const float scatter = 1.0f - expf(-2.0f * bsdf->sigma_s);
  const float c_coat = (bsdf->type == CLOSURE_BSDF_LAYERED_DIFFUSE_ID) ? 0.0f : F;
  float c_base = 0.0f;
  float c_cos = base;
  float alpha = 1.0f;
  if (bsdf->base_alpha >= 0.0f) {
    c_base = base * (1.0f - scatter);
    c_cos = base * scatter;
    alpha = clamp(sqrtf(sqr(eta * bsdf->base_alpha) + 2.0f * sqr(bsdf->coat_alpha)),
                  1e-3f,
                  1.0f);
  }
  /* Defensive cosine lobe: full support for multiple scattering and total internal reflection. */
  c_cos += 0.1f * (c_coat + c_base + c_cos) + 1e-3f;
  const float inv_sum = 1.0f / (c_coat + c_base + c_cos);
  return make_float4(c_coat * inv_sum, c_base * inv_sum, c_cos * inv_sum, alpha);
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

/* Squared roughness of the lobes that sample `wo`, weighted by their pdf: the mean alpha^2 of the
 * proxy mixture. Not the roughness of the closure, which has none: see #bsdf_widen_dD. */
ccl_device float bsdf_layered_roughness_squared(const ccl_private ShaderClosure *sc,
                                                const float3 wi,
                                                const float3 wo)
{
  const ccl_private LayeredBsdf *bsdf = (const ccl_private LayeredBsdf *)sc;
  float3 X, Y;
  make_orthonormals(bsdf->N, &X, &Y);
  const float3 local_o = to_local(wi, X, Y, bsdf->N);
  const float3 local_i = to_local(wo, X, Y, bsdf->N);
  if (local_o.z <= 0.0f || local_i.z <= 0.0f) {
    return 1.0f;
  }

  const float4 lobes = layered_proxy_lobes(bsdf, local_o.z);
  const float pdf_coat = lobes.x * layered_ggx_reflect_pdf(bsdf->coat_alpha, local_o, local_i);
  const float pdf_base = (lobes.y > 0.0f) ?
                             lobes.y * layered_ggx_reflect_pdf(lobes.w, local_o, local_i) :
                             0.0f;
  const float pdf_cos = lobes.z * local_i.z * M_1_PI_F;
  return (pdf_coat * sqr(bsdf->coat_alpha) + pdf_base * sqr(lobes.w) + pdf_cos) /
         (pdf_coat + pdf_base + pdf_cos);
}

ccl_device_inline uint layered_seed(const uint lcg_state, const float3 wo)
{
  return hash_uint3(
      lcg_state, __float_as_uint(wo.x), __float_as_uint(wo.y) ^ __float_as_uint(wo.z));
}

/* Rough estimate of the directional albedo, for the closure sample weight and passes. */
ccl_device_inline Spectrum bsdf_layered_albedo(const ccl_private LayeredBsdf *bsdf, const float3 wi)
{
  const float F = fresnel_dielectric_cos(dot(bsdf->N, wi), fabsf(bsdf->coat_ior));
  const Spectrum base = (1.0f - F) * bsdf->base_color * exp(-bsdf->sigma_a);
  return (bsdf->type == CLOSURE_BSDF_LAYERED_DIFFUSE_ID) ? base : make_spectrum(F) + base;
}

/* Parameters are clamped to the range the walk handles. `coat_tint` is the transmittance of the
 * layer at normal incidence, `coat_scatter` the scattering optical depth. */
ccl_device int bsdf_layered_setup(ccl_private LayeredBsdf *bsdf,
                                  const float3 wi,
                                  const Spectrum base_color,
                                  const bool base_metal,
                                  const float base_roughness,
                                  const float diffuse_roughness,
                                  const float coat_roughness,
                                  const float coat_ior,
                                  const Spectrum coat_tint,
                                  const float coat_scatter,
                                  const bool coat_energy_compensation)
{
  bsdf->type = CLOSURE_BSDF_LAYERED_ID;
  bsdf->base_color = saturate(base_color);
  /* shortcut: no delta lobes, roughness below ~0.03 (alpha 1e-3) renders as 0.03; upgrade with a
   * singular coat branch if exact mirror coats are needed. */
  bsdf->coat_alpha = fmaxf(sqr(saturatef(coat_roughness)), 1e-3f);
  bsdf->base_alpha = base_metal ? fmaxf(sqr(saturatef(base_roughness)), 1e-3f) :
                                  -1.0f - saturatef(diffuse_roughness);
  /* An IOR close to 1 makes the refraction half vector degenerate. */
  bsdf->coat_ior = clamp(coat_ior, 1.05f, 4.0f);
  bsdf->sigma_a = -log(clamp(coat_tint, make_spectrum(1e-4f), one_spectrum()));
  bsdf->sigma_s = clamp(coat_scatter, 0.0f, 4.0f);

  bsdf->sample_weight *= average(bsdf_layered_albedo(bsdf, wi));
  if (coat_energy_compensation) {
    bsdf->coat_ior = -bsdf->coat_ior;
  }

  return SR_BSDF | SR_BSDF_HAS_EVAL;
}

/* Split the coat's own reflection off a closure with a diffuse base into a GGX closure. The rest
 * becomes a diffuse closure, so that passes, light path expressions, the diffuse and glossy
 * multipliers of lights and bounce limits treat both parts as they do without layering. The sum
 * is the same. Without room for a second closure the stack stays one glossy closure. */
ccl_device void bsdf_layered_split_coat(ccl_private ShaderData *sd,
                                        ccl_private LayeredBsdf *bsdf)
{
  if (bsdf->base_alpha >= 0.0f) {
    return;
  }
  ccl_private MicrofacetBsdf *coat = (ccl_private MicrofacetBsdf *)bsdf_alloc(
      sd, sizeof(MicrofacetBsdf), bsdf->weight);
  if (!coat) {
    return;
  }
  coat->N = bsdf->N;
  coat->T = zero_float3();
  coat->alpha_x = coat->alpha_y = bsdf->coat_alpha;
  coat->ior = fabsf(bsdf->coat_ior);
  coat->retroreflectivity = 0.0f;
  coat->fresnel = nullptr;
  sd->runtime_flag |= bsdf_microfacet_ggx_setup(coat, sd);
  coat->fresnel_type = MicrofacetFresnel::DIELECTRIC;

  /* Share the sample weight as the proxy of the whole closure does, so that both together sample
   * the same distribution, its defensive part for a black base included. */
  const float4 lobes = layered_proxy_lobes(bsdf, dot(bsdf->N, sd->wi));
  coat->sample_weight = bsdf->sample_weight * lobes.x;
  bsdf->sample_weight *= lobes.z;
  bsdf->type = CLOSURE_BSDF_LAYERED_DIFFUSE_ID;
}

ccl_device Spectrum bsdf_layered_eval(KernelGlobals kg,
                                      const ccl_private ShaderClosure *sc,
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
  return bsdf_layered_f(kg, bsdf, local_o, local_i, layered_seed(lcg_state, wo)) * local_i.z;
}

ccl_device int bsdf_layered_sample(KernelGlobals kg,
                                   const ccl_private ShaderClosure *sc,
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
  *eval = bsdf_layered_f(kg, bsdf, local_o, local_e, layered_seed(lcg_state, *wo)) * local_e.z;
  return LABEL_REFLECT |
         (bsdf->type == CLOSURE_BSDF_LAYERED_DIFFUSE_ID ? LABEL_DIFFUSE : LABEL_GLOSSY);
}

CCL_NAMESPACE_END
