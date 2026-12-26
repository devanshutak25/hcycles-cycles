/* SPDX-FileCopyrightText: 2011-2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* Light path expressions: the per-path automaton (KERNEL_FEATURE_LPE).
 *
 * A path carries one DFA state (path.lpe_state, see LPE_STATE_DEAD in types.h). Every scatter
 * event moves it, terminal events (light, emission, world) write the rules of the state they
 * reach. All callers test KERNEL_FEATURE_LPE first. While the host compiled nothing,
 * film.lpe_start is LPE_STATE_DEAD and the tables are empty, so the state is tested before any
 * table fetch.
 *
 * Cycles evaluates every closure in the sampled direction, so one bounce mixes diffuse, glossy
 * and transmission. The bounce picks one event class with probability proportional to its part
 * of the BSDF and corrects path.lpe_weight by (part / sum) / probability: each class stays
 * unbiased and the beauty is untouched. Next event estimation knows the light, so it keeps one
 * final state per lobe in the shadow path instead. */

#pragma once

#include "kernel/closure/bsdf.h"
#include "kernel/film/write.h"
#include "kernel/geom/object.h"

CCL_NAMESPACE_BEGIN

/* State after one event, LPE_STATE_DEAD stays dead. label is a LpeLabel. */
ccl_device_inline uint lpe_next(KernelGlobals kg,
                                const uint s,
                                const LpeEventKind kind,
                                const int lightgroup,
                                const int label = LPE_LABEL_NONE)
{
  if (s == LPE_STATE_DEAD) {
    return LPE_STATE_DEAD;
  }
  const uint tag = (lightgroup == LIGHTGROUP_NONE) ? 0 :
                                                     kernel_data_fetch(lpe_tag_class, lightgroup);
  const uint num_labels = kernel_data.film.lpe_num_labels;
  const uint cls = (uint(kind) * kernel_data.film.lpe_num_tags + tag) * num_labels +
                   ((num_labels > 1) ? uint(label) : 0u);
  return kernel_data_fetch(lpe_transition, s * kernel_data.film.lpe_num_classes + cls);
}

/* Lights, the world and geometry lights are L, other emissive triangles O. */
ccl_device_inline LpeEventKind lpe_light_kind(KernelGlobals kg,
                                              const int light_type,
                                              const int object)
{
  return (light_type != LIGHT_TRIANGLE ||
          (kernel_data_fetch(object_flag, object) & SD_OBJECT_GEOMETRY_LIGHT)) ?
             LPE_EVENT_L :
             LPE_EVENT_O;
}

/* Add a contribution to every pass whose expression accepts state s and has a LpeRuleFlag of
 * rule_mask. */
ccl_device_inline void film_write_lpe(KernelGlobals kg,
                                      const uint s,
                                      const Spectrum contribution,
                                      ccl_global float *ccl_restrict buffer,
                                      const int rule_mask)
{
  if (s == LPE_STATE_DEAD || is_zero(contribution)) {
    return;
  }
  const uint2 range = kernel_data_fetch(lpe_rule_range, s);
  for (uint i = range.x; i < range.x + range.y; i++) {
    const int2 rule = kernel_data_fetch(lpe_rule, i);
    if (rule.y & rule_mask) {
      film_write_pass_spectrum(buffer + rule.x, contribution);
    }
  }
}

/* The rules a path writes: paths that hit a shadow catcher write no light passes (see
 * film_write_emission_or_background_pass), only the `holdout;` ones, and only the path that
 * shades the catcher, not the one split off behind it (PATH_RAY_SHADOW_CATCHER_PASS). So do the
 * paths that hit a Matte holdout (PATH_RAY_LPE_HOLDOUT). */
ccl_device_inline int lpe_rule_mask(const uint32_t path_flag, const int normal_mask)
{
  return (path_flag & PATH_RAY_SHADOW_CATCHER_PASS) ? 0 :
         (path_flag & (PATH_RAY_SHADOW_CATCHER_HIT | PATH_RAY_LPE_HOLDOUT)) ? normal_mask << 2 :
                                                                               normal_mask;
}

/* A light hit by the path carries the mix of the light's diffuse and glossy multipliers over the
 * last bounce's lobes (light_path_multiplier): the factor that turns it into the multiplier of the
 * class that bounce picked. Path start and volume scatter zero the lobe weights, no change then. */
ccl_device_inline Spectrum lpe_light_multiplier(KernelGlobals kg,
                                                ConstIntegratorState state,
                                                const ccl_global KernelLight *klight)
{
  if (!klight || !(kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_MULTIPLIERS)) {
    return one_spectrum();
  }
  const Spectrum diffuse = INTEGRATOR_STATE(state, path, light_mult_diffuse_weight);
  const Spectrum glossy = INTEGRATOR_STATE(state, path, light_mult_glossy_weight);
  const uint kind = INTEGRATOR_STATE(state, path, lpe_kind);
  float fac = 1.0f;
  if ((kind == LPE_EVENT_RD || kind == LPE_EVENT_TD) && !is_zero(diffuse)) {
    fac = klight->diffuse_fac;
  }
  else if (kind == LPE_EVENT_RG && !is_zero(glossy)) {
    fac = klight->glossy_fac;
  }
  /* As light_path_multiplier. */
  const Spectrum mix = max(one_spectrum() + (klight->diffuse_fac - 1.0f) * diffuse +
                               (klight->glossy_fac - 1.0f) * glossy,
                           zero_spectrum());
  return safe_divide(make_spectrum(fac), mix);
}

/* The throughput of a path as coverage in each channel, without the color of the aperture image,
 * whose average is 1. */
ccl_device_inline Spectrum film_camera_coverage(KernelGlobals kg, const Spectrum throughput)
{
  return (kernel_data.cam.aperture_image_color) ? make_spectrum(average(throughput)) : throughput;
}

/* A camera path hit a holdout: its throughput to the holdout coverage passes. */
ccl_device_inline void film_write_lpe_holdout_coverage(KernelGlobals kg,
                                                       ConstIntegratorState state,
                                                       ccl_global float *ccl_restrict buffer)
{
  film_write_lpe(kg,
                 INTEGRATOR_STATE(state, path, lpe_state),
                 film_camera_coverage(kg, INTEGRATOR_STATE(state, path, throughput)),
                 buffer,
                 LPE_RULE_HOLDOUT_COVERAGE);
}

/* A path that writes only the `holdout;` light path expressions (PATH_RAY_LPE_HOLDOUT). */
ccl_device_inline bool film_lpe_holdout_only(KernelGlobals kg, const uint32_t path_flag)
{
  return (kernel_data.kernel_features & KERNEL_FEATURE_LPE_HOLDOUT) &&
         (path_flag & PATH_RAY_LPE_HOLDOUT);
}

/* Light, emission or world hit by the path itself, or the background (B, contribution = the
 * path throughput). klight: the lamp, for its diffuse and glossy multipliers. */
ccl_device_inline void film_write_lpe_hit(KernelGlobals kg,
                                          ConstIntegratorState state,
                                          const LpeEventKind kind,
                                          const int lightgroup,
                                          const Spectrum contribution,
                                          ccl_global float *ccl_restrict buffer,
                                          const ccl_global KernelLight *klight = nullptr)
{
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_LPE)) {
    return;
  }
  /* The path reached the light, nothing blocked it: also the `unoccluded;` passes. Their share
   * of the light behind blockers comes from the light samples
   * (film_write_direct_light_unoccluded). */
  const int rule_mask = lpe_rule_mask(INTEGRATOR_STATE(state, path, flag),
                                      LPE_RULE_NORMAL | LPE_RULE_UNOCCLUDED)
                        << (kind == LPE_EVENT_B ? LPE_RULE_NAMED_SHIFT : 0);
  if (rule_mask == 0) {
    return;
  }
  const uint s = lpe_next(kg, INTEGRATOR_STATE(state, path, lpe_state), kind, lightgroup);
  if (s != LPE_STATE_DEAD) {
    film_write_lpe(kg,
                   s,
                   contribution * Spectrum(INTEGRATOR_STATE(state, path, lpe_weight)) *
                       lpe_light_multiplier(kg, state, klight),
                   buffer,
                   rule_mask);
  }
}

/* The transmission part of a BSDF evaluation, what diffuse and glossy leave. Zero below the
 * rounding of that subtraction, which would give opaque surfaces a faint TG event. */
ccl_device_inline Spectrum lpe_transmission(const ccl_private BsdfEval *eval)
{
  const Spectrum rest = max(eval->sum - eval->diffuse - eval->glossy, zero_spectrum());
  return (reduce_add(rest) > 1e-5f * reduce_add(fabs(eval->sum))) ? rest : zero_spectrum();
}

/* Whether expressions name a BSDF label: only then the coat part of glossy is its own class. */
ccl_device_inline bool lpe_use_labels(KernelGlobals kg)
{
  return kernel_data.film.lpe_num_labels > 1;
}

/* Surface bounce: pick the event of the sampled direction, see the top of this file. rand is a
 * uniform number in [0, 1). The diffuse part of a subsurface exit is TD labelled sss. */
ccl_device_inline void lpe_surface_bounce(KernelGlobals kg,
                                          IntegratorState state,
                                          const ccl_private BsdfEval *eval,
                                          const bool diffuse_transmit,
                                          const bool subsurface_exit,
                                          const int lightgroup,
                                          const float rand)
{
  const uint s = INTEGRATOR_STATE(state, path, lpe_state);
  if (s == LPE_STATE_DEAD) {
    return;
  }

  const Spectrum transmission = lpe_transmission(eval);
  const float p_diffuse = reduce_add(fabs(eval->diffuse));
  const float p_glossy = reduce_add(fabs(eval->glossy));
  const float p_transmission = reduce_add(transmission);
  const float p_sum = p_diffuse + p_glossy + p_transmission;
  if (!(p_sum > 0.0f)) {
    INTEGRATOR_STATE_WRITE(state, path, lpe_state) = LPE_STATE_DEAD;
    return;
  }

  /* The fall-backs keep the picked part non-zero when rand * p_sum rounds up to p_sum. */
  const float r = rand * p_sum;
  LpeEventKind kind;
  int label = LPE_LABEL_NONE;
  Spectrum part;
  float p;
  if (r < p_diffuse || (p_glossy == 0.0f && p_transmission == 0.0f)) {
    kind = diffuse_transmit ? LPE_EVENT_TD : LPE_EVENT_RD;
    label = subsurface_exit ? LPE_LABEL_SSS : LPE_LABEL_NONE;
    part = eval->diffuse;
    p = p_diffuse;
  }
  else if (r < p_diffuse + p_glossy || p_transmission == 0.0f) {
    kind = LPE_EVENT_RG;
    part = eval->glossy;
    p = p_glossy;
    if (lpe_use_labels(kg) && !is_zero(eval->coat)) {
      /* The coat part is RG labelled coat, picked within glossy by the same number. */
      const float p_coat = reduce_add(fabs(eval->coat));
      const Spectrum plain = max(eval->glossy - eval->coat, zero_spectrum());
      const float p_plain = reduce_add(plain);
      if (r - p_diffuse < p_coat || !(p_plain > 0.0f)) {
        label = LPE_LABEL_COAT;
        part = eval->coat;
        p = p_coat;
      }
      else {
        part = plain;
        p = p_plain;
      }
    }
  }
  else {
    kind = LPE_EVENT_TG;
    part = transmission;
    p = p_transmission;
  }

  INTEGRATOR_STATE_WRITE(
      state, path, lpe_weight) = Spectrum(INTEGRATOR_STATE(state, path, lpe_weight)) *
                                 safe_divide(part, eval->sum) * (p_sum / p);
  INTEGRATOR_STATE_WRITE(state, path, lpe_state) = lpe_next(kg, s, kind, lightgroup, label);
  INTEGRATOR_STATE_WRITE(state, path, lpe_kind) = uint8_t(kind);
}

/* State after a scatter event of the given kind and then an albedo event. */
ccl_device_inline uint lpe_albedo_state(KernelGlobals kg,
                                        const uint s,
                                        const LpeEventKind kind,
                                        const int lightgroup,
                                        const int label = LPE_LABEL_NONE)
{
  return lpe_next(kg, lpe_next(kg, s, kind, lightgroup, label), LPE_EVENT_A, LIGHTGROUP_NONE);
}

/* Albedo events (A) of a surface vertex: per event class the albedo of its closures, as the
 * diffuse, glossy and transmission color passes estimate it (closure_albedo), seen through the
 * path so far. Translucent and subsurface closures are TD, glass is RG plus TG. A does not end
 * the path. Its rules follow lpe_rule_mask, as light hits. */
ccl_device_inline void film_write_lpe_surface_albedo(KernelGlobals kg,
                                                     ConstIntegratorState state,
                                                     const ccl_private ShaderData *sd,
                                                     ccl_global float *ccl_restrict render_buffer)
{
  const uint s = INTEGRATOR_STATE(state, path, lpe_state);
  const int rule_mask = lpe_rule_mask(INTEGRATOR_STATE(state, path, flag), LPE_RULE_NORMAL)
                        << LPE_RULE_NAMED_SHIFT;
  if (s == LPE_STATE_DEAD || rule_mask == 0) {
    return;
  }
  const int lightgroup = object_lightgroup(kg, sd->object);
  const uint s_rd = lpe_albedo_state(kg, s, LPE_EVENT_RD, lightgroup);
  const uint s_rg = lpe_albedo_state(kg, s, LPE_EVENT_RG, lightgroup);
  const uint s_td = lpe_albedo_state(kg, s, LPE_EVENT_TD, lightgroup);
  const uint s_tg = lpe_albedo_state(kg, s, LPE_EVENT_TG, lightgroup);
  /* Labelled closures (coat, subsurface) are their own class while expressions name labels. */
  const bool labels = lpe_use_labels(kg);
  const uint s_coat = labels ? lpe_albedo_state(kg, s, LPE_EVENT_RG, lightgroup, LPE_LABEL_COAT) :
                               LPE_STATE_DEAD;
  const uint s_sss = labels ? lpe_albedo_state(kg, s, LPE_EVENT_TD, lightgroup, LPE_LABEL_SSS) :
                              LPE_STATE_DEAD;
  if (s_rd == LPE_STATE_DEAD && s_rg == LPE_STATE_DEAD && s_td == LPE_STATE_DEAD &&
      s_tg == LPE_STATE_DEAD && s_coat == LPE_STATE_DEAD && s_sss == LPE_STATE_DEAD)
  {
    return;
  }

  Spectrum albedo_rd = zero_spectrum();
  Spectrum albedo_rg = zero_spectrum();
  Spectrum albedo_td = zero_spectrum();
  Spectrum albedo_tg = zero_spectrum();
  Spectrum albedo_coat = zero_spectrum();
  Spectrum albedo_sss = zero_spectrum();
  for (int i = 0; i < sd->num_closure; i++) {
    const ccl_private ShaderClosure *sc = &sd->closure[i];
    if (CLOSURE_IS_BSDF_DIFFUSE(sc->type) || CLOSURE_IS_BSSRDF(sc->type)) {
      if (sc->type == CLOSURE_BSDF_TRANSLUCENT_ID ||
          sc->type == CLOSURE_BSDF_ROUGH_TRANSLUCENT_ID || CLOSURE_IS_BSSRDF(sc->type))
      {
        if (labels && CLOSURE_IS_BSSRDF(sc->type)) {
          if (s_sss != LPE_STATE_DEAD) {
            albedo_sss += closure_albedo(kg, sd, sc, true, true);
          }
        }
        else if (s_td != LPE_STATE_DEAD) {
          albedo_td += closure_albedo(kg, sd, sc, true, true);
        }
      }
      else if (s_rd != LPE_STATE_DEAD) {
        albedo_rd += closure_albedo(kg, sd, sc, true, true);
      }
    }
    else if (CLOSURE_IS_BSDF_GLOSSY(sc->type) || CLOSURE_IS_GLASS(sc->type)) {
      if (labels && closure_is_lpe_coat(sd, sc)) {
        if (s_coat != LPE_STATE_DEAD) {
          albedo_coat += closure_albedo(kg, sd, sc, true, false);
        }
      }
      else if (s_rg != LPE_STATE_DEAD) {
        albedo_rg += closure_albedo(kg, sd, sc, true, false);
      }
      if (CLOSURE_IS_GLASS(sc->type) && s_tg != LPE_STATE_DEAD) {
        albedo_tg += closure_albedo(kg, sd, sc, false, true);
      }
    }
    else if (CLOSURE_IS_BSDF_TRANSMISSION(sc->type) && s_tg != LPE_STATE_DEAD) {
      albedo_tg += closure_albedo(kg, sd, sc, false, true);
    }
  }

  const Spectrum weight = INTEGRATOR_STATE(state, path, throughput) *
                          Spectrum(INTEGRATOR_STATE(state, path, lpe_weight));
  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
  film_write_lpe(kg, s_rd, weight * albedo_rd, buffer, rule_mask);
  film_write_lpe(kg, s_rg, weight * albedo_rg, buffer, rule_mask);
  film_write_lpe(kg, s_td, weight * albedo_td, buffer, rule_mask);
  film_write_lpe(kg, s_tg, weight * albedo_tg, buffer, rule_mask);
  film_write_lpe(kg, s_coat, weight * albedo_coat, buffer, rule_mask);
  film_write_lpe(kg, s_sss, weight * albedo_sss, buffer, rule_mask);
}

/* Albedo event of a volume scatter vertex, V then A. throughput is the path's at the vertex:
 * distance sampling already weighs it by the scattering albedo (sigma_s), so the expected value
 * is the volume's albedo times its coverage, as a surface's albedo times its coverage. */
ccl_device_inline void film_write_lpe_volume_albedo(KernelGlobals kg,
                                                    ConstIntegratorState state,
                                                    const int lightgroup,
                                                    const Spectrum throughput,
                                                    ccl_global float *ccl_restrict render_buffer)
{
  const uint s = INTEGRATOR_STATE(state, path, lpe_state);
  const int rule_mask = lpe_rule_mask(INTEGRATOR_STATE(state, path, flag), LPE_RULE_NORMAL)
                        << LPE_RULE_NAMED_SHIFT;
  if (s == LPE_STATE_DEAD || rule_mask == 0) {
    return;
  }
  const uint s_v = lpe_albedo_state(kg, s, LPE_EVENT_V, lightgroup);
  if (s_v != LPE_STATE_DEAD) {
    film_write_lpe(kg,
                   s_v,
                   throughput * Spectrum(INTEGRATOR_STATE(state, path, lpe_weight)),
                   film_pass_pixel_render_buffer(kg, state, render_buffer),
                   rule_mask);
  }
}

/* Final state of one lobe of a next event estimation: the vertex event, the refractions of an
 * MNEE caustic path (casters untagged), then the light. */
ccl_device_inline uint lpe_nee_lobe(KernelGlobals kg,
                                    const uint s,
                                    const LpeEventKind kind,
                                    const int lightgroup,
                                    const int num_casters,
                                    const LpeEventKind light_kind,
                                    const int light_lightgroup,
                                    const int label = LPE_LABEL_NONE)
{
  uint next = lpe_next(kg, s, kind, lightgroup, label);
  for (int i = 0; i < num_casters; i++) {
    next = lpe_next(kg, next, LPE_EVENT_TG, LIGHTGROUP_NONE);
  }
  return lpe_next(kg, next, light_kind, light_lightgroup);
}

/* `unoccluded;` passes: one over the MIS weight of a light sample. Bounce rays cannot reach a
 * light behind a blocker, so a blocked light sample gives the whole light, as shadow colors do
 * (light_sample_shadow_color_init). MNEE has no MIS weight (1). Emissive objects (O) are no
 * lights in Karma: only the light that passed, so `unoccluded;C.*O` is `C.*O`. */
ccl_device_inline void lpe_unoccluded_init(KernelGlobals kg,
                                           IntegratorShadowState shadow_state,
                                           const LpeEventKind light_kind,
                                           const float mis_weight)
{
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_LPE_UNOCCLUDED)) {
    return;
  }
  if (light_kind == LPE_EVENT_O) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, lpe_unoccluded_weight) = 0.0f;
  }
  else if (mis_weight > 0.0f) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, lpe_unoccluded_weight) = 1.0f / mis_weight;
  }
}

/* Shadow lobe weight to store: the shadow weights are half floats on GPU and the path weight
 * is unbounded, clamp so it can't overflow to a permanent inf pixel. */
ccl_device_inline Spectrum lpe_shadow_weight(const Spectrum weight)
{
  return min(weight, make_spectrum(65504.0f));
}

/* Next event estimation from a surface: one final state and weight per lobe, the diffuse one
 * reflected or transmitted by the side of the light (labelled sss at a subsurface exit). eval is
 * the final BSDF evaluation. The shadow path has three lobes: when the coat part of glossy
 * reaches another state than the rest, rand (uniform in [0, 1)) picks one of the two for the
 * glossy lobe, weighted by one over its probability. */
ccl_device_inline void lpe_surface_nee(KernelGlobals kg,
                                       ConstIntegratorState state,
                                       IntegratorShadowState shadow_state,
                                       const ccl_private BsdfEval *eval,
                                       const bool diffuse_transmit,
                                       const bool subsurface_exit,
                                       const int lightgroup,
                                       const int num_casters,
                                       const LpeEventKind light_kind,
                                       const int light_lightgroup,
                                       const float rand)
{
  const uint s = INTEGRATOR_STATE(state, path, lpe_state);
  const Spectrum weight = INTEGRATOR_STATE(state, path, lpe_weight);
  const Spectrum transmission = lpe_transmission(eval);

  uint s_diffuse = LPE_STATE_DEAD;
  uint s_glossy = LPE_STATE_DEAD;
  uint s_transmission = LPE_STATE_DEAD;
  Spectrum glossy = eval->glossy;
  if (!is_zero(eval->diffuse)) {
    s_diffuse = lpe_nee_lobe(kg,
                             s,
                             diffuse_transmit ? LPE_EVENT_TD : LPE_EVENT_RD,
                             lightgroup,
                             num_casters,
                             light_kind,
                             light_lightgroup,
                             subsurface_exit ? LPE_LABEL_SSS : LPE_LABEL_NONE);
  }
  if (!is_zero(eval->glossy)) {
    s_glossy = lpe_nee_lobe(
        kg, s, LPE_EVENT_RG, lightgroup, num_casters, light_kind, light_lightgroup);
    if (lpe_use_labels(kg) && !is_zero(eval->coat)) {
      const uint s_coat = lpe_nee_lobe(kg,
                                       s,
                                       LPE_EVENT_RG,
                                       lightgroup,
                                       num_casters,
                                       light_kind,
                                       light_lightgroup,
                                       LPE_LABEL_COAT);
      if (s_coat != s_glossy) {
        const Spectrum plain = max(eval->glossy - eval->coat, zero_spectrum());
        const float p_coat = reduce_add(fabs(eval->coat));
        const float p_plain = reduce_add(plain);
        if (rand * (p_coat + p_plain) < p_coat || !(p_plain > 0.0f)) {
          s_glossy = s_coat;
          glossy = eval->coat * ((p_coat + p_plain) / p_coat);
        }
        else {
          glossy = plain * ((p_coat + p_plain) / p_plain);
        }
      }
    }
  }
  if (!is_zero(transmission)) {
    s_transmission = lpe_nee_lobe(
        kg, s, LPE_EVENT_TG, lightgroup, num_casters, light_kind, light_lightgroup);
  }

  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, lpe_states) = uint64_t(s_diffuse) |
                                                                  (uint64_t(s_glossy) << 16) |
                                                                  (uint64_t(s_transmission) << 32);
  if (s_diffuse != LPE_STATE_DEAD) {
    INTEGRATOR_STATE_WRITE(shadow_state,
                           shadow_path,
                           lpe_diffuse_weight) = lpe_shadow_weight(
        weight * safe_divide(eval->diffuse, eval->sum));
  }
  if (s_glossy != LPE_STATE_DEAD) {
    INTEGRATOR_STATE_WRITE(shadow_state,
                           shadow_path,
                           lpe_glossy_weight) = lpe_shadow_weight(
        weight * safe_divide(glossy, eval->sum));
  }
  if (s_transmission != LPE_STATE_DEAD) {
    INTEGRATOR_STATE_WRITE(
        shadow_state, shadow_path, lpe_transmission_weight) = lpe_shadow_weight(
        weight * safe_divide(transmission, eval->sum));
  }
}

/* Shadow path with one final state s (volume scatter, shadow-linking dedicated light), weighted
 * like the path, times scale. */
ccl_device_inline void lpe_shadow_single(ConstIntegratorState state,
                                         IntegratorShadowState shadow_state,
                                         const uint s,
                                         const Spectrum scale = one_spectrum())
{
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, lpe_states) = uint64_t(s) |
                                                                  (uint64_t(0xFFFFFFFFu) << 16);
  if (s != LPE_STATE_DEAD) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, lpe_diffuse_weight) = lpe_shadow_weight(
        Spectrum(INTEGRATOR_STATE(state, path, lpe_weight)) * scale);
  }
}

/* Shadow path that reached its light: every live lobe state writes its share to the passes of
 * rule_mask. A pass that several lobes reach gets their sum, one atomic add per pass: the rule
 * lists are walked together by pass offset (the host sorts each list, an unsorted one still
 * writes every rule once). */
ccl_device_inline void film_write_lpe_direct_light(KernelGlobals kg,
                                                   ConstIntegratorShadowState state,
                                                   const Spectrum contribution,
                                                   ccl_global float *ccl_restrict buffer,
                                                   const int rule_mask)
{
  const uint64_t states = INTEGRATOR_STATE(state, shadow_path, lpe_states);
  uint next[3];
  uint end[3];
  Spectrum value[3];
  for (int k = 0; k < 3; k++) {
    const uint s = uint((states >> (16 * k)) & 0xFFFF);
    const uint2 range = (s != LPE_STATE_DEAD) ? kernel_data_fetch(lpe_rule_range, s) :
                                                make_uint2(0, 0);
    next[k] = range.x;
    end[k] = range.x + range.y;
  }
  value[0] = (next[0] < end[0]) ?
                 contribution * Spectrum(INTEGRATOR_STATE(state, shadow_path, lpe_diffuse_weight)) :
                 zero_spectrum();
  value[1] = (next[1] < end[1]) ?
                 contribution * Spectrum(INTEGRATOR_STATE(state, shadow_path, lpe_glossy_weight)) :
                 zero_spectrum();
  value[2] = (next[2] < end[2]) ? contribution * Spectrum(INTEGRATOR_STATE(
                                                     state, shadow_path, lpe_transmission_weight)) :
                                  zero_spectrum();

  for (;;) {
    int offset = INT_MAX;
    for (int k = 0; k < 3; k++) {
      if (next[k] < end[k]) {
        offset = min(offset, kernel_data_fetch(lpe_rule, next[k]).x);
      }
    }
    if (offset == INT_MAX) {
      break;
    }
    Spectrum sum = zero_spectrum();
    for (int k = 0; k < 3; k++) {
      if (next[k] < end[k]) {
        const int2 rule = kernel_data_fetch(lpe_rule, next[k]);
        if (rule.x == offset) {
          if (rule.y & rule_mask) {
            sum += value[k];
          }
          next[k]++;
        }
      }
    }
    if (!is_zero(sum)) {
      film_write_pass_spectrum(buffer + offset, sum);
    }
  }
}

CCL_NAMESPACE_END
