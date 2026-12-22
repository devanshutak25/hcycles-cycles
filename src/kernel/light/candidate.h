/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* Emission estimate of light candidates.
 *
 * Resampled importance sampling at surfaces and in volumes draws several light samples
 * (candidates) and keeps one in proportion to the light it would give. The light shader is too
 * expensive to evaluate for each, so the candidates use the estimate below. A wrong estimate is
 * only noise, but an estimate of 0 where the light emits loses that light. */

#pragma once

#include "kernel/globals.h"
#include "kernel/types.h"

#include "kernel/light/common.h"

CCL_NAMESPACE_BEGIN

/* The light candidates' emission estimate of a lamp from the light manager, without its strength:
 * the light's average, or for a textured area light the average of the cell of its grid that
 * holds the sample point `P`. Not inlined: inlined into the candidate loop, OptiX renders of
 * textured area lights came out biased (about -4 %) while the CPU and a build with a printf in the
 * loop were right. */
ccl_device_noinline float3 light_candidate_emission_lamp(KernelGlobals kg,
                                                         const int lamp,
                                                         const float3 P)
{
  const float4 average = kernel_data_fetch(light_emission, lamp);
  if (!(average.w > 0.0f)) {
    return make_float3(average);
  }
  const ccl_global KernelLight *klight = &kernel_data_fetch(lights, lamp);
  const float3 inplane = P - klight->co;
  const int x = clamp(
      int((dot(inplane, klight->area.axis_u) / klight->area.len_u + 0.5f) * LIGHT_EMISSION_GRID),
      0,
      LIGHT_EMISSION_GRID - 1);
  const int y = clamp(
      int((dot(inplane, klight->area.axis_v) / klight->area.len_v + 0.5f) * LIGHT_EMISSION_GRID),
      0,
      LIGHT_EMISSION_GRID - 1);
  return make_float3(
      kernel_data_fetch(light_emission, int(average.w) + y * LIGHT_EMISSION_GRID + x));
}

/* Emission estimate of a light sample with the light's strength, before `eval_fac`. Above 0 in
 * every channel that the light can emit.
 *
 * With `at_point` it is the estimate for the position or direction of the sample, which must have
 * been drawn from a point: samples of a volume segment have no direction to a distant light.
 * Otherwise it is the average over the light, and for the world the integral over the sphere. */
ccl_device_inline float3 light_candidate_emission(KernelGlobals kg,
                                                  const ccl_private LightSample *ls,
                                                  const bool at_point)
{
  const ccl_global KernelShader *kshader = &kernel_data_fetch(shaders, ls->shader & SHADER_MASK);
  float3 emission = make_float3(
      kshader->constant_emission[0], kshader->constant_emission[1], kshader->constant_emission[2]);

  if (ls->type == LIGHT_BACKGROUND) {
    /* The background shader is unknown here, and its strength alone would undo the importance map.
     * The light tree energy is the average radiance x pi, and the map's pdf follows the radiance:
     * L ~= average x 4 pi x pdf in the light. The energy also holds the shader's emission
     * estimate, which the average radiance of the map already contains. */
    float radiance = 4.0f * kernel_data_fetch(light_tree_emitters, ls->emitter_id).energy;
    const float estimate = reduce_add(fabs(emission)) / 3.0f;
    if (estimate > 0.0f) {
      radiance /= estimate;
    }
    return make_float3(at_point ? radiance * ls->pdf / ls->pdf_selection : radiance);
  }

  /* The estimate is exact for constant emission. Textured emission has only the estimate here,
   * which `light_sample_shader_eval_nee_constant` would replace by 1. */
  if (ls->type != LIGHT_TRIANGLE) {
    if (kernel_data.integrator.use_light_emission) {
      emission = at_point ? light_candidate_emission_lamp(kg, ls->prim, ls->P) :
                            make_float3(kernel_data_fetch(light_emission, ls->prim));
    }
    const ccl_global KernelLight *klight = &kernel_data_fetch(lights, ls->prim);
    emission *= make_float3(klight->strength[0], klight->strength[1], klight->strength[2]);
  }
  return emission;
}

CCL_NAMESPACE_END
