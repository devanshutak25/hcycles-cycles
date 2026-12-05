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
 * sums the coverage the hit takes (throughput times opacity) and all light the path brings back
 * from there, so the host turns the slots into deep samples in depth order whose flattened sum is
 * the beauty without the background.
 *
 * Each slot is two PASS_DEEP passes, read with the Cryptomatte accessor, which divides the y and
 * w components by the samples and leaves x and z as they are:
 *   key, coverage, object pass id, coverage * depth,
 *   r, g, b, coverage * back depth.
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

/* Add a camera chain hit at depth z to its slot, return the slot or DEEP_SLOT_NONE. */
ccl_device_inline int film_write_deep_hit(KernelGlobals kg,
                                          ccl_global float *ccl_restrict buffer,
                                          const int object,
                                          const float id,
                                          const float z,
                                          const float coverage)
{
  if (!(z > 0.0f) || !(coverage > 0.0f)) {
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
    film_write_pass_float(s + 1, coverage);
    film_write_pass_float(s + 3, coverage * z);
    film_write_pass_float(s + 7, coverage * z);
    /* Same object for the same key: a race writes the same value. */
    s[2] = id;
    return slot;
  }
  return DEEP_SLOT_NONE;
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
