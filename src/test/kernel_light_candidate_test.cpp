/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "kernel/light/candidate.h"

#include "util/profiling.h"

CCL_NAMESPACE_BEGIN

namespace {

void expect_equal(const float3 a, const float3 b)
{
  EXPECT_FLOAT_EQ(a.x, b.x);
  EXPECT_FLOAT_EQ(a.y, b.y);
  EXPECT_FLOAT_EQ(a.z, b.z);
}

/* One shader, one light and one emitter of the light tree. */
struct CandidateScene {
  Profiler profiler;
  ThreadKernelGlobalsCPU kg = ThreadKernelGlobalsCPU(KernelGlobalsCPU(), nullptr, profiler, 0);
  KernelShader shader = {};
  KernelLight light = {};
  KernelLightTreeEmitter emitter = {};
  LightSample ls = {};

  explicit CandidateScene(const LightType type)
  {
    kg.shaders.data = &shader;
    kg.shaders.width = 1;
    kg.lights.data = &light;
    kg.lights.width = 1;
    kg.light_tree_emitters.data = &emitter;
    kg.light_tree_emitters.width = 1;
    ls.type = type;
  }

  void set_estimate(const float x, const float y, const float z)
  {
    shader.constant_emission[0] = x;
    shader.constant_emission[1] = y;
    shader.constant_emission[2] = z;
  }
};

}  // namespace

/* Both tree conventions must recover the same radiance and sphere integral. */
TEST(KernelLightCandidate, world)
{
  for (const float estimate : {0.0f, 1.0f, 5.0f}) {
    CandidateScene s(LIGHT_BACKGROUND);
    s.set_estimate(estimate, estimate, estimate);
    s.emitter.energy = 2.0f * M_PI_F * (estimate > 0.0f ? estimate : 1.0f);
    s.ls.pdf_selection = 0.25f;
    s.ls.pdf = 0.25f * M_1_PI_F * 0.25f;
    expect_equal(light_candidate_emission(&s.kg, &s.ls, true), make_float3(2.0f));
    expect_equal(light_candidate_emission(&s.kg, &s.ls, false), make_float3(8.0f * M_PI_F));

    s.kg.data.integrator.use_world_radiance_only = true;
    s.emitter.energy = 2.0f * M_PI_F;
    expect_equal(light_candidate_emission(&s.kg, &s.ls, true), make_float3(2.0f));
    const float3 integral = light_candidate_emission(&s.kg, &s.ls, false);
    expect_equal(integral, make_float3(8.0f * M_PI_F));
    EXPECT_FLOAT_EQ(reduce_add(fabs(integral)), 24.0f * M_PI_F);
  }
}

/* A textured area light: the cell of the grid at the point, or the average. */
TEST(KernelLightCandidate, textured_area_light)
{
  CandidateScene s(LIGHT_AREA);
  s.set_estimate(9.0f, 9.0f, 9.0f);
  s.light.strength[0] = 1.0f;
  s.light.strength[1] = 2.0f;
  s.light.strength[2] = 3.0f;
  s.light.area.axis_u = make_float3(1.0f, 0.0f, 0.0f);
  s.light.area.axis_v = make_float3(0.0f, 1.0f, 0.0f);
  s.light.area.len_u = 8.0f;
  s.light.area.len_v = 8.0f;

  float4 emission[1 + LIGHT_EMISSION_GRID * LIGHT_EMISSION_GRID];
  emission[0] = make_float4(0.5f, 0.5f, 0.5f, 1.0f);
  for (int i = 0; i < LIGHT_EMISSION_GRID * LIGHT_EMISSION_GRID; i++) {
    emission[1 + i] = make_float4(float(i), float(i), float(i), 0.0f);
  }
  s.kg.light_emission.data = emission;
  s.kg.light_emission.width = 1 + LIGHT_EMISSION_GRID * LIGHT_EMISSION_GRID;

  /* Column 5, row 2. */
  s.ls.P = make_float3(1.5f, -1.5f, 0.0f);
  const float cell = 2.0f * LIGHT_EMISSION_GRID + 5.0f;
  s.kg.data.integrator.use_light_emission = true;
  expect_equal(light_candidate_emission(&s.kg, &s.ls, true), cell * make_float3(1.0f, 2.0f, 3.0f));
  expect_equal(light_candidate_emission(&s.kg, &s.ls, false), make_float3(0.5f, 1.0f, 1.5f));

  /* Without the table, the estimate of the shader. */
  s.kg.data.integrator.use_light_emission = false;
  expect_equal(light_candidate_emission(&s.kg, &s.ls, true), make_float3(9.0f, 18.0f, 27.0f));
}

/* A mesh light has no entry in the lights: neither its strength nor the table may be read. */
TEST(KernelLightCandidate, mesh_light)
{
  CandidateScene s(LIGHT_TRIANGLE);
  s.set_estimate(1.0f, 2.0f, 3.0f);
  s.kg.data.integrator.use_light_emission = true;
  expect_equal(light_candidate_emission(&s.kg, &s.ls, true), make_float3(1.0f, 2.0f, 3.0f));
}

CCL_NAMESPACE_END
