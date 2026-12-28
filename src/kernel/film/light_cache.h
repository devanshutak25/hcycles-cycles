/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/film/write.h"

#include "util/atomic.h"
#include "util/hash.h"

CCL_NAMESPACE_BEGIN

/* Light candidates cache (PASS_LIGHT_CACHE). For up to seven lights per pixel it learns the ratio
 * of what the shadow ray of a picked light candidate delivered to the candidate's resampling
 * target. The target of later candidates is scaled by it, so that lights which are hidden, or
 * dimmer than their emission estimate (textures), are picked less often. The target only shapes
 * the pick and stays positive, every sample remains unbiased.
 *
 * Reproducible: shading reads a copy that is frozen while a batch of samples renders, shadow rays
 * add to integer accumulators (the order of the additions does not matter), and a per-pixel fold
 * kernel merges both between batches. The render scheduler ends the batches at the fold samples
 * (PathTrace::light_cache_fold).
 *
 * Sixteen 32-bit words per pixel, all zero is an empty cache:
 * - 0-6: slots. Key of the light in the low 16 bits (light_cache_key, 0 for an empty slot), the
 *   learned ratio in the next 8 bits (light_cache_ratio_decode) and the number of shadow rays it
 *   learned from in the high 8 bits (saturating).
 * - 7-13: accumulator of each slot: shadow rays in the high 12 bits, the sum of their ratios in
 *   LIGHT_CACHE_SAMPLE_ONE units in the low 20 bits.
 * - 14-15: lights without a slot, one per key parity: the maximum of (random 16 bits, key), which
 *   picks such a light in proportion to its shadow rays. The fold gives it a slot. */

#define LIGHT_CACHE_SLOTS 7
#define LIGHT_CACHE_ACCUMULATOR LIGHT_CACHE_SLOTS
#define LIGHT_CACHE_PROBE (2 * LIGHT_CACHE_SLOTS)
#define LIGHT_CACHE_SAMPLE_ONE 32.0f
#define LIGHT_CACHE_SAMPLE_MAX 255.0f
#define LIGHT_CACHE_COUNT_SHIFT 20u
#define LIGHT_CACHE_SUM_MASK 0xFFFFFu
/* Encoded ratio 1, a slot that changes nothing. */
#define LIGHT_CACHE_RATIO_ONE 192u
/* Weight of the learned ratio against a new batch, in shadow rays. */
#define LIGHT_CACHE_HISTORY 64.0f
/* Smallest target scale, keeps every light that can contribute in the support of the pick. */
#define LIGHT_CACHE_MIN_RATIO 0.05f
/* Shadow rays of ratio 1 mixed into the learned ratio, so that a light which the first shadow
 * rays happened to miss is not starved: an underestimated target is what makes resampling noisy.
 * Tuned on textured and hidden lights (2 against 1, 4, 8 and 16). */
#define LIGHT_CACHE_PRIOR 2.0f

/* Ratio of 8 bits: 0 is 0, otherwise 2^((q - 192) / 32), 1 / 64 to 3.9 in steps of 2 %. */
ccl_device_inline float light_cache_ratio_decode(const uint q)
{
  return (q == 0) ? 0.0f : exp2f((float(q) - float(LIGHT_CACHE_RATIO_ONE)) * (1.0f / 32.0f));
}

ccl_device_inline uint light_cache_ratio_encode(const float ratio)
{
  const float q = float(LIGHT_CACHE_RATIO_ONE) + 32.0f * log2f(fmaxf(ratio, 1e-6f));
  return (q < 0.5f) ? 0u : uint(fminf(q + 0.5f, 255.0f));
}

/* Target scale of a slot. */
ccl_device_inline float light_cache_slot_scale(const uint slot)
{
  const float num = float(slot >> 24);
  const float ratio = light_cache_ratio_decode((slot >> 16) & 0xFFu);
  return fmaxf((ratio * num + LIGHT_CACHE_PRIOR) / (num + LIGHT_CACHE_PRIOR),
               LIGHT_CACHE_MIN_RATIO);
}

/* 16-bit key of a light, never 0. Mesh light triangles share the key of their object. Distinct
 * lights may share a key: that only makes the target less sharp. */
ccl_device_inline uint light_cache_key(const ccl_private LightSample *ls)
{
  const uint id = (ls->type == LIGHT_TRIANGLE) ? (uint(ls->object) | 0x80000000u) :
                                                  uint(ls->prim);
  return hash_uint(id) % 0xFFFFu + 1u;
}

ccl_device_inline ccl_global uint *light_cache_pixel(KernelGlobals kg,
                                                     ConstIntegratorState state,
                                                     ccl_global float *ccl_restrict render_buffer)
{
  return (ccl_global uint *)(film_pass_pixel_render_buffer(kg, state, render_buffer) +
                             kernel_data.film.pass_light_cache);
}

/* In spatial mode the last slot and its accumulator hold frozen and pending geometry.
 * The fold marks pixels with a left neighbor using the actual buffer stride, even for crops.
 * No shading thread reads another pixel's pending data. */
#define LIGHT_CACHE_GEOMETRY (LIGHT_CACHE_SLOTS - 1)
#define LIGHT_CACHE_HAS_LEFT (1u << 30)
#define LIGHT_CACHE_INVALID (1u << 31)

ccl_device_inline int light_cache_slots(KernelGlobals kg)
{
  return kernel_data.integrator.pad_volume_light_candidates1 ? LIGHT_CACHE_GEOMETRY :
                                                              LIGHT_CACHE_SLOTS;
}

ccl_device_inline uint light_cache_normal_component(const float n)
{
  return uint(clamp(n * 15.5f + 16.0f, 0.0f, 31.0f));
}

ccl_device_inline bool light_cache_compatible(const uint a, const uint b)
{
  if (!a || !b || ((a | b) & LIGHT_CACHE_INVALID)) {
    return false;
  }
  /* Positive float exponent and seven mantissa bits. Allow up to two depth bins. */
  if (abs(int(a & 0x7fffu) - int(b & 0x7fffu)) > 2) {
    return false;
  }
  int distance_squared = 0;
  for (int shift = 15; shift < 30; shift += 5) {
    const int delta = int((a >> shift) & 31u) - int((b >> shift) & 31u);
    distance_squared += delta * delta;
  }
  return distance_squared <= 4;
}

ccl_device_inline const ccl_global uint *light_cache_neighbor(KernelGlobals kg,
                                                             ConstIntegratorState state,
                                                             const ccl_private ShaderData *sd,
                                                             ccl_global uint *cache)
{
  const bool eligible = (INTEGRATOR_STATE(state, path, visibility) & PATH_RAY_VISIBILITY_CAMERA) &&
                        !INTEGRATOR_STATE(state, path, transparent_bounce) &&
                        !(sd->object_flag & (SD_OBJECT_MOTION | SD_OBJECT_HAS_VERTEX_MOTION)) &&
                        !(sd->runtime_flag & (SR_TRANSPARENT | SR_BSDF_HAS_TRANSMISSION |
                                              SR_HOLDOUT | SR_RAY_PORTAL)) &&
                        sd->ray_length > 0.0f && sd->ray_length < FLT_MAX;
  const uint geometry = eligible ? (__float_as_uint(sd->ray_length) >> 16) |
                                       (light_cache_normal_component(sd->N.x) << 15) |
                                       (light_cache_normal_component(sd->N.y) << 20) |
                                       (light_cache_normal_component(sd->N.z) << 25) :
                                   LIGHT_CACHE_INVALID;
  /* Deterministic representative even with concurrent samples. Ineligible hits veto sharing. */
  atomic_fetch_and_max_uint32(&cache[LIGHT_CACHE_ACCUMULATOR + LIGHT_CACHE_GEOMETRY], geometry);
  const uint local_geometry = cache[LIGHT_CACHE_GEOMETRY];
  if (!eligible || !(local_geometry & LIGHT_CACHE_HAS_LEFT) ||
      !light_cache_compatible(geometry, local_geometry))
  {
    return nullptr;
  }
  const ccl_global uint *left = cache - kernel_data.film.pass_stride;
  return light_cache_compatible(geometry, left[LIGHT_CACHE_GEOMETRY]) ? left : nullptr;
}

/* A trained local estimate always wins. An untrained probe is still a miss. */
ccl_device_inline float light_cache_target_scale(const ccl_global uint *cache,
                                                const ccl_global uint *neighbor,
                                                const int slots,
                                                const uint key)
{
  for (int i = 0; i < slots; i++) {
    const uint slot = cache[i];
    if ((slot & 0xFFFFu) == key && (slot >> 24)) {
      return light_cache_slot_scale(slot);
    }
  }
  if (neighbor) {
    for (int i = 0; i < slots; i++) {
      const uint slot = neighbor[i];
      if ((slot & 0xFFFFu) == key && (slot >> 24)) {
        return 0.5f * (1.0f + light_cache_slot_scale(slot));
      }
    }
  }
  return 1.0f;
}

/* Learn from a finished shadow ray of a light candidate: `ratio` is its contribution divided by
 * the candidate's target (0 when blocked). */
ccl_device_inline void film_write_light_cache(KernelGlobals kg,
                                              ConstIntegratorShadowState state,
                                              ccl_global float *ccl_restrict render_buffer,
                                              const float ratio)
{
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_LIGHT_CACHE)) {
    return;
  }
  const uint key = INTEGRATOR_STATE(state, shadow_path, light_cache_key);
  if (key == 0) {
    return;
  }
  ccl_global uint *cache = (ccl_global uint *)(film_pass_pixel_render_buffer_shadow(
                                                   kg, state, render_buffer) +
                                               kernel_data.film.pass_light_cache);

  for (int i = 0; i < light_cache_slots(kg); i++) {
    if ((cache[i] & 0xFFFFu) == key) {
      const uint quantized = (ratio > 0.0f) ? uint(fminf(ratio * LIGHT_CACHE_SAMPLE_ONE + 0.5f,
                                                         LIGHT_CACHE_SAMPLE_MAX)) :
                                              0u;
      /* shortcut: the 12-bit count overflows after 4095 shadow rays of one light between two
       * folds, at most one per sample with the fold every 64 samples; only the viewport with
       * an interactive denoiser, which ignores the batch limit, could get there. */
      atomic_fetch_and_add_uint32(&cache[LIGHT_CACHE_ACCUMULATOR + i],
                                  (1u << LIGHT_CACHE_COUNT_SHIFT) + quantized);
      return;
    }
  }

  const uint random = hash_uint2(INTEGRATOR_STATE(state, shadow_path, rng_pixel),
                                 INTEGRATOR_STATE(state, shadow_path, sample)) >>
                      16;
  atomic_fetch_and_max_uint32(&cache[LIGHT_CACHE_PROBE + (key & 1u)], (random << 16) | key);
}

/* Between batches: merge the accumulators into the learned ratios and give the lights seen
 * without a slot the slots that change their target the least. */
ccl_device void film_light_cache_fold(KernelGlobals kg,
                                      ccl_global float *render_buffer,
                                      const int x,
                                      const int y,
                                      const int offset,
                                      const int stride)
{
  if (kernel_data.film.pass_light_cache == PASS_UNUSED) {
    return;
  }
  ccl_global uint *cache = (ccl_global uint *)(film_pass_pixel_render_buffer(
                                                   kg, x, y, offset, stride, render_buffer) +
                                               kernel_data.film.pass_light_cache);

  if (kernel_data.integrator.pad_volume_light_candidates1) {
    const int pending = LIGHT_CACHE_ACCUMULATOR + LIGHT_CACHE_GEOMETRY;
    const bool has_left = (offset + x + y * stride) % stride != 0;
    const uint geometry = cache[pending];
    cache[LIGHT_CACHE_GEOMETRY] = geometry && has_left ? geometry | LIGHT_CACHE_HAS_LEFT :
                                                         geometry;
    cache[pending] = 0;
  }

  float usefulness[LIGHT_CACHE_SLOTS];
  for (int i = 0; i < light_cache_slots(kg); i++) {
    uint slot = cache[i];
    const uint acc = cache[LIGHT_CACHE_ACCUMULATOR + i];
    if (acc != 0) {
      cache[LIGHT_CACHE_ACCUMULATOR + i] = 0;
      const uint num = acc >> LIGHT_CACHE_COUNT_SHIFT;
      const float sum = float(acc & LIGHT_CACHE_SUM_MASK) * (1.0f / LIGHT_CACHE_SAMPLE_ONE);
      const uint old_num = slot >> 24;
      const float weight = fminf(float(old_num), LIGHT_CACHE_HISTORY);
      const float ratio = (light_cache_ratio_decode((slot >> 16) & 0xFFu) * weight + sum) /
                          (weight + float(num));
      slot = (slot & 0xFFFFu) | (light_cache_ratio_encode(ratio) << 16) |
             (min(old_num + num, 255u) << 24);
      cache[i] = slot;
    }
    /* How much the slot changes the target: an empty slot or a ratio of 1 not at all. */
    usefulness[i] = (slot == 0) ? -1.0f : fabsf(log2f(light_cache_slot_scale(slot)));
  }

  for (int probe = 0; probe < 2; probe++) {
    const uint key = cache[LIGHT_CACHE_PROBE + probe] & 0xFFFFu;
    if (key == 0) {
      continue;
    }
    cache[LIGHT_CACHE_PROBE + probe] = 0;
    int slot = 0;
    for (int i = 1; i < light_cache_slots(kg); i++) {
      if (usefulness[i] < usefulness[slot]) {
        slot = i;
      }
    }
    cache[slot] = key | (LIGHT_CACHE_RATIO_ONE << 16);
    usefulness[slot] = FLT_MAX;
  }
}

CCL_NAMESPACE_END
