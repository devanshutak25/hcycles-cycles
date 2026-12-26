/* SPDX-FileCopyrightText: 2025 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#ifdef WITH_DLSS

#  include "integrator/denoiser_gpu.h"

struct NVSDK_NGX_Handle;

CCL_NAMESPACE_BEGIN

/* Implementation of denoising API which uses DLSS. */
class DLSSDenoiser : public DenoiserGPU {
 public:
  /* hdCycles: smaller denoised images are not denoised. */
  static constexpr int MIN_DENOISED_SIZE = 32;

  DLSSDenoiser(Device *denoiser_device, const DenoiseParams &params);
  ~DLSSDenoiser();

  /* hdCycles: Ray Reconstruction, or Super Resolution (DenoiseParams::super_resolution). */
  static bool is_device_supported(const DeviceInfo &device, bool super_resolution = false);
  /* hdCycles: NGX can be initialized for this CUDA/OptiX device (see is_device_supported). */
  static bool is_ngx_available(Device *device);

  bool is_initialized() const
  {
    return ngx_initialized_;
  }

 private:
  bool denoise_ensure(DenoiseContext &context) override;

  bool denoise_create_if_needed(DenoiseContext &context) override;

  bool denoise_configure_if_needed(DenoiseContext &context) override;

  bool denoise_filter_color_preprocess(const DenoiseContext &context,
                                       const DenoisePass &pass) override;
  bool denoise_filter_color_postprocess(const DenoiseContext &context,
                                        const DenoisePass &pass) override;

  bool denoise_filter_guiding_preprocess(DenoiseContext &context) override;

  void denoise_color_read(const DenoiseContext &context, const DenoisePass &pass) override;

  bool denoise_run(const DenoiseContext &context, const DenoisePass &pass) override;

  NVSDK_NGX_Handle *handle_ = nullptr;
  /* This denoiser holds a reference on the process-wide NGX init. */
  bool ngx_initialized_ = false;

  struct CUDATexture {
    bool init(Device *device, int width, int height, int num_components);
    void destroy();

    void *array = nullptr;
    uint64_t texture_handle = 0;
    uint64_t surface_handle = 0;
  };
  CUDATexture tex_color_;
  CUDATexture tex_depth_;
  CUDATexture tex_diffuse_albedo_;
  CUDATexture tex_specular_albedo_;
  CUDATexture tex_normal_roughness_;
  CUDATexture tex_motion_;
  CUDATexture tex_specular_motion_;
  CUDATexture tex_specular_hit_distance_;
  CUDATexture tex_output_;
  /* hdCycles: the denoised image Super Resolution upscales (denoise_color_read). */
  device_only_memory<float> sr_input_;

  int last_width_ = 0;
  int last_height_ = 0;
  float last_upscale_factor_ = 0.0f;
  DenoiserQuality last_quality_ = DENOISER_QUALITY_HIGH;
  /* hdCycles: NGX Reset for the next evaluation. */
  bool reset_history_ = true;
  int last_history_id_ = 0;
  /* hdCycles: frame of the last evaluation of a final render frame sequence
   * (DenoiseParams::temporally_stable), INT_MIN for none. */
  int last_frame_ = INT_MIN;
};

CCL_NAMESPACE_END

#endif
