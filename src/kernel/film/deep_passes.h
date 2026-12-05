/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/film/write.h"
#include "kernel/integrator/shadow_catcher.h"

#include "util/hash.h"

CCL_NAMESPACE_BEGIN

/* Deep output: every surface the camera sees through transparency (the camera chain) gets a slot
 * in the pixel, keyed by its object and a bucket of its depth, like Cryptomatte's slots. The slot
 * sums the coverage the hit takes and all light the path brings back from there, so the host
 * turns the slots into deep samples in depth order whose flattened sum is the beauty without the
 * background.
 *
 * Coverage is the throughput reaching the hit minus the throughput a transparent continuation
 * carries on: per sample the coverages of a pixel add up to what the beauty's alpha gets
 * (throughput not reaching the background), also when Russian roulette or the transparent bounce
 * limit ends the path. The depth is the mean of the hits weighted by the throughput reaching them.
 *
 * Each slot is two PASS_DEEP passes, read with the Cryptomatte accessor, which divides the y and
 * w components by the samples and leaves x and z as they are:
 *   key, coverage, object pass id, weight * depth,
 *   r, g, b, weight.
 * The key is never 0 (the empty slot of the cleared buffer). When all slots are taken, the last
 * one takes the hit, which keeps the flattened sum. */

#define DEEP_SLOT_NONE 0xFFFF
#define DEEP_SLOT_SIZE 8

ccl_device_inline float film_deep_key(KernelGlobals kg, const int object, const float z)
{
  const int bucket = int(floorf(log2f(z) * kernel_data.film.deep_bucket_scale));
  /* A float in [1, 2): never 0, NaN or denormal, compared bitwise by the atomic below. */
  return __uint_as_float((hash_uint2(uint(object), uint(bucket)) & 0x007FFFFFu) | 0x3F800000u);
}

/* Add a camera chain hit at depth z with the throughput reaching it to its slot, return the slot
 * or DEEP_SLOT_NONE. */
ccl_device_inline int film_write_deep_hit(KernelGlobals kg,
                                          ccl_global float *ccl_restrict buffer,
                                          const int object,
                                          const float id,
                                          const float z,
                                          const float throughput)
{
  if (!(z > 0.0f) || !(throughput > 0.0f)) {
    return DEEP_SLOT_NONE;
  }
  const float key = film_deep_key(kg, object, z);
  const int num_slots = kernel_data.film.deep_slots;
  ccl_global float *slots = buffer + kernel_data.film.pass_deep;
  for (int slot = 0; slot < num_slots; slot++) {
    ccl_global float *s = slots + slot * DEEP_SLOT_SIZE;
    if (s[0] != key && slot != num_slots - 1) {
      if (s[0] != 0.0f) {
        continue;
      }
#ifdef __ATOMIC_PASS_WRITE__
      /* Another sample may take the empty slot first: then try the next ones. */
      const float old_key = atomic_compare_and_swap_float(s, 0.0f, key);
      if (old_key != 0.0f && old_key != key) {
        continue;
      }
#else
      s[0] = key;
#endif
    }
    else if (s[0] == 0.0f) {
      /* The last slot, empty. */
#ifdef __ATOMIC_PASS_WRITE__
      atomic_compare_and_swap_float(s, 0.0f, key);
#else
      s[0] = key;
#endif
    }
    film_write_pass_float(s + 1, throughput);
    film_write_pass_float(s + 3, throughput * z);
    film_write_pass_float(s + 7, throughput);
    /* Same object for the same key: a race writes the same value. */
    s[2] = id;
    return slot;
  }
  return DEEP_SLOT_NONE;
}

/* The throughput a transparent continuation from the slot's hit carries on: not its coverage. */
ccl_device_inline void film_write_deep_continue(KernelGlobals kg,
                                                const int slot,
                                                const float throughput,
                                                ccl_global float *ccl_restrict buffer)
{
  if (slot != DEEP_SLOT_NONE) {
    film_write_pass_float(buffer + kernel_data.film.pass_deep + slot * DEEP_SLOT_SIZE + 1,
                          -throughput);
  }
}

/* Add light of a path to its slot, where the combined pass gets it. */
ccl_device_inline void film_write_deep_light(KernelGlobals kg,
                                             const int slot,
                                             const uint32_t path_flag,
                                             const Spectrum contribution,
                                             ccl_global float *ccl_restrict buffer)
{
  if (slot == DEEP_SLOT_NONE) {
    return;
  }
#ifdef __SHADOW_CATCHER__
  if (kernel_data.integrator.has_shadow_catcher && kernel_shadow_catcher_is_object_pass(path_flag))
  {
    return;
  }
#endif
  film_write_pass_float3(buffer + kernel_data.film.pass_deep + slot * DEEP_SLOT_SIZE + 4,
                         spectrum_to_rgb(contribution));
}

CCL_NAMESPACE_END
