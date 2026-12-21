/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/globals.h"
#include "kernel/types.h"

#include "kernel/film/cryptomatte_refract.h"
#include "kernel/film/write.h"

#include "kernel/integrator/state.h"

#ifdef __KERNEL_GPU__
#  include "util/atomic.h"
#endif

CCL_NAMESPACE_BEGIN

/* Control Flow
 *
 * Utilities for control flow between kernels. The implementation is different between CPU and
 * GPU devices. For the latter part of the logic is handled on the host side with wavefronts.
 *
 * There is a main path for regular path tracing camera for path tracing. Shadows for next
 * event estimation branch off from this into their own path, that may be computed in
 * parallel while the main path continues. Additionally, shading kernels are sorted using
 * a key for coherence.
 *
 * Each kernel on the main path must call one of these functions. These may not be called
 * multiple times from the same kernel.
 *
 * integrator_path_init(state, next_kernel)
 * integrator_path_next(state, current_kernel, next_kernel)
 * integrator_path_terminate(state, current_kernel)
 *
 * For the shadow path similar functions are used, and again each shadow kernel must call
 * one of them, and only once.
 */

ccl_device_forceinline bool integrator_path_is_terminated(ConstIntegratorState state)
{
  return INTEGRATOR_STATE(state, path, queued_kernel) == 0;
}

ccl_device_forceinline bool integrator_shadow_path_is_terminated(ConstIntegratorShadowState state)
{
  return INTEGRATOR_STATE(state, shadow_path, queued_kernel) == 0;
}

ccl_device_inline void write_optical_depth(KernelGlobals kg,
                                           IntegratorState state,
                                           ccl_global float *ccl_restrict render_buffer)
{
  if (!render_buffer) {
    return;
  }

  if (INTEGRATOR_STATE(state, path, flag) & PATH_RAY_VOLUME_PRIMARY_TRANSMIT) {
    kernel_assert(kernel_data.film.pass_volume_majorant != PASS_UNUSED);

    const float optical_depth = INTEGRATOR_STATE(state, path, optical_depth);
    ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
    film_write_pass_float(buffer + kernel_data.film.pass_volume_majorant, optical_depth);
    film_write_pass_float(buffer + kernel_data.film.pass_volume_majorant_sample_count, 1.0f);
  }
}

/* Ray count passes: the rays the path traced since the last call, written once per path (at its
 * end, and before a random walk that can end it without a render buffer), then reset. */
ccl_device_inline void write_ray_count(KernelGlobals kg,
                                       IntegratorState state,
                                       ccl_global float *ccl_restrict render_buffer)
{
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_RAY_COUNT) || !render_buffer) {
    return;
  }

  const int num_rays = INTEGRATOR_STATE(state, path, num_rays);
  const int num_indirect_rays = INTEGRATOR_STATE(state, path, num_indirect_rays);
  INTEGRATOR_STATE_WRITE(state, path, num_rays) = 0;
  INTEGRATOR_STATE_WRITE(state, path, num_indirect_rays) = 0;
  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
  if (num_rays && kernel_data.film.pass_ray_count != PASS_UNUSED) {
    film_write_pass_float(buffer + kernel_data.film.pass_ray_count, float(num_rays));
  }
  if (num_indirect_rays && kernel_data.film.pass_indirect_ray_count != PASS_UNUSED) {
    film_write_pass_float(buffer + kernel_data.film.pass_indirect_ray_count,
                          float(num_indirect_rays));
  }
}

/* A ray of the path, counted for the ray count passes. Indirect: every closest ray but the camera
 * ray and its transparent continuations. */
ccl_device_forceinline void count_ray(KernelGlobals kg,
                                      IntegratorState state,
                                      const bool indirect)
{
  if (kernel_data.kernel_features & KERNEL_FEATURE_RAY_COUNT) {
    INTEGRATOR_STATE_WRITE(state, path, num_rays) += 1;
    INTEGRATOR_STATE_WRITE(state, path, num_indirect_rays) += indirect;
  }
}

#ifdef __KERNEL_GPU__

ccl_device_forceinline void integrator_path_init(IntegratorState state,
                                                 const DeviceKernel next_kernel)
{
  atomic_fetch_and_add_uint32(&kernel_integrator_state.queue_counter->num_queued[next_kernel], 1);
  INTEGRATOR_STATE_WRITE(state, path, queued_kernel) = next_kernel;
}

ccl_device_forceinline void integrator_path_next(IntegratorState state,
                                                 const DeviceKernel current_kernel,
                                                 const DeviceKernel next_kernel)
{
  atomic_fetch_and_sub_uint32(&kernel_integrator_state.queue_counter->num_queued[current_kernel],
                              1);
  atomic_fetch_and_add_uint32(&kernel_integrator_state.queue_counter->num_queued[next_kernel], 1);
  INTEGRATOR_STATE_WRITE(state, path, queued_kernel) = next_kernel;
}

ccl_device_forceinline void integrator_path_terminate(KernelGlobals kg,
                                                      IntegratorState state,
                                                      ccl_global float *ccl_restrict render_buffer,
                                                      const DeviceKernel current_kernel)
{
  write_optical_depth(kg, state, render_buffer);
  write_ray_count(kg, state, render_buffer);
  film_cryptomatte_refract_path_end(kg, state, render_buffer);

  atomic_fetch_and_sub_uint32(&kernel_integrator_state.queue_counter->num_queued[current_kernel],
                              1);
  INTEGRATOR_STATE_WRITE(state, path, queued_kernel) = 0;
}

ccl_device_forceinline void integrator_path_cache_miss(IntegratorState state,
                                                       const DeviceKernel /*current_kernel*/)
{
  /* Queued kernel and counter is unmodified, so it will be re-executed. */
  kernel_integrator_state.queue_counter->cache_miss = true;
}

ccl_device_forceinline void integrator_path_cache_miss_sorted(IntegratorState state,
                                                              const DeviceKernel current_kernel)
{
  /* Queued kernel and counter is unmodified, so it will be re-executed. */
  kernel_integrator_state.queue_counter->cache_miss = true;

  if (!kernel_integrator_state.sort_key_counter[current_kernel]) {
    return;
  }

  const int key_ = INTEGRATOR_STATE_WRITE(state, path, shader_sort_key);
  atomic_fetch_and_add_uint32(&kernel_integrator_state.sort_key_counter[current_kernel][key_], 1);
}

ccl_device_forceinline IntegratorShadowState integrator_shadow_path_init(
    KernelGlobals kg, IntegratorState state, const DeviceKernel next_kernel, const bool is_ao)
{
  IntegratorShadowState shadow_state = atomic_fetch_and_add_uint32(
      &kernel_integrator_state.next_shadow_path_index[0], 1);
  atomic_fetch_and_add_uint32(&kernel_integrator_state.queue_counter->num_queued[next_kernel], 1);
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, queued_kernel) = next_kernel;
  count_ray(kg, state, false);
#  if defined(__PATH_GUIDING__)
  if ((kernel_data.kernel_features & KERNEL_FEATURE_PATH_GUIDING)) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, path_segment) = nullptr;
  }
#  endif
  /* No shadow color unless next event estimation sets one (light_sample_shadow_color_init). */
  if (kernel_data.kernel_features & KERNEL_FEATURE_SHADOW_COLOR) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, shadow_color_throughput) = zero_spectrum();
  }
  /* No shadow distance unless next event estimation sets one
   * (light_sample_shadow_distance_init). */
  if (kernel_data.kernel_features & KERNEL_FEATURE_SHADOW_DISTANCE) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, shadow_distance) = FLT_MAX;
  }
  /* Not captured yet (integrator_intersect_shadow), no MIS weight unless next event estimation
   * sets one (lpe_unoccluded_init). */
  if (kernel_data.kernel_features & KERNEL_FEATURE_LPE_UNOCCLUDED) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, unshadowed_throughput) = zero_spectrum();
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, lpe_unoccluded_weight) = 1.0f;
  }
  /* Not a light candidate unless integrate_surface_direct_light sets one. */
  if (kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_CACHE) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, light_cache_key) = 0;
  }
  return shadow_state;
}

ccl_device_forceinline void integrator_shadow_path_next(IntegratorShadowState state,
                                                        const DeviceKernel current_kernel,
                                                        const DeviceKernel next_kernel)
{
  atomic_fetch_and_sub_uint32(&kernel_integrator_state.queue_counter->num_queued[current_kernel],
                              1);
  atomic_fetch_and_add_uint32(&kernel_integrator_state.queue_counter->num_queued[next_kernel], 1);
  INTEGRATOR_STATE_WRITE(state, shadow_path, queued_kernel) = next_kernel;
}

ccl_device_forceinline void integrator_shadow_path_terminate(IntegratorShadowState state,
                                                             const DeviceKernel current_kernel)
{
  atomic_fetch_and_sub_uint32(&kernel_integrator_state.queue_counter->num_queued[current_kernel],
                              1);
  INTEGRATOR_STATE_WRITE(state, shadow_path, queued_kernel) = 0;
}

ccl_device_forceinline void integrator_shadow_path_cache_miss(
    IntegratorShadowState state, const DeviceKernel /*current_kernel*/)
{
  /* Queued kernel and counter is unmodified, so it will be re-executed. */
  kernel_integrator_state.queue_counter->cache_miss = true;
}

/* Sort first by truncated state index (for good locality), then by key (for good coherence). */
#  define INTEGRATOR_SORT_KEY(key, state) \
    (key + kernel_data.max_shaders * (state / kernel_integrator_state.sort_partition_divisor))

ccl_device_forceinline void integrator_path_init_sorted(KernelGlobals kg,
                                                        IntegratorState state,
                                                        const DeviceKernel next_kernel,
                                                        const uint32_t key)
{
  const int key_ = INTEGRATOR_SORT_KEY(key, state);
  atomic_fetch_and_add_uint32(&kernel_integrator_state.queue_counter->num_queued[next_kernel], 1);
  INTEGRATOR_STATE_WRITE(state, path, queued_kernel) = next_kernel;
  INTEGRATOR_STATE_WRITE(state, path, shader_sort_key) = key_;

  if (!kernel_integrator_state.sort_key_counter[next_kernel]) {
    return;
  }

  atomic_fetch_and_add_uint32(&kernel_integrator_state.sort_key_counter[next_kernel][key_], 1);
}

ccl_device_forceinline void integrator_path_next_sorted(KernelGlobals kg,
                                                        IntegratorState state,
                                                        const DeviceKernel current_kernel,
                                                        const DeviceKernel next_kernel,
                                                        const uint32_t key)
{
  const int key_ = INTEGRATOR_SORT_KEY(key, state);
  atomic_fetch_and_sub_uint32(&kernel_integrator_state.queue_counter->num_queued[current_kernel],
                              1);
  atomic_fetch_and_add_uint32(&kernel_integrator_state.queue_counter->num_queued[next_kernel], 1);
  INTEGRATOR_STATE_WRITE(state, path, queued_kernel) = next_kernel;
  INTEGRATOR_STATE_WRITE(state, path, shader_sort_key) = key_;

  if (!kernel_integrator_state.sort_key_counter[next_kernel]) {
    return;
  }

  atomic_fetch_and_add_uint32(&kernel_integrator_state.sort_key_counter[next_kernel][key_], 1);
}

#else

ccl_device_forceinline void integrator_path_init(IntegratorState state,
                                                 const DeviceKernel next_kernel)
{
  INTEGRATOR_STATE_WRITE(state, path, queued_kernel) = next_kernel;
}

ccl_device_forceinline void integrator_path_init_sorted(KernelGlobals /*kg*/,
                                                        IntegratorState state,
                                                        const DeviceKernel next_kernel,
                                                        const uint32_t key)
{
  INTEGRATOR_STATE_WRITE(state, path, queued_kernel) = next_kernel;
  (void)key;
}

ccl_device_forceinline void integrator_path_next(IntegratorState state,
                                                 const DeviceKernel current_kernel,
                                                 const DeviceKernel next_kernel)
{
  INTEGRATOR_STATE_WRITE(state, path, queued_kernel) = next_kernel;
  (void)current_kernel;
}

ccl_device_forceinline void integrator_path_terminate(KernelGlobals kg,
                                                      IntegratorState state,
                                                      ccl_global float *ccl_restrict render_buffer,
                                                      const DeviceKernel current_kernel)
{
  write_optical_depth(kg, state, render_buffer);
  write_ray_count(kg, state, render_buffer);
  film_cryptomatte_refract_path_end(kg, state, render_buffer);

  INTEGRATOR_STATE_WRITE(state, path, queued_kernel) = 0;
  (void)current_kernel;
}

ccl_device_forceinline void integrator_path_cache_miss(IntegratorState /*state*/,
                                                       const DeviceKernel /*current_kernel*/)
{
  kernel_assert(!"CPU kernel does not use texture cache miss mechanism");
}

ccl_device_forceinline void integrator_path_cache_miss_sorted(
    IntegratorState /*state*/, const DeviceKernel /*current_kernel*/)
{
  kernel_assert(!"CPU kernel does not use texture cache miss mechanism");
}

ccl_device_forceinline void integrator_path_next_sorted(KernelGlobals /*kg*/,
                                                        IntegratorState state,
                                                        const DeviceKernel current_kernel,
                                                        const DeviceKernel next_kernel,
                                                        const uint32_t key)
{
  INTEGRATOR_STATE_WRITE(state, path, queued_kernel) = next_kernel;
  (void)key;
  (void)current_kernel;
}

ccl_device_forceinline IntegratorShadowState
integrator_shadow_path_init(ccl_attr_maybe_unused KernelGlobals kg,
                            IntegratorState state,
                            const DeviceKernel next_kernel,
                            const bool is_ao)
{
  IntegratorShadowState shadow_state = (is_ao) ? &state->ao : &state->shadow;
  INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, queued_kernel) = next_kernel;
  count_ray(kg, state, false);
#  if defined(__PATH_GUIDING__)
  if ((kernel_data.kernel_features & KERNEL_FEATURE_PATH_GUIDING)) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, path_segment) = nullptr;
  }
#  endif
  /* No shadow color unless next event estimation sets one (light_sample_shadow_color_init). */
  if (kernel_data.kernel_features & KERNEL_FEATURE_SHADOW_COLOR) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, shadow_color_throughput) = zero_spectrum();
  }
  /* No shadow distance unless next event estimation sets one
   * (light_sample_shadow_distance_init). */
  if (kernel_data.kernel_features & KERNEL_FEATURE_SHADOW_DISTANCE) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, shadow_distance) = FLT_MAX;
  }
  /* Not captured yet (integrator_intersect_shadow), no MIS weight unless next event estimation
   * sets one (lpe_unoccluded_init). */
  if (kernel_data.kernel_features & KERNEL_FEATURE_LPE_UNOCCLUDED) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, unshadowed_throughput) = zero_spectrum();
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, lpe_unoccluded_weight) = 1.0f;
  }
  /* Not a light candidate unless integrate_surface_direct_light sets one. */
  if (kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_CACHE) {
    INTEGRATOR_STATE_WRITE(shadow_state, shadow_path, light_cache_key) = 0;
  }
  return shadow_state;
}

ccl_device_forceinline void integrator_shadow_path_next(IntegratorShadowState state,
                                                        const DeviceKernel current_kernel,
                                                        const DeviceKernel next_kernel)
{
  INTEGRATOR_STATE_WRITE(state, shadow_path, queued_kernel) = next_kernel;
  (void)current_kernel;
}

ccl_device_forceinline void integrator_shadow_path_terminate(IntegratorShadowState state,
                                                             const DeviceKernel current_kernel)
{
  INTEGRATOR_STATE_WRITE(state, shadow_path, queued_kernel) = 0;
  (void)current_kernel;
}

ccl_device_forceinline void integrator_shadow_path_cache_miss(
    IntegratorShadowState /*state*/, const DeviceKernel /*current_kernel*/)
{
  kernel_assert(!"CPU kernel does not use texture cache miss mechanism");
}

#endif

CCL_NAMESPACE_END
