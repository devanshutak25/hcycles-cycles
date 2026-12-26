/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/closure/alloc.h"
#include "kernel/closure/bsdf.h"
#include "kernel/closure/bsdf_util.h"
#include "kernel/closure/bssrdf.h"
#include "kernel/closure/emissive.h"
#include "kernel/closure/openpbr_util.h"
#include "kernel/closure/volume.h"

#include "kernel/geom/curve.h"
#include "kernel/geom/object.h"
#include "kernel/geom/primitive.h"

#include "kernel/svm/math_util.h"
#include "kernel/svm/node_types.h"
#include "kernel/svm/util.h"

#include "kernel/util/colorspace.h"
#include "util/defines.h"

CCL_NAMESPACE_BEGIN

/* Closure Nodes */

ccl_device_inline int svm_node_closure_bsdf_skip(int offset, const uint type)
{
  switch (type) {
    case CLOSURE_BSDF_PRINCIPLED_ID:
      offset += sizeof(SVMNodePrincipledBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_HAIR_CHIANG_ID:
    case CLOSURE_BSDF_HAIR_HUANG_ID:
      offset += sizeof(SVMNodePrincipledHairBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_PHYSICAL_CONDUCTOR:
    case CLOSURE_BSDF_F82_CONDUCTOR:
      offset += sizeof(SVMNodeMetallicBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_DIFFUSE_ID:
    case CLOSURE_BSDF_OREN_NAYAR_ID:
    case CLOSURE_BSDF_BURLEY_ID:
      offset += sizeof(SVMNodeDiffuseBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_SHEEN_ID:
    case CLOSURE_BSDF_ASHIKHMIN_VELVET_ID:
    case CLOSURE_BSDF_TRANSLUCENT_ID:
    case CLOSURE_BSDF_TRANSPARENT_ID:
      offset += sizeof(SVMNodeSimpleBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_RAY_PORTAL_ID:
      offset += sizeof(SVMNodeRayPortalBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_MICROFACET_GGX_ID:
    case CLOSURE_BSDF_MICROFACET_BECKMANN_ID:
    case CLOSURE_BSDF_ASHIKHMIN_SHIRLEY_ID:
    case CLOSURE_BSDF_MICROFACET_MULTI_GGX_ID:
      offset += sizeof(SVMNodeGlossyBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_MICROFACET_GGX_GLINT_ID:
      offset += (sizeof(SVMNodeGlossyBsdfData) + sizeof(SVMNodeGlintBsdfData)) / sizeof(uint);
      break;
    case CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID:
    case CLOSURE_BSDF_MICROFACET_BECKMANN_REFRACTION_ID:
      offset += sizeof(SVMNodeRefractionBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_MICROFACET_GGX_GLASS_ID:
    case CLOSURE_BSDF_MICROFACET_BECKMANN_GLASS_ID:
    case CLOSURE_BSDF_MICROFACET_MULTI_GGX_GLASS_ID:
      offset += sizeof(SVMNodeGlassBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_GLOSSY_TOON_ID:
    case CLOSURE_BSDF_DIFFUSE_TOON_ID:
      offset += sizeof(SVMNodeToonBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_HAIR_REFLECTION_ID:
    case CLOSURE_BSDF_HAIR_TRANSMISSION_ID:
      offset += sizeof(SVMNodeHairBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_LAYERED_ID:
      offset += sizeof(SVMNodeLayeredBsdfData) / sizeof(uint);
      break;
    case CLOSURE_BSSRDF_BURLEY_ID:
    case CLOSURE_BSSRDF_RANDOM_WALK_ID:
    case CLOSURE_BSSRDF_RANDOM_WALK_LEGACY_ID:
    case CLOSURE_BSSRDF_RANDOM_WALK_SKIN_ID:
      offset += sizeof(SVMNodeBssrdfData) / sizeof(uint);
      break;
    case CLOSURE_BSDF_OPEN_PBR_ID:
      offset += sizeof(SVMNodeOpenPBRBsdfData) / sizeof(uint);
      break;
    default:
      offset += sizeof(SVMNodeSimpleBsdfData) / sizeof(uint);
      break;
  }
  return offset;
}

/* Glint parameters of the Glint BSDF. The texture coordinate input carries its screen space
 * derivatives: the node asks for them (GlintBsdfNode::is_texture_node_and_needs_derivatives). */
ccl_device_inline void svm_node_glint_data(const ccl_private ShaderData *sd,
                                           const ccl_private float *ccl_restrict stack,
                                           const ccl_global SVMNodeGlintBsdfData &data,
                                           ccl_private MicrofacetGlint *glint)
{
  const dual3 co = stack_valid(data.vector_offset) ? stack_load<dual3>(stack, data.vector_offset) :
                                                     dual3(make_float3(sd->u, sd->v, 0.0f));
  glint->uv = make_float2(co.val.x, co.val.y);
  glint->duv_dx = make_float2(co.dx.x, co.dx.y);
  glint->duv_dy = make_float2(co.dy.x, co.dy.y);
  /* Density is log10 of the microfacets per unit of texture area. */
  glint->density = exp2f(3.3219281f * clamp(stack_load(stack, data.density), 0.0f, 16.0f));
  glint->cell_size = fmaxf(sqr(saturatef(stack_load(stack, data.glint_roughness))), 1e-3f);
  glint->randomness = saturatef(stack_load(stack, data.randomness));
}

/* Compute emission attenuated by coat and sheen for Principled BSDF, and return the weight of the
 * layers after emission. */
ccl_device_inline Spectrum
principled_bsdf_emission(KernelGlobals kg,
                         ccl_private ShaderData *sd,
                         ccl_private float *ccl_restrict stack,
                         const ccl_global SVMNodePrincipledBsdfData &data,
                         const float3 N,
                         const PathRayVisibility ray_visibility,
                         const uint32_t path_flag,
                         const float mix_weight)
{
  /* We're ignoring closure_weight here since it's always 1 for the Principled BSDF, so there's no
   * point in setting it. */
  Spectrum weight = make_spectrum(mix_weight);

  /* Before any actual shader components, apply transparency. */
  const float alpha = saturatef(stack_load(stack, data.alpha));
  if (alpha < 1.0f) {
    bsdf_transparent_setup(sd, weight * (1.0f - alpha), path_flag);
    weight *= alpha;
  }

  /* First layer: Sheen */
  const float coat_weight = fmaxf(stack_load(stack, data.coat_weight), 0.0f);
  const float sheen_weight = fmaxf(stack_load(stack, data.sheen_weight), 0.0f);

  if (sheen_weight > CLOSURE_WEIGHT_CUTOFF) {
    const Spectrum sheen_tint = rgb_to_spectrum(
        max(stack_load(stack, data.sheen_tint), zero_float3()));
    const float sheen_roughness = saturatef(stack_load(stack, data.sheen_roughness));
    const float3 coat_normal = safe_normalize_fallback(
        stack_load_float3_default(stack, data.coat_normal_offset, N), sd->N);
    const float3 sheen_N = safe_normalize(mix(N, coat_normal, saturatef(coat_weight)));

    const Spectrum closure_weight = sheen_weight * weight;
    const Spectrum albedo = bsdf_sheen_setup(
        kg, sd, closure_weight, rgb_to_spectrum(sheen_tint), sheen_N, sheen_roughness);

    /* Attenuate lower layers */
    weight = closure_layering_weight(albedo, weight);
  }

  /* Second layer: Coat */
  if (coat_weight > CLOSURE_WEIGHT_CUTOFF) {
    Coat coat;
    /* Constant tint: the coat itself is clear, its tint applies below (MaterialX). */
    coat.tint = data.coat_constant_tint ?
                    one_spectrum() :
                    rgb_to_spectrum(max(stack_load(stack, data.coat_tint), zero_float3()));
    /* Nested dielectrics: against the medium outside, like the other dielectric layers (the
     * same in OSL's coat closure). At most as dense: the coat reflects nothing then. */
    coat.ior = fmaxf(stack_load(stack, data.coat_ior) / sd->opposite_ior, 1.0f);
    coat.N = safe_normalize_fallback(stack_load_float3_default(stack, data.coat_normal_offset, N),
                                     sd->N);
    coat.roughness = saturatef(stack_load(stack, data.coat_roughness));
    coat.weight = coat_weight;

    const Spectrum albedo = bsdf_coat_setup(kg, sd, ray_visibility, coat, weight);

    weight = closure_layering_weight(albedo, weight);
    if (data.coat_constant_tint) {
      /* MaterialX's standard_surface graph: the layers below the coat times mix(1, coat_color,
       * coat), the same at every angle. Reloaded here, so the tint is not kept in registers. */
      weight *= mix(one_spectrum(),
                    rgb_to_spectrum(max(stack_load(stack, data.coat_tint), zero_float3())),
                    saturatef(coat_weight));
    }
  }

  /* Emission (attenuated by sheen and coat) */
  const Spectrum emission = rgb_to_spectrum(stack_load(stack, data.emission_color)) *
                            stack_load(stack, data.emission_strength);
  if (!is_zero(emission)) {
    emission_setup(sd, emission * weight);
  }

  return weight;
}

/* Glass closure of the Principled BSDF. When reflection and refraction have their own roughness
 * (`split`), it is set up once per lobe, the other lobe masked by its Fresnel tint: the Fresnel
 * still divides the energy between the two lobes. */
ccl_device_inline void principled_bsdf_glass_setup(KernelGlobals kg,
                                                   ccl_private ShaderData *sd,
                                                   const Spectrum weight,
                                                   const float3 N,
                                                   const float3 T,
                                                   const float alpha_x,
                                                   const float alpha_y,
                                                   const float ior,
                                                   const float inv_abbe,
                                                   const bool reflective,
                                                   const bool refractive,
                                                   const Spectrum reflection_tint,
                                                   const Spectrum transmission_tint,
                                                   const FresnelThinFilm thinfilm,
                                                   const float retroreflectivity,
                                                   const bool split,
                                                   const float2 reflection_alpha,
                                                   const bool is_multiggx)
{
  ccl_private MicrofacetBsdf *bsdf = (ccl_private MicrofacetBsdf *)bsdf_alloc(
      sd, sizeof(MicrofacetBsdf), weight);
  ccl_private FresnelGeneralizedSchlick *fresnel =
      (bsdf != nullptr) ? (ccl_private FresnelGeneralizedSchlick *)closure_alloc_extra(
                              sd, sizeof(FresnelGeneralizedSchlick)) :
                          nullptr;

  if (!bsdf || !fresnel) {
    return;
  }

  const bool backfacing = (sd->runtime_flag & SR_BACKFACING);
  bsdf->N = N;
  bsdf->T = T;
  bsdf->alpha_x = alpha_x;
  bsdf->alpha_y = alpha_y;
  bsdf->retroreflectivity = retroreflectivity;

  bsdf->ior = backfacing ? 1.0f / ior : ior;
  bsdf->ior = bsdf_glass_ior(sd, bsdf->ior, inv_abbe);
  *fresnel = generalized_schlick_setup(
      ior, reflective, refractive, reflection_tint, transmission_tint, thinfilm);

  if (backfacing) {
    adjust_thin_film_ior_at_backface(fresnel->thin_film.ior, bsdf->ior);
  }

  /* setup bsdf */
  sd->runtime_flag |= bsdf_microfacet_ggx_glass_setup(bsdf, sd);

  /* The reflection lobe of a split glass compensates the energy as the whole glass does, where
   * the transmission tint makes up most of the color. */
  const bool glass_energy = split && !refractive && !is_zero(transmission_tint);
  bsdf_microfacet_setup_fresnel_generalized_schlick(
      kg, bsdf, sd->wi, fresnel, is_multiggx && !glass_energy);
  if (is_multiggx && glass_energy) {
    microfacet_ggx_preserve_energy(kg, bsdf, sd->wi, transmission_tint);
  }

  if (split && refractive) {
    microfacet_split_glass_refraction_scale(
        kg,
        bsdf,
        sd->wi,
        fresnel,
        alpha_to_roughness_index(reflection_alpha.x, reflection_alpha.y));
  }
}

/* Nested dielectrics: the OpenPBR coat reflects against the medium outside, as the Principled
 * BSDF's coat (and OSL's coat closure). At most as dense: the coat reflects nothing then. */
ccl_device_inline void openpbr_nested_coat_ior(const ccl_private ShaderData *sd,
                                               ccl_private Coat &coat)
{
  if (coat.weight > 0.0f && sd->opposite_ior != 1.0f) {
    coat.ior = fmaxf(coat.ior / sd->opposite_ior, 1.0f);
  }
}

/* Compute emission attenuated by coat and sheen for OpenPBR BSDF, and return the weight of the
 * layers after emission. */
ccl_device_inline Spectrum openpbr_bsdf_emission(KernelGlobals kg,
                                                 ccl_private ShaderData *sd,
                                                 const ccl_private float *ccl_restrict stack,
                                                 const ccl_global SVMNodeOpenPBRBsdfData &data,
                                                 ccl_private Coat &coat,
                                                 const float3 N,
                                                 const PathRayVisibility ray_visibility,
                                                 const uint32_t path_flag,
                                                 const float mix_weight)
{
  Spectrum weight = make_spectrum(mix_weight);

  /* Before any actual shader components, apply transparency. */
  const float geometry_opacity = saturatef(stack_load(stack, data.geometry_opacity));
  if (geometry_opacity < 1.0f) {
    bsdf_transparent_setup(sd, weight * (1.0f - geometry_opacity), path_flag);
    weight *= geometry_opacity;
  }

  /* First layer: Fuzz */
  const float fuzz_weight = saturatef(stack_load(stack, data.fuzz_weight));
  if (fuzz_weight > CLOSURE_WEIGHT_CUTOFF) {
    const Spectrum fuzz_tint = rgb_to_spectrum(saturate(stack_load(stack, data.fuzz_color)));
    const float fuzz_roughness = saturatef(stack_load(stack, data.fuzz_roughness));
    const float3 fuzz_N = safe_normalize(mix(N, float3(coat.N), coat.weight));
    const Spectrum closure_weight = fuzz_weight * weight;

    const Spectrum albedo = bsdf_sheen_setup(
        kg, sd, closure_weight, fuzz_tint, fuzz_N, fuzz_roughness);

    /* Attenuate lower layers */
    weight = closure_layering_weight(albedo, weight);
  }

  /* Second layer: Coat */
  if (coat.weight > 0.0f) {
    const Spectrum albedo = bsdf_coat_setup(kg, sd, ray_visibility, coat, weight);

    /* Attenuate lower layers */
    weight = closure_layering_weight(albedo, weight);
  }

  /* Emission (attenuated by fuzz and coat) */
  /* OpenPBR 1.2 emission_weight. */
  const float emission_luminance = fmaxf(stack_load(stack, data.emission_luminance), 0.0f) *
                                   saturatef(stack_load(stack, data.emission_weight));
  const float3 emission_color = max(stack_load(stack, data.emission_color), zero_float3());
  const float3 emission = emission_color * emission_luminance;
  if (!is_zero(emission)) {
    emission_setup(sd, rgb_to_spectrum(emission) * weight);
  }

  return weight;
}

template<uint64_t node_feature_mask, ShaderType shader_type>
ccl_device_noinline int svm_node_closure_bsdf(KernelGlobals kg,
                                              ccl_private ShaderData *sd,
                                              ccl_private float *ccl_restrict stack,
                                              Spectrum closure_weight,
                                              const ccl_global SVMNodeClosureBsdf &ccl_restrict
                                                  node,
                                              const PathRayVisibility ray_visibility,
                                              const uint32_t path_flag,
                                              int offset)
{
  ClosureType type = node.closure_type;

  const float mix_weight = stack_load_float_default(stack, node.mix_weight_offset, 1.0f);

  /* Only compute BSDF for surfaces, transparent variable is shared with volume extinction. */
  if constexpr (shader_type != SHADER_TYPE_SURFACE) {
    return svm_node_closure_bsdf_skip(offset, type);
  }

  if (mix_weight == 0.0f) {
    return svm_node_closure_bsdf_skip(offset, type);
  }

  IF_KERNEL_NODES_FEATURE (BSDF) {
  }
  else IF_KERNEL_NODES_FEATURE (EMISSION) {
    if (type != CLOSURE_BSDF_PRINCIPLED_ID && type != CLOSURE_BSDF_OPEN_PBR_ID) {
      /* Only principled and OpenPBR BSDF can have emission. */
      return svm_node_closure_bsdf_skip(offset, type);
    }

    switch (type) {
      case CLOSURE_BSDF_PRINCIPLED_ID: {
        const ccl_global SVMNodePrincipledBsdfData &data = svm_node_get<SVMNodePrincipledBsdfData>(
            kg, &offset);

        /* A surface masked by a nested dielectric has no emission either, as with the BSDFs. */
        if (sd->runtime_flag & SR_PRIORITY_MASKED) {
          return offset;
        }

        float3 N = stack_load_float3_default(stack, data.normal_offset, sd->N);
        N = safe_normalize_fallback(N, sd->N);

        principled_bsdf_emission(kg, sd, stack, data, N, ray_visibility, path_flag, mix_weight);

        break;
      }
      case CLOSURE_BSDF_OPEN_PBR_ID: {
        const ccl_global SVMNodeOpenPBRBsdfData &data = svm_node_get<SVMNodeOpenPBRBsdfData>(
            kg, &offset);

        /* A surface masked by a nested dielectric has no emission either, as with the BSDFs. */
        if (sd->runtime_flag & SR_PRIORITY_MASKED) {
          return offset;
        }

        const float3 N = openpbr_geometry_normal(sd, data, stack);
        Coat coat = openpbr_coat(data, stack, N);
        openpbr_nested_coat_ior(sd, coat);
        openpbr_bsdf_emission(kg, sd, stack, data, coat, N, ray_visibility, path_flag, mix_weight);
        break;
      }
      default:
        kernel_assert(false);
        break;
    }

    return offset;
  }
  else {
    return svm_node_closure_bsdf_skip(offset, type);
  }

  const Spectrum black = zero_spectrum();
  const Spectrum white = one_spectrum();
  switch (type) {
    case CLOSURE_BSDF_PRINCIPLED_ID: {
      const ccl_global SVMNodePrincipledBsdfData &data = svm_node_get<SVMNodePrincipledBsdfData>(
          kg, &offset);

      const float absolute_ior = fmaxf(stack_load(stack, data.ior), 1e-5f);
      /* A thin-walled sheet has no inside, see dielectric_stack_enter_exit(). */
      const bool thin_wall = stack_load(stack, data.thin_wall);
      const float dispersion_scale = saturatef(
          stack_load(stack, data.transmission_dispersion_scale));
      const float abbe_number = fmaxf(stack_load(stack, data.transmission_dispersion_abbe_number),
                                      0.0f);
      const float inv_abbe = safe_divide(dispersion_scale, abbe_number);
      const float transmission_weight = saturatef(stack_load(stack, data.transmission_weight));
      sd->medium_ior = thin_wall ?
                           0.0f :
                           bsdf_medium_ior(
                               kg,
                               sd,
                               absolute_ior,
                               (transmission_weight > CLOSURE_WEIGHT_CUTOFF) ? inv_abbe : 0.0f);
      if (bsdf_dielectric_priority_masked(sd, make_spectrum(mix_weight), path_flag, 0.0f)) {
        break;
      }
      const float ior = absolute_ior / sd->opposite_ior;

      float3 N = stack_load_float3_default(stack, data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      Spectrum weight = principled_bsdf_emission(
          kg, sd, stack, data, N, ray_visibility, path_flag, mix_weight);

      const Spectrum base_color = rgb_to_spectrum(
          max(stack_load(stack, data.base_color), zero_float3()));
      const Spectrum clamped_base_color = min(base_color, white);
      const float roughness = saturatef(stack_load(stack, data.roughness));
      const float3 valid_reflection_N = maybe_ensure_valid_specular_reflection(sd, N);
      const float anisotropic = saturatef(stack_load(stack, data.anisotropic));

      const ClosureType distribution = data.distribution;
      const Spectrum specular_tint = rgb_to_spectrum(
          max(stack_load(stack, data.specular_tint), zero_float3()));

      FresnelThinFilm thinfilm = {stack_load(stack, data.thin_film_thickness),
                                  fmaxf(stack_load(stack, data.thin_film_ior), 1e-5f),
                                  1.0f};
      const float retroreflectivity = saturatef(stack_load(stack, data.retroreflectivity));

      float alpha_x = sqr(roughness);
      float alpha_y = sqr(roughness);
      float aspect = 1.0f;
      float3 T = zero_float3();
      if (anisotropic > 0.0f && stack_valid(data.tangent_offset)) {
        T = stack_load_float3(stack, data.tangent_offset);
        aspect = sqrtf(1.0f - anisotropic * 0.9f);
        alpha_x /= aspect;
        alpha_y *= aspect;
        const float anisotropic_rotation = stack_load(stack, data.anisotropic_rotation);
        if (anisotropic_rotation != 0.0f) {
          T = rotate_around_axis(T, N, anisotropic_rotation * M_2PI_F);
        }
      }

#ifdef __CAUSTICS_TRICKS__
      const bool reflective_caustics = (kernel_data.integrator.caustics_reflective ||
                                        (ray_visibility & PATH_RAY_VISIBILITY_DIFFUSE) == 0);
      const bool refractive_caustics = (kernel_data.integrator.caustics_refractive ||
                                        (ray_visibility & PATH_RAY_VISIBILITY_DIFFUSE) == 0);
#else
      const bool reflective_caustics = true;
      const bool refractive_caustics = true;
#endif

      /* Metallic component */
      const float metallic = saturatef(stack_load(stack, data.metallic));
      if (metallic > CLOSURE_WEIGHT_CUTOFF) {
        if (reflective_caustics) {
          ccl_private MicrofacetBsdf *bsdf = (ccl_private MicrofacetBsdf *)bsdf_alloc(
              sd, sizeof(MicrofacetBsdf), metallic * weight);
          const bool artistic_ior = data.metallic_artistic_ior;
          ccl_private void *fresnel = (bsdf != nullptr) ?
                                          closure_alloc_extra(sd,
                                                              artistic_ior ?
                                                                  sizeof(FresnelConductor) :
                                                                  sizeof(FresnelF82Tint)) :
                                          nullptr;

          if (bsdf && fresnel) {
            bsdf->N = valid_reflection_N;
            bsdf->ior = 1.0f;
            bsdf->T = T;
            bsdf->alpha_x = alpha_x;
            bsdf->alpha_y = alpha_y;
            bsdf->retroreflectivity = retroreflectivity;

            /* setup bsdf */
            sd->runtime_flag |= bsdf_microfacet_ggx_setup(bsdf, sd);
            const bool is_multiggx = (distribution == CLOSURE_BSDF_MICROFACET_MULTI_GGX_GLASS_ID);
            if (artistic_ior) {
              /* MaterialX standard_surface: edge color = specular_color x specular, which arrive
               * as the specular tint and 2 x the specular IOR level. */
              ccl_private FresnelConductor *conductor = (ccl_private FresnelConductor *)fresnel;
              const float level = fmaxf(stack_load(stack, data.specular_ior_level), 0.0f);
              conductor->ior = fresnel_artistic_ior(clamped_base_color,
                                                    min(specular_tint * (2.0f * level), white));
              conductor->thin_film = thinfilm;
              bsdf_microfacet_setup_fresnel_conductor(kg, bsdf, sd->wi, conductor, is_multiggx);
            }
            else {
              ccl_private FresnelF82Tint *f82_tint = (ccl_private FresnelF82Tint *)fresnel;
              f82_tint->f0 = clamped_base_color;
              const Spectrum f82 = min(specular_tint, white);
              f82_tint->thin_film = thinfilm;
              bsdf_microfacet_setup_fresnel_f82_tint(
                  kg, bsdf, sd->wi, f82_tint, f82, is_multiggx);
            }
          }
        }
        /* Attenuate other components */
        weight *= (1.0f - metallic);
      }

      /* Nested dielectrics: against the medium outside. Metals see it as air. */
      thinfilm.ior /= sd->opposite_ior;

      /* Transmission component */
      if (transmission_weight > CLOSURE_WEIGHT_CUTOFF) {
        if (reflective_caustics || refractive_caustics) {
          /* A negative Transmission Roughness takes the Roughness. */
          const float transmission_roughness_in = stack_load(stack, data.transmission_roughness);
          const float transmission_roughness = (transmission_roughness_in < 0.0f) ?
                                                   roughness :
                                                   saturatef(transmission_roughness_in);
          if (thin_wall) {
            bsdf_thin_glass_setup(kg,
                                  sd,
                                  reflective_caustics,
                                  refractive_caustics,
                                  MicrofacetFresnel::GENERALIZED_SCHLICK,
                                  {specular_tint, clamped_base_color},
                                  transmission_weight * weight,
                                  valid_reflection_N,
                                  sqr(roughness),
                                  sqr(transmission_roughness),
                                  ior,
                                  retroreflectivity,
                                  thinfilm,
                                  ray_visibility,
                                  path_flag);
          }
          else {
            const float transmission_alpha_x = sqr(transmission_roughness) / aspect;
            const float transmission_alpha_y = sqr(transmission_roughness) * aspect;
            const Spectrum transmission_tint = sqrt(clamped_base_color);
            const Spectrum glass_weight = transmission_weight * weight;
            const bool is_multiggx = (distribution == CLOSURE_BSDF_MICROFACET_MULTI_GGX_GLASS_ID);

            /* Inside, the lobes of a split glass have no Fresnel LUT to share the energy (IOR < 1,
             * total internal reflection): a smooth reflection next to a rough refraction gained up
             * to 40 % per hit near the critical angle. */
            const bool backfacing = (sd->runtime_flag & SR_BACKFACING);
            const bool transmission_alpha = refractive_caustics &&
                                            (!reflective_caustics || backfacing);
            if (transmission_roughness == roughness || !reflective_caustics ||
                !refractive_caustics || backfacing)
            {
              /* One closure for both lobes. Without reflective caustics only the refraction is
               * left, with its own roughness; inside, both take the transmission roughness. */
              principled_bsdf_glass_setup(kg,
                                          sd,
                                          glass_weight,
                                          valid_reflection_N,
                                          T,
                                          transmission_alpha ? transmission_alpha_x : alpha_x,
                                          transmission_alpha ? transmission_alpha_y : alpha_y,
                                          ior,
                                          inv_abbe,
                                          reflective_caustics,
                                          refractive_caustics,
                                          specular_tint,
                                          transmission_tint,
                                          thinfilm,
                                          retroreflectivity,
                                          false,
                                          zero_float2(),
                                          is_multiggx);
            }
            else {
              /* Reflection and refraction with their own roughness: one closure per lobe. */
              principled_bsdf_glass_setup(kg,
                                          sd,
                                          glass_weight,
                                          valid_reflection_N,
                                          T,
                                          alpha_x,
                                          alpha_y,
                                          ior,
                                          inv_abbe,
                                          true,
                                          false,
                                          specular_tint,
                                          transmission_tint,
                                          thinfilm,
                                          retroreflectivity,
                                          true,
                                          zero_float2(),
                                          is_multiggx);
              principled_bsdf_glass_setup(kg,
                                          sd,
                                          glass_weight,
                                          valid_reflection_N,
                                          T,
                                          transmission_alpha_x,
                                          transmission_alpha_y,
                                          ior,
                                          inv_abbe,
                                          false,
                                          true,
                                          specular_tint,
                                          transmission_tint,
                                          thinfilm,
                                          0.0f,
                                          true,
                                          make_float2(alpha_x, alpha_y),
                                          is_multiggx);
            }
          }
        }
        /* Attenuate other components */
        weight *= (1.0f - transmission_weight);
      }

      /* Apply IOR adjustment */
      const float specular_ior_level = max(stack_load(stack, data.specular_ior_level), 0.0f);
      float eta = ior;
      float f0 = F0_from_ior(eta);
      if (specular_ior_level != 0.5f) {
        f0 *= 2.0f * specular_ior_level;
        eta = ior_from_F0(f0);
        if (ior < 1.0f) {
          eta = 1.0f / eta;
        }
      }

      /* Specular component */
      if (reflective_caustics && (eta != 1.0f || thinfilm.valid())) {
        ccl_private MicrofacetBsdf *bsdf = (ccl_private MicrofacetBsdf *)bsdf_alloc(
            sd, sizeof(MicrofacetBsdf), weight);
        ccl_private FresnelGeneralizedSchlick *fresnel =
            (bsdf != nullptr) ? (ccl_private FresnelGeneralizedSchlick *)closure_alloc_extra(
                                    sd, sizeof(FresnelGeneralizedSchlick)) :
                                nullptr;

        if (bsdf && fresnel) {
          bsdf->N = valid_reflection_N;
          bsdf->ior = eta;
          bsdf->T = T;
          bsdf->alpha_x = alpha_x;
          bsdf->alpha_y = alpha_y;
          bsdf->retroreflectivity = retroreflectivity;

          fresnel->f0 = f0 * specular_tint;
          fresnel->f90 = white;
          fresnel->exponent = -eta;
          fresnel->tint = {white, black};
          fresnel->thin_film = thinfilm;

          /* setup bsdf */
          sd->runtime_flag |= bsdf_microfacet_ggx_setup(bsdf, sd);
          const bool is_multiggx = (distribution == CLOSURE_BSDF_MICROFACET_MULTI_GGX_GLASS_ID);
          bsdf_microfacet_setup_fresnel_generalized_schlick(
              kg, bsdf, sd->wi, fresnel, is_multiggx);

          /* Attenuate lower layers */
          const Spectrum albedo = closure_layer_albedo(kg, sd, (ccl_private ShaderClosure *)bsdf);
          weight = closure_layering_weight(albedo, weight);
        }
      }

      /* Diffuse/Subsurface component */
#ifdef __SUBSURFACE__
      const float subsurface_weight = saturatef(stack_load(stack, data.subsurface_weight));
      if (subsurface_weight > CLOSURE_WEIGHT_CUTOFF) {
        const float anisotropy = stack_load(stack, data.subsurface_anisotropy);
        const Spectrum closure_weight = clamped_base_color * subsurface_weight * weight;
        if (thin_wall) {
          const float diffuse_roughness = saturatef(stack_load(stack, data.diffuse_roughness));
          bsdf_thin_subsurface_setup(
              sd, N, closure_weight, anisotropy, diffuse_roughness, clamped_base_color);
        }
        else {
          const ClosureType subsurface_method = data.subsurface_method;
          ccl_private Bssrdf *bssrdf = bssrdf_alloc(sd, closure_weight);
          if (bssrdf) {
            const float3 subsurface_radius = stack_load(stack, data.subsurface_radius);
            const float subsurface_scale = stack_load(stack, data.subsurface_scale);

            bssrdf->radius = rgb_to_spectrum(
                max(subsurface_radius * subsurface_scale, zero_float3()));
            bssrdf->albedo = clamped_base_color;
            bssrdf->N = maybe_ensure_valid_specular_reflection(sd, N);
            bssrdf->alpha = sqr(roughness);
            /* IOR is clamped to [1.01..3.8] inside bssrdf_setup */
            bssrdf->ior = eta;
            /* Anisotropy is clamped to a valid range inside bssrdf_setup. */
            bssrdf->anisotropy = anisotropy;
            if (subsurface_method == CLOSURE_BSSRDF_RANDOM_WALK_SKIN_ID) {
              bssrdf->ior = stack_load(stack, data.subsurface_ior);
            }

            /* setup bsdf */
            sd->runtime_flag |= bssrdf_setup(sd, bssrdf, path_flag, subsurface_method);
          }
        }
      }
#else
      const float subsurface_weight = 0.0f;
#endif

      const float diffuse_roughness = saturatef(stack_load(stack, data.diffuse_roughness));
      const Spectrum diffuse_weight = base_color * (1.0f - subsurface_weight) * weight;
      if (diffuse_roughness_is_almost_zero(diffuse_roughness)) {
        bsdf_diffuse_setup(sd, N, diffuse_weight);
      }
      else {
        bsdf_oren_nayar_setup(sd,
                              N,
                              diffuse_weight,
                              diffuse_roughness,
                              base_color,
                              data.diffuse_energy_compensation);
      }

      break;
    }
    case CLOSURE_BSDF_OPEN_PBR_ID: {
      const ccl_global SVMNodeOpenPBRBsdfData &data = svm_node_get<SVMNodeOpenPBRBsdfData>(
          kg, &offset);

      /* Nested dielectrics, as for the Principled BSDF: the specular IOR is the medium's. */
      const float absolute_ior = fmaxf(stack_load(stack, data.specular_ior), CLOSURE_EPS);
      const float dispersion_scale = saturatef(
          stack_load(stack, data.transmission_dispersion_scale));
      const float abbe_number = fmaxf(stack_load(stack, data.transmission_dispersion_abbe_number),
                                      CLOSURE_EPS);
      const float inv_abbe = dispersion_scale / abbe_number;
      sd->medium_ior = stack_load(stack, data.geometry_thin_walled) ?
                           0.0f :
                           bsdf_medium_ior(kg,
                                           sd,
                                           absolute_ior,
                                           (stack_load(stack, data.transmission_weight) >
                                            CLOSURE_WEIGHT_CUTOFF) ?
                                               inv_abbe :
                                               0.0f);
      if (bsdf_dielectric_priority_masked(sd, make_spectrum(mix_weight), path_flag, 0.0f)) {
        break;
      }

      const float3 N = openpbr_geometry_normal(sd, data, stack);
      Coat coat = openpbr_coat(data, stack, N);
      openpbr_nested_coat_ior(sd, coat);
      Spectrum weight = openpbr_bsdf_emission(
          kg, sd, stack, data, coat, N, ray_visibility, path_flag, mix_weight);

      const bool is_multiggx = true;

      FresnelThinFilm thin_film = openpbr_thinfilm(data, stack);

      const bool thin_wall = stack_load(stack, data.geometry_thin_walled);

      const Base base = openpbr_base(data, stack);
      const Transmission transmission = openpbr_transmission(data, stack);
      const Specular specular = openpbr_specular(data, stack, coat, sd->opposite_ior);
      const Subsurface subsurface = openpbr_subsurface(data, stack);

      weight *= openpbr_coat_darkening(
          data, stack, N, sd->wi, base, coat, transmission, specular, subsurface);

      float3 geometry_tangent;
      const float2 specular_alpha = openpbr_specular_roughness(
          data, stack, &geometry_tangent, specular.roughness, coat);
      const float3 valid_reflection_N = maybe_ensure_valid_specular_reflection(sd, N);

      /* OpenPBR 1.2 specular haze: (1 - haze) core + haze times a rougher copy of the base
       * reflection lobes, with the core's anisotropy and coat roughening (dev_1.2 reference
       * graph). Refraction keeps the core roughness. */
      const float haze = closure_weight_cutoff(saturatef(stack_load(stack, data.specular_haze)));
      const int num_lobes = (haze > 0.0f) ? 2 : 1;
      float haze_roughness = specular.roughness;
      float2 haze_alpha = specular_alpha;
      if (haze > 0.0f) {
        haze_roughness = mix(
            specular.roughness, 1.0f, saturatef(stack_load(stack, data.specular_haze_spread)));
        float3 haze_tangent;
        haze_alpha = openpbr_specular_roughness(data, stack, &haze_tangent, haze_roughness, coat);
      }

#ifdef __CAUSTICS_TRICKS__
      const bool reflective_caustics = (kernel_data.integrator.caustics_reflective ||
                                        (ray_visibility & PATH_RAY_VISIBILITY_DIFFUSE) == 0);
      const bool refractive_caustics = (kernel_data.integrator.caustics_refractive ||
                                        (ray_visibility & PATH_RAY_VISIBILITY_DIFFUSE) == 0);
#else
      const bool reflective_caustics = true;
      const bool refractive_caustics = true;
#endif

      /* Metallic component */
      if (base.metalness > 0.0f) {
        if (reflective_caustics) {
          /* specular_weight scales the metal Fresnel, which is then clamped to 1 (OpenPBR paper,
           * arXiv 2512.23696, Eq. 66): below 1 as a lobe weight, above 1 in the Fresnel. */
          for (int lobe = 0; lobe < num_lobes; lobe++) {
            const float lobe_weight = (lobe == 0) ? 1.0f - haze : haze;
            const float2 alpha = (lobe == 0) ? specular_alpha : haze_alpha;
            ccl_private MicrofacetBsdf *bsdf = (ccl_private MicrofacetBsdf *)bsdf_alloc(
                sd,
                sizeof(MicrofacetBsdf),
                lobe_weight * min(specular.weight, 1.0f) * base.metalness * weight);
            ccl_private FresnelF82Tint *fresnel =
                (bsdf != nullptr) ?
                    (ccl_private FresnelF82Tint *)closure_alloc_extra(sd, sizeof(FresnelF82Tint)) :
                    nullptr;

            if (bsdf && fresnel) {
              bsdf->N = valid_reflection_N;
              bsdf->ior = 1.0f;
              bsdf->T = geometry_tangent;
              bsdf->alpha_x = alpha.x;
              bsdf->alpha_y = alpha.y;
              bsdf->retroreflectivity = specular.retroreflectivity;

              fresnel->f0 = rgb_to_spectrum(base.color);
              const Spectrum f82 = min(specular.color, white);
              fresnel->thin_film = thin_film;

              /* setup bsdf */
              sd->runtime_flag |= bsdf_microfacet_ggx_setup(bsdf, sd);
              bsdf_microfacet_setup_fresnel_f82_tint(
                  kg, bsdf, sd->wi, fresnel, f82, is_multiggx, fmaxf(specular.weight, 1.0f));
            }
          }
        }

        /* Attenuate other components */
        weight *= (1.0f - base.metalness);
      }

      /* Nested dielectrics: against the medium outside. Metals see it as air. */
      thin_film.ior /= sd->opposite_ior;

      /* Translucent Component*/
      if (transmission.weight > 0.0f) {
        if (reflective_caustics || refractive_caustics) {
          const float3 transmission_color = saturate(stack_load(stack, data.transmission_color));
          if (thin_wall && haze > 0.0f) {
            /* bsdf_thin_glass_setup with the reflection split into core and haze. Thin glass is
             * isotropic and, as the core, not coat roughened. */
            const Spectrum thin_weight = transmission.weight * weight;
            const FresnelCoeff tint = {specular.color, transmission_color};
            const FresnelCoeff fresnel = bsdf_thin_glass_fresnel(kg,
                                                                 reflective_caustics,
                                                                 refractive_caustics,
                                                                 MicrofacetFresnel::DIELECTRIC_TINT,
                                                                 tint,
                                                                 thin_film,
                                                                 specular.ior,
                                                                 dot(valid_reflection_N, sd->wi));
            bsdf_thin_glass_reflection_setup(kg,
                                             sd,
                                             tint.reflectance,
                                             (1.0f - haze) * fresnel.reflectance * thin_weight,
                                             valid_reflection_N,
                                             sqr(specular.roughness),
                                             specular.retroreflectivity);
            bsdf_thin_glass_reflection_setup(kg,
                                             sd,
                                             tint.reflectance,
                                             haze * fresnel.reflectance * thin_weight,
                                             valid_reflection_N,
                                             sqr(haze_roughness),
                                             specular.retroreflectivity);
            bsdf_thin_glass_transmission_setup(kg,
                                               sd,
                                               fresnel.transmittance * thin_weight,
                                               valid_reflection_N,
                                               sqr(specular.roughness),
                                               specular.ior,
                                               ray_visibility,
                                               path_flag);
          }
          else if (thin_wall) {
            bsdf_thin_glass_setup(kg,
                                  sd,
                                  reflective_caustics,
                                  refractive_caustics,
                                  MicrofacetFresnel::DIELECTRIC_TINT,
                                  {specular.color, transmission_color},
                                  transmission.weight * weight,
                                  valid_reflection_N,
                                  sqr(specular.roughness),
                                  sqr(specular.roughness),
                                  specular.ior,
                                  specular.retroreflectivity,
                                  thin_film,
                                  ray_visibility,
                                  path_flag);
          }
          else {
            ccl_private MicrofacetBsdf *bsdf = (ccl_private MicrofacetBsdf *)bsdf_alloc(
                sd, sizeof(MicrofacetBsdf), weight * transmission.weight);
            if (bsdf) {
              bsdf->N = valid_reflection_N;
              const bool backfacing = sd->runtime_flag & SR_BACKFACING;
              const float glass_ior = backfacing ? 1.0f / specular.ior : specular.ior;

              bsdf->ior = bsdf_glass_ior(sd, glass_ior, inv_abbe);
              bsdf->T = geometry_tangent;
              bsdf->alpha_x = specular_alpha.x;
              bsdf->alpha_y = specular_alpha.y;
              bsdf->retroreflectivity = specular.retroreflectivity;

              const Spectrum specular_tint = backfacing ? white : Spectrum(specular.color);

              ccl_private FresnelDielectricTint *fresnel = (ccl_private FresnelDielectricTint *)
                  closure_alloc_extra(sd, sizeof(FresnelDielectricTint));

              if (fresnel) {
                fresnel->thin_film = thin_film;
                if (backfacing) {
                  adjust_thin_film_ior_at_backface(fresnel->thin_film.ior, glass_ior);
                }
                fresnel->tint = {(1.0f - haze) * specular_tint, transmission_color};
                bsdf_dielectric_tint_setup(
                    kg, bsdf, sd, fresnel, reflective_caustics, refractive_caustics);
              }

              /* Specular haze: a reflection-only lobe with the glass IOR. */
              ccl_private MicrofacetBsdf *haze_bsdf =
                  (haze > 0.0f && reflective_caustics) ?
                      (ccl_private MicrofacetBsdf *)bsdf_alloc(
                          sd, sizeof(MicrofacetBsdf), weight * transmission.weight) :
                      nullptr;
              ccl_private FresnelDielectricTint *haze_fresnel =
                  (haze_bsdf != nullptr) ? (ccl_private FresnelDielectricTint *)closure_alloc_extra(
                                               sd, sizeof(FresnelDielectricTint)) :
                                           nullptr;
              if (haze_bsdf && haze_fresnel) {
                haze_bsdf->N = valid_reflection_N;
                haze_bsdf->ior = bsdf->ior;
                haze_bsdf->T = geometry_tangent;
                haze_bsdf->alpha_x = haze_alpha.x;
                haze_bsdf->alpha_y = haze_alpha.y;
                haze_bsdf->retroreflectivity = specular.retroreflectivity;

                haze_fresnel->thin_film = thin_film;
                if (backfacing) {
                  adjust_thin_film_ior_at_backface(haze_fresnel->thin_film.ior, glass_ior);
                }
                haze_fresnel->tint = {haze * specular_tint, black};
                bsdf_dielectric_tint_setup(
                    kg, haze_bsdf, sd, haze_fresnel, reflective_caustics, refractive_caustics);
              }
            }
          }
        }
        /* Attenuate other components */
        weight *= (1.0f - transmission.weight);
      }

      /* Specular Component */
      if (reflective_caustics && (specular.ior != 1.0f || thin_film.valid())) {
        /* Core and haze lobes first, then the lower layers are attenuated once by their sum. */
        Spectrum albedo = zero_spectrum();
        for (int lobe = 0; lobe < num_lobes; lobe++) {
          const float lobe_weight = (lobe == 0) ? 1.0f - haze : haze;
          const float2 alpha = (lobe == 0) ? specular_alpha : haze_alpha;
          ccl_private MicrofacetBsdf *bsdf = (ccl_private MicrofacetBsdf *)bsdf_alloc(
              sd, sizeof(MicrofacetBsdf), lobe_weight * weight);
          ccl_private FresnelDielectricTint *fresnel =
              (bsdf != nullptr) ? (ccl_private FresnelDielectricTint *)closure_alloc_extra(
                                      sd, sizeof(FresnelDielectricTint)) :
                                  nullptr;

          if (bsdf && fresnel) {
            bsdf->N = valid_reflection_N;
            bsdf->ior = specular.ior;
            bsdf->T = geometry_tangent;
            bsdf->alpha_x = alpha.x;
            bsdf->alpha_y = alpha.y;
            bsdf->retroreflectivity = specular.retroreflectivity;

            fresnel->thin_film = thin_film;
            fresnel->tint = {specular.color, black};
            bsdf_dielectric_tint_setup(
                kg, bsdf, sd, fresnel, reflective_caustics, refractive_caustics);

            /* The lower layers see the untinted albedo: specular_color absorbs instead of
             * passing energy down (OpenPBR paper Sec. 3.1, MaterialX graph). */
            fresnel->tint.reflectance = one_spectrum();
            albedo += closure_layer_albedo(kg, sd, (ccl_private ShaderClosure *)bsdf);
            fresnel->tint.reflectance = specular.color;
          }
        }

        /* Attenuate lower layers */
        weight = closure_layering_weight(albedo, weight);
      }

#ifdef __SUBSURFACE__
      /* Subsurface Scattering Component */
      if (subsurface.weight > 0.0f) {
        const Spectrum closure_weight = subsurface.weight * subsurface.color * weight;
        if (thin_wall) {
          bsdf_thin_subsurface_setup(
              sd, N, closure_weight, subsurface.anisotropy, base.roughness, subsurface.color);
        }
        else {
          const ClosureType subsurface_method = CLOSURE_BSSRDF_RANDOM_WALK_ID;
          ccl_private Bssrdf *bssrdf = bssrdf_alloc(sd, closure_weight);
          if (bssrdf) {
            bssrdf->radius = subsurface.radius;
            bssrdf->albedo = subsurface.color;
            bssrdf->N = maybe_ensure_valid_specular_reflection(sd, N);
            /* The subsurface medium lies under the specular dielectric interface (OpenPBR
             * Surface specification v1.1, Section 3.2.3): enter through its IOR and
             * roughness, as the Principled BSDF does. IOR clamped in bssrdf_setup. */
            bssrdf->alpha = sqr(specular.roughness);
            bssrdf->ior = specular.ior;
            bssrdf->anisotropy = subsurface.anisotropy;

            /* setup bsdf */
            sd->runtime_flag |= bssrdf_setup(sd, bssrdf, path_flag, subsurface_method);
          }
        }
      }
#endif

      if (base.weight > 0.0f) {
        /* Diffuse Component*/
        const Spectrum base_spectrum_color = rgb_to_spectrum(base.color);
        const Spectrum diffuse_weight = base_spectrum_color * (1.0f - subsurface.weight) * weight;
        if (diffuse_roughness_is_almost_zero(base.roughness)) {
          bsdf_diffuse_setup(sd, N, diffuse_weight);
        }
        else {
          bsdf_oren_nayar_setup(sd, N, diffuse_weight, base.roughness, base_spectrum_color);
        }
      }
      break;
    }
    case CLOSURE_BSDF_DIFFUSE_ID: {
      const ccl_global SVMNodeDiffuseBsdfData &bsdf_data = svm_node_get<SVMNodeDiffuseBsdfData>(
          kg, &offset);
      float3 N = stack_load_float3_default(stack, bsdf_data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      const Spectrum weight = closure_weight * mix_weight;
      const float roughness = stack_load(stack, bsdf_data.roughness);
      if (diffuse_roughness_is_almost_zero(roughness)) {
        bsdf_diffuse_setup(sd, N, weight);
      }
      else {
        const Spectrum color = saturate(rgb_to_spectrum(stack_load(stack, bsdf_data.color)));
        bsdf_oren_nayar_setup(sd, N, weight, roughness, color, bsdf_data.energy_compensation);
      }
      break;
    }
    case CLOSURE_BSDF_TRANSLUCENT_ID: {
      const ccl_global SVMNodeSimpleBsdfData &bsdf_data = svm_node_get<SVMNodeSimpleBsdfData>(
          kg, &offset);
      float3 N = stack_load_float3_default(stack, bsdf_data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      const Spectrum weight = closure_weight * mix_weight;
      /* FIXME(weizhen): `maybe_ensure_valid_specular_reflection` should only be applied to glossy
       * closures, applying to translucent closure seems to be a mistake. */
      bsdf_translucent_setup(sd, maybe_ensure_valid_specular_reflection(sd, N), weight);
      break;
    }
    case CLOSURE_BSDF_TRANSPARENT_ID: {
      svm_node_get<SVMNodeSimpleBsdfData>(kg, &offset);
      const Spectrum weight = closure_weight * mix_weight;
      bsdf_transparent_setup(sd, weight, path_flag);
      break;
    }
    case CLOSURE_BSDF_PHYSICAL_CONDUCTOR:
    case CLOSURE_BSDF_F82_CONDUCTOR: {
      const ccl_global SVMNodeMetallicBsdfData &cdata = svm_node_get<SVMNodeMetallicBsdfData>(
          kg, &offset);

#ifdef __CAUSTICS_TRICKS__
      if (!kernel_data.integrator.caustics_reflective &&
          (ray_visibility & PATH_RAY_VISIBILITY_DIFFUSE))
      {
        break;
      }
#endif
      ccl_private MicrofacetBsdf *bsdf = (ccl_private MicrofacetBsdf *)bsdf_alloc(
          sd, sizeof(MicrofacetBsdf), rgb_to_spectrum(make_float3(mix_weight)));

      if (bsdf != nullptr) {
        float3 N = stack_load_float3_default(stack, cdata.normal_offset, sd->N);
        N = safe_normalize_fallback(N, sd->N);
        const float3 valid_reflection_N = maybe_ensure_valid_specular_reflection(sd, N);
        const float retroreflectivity = saturatef(stack_load(stack, cdata.retroreflectivity));
        const float anisotropy = saturatef(stack_load(stack, cdata.anisotropy));
        const float roughness = saturatef(stack_load(stack, cdata.roughness));
        bsdf->alpha_x = sqr(roughness);
        bsdf->alpha_y = sqr(roughness);
        if (anisotropy > 0.0f && stack_valid(cdata.tangent_offset)) {
          bsdf->T = stack_load_float3(stack, cdata.tangent_offset);
          const float aspect = sqrtf(1.0f - anisotropy * 0.9f);
          bsdf->alpha_x /= aspect;
          bsdf->alpha_y *= aspect;
          const float anisotropic_rotation = stack_load(stack, cdata.rotation);
          if (anisotropic_rotation != 0.0f) {
            bsdf->T = rotate_around_axis(bsdf->T, N, anisotropic_rotation * M_2PI_F);
          }
        }
        else {
          bsdf->T = zero_float3();
        }

        bsdf->N = valid_reflection_N;
        bsdf->ior = 1.0f;
        bsdf->retroreflectivity = retroreflectivity;

        const float thin_film_thickness = fmaxf(stack_load(stack, cdata.thin_film_thickness),
                                                1e-5f);
        const float thin_film_ior = fmaxf(stack_load(stack, cdata.thin_film_ior), 1e-5f);

        const ClosureType distribution = cdata.distribution;
        /* Setup BSDF */
        if (distribution == CLOSURE_BSDF_MICROFACET_BECKMANN_ID) {
          sd->runtime_flag |= bsdf_microfacet_beckmann_setup(bsdf, sd);
        }
        else {
          sd->runtime_flag |= bsdf_microfacet_ggx_setup(bsdf, sd);
        }

        const bool is_multiggx = (distribution == CLOSURE_BSDF_MICROFACET_MULTI_GGX_ID);

        if (type == CLOSURE_BSDF_PHYSICAL_CONDUCTOR) {
          ccl_private FresnelConductor *fresnel = (ccl_private FresnelConductor *)
              closure_alloc_extra(sd, sizeof(FresnelConductor));

          if (!fresnel) {
            break;
          }

          fresnel->thin_film.thickness = thin_film_thickness;
          fresnel->thin_film.ior = thin_film_ior;
          fresnel->thin_film.weight = 1.0f;

          const float3 n = max(stack_load(stack, cdata.base_ior), zero_float3());
          const float3 k = max(stack_load(stack, cdata.edge_tint_k), zero_float3());

          fresnel->ior = {rgb_to_spectrum(n), rgb_to_spectrum(k)};
          bsdf_microfacet_setup_fresnel_conductor(kg, bsdf, sd->wi, fresnel, is_multiggx);
        }
        else {
          ccl_private FresnelF82Tint *fresnel = (ccl_private FresnelF82Tint *)closure_alloc_extra(
              sd, sizeof(FresnelF82Tint));

          if (!fresnel) {
            break;
          }

          fresnel->thin_film.thickness = thin_film_thickness;
          fresnel->thin_film.ior = thin_film_ior;
          fresnel->thin_film.weight = 1.0f;

          const float3 color = saturate(stack_load(stack, cdata.base_ior));
          const float3 tint = saturate(stack_load(stack, cdata.edge_tint_k));

          fresnel->f0 = rgb_to_spectrum(color);
          const Spectrum f82 = rgb_to_spectrum(tint);
          bsdf_microfacet_setup_fresnel_f82_tint(kg, bsdf, sd->wi, fresnel, f82, is_multiggx);
        }
      }
      break;
    }
    case CLOSURE_BSDF_RAY_PORTAL_ID: {
      const ccl_global SVMNodeRayPortalBsdfData &bsdf_data =
          svm_node_get<SVMNodeRayPortalBsdfData>(kg, &offset);
      const Spectrum weight = closure_weight * mix_weight;
      const float3 position = stack_load_float3_default(stack, bsdf_data.position_offset, sd->P);
      const float3 direction = stack_load(stack, bsdf_data.direction);
      bsdf_ray_portal_setup(sd, weight, position, direction);
      break;
    }
    case CLOSURE_BSDF_MICROFACET_GGX_ID:
    case CLOSURE_BSDF_MICROFACET_BECKMANN_ID:
    case CLOSURE_BSDF_ASHIKHMIN_SHIRLEY_ID:
    case CLOSURE_BSDF_MICROFACET_MULTI_GGX_ID:
    case CLOSURE_BSDF_MICROFACET_GGX_GLINT_ID: {
      const ccl_global SVMNodeGlossyBsdfData &bsdf_data = svm_node_get<SVMNodeGlossyBsdfData>(
          kg, &offset);
      const ccl_global SVMNodeGlintBsdfData *glint_data = nullptr;
      if (type == CLOSURE_BSDF_MICROFACET_GGX_GLINT_ID) {
        glint_data = &svm_node_get<SVMNodeGlintBsdfData>(kg, &offset);
      }

#ifdef __CAUSTICS_TRICKS__
      if (!kernel_data.integrator.caustics_reflective &&
          (ray_visibility & PATH_RAY_VISIBILITY_DIFFUSE))
      {
        break;
      }
#endif
      float3 N = stack_load_float3_default(stack, bsdf_data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      const Spectrum weight = closure_weight * mix_weight;
      ccl_private MicrofacetBsdf *bsdf = (ccl_private MicrofacetBsdf *)bsdf_alloc(
          sd, sizeof(MicrofacetBsdf), weight);

      if (!bsdf) {
        break;
      }

      ccl_private MicrofacetGlint *glint = nullptr;
      if (glint_data) {
        glint = (ccl_private MicrofacetGlint *)closure_alloc_extra(sd, sizeof(MicrofacetGlint));
        if (!glint) {
          break;
        }
        svm_node_glint_data(sd, stack, *glint_data, glint);
      }

      const float roughness = sqr(saturatef(stack_load(stack, bsdf_data.roughness)));
      const float retroreflectivity = saturatef(stack_load(stack, bsdf_data.retroreflectivity));

      bsdf->N = maybe_ensure_valid_specular_reflection(sd, N);
      bsdf->ior = 1.0f;
      bsdf->retroreflectivity = retroreflectivity;

      /* compute roughness */
      const float anisotropy = clamp(stack_load(stack, bsdf_data.anisotropy), -0.99f, 0.99f);
      if (!stack_valid(bsdf_data.tangent_offset) || fabsf(anisotropy) <= 1e-4f) {
        /* Isotropic case. */
        bsdf->T = zero_float3();
        bsdf->alpha_x = roughness;
        bsdf->alpha_y = roughness;
      }
      else {
        bsdf->T = stack_load_float3(stack, bsdf_data.tangent_offset);

        /* Rotate tangent. */
        const float rotation = stack_load(stack, bsdf_data.rotation);
        if (rotation != 0.0f) {
          bsdf->T = rotate_around_axis(bsdf->T, bsdf->N, rotation * M_2PI_F);
        }

        if (anisotropy < 0.0f) {
          bsdf->alpha_x = roughness / (1.0f + anisotropy);
          bsdf->alpha_y = roughness * (1.0f + anisotropy);
        }
        else {
          bsdf->alpha_x = roughness * (1.0f - anisotropy);
          bsdf->alpha_y = roughness / (1.0f - anisotropy);
        }
      }

      /* setup bsdf */
      if (type == CLOSURE_BSDF_MICROFACET_BECKMANN_ID) {
        sd->runtime_flag |= bsdf_microfacet_beckmann_setup(bsdf, sd);
      }
      else if (type == CLOSURE_BSDF_ASHIKHMIN_SHIRLEY_ID) {
        sd->runtime_flag |= bsdf_ashikhmin_shirley_setup(bsdf, sd);
      }
      else {
        sd->runtime_flag |= bsdf_microfacet_ggx_setup(bsdf, sd);
        if (glint) {
          bsdf_microfacet_glint_setup(bsdf, glint);
        }
        if (type == CLOSURE_BSDF_MICROFACET_MULTI_GGX_ID || glint) {
          const Spectrum color = max(rgb_to_spectrum(stack_load(stack, bsdf_data.color)), black);
          bsdf_microfacet_setup_fresnel_constant(kg, bsdf, sd->wi, color);
        }
      }

      break;
    }
    case CLOSURE_BSDF_MICROFACET_GGX_REFRACTION_ID:
    case CLOSURE_BSDF_MICROFACET_BECKMANN_REFRACTION_ID: {
      const ccl_global SVMNodeRefractionBsdfData &bsdf_data =
          svm_node_get<SVMNodeRefractionBsdfData>(kg, &offset);

      const Spectrum weight = closure_weight * mix_weight;
      const float absolute_ior = fmaxf(stack_load(stack, bsdf_data.ior), 1e-5f);
      if (bsdf_dielectric_priority_masked(sd, weight, path_flag, absolute_ior)) {
        break;
      }

#ifdef __CAUSTICS_TRICKS__
      if (!kernel_data.integrator.caustics_refractive &&
          (ray_visibility & PATH_RAY_VISIBILITY_DIFFUSE))
      {
        break;
      }
#endif
      float3 N = stack_load_float3_default(stack, bsdf_data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      ccl_private MicrofacetBsdf *bsdf = (ccl_private MicrofacetBsdf *)bsdf_alloc(
          sd, sizeof(MicrofacetBsdf), weight);

      if (bsdf) {
        bsdf->N = maybe_ensure_valid_specular_reflection(sd, N);
        bsdf->T = zero_float3();
        /* Retroreflectivity only affects reflected rays */
        bsdf->retroreflectivity = 0.0f;

        float eta = absolute_ior / sd->opposite_ior;
        eta = (sd->runtime_flag & SR_BACKFACING) ? 1.0f / eta : eta;

        /* setup bsdf */
        const float roughness = sqr(stack_load(stack, bsdf_data.roughness));
        bsdf->alpha_x = roughness;
        bsdf->alpha_y = roughness;
        bsdf->ior = eta;

        if (type == CLOSURE_BSDF_MICROFACET_BECKMANN_REFRACTION_ID) {
          sd->runtime_flag |= bsdf_microfacet_beckmann_refraction_setup(bsdf);
        }
        else {
          sd->runtime_flag |= bsdf_microfacet_ggx_refraction_setup(bsdf);
        }
      }

      break;
    }
    case CLOSURE_BSDF_MICROFACET_GGX_GLASS_ID:
    case CLOSURE_BSDF_MICROFACET_BECKMANN_GLASS_ID:
    case CLOSURE_BSDF_MICROFACET_MULTI_GGX_GLASS_ID: {
      const ccl_global SVMNodeGlassBsdfData &bsdf_data = svm_node_get<SVMNodeGlassBsdfData>(
          kg, &offset);

      const float absolute_ior = fmaxf(stack_load(stack, bsdf_data.ior), 1e-5f);
      const float dispersion_scale = saturatef(stack_load(stack, bsdf_data.dispersion_scale));
      const float abbe_number = fmaxf(stack_load(stack, bsdf_data.dispersion_abbe_number), 0.0f);
      const float inv_abbe = safe_divide(dispersion_scale, abbe_number);
      if (bsdf_dielectric_priority_masked(sd,
                                          make_spectrum(mix_weight),
                                          path_flag,
                                          bsdf_medium_ior(kg, sd, absolute_ior, inv_abbe)))
      {
        break;
      }

#ifdef __CAUSTICS_TRICKS__
      const bool reflective_caustics = (kernel_data.integrator.caustics_reflective ||
                                        (ray_visibility & PATH_RAY_VISIBILITY_DIFFUSE) == 0);
      const bool refractive_caustics = (kernel_data.integrator.caustics_refractive ||
                                        (ray_visibility & PATH_RAY_VISIBILITY_DIFFUSE) == 0);
      if (!(reflective_caustics || refractive_caustics)) {
        break;
      }
#else
      const bool reflective_caustics = true;
      const bool refractive_caustics = true;
#endif

      float3 N = stack_load_float3_default(stack, bsdf_data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      const float thinfilm_thickness = stack_load(stack, bsdf_data.thin_film_thickness);
      /* Nested dielectrics: against the medium outside. */
      const float thinfilm_ior = fmaxf(stack_load(stack, bsdf_data.thin_film_ior), 1e-5f) /
                                 sd->opposite_ior;
      const float retroreflectivity = saturatef(stack_load(stack, bsdf_data.retroreflectivity));

      ccl_private MicrofacetBsdf *bsdf = (ccl_private MicrofacetBsdf *)bsdf_alloc(
          sd, sizeof(MicrofacetBsdf), make_spectrum(mix_weight));
      ccl_private FresnelGeneralizedSchlick *fresnel =
          (bsdf != nullptr) ? (ccl_private FresnelGeneralizedSchlick *)closure_alloc_extra(
                                  sd, sizeof(FresnelGeneralizedSchlick)) :
                              nullptr;

      if (bsdf && fresnel) {
        bsdf->N = maybe_ensure_valid_specular_reflection(sd, N);
        bsdf->retroreflectivity = retroreflectivity;
        const float anisotropy = clamp(stack_load(stack, bsdf_data.anisotropy), -0.99f, 0.99f);
        const float roughness = sqr(saturatef(stack_load(stack, bsdf_data.roughness)));
        if (!stack_valid(bsdf_data.tangent_offset) || fabsf(anisotropy) <= 1e-4f) {
          /* Isotropic case. */
          bsdf->T = zero_float3();
          bsdf->alpha_x = bsdf->alpha_y = roughness;
        }
        else {
          bsdf->T = stack_load_float3(stack, bsdf_data.tangent_offset);

          /* Rotate tangent. */
          const float rotation = stack_load(stack, bsdf_data.rotation);
          if (rotation != 0.0f) {
            bsdf->T = rotate_around_axis(bsdf->T, bsdf->N, rotation * M_2PI_F);
          }

          if (anisotropy < 0.0f) {
            bsdf->alpha_x = roughness / (1.0f + anisotropy);
            bsdf->alpha_y = roughness * (1.0f + anisotropy);
          }
          else {
            bsdf->alpha_x = roughness * (1.0f - anisotropy);
            bsdf->alpha_y = roughness / (1.0f - anisotropy);
          }
        }

        const float ior = absolute_ior / sd->opposite_ior;
        bsdf->ior = (sd->runtime_flag & SR_BACKFACING) ? 1.0f / ior : ior;

        bsdf->ior = bsdf_glass_ior(sd, bsdf->ior, inv_abbe);

        fresnel->f0 = make_float3(F0_from_ior(ior));
        fresnel->f90 = white;
        fresnel->exponent = -ior;
        const Spectrum color = max(rgb_to_spectrum(stack_load(stack, bsdf_data.color)), black);
        fresnel->tint = {float(reflective_caustics) * color, float(refractive_caustics) * color};
        fresnel->thin_film.thickness = thinfilm_thickness;
        fresnel->thin_film.ior = (sd->runtime_flag & SR_BACKFACING) ? thinfilm_ior / ior :
                                                                      thinfilm_ior;
        fresnel->thin_film.weight = 1.0f;
        /* setup bsdf */
        if (type == CLOSURE_BSDF_MICROFACET_BECKMANN_GLASS_ID) {
          sd->runtime_flag |= bsdf_microfacet_beckmann_glass_setup(bsdf, sd);
        }
        else {
          sd->runtime_flag |= bsdf_microfacet_ggx_glass_setup(bsdf, sd);
        }
        const bool is_multiggx = (type == CLOSURE_BSDF_MICROFACET_MULTI_GGX_GLASS_ID);
        bsdf_microfacet_setup_fresnel_generalized_schlick(kg, bsdf, sd->wi, fresnel, is_multiggx);
      }
      break;
    }
    case CLOSURE_BSDF_ASHIKHMIN_VELVET_ID: {
      const ccl_global SVMNodeSimpleBsdfData &bsdf_data = svm_node_get<SVMNodeSimpleBsdfData>(
          kg, &offset);
      float3 N = stack_load_float3_default(stack, bsdf_data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      const Spectrum weight = closure_weight * mix_weight;
      ccl_private VelvetBsdf *bsdf = (ccl_private VelvetBsdf *)bsdf_alloc(
          sd, sizeof(VelvetBsdf), weight);

      if (bsdf) {
        bsdf->N = N;

        bsdf->sigma = saturatef(stack_load(stack, bsdf_data.param1));
        sd->runtime_flag |= bsdf_ashikhmin_velvet_setup(bsdf);
      }
      break;
    }
    case CLOSURE_BSDF_SHEEN_ID: {
      const ccl_global SVMNodeSimpleBsdfData &bsdf_data = svm_node_get<SVMNodeSimpleBsdfData>(
          kg, &offset);
      float3 N = stack_load_float3_default(stack, bsdf_data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      const float roughness = saturatef(stack_load(stack, bsdf_data.param1));
      bsdf_sheen_setup(kg, sd, make_spectrum(mix_weight), closure_weight, N, roughness);
      break;
    }
    case CLOSURE_BSDF_LAYERED_ID: {
      const ccl_global SVMNodeLayeredBsdfData &bsdf_data = svm_node_get<SVMNodeLayeredBsdfData>(
          kg, &offset);
      /* No caustics filter: the base can be diffuse, so the closure is needed after any bounce. */
      float3 N = stack_load_float3_default(stack, bsdf_data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      const Spectrum weight = closure_weight * mix_weight;
      ccl_private LayeredBsdf *bsdf = (ccl_private LayeredBsdf *)bsdf_alloc(
          sd, sizeof(LayeredBsdf), weight);
      if (bsdf) {
        bsdf->N = maybe_ensure_valid_specular_reflection(sd, N);
        sd->runtime_flag |= bsdf_layered_setup(
            bsdf,
            sd->wi,
            rgb_to_spectrum(stack_load(stack, bsdf_data.base_color)),
            bsdf_data.base_metal != 0,
            stack_load(stack, bsdf_data.base_roughness),
            stack_load(stack, bsdf_data.diffuse_roughness),
            stack_load(stack, bsdf_data.coat_roughness),
            stack_load(stack, bsdf_data.coat_ior),
            rgb_to_spectrum(stack_load(stack, bsdf_data.coat_tint)),
            stack_load(stack, bsdf_data.coat_scatter),
            bsdf_data.coat_energy_compensation != 0);
        bsdf_layered_split_coat(sd, bsdf);
      }
      break;
    }
    case CLOSURE_BSDF_GLOSSY_TOON_ID:
    case CLOSURE_BSDF_DIFFUSE_TOON_ID: {
      const ccl_global SVMNodeToonBsdfData &bsdf_data = svm_node_get<SVMNodeToonBsdfData>(kg,
                                                                                          &offset);

#ifdef __CAUSTICS_TRICKS__
      if (type == CLOSURE_BSDF_GLOSSY_TOON_ID && !kernel_data.integrator.caustics_reflective &&
          (ray_visibility & PATH_RAY_VISIBILITY_DIFFUSE))
      {
        break;
      }
#endif
      float3 N = stack_load_float3_default(stack, bsdf_data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      const Spectrum weight = closure_weight * mix_weight;
      ccl_private ToonBsdf *bsdf = (ccl_private ToonBsdf *)bsdf_alloc(
          sd, sizeof(ToonBsdf), weight);

      if (bsdf) {
        bsdf->N = N;
        bsdf->size = stack_load(stack, bsdf_data.size);
        bsdf->smooth = stack_load(stack, bsdf_data.smooth);

        if (type == CLOSURE_BSDF_DIFFUSE_TOON_ID) {
          sd->runtime_flag |= bsdf_diffuse_toon_setup(bsdf);
        }
        else {
          sd->runtime_flag |= bsdf_glossy_toon_setup(bsdf);
        }
      }
      break;
    }
    case CLOSURE_BSDF_HAIR_CHIANG_ID:
    case CLOSURE_BSDF_HAIR_HUANG_ID: {
      const ccl_global SVMNodePrincipledHairBsdfData &hdata =
          svm_node_get<SVMNodePrincipledHairBsdfData>(kg, &offset);

#if defined(__HAIR__) && defined(__PRINCIPLED_HAIR__)
      const Spectrum weight = closure_weight * mix_weight;

      const float alpha = stack_load(stack, hdata.offset);
      const float ior = stack_load(stack, hdata.ior);

      const AttributeDescriptor attr_descr_random = find_attribute(kg, sd, hdata.attr_random);
      float random = 0.0f;
      if (is_attribute_found(attr_descr_random)) {
        random = primitive_surface_attribute<float>(kg, sd, attr_descr_random);
      }
      else {
        random = stack_load(stack, hdata.random);
      }

      /* Random factors range: [-randomization/2, +randomization/2]. */
      const float random_roughness = stack_load(stack, hdata.random_roughness);
      const float factor_random_roughness = 1.0f + 2.0f * (random - 0.5f) * random_roughness;
      const float roughness = stack_load(stack, hdata.roughness) * factor_random_roughness;
      const float radial_roughness = (type == CLOSURE_BSDF_HAIR_CHIANG_ID) ?
                                         stack_load(stack, hdata.radial_roughness) *
                                             factor_random_roughness :
                                         roughness;

      Spectrum sigma;
      switch (hdata.parametrization) {
        case NODE_PRINCIPLED_HAIR_DIRECT_ABSORPTION: {
          const float3 absorption_coefficient = stack_load(stack, hdata.absorption_coefficient);
          sigma = rgb_to_spectrum(absorption_coefficient);
          break;
        }
        case NODE_PRINCIPLED_HAIR_PIGMENT_CONCENTRATION: {
          float melanin = stack_load(stack, hdata.melanin);
          const float melanin_redness = stack_load(stack, hdata.melanin_redness);

          /* Randomize melanin. */
          float random_color = stack_load(stack, hdata.random_color);
          random_color = clamp(random_color, 0.0f, 1.0f);
          const float factor_random_color = 1.0f + 2.0f * (random - 0.5f) * random_color;
          melanin *= factor_random_color;

          /* Map melanin 0..inf from more perceptually linear 0..1. */
          melanin = -logf(fmaxf(1.0f - melanin, 0.0001f));

          /* Benedikt Bitterli's melanin ratio remapping. */
          const float eumelanin = melanin * (1.0f - melanin_redness);
          const float pheomelanin = melanin * melanin_redness;
          const Spectrum melanin_sigma = bsdf_principled_hair_sigma_from_concentration(
              eumelanin, pheomelanin);

          /* Optional tint. */
          const float3 tint = stack_load(stack, hdata.tint);
          const Spectrum tint_sigma = bsdf_principled_hair_sigma_from_reflectance(
              rgb_to_spectrum(tint), radial_roughness);

          sigma = melanin_sigma + tint_sigma;
          break;
        }
        case NODE_PRINCIPLED_HAIR_REFLECTANCE: {
          const float3 color = stack_load(stack, hdata.color);
          sigma = bsdf_principled_hair_sigma_from_reflectance(rgb_to_spectrum(color),
                                                              radial_roughness);
          break;
        }
        default: {
          /* Fallback to brownish hair, same as defaults for melanin. */
          kernel_assert(!"Invalid Hair parametrization!");
          sigma = bsdf_principled_hair_sigma_from_concentration(0.0f, 0.8054375f);
          break;
        }
      }

      if (type == CLOSURE_BSDF_HAIR_CHIANG_ID) {
        ccl_private ChiangHairBSDF *bsdf = (ccl_private ChiangHairBSDF *)bsdf_alloc(
            sd, sizeof(ChiangHairBSDF), weight);
        if (bsdf) {
          /* Remap Coat value to [0, 100]% of Roughness. */
          const float coat = stack_load(stack, hdata.coat);
          const float m0_roughness = 1.0f - clamp(coat, 0.0f, 1.0f);

          bsdf->v = roughness;
          bsdf->s = radial_roughness;
          bsdf->m0_roughness = m0_roughness;
          bsdf->alpha = alpha;
          bsdf->eta = ior;
          bsdf->sigma = sigma;

          sd->runtime_flag |= bsdf_hair_chiang_setup(sd, bsdf);
        }
      }
      else {
        kernel_assert(type == CLOSURE_BSDF_HAIR_HUANG_ID);
        const float R = stack_load(stack, hdata.R);
        const float TT = stack_load(stack, hdata.TT);
        const float TRT = stack_load(stack, hdata.TRT);
        if (R <= 0.0f && TT <= 0.0f && TRT <= 0.0f) {
          break;
        }

        ccl_private HuangHairBSDF *bsdf = (ccl_private HuangHairBSDF *)bsdf_alloc(
            sd, sizeof(HuangHairBSDF), weight);
        if (bsdf) {
          ccl_private HuangHairExtra *extra = (ccl_private HuangHairExtra *)closure_alloc_extra(
              sd, sizeof(HuangHairExtra));

          if (!extra) {
            break;
          }

          bsdf->extra = extra;
          bsdf->extra->R = fmaxf(0.0f, R);
          bsdf->extra->TT = fmaxf(0.0f, TT);
          bsdf->extra->TRT = fmaxf(0.0f, TRT);

          bsdf->extra->pixel_coverage = 1.0f;

          /* For camera ray, check if the hair covers more than one pixel, in which case a
           * nearfield model is needed to prevent ribbon-like appearance. */
          if ((ray_visibility & PATH_RAY_VISIBILITY_CAMERA) && (sd->type & PRIMITIVE_CURVE)) {
            /* Interpolate radius between curve keys. */
            const KernelCurve kcurve = kernel_data_fetch(curves, sd->prim);
            const int k0 = kcurve.first_key + PRIMITIVE_UNPACK_SEGMENT(sd->type);
            const int k1 = k0 + 1;
            const int position_offset = kernel_object(sd->object).position_offset;
            const float radius = mix(kernel_data_fetch(curve_keys, position_offset + k0).w,
                                     kernel_data_fetch(curve_keys, position_offset + k1).w,
                                     sd->u);

            bsdf->extra->pixel_coverage = 0.5f * sd->dP / radius;
          }

          bsdf->aspect_ratio = stack_load(stack, hdata.aspect_ratio);
          if (bsdf->aspect_ratio != 1.0f) {
            /* Align ellipse major axis with the curve normal direction. */
            const AttributeDescriptor attr_descr_normal = find_attribute(
                kg, sd, hdata.attr_normal);
            bsdf->N = curve_attribute<float3>(kg, sd, attr_descr_normal);
          }

          bsdf->roughness = roughness;
          bsdf->tilt = alpha;
          bsdf->eta = ior;
          bsdf->sigma = sigma;

          sd->runtime_flag |= bsdf_hair_huang_setup(sd, bsdf, path_flag);
        }
      }
#else
      (void)hdata;
#endif
      break;
    }
    case CLOSURE_BSDF_HAIR_REFLECTION_ID:
    case CLOSURE_BSDF_HAIR_TRANSMISSION_ID: {
      const ccl_global SVMNodeHairBsdfData &bsdf_data = svm_node_get<SVMNodeHairBsdfData>(kg,
                                                                                          &offset);

#ifdef __HAIR__
      const Spectrum weight = closure_weight * mix_weight;

      ccl_private HairBsdf *bsdf = (ccl_private HairBsdf *)bsdf_alloc(
          sd, sizeof(HairBsdf), weight);

      if (bsdf) {
        bsdf->N = maybe_ensure_valid_specular_reflection(sd, sd->N);
        bsdf->roughness1 = stack_load(stack, bsdf_data.roughness1);
        bsdf->roughness2 = stack_load(stack, bsdf_data.roughness2);
        bsdf->offset = -stack_load(stack, bsdf_data.offset);

        if (stack_valid(bsdf_data.tangent_offset)) {
          bsdf->T = normalize(stack_load_float3(stack, bsdf_data.tangent_offset));
        }
        else if (!(sd->type & PRIMITIVE_CURVE)) {
          bsdf->T = normalize(sd->dPdv);
          bsdf->offset = 0.0f;
        }
        else {
          bsdf->T = normalize(sd->dPdu);
        }

        if (type == CLOSURE_BSDF_HAIR_REFLECTION_ID) {
          sd->runtime_flag |= bsdf_hair_reflection_setup(bsdf);
        }
        else {
          sd->runtime_flag |= bsdf_hair_transmission_setup(bsdf);
        }
      }
#else
      (void)bsdf_data;
#endif /* __HAIR__ */

      break;
    }

    case CLOSURE_BSSRDF_BURLEY_ID:
    case CLOSURE_BSSRDF_RANDOM_WALK_ID:
    case CLOSURE_BSSRDF_RANDOM_WALK_LEGACY_ID:
    case CLOSURE_BSSRDF_RANDOM_WALK_SKIN_ID: {
      const ccl_global SVMNodeBssrdfData &bsdf_data = svm_node_get<SVMNodeBssrdfData>(kg, &offset);
#ifdef __SUBSURFACE__
      float3 N = stack_load_float3_default(stack, bsdf_data.normal_offset, sd->N);
      N = safe_normalize_fallback(N, sd->N);

      const Spectrum weight = closure_weight * mix_weight;
      ccl_private Bssrdf *bssrdf = bssrdf_alloc(sd, weight);

      if (bssrdf) {
        const float scale = stack_load(stack, bsdf_data.scale);
        bssrdf->radius = max(rgb_to_spectrum(stack_load(stack, bsdf_data.radius) * scale), black);
        bssrdf->albedo = closure_weight;
        bssrdf->N = maybe_ensure_valid_specular_reflection(sd, N);
        bssrdf->ior = stack_load(stack, bsdf_data.ior);
        bssrdf->alpha = saturatef(stack_load(stack, bsdf_data.roughness));
        bssrdf->anisotropy = stack_load(stack, bsdf_data.anisotropy);

        sd->runtime_flag |= bssrdf_setup(sd, bssrdf, path_flag, type);
      }
#else
      (void)bsdf_data;
#endif

      break;
    }
    default:
      /* Unknown closure type, skip the minimum data payload. */
      svm_node_get<SVMNodeSimpleBsdfData>(kg, &offset);
      break;
  }

  return offset;
}

ccl_device_inline void svm_alloc_closure_volume_scatter(ccl_private ShaderData *sd,
                                                        ccl_private float *stack,
                                                        Spectrum weight,
                                                        const uint type,
                                                        const SVMInputFloat param1,
                                                        const SVMInputFloat param_extra)
{
  switch (type) {
    case CLOSURE_VOLUME_HENYEY_GREENSTEIN_ID: {
      ccl_private HenyeyGreensteinVolume *volume = (ccl_private HenyeyGreensteinVolume *)
          bsdf_alloc(sd, sizeof(HenyeyGreensteinVolume), weight);
      if (volume) {
        volume->g = stack_load(stack, param1);
        sd->runtime_flag |= volume_henyey_greenstein_setup(volume);
      }
    } break;
    case CLOSURE_VOLUME_FOURNIER_FORAND_ID: {
      ccl_private FournierForandVolume *volume = (ccl_private FournierForandVolume *)bsdf_alloc(
          sd, sizeof(FournierForandVolume), weight);
      if (volume) {
        const float IOR = stack_load(stack, param1);
        const float B = stack_load(stack, param_extra);
        sd->runtime_flag |= volume_fournier_forand_setup(volume, B, IOR);
      }
    } break;
    case CLOSURE_VOLUME_RAYLEIGH_ID: {
      ccl_private RayleighVolume *volume = (ccl_private RayleighVolume *)bsdf_alloc(
          sd, sizeof(RayleighVolume), weight);
      if (volume) {
        sd->runtime_flag |= volume_rayleigh_setup(volume);
      }
      break;
    }
    case CLOSURE_VOLUME_DRAINE_ID: {
      ccl_private DraineVolume *volume = (ccl_private DraineVolume *)bsdf_alloc(
          sd, sizeof(DraineVolume), weight);
      if (volume) {
        volume->g = stack_load(stack, param1);
        volume->alpha = stack_load(stack, param_extra);
        sd->runtime_flag |= volume_draine_setup(volume);
      }
    } break;
    case CLOSURE_VOLUME_MIE_ID: {
      const float d = stack_load(stack, param1);
      float g_HG;
      float g_D;
      float alpha;
      float mixture;
      phase_mie_fitted_parameters(d, &g_HG, &g_D, &alpha, &mixture);
      ccl_private HenyeyGreensteinVolume *hg = (ccl_private HenyeyGreensteinVolume *)bsdf_alloc(
          sd, sizeof(HenyeyGreensteinVolume), weight * (1.0f - mixture));
      if (hg) {
        hg->g = g_HG;
        sd->runtime_flag |= volume_henyey_greenstein_setup(hg);
      }
      ccl_private DraineVolume *draine = (ccl_private DraineVolume *)bsdf_alloc(
          sd, sizeof(DraineVolume), weight * mixture);
      if (draine) {
        draine->g = g_D;
        draine->alpha = alpha;
        sd->runtime_flag |= volume_draine_setup(draine);
      }
    } break;
    default: {
      kernel_assert(0);
      break;
    }
  }
}

template<ShaderType shader_type>
ccl_device_noinline void svm_node_closure_volume(
    KernelGlobals kg,
    ccl_private ShaderData *sd,
    ccl_private float *ccl_restrict stack,
    Spectrum closure_weight,
    const ccl_global SVMNodeClosureVolume &ccl_restrict node)
{
#ifdef __VOLUME__
  /* Only sum extinction for volumes, variable is shared with surface transparency. */
  if (shader_type != SHADER_TYPE_VOLUME) {
    return;
  }

  const float mix_weight = stack_load_float_default(stack, node.mix_weight_offset, 1.0f);
  if (mix_weight == 0.0f) {
    return;
  }

  float density = stack_load(stack, node.density);
  density = mix_weight * fmaxf(density, 0.0f) * object_volume_density(kg, sd->object);

  /* Compute scattering coefficient. */
  Spectrum weight = closure_weight;

  if (node.closure_type == CLOSURE_VOLUME_ABSORPTION_ID) {
    weight = one_spectrum() - weight;
  }

  weight *= density;

  /* Add closure for volume scattering. */
  if (CLOSURE_IS_VOLUME_SCATTER(node.closure_type)) {
    svm_alloc_closure_volume_scatter(
        sd, stack, weight, node.closure_type, node.param1, node.param_extra);
  }

  /* Sum total extinction weight. */
  volume_extinction_setup(sd, weight);
#endif
}

template<ShaderType shader_type>
ccl_device_noinline void svm_node_volume_coefficients(
    KernelGlobals kg,
    ccl_private ShaderData *sd,
    ccl_private float *ccl_restrict stack,
    Spectrum scatter_coeffs,
    const ccl_global SVMNodeVolumeCoefficients &ccl_restrict node,
    const PathRayVisibility path_visibility,
    const uint32_t path_flag)
{
#ifdef __VOLUME__
  /* Only sum extinction for volumes, variable is shared with surface transparency. */
  if (shader_type != SHADER_TYPE_VOLUME) {
    return;
  }

  const float mix_weight = stack_load_float_default(stack, node.mix_weight_offset, 1.0f);
  if (mix_weight == 0.0f) {
    return;
  }

  /* Compute scattering coefficient. */
  const float weight = mix_weight * object_volume_density(kg, sd->object);

  /* Add closure for volume scattering. */
  if (!is_zero(scatter_coeffs) && CLOSURE_IS_VOLUME_SCATTER(node.closure_type)) {
    svm_alloc_closure_volume_scatter(
        sd, stack, weight * scatter_coeffs, node.closure_type, node.param1, node.param_extra);
  }

  const float3 absorption_coeffs = stack_load(stack, node.absorption_coeffs);
  volume_extinction_setup(sd, weight * (scatter_coeffs + absorption_coeffs));

  /* Compute emission. */
  if ((path_visibility & PATH_RAY_VISIBILITY_SHADOW) || (path_flag & PATH_RAY_EXTINCTION)) {
    /* Don't need emission for shadows and extinction. */
    return;
  }

  const float3 emission_coeffs = stack_load(stack, node.emission_coeffs);
  if (is_zero(emission_coeffs)) {
    return;
  }
  emission_setup(sd, weight * emission_coeffs);

#endif
}

template<ShaderType shader_type>
ccl_device_noinline void svm_node_principled_volume(
    KernelGlobals kg,
    ccl_private ShaderData *sd,
    ccl_private float *ccl_restrict stack,
    const Spectrum closure_weight,
    const ccl_global SVMNodePrincipledVolume &ccl_restrict node,
    const PathRayVisibility path_visibility,
    const uint32_t path_flag)
{
#ifdef __VOLUME__
  /* Only sum extinction for volumes, variable is shared with surface transparency. */
  if (shader_type != SHADER_TYPE_VOLUME) {
    return;
  }

  const float mix_weight = stack_load_float_default(stack, node.mix_weight_offset, 1.0f);

  if (mix_weight == 0.0f) {
    return;
  }

  /* Compute density. */
  const float weight = mix_weight * object_volume_density(kg, sd->object);
  float primitive_density = 1.0f;
  float density = stack_load(stack, node.density);
  density = weight * fmaxf(density, 0.0f);

  if (density > 0.0f) {
    /* Density and color attribute lookup if available. */
    const AttributeDescriptor attr_density = find_attribute(kg, sd, node.attr_density);
    if (is_attribute_found(attr_density)) {
      primitive_density = primitive_volume_attribute<float>(kg, sd, attr_density, true);
      density = fmaxf(density * primitive_density, 0.0f);
    }
  }

  if (density > 0.0f) {
    /* Compute scattering color. */
    Spectrum color = closure_weight;

    const AttributeDescriptor attr_color = find_attribute(kg, sd, node.attr_color);
    if (is_attribute_found(attr_color)) {
      color *= rgb_to_spectrum(primitive_volume_attribute<float3>(kg, sd, attr_color, true));
    }

    /* Add closure for volume scattering. */
    ccl_private HenyeyGreensteinVolume *volume = (ccl_private HenyeyGreensteinVolume *)bsdf_alloc(
        sd, sizeof(HenyeyGreensteinVolume), color * density);
    if (volume) {
      const float anisotropy = stack_load(stack, node.anisotropy);
      volume->g = anisotropy;
      sd->runtime_flag |= volume_henyey_greenstein_setup(volume);
    }

    /* Add extinction weight. */
    const float3 absorption_color = max(sqrt(stack_load(stack, node.absorption_color)),
                                        zero_float3());

    const Spectrum zero = zero_spectrum();
    const Spectrum one = one_spectrum();
    const Spectrum absorption = max(one - color, zero) *
                                max(one - rgb_to_spectrum(absorption_color), zero);
    volume_extinction_setup(sd, (color + absorption) * density);
  }

  /* Compute emission. */
  if ((path_visibility & PATH_RAY_VISIBILITY_SHADOW) || (path_flag & PATH_RAY_EXTINCTION)) {
    /* Don't need emission for shadows and extinction. */
    return;
  }

  const float emission = stack_load(stack, node.emission);
  const float blackbody = stack_load(stack, node.blackbody);

  if (emission > 0.0f) {
    const float3 emission_color = stack_load(stack, node.emission_color);
    emission_setup(sd, rgb_to_spectrum(emission * emission_color * weight));
  }

  if (blackbody > 0.0f) {
    float T = stack_load(stack, node.temperature);

    /* Add flame temperature from attribute if available. */
    const AttributeDescriptor attr_temperature = find_attribute(kg, sd, node.attr_temperature);
    if (is_attribute_found(attr_temperature)) {
      const float temperature = primitive_volume_attribute<float>(kg, sd, attr_temperature, true);
      T *= fmaxf(temperature, 0.0f);
    }

    T = fmaxf(T, 0.0f);

    /* Stefan-Boltzmann law. */
    const float T4 = sqr(sqr(T));
    const float sigma = 5.670373e-8f * 1e-6f / M_PI_F;
    const float intensity = sigma * mix(1.0f, T4, blackbody);

    if (intensity > 0.0f) {
      const float3 blackbody_tint = stack_load(stack, node.blackbody_tint);
      const float3 bb = blackbody_tint * intensity *
                        rec709_to_rgb(kg, svm_math_blackbody_color_rec709(T));
      emission_setup(sd, rgb_to_spectrum(bb * weight));
    }
  }
#endif
}

ccl_device_noinline void svm_node_closure_emission(
    KernelGlobals kg,
    ccl_private ShaderData *sd,
    ccl_private float *ccl_restrict stack,
    Spectrum closure_weight,
    const ccl_global SVMNodeClosureEmission &ccl_restrict node,
    const PathRayVisibility path_visibility,
    const uint32_t path_flag)
{
  Spectrum weight = closure_weight;

  if (stack_valid(node.mix_weight_offset)) {
    const float mix_weight = stack_load_float(stack, node.mix_weight_offset);

    if (mix_weight == 0.0f) {
      return;
    }

    weight *= mix_weight;
  }

  if (sd->runtime_flag & SR_IS_VOLUME_SHADER_EVAL) {
    if ((path_visibility & PATH_RAY_VISIBILITY_SHADOW) || (path_flag & PATH_RAY_EXTINCTION)) {
      /* Don't need emission for shadows and extinction. */
      return;
    }
    weight *= object_volume_density(kg, sd->object);
  }

  emission_setup(sd, weight);
}

ccl_device_noinline void svm_node_closure_background(
    ccl_private ShaderData *sd,
    ccl_private float *ccl_restrict stack,
    Spectrum closure_weight,
    const ccl_global SVMNodeClosureBackground &ccl_restrict node)
{
  Spectrum weight = closure_weight;

  if (stack_valid(node.mix_weight_offset)) {
    const float mix_weight = stack_load_float(stack, node.mix_weight_offset);

    if (mix_weight == 0.0f) {
      return;
    }

    weight *= mix_weight;
  }

  background_setup(sd, weight);
}

ccl_device_noinline void svm_node_closure_holdout(
    ccl_private ShaderData *sd,
    ccl_private float *ccl_restrict stack,
    Spectrum closure_weight,
    const ccl_global SVMNodeClosureHoldout &ccl_restrict node)
{
  if (stack_valid(node.mix_weight_offset)) {
    const float mix_weight = stack_load_float(stack, node.mix_weight_offset);

    if (mix_weight == 0.0f) {
      return;
    }

    closure_alloc(sd, sizeof(ShaderClosure), CLOSURE_HOLDOUT_ID, closure_weight * mix_weight);
  }
  else {
    closure_alloc(sd, sizeof(ShaderClosure), CLOSURE_HOLDOUT_ID, closure_weight);
  }

  sd->runtime_flag |= SR_HOLDOUT;
}

/* Closure Nodes */

ccl_device void svm_node_closure_set_weight(ccl_private Spectrum *closure_weight,
                                            const ccl_global SVMNodeClosureSetWeight &ccl_restrict
                                                node)
{
  *closure_weight = rgb_to_spectrum(node.rgb);
}

ccl_device void svm_node_closure_weight(ccl_private float *ccl_restrict stack,
                                        ccl_private Spectrum *closure_weight,
                                        const ccl_global SVMNodeClosureWeight &ccl_restrict node)
{
  *closure_weight = rgb_to_spectrum(stack_load_float3(stack, node.weight_offset));
}

ccl_device void svm_node_emission_weight(ccl_private float *ccl_restrict stack,
                                         ccl_private Spectrum *closure_weight,
                                         const ccl_global SVMNodeEmissionWeight &ccl_restrict node)
{
  const float strength = stack_load(stack, node.strength);
  *closure_weight = rgb_to_spectrum(stack_load(stack, node.color)) * strength;
}

ccl_device_noinline void svm_node_mix_closure(
    ccl_private float *ccl_restrict stack, const ccl_global SVMNodeMixClosure &ccl_restrict node)
{
  /* fetch weight from blend input, previous mix closures,
   * and write to stack to be used by closure nodes later */
  float weight = stack_load(stack, node.fac);
  weight = saturatef(weight);

  const float in_weight = stack_load_float_default(stack, node.in_weight_offset, 1.0f);

  if (stack_valid(node.weight1_offset)) {
    stack_store_float(stack, node.weight1_offset, in_weight * (1.0f - weight));
  }
  if (stack_valid(node.weight2_offset)) {
    stack_store_float(stack, node.weight2_offset, in_weight * weight);
  }
}

/* (Bump) normal */

ccl_device void svm_node_set_normal(ccl_private ShaderData *sd,
                                    ccl_private float *ccl_restrict stack,
                                    const ccl_global SVMNodeClosureSetNormal &ccl_restrict node)
{
  const float3 normal = stack_load_float3(stack, node.direction_offset);
  sd->N = normal;
  stack_store_float3(stack, node.normal_offset, normal);
}

CCL_NAMESPACE_END
