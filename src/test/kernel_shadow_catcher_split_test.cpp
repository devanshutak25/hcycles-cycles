/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include <cstring>

#include "kernel/integrator/state_util.h"

#include "util/profiling.h"

CCL_NAMESPACE_BEGIN

/* The path that splits off at a shadow catcher is inside the same dielectric media as the path it
 * comes from. */
TEST(KernelShadowCatcherSplit, dielectric_stack)
{
  Profiler profiler;
  ThreadKernelGlobalsCPU kg(KernelGlobalsCPU(), nullptr, profiler, 0);
  kg.data.kernel_features = KERNEL_FEATURE_DIELECTRIC_PRIORITY;

  /* The render leaves the states uninitialized, so start from a recognizable garbage value. */
  IntegratorStateCPU state[2];
  memset((void *)state, 0x7f, sizeof(state));

  /* Water with a glass object in it, then the end of the stack. */
  state[0].dielectric_stack[0].object = 3;
  state[0].dielectric_stack[0].shader = 5;
  state[0].dielectric_stack[0].ior = 1.33f;
  state[0].dielectric_stack[1].object = 4;
  state[0].dielectric_stack[1].shader = 6;
  state[0].dielectric_stack[1].ior = 1.5f;
  state[0].dielectric_stack[2].shader = SHADER_NONE;

  const IntegratorStateCPU *split = integrator_state_shadow_catcher_split(&kg, &state[0]);

  ASSERT_EQ(split, &state[1]);
  EXPECT_EQ(split->dielectric_stack[0].object, 3);
  EXPECT_EQ(split->dielectric_stack[0].shader, 5);
  EXPECT_EQ(split->dielectric_stack[0].ior, 1.33f);
  EXPECT_EQ(split->dielectric_stack[1].object, 4);
  EXPECT_EQ(split->dielectric_stack[1].shader, 6);
  EXPECT_EQ(split->dielectric_stack[1].ior, 1.5f);
  EXPECT_EQ(split->dielectric_stack[2].shader, SHADER_NONE);
}

CCL_NAMESPACE_END
