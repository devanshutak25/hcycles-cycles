/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/film/cryptomatte_passes.h"
#include "kernel/film/write.h"

#include "kernel/geom/object.h"

CCL_NAMESPACE_BEGIN

/* Refracted Cryptomatte: a second set of Cryptomatte slots (PASS_CRYPTOMATTE_REFRACT) where
 * glass and transparent surfaces are replaced by what the camera sees through them.
 *
 * The camera path searches for the surface that takes its sample. A surface passes the sample on
 * when its shader allows it (Shader::use_cryptomatte_pass_through, on by default), it has
 * transmission or transparency, and the path goes on through it: a transparent or non-diffuse
 * transmission bounce, any non-diffuse reflection from inside the object (total internal
 * reflection), or with CRYPT_REFRACT_REFLECT any non-diffuse reflection. Any other surface takes
 * the sample, so rough and frosted glass pass like clear glass. A path that ends before such a
 * surface (bounce limit, Russian roulette, volume scattering, the background seen through glass)
 * gives its sample to the last pass-through surface it hit, so coverage never leaks.
 *
 * Each sample weighs the luminance of the path throughput where it is taken (its average with a
 * colored aperture image, which keeps that at 1 for camera rays, and 1 with
 * CRYPT_REFRACT_FLAT_WEIGHT), and every sample adds its weight to the pixel's weight sum,
 * PASS_CRYPTOMATTE_REFRACT_WEIGHT, also one that hits nothing. Reading divides the slots by that
 * sum, so the coverages of a pixel add up to 1 where the camera sees geometry. */

enum CryptoRefractState {
  /* The sample was written, or the path does not take part. */
  CRYPTO_REFRACT_DONE = 0,
  /* No surface has taken the sample yet. */
  CRYPTO_REFRACT_SEARCHING = 1,
  /* A volume scattered the path: the last pass-through surface (or none) takes the sample at the
   * next surface or at the end of the path, where the render buffer is at hand. */
  CRYPTO_REFRACT_STOPPED = 2,
};

ccl_device_inline void film_cryptomatte_refract_init(KernelGlobals kg, IntegratorState state)
{
  if (kernel_data.kernel_features & KERNEL_FEATURE_CRYPTOMATTE_REFRACT) {
    INTEGRATOR_STATE_WRITE(state, path, crypto_refract_state) = CRYPTO_REFRACT_SEARCHING;
    INTEGRATOR_STATE_WRITE(state, path, crypto_refract_object) = OBJECT_NONE;
  }
}

/* A volume scatter event (path_state_next). */
ccl_device_inline void film_cryptomatte_refract_stop(KernelGlobals kg, IntegratorState state)
{
  if ((kernel_data.kernel_features & KERNEL_FEATURE_CRYPTOMATTE_REFRACT) &&
      INTEGRATOR_STATE(state, path, crypto_refract_state) == CRYPTO_REFRACT_SEARCHING)
  {
    INTEGRATOR_STATE_WRITE(state, path, crypto_refract_state) = CRYPTO_REFRACT_STOPPED;
  }
}

ccl_device_inline float film_cryptomatte_refract_sample_weight(KernelGlobals kg,
                                                               ConstIntegratorState state)
{
  if (kernel_data.film.cryptomatte_refract_passes & CRYPT_REFRACT_FLAT_WEIGHT) {
    return 1.0f;
  }
  const Spectrum throughput = INTEGRATOR_STATE(state, path, throughput);
  return fmaxf(kernel_data.cam.aperture_image_color ? average(throughput) :
                                                      spectrum_to_gray(kg, throughput),
               0.0f);
}

/* Writes the sample: its weight to the weight sum and, unless object is OBJECT_NONE, the IDs of
 * the object and shader to the slots. Ends the search. */
ccl_device_inline void film_cryptomatte_refract_write(KernelGlobals kg,
                                                      IntegratorState state,
                                                      ccl_global float *ccl_restrict render_buffer,
                                                      const int object,
                                                      const int shader,
                                                      const float weight)
{
  INTEGRATOR_STATE_WRITE(state, path, crypto_refract_state) = CRYPTO_REFRACT_DONE;

  /* Paths split off for shadow catchers would count twice. */
  if (INTEGRATOR_STATE(state, path, flag) & PATH_RAY_SHADOW_CATCHER_PASS) {
    return;
  }

  ccl_global float *buffer = film_pass_pixel_render_buffer(kg, state, render_buffer);
  film_write_pass_float(buffer + kernel_data.film.pass_cryptomatte_refract_weight, weight);
  if (object == OBJECT_NONE || weight == 0.0f) {
    return;
  }

  const int types = kernel_data.film.cryptomatte_refract_passes;
  const int num_slots = kernel_data.film.cryptomatte_refract_depth * 2;
  ccl_global float *slots = buffer + kernel_data.film.pass_cryptomatte_refract;
  if (types & CRYPT_OBJECT) {
    film_write_cryptomatte_slots(slots, num_slots, object_cryptomatte_id(kg, object), weight);
    slots += num_slots * 2;
  }
  if (types & CRYPT_MATERIAL) {
    film_write_cryptomatte_slots(
        slots, num_slots, kernel_data_fetch(shaders, shader & SHADER_MASK).cryptomatte_id, weight);
    slots += num_slots * 2;
  }
  if (types & CRYPT_ASSET) {
    film_write_cryptomatte_slots(
        slots, num_slots, object_cryptomatte_asset_id(kg, object), weight);
  }
}

/* The sample goes to the last pass-through surface, or to no ID. */
ccl_device_inline void film_cryptomatte_refract_write_last(
    KernelGlobals kg, IntegratorState state, ccl_global float *ccl_restrict render_buffer)
{
  const int object = INTEGRATOR_STATE(state, path, crypto_refract_object);
  film_cryptomatte_refract_write(kg,
                                 state,
                                 render_buffer,
                                 object,
                                 INTEGRATOR_STATE(state, path, crypto_refract_shader),
                                 object != OBJECT_NONE ?
                                     float(INTEGRATOR_STATE(state, path, crypto_refract_weight)) :
                                     film_cryptomatte_refract_sample_weight(kg, state));
}

/* The path ends (integrator_path_terminate). */
ccl_device_inline void film_cryptomatte_refract_path_end(
    KernelGlobals kg, IntegratorState state, ccl_global float *ccl_restrict render_buffer)
{
  if ((kernel_data.kernel_features & KERNEL_FEATURE_CRYPTOMATTE_REFRACT) && render_buffer &&
      INTEGRATOR_STATE(state, path, crypto_refract_state) != CRYPTO_REFRACT_DONE)
  {
    film_cryptomatte_refract_write_last(kg, state, render_buffer);
  }
}

/* A shaded surface hit, before its bounce: a surface that cannot pass the sample on takes it,
 * any other one becomes the last pass-through surface until its bounce decides
 * (film_cryptomatte_refract_bounce). */
ccl_device_inline void film_cryptomatte_refract_surface(KernelGlobals kg,
                                                        IntegratorState state,
                                                        const ccl_private ShaderData *sd,
                                                        ccl_global float *ccl_restrict
                                                            render_buffer)
{
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_CRYPTOMATTE_REFRACT)) {
    return;
  }
  const uint8_t search = INTEGRATOR_STATE(state, path, crypto_refract_state);
  if (search == CRYPTO_REFRACT_DONE) {
    return;
  }
  /* After a volume scatter event, or past a Matte holdout (shaded for light path expressions
   * only), the path ends here for Cryptomatte. */
  if (search == CRYPTO_REFRACT_STOPPED ||
      (INTEGRATOR_STATE(state, path, flag) & PATH_RAY_LPE_HOLDOUT))
  {
    film_cryptomatte_refract_write_last(kg, state, render_buffer);
    return;
  }

  const float weight = film_cryptomatte_refract_sample_weight(kg, state);
  if (kernel_data_fetch(shaders, sd->shader & SHADER_MASK).cryptomatte_pass_through &&
      (sd->runtime_flag & (SR_BSDF_HAS_TRANSMISSION | SR_TRANSPARENT)))
  {
    INTEGRATOR_STATE_WRITE(state, path, crypto_refract_object) = sd->object;
    INTEGRATOR_STATE_WRITE(state, path, crypto_refract_shader) = sd->shader;
    INTEGRATOR_STATE_WRITE(state, path, crypto_refract_weight) = weight;
    return;
  }
  film_cryptomatte_refract_write(kg, state, render_buffer, sd->object, sd->shader, weight);
}

/* The bounce sampled at a pass-through surface: unless it goes on through the surface, the
 * surface takes the sample. */
ccl_device_inline void film_cryptomatte_refract_bounce(KernelGlobals kg,
                                                       IntegratorState state,
                                                       const ccl_private ShaderData *sd,
                                                       const int label,
                                                       ccl_global float *ccl_restrict
                                                           render_buffer)
{
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_CRYPTOMATTE_REFRACT) ||
      INTEGRATOR_STATE(state, path, crypto_refract_state) != CRYPTO_REFRACT_SEARCHING)
  {
    return;
  }
  const bool reflect_passes = (sd->runtime_flag & SR_BACKFACING) ||
                              (kernel_data.film.cryptomatte_refract_passes &
                               CRYPT_REFRACT_REFLECT);
  const bool passes = (label & LABEL_TRANSPARENT) ||
                      ((label & LABEL_TRANSMIT) && !(label & LABEL_DIFFUSE)) ||
                      ((label & LABEL_REFLECT) && !(label & LABEL_DIFFUSE) && reflect_passes);
  if (!passes) {
    film_cryptomatte_refract_write_last(kg, state, render_buffer);
  }
}

CCL_NAMESPACE_END
