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
 *   key, coverage, object id (Cryptomatte's) or weight * back depth (volumes), weight * depth,
 *   r, g, b, weight.
 * The key is never 0 (the empty slot of the cleared buffer); DEEP_KEY_VOLUME marks the slots of
 * volume segments, which span a depth range. When all slots are taken, the last one takes the
 * hit, which keeps the flattened sum. */

#define DEEP_SLOT_NONE 0xFFFF
#define DEEP_SLOT_SIZE 8
#define DEEP_KEY_VOLUME 0x00400000u

ccl_device_inline bool film_deep_key_is_volume(const float key)
{
  return (__float_as_uint(key) & DEEP_KEY_VOLUME) != 0;
}

ccl_device_inline float film_deep_key(KernelGlobals kg,
                                      const int object,
                                      const float z,
                                      const bool volume)
{
  /* Relative buckets, or absolute ones (a negative scale: -1 / bucket size, Karma's Z bias). */
  const float scale = kernel_data.film.deep_bucket_scale;
  const int bucket = int(floorf(scale > 0.0f ? log2f(z) * scale : -z * scale));
  /* A float in [1, 2): never 0, NaN or denormal, compared bitwise by the atomic below. */
  return __uint_as_float((hash_uint2(uint(object), uint(bucket)) & 0x003FFFFFu) | 0x3F800000u |
                         (volume ? DEEP_KEY_VOLUME : 0u));
}

/* Add a camera chain hit at depth z (a volume segment from z to z_back, z_back > 0) with the
 * throughput reaching it to its slot, return the slot or DEEP_SLOT_NONE. With `coverage_only`,
 * add the throughput (of either sign) to the coverage only, not to the depth weight. */
ccl_device_inline int film_write_deep_hit(KernelGlobals kg,
                                          ccl_global float *ccl_restrict buffer,
                                          const int object,
                                          const float id,
                                          const float z,
                                          const float throughput,
                                          const float z_back = 0.0f,
                                          const bool coverage_only = false)
{
  if (!(z > 0.0f) || (coverage_only ? throughput == 0.0f : !(throughput > 0.0f))) {
    return DEEP_SLOT_NONE;
  }
  const bool volume = z_back > 0.0f;
  const float key = film_deep_key(kg, object, z, volume);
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
    if (coverage_only) {
      return slot;
    }
    film_write_pass_float(s + 3, throughput * z);
    film_write_pass_float(s + 7, throughput);
    /* The last slot may hold another kind of key: then neither. */
    if (film_deep_key_is_volume(s[0])) {
      if (volume) {
        film_write_pass_float(s + 2, throughput * z_back);
      }
    }
    else if (!volume) {
      /* Same object for the same key: a race writes the same value. */
      s[2] = id;
    }
    return slot;
  }
  return DEEP_SLOT_NONE;
}

/* Take back a volume segment's hit when its shading is run again (texture cache miss). */
ccl_device_inline void film_write_deep_volume_undo(KernelGlobals kg,
                                                   const int slot,
                                                   const float throughput,
                                                   const float z,
                                                   const float z_back,
                                                   ccl_global float *ccl_restrict buffer)
{
  if (slot == DEEP_SLOT_NONE) {
    return;
  }
  ccl_global float *s = buffer + kernel_data.film.pass_deep + slot * DEEP_SLOT_SIZE;
  film_write_pass_float(s + 1, -throughput);
  film_write_pass_float(s + 3, -throughput * z);
  film_write_pass_float(s + 7, -throughput);
  if (film_deep_key_is_volume(s[0])) {
    film_write_pass_float(s + 2, -throughput * z_back);
  }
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
  /* Paths shaded only for `holdout;` light path expressions write no combined pass either. */
  if (slot == DEEP_SLOT_NONE || (path_flag & PATH_RAY_LPE_HOLDOUT)) {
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
