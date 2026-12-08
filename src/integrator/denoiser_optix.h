/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#ifdef WITH_OPTIX

#  include "integrator/denoiser_gpu.h"

#  include "device/optix/util.h"

CCL_NAMESPACE_BEGIN

/* Implementation of denoising API which uses the OptiX denoiser. */
class OptiXDenoiser : public DenoiserGPU {
 public:
  OptiXDenoiser(Device *denoiser_device, const DenoiseParams &params);
  ~OptiXDenoiser();

  virtual bool denoise_buffer(const BufferParams &buffer_params,
                              const BufferParams &denoised_buffer_params,
                              RenderBuffers *render_buffers,
                              int num_samples,
                              bool allow_inplace_modification,
                              float2 pixel_jitter) override;

  static bool is_device_supported(const DeviceInfo &device);

 private:
  /* Set fake albedo pixels in the albedo guiding pass storage.
   * After this point only passes which do not need albedo for denoising can be processed. */
  bool denoise_filter_guiding_set_fake_albedo(const DenoiseContext &context);

  /* Create OptiX denoiser descriptor if needed.
   * Will do nothing if the current OptiX descriptor is usable for the given parameters.
   * If the OptiX denoiser descriptor did re-allocate here it is left unconfigured. */
  virtual bool denoise_create_if_needed(DenoiseContext &context) override;

  /* Configure existing OptiX denoiser descriptor for the use for the given task. */
  virtual bool denoise_configure_if_needed(DenoiseContext &context) override;

  /* Run configured denoiser. */
  virtual bool denoise_run(const DenoiseContext &context, const DenoisePass &pass) override;

  OptixDenoiser optix_denoiser_ = nullptr;

  /* Configuration size, as provided to `optixDenoiserSetup`.
   * If the `optixDenoiserSetup()` was never used on the current `optix_denoiser` the
   * `is_configured` will be false. */
  bool is_configured_ = false;
  int2 configured_size_ = make_int2(0, 0);

  /* OptiX denoiser state and scratch buffers, stored in a single memory buffer.
   * The memory layout goes as following: [denoiser state][scratch buffer]. */
  device_only_memory<unsigned char> state_;
  OptixDenoiserSizes sizes_ = {};

  bool use_pass_albedo_ = false;
  bool use_pass_normal_ = false;
  bool use_pass_motion_ = false;
  bool use_upscale_model_ = false;

  /* hdCycles: temporal denoising of frame sequences (DenoiseParams::frame). Two slots of the
   * denoised beauty (RGB, w * h * 3 floats): the frame before, and the one denoised now. */
  struct History {
    explicit History(Device *device)
        : pixels(device, "__denoiser_history", true), guide(device, "__denoiser_guide", true)
    {
    }
    device_only_memory<float> pixels;
    /* The model's internal guide layer of that frame, when a temporal invoke wrote it. */
    device_only_memory<unsigned char> guide;
    bool guide_valid = false;
    int frame = INT_MIN;
    int history_id = 0;
    int2 size = make_int2(0, 0);
  };
  History history_[2] = {History(denoiser_device_), History(denoiser_device_)};
  /* The slot of the previous frame, -1 when there is none, and the slot this denoise stores its
   * beauty in, -1 to store none. Set per denoise_buffer(). */
  int history_prev_ = -1;
  int history_store_ = -1;
  /* Internal guide layers of temporal invokes without history (other passes): previous, output. */
  device_only_memory<unsigned char> guide_scratch_;
};

CCL_NAMESPACE_END

#endif
