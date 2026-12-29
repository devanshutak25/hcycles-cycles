/* SPDX-FileCopyrightText: 2011-2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/integrator/mnee.h"
#include "kernel/integrator/shade_surface.h"

CCL_NAMESPACE_BEGIN

#ifdef __MNEE__

/* For a smooth specular chain ending on an area light, a BSDF sample identifies
 * the emitter point exactly. Replay the receiver's walk to that point, not to the
 * unrelated random sample taken for NEE. Only the root reached by that walk is
 * covered. No new shadow path, shader invocation or RNG dimension is needed. */
ccl_device_inline float mnee_forward_coverage(KernelGlobals kg,
                                              ConstIntegratorState state,
                                              ccl_private ShaderData *sd)
{
  const int lamp = INTEGRATOR_STATE(state, isect, prim);
  const ccl_global KernelLight *klight = &kernel_data_fetch(lights, lamp);
  const float3 exit_P = INTEGRATOR_STATE(state, ray, P);
  const float3 exit_D = INTEGRATOR_STATE(state, ray, D);
  const float3 entry_P = INTEGRATOR_STATE(state, path, mnee_entry_P);
  const int caster = INTEGRATOR_STATE(state, path, mnee_caster_object);
  const int shader = INTEGRATOR_STATE(state, path, mnee_caster_shader);
  const float eta = INTEGRATOR_STATE(state, path, mnee_caster_ior);

  packed_normal normal;
  normal.value = INTEGRATOR_STATE(state, path, mnee_receiver_Ng);
  sd->Ng = normal.decode();
  sd->P = INTEGRATOR_STATE(state, path, mnee_receiver_P);
  sd->object = INTEGRATOR_STATE(state, path, mnee_receiver_object);
  sd->prim = INTEGRATOR_STATE(state, path, mnee_receiver_prim);
  sd->time = INTEGRATOR_STATE(state, ray, time);
  sd->dP = {};

  LightSample ls ccl_optional_struct_init;
  ls.P = exit_P + exit_D * INTEGRATOR_STATE(state, isect, t);
  ls.Ng = klight->area.dir;
  ls.D = safe_normalize_len(ls.P - sd->P, &ls.t);
  if (dot(ls.D, sd->Ng) <= 0.0f || dot(ls.D, ls.Ng) >= 0.0f) {
    return 0.0f;
  }
  const LightEval light = area_light_eval_from_intersection(klight, sd->P, ls.D, ls.t);
  if (!(light.pdf > 0.0f)) {
    return 0.0f;
  }

  Ray ray;
  ray.P = sd->P;
  ray.D = ls.D;
  ray.tmin = 0.0f;
  ray.tmax = ls.t;
  ray.time = sd->time;
  ray.self.object = sd->object;
  ray.self.prim = sd->prim;
  ray.self.light_object = klight->object_id;
  ray.self.light_prim = lamp;
  ray.dP = differential_zero_compact();
  ray.dD = differential_zero_compact();

  ShaderDataCausticsStorage storage;
  ccl_private ShaderData *sd_vtx = AS_SHADER_DATA(&storage);
  ManifoldVertex vertices[2];
  int count = 0;
  for (int i = 0; i < MNEE_MAX_INTERSECTION_COUNT; i++) {
    Intersection hit;
    if (!scene_intersect(kg, &ray, PATH_RAY_VISIBILITY_TRANSMIT, &hit)) {
      break;
    }
    if (intersection_get_object_flags(kg, &hit) & SD_OBJECT_CAUSTICS_CASTER) {
      /* An unrelated caster or a material boundary may require another IOR or
       * stochastic normals. Do not infer coverage changes for those chains. */
      if (hit.object != caster || !(hit.type & PRIMITIVE_TRIANGLE) ||
          kernel_data_fetch(tri_shader, hit.prim) != shader)
      {
        return 1.0f;
      }
      if (count == 2) {
        return 0.0f;
      }
      mnee_setup_manifold_vertex(kg, &vertices[count++], eta, zero_float2(), &ray, &hit, sd_vtx);
    }
    ray.self.object = hit.object;
    ray.self.prim = hit.prim;
    ray.tmin = intersection_t_offset(hit.t);
  }
  if (count != 2 || !mnee_solve_chain(kg, sd, sd_vtx, &ls, false, 2, vertices)) {
    return 0.0f;
  }

  /* Adjacent triangles can represent the same root. Compare the two interface
   * positions, allowing the residual Newton step as well as the angular tolerance
   * at the receiver. A fixed world-space epsilon misclassifies scaled scenes. */
  float2 dx[2];
  if (!mnee_solve_matrix_h_to_x(2, vertices, dx)) {
    return 0.0f;
  }
  const float tolerance = MNEE_SOLVER_THRESHOLD * len(entry_P - sd->P);
  if (len(vertices[0].p - entry_P) > tolerance + 2.0f * len(dx[0]) ||
      len(vertices[1].p - exit_P) > tolerance + 2.0f * len(dx[1]))
  {
    return 0.0f;
  }

  /* mnee_path_contribution clips the transfer near folds. Its fraction of the
   * unclipped contribution is min(1, limit / G). Forward tracing supplies the
   * remainder. Light selection cancels in this fraction. */
  float transfer, determinant;
  if (!mnee_compute_transfer_matrix(sd, &ls, false, 2, vertices, &transfer, &determinant)) {
    return 0.0f;
  }
  float distance;
  const float3 wo = normalize_len(vertices[0].p - sd->P, &distance);
  const float G = transfer * fabsf(dot(wo, vertices[0].n)) / sqr(distance);
  const float pdf_area = light.pdf * dot(ls.Ng, -ls.D) / sqr(ls.t);
  return G > 0.0f ? fminf(1.0f, (4.0f * M_2PI_F) * pdf_area / G) : 0.0f;
}

/* Sample a light and run the MNEE manifold walk for a caustic receiver. On a successful walk
 * the result is written to a shadow slot for integrator_shade_surface, otherwise nothing is
 * written and direct light is sampled there. */
ccl_device_forceinline ShaderEvalResult
integrate_surface_mnee(KernelGlobals kg,
                       IntegratorState state,
                       ccl_private ShaderData *sd,
                       const ccl_private RNGState *rng_state)
{
  /* Kernel must only be scheduled for caustic receivers. */
  kernel_assert(sd->object_flag & SD_OBJECT_CAUSTICS_RECEIVER);

  if (!kernel_data.integrator.use_direct_light) {
    return SHADER_EVAL_OK;
  }

  /* Sample position on a light. */
  LightSample ls ccl_optional_struct_init;
  {
    const uint32_t path_flag = INTEGRATOR_STATE(state, path, flag);
    const uint bounce = INTEGRATOR_STATE(state, path, bounce);
    const float3 rand_light = path_state_rng_3D(kg, rng_state, PRNG_LIGHT);

    if (!light_sample_from_position(kg,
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
      return SHADER_EVAL_OK;
    }
  }

  kernel_assert(ls.pdf != 0.0f);

  /* The manifold walk connects a caustic light to the receiver across reflection; transmission
   * caustics and triangle lights are not handled. */
  if (ls.type == LIGHT_TRIANGLE || dot(ls.D, sd->N) < 0.0f) {
    return SHADER_EVAL_OK;
  }

  if (!kernel_data_fetch(lights, ls.prim).use_caustics) {
    return SHADER_EVAL_OK;
  }

  ShaderDataCausticsStorage emission_sd_storage;
  ccl_private ShaderData *emission_sd = AS_SHADER_DATA(&emission_sd_storage);

  Spectrum mnee_throughput = zero_spectrum();
  float3 mnee_wo = zero_float3();
  int mnee_vertex_count = 0;
  const ShaderEvalResult result = kernel_path_mnee_sample(
      kg, state, sd, emission_sd, rng_state, &ls, &mnee_throughput, &mnee_wo, mnee_vertex_count);
  if (result == SHADER_EVAL_CACHE_MISS) {
    return SHADER_EVAL_CACHE_MISS;
  }

  /* Store MNEE state in a shadow state, to avoid increasing path state size.
   * This is then turned into an actual shadow ray state in shade_surface, or discarded. */
  if (mnee_vertex_count > 0) {
    Ray ray ccl_optional_struct_init;
    light_sample_to_surface_shadow_ray(kg, emission_sd, &ls, &ray);

    IntegratorShadowState shadow_state = integrator_shadow_path_init(
        kg, state, DEVICE_KERNEL_INTEGRATOR_SHADOW_PATH_MNEE_PENDING, false);
    integrator_state_write_mnee(
        state, shadow_state, &ls, &ray, mnee_vertex_count, mnee_throughput, mnee_wo);
  }

  return SHADER_EVAL_OK;
}

#endif /* __MNEE__ */

ccl_device void integrator_intersect_mnee(KernelGlobals kg, IntegratorState state)
{
  PROFILING_INIT(kg, PROFILING_SHADE_SURFACE_DIRECT_LIGHT);

  ShaderData sd;
#ifdef __MNEE__
  if (INTEGRATOR_STATE(state, isect, type) & PRIMITIVE_LAMP) {
    INTEGRATOR_STATE_WRITE(state, isect, u) = mnee_forward_coverage(kg, state, &sd);
    integrator_path_next(
        state, DEVICE_KERNEL_INTEGRATOR_INTERSECT_MNEE, DEVICE_KERNEL_INTEGRATOR_SHADE_LIGHT_FORWARD);
    return;
  }
#endif
  integrate_surface_shader_setup(kg, state, &sd);
  const int shader = sd.shader & SHADER_MASK;

#ifdef __MNEE__
  RNGState rng_state;
  path_state_rng_load(state, &rng_state);

  const ShaderEvalResult result = integrate_surface_mnee(kg, state, &sd, &rng_state);
  if (result == SHADER_EVAL_CACHE_MISS) {
    integrator_path_cache_miss(state, DEVICE_KERNEL_INTEGRATOR_INTERSECT_MNEE);
    return;
  }
#endif

  integrator_path_next_sorted(kg,
                              state,
                              DEVICE_KERNEL_INTEGRATOR_INTERSECT_MNEE,
                              DEVICE_KERNEL_INTEGRATOR_SHADE_SURFACE,
                              shader);
}

CCL_NAMESPACE_END
