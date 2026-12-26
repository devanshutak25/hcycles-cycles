/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/film/deep_passes.h"
#include "kernel/film/lpe.h"
#include "kernel/film/write.h"

#include "kernel/integrator/shadow_catcher.h"

#include "kernel/sample/pattern.h"
#include "util/atomic.h"

CCL_NAMESPACE_BEGIN

/* --------------------------------------------------------------------
 * BSDF Evaluation
 *
 * BSDF evaluation result, split between diffuse and glossy. This is used to
 * accumulate render passes separately. Note that reflection, transmission
 * and volume scattering are written to different render passes, but we assume
 * that only one of those can happen at a bounce, and so do not need to accumulate
 * them separately. */

ccl_device_inline void bsdf_eval_init(ccl_private BsdfEval *eval,
                                      const ccl_private ShaderData *sd,
                                      const ccl_private ShaderClosure *sc,
                                      const float3 wo,
                                      Spectrum value)
{
  eval->diffuse = zero_spectrum();
  eval->glossy = zero_spectrum();
  eval->coat = zero_spectrum();

  if (CLOSURE_IS_BSDF_DIFFUSE(sc->type)) {
    eval->diffuse = value;
  }
  else if (CLOSURE_IS_BSDF_GLOSSY(sc->type)) {
    eval->glossy = value;
    if (closure_is_lpe_coat(sd, sc)) {
      eval->coat = value;
    }
  }
  else if (CLOSURE_IS_GLASS(sc->type)) {
    /* Glass can count as glossy or transmission, depending on which side we end up on. */
    if (dot(sc->N, wo) > 0.0f) {
      eval->glossy = value;
    }
  }

  eval->sum = value;
}

ccl_device_inline void bsdf_eval_init(ccl_private BsdfEval *eval, Spectrum value)
{
  eval->diffuse = zero_spectrum();
  eval->glossy = zero_spectrum();
  eval->coat = zero_spectrum();
  eval->sum = value;
}

ccl_device_inline void bsdf_eval_accum(ccl_private BsdfEval *eval,
                                       const ccl_private ShaderData *sd,
                                       const ccl_private ShaderClosure *sc,
                                       const float3 wo,
                                       Spectrum value)
{
  if (CLOSURE_IS_BSDF_DIFFUSE(sc->type)) {
    eval->diffuse += value;
  }
  else if (CLOSURE_IS_BSDF_GLOSSY(sc->type)) {
    eval->glossy += value;
    if (closure_is_lpe_coat(sd, sc)) {
      eval->coat += value;
    }
  }
  else if (CLOSURE_IS_GLASS(sc->type)) {
    if (dot(sc->N, wo) > 0.0f) {
      eval->glossy += value;
    }
  }

  eval->sum += value;
}

ccl_device_inline void bsdf_eval_accum(ccl_private BsdfEval *eval, Spectrum value)
{
  eval->sum += value;
}

ccl_device_inline bool bsdf_eval_is_zero(ccl_private BsdfEval *eval)
{
  return is_zero(eval->sum);
}

ccl_device_inline void bsdf_eval_mul(ccl_private BsdfEval *eval, const float value)
{
  eval->diffuse *= value;
  eval->glossy *= value;
  eval->coat *= value;
  eval->sum *= value;
}

ccl_device_inline void bsdf_eval_mul(ccl_private BsdfEval *eval, Spectrum value)
{
  eval->diffuse *= value;
  eval->glossy *= value;
  eval->coat *= value;
  eval->sum *= value;
}

/* Scale the diffuse and glossy parts, e.g. by a light's diffuse and glossy multipliers. */
ccl_device_inline void bsdf_eval_mul_diffuse_glossy(ccl_private BsdfEval *eval,
                                                    const float diffuse_fac,
                                                    const float glossy_fac)
{
  /* Rebuild from the rest (transmission), clamped: sum and its parts round differently, and a
   * factor of 0 must not leave a negative residual. */
  const Spectrum rest = max(eval->sum - eval->diffuse - eval->glossy, zero_spectrum());
  eval->sum = rest + eval->diffuse * diffuse_fac + eval->glossy * glossy_fac;
  eval->diffuse *= diffuse_fac;
  eval->glossy *= glossy_fac;
  eval->coat *= glossy_fac;
}

ccl_device_inline Spectrum bsdf_eval_sum(const ccl_private BsdfEval *eval)
{
  return eval->sum;
}

ccl_device_inline Spectrum bsdf_eval_pass_diffuse_weight(const ccl_private BsdfEval *eval)
{
  /* Ratio of diffuse weight to recover proportions for writing to render pass.
   * We assume reflection, transmission and volume scatter to be exclusive. */
  return safe_divide(eval->diffuse, eval->sum);
}

ccl_device_inline Spectrum bsdf_eval_pass_glossy_weight(const ccl_private BsdfEval *eval)
{
  /* Ratio of glossy weight to recover proportions for writing to render pass.
   * We assume reflection, transmission and volume scatter to be exclusive. */
  return safe_divide(eval->glossy, eval->sum);
}

/* Pass weights of a light hit scaled by the light's diffuse and glossy multipliers
 * (light_path_multiplier), from the unscaled split: the scaled lobes over their scaled sum, so
 * the direct passes split it like next event estimation. */
ccl_device_inline void light_pass_weights_mul_diffuse_glossy(ccl_private Spectrum *diffuse_weight,
                                                             ccl_private Spectrum *glossy_weight,
                                                             const float diffuse_fac,
                                                             const float glossy_fac)
{
  const Spectrum diffuse = *diffuse_weight * diffuse_fac;
  const Spectrum glossy = *glossy_weight * glossy_fac;
  const Spectrum sum = max(one_spectrum() - *diffuse_weight - *glossy_weight, zero_spectrum()) +
                       diffuse + glossy;
  *diffuse_weight = safe_divide(diffuse, sum);
  *glossy_weight = safe_divide(glossy, sum);
}

/* --------------------------------------------------------------------
 * Clamping
 *
 * Clamping is done on a per-contribution basis so that we can write directly
 * to render buffers instead of using per-thread memory, and to avoid the
 * impact of clamping on other contributions. */

ccl_device_forceinline void film_clamp_light(KernelGlobals kg,
                                             ccl_private Spectrum *L,
                                             const int bounce)
{
#ifdef __KERNEL_DEBUG_NAN__
  if (!isfinite_safe(*L)) {
    kernel_assert(!"Cycles sample with non-finite value detected");
  }
#endif
  /* Make sure all components are finite, allowing the contribution to be usable by adaptive
   * sampling convergence check, but also to make it so render result never causes issues with
   * post-processing. */
  *L = ensure_finite(*L);

#ifdef __CLAMP_SAMPLE__
  const float limit = (bounce > 0) ? kernel_data.integrator.sample_clamp_indirect :
                                     kernel_data.integrator.sample_clamp_direct;
  const float sum = reduce_add(fabs(*L));
  if (sum > limit) {
    *L *= limit / sum;
  }
#endif
}

/* --------------------------------------------------------------------
 * Pass accumulation utilities.
 */

/* --------------------------------------------------------------------
 * Adaptive sampling.
 */

ccl_device_inline int film_write_sample(KernelGlobals kg,
                                        ConstIntegratorState state,
                                        ccl_global float *ccl_restrict render_buffer,
                                        const int sample,
                                        const int sample_offset)
{
  if (kernel_data.film.pass_sample_count == PASS_UNUSED) {
    return sample;
  }

  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);

  return atomic_fetch_and_add_uint32(
             (ccl_global uint *)(buffer) + kernel_data.film.pass_sample_count, 1) +
         sample_offset;
}

ccl_device void film_write_adaptive_buffer(KernelGlobals kg,
                                           const int sample,
                                           const Spectrum contribution,
                                           ccl_global float *ccl_restrict buffer)
{
  /* Adaptive Sampling. Fill the additional buffer with only one half of the samples and
   * calculate our stopping criteria. This is the heuristic from "A hierarchical automatic
   * stopping condition for Monte Carlo global illumination" except that here it is applied
   * per pixel and not in hierarchical tiles. */

  if (kernel_data.film.pass_adaptive_aux_buffer == PASS_UNUSED) {
    return;
  }

  if (sample_is_class_A(kernel_data.integrator.sampling_pattern, sample)) {
    const float3 contribution_rgb = spectrum_to_rgb(contribution);

    film_write_pass_float4(buffer + kernel_data.film.pass_adaptive_aux_buffer,
                           make_float4(contribution_rgb.x * 2.0f,
                                       contribution_rgb.y * 2.0f,
                                       contribution_rgb.z * 2.0f,
                                       0.0f));
  }
}

/* Write the volume and surface contribution for volume scattering probability guiding. */
ccl_device_inline void film_write_volume_scattering_guiding_pass(
    KernelGlobals kg,
    ccl_global float *ccl_restrict buffer,
    const PathRayVisibility path_visibility,
    const uint32_t path_flag,
    const Spectrum contribution)
{
  int pass_offset = PASS_UNUSED;
  if (path_flag & PATH_RAY_VOLUME_PRIMARY_TRANSMIT) {
    pass_offset = kernel_data.film.pass_volume_transmit;
  }
  else if (path_visibility & PATH_RAY_VISIBILITY_VOLUME_SCATTER) {
    pass_offset = kernel_data.film.pass_volume_scatter;
  }

  if (pass_offset != PASS_UNUSED) {
    film_write_pass_spectrum(buffer + pass_offset, contribution);
  }
}

/* --------------------------------------------------------------------
 * Shadow catcher.
 */

#ifdef __SHADOW_CATCHER__

/* Accumulate contribution to the Shadow Catcher pass.
 *
 * Returns truth if the contribution is fully handled here and is not to be added to the other
 * passes (like combined, adaptive sampling). */

ccl_device bool film_write_shadow_catcher(KernelGlobals kg,
                                          const uint32_t path_flag,
                                          const Spectrum contribution,
                                          ccl_global float *ccl_restrict buffer)
{
  if (!kernel_data.integrator.has_shadow_catcher) {
    return false;
  }

  kernel_assert(kernel_data.film.pass_shadow_catcher != PASS_UNUSED);
  kernel_assert(kernel_data.film.pass_shadow_catcher_matte != PASS_UNUSED);

  /* Matte pass. */
  if (kernel_shadow_catcher_is_matte_path(path_flag)) {
    film_write_pass_spectrum(buffer + kernel_data.film.pass_shadow_catcher_matte, contribution);
    /* NOTE: Accumulate the combined pass and to the samples count pass, so that the adaptive
     * sampling is based on how noisy the combined pass is as if there were no catchers in the
     * scene. */
  }

  /* Shadow catcher pass. */
  if (kernel_shadow_catcher_is_object_pass(path_flag)) {
    film_write_pass_spectrum(buffer + kernel_data.film.pass_shadow_catcher, contribution);
    return true;
  }

  return false;
}

ccl_device bool film_write_shadow_catcher_transparent(KernelGlobals kg,
                                                      const uint32_t path_flag,
                                                      const Spectrum contribution,
                                                      const float transparent,
                                                      ccl_global float *ccl_restrict buffer)
{
  if (!kernel_data.integrator.has_shadow_catcher) {
    return false;
  }

  kernel_assert(kernel_data.film.pass_shadow_catcher != PASS_UNUSED);
  kernel_assert(kernel_data.film.pass_shadow_catcher_matte != PASS_UNUSED);

  if (path_flag & PATH_RAY_SHADOW_CATCHER_BACKGROUND) {
    return true;
  }

  /* Matte pass. */
  if (kernel_shadow_catcher_is_matte_path(path_flag)) {
    const float3 contribution_rgb = spectrum_to_rgb(contribution);

    film_write_pass_float4(buffer + kernel_data.film.pass_shadow_catcher_matte,
                           make_float4(contribution_rgb, transparent));
    /* NOTE: Accumulate the combined pass and to the samples count pass, so that the adaptive
     * sampling is based on how noisy the combined pass is as if there were no catchers in the
     * scene. */
  }

  /* Shadow catcher pass. */
  if (kernel_shadow_catcher_is_object_pass(path_flag)) {
    /* NOTE: The transparency of the shadow catcher pass is ignored. It is not needed for the
     * calculation and the alpha channel of the pass contains numbers of samples contributed to a
     * pixel of the pass. */
    film_write_pass_spectrum(buffer + kernel_data.film.pass_shadow_catcher, contribution);
    return true;
  }

  return false;
}

ccl_device void film_write_shadow_catcher_transparent_only(KernelGlobals kg,
                                                           const uint32_t path_flag,
                                                           const float transparent,
                                                           ccl_global float *ccl_restrict buffer)
{
  if (!kernel_data.integrator.has_shadow_catcher) {
    return;
  }

  kernel_assert(kernel_data.film.pass_shadow_catcher_matte != PASS_UNUSED);

  /* Matte pass. */
  if (kernel_shadow_catcher_is_matte_path(path_flag)) {
    film_write_pass_float(buffer + kernel_data.film.pass_shadow_catcher_matte + 3, transparent);
  }
}

/* Write shadow catcher passes on a bounce from the shadow catcher object. */
ccl_device_forceinline void film_write_shadow_catcher_bounce_data(
    KernelGlobals kg, IntegratorState state, ccl_global float *ccl_restrict render_buffer)
{
  kernel_assert(kernel_data.film.pass_shadow_catcher_sample_count != PASS_UNUSED);
  kernel_assert(kernel_data.film.pass_shadow_catcher_matte != PASS_UNUSED);

  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);

  /* Count sample for the shadow catcher object. */
  film_write_pass_float(buffer + kernel_data.film.pass_shadow_catcher_sample_count, 1.0f);

  /* Since the split is done, the sample does not contribute to the matte, so accumulate it as
   * transparency to the matte. */
  const Spectrum throughput = INTEGRATOR_STATE(state, path, throughput);
  film_write_pass_float(buffer + kernel_data.film.pass_shadow_catcher_matte + 3,
                        average(throughput));

  /* hdCycles: Karma's Background holdouts are shadow catchers. */
  if (kernel_data.kernel_features & KERNEL_FEATURE_LPE) {
    film_write_lpe_holdout_coverage(kg, state, buffer);
  }
}

#endif /* __SHADOW_CATCHER__ */

/* --------------------------------------------------------------------
 * Render passes.
 */

/* Write combined pass. */
ccl_device_inline void film_write_combined_pass(KernelGlobals kg,
                                                const PathRayVisibility path_visibility,
                                                const uint32_t path_flag,
                                                const int sample,
                                                const Spectrum contribution,
                                                ccl_global float *ccl_restrict buffer)
{
  if (film_lpe_holdout_only(kg, path_flag)) {
    return;
  }
#ifdef __SHADOW_CATCHER__
  if (film_write_shadow_catcher(kg, path_flag, contribution, buffer)) {
    return;
  }
#endif

  if (kernel_data.film.light_pass_flag & PASSMASK(COMBINED)) {
    film_write_pass_spectrum(buffer + kernel_data.film.pass_combined, contribution);
  }

  film_write_adaptive_buffer(kg, sample, contribution, buffer);
  film_write_volume_scattering_guiding_pass(kg, buffer, path_visibility, path_flag, contribution);
}

/* Write combined pass with transparency. */
ccl_device_inline void film_write_combined_transparent_pass(
    KernelGlobals kg,
    const PathRayVisibility path_visibility,
    const uint32_t path_flag,
    const int sample,
    const Spectrum contribution,
    const float transparent,
    ccl_global float *ccl_restrict buffer)
{
  if (film_lpe_holdout_only(kg, path_flag)) {
    return;
  }
#ifdef __SHADOW_CATCHER__
  if (film_write_shadow_catcher_transparent(kg, path_flag, contribution, transparent, buffer)) {
    return;
  }
#endif

  if (kernel_data.film.light_pass_flag & PASSMASK(COMBINED)) {
    const float3 contribution_rgb = spectrum_to_rgb(contribution);

    film_write_pass_float4(buffer + kernel_data.film.pass_combined,
                           make_float4(contribution_rgb, transparent));
  }

  film_write_adaptive_buffer(kg, sample, contribution, buffer);
  film_write_volume_scattering_guiding_pass(kg, buffer, path_visibility, path_flag, contribution);
}

/* How directly visible emission goes to the visible lights pass (Karma's CL), when it is used:
 * lights write it instead of the emission pass, the world in addition to the background pass
 * (which the shadow catcher reads). */
enum FilmVisibleLight {
  FILM_VISIBLE_LIGHT_NONE = 0,
  FILM_VISIBLE_LIGHT_INSTEAD,
  FILM_VISIBLE_LIGHT_ALSO,
};

/* Write background or emission to appropriate pass. */
ccl_device_inline void film_write_emission_or_background_pass(
    KernelGlobals kg,
    ConstIntegratorState state,
    Spectrum contribution,
    ccl_global float *ccl_restrict buffer,
    const int pass,
    const int lightgroup = LIGHTGROUP_NONE,
    const FilmVisibleLight visible_light = FILM_VISIBLE_LIGHT_NONE,
    const ccl_global KernelLight *klight = nullptr,
    const bool write_denoising_albedo = true)
{
  if (!(kernel_data.film.light_pass_flag & PASS_ANY)) {
    return;
  }

#ifdef __PASSES__
  const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);
  int pass_offset = PASS_UNUSED;
  if (film_lpe_holdout_only(kg, path_flag)) {
    return;
  }

  /* Denoising albedo. */
#  ifdef __DENOISING_FEATURES__
  if (write_denoising_albedo && (path_flag & PATH_RAY_DENOISING_FEATURES)) {
    if (kernel_data.film.pass_denoising_albedo != PASS_UNUSED) {
      const Spectrum denoising_feature_throughput = INTEGRATOR_STATE(
          state, path, denoising_feature_throughput);
      const Spectrum denoising_albedo = denoising_feature_throughput * contribution;
      film_write_pass_spectrum(buffer + kernel_data.film.pass_denoising_albedo, denoising_albedo);
    }
  }
#  endif /* __DENOISING_FEATURES__ */

  const bool is_shadowcatcher = (path_flag & PATH_RAY_SHADOW_CATCHER_HIT) != 0;
  /* hdCycles: ids from num_lightgroup_passes on are tags of light path expressions only. */
  if (!is_shadowcatcher && lightgroup != LIGHTGROUP_NONE &&
      lightgroup < kernel_data.film.num_lightgroup_passes &&
      kernel_data.film.pass_lightgroup != PASS_UNUSED)
  {
    film_write_pass_spectrum(buffer + kernel_data.film.pass_lightgroup + 3 * lightgroup,
                             contribution);
  }

  if (!(path_flag & PATH_RAY_ANY_PASS)) {
    /* Directly visible, write to emission or background pass. */
    pass_offset = pass;
    if (visible_light != FILM_VISIBLE_LIGHT_NONE &&
        kernel_data.film.pass_visible_lights != PASS_UNUSED)
    {
      if (visible_light == FILM_VISIBLE_LIGHT_INSTEAD) {
        pass_offset = kernel_data.film.pass_visible_lights;
      }
      else {
        /* Wherever the background pass gets the world (also behind shadow catchers), so CL
         * composites with the shadow catcher like the background pass does. The background
         * behind a catcher (PATH_RAY_SHADOW_CATCHER_BACKGROUND, intersect_closest.h) is shaded
         * by the split path at the camera hit, before any scatter sets PATH_RAY_ANY_PASS, so it
         * takes this branch like the background pass. */
        film_write_pass_spectrum(buffer + kernel_data.film.pass_visible_lights, contribution);
      }
    }
  }
  else if (is_shadowcatcher) {
    /* Don't write any light passes for shadow catcher, for easier
     * compositing back together of the combined pass. */
    return;
  }
  else if (kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_PASSES) {
    if (path_flag & PATH_RAY_SURFACE_PASS) {
      /* Indirectly visible through reflection. */
      Spectrum diffuse_weight = INTEGRATOR_STATE(state, path, pass_diffuse_weight);
      Spectrum glossy_weight = INTEGRATOR_STATE(state, path, pass_glossy_weight);
      /* A light hit after one bounce is scaled by that bounce's lobes, the split of these
       * weights. Deeper bounces keep the first bounce's split. */
      if (klight && (kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_MULTIPLIERS) &&
          INTEGRATOR_STATE(state, path, bounce) == 1)
      {
        light_pass_weights_mul_diffuse_glossy(
            &diffuse_weight, &glossy_weight, klight->diffuse_fac, klight->glossy_fac);
      }

      /* Glossy */
      const int glossy_pass_offset = ((INTEGRATOR_STATE(state, path, bounce) == 1) ?
                                          kernel_data.film.pass_glossy_direct :
                                          kernel_data.film.pass_glossy_indirect);
      if (glossy_pass_offset != PASS_UNUSED) {
        film_write_pass_spectrum(buffer + glossy_pass_offset, glossy_weight * contribution);
      }

      /* Transmission */
      const int transmission_pass_offset = ((INTEGRATOR_STATE(state, path, bounce) == 1) ?
                                                kernel_data.film.pass_transmission_direct :
                                                kernel_data.film.pass_transmission_indirect);

      if (transmission_pass_offset != PASS_UNUSED) {
        /* Transmission is what remains if not diffuse and glossy, not stored explicitly to save
         * GPU memory. */
        const Spectrum transmission_weight = one_spectrum() - diffuse_weight - glossy_weight;
        film_write_pass_spectrum(buffer + transmission_pass_offset,
                                 transmission_weight * contribution);
      }

      /* Reconstruct diffuse subset of throughput. */
      pass_offset = (INTEGRATOR_STATE(state, path, bounce) == 1) ?
                        kernel_data.film.pass_diffuse_direct :
                        kernel_data.film.pass_diffuse_indirect;
      if (pass_offset != PASS_UNUSED) {
        contribution *= diffuse_weight;
      }
    }
    else if (path_flag & PATH_RAY_VOLUME_PASS) {
      /* Indirectly visible through volume. */
      pass_offset = (INTEGRATOR_STATE(state, path, bounce) == 1) ?
                        kernel_data.film.pass_volume_direct :
                        kernel_data.film.pass_volume_indirect;
    }
  }

  /* Single write call for GPU coherence. */
  if (pass_offset != PASS_UNUSED) {
    film_write_pass_spectrum(buffer + pass_offset, contribution);
  }
#endif /* __PASSES__ */
}

/* Write light contribution to render buffer. */
ccl_device_inline void film_write_direct_light(KernelGlobals kg,
                                               ConstIntegratorShadowState state,
                                               ccl_global float *ccl_restrict render_buffer)
{
  /* The throughput for shadow paths already contains the light shader evaluation. */
  Spectrum contribution = INTEGRATOR_STATE(state, shadow_path, throughput);
  film_clamp_light(kg, &contribution, INTEGRATOR_STATE(state, shadow_path, bounce));

  ccl_global float *buffer = film_pass_pixel_render_buffer_shadow(kg, state, render_buffer);

  const PathRayVisibility path_visibility = INTEGRATOR_STATE(state, shadow_path, visibility);
  const uint32_t path_flag = INTEGRATOR_STATE(state, shadow_path, flag);
  const int sample = INTEGRATOR_STATE(state, shadow_path, sample);

  /* hdCycles: a Matte holdout's path writes only the `holdout;` light path expressions. */
  if (film_lpe_holdout_only(kg, path_flag)) {
    if (!(path_flag & PATH_RAY_SHADOW_FOR_AO)) {
      film_write_lpe_direct_light(kg, state, contribution, buffer, LPE_RULE_HOLDOUT);
    }
    return;
  }

  /* Ambient occlusion. */
  if (path_flag & PATH_RAY_SHADOW_FOR_AO) {
    if ((kernel_data.kernel_features & KERNEL_FEATURE_AO_PASS) &&
        (path_visibility & PATH_RAY_VISIBILITY_CAMERA))
    {
      film_write_pass_spectrum(buffer + kernel_data.film.pass_ao,
                               film_camera_coverage(kg, contribution));
    }
    if (kernel_data.kernel_features & KERNEL_FEATURE_AO_ADDITIVE) {
      const Spectrum ao_weight = INTEGRATOR_STATE(state, shadow_path, unshadowed_throughput);
      film_write_combined_pass(
          kg, path_visibility, path_flag, sample, contribution * ao_weight, buffer);
      if (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) {
        film_write_deep_light(kg,
                              INTEGRATOR_STATE(state, shadow_path, deep_slot),
                              path_flag,
                              contribution * ao_weight,
                              buffer);
      }
    }
    return;
  }

  /* Direct light shadow. */
  film_write_combined_pass(kg, path_visibility, path_flag, sample, contribution, buffer);
  if (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) {
    film_write_deep_light(
        kg, INTEGRATOR_STATE(state, shadow_path, deep_slot), path_flag, contribution, buffer);
  }

#ifdef __PASSES__
  if (kernel_data.film.light_pass_flag & PASS_ANY) {
    const uint32_t path_flag = INTEGRATOR_STATE(state, shadow_path, flag);

    /* Don't write any light passes for shadow catcher, for easier
     * compositing back together of the combined pass. */
    if (path_flag & PATH_RAY_SHADOW_CATCHER_HIT) {
      /* hdCycles: except the `holdout;` light path expressions, the lighting of the catcher (see
       * lpe_rule_mask). */
      const int rule_mask = lpe_rule_mask(path_flag, LPE_RULE_NORMAL);
      if ((kernel_data.kernel_features & KERNEL_FEATURE_LPE) && rule_mask) {
        film_write_lpe_direct_light(kg, state, contribution, buffer, rule_mask);
      }
      return;
    }

    /* Write lightgroup pass. LIGHTGROUP_NONE is ~0 so decode from unsigned to signed */
    const int lightgroup = (int)(INTEGRATOR_STATE(state, shadow_path, lightgroup)) - 1;
    if (lightgroup != LIGHTGROUP_NONE && lightgroup < kernel_data.film.num_lightgroup_passes &&
        kernel_data.film.pass_lightgroup != PASS_UNUSED)
    {
      film_write_pass_spectrum(buffer + kernel_data.film.pass_lightgroup + 3 * lightgroup,
                               contribution);
    }

    if (kernel_data.kernel_features & KERNEL_FEATURE_LPE) {
      film_write_lpe_direct_light(kg, state, contribution, buffer, LPE_RULE_NORMAL);
    }

    if (kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_PASSES) {
      int pass_offset = PASS_UNUSED;

      if (path_flag & PATH_RAY_SURFACE_PASS) {
        /* Indirectly visible through reflection. */
        const Spectrum diffuse_weight = INTEGRATOR_STATE(state, shadow_path, pass_diffuse_weight);
        const Spectrum glossy_weight = INTEGRATOR_STATE(state, shadow_path, pass_glossy_weight);

        /* Glossy */
        const int glossy_pass_offset = ((INTEGRATOR_STATE(state, shadow_path, bounce) == 0) ?
                                            kernel_data.film.pass_glossy_direct :
                                            kernel_data.film.pass_glossy_indirect);
        if (glossy_pass_offset != PASS_UNUSED) {
          film_write_pass_spectrum(buffer + glossy_pass_offset, glossy_weight * contribution);
        }

        /* Transmission */
        const int transmission_pass_offset = ((INTEGRATOR_STATE(state, shadow_path, bounce) == 0) ?
                                                  kernel_data.film.pass_transmission_direct :
                                                  kernel_data.film.pass_transmission_indirect);

        if (transmission_pass_offset != PASS_UNUSED) {
          /* Transmission is what remains if not diffuse and glossy, not stored explicitly to save
           * GPU memory. */
          const Spectrum transmission_weight = one_spectrum() - diffuse_weight - glossy_weight;
          film_write_pass_spectrum(buffer + transmission_pass_offset,
                                   transmission_weight * contribution);
        }

        /* Reconstruct diffuse subset of throughput. */
        pass_offset = (INTEGRATOR_STATE(state, shadow_path, bounce) == 0) ?
                          kernel_data.film.pass_diffuse_direct :
                          kernel_data.film.pass_diffuse_indirect;
        if (pass_offset != PASS_UNUSED) {
          contribution *= diffuse_weight;
        }
      }
      else if (path_flag & PATH_RAY_VOLUME_PASS) {
        /* Indirectly visible through volume. */
        pass_offset = (INTEGRATOR_STATE(state, shadow_path, bounce) == 0) ?
                          kernel_data.film.pass_volume_direct :
                          kernel_data.film.pass_volume_indirect;
      }

      /* Single write call for GPU coherence. */
      if (pass_offset != PASS_UNUSED) {
        film_write_pass_spectrum(buffer + pass_offset, contribution);
      }
    }
  }
#endif
}

/* hdCycles: the `unoccluded;` light path expressions of a shadow path, once at its end, before
 * the shadow color: the light that passed the blockers (MIS weighted, the bounce rays that reach
 * the light add the rest), and the light they stopped without the MIS weight (bounce rays cannot
 * reach it). `light` is the throughput before any blocker (integrator_intersect_shadow). */
ccl_device_inline void film_write_direct_light_unoccluded(KernelGlobals kg,
                                                          ConstIntegratorShadowState state,
                                                          ccl_global float *ccl_restrict
                                                              render_buffer,
                                                          const bool opaque)
{
#ifdef __PASSES__
  const uint32_t path_flag = INTEGRATOR_STATE(state, shadow_path, flag);
  const int rule_mask = lpe_rule_mask(path_flag, LPE_RULE_UNOCCLUDED);
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_LPE_UNOCCLUDED) ||
      (path_flag & PATH_RAY_SHADOW_FOR_AO) || rule_mask == 0)
  {
    return;
  }
  const Spectrum light = INTEGRATOR_STATE(state, shadow_path, unshadowed_throughput);
  const Spectrum passed = opaque ? zero_spectrum() :
                                   Spectrum(INTEGRATOR_STATE(state, shadow_path, throughput));
  Spectrum contribution = passed + max(light - passed, zero_spectrum()) *
                                       INTEGRATOR_STATE(state, shadow_path, lpe_unoccluded_weight);
  film_clamp_light(kg, &contribution, INTEGRATOR_STATE(state, shadow_path, bounce));
  ccl_global float *buffer = film_pass_pixel_render_buffer_shadow(kg, state, render_buffer);
  film_write_lpe_direct_light(kg, state, contribution, buffer, rule_mask);
#endif
}

/* Write transparency to render buffer.
 *
 * Note that we accumulate transparency = 1 - alpha in the render buffer.
 * Otherwise we'd have to write alpha on path termination, which happens
 * in many places. */
ccl_device_inline void film_write_transparent(KernelGlobals kg,
                                              const uint32_t path_flag,
                                              const float transparent,
                                              ccl_global float *ccl_restrict buffer)
{
  if (kernel_data.film.light_pass_flag & PASSMASK(COMBINED)) {
    film_write_pass_float(buffer + kernel_data.film.pass_combined + 3, transparent);
  }

#ifdef __SHADOW_CATCHER__
  film_write_shadow_catcher_transparent_only(kg, path_flag, transparent, buffer);
#endif

  if (path_flag & PATH_RAY_VOLUME_PRIMARY_TRANSMIT) {
    kernel_assert(kernel_data.film.pass_volume_transmit != PASS_UNUSED);
    film_write_pass_spectrum(buffer + kernel_data.film.pass_volume_transmit,
                             make_spectrum(transparent));
  }
}

/* Write holdout to render buffer. */
ccl_device_inline void film_write_holdout(KernelGlobals kg,
                                          ConstIntegratorState state,
                                          const uint32_t path_flag,
                                          const float transparent,
                                          ccl_global float *ccl_restrict render_buffer)
{
  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
  film_write_transparent(kg, path_flag, transparent, buffer);
}

/* Write background contribution to render buffer.
 *
 * Includes transparency, matching film_write_transparent. */
ccl_device_inline void film_write_background(KernelGlobals kg,
                                             ConstIntegratorState state,
                                             const Spectrum L,
                                             const float transparent,
                                             const bool is_transparent_background_ray,
                                             ccl_global float *ccl_restrict render_buffer)
{
  Spectrum contribution = INTEGRATOR_STATE(state, path, throughput) * L;
  film_clamp_light(kg, &contribution, INTEGRATOR_STATE(state, path, bounce) - 1);

  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
  const PathRayVisibility path_visibility = INTEGRATOR_STATE(state, path, visibility);
  const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);

  if (is_transparent_background_ray) {
    film_write_transparent(kg, path_flag, transparent, buffer);
  }
  else {
    const int sample = INTEGRATOR_STATE(state, path, sample);
    film_write_combined_transparent_pass(
        kg, path_visibility, path_flag, sample, contribution, transparent, buffer);
    /* Camera rays that miss have no slot: the background is no deep sample. */
    if (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) {
      film_write_deep_light(
          kg, INTEGRATOR_STATE(state, path, deep_slot), path_flag, contribution, buffer);
    }
  }
  /* A transparent background is not in the combined pass, so not a visible light either. */
  if (!is_transparent_background_ray) {
    film_write_lpe_hit(
        kg, state, LPE_EVENT_L, kernel_data.background.lightgroup, contribution, buffer);
  }
  /* The path left the scene: Karma's B event, its coverage (alpha expressions such as
   * `!C<TG>*B`), also where the film is transparent. */
  film_write_lpe_hit(kg,
                     state,
                     LPE_EVENT_B,
                     LIGHTGROUP_NONE,
                     film_camera_coverage(kg, INTEGRATOR_STATE(state, path, throughput)),
                     buffer);
  film_write_emission_or_background_pass(kg,
                                         state,
                                         contribution,
                                         buffer,
                                         kernel_data.film.pass_background,
                                         kernel_data.background.lightgroup,
                                         is_transparent_background_ray ?
                                             FILM_VISIBLE_LIGHT_NONE :
                                             FILM_VISIBLE_LIGHT_ALSO);
}

/* Write emission to render buffer. */
ccl_device_inline void film_write_volume_emission(KernelGlobals kg,
                                                  ConstIntegratorState state,
                                                  const Spectrum L,
                                                  ccl_global float *ccl_restrict render_buffer,
                                                  const int lightgroup = LIGHTGROUP_NONE,
                                                  const bool write_denoising_albedo = true)
{
  Spectrum contribution = L;
  film_clamp_light(kg, &contribution, INTEGRATOR_STATE(state, path, bounce) - 1);

  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
  const PathRayVisibility path_visibility = INTEGRATOR_STATE(state, path, visibility);
  const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);
  const int sample = INTEGRATOR_STATE(state, path, sample);

  film_write_combined_pass(kg, path_visibility, path_flag, sample, contribution, buffer);
  if (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) {
    film_write_deep_light(
        kg, INTEGRATOR_STATE(state, path, deep_slot), path_flag, contribution, buffer);
  }
  film_write_lpe_hit(kg, state, LPE_EVENT_O, lightgroup, contribution, buffer);
  film_write_emission_or_background_pass(kg,
                                         state,
                                         contribution,
                                         buffer,
                                         kernel_data.film.pass_emission,
                                         lightgroup,
                                         FILM_VISIBLE_LIGHT_NONE,
                                         nullptr,
                                         write_denoising_albedo);
}

ccl_device_inline void film_write_surface_emission(KernelGlobals kg,
                                                   ConstIntegratorState state,
                                                   const Spectrum L,
                                                   const float mis_weight,
                                                   ccl_global float *ccl_restrict render_buffer,
                                                   const int lightgroup = LIGHTGROUP_NONE,
                                                   const bool is_light = false,
                                                   const ccl_global KernelLight *klight = nullptr)
{
  Spectrum contribution = INTEGRATOR_STATE(state, path, throughput) * L * mis_weight;
  film_clamp_light(kg, &contribution, INTEGRATOR_STATE(state, path, bounce) - 1);

  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
  const PathRayVisibility path_visibility = INTEGRATOR_STATE(state, path, visibility);
  const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);
  const int sample = INTEGRATOR_STATE(state, path, sample);

  film_write_combined_pass(kg, path_visibility, path_flag, sample, contribution, buffer);
  if (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) {
    film_write_deep_light(
        kg, INTEGRATOR_STATE(state, path, deep_slot), path_flag, contribution, buffer);
  }
  film_write_lpe_hit(
      kg, state, is_light ? LPE_EVENT_L : LPE_EVENT_O, lightgroup, contribution, buffer, klight);
  film_write_emission_or_background_pass(kg,
                                         state,
                                         contribution,
                                         buffer,
                                         kernel_data.film.pass_emission,
                                         lightgroup,
                                         is_light ? FILM_VISIBLE_LIGHT_INSTEAD :
                                                    FILM_VISIBLE_LIGHT_NONE,
                                         klight);
}

CCL_NAMESPACE_END
