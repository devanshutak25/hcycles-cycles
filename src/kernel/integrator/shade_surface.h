/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/integrator/path_state.h"
#include "kernel/integrator/surface_shader.h"

#include "kernel/film/data_passes.h"
#include "kernel/film/denoising_passes.h"
#include "kernel/film/light_cache.h"
#include "kernel/film/light_passes.h"

#include "kernel/light/candidate.h"
#include "kernel/light/sample.h"

#include "kernel/geom/motion_triangle.h"
#include "kernel/geom/triangle.h"

#include "kernel/integrator/guiding.h"
#include "kernel/integrator/haze.h"
#include "kernel/integrator/shadow_linking.h"
#include "kernel/integrator/subsurface.h"
#include "kernel/integrator/volume_stack.h"

#include "kernel/types.h"
#include "util/math_intersect.h"

CCL_NAMESPACE_BEGIN

ccl_device_forceinline void integrate_surface_shader_setup(KernelGlobals kg,
                                                           ConstIntegratorState state,
                                                           ccl_private ShaderData *sd)
{
  Intersection isect ccl_optional_struct_init;
  integrator_state_read_isect(state, &isect);

  Ray ray ccl_optional_struct_init;
  integrator_state_read_ray(state, &ray);

  shader_setup_from_ray(kg, sd, &ray, &isect);

#ifdef __SPECTRAL__
  shader_setup_wavelength(kg, sd, state);
#endif
}

ccl_device_forceinline float3 integrate_surface_ray_offset(KernelGlobals kg,
                                                           const ccl_private ShaderData *sd,
                                                           const float3 ray_P,
                                                           const float3 ray_D)
{
  /* No ray offset needed for other primitive types. */
  if (!(sd->type & PRIMITIVE_TRIANGLE)) {
    return ray_P;
  }

  /* Self intersection tests already account for the case where a ray hits the
   * same primitive. However precision issues can still cause neighboring
   * triangles to be hit. Here we test if the ray-triangle intersection with
   * the same primitive would miss, implying that a neighboring triangle would
   * be hit instead.
   *
   * This relies on triangle intersection to be watertight, and the object inverse
   * object transform to match the one used by ray intersection exactly.
   *
   * Potential improvements:
   * - It appears this happens when either barycentric coordinates are small,
   *   or dot(sd->Ng, ray_D)  is small. Detect such cases and skip test?
   * - Instead of ray offset, can we tweak P to lie within the triangle?
   */

  /* TODO: Investigate if there are better ray offsetting algorithms for each BVH.
   * Cycles and Custom BVH triangle tests aren't numerically identical, meaning
   * this method isn't ideal for them. */

  float3 verts[3];
  if (sd->type == PRIMITIVE_TRIANGLE) {
    triangle_vertices(kg, sd->object, sd->prim, verts);
  }
  else {
    kernel_assert(sd->type == PRIMITIVE_MOTION_TRIANGLE);
    motion_triangle_vertices(kg, sd->object, sd->prim, sd->time, verts);
  }

  float3 local_ray_P = ray_P;
  float3 local_ray_D = ray_D;

  if (!(sd->object_flag & SD_OBJECT_TRANSFORM_APPLIED)) {
    const Transform itfm = object_get_inverse_transform(kg, sd);
    local_ray_P = transform_point(&itfm, local_ray_P);
    local_ray_D = transform_direction(&itfm, local_ray_D);
  }

  if (ray_triangle_intersect_self(local_ray_P, local_ray_D, verts)) {
    return ray_P;
  }
  /* Offset towards the outgoing ray. For transmission, moving towards the incident
   * side can make the ray cross the neighboring triangle at the same interface. */
  return ray_offset(ray_P, dot(ray_D, sd->Ng) < 0.0f ? -sd->Ng : sd->Ng);
}

ccl_device_forceinline bool integrate_surface_holdout(KernelGlobals kg,
                                                      IntegratorState state,
                                                      ccl_private ShaderData *sd,
                                                      ccl_global float *ccl_restrict render_buffer)
{
  /* Write holdout transparency to render buffer and stop if fully holdout. */
  const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);

  if (((sd->runtime_flag & SR_HOLDOUT) || (sd->object_flag & SD_OBJECT_HOLDOUT_MASK)) &&
      (path_flag & PATH_RAY_TRANSPARENT_BACKGROUND))
  {
    const Spectrum holdout_weight = surface_shader_apply_holdout(sd);
    const Spectrum throughput = INTEGRATOR_STATE(state, path, throughput);
    const float transparent = average(holdout_weight * throughput);
    film_write_holdout(kg, state, path_flag, transparent, render_buffer);
    if (isequal(holdout_weight, one_spectrum())) {
      /* hdCycles: Karma shades Matte holdouts for the `holdout;` light path expressions. The path
       * goes on for them only: it leaves the camera's passes (data, denoising) and holdouts. */
      if ((kernel_data.kernel_features & KERNEL_FEATURE_LPE_HOLDOUT) &&
          (sd->object_flag & SD_OBJECT_HOLDOUT_MASK))
      {
        INTEGRATOR_STATE_WRITE(state, path, flag) = (path_flag | PATH_RAY_LPE_HOLDOUT) &
                                                    ~(PATH_RAY_TRANSPARENT_BACKGROUND |
                                                      PATH_RAY_DENOISING_FEATURES);
        film_write_lpe_holdout_coverage(
            kg, state, film_pass_pixel_render_buffer(kg, state, render_buffer));
        return true;
      }
      return false;
    }
  }

  return true;
}

/* Deep output: a hit the camera sees directly or through transparency (bounce 0) takes a slot for
 * the throughput reaching it, its holdout part included, and the light its path brings back. A
 * transparent continuation gives back what it carries on (integrate_surface). A shadow catcher is
 * a black sample at its depth (Karma's for Background holdouts), with the coverage of its shadows
 * in the beauty's alpha, which the host gives it (deep_output.cpp); its light stays out. */
ccl_device_forceinline void integrate_surface_deep(KernelGlobals kg,
                                                   IntegratorState state,
                                                   const ccl_private ShaderData *sd,
                                                   ccl_global float *ccl_restrict render_buffer)
{
  if (INTEGRATOR_STATE(state, path, bounce) != 0 ||
      (INTEGRATOR_STATE(state, path, flag) & PATH_RAY_LPE_HOLDOUT))
  {
    return;
  }
  int slot = DEEP_SLOT_NONE;
  const bool holdout = (sd->runtime_flag & SR_HOLDOUT) ||
                       (sd->object_flag & SD_OBJECT_HOLDOUT_MASK);
  if (sd->object_flag & SD_OBJECT_SHADOW_CATCHER) {
    /* Once, by the main path, not the one split off for the shadow catcher pass. */
    if (!(INTEGRATOR_STATE(state, path, flag) & PATH_RAY_SHADOW_CATCHER_PASS)) {
      ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
      const float z = camera_z_depth(kg, sd->P);
      const float throughput = average(INTEGRATOR_STATE(state, path, throughput));
      if (z > 0.0f && throughput > 0.0f) {
        film_deep_add(kg,
                      buffer,
                      film_deep_slot(kg, buffer, film_deep_key(kg, sd->object, z, false, true)),
                      0.0f,
                      throughput,
                      z,
                      0.0f,
                      object_cryptomatte_id(kg, sd->object));
      }
    }
  }
  else if (!(holdout && kernel_data.film.deep_exclude_holdouts)) {
    slot = film_write_deep_hit(kg,
                               film_pass_pixel_render_buffer(kg, state, render_buffer),
                               sd->object,
                               object_cryptomatte_id(kg, sd->object),
                               camera_z_depth(kg, sd->P),
                               average(INTEGRATOR_STATE(state, path, throughput)));
  }
  INTEGRATOR_STATE_WRITE(state, path, deep_slot) = slot;
}

/* Deep output at a volume boundary the camera sees (bounce 0): it takes no slot, but Russian
 * roulette changes the throughput going on (from `before` to `after`, 0 when the path ends). The
 * difference is coverage of the volume segment it ends (its slot is still the path's) or begins
 * (the slot of the volume segment starting at this depth, film/deep_passes.h), so the coverages
 * still add up to the beauty's alpha. */
ccl_device_forceinline void integrate_surface_deep_volume_boundary(
    KernelGlobals kg,
    IntegratorState state,
    const ccl_private ShaderData *sd,
    const float before,
    const float after,
    ccl_global float *ccl_restrict render_buffer)
{
  if (before == after) {
    return;
  }
  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
  const int slot = INTEGRATOR_STATE(state, path, deep_slot);
  if (slot != DEEP_SLOT_NONE) {
    film_write_deep_continue(kg, slot, after - before, buffer);
  }
  else {
    const float z = camera_z_depth(kg, sd->P);
    film_write_deep_hit(kg, buffer, OBJECT_NONE, 0.0f, z, before - after, z, true);
  }
}

/* Dims the emission of a surface by the distance haze over the segment that ends at it. */
ccl_device_noinline void integrate_surface_haze_emission(KernelGlobals kg,
                                                         ConstIntegratorState state,
                                                         ccl_private ShaderData *sd)
{
  sd->closure_emission_background *= haze_transmittance(
      kg, INTEGRATOR_STATE(state, ray, P), INTEGRATOR_STATE(state, ray, D), sd->ray_length);
}

/* Distance haze over the segment that ends at the surface: writes the haze's light for the share
 * of the surface that is not transparent or held out, and dims all closures but the transparent
 * ones: what is behind them brings the haze of its own full distance. A ray portal counts as
 * opaque: the path starts again at its other end.
 *
 * Evaluated again after integrate_surface_haze_emission(), to keep no value over the code between
 * them. */
ccl_device_noinline void integrate_surface_haze(KernelGlobals kg,
                                                ConstIntegratorState state,
                                                ccl_private ShaderData *sd,
                                                ccl_global float *ccl_restrict render_buffer)
{
  Spectrum transmittance;
  Spectrum light;
  haze_eval(kg,
            INTEGRATOR_STATE(state, ray, P),
            INTEGRATOR_STATE(state, ray, D),
            sd->ray_length,
            &transmittance,
            &light);

  Spectrum alpha = one_spectrum() - surface_shader_transparency(sd);
  if (sd->runtime_flag & SR_RAY_PORTAL) {
    for (int i = 0; i < sd->num_closure; i++) {
      const ccl_private ShaderClosure *sc = &sd->closure[i];
      if (CLOSURE_IS_RAY_PORTAL(sc->type)) {
        alpha += sc->weight;
      }
    }
  }
  alpha = saturate(alpha);
  if (INTEGRATOR_STATE(state, path, flag) & PATH_RAY_TRANSPARENT_BACKGROUND) {
    if (sd->object_flag & SD_OBJECT_HOLDOUT_MASK) {
      alpha = zero_spectrum();
    }
    else if (sd->runtime_flag & SR_HOLDOUT) {
      alpha = saturate(alpha - surface_shader_apply_holdout(sd));
    }
  }
  light *= alpha;
  haze_write_light(kg, state, INTEGRATOR_STATE(state, path, throughput), light, render_buffer);

  for (int i = 0; i < sd->num_closure; i++) {
    ccl_private ShaderClosure *sc = &sd->closure[i];
    if (!CLOSURE_IS_BSDF_TRANSPARENT(sc->type)) {
      sc->weight *= transmittance;
    }
  }
}

ccl_device_forceinline void integrate_surface_emission(KernelGlobals kg,
                                                       IntegratorState state,
                                                       const ccl_private ShaderData *sd,
                                                       ccl_global float *ccl_restrict
                                                           render_buffer)
{
  const PathRayVisibility path_visibility = INTEGRATOR_STATE(state, path, visibility);
  const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);

#ifdef __LIGHT_LINKING__
  if (!(path_visibility & PATH_RAY_VISIBILITY_CAMERA) &&
      !light_link_object_match(kg, light_link_receiver_forward(kg, state), sd->object))
  {
    return;
  }
#endif

#ifdef __SHADOW_LINKING__
  /* Indirect emission of shadow-linked emissive surfaces is done via shadow rays to dedicated
   * light sources. */
  if (kernel_data.kernel_features & KERNEL_FEATURE_SHADOW_LINKING) {
    if (!(path_visibility & PATH_RAY_VISIBILITY_CAMERA) &&
        kernel_object(sd->object).shadow_set_membership != LIGHT_LINK_MASK_ALL)
    {
      return;
    }
  }
#endif

  /* Evaluate emissive closure. */
  const Spectrum L = surface_shader_emission(sd);

  const float mis_weight = light_sample_mis_weight_forward_surface(
      kg, state, path_visibility, path_flag, sd);

  guiding_record_surface_emission(kg, state, L, mis_weight);
  film_write_surface_emission(kg,
                              state,
                              L,
                              mis_weight,
                              render_buffer,
                              object_lightgroup(kg, sd->object),
                              (sd->object_flag & SD_OBJECT_GEOMETRY_LIGHT) != 0);
}

ccl_device int integrate_surface_ray_portal(KernelGlobals kg,
                                            IntegratorState state,
                                            ccl_private ShaderData *sd,
                                            const ccl_private ShaderClosure *sc)
{
  const ccl_private RayPortalClosure *pc = (const ccl_private RayPortalClosure *)sc;

  float sum_sample_weight = 0.0f;
  for (int i = 0; i < sd->num_closure; i++) {
    const ccl_private ShaderClosure *sc = &sd->closure[i];

    if (CLOSURE_IS_BSDF_OR_BSSRDF(sc->type)) {
      sum_sample_weight += sc->sample_weight;
    }
  }
  if (sum_sample_weight <= 0.0f) {
    return LABEL_NONE;
  }

  if (len_squared(sd->P - pc->P) > 1e-9f) {
    /* if the ray origin is changed, unset the current object,
     * so we can potentially hit the same polygon again */
    INTEGRATOR_STATE_WRITE(state, isect, object) = OBJECT_NONE;
    INTEGRATOR_STATE_WRITE(state, ray, P) = pc->P;
  }
  else {
    INTEGRATOR_STATE_WRITE(state, ray, P) = integrate_surface_ray_offset(kg, sd, pc->P, pc->D);
  }
  INTEGRATOR_STATE_WRITE(state, ray, D) = pc->D;
  INTEGRATOR_STATE_WRITE(state, ray, tmin) = 0.0f;
  INTEGRATOR_STATE_WRITE(state, ray, tmax) = FLT_MAX;
#ifdef __RAY_DIFFERENTIALS__
  INTEGRATOR_STATE_WRITE(state, ray, dP) = differential_make_compact(sd->dP);
#endif

  const float pick_pdf = pc->sample_weight / sum_sample_weight;
  INTEGRATOR_STATE_WRITE(state, path, throughput) *= pc->weight / pick_pdf;

  const int label = LABEL_TRANSMIT | LABEL_RAY_PORTAL;
  path_state_next(kg, state, label, sd->runtime_flag, false);

  return label;
}

/* Branch off a shadow path and initialize common part of it.
 * THe common is between the surface shading and configuration of a special shadow ray for the
 * shadow linking. */
ccl_device_inline IntegratorShadowState
integrate_direct_light_shadow_init_common(KernelGlobals kg,
                                          IntegratorState state,
                                          const ccl_private Ray *ccl_restrict ray,
                                          const Spectrum bsdf_spectrum,
                                          const int light_group,
                                          const int mnee_vertex_count,
                                          const bool constant_light_shader)
{
  const DeviceKernel next_kernel = (constant_light_shader) ?
                                       DEVICE_KERNEL_INTEGRATOR_INTERSECT_SHADOW :
                                       DEVICE_KERNEL_INTEGRATOR_SHADE_LIGHT_NEE;

  /* Branch off shadow kernel. */
  IntegratorShadowState shadow_state;
#ifdef __MNEE__
  if (mnee_vertex_count > 0) {
    /* Reuse shadow path that was already allocated by intersect_mnee. */
    shadow_state = integrator_state_get_mnee_shadow_state(state);
    integrator_shadow_path_next(
        shadow_state, DEVICE_KERNEL_INTEGRATOR_SHADOW_PATH_MNEE_PENDING, next_kernel);
  }
  else
#endif
  {
    shadow_state = integrator_shadow_path_init(kg, state, next_kernel, false);
  }

#ifdef __VOLUME__
  /* Copy volume stack and enter/exit volume. */
  integrator_state_copy_volume_stack_to_shadow(kg, shadow_state, state);
#endif

  /* Write shadow ray and associated state to global memory. */
  integrator_state_write_shadow_ray(shadow_state, ray);
  integrator_state_write_shadow_ray_self(shadow_state, ray);

  /* Copy state from main path to shadow path. */
  const Spectrum unlit_throughput = INTEGRATOR_STATE(state, path, throughput);
  const Spectrum throughput = unlit_throughput * bsdf_spectrum;

  if (!(kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_TREE)) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, bsdf_eval_average) = average(bsdf_spectrum);
  }

  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, render_pixel_index) = INTEGRATOR_STATE(
      state, path, render_pixel_index);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, rng_offset) = INTEGRATOR_STATE(
      state, path, rng_offset);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, rng_pixel) = INTEGRATOR_STATE(
      state, path, rng_pixel);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, sample) = INTEGRATOR_STATE(
      state, path, sample);

  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, transparent_bounce) = INTEGRATOR_STATE(
      state, path, transparent_bounce);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, volume_bounds_bounce) = INTEGRATOR_STATE(
      state, path, volume_bounds_bounce);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, glossy_bounce) = INTEGRATOR_STATE(
      state, path, glossy_bounce);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, throughput) = throughput;

  if ((kernel_data.kernel_features & KERNEL_FEATURE_NODE_PORTAL)) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, portal_bounce) = INTEGRATOR_STATE(
        state, path, portal_bounce);
  }

#ifdef __MNEE__
  if (mnee_vertex_count > 0) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, transmission_bounce) =
        INTEGRATOR_STATE(state, path, transmission_bounce) + mnee_vertex_count - 1;
    INTEGRATOR_STATE_WRITE(shadow_state,
                           shadow_path,
                           diffuse_bounce) = INTEGRATOR_STATE(state, path, diffuse_bounce) + 1;
    INTEGRATOR_STATE_WRITE(shadow_state,
                           shadow_path,
                           bounce) = INTEGRATOR_STATE(state, path, bounce) + mnee_vertex_count;
  }
  else
#endif
  {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, transmission_bounce) = INTEGRATOR_STATE(
        state, path, transmission_bounce);
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, diffuse_bounce) = INTEGRATOR_STATE(
        state, path, diffuse_bounce);
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, bounce) = INTEGRATOR_STATE(
        state, path, bounce);
  }

  /* Write Light-group, +1 as light-group is int but we need to encode into a uint8_t. */
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, lightgroup) = light_group + 1;

  if (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, deep_slot) = INTEGRATOR_STATE(
        state, path, deep_slot);
  }

#if defined(__PATH_GUIDING__)
  if ((kernel_data.kernel_features & KERNEL_FEATURE_PATH_GUIDING)) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, unlit_throughput) = unlit_throughput;
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, path_segment) = INTEGRATOR_STATE(
        state, guiding, path_segment);
    INTEGRATOR_STATE(shadow_state, shadow_path, guiding_light_linking_mis_weight) = 0.0f;
  }
#endif

  return shadow_state;
}

/* Random numbers of light candidate `i`: the light tree dimension (z) is split into one stratum
 * per candidate and the position on the light (x, y) is shifted by a fixed irrational step per
 * candidate (R2 sequence). Candidates in index order are then in light tree order, and the
 * candidates of all samples of a pixel stay stratified. */
ccl_device_inline float3 light_candidate_rand(const float4 rand,
                                              const int i,
                                              const int num_candidates)
{
  return make_float3(fractf(rand.x + i * 0.7548776662f),
                     fractf(rand.y + i * 0.5698402910f),
                     min((i + rand.z) / num_candidates, 0.99999994f));
}

/* Resampled importance sampling of the light at a camera hit: draw several light tree
 * candidates and pick one in proportion to its unshadowed contribution. Writes the pick to `ls`
 * (its pdf stays the light tree pdf, which multiple importance sampling needs) and the inverse
 * of the resampled pdf to `r_inv_pdf`, which replaces 1 / ls.pdf in the estimate. With the light
 * candidates cache, targets are scaled by what the pixel learned (film/light_cache.h), and
 * `r_target` is the pick's target without that scale. */
ccl_device_inline bool integrate_surface_light_candidates(KernelGlobals kg,
                                                          IntegratorState state,
                                                          ccl_private ShaderData *sd,
                                                          const ccl_private RNGState *rng_state,
                                                          const uint bounce,
                                                          const uint32_t path_flag,
                                                          ccl_global uint *light_cache,
                                                          ccl_private LightSample *ls,
                                                          ccl_private float &r_inv_pdf,
                                                          ccl_private float &r_target)
{
  const int num_candidates = kernel_data.integrator.light_candidates;
  const ccl_global uint *neighbor =
      (light_cache && kernel_data.integrator.pad_volume_light_candidates1) ?
          light_cache_neighbor(kg, state, sd, light_cache) :
          nullptr;
  const int slots = light_cache_slots(kg);
  /* The fourth light dimension picks the candidate. It is stratified together with the other
   * three, unlike a separate dimension. */
  const float4 rand4 = path_rng_4D(
      kg, rng_state->rng_pixel, rng_state->sample, rng_state->rng_offset + PRNG_LIGHT);
  /* The scene clamps the number of candidates to 32. */
  float weights[32];
  float weight_sum = 0.0f;

  for (int i = 0; i < num_candidates; i++) {
    weights[i] = 0.0f;
    LightSample candidate ccl_optional_struct_init;
    if (!light_sample_from_position(kg,
                                    light_candidate_rand(rand4, i, num_candidates),
                                    sd->time,
                                    sd->P,
                                    sd->N,
                                    light_link_receiver_nee(kg, sd),
                                    sd->runtime_flag,
                                    bounce,
                                    path_flag,
                                    &candidate) ||
        !(candidate.pdf > 0.0f))
    {
      continue;
    }
    if (candidate.prim != PRIM_NONE && candidate.prim == sd->prim &&
        candidate.object == sd->object)
    {
      const bool is_transmission = dot(candidate.D, sd->N) < 0.0f;
      if (dot(candidate.D, is_transmission ? -sd->Ng : sd->Ng) > 0.0f) {
        continue;
      }
    }

    /* Target: unshadowed contribution, sum of absolute channels so that negative lights work. */
    BsdfEval bsdf_eval ccl_optional_struct_init;
    float avg_roughness_squared = 0.0f;
    const float bsdf_pdf = surface_shader_bsdf_eval(
        kg, state, sd, candidate.D, &bsdf_eval, candidate.shader, avg_roughness_squared);
    /* The light's diffuse and glossy multipliers, as in the estimate. */
    if ((kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_MULTIPLIERS) &&
        candidate.type != LIGHT_TRIANGLE)
    {
      const ccl_global KernelLight *klight = &kernel_data_fetch(lights, candidate.prim);
      if (klight->diffuse_fac != 1.0f || klight->glossy_fac != 1.0f) {
        bsdf_eval_mul_diffuse_glossy(&bsdf_eval, klight->diffuse_fac, klight->glossy_fac);
      }
    }
    const Spectrum emission = rgb_to_spectrum(light_candidate_emission(kg, &candidate, true));
    float target = reduce_add(fabs(bsdf_eval_sum(&bsdf_eval) * emission)) *
                   fabsf(candidate.eval_fac);
    if (kernel_data.integrator.use_mesh_candidate_target && candidate.type == LIGHT_TRIANGLE &&
        !(kernel_data_fetch(shaders, candidate.shader & SHADER_MASK).flags &
          SD_HAS_CONSTANT_EMISSION))
    {
      /* Keep the shader chromaticity but use the triangle's estimated brightness. The tree
       * stores energy in the mesh's reference space, before instance transforms and motion.
       * Without a triangle estimate the energy is area times the shader average. */
      const ccl_global KernelLightTreeEmitter *emitter = &kernel_data_fetch(
          light_tree_emitters, candidate.emitter_id);
      float3 vertices[3];
      triangle_vertices(kg, emitter->object_id, emitter->triangle.id, vertices);
      const float area = triangle_area(vertices[0], vertices[1], vertices[2]);
      const float base = area * average(fabs(emission));
      if (base > 0.0f) {
        const float scaled = target * (emitter->energy / base);
        if (scaled > 0.0f && isfinite_safe(scaled)) {
          target = scaled;
        }
      }
    }
    /* The estimate carries the NEE MIS weight, so the target does too: lights that BSDF sampling
     * covers better are worth less here. Not with forward sampling only, where the weight is 0
     * for lights that a shadow color still makes visible. */
    if (kernel_data.integrator.direct_light_sampling_type != DIRECT_LIGHT_SAMPLING_FORWARD) {
      target *= light_sample_mis_weight_nee(kg, num_candidates * candidate.pdf, bsdf_pdf);
    }
    const float cache_scale = (light_cache) ?
                                  light_cache_target_scale(
                                      light_cache, neighbor, slots, light_cache_key(&candidate)) :
                                  1.0f;
    const float weight = target * cache_scale / candidate.pdf;
    if (!(weight > 0.0f) || !isfinite_safe(weight)) {
      continue;
    }

    weights[i] = weight;
    weight_sum += weight;
  }

  if (!(weight_sum > 0.0f)) {
    return false;
  }

  /* Pick by the inverse of the cumulative weights in candidate order, so that the stratification
   * of the pick dimension carries over to the picked lights. */
  float threshold = rand4.w * weight_sum;
  int pick = 0;
  for (int i = 0; i < num_candidates; i++) {
    if (weights[i] > 0.0f) {
      pick = i;
      if (threshold < weights[i]) {
        break;
      }
      threshold -= weights[i];
    }
  }

  /* Sample the picked candidate again, which is cheaper than keeping every candidate. */
  if (!light_sample_from_position(kg,
                                  light_candidate_rand(rand4, pick, num_candidates),
                                  sd->time,
                                  sd->P,
                                  sd->N,
                                  light_link_receiver_nee(kg, sd),
                                  sd->runtime_flag,
                                  bounce,
                                  path_flag,
                                  ls))
  {
    return false;
  }
  /* The target of the pick is its weight times its pdf. */
  r_inv_pdf = weight_sum / (num_candidates * weights[pick] * ls->pdf);
  /* The cache scale of the picked light, to give its target without the scale. */
  const float picked_scale = light_cache ?
                                 light_cache_target_scale(light_cache, neighbor, slots, light_cache_key(ls)) :
                                 1.0f;
  r_target = weights[pick] * ls->pdf / picked_scale;
  return true;
}

ccl_device_inline bool integrate_surface_use_light_candidates(KernelGlobals kg,
                                                              const ccl_private ShaderData *sd,
                                                              const uint bounce,
                                                              const uint32_t path_flag,
                                                              const bool subsurface_exit)
{
  return kernel_data.integrator.light_candidates > 1 && kernel_data.integrator.use_light_tree &&
         bounce == 0 && !subsurface_exit && !(path_flag & PATH_RAY_SHADOW_CATCHER_PASS) &&
         !(sd->object_flag & SD_OBJECT_SHADOW_CATCHER);
}

/* Whether next event estimation at this hit resamples light candidates. */
ccl_device_inline bool integrate_surface_nee_uses_light_candidates(KernelGlobals kg,
                                                                   ConstIntegratorState state,
                                                                   const ccl_private ShaderData *sd,
                                                                   const bool subsurface_exit)
{
  if (!(kernel_data.integrator.use_direct_light && (sd->runtime_flag & SR_BSDF_HAS_EVAL))) {
    return false;
  }
#ifdef __MNEE__
  if ((kernel_data.kernel_features & KERNEL_FEATURE_MNEE) &&
      (INTEGRATOR_STATE(state, path, mnee) & PATH_MNEE_SAMPLED))
  {
    return false;
  }
#endif
  return integrate_surface_use_light_candidates(kg,
                                                sd,
                                                INTEGRATOR_STATE(state, path, bounce),
                                                INTEGRATOR_STATE(state, path, flag),
                                                subsurface_exit);
}

/* Path tracing: sample point on light and evaluate light shader, then
 * queue shadow ray to be traced. */
template<uint64_t node_feature_mask>
#if defined(__KERNEL_HIP__)
/* Inlining the function makes gfx1102 crash rendering principled_bsdf_bevel_emission_137420.blend
 * using SDK 7.2.1. */
ccl_device_noinline
#elif defined(__KERNEL_GPU__)
ccl_device_forceinline
#else
/* MSVC has very long compilation time (x20) if we force inline this function */
ccl_device
#endif
    ShaderEvalResult integrate_surface_direct_light(KernelGlobals kg,
                                                    IntegratorState state,
                                                    ccl_private ShaderData *sd,
                                                    const ccl_private RNGState *rng_state,
                                                    const bool subsurface_exit,
                                                    ccl_global float *ccl_restrict render_buffer)
{
  /* Test if there is a light or BSDF that needs direct light. */
  if (!(kernel_data.integrator.use_direct_light && (sd->runtime_flag & SR_BSDF_HAS_EVAL))) {
    return SHADER_EVAL_EMPTY;
  }

  LightSample ls ccl_optional_struct_init;
  int mnee_vertex_count = 0;  // NOLINT
  float inv_pdf = 0.0f;
  /* Target of a light candidate without the cache scale, for the light candidates cache. */
  float candidate_target = 0.0f;

#ifdef __MNEE__
  if ((kernel_data.kernel_features & KERNEL_FEATURE_MNEE) &&
      (INTEGRATOR_STATE(state, path, mnee) & PATH_MNEE_SAMPLED))
  {
    /* MNEE already sampled a light and caustics casters. */
    integrator_state_read_mnee(state, &ls, &mnee_vertex_count);
  }
  else
#endif
  {
    /* Sample position on a light. */
    const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);
    const uint bounce = INTEGRATOR_STATE(state, path, bounce);
    const float3 rand_light = path_state_rng_3D(kg, rng_state, PRNG_LIGHT);

    if (integrate_surface_use_light_candidates(kg, sd, bounce, path_flag, subsurface_exit)) {
      ccl_global uint *light_cache =
          (kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_CACHE) ?
              light_cache_pixel(kg, state, render_buffer) :
              nullptr;
      if (!integrate_surface_light_candidates(kg,
                                              state,
                                              sd,
                                              rng_state,
                                              bounce,
                                              path_flag,
                                              light_cache,
                                              &ls,
                                              inv_pdf,
                                              candidate_target))
      {
        return SHADER_EVAL_EMPTY;
      }
    }
    else if (!light_sample_from_position(kg,
                                         rand_light,
                                         sd->time,
                                         sd->P,
                                         sd->N,
                                         light_link_receiver_nee(kg, sd),
                                         sd->runtime_flag,
                                         bounce,
                                         path_flag,
                                         &ls))
    {
      return SHADER_EVAL_EMPTY;
    }
  }

  kernel_assert(ls.pdf != 0.0f);

  const bool is_transmission = dot(ls.D, sd->N) < 0.0f;

  if (ls.prim != PRIM_NONE && ls.prim == sd->prim && ls.object == sd->object) {
    /* Skip self intersection if light direction lies in the same hemisphere as the geometric
     * normal. */
    if (dot(ls.D, is_transmission ? -sd->Ng : sd->Ng) > 0.0f) {
      return SHADER_EVAL_EMPTY;
    }
  }

#ifdef __MNEE__
  /* Suppress transmission NEE only along the same receiver chain as forward light hits.
   * MNEE cannot deliver light through an intervening internal reflection. */
  if (kernel_data.kernel_features & KERNEL_FEATURE_MNEE) {
    if (mnee_vertex_count == 0 && is_transmission &&
        (INTEGRATOR_STATE(state, path, mnee) & PATH_MNEE_RECEIVER_ANCESTOR) &&
        (sd->object_flag & SD_OBJECT_CAUSTICS_CASTER) && ls.type != LIGHT_TRIANGLE &&
        kernel_data_fetch(lights, ls.prim).use_caustics)
    {
      return SHADER_EVAL_EMPTY;
    }
  }
#endif

  /* Evaluate constant part of light shader, rest will optionally be done in another kernel. */
  Spectrum light_shader_eval ccl_optional_struct_init;
  const bool is_constant_light_shader = light_sample_shader_eval_nee_constant(
      kg, ls.shader, ls.prim, ls.type != LIGHT_TRIANGLE, light_shader_eval);

  /* Evaluate BSDF. */
  BsdfEval bsdf_eval ccl_optional_struct_init;
  float avg_roughness_squared = 0.0f;
  const float bsdf_pdf = surface_shader_bsdf_eval(
      kg, state, sd, ls.D, &bsdf_eval, ls.shader, avg_roughness_squared);

  /* The light's diffuse and glossy multipliers. Not on an MNEE caustic: its last event before the
   * light is a refraction through the caster, which is unscaled like the forward path's. */
  if ((kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_MULTIPLIERS) && mnee_vertex_count == 0 &&
      ls.type != LIGHT_TRIANGLE)
  {
    const ccl_global KernelLight *klight = &kernel_data_fetch(lights, ls.prim);
    if (klight->diffuse_fac != 1.0f || klight->glossy_fac != 1.0f) {
      bsdf_eval_mul_diffuse_glossy(&bsdf_eval, klight->diffuse_fac, klight->glossy_fac);
    }
  }

  Ray ray ccl_optional_struct_init;
  /* MNEE has no shadow color: the caustic path is not a shadow of the light. */
  float mis_weight = 0.0f;

#ifdef __MNEE__
  if (mnee_vertex_count > 0) {
    light_shader_eval *= integrator_state_read_mnee_throughput(state);
    bsdf_eval_mul(&bsdf_eval, light_shader_eval);

    if (bsdf_eval_is_zero(&bsdf_eval)) {
      return SHADER_EVAL_EMPTY;
    }

    integrator_state_read_mnee_ray(state, &ls, &ray);
  }
  else
#endif /* __MNEE__ */
  {
    /* M light candidates count as M light samples in the MIS weights, on both sides (the forward
     * side divides the BSDF pdf by M instead, which gives the same power heuristic). */
    mis_weight = light_sample_mis_weight_nee(
        kg, (inv_pdf != 0.0f) ? kernel_data.integrator.light_candidates * ls.pdf : ls.pdf, bsdf_pdf);
    bsdf_eval_mul(&bsdf_eval,
                  (inv_pdf != 0.0f) ? light_shader_eval * ls.eval_fac * inv_pdf * mis_weight :
                                      light_shader_eval * ls.eval_fac / ls.pdf * mis_weight);

    /* Path termination for constant light shader. */
    if (is_constant_light_shader && !(kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_TREE)) {
      const float terminate = path_state_rng_light_termination(kg, rng_state);
      if (light_sample_terminate(kg, &bsdf_eval, terminate)) {
        return SHADER_EVAL_EMPTY;
      }
    }
    /* For non-constant light shader, probabilistic termination happens in
     * SHADE_LIGHT_NEE when the full contribution is known. */
    else if (bsdf_eval_is_zero(&bsdf_eval)) {
      return SHADER_EVAL_EMPTY;
    }

    /* Create shadow ray. */
    light_sample_to_surface_shadow_ray(kg, sd, &ls, &ray);

#ifdef __RAY_DIFFERENTIALS__
    /* Widen ray differences, with same logic as forward sampling to ensure
     * both MIS strategies converge to the same result. */
    ray.dD = bsdf_widen_dD(kg, INTEGRATOR_STATE(state, ray, dD), avg_roughness_squared);
#endif
  }

  if (ray.self.object != OBJECT_NONE) {
    ray.P = integrate_surface_ray_offset(kg, sd, ray.P, ray.D);
  }

  /* Branch off shadow kernel. */
  IntegratorShadowState shadow_state = integrate_direct_light_shadow_init_common(
      kg,
      state,
      &ray,
      bsdf_eval_sum(&bsdf_eval),
      ls.group,
      mnee_vertex_count,
      is_constant_light_shader);
  if (kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_LINKING) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, light_link_receiver) = sd->object;
  }
  if ((kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_CACHE) && candidate_target > 0.0f) {
    /* The final throughput divided by this is the delivered fraction of the target: texture,
     * shadow, MIS weight and light multipliers included. */
    const float scale = average(INTEGRATOR_STATE(state, path, throughput)) * inv_pdf *
                        candidate_target;
    if (scale > 0.0f) {
      INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, light_cache_key) = light_cache_key(&ls);
      INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, light_cache_norm) = 1.0f / scale;
    }
  }
  light_sample_shadow_color_init(kg, shadow_state, ls.object, mis_weight);
  light_sample_shadow_distance_init(kg, shadow_state, &ls, mis_weight);
  lpe_unoccluded_init(kg, shadow_state, lpe_light_kind(kg, ls.type, ls.object), mis_weight);

  if (is_transmission) {
#ifdef __VOLUME__
    volume_stack_enter_exit<true>(kg, shadow_state, sd);
    if (kernel_data.kernel_features & KERNEL_FEATURE_DIELECTRIC_PRIORITY) {
      dielectric_stack_update_volumes<true>(kg, state, shadow_state, sd);
    }
#endif
  }

  uint32_t shadow_flag = INTEGRATOR_STATE(state, path, flag);

  if (kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_PASSES) {
    PackedSpectrum pass_diffuse_weight;
    PackedSpectrum pass_glossy_weight;

    if (shadow_flag & PATH_RAY_ANY_PASS) {
      /* Indirect bounce, use weights from earlier surface or volume bounce. */
      pass_diffuse_weight = INTEGRATOR_STATE(state, path, pass_diffuse_weight);
      pass_glossy_weight = INTEGRATOR_STATE(state, path, pass_glossy_weight);
    }
    else {
      /* Direct light, use BSDFs at this bounce. */
      shadow_flag |= PATH_RAY_SURFACE_PASS;
      pass_diffuse_weight = PackedSpectrum(bsdf_eval_pass_diffuse_weight(&bsdf_eval));
      pass_glossy_weight = PackedSpectrum(bsdf_eval_pass_glossy_weight(&bsdf_eval));
    }

    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, pass_diffuse_weight) = pass_diffuse_weight;
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, pass_glossy_weight) = pass_glossy_weight;
  }

  if (kernel_data.kernel_features & KERNEL_FEATURE_LPE) {
    /* The exit of subsurface scattering is one diffuse transmission with its entry. */
    lpe_surface_nee(kg,
                    state,
                    shadow_state,
                    &bsdf_eval,
                    is_transmission || subsurface_exit,
                    subsurface_exit,
                    object_lightgroup(kg, sd->object),
                    mnee_vertex_count,
                    lpe_light_kind(kg, ls.type, ls.object),
                    ls.group,
                    path_state_rng_1D(kg, rng_state, PRNG_SURFACE_LPE_NEE));
  }

  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, visibility) = INTEGRATOR_STATE(
      state, path, visibility);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, flag) = shadow_flag;

  return SHADER_EVAL_OK;
}

#ifdef __MNEE__
/* Record only a diffuse receiver and two singular refractions on one smooth dielectric.
 * Rough paths also have transmission NEE and a random normal at each vertex, so the
 * deterministic forward support test below does not apply to them. */
ccl_device_inline void integrate_surface_mnee_record(IntegratorState state,
                                                    const ccl_private ShaderData *sd,
                                                    const uint8_t previous,
                                                    const int label,
                                                    const float2 roughness,
                                                    const float eta)
{
  const uint8_t next = INTEGRATOR_STATE(state, path, mnee);
  if ((label & LABEL_TRANSPARENT) || !(next & PATH_MNEE_RECEIVER_ANCESTOR)) {
    return;
  }
  if (!(next & PATH_MNEE_CULL_LIGHT_CONNECTION)) {
    if (label & LABEL_DIFFUSE) {
      INTEGRATOR_STATE_WRITE(state, path, mnee_receiver_P) = sd->P;
      INTEGRATOR_STATE_WRITE(state, path, mnee_receiver_Ng) = packed_normal(sd->Ng).value;
      INTEGRATOR_STATE_WRITE(state, path, mnee_receiver_object) = sd->object;
      INTEGRATOR_STATE_WRITE(state, path, mnee_receiver_prim) = sd->prim;
      INTEGRATOR_STATE_WRITE(state, path, mnee) |= PATH_MNEE_REPLAY_RECEIVER;
    }
    return;
  }
  if (!(label & LABEL_SINGULAR) || roughness.x != 0.0f || roughness.y != 0.0f ||
      !(sd->type & PRIMITIVE_TRIANGLE) || !(sd->shader & SHADER_SMOOTH_NORMAL) ||
      (sd->shader_flag & SD_HAS_BUMP) || (sd->runtime_flag & SR_BSDF_HAS_DISPERSION))
  {
    return;
  }
  const bool exiting = sd->runtime_flag & SR_BACKFACING;
  if ((previous & PATH_MNEE_REPLAY_RECEIVER) && !exiting) {
    INTEGRATOR_STATE_WRITE(state, path, mnee_entry_P) = sd->P;
    INTEGRATOR_STATE_WRITE(state, path, mnee_caster_object) = sd->object;
    INTEGRATOR_STATE_WRITE(state, path, mnee_caster_shader) = sd->shader;
    INTEGRATOR_STATE_WRITE(state, path, mnee_caster_ior) = eta;
    INTEGRATOR_STATE_WRITE(state, path, mnee) |= PATH_MNEE_REPLAY_ENTRY;
  }
  else if ((previous & PATH_MNEE_REPLAY_ENTRY) && exiting &&
           sd->object == INTEGRATOR_STATE(state, path, mnee_caster_object) &&
           sd->shader == INTEGRATOR_STATE(state, path, mnee_caster_shader) &&
           fabsf(eta * INTEGRATOR_STATE(state, path, mnee_caster_ior) - 1.0f) <= 1e-6f)
  {
    INTEGRATOR_STATE_WRITE(state, path, mnee) |= PATH_MNEE_REPLAY_EXIT;
  }
}
#endif

/* Path tracing: bounce off or through surface with new direction. */
ccl_device_forceinline int integrate_surface_bsdf_bssrdf_bounce(
    KernelGlobals kg,
    IntegratorState state,
    ccl_private ShaderData *sd,
    const ccl_private RNGState *rng_state,
    const bool subsurface_exit)
{
  /* Sample BSDF or BSSRDF. */
  if (!(sd->runtime_flag & (SR_BSDF | SR_BSSRDF))) {
    return LABEL_NONE;
  }

  float3 rand_bsdf = path_state_rng_3D(kg, rng_state, PRNG_SURFACE_BSDF);
  const ccl_private ShaderClosure *sc = surface_shader_bsdf_bssrdf_pick(sd, &rand_bsdf);

#ifdef __SUBSURFACE__
  /* BSSRDF closure, we schedule subsurface intersection kernel. */
  if (CLOSURE_IS_BSSRDF(sc->type)) {
    return subsurface_bounce(kg, state, sd, sc);
  }
#endif
  if (CLOSURE_IS_RAY_PORTAL(sc->type)) {
    return integrate_surface_ray_portal(kg, state, sd, sc);
  }

  /* BSDF closure, sample direction. */
  float bsdf_pdf = 0.0f;
  float unguided_bsdf_pdf = 0.0f;
  BsdfEval bsdf_eval ccl_optional_struct_init;
  float3 bsdf_wo ccl_optional_struct_init;
  int label;

  float2 bsdf_sampled_roughness = make_float2(1.0f, 1.0f);
  float bsdf_eta = 1.0f;
  float mis_pdf = 1.0f;

  float bsdf_avg_roughness_squared = 0.0f;

#if defined(__PATH_GUIDING__) && PATH_GUIDING_LEVEL >= 4
  if (kernel_data.integrator.use_surface_guiding &&
      (kernel_data.kernel_features & KERNEL_FEATURE_PATH_GUIDING))
  {
    label = surface_shader_bsdf_guided_sample_closure(kg,
                                                      state,
                                                      sd,
                                                      sc,
                                                      rand_bsdf,
                                                      &bsdf_eval,
                                                      &bsdf_wo,
                                                      &bsdf_pdf,
                                                      &mis_pdf,
                                                      &unguided_bsdf_pdf,
                                                      &bsdf_sampled_roughness,
                                                      &bsdf_eta,
                                                      rng_state,
                                                      bsdf_avg_roughness_squared);

    if (bsdf_pdf == 0.0f || bsdf_eval_is_zero(&bsdf_eval)) {
      return LABEL_NONE;
    }

    INTEGRATOR_STATE_WRITE(state, path, unguided_throughput) *= bsdf_pdf / unguided_bsdf_pdf;
  }
  else
#endif
  {
    label = surface_shader_bsdf_sample_closure(kg,
                                               sd,
                                               sc,
                                               rand_bsdf,
                                               &bsdf_eval,
                                               &bsdf_wo,
                                               &bsdf_pdf,
                                               &bsdf_sampled_roughness,
                                               &bsdf_eta,
                                               bsdf_avg_roughness_squared);

    if (bsdf_pdf == 0.0f || bsdf_eval_is_zero(&bsdf_eval)) {
      return LABEL_NONE;
    }
    mis_pdf = bsdf_pdf;
    unguided_bsdf_pdf = bsdf_pdf;
  }

  if (label & LABEL_TRANSPARENT) {
    /* Only need to modify start distance for transparent. */
    INTEGRATOR_STATE_WRITE(state, ray, tmin) = intersection_t_offset(sd->ray_length);
  }
  else {
    /* Setup ray with changed origin and direction. */
    const float3 D = normalize(bsdf_wo);
    INTEGRATOR_STATE_WRITE(state, ray, P) = integrate_surface_ray_offset(kg, sd, sd->P, D);
    INTEGRATOR_STATE_WRITE(state, ray, D) = D;
    INTEGRATOR_STATE_WRITE(state, ray, tmin) = 0.0f;
    INTEGRATOR_STATE_WRITE(state, ray, tmax) = FLT_MAX;
#ifdef __RAY_DIFFERENTIALS__
    INTEGRATOR_STATE_WRITE(state, ray, dP) = differential_make_compact(sd->dP);

    /* Widen ray differences, with same logic as NEE sampling to ensure
     * both MIS strategies converge to the same result. */
    const float dD = bsdf_widen_dD(
        kg, INTEGRATOR_STATE(state, ray, dD), bsdf_avg_roughness_squared);
    INTEGRATOR_STATE_WRITE(state, ray, dD) = dD;
#endif
  }

  /* Update throughput. */
  const Spectrum bsdf_weight = bsdf_eval_sum(&bsdf_eval) / bsdf_pdf;
  INTEGRATOR_STATE_WRITE(state, path, throughput) *= bsdf_weight;

  if (kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_PASSES) {
    if (INTEGRATOR_STATE(state, path, bounce) == 0) {
      INTEGRATOR_STATE_WRITE(state, path, pass_diffuse_weight) = bsdf_eval_pass_diffuse_weight(
          &bsdf_eval);
      INTEGRATOR_STATE_WRITE(state, path, pass_glossy_weight) = bsdf_eval_pass_glossy_weight(
          &bsdf_eval);
    }
  }

  /* The diffuse and glossy split of the full (MIS) evaluation in the throughput, so a light hit
   * next scales by the same lobe weights as NEE. Transparent bounces keep the previous split. */
  if ((kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_MULTIPLIERS) &&
      !(label & LABEL_TRANSPARENT))
  {
    INTEGRATOR_STATE_WRITE(state, path, light_mult_diffuse_weight) = bsdf_eval_pass_diffuse_weight(
        &bsdf_eval);
    INTEGRATOR_STATE_WRITE(state, path, light_mult_glossy_weight) = bsdf_eval_pass_glossy_weight(
        &bsdf_eval);
  }

  /* Light path expression event. Transparent bounces are no event. */
  if ((kernel_data.kernel_features & KERNEL_FEATURE_LPE) && !(label & LABEL_TRANSPARENT)) {
    lpe_surface_bounce(kg,
                       state,
                       &bsdf_eval,
                       subsurface_exit || dot(bsdf_wo, sd->N) < 0.0f,
                       subsurface_exit,
                       object_lightgroup(kg, sd->object),
                       path_state_rng_1D(kg, rng_state, PRNG_SURFACE_LPE));
  }

  /* Update path state */
  if (!(label & LABEL_TRANSPARENT)) {
    const float min_ray_pdf = INTEGRATOR_STATE(state, path, min_ray_pdf);
    INTEGRATOR_STATE_WRITE(state, path, mis_ray_pdf) =
        integrate_surface_nee_uses_light_candidates(kg, state, sd, subsurface_exit) ?
            mis_pdf / kernel_data.integrator.light_candidates :
            mis_pdf;
    INTEGRATOR_STATE_WRITE(state, path, mis_origin_n) = sd->N;
    INTEGRATOR_STATE_WRITE(state, path, min_ray_pdf) = fminf(unguided_bsdf_pdf, min_ray_pdf);

#ifdef __LIGHT_LINKING__
    if (kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_LINKING) {
      INTEGRATOR_STATE_WRITE(state, path, mis_ray_object) = sd->object;
    }
#endif
  }

#ifdef __MNEE__
  const uint8_t previous_mnee = INTEGRATOR_STATE(state, path, mnee);
#endif
  path_state_next(kg,
                  state,
                  label,
                  sd->runtime_flag,
                  CLOSURE_IS_REFRACTION(sc->type) || CLOSURE_IS_GLASS(sc->type),
                  sd->object_flag);
#ifdef __MNEE__
  if (kernel_data.kernel_features & KERNEL_FEATURE_MNEE) {
    integrate_surface_mnee_record(state, sd, previous_mnee, label, bsdf_sampled_roughness, bsdf_eta);
  }
#endif

  guiding_record_surface_bounce(kg,
                                state,
                                bsdf_weight,
                                bsdf_pdf,
                                sd->N,
                                normalize(bsdf_wo),
                                bsdf_sampled_roughness,
                                bsdf_eta);

  return label;
}

#ifdef __VOLUME__
ccl_device_forceinline int integrate_surface_volume_only_bounce(IntegratorState state,
                                                                ccl_private ShaderData *sd)
{
  if (!path_state_volume_next(state)) {
    return LABEL_NONE;
  }

  /* Only modify start distance. */
  INTEGRATOR_STATE_WRITE(state, ray, tmin) = intersection_t_offset(sd->ray_length);

  return LABEL_TRANSMIT | LABEL_TRANSPARENT;
}
#endif

ccl_device_forceinline bool integrate_surface_terminate(IntegratorState state,
                                                        const uint32_t path_flag)
{
  const float continuation_probability = (path_flag & PATH_RAY_TERMINATE_ON_NEXT_SURFACE) ?
                                             0.0f :
                                             float(INTEGRATOR_STATE(
                                                 state, path, continuation_probability));
  if (continuation_probability == 0.0f) {
    return true;
  }
  if (continuation_probability != 1.0f) {
    INTEGRATOR_STATE_WRITE(state, path, throughput) /= continuation_probability;
  }

  return false;
}

#if defined(__AO__)
ccl_device_forceinline void integrate_surface_ao(KernelGlobals kg,
                                                 IntegratorState state,
                                                 const ccl_private ShaderData *ccl_restrict sd,
                                                 const ccl_private RNGState *ccl_restrict
                                                     rng_state)
{
  const PathRayVisibility path_visibility = INTEGRATOR_STATE(state, path, visibility);
  const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);

  if (!(kernel_data.kernel_features & KERNEL_FEATURE_AO_ADDITIVE) &&
      !(path_visibility & PATH_RAY_VISIBILITY_CAMERA))
  {
    return;
  }

  /* Skip AO for paths that were split off for shadow catchers to avoid double-counting. */
  if (path_flag & PATH_RAY_SHADOW_CATCHER_PASS) {
    return;
  }

  const float2 rand_bsdf = path_state_rng_2D(kg, rng_state, PRNG_SURFACE_BSDF);

  float3 ao_N;
  const Spectrum ao_weight = surface_shader_ao(
      kg, sd, kernel_data.integrator.ao_additive_factor, &ao_N);

  float3 ao_D;
  float ao_pdf;
  sample_cos_hemisphere(ao_N, rand_bsdf, &ao_D, &ao_pdf);

  bool skip_self = true;

  Ray ray ccl_optional_struct_init;
  ray.P = shadow_ray_offset(kg, sd, ao_D, &skip_self);
  ray.D = ao_D;
  if (skip_self) {
    ray.P = integrate_surface_ray_offset(kg, sd, ray.P, ray.D);
  }
  ray.tmin = 0.0f;
  ray.tmax = kernel_data.integrator.ao_bounces_distance;
  ray.time = sd->time;
  ray.self.object = (skip_self) ? sd->object : OBJECT_NONE;
  ray.self.prim = (skip_self) ? sd->prim : PRIM_NONE;
  ray.self.light_object = OBJECT_NONE;
  ray.self.light_prim = PRIM_NONE;
  ray.dP = differential_zero_compact();
  ray.dD = differential_zero_compact();

  /* Branch off shadow kernel. */
  IntegratorShadowState shadow_state = integrator_shadow_path_init(
      kg, state, DEVICE_KERNEL_INTEGRATOR_INTERSECT_SHADOW, true);

#  ifdef __VOLUME__
  /* Copy volume stack and enter/exit volume. */
  integrator_state_copy_volume_stack_to_shadow(kg, shadow_state, state);
#  endif

  /* Write shadow ray and associated state to global memory. */
  integrator_state_write_shadow_ray(shadow_state, &ray);
  integrator_state_write_shadow_ray_self(shadow_state, &ray);

  /* Copy state from main path to shadow path. */
  const uint16_t bounce = INTEGRATOR_STATE(state, path, bounce);
  const uint16_t transparent_bounce = INTEGRATOR_STATE(state, path, transparent_bounce);
  const uint32_t shadow_flag = INTEGRATOR_STATE(state, path, flag) | PATH_RAY_SHADOW_FOR_AO;
  const Spectrum throughput = INTEGRATOR_STATE(state, path, throughput) * surface_shader_alpha(sd);

  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, render_pixel_index) = INTEGRATOR_STATE(
      state, path, render_pixel_index);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, rng_offset) = INTEGRATOR_STATE(
      state, path, rng_offset);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, rng_pixel) = INTEGRATOR_STATE(
      state, path, rng_pixel);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, sample) = INTEGRATOR_STATE(
      state, path, sample);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, visibility) = INTEGRATOR_STATE(
      state, path, visibility);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, flag) = shadow_flag;
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, bounce) = bounce;
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, transparent_bounce) = transparent_bounce;
  if (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, deep_slot) = INTEGRATOR_STATE(
        state, path, deep_slot);
  }
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, volume_bounds_bounce) = INTEGRATOR_STATE(
      state, path, volume_bounds_bounce);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, throughput) = throughput;

  if (kernel_data.kernel_features & KERNEL_FEATURE_AO_ADDITIVE) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, unshadowed_throughput) = ao_weight;
  }
}
#endif /* defined(__AO__) */

template<uint64_t node_feature_mask>
ccl_device int integrate_surface(KernelGlobals kg,
                                 IntegratorState state,
                                 ccl_global float *ccl_restrict render_buffer)

{
  PROFILING_INIT_FOR_SHADER(kg, PROFILING_SHADE_SURFACE_SETUP);

  /* Setup shader data. */
  ShaderData sd;
  integrate_surface_shader_setup(kg, state, &sd);
  dielectric_stack_setup_surface(kg, state, &sd);
  PROFILING_SHADER(sd.object, sd.shader);

  int continue_path_label = 0;

  const PathRayVisibility path_visibility = INTEGRATOR_STATE(state, path, visibility);
  const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);

  /* Skip most work for volume bounding surface. */
#ifdef __VOLUME__
  if (!(sd.shader_flag & SD_HAS_ONLY_VOLUME)) {
#endif
#ifdef __SUBSURFACE__
    /* Can skip shader evaluation for BSSRDF exit point without bump mapping. */
    if (!(path_flag & PATH_RAY_SUBSURFACE) || ((sd.shader_flag & SD_HAS_BSSRDF_BUMP)))
#endif
    {
      /* Evaluate shader. */
      PROFILING_EVENT(PROFILING_SHADE_SURFACE_EVAL);
      surface_shader_eval<node_feature_mask>(
          kg, state, &sd, render_buffer, path_visibility, path_flag);
    }

    if (sd.runtime_flag & SR_CACHE_MISS) {
      return LABEL_CACHE_MISS;
    }

    /* Not at a subsurface exit: the shader is usually not evaluated there, so the closures are
     * uninitialized, and they are replaced below anyway. */
    if ((path_flag & PATH_RAY_THIN_WALL) && !(path_flag & PATH_RAY_SUBSURFACE)) {
      surface_shader_thin_wall(&sd);
    }

#ifdef __SPECTRAL__
    if (sd.runtime_flag & SR_BSDF_HAS_DISPERSION) {
      update_path_throughput_for_dispersion(kg, state, sd.rand_wavelength);
    }
#endif

    /* After shader evaluation, in case of texture cache miss. */
    guiding_record_surface_segment(kg, state, &sd);

#ifdef __SUBSURFACE__
    if (path_flag & PATH_RAY_SUBSURFACE) {
      /* When coming from inside subsurface scattering, setup a diffuse
       * closure to perform lighting at the exit point. */
      subsurface_shader_data_setup(kg, &sd);
      INTEGRATOR_STATE_WRITE(state, path, flag) &= ~PATH_RAY_SUBSURFACE;
    }
    else
#endif
    {
      /* Filter closures. */
      surface_shader_prepare_closures(kg, state, &sd, path_visibility);

      if (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) {
        integrate_surface_deep(kg, state, &sd, render_buffer);
      }

      /* Evaluate holdout. */
      if (!integrate_surface_holdout(kg, state, &sd, render_buffer)) {
        return LABEL_NONE;
      }

      /* Write emission. */
      if (sd.runtime_flag & SR_EMISSION) {
        if (kernel_data.background.haze_table) {
          integrate_surface_haze_emission(kg, state, &sd);
        }
        integrate_surface_emission(kg, state, &sd, render_buffer);
      }

      /* Perform path termination. Most paths have already been terminated in
       * the intersect_closest kernel, this is just for emission and for dividing
       * throughput by the probability at the right moment.
       *
       * Also ensure we don't do it twice for SSS at both the entry and exit point. */
      if (integrate_surface_terminate(state, path_flag)) {
        return LABEL_NONE;
      }

      /* Write render passes, not on a Matte holdout shaded for light path expressions. */
      const uint32_t pass_path_flag = (kernel_data.kernel_features & KERNEL_FEATURE_LPE_HOLDOUT) ?
                                          INTEGRATOR_STATE(state, path, flag) :
                                          path_flag;
#ifdef __PASSES__
      PROFILING_EVENT(PROFILING_SHADE_SURFACE_PASSES);
      film_write_data_passes(kg, state, pass_path_flag, &sd, render_buffer);
      film_cryptomatte_refract_surface(kg, state, &sd, render_buffer);
#endif

#ifdef __DENOISING_FEATURES__
      film_write_denoising_features_surface(kg, state, pass_path_flag, &sd, render_buffer);
#endif

      /* Light path expression albedo events. The exit of subsurface scattering has none: the
       * entry wrote them. */
      if (kernel_data.kernel_features & KERNEL_FEATURE_LPE) {
        film_write_lpe_surface_albedo(kg, state, &sd, render_buffer);
      }

      /* After the path termination, which does not shade every surface it ends at, and the
       * passes, which show the surface without haze. */
      if (kernel_data.background.haze_table) {
        integrate_surface_haze(kg, state, &sd, render_buffer);
      }
    }

    /* Load random number state. */
    RNGState rng_state;
    path_state_rng_load(state, &rng_state);

#if defined(__PATH_GUIDING__) && PATH_GUIDING_LEVEL >= 4
    if (kernel_data.kernel_features & KERNEL_FEATURE_PATH_GUIDING) {
      surface_shader_prepare_guiding(kg, state, &sd, &rng_state);
      guiding_write_debug_passes(kg, state, &sd, render_buffer);
    }
#endif
    /* Direct light. */
    PROFILING_EVENT(PROFILING_SHADE_SURFACE_DIRECT_LIGHT);
    const bool subsurface_exit = (path_flag & PATH_RAY_SUBSURFACE) != 0;
    const ShaderEvalResult result = integrate_surface_direct_light<node_feature_mask>(
        kg, state, &sd, &rng_state, subsurface_exit, render_buffer);
    if (result == SHADER_EVAL_CACHE_MISS) {
      return LABEL_CACHE_MISS;
    }

#if defined(__AO__)
    /* Ambient occlusion pass. */
    if (kernel_data.kernel_features & KERNEL_FEATURE_AO) {
      PROFILING_EVENT(PROFILING_SHADE_SURFACE_AO);
      integrate_surface_ao(kg, state, &sd, &rng_state);
    }
#endif

    PROFILING_EVENT(PROFILING_SHADE_SURFACE_INDIRECT_LIGHT);
    continue_path_label = integrate_surface_bsdf_bssrdf_bounce(
        kg, state, &sd, &rng_state, subsurface_exit);
    film_cryptomatte_refract_bounce(kg, state, &sd, continue_path_label, render_buffer);
#ifdef __VOLUME__
  }
  else {
    const bool deep_boundary = (kernel_data.kernel_features & KERNEL_FEATURE_DEEP) &&
                               INTEGRATOR_STATE(state, path, bounce) == 0;
    const float deep_before = deep_boundary ? average(INTEGRATOR_STATE(state, path, throughput)) :
                                              0.0f;
    if (integrate_surface_terminate(state, path_flag)) {
      if (deep_boundary) {
        integrate_surface_deep_volume_boundary(kg, state, &sd, deep_before, 0.0f, render_buffer);
      }
      return LABEL_NONE;
    }
    if (deep_boundary) {
      integrate_surface_deep_volume_boundary(kg,
                                             state,
                                             &sd,
                                             deep_before,
                                             average(INTEGRATOR_STATE(state, path, throughput)),
                                             render_buffer);
    }

#  ifdef __DENOISING_FEATURES__
    film_write_denoising_features_surface_volume(kg, state, path_flag, &sd, render_buffer);
#  endif

    PROFILING_EVENT(PROFILING_SHADE_SURFACE_INDIRECT_LIGHT);
    continue_path_label = integrate_surface_volume_only_bounce(state, &sd);
  }

  if (continue_path_label & LABEL_TRANSMIT) {
    /* Enter/Exit volume. */
    volume_stack_enter_exit<false>(kg, state, &sd);
  }
#endif

  if (continue_path_label & LABEL_TRANSMIT) {
    dielectric_stack_enter_exit(kg, state, &sd, continue_path_label);
  }

  /* Deep output: what the camera sees through a transparent hit is the next layer, which the
   * throughput carried on is coverage of. */
  if ((kernel_data.kernel_features & KERNEL_FEATURE_DEEP) &&
      (continue_path_label & LABEL_TRANSPARENT) && INTEGRATOR_STATE(state, path, bounce) == 0)
  {
    /* A volume boundary gave its share already (integrate_surface_deep_volume_boundary). */
    if (!(sd.shader_flag & SD_HAS_ONLY_VOLUME)) {
      film_write_deep_continue(kg,
                               INTEGRATOR_STATE(state, path, deep_slot),
                               average(INTEGRATOR_STATE(state, path, throughput)),
                               film_pass_pixel_render_buffer(kg, state, render_buffer));
    }
    INTEGRATOR_STATE_WRITE(state, path, deep_slot) = DEEP_SLOT_NONE;
  }

  return continue_path_label;
}

template<DeviceKernel current_kernel>
ccl_device_forceinline void integrator_shade_surface_next_kernel(IntegratorState state)
{
  if (INTEGRATOR_STATE(state, path, flag) & PATH_RAY_SUBSURFACE) {
    integrator_path_next(state, current_kernel, DEVICE_KERNEL_INTEGRATOR_INTERSECT_SUBSURFACE);
  }
  else {
    kernel_assert(INTEGRATOR_STATE(state, ray, tmax) != 0.0f);
    integrator_path_next(state, current_kernel, DEVICE_KERNEL_INTEGRATOR_INTERSECT_CLOSEST);
  }
}

template<uint64_t node_feature_mask = KERNEL_FEATURE_NODE_MASK_SURFACE &
                                      ~KERNEL_FEATURE_NODE_RAYTRACE,
         DeviceKernel current_kernel = DEVICE_KERNEL_INTEGRATOR_SHADE_SURFACE>
ccl_device_forceinline void integrator_shade_surface(KernelGlobals kg,
                                                     IntegratorState state,
                                                     ccl_global float *ccl_restrict render_buffer)
{
  const int continue_path_label = integrate_surface<node_feature_mask>(kg, state, render_buffer);
  if (continue_path_label == LABEL_CACHE_MISS) {
    integrator_path_cache_miss_sorted(state, current_kernel);
    return;
  }

#ifdef __MNEE__
  /* Cleanup MNEE flag and shadow path if it was not reused for shadow trace. */
  if ((kernel_data.kernel_features & KERNEL_FEATURE_MNEE) &&
      (INTEGRATOR_STATE(state, path, mnee) & PATH_MNEE_SAMPLED))
  {
    INTEGRATOR_STATE_WRITE(state, path, mnee) &= ~PATH_MNEE_SAMPLED;

    const IntegratorShadowState shadow_state = integrator_state_get_mnee_shadow_state(state);
    if (INTEGRATOR_STATE(shadow_state, shadow_path, queued_kernel) ==
        DEVICE_KERNEL_INTEGRATOR_SHADOW_PATH_MNEE_PENDING)
    {
      integrator_shadow_path_terminate(shadow_state,
                                       DEVICE_KERNEL_INTEGRATOR_SHADOW_PATH_MNEE_PENDING);
    }
  }
#endif

  if (continue_path_label == LABEL_NONE) {
    integrator_path_terminate(kg, state, render_buffer, current_kernel);
    return;
  }
  if (continue_path_label & LABEL_SUBSURFACE_SCATTER) {
    /* The random walk can end the path, without the render buffer (intersect_subsurface.h). */
    write_ray_count(kg, state, render_buffer);
  }

#ifdef __SHADOW_LINKING__
  /* No need to cast shadow linking rays at a transparent bounce: the lights will be accumulated
   * via the main path in this case. BSSRDF bounces continue with intersect_subsurface. */
  if ((continue_path_label & (LABEL_TRANSPARENT | LABEL_SUBSURFACE_SCATTER)) == 0) {
    if (shadow_linking_schedule_intersection_kernel<current_kernel>(kg, state)) {
      return;
    }
  }
#endif

  integrator_shade_surface_next_kernel<current_kernel>(state);
}

ccl_device_forceinline void integrator_shade_surface_raytrace(
    KernelGlobals kg, IntegratorState state, ccl_global float *ccl_restrict render_buffer)
{
  integrator_shade_surface<KERNEL_FEATURE_NODE_MASK_SURFACE,
                           DEVICE_KERNEL_INTEGRATOR_SHADE_SURFACE_RAYTRACE>(
      kg, state, render_buffer);
}

CCL_NAMESPACE_END
