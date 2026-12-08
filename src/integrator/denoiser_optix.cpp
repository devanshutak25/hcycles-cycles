/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#ifdef WITH_OPTIX

#  include "integrator/denoiser_optix.h"
#  include "integrator/pass_accessor_gpu.h"

#  include "device/optix/device_impl.h"
#  include "device/optix/queue.h"

#  include <optix_denoiser_tiling.h>

CCL_NAMESPACE_BEGIN

OptiXDenoiser::OptiXDenoiser(Device *denoiser_device, const DenoiseParams &params)
    : DenoiserGPU(denoiser_device, params),
      state_(denoiser_device, "__denoiser_state", true),
      guide_scratch_(denoiser_device, "__denoiser_guide_scratch", true)
{
}

OptiXDenoiser::~OptiXDenoiser()
{
  /* It is important that the OptixDenoiser handle is destroyed before the OptixDeviceContext
   * handle, which is guaranteed since the local denoising device owning the OptiX device context
   * is deleted as part of the Denoiser class destructor call after this. */
  if (optix_denoiser_ != nullptr) {
    optixDenoiserDestroy(optix_denoiser_);
  }
}

bool OptiXDenoiser::is_device_supported(const DeviceInfo &device)
{
  if (device.type == DEVICE_OPTIX) {
    return device.denoisers & DENOISER_OPTIX;
  }
  return false;
}

bool OptiXDenoiser::denoise_buffer(const BufferParams &buffer_params,
                                   const BufferParams &denoised_buffer_params,
                                   RenderBuffers *render_buffers,
                                   const int num_samples,
                                   const bool allow_inplace_modification,
                                   const float2 pixel_jitter)
{
  OptiXDevice *const optix_device = static_cast<OptiXDevice *>(denoiser_device_);
  const CUDAContextScope scope(optix_device);

  /* hdCycles: temporal denoising of a frame sequence, with the denoised beauty of the frame
   * before as the previous output. Blender's DenoiserPipeline passes its own previous output in
   * the render buffer instead. */
  history_prev_ = -1;
  history_store_ = -1;
  if (!params_.temporally_stable ||
      buffer_params.get_pass_offset(PASS_DENOISING_PREVIOUS) != PASS_UNUSED)
  {
    return DenoiserGPU::denoise_buffer(buffer_params,
                                       denoised_buffer_params,
                                       render_buffers,
                                       num_samples,
                                       allow_inplace_modification,
                                       pixel_jitter);
  }

  const int2 size = make_int2(denoised_buffer_params.width, denoised_buffer_params.height);
  /* No frame (a render denoised from the tile files): no history. */
  const bool have_frame = params_.frame != INT_MIN;
  for (int i = 0; i < 2 && have_frame; i++) {
    const History &slot = history_[i];
    if (slot.frame == params_.frame - 1 && slot.history_id == params_.history_id &&
        slot.size == size)
    {
      history_prev_ = i;
    }
  }
  /* The temporal model needs the flow (the motion pass) and works at the render size. Without the
   * frame before (the first frame, a cut, a frame gap or a new size) this is the spatial denoise,
   * whose result starts the history. */
  const bool use_temporal = history_prev_ != -1 &&
                            buffer_params.get_pass_offset(PASS_MOTION) != PASS_UNUSED &&
                            params_.passes != DENOISER_PASS_NONE &&
                            params_.upscale_factor == 1.0f;
  if (!use_temporal) {
    history_prev_ = -1;
  }
  if (have_frame) {
    history_store_ = history_prev_ == 0 ? 1 : 0;
    History &store = history_[history_store_];
    store.frame = INT_MIN;
    store.pixels.alloc_to_device(size_t(size.x) * size.y * 3);
  }
  LOG_DEBUG << "OptiX denoiser frame " << params_.frame
            << (use_temporal ? ": temporal" : ": no previous frame, spatial");

  /* Without the history the context sees the spatial denoiser's parameters. */
  params_.temporally_stable = use_temporal;
  const bool result = DenoiserGPU::denoise_buffer(buffer_params,
                                                  denoised_buffer_params,
                                                  render_buffers,
                                                  num_samples,
                                                  allow_inplace_modification,
                                                  pixel_jitter);
  params_.temporally_stable = true;

  /* Cleared by denoise_run() when it could not store the beauty. */
  if (result && history_store_ != -1) {
    History &store = history_[history_store_];
    store.frame = params_.frame;
    store.history_id = params_.history_id;
    store.size = size;
  }
  return result;
}

bool OptiXDenoiser::denoise_create_if_needed(DenoiseContext &context)
{
  const bool use_pass_albedo = (context.denoise_params.passes & DENOISER_PASS_ALBEDO) != 0;
  const bool use_pass_normal = (context.denoise_params.passes & DENOISER_PASS_NORMAL) != 0;
  const bool use_pass_motion = context.denoise_params.temporally_stable &&
                               context.guiding_params.pass_flow != PASS_UNUSED;
  const bool use_upscale_model = context.denoise_params.upscale_factor == 2.0f;

  const bool recreate_denoiser = (optix_denoiser_ == nullptr) ||
                                 (use_pass_albedo_ != use_pass_albedo) ||
                                 (use_pass_normal_ != use_pass_normal) ||
                                 (use_pass_motion_ != use_pass_motion) ||
                                 (use_upscale_model_ != use_upscale_model);
  if (!recreate_denoiser) {
    return true;
  }

  /* Destroy existing handle before creating new one. */
  if (optix_denoiser_) {
    optixDenoiserDestroy(optix_denoiser_);
  }

  /* Create OptiX denoiser handle on demand when it is first used. */
  OptixDenoiserModelKind model;
  if (use_pass_motion) {
    if (use_upscale_model) {
      model = OPTIX_DENOISER_MODEL_KIND_TEMPORAL_UPSCALE2X;
    }
    else {
      model = OPTIX_DENOISER_MODEL_KIND_TEMPORAL;
    }
  }
  else {
    if (use_upscale_model) {
      model = OPTIX_DENOISER_MODEL_KIND_UPSCALE2X;
    }
    else {
      model = OPTIX_DENOISER_MODEL_KIND_AOV;
    }
  }

  OptixDenoiserOptions denoiser_options = {};
  denoiser_options.guideAlbedo = use_pass_albedo;
  denoiser_options.guideNormal = use_pass_normal;
  denoiser_options.denoiseAlpha = OPTIX_DENOISER_ALPHA_MODE_COPY;

  const OptixResult result = optixDenoiserCreate(
      static_cast<OptiXDevice *>(denoiser_device_)->context,
      model,
      &denoiser_options,
      &optix_denoiser_);

  if (result != OPTIX_SUCCESS) {
    set_error("Failed to create OptiX denoiser");
    return false;
  }

  /* OptiX denoiser handle was created with the requested number of input passes. */
  use_pass_albedo_ = use_pass_albedo;
  use_pass_normal_ = use_pass_normal;
  use_pass_motion_ = use_pass_motion;
  use_upscale_model_ = use_upscale_model;

  /* OptiX denoiser has been created, but it needs configuration. */
  is_configured_ = false;

  return true;
}

bool OptiXDenoiser::denoise_configure_if_needed(DenoiseContext &context)
{
  /* Limit maximum tile size denoiser can be invoked with. */
  const int2 tile_size = make_int2(min(context.buffer_params.width, 4096),
                                   min(context.buffer_params.height, 4096));

  if (is_configured_ && (configured_size_.x == tile_size.x && configured_size_.y == tile_size.y)) {
    return true;
  }

  optix_device_assert(
      denoiser_device_,
      optixDenoiserComputeMemoryResources(optix_denoiser_, tile_size.x, tile_size.y, &sizes_));

  const bool tiled = tile_size.x < context.buffer_params.width ||
                     tile_size.y < context.buffer_params.height;

  /* Allocate denoiser state if tile size has changed since last setup. */
  state_.device = denoiser_device_;
  state_.alloc_to_device(sizes_.stateSizeInBytes + sizes_.withOverlapScratchSizeInBytes);

  /* Initialize denoiser state for the current tile size. */
  const OptixResult result = optixDenoiserSetup(
      optix_denoiser_,
      0, /* Work around bug in r495 drivers that causes artifacts when denoiser setup is called
          * on a stream that is not the default stream. */
      tile_size.x + (tiled ? sizes_.overlapWindowSizeInPixels * 2 : 0),
      tile_size.y + (tiled ? sizes_.overlapWindowSizeInPixels * 2 : 0),
      state_.device_pointer,
      sizes_.stateSizeInBytes,
      state_.device_pointer + sizes_.stateSizeInBytes,
      sizes_.withOverlapScratchSizeInBytes);
  if (result != OPTIX_SUCCESS) {
    set_error("Failed to set up OptiX denoiser");
    return false;
  }

  cuda_device_assert(denoiser_device_, cuCtxSynchronize());

  is_configured_ = true;
  configured_size_ = tile_size;

  return true;
}

bool OptiXDenoiser::denoise_run(const DenoiseContext &context, const DenoisePass &pass)
{
  /* Set up input and output layer information. */
  OptixImage2D color_layer = {0};
  OptixImage2D albedo_layer = {0};
  OptixImage2D normal_layer = {0};
  OptixImage2D flow_layer = {0};

  OptixImage2D output_layer = {0};
  OptixImage2D prev_output_layer = {0};

  /* Color pass. */
  {
    const int pass_denoised = pass.denoised_offset;
    const int64_t pass_stride_in_bytes = context.buffer_params.pass_stride * sizeof(float);

    color_layer.data = context.render_buffers->buffer.device_pointer +
                       pass_denoised * sizeof(float);
    color_layer.width = context.buffer_params.width;
    color_layer.height = context.buffer_params.height;
    color_layer.rowStrideInBytes = pass_stride_in_bytes * context.buffer_params.stride;
    color_layer.pixelStrideInBytes = pass_stride_in_bytes;
    color_layer.format = pass.num_components > 3 && use_upscale_model_ ?
                             OPTIX_PIXEL_FORMAT_FLOAT4 :
                             OPTIX_PIXEL_FORMAT_FLOAT3;
  }

  /* Previous output. */
  if (use_pass_motion_ && history_prev_ != -1) {
    prev_output_layer.data = history_[history_prev_].pixels.device_pointer;
    prev_output_layer.width = context.denoised_buffer_params.width;
    prev_output_layer.height = context.denoised_buffer_params.height;
    prev_output_layer.rowStrideInBytes = sizeof(float) * 3 * context.denoised_buffer_params.width;
    prev_output_layer.pixelStrideInBytes = sizeof(float) * 3;
    prev_output_layer.format = OPTIX_PIXEL_FORMAT_FLOAT3;
  }
  else if (use_pass_motion_ && context.prev_output.offset != PASS_UNUSED) {
    const int64_t pass_stride_in_bytes = context.prev_output.pass_stride * sizeof(float);

    prev_output_layer.data = context.prev_output.device_pointer +
                             context.prev_output.offset * sizeof(float);
    prev_output_layer.width = context.denoised_buffer_params.width;
    prev_output_layer.height = context.denoised_buffer_params.height;
    prev_output_layer.rowStrideInBytes = pass_stride_in_bytes * context.prev_output.stride;
    prev_output_layer.pixelStrideInBytes = pass_stride_in_bytes;
    prev_output_layer.format = OPTIX_PIXEL_FORMAT_FLOAT3;
  }

  /* Optional albedo and color passes. */
  const device_ptr d_guiding_buffer = context.guiding_params.device_pointer;
  const int64_t pixel_stride_in_bytes = context.guiding_params.pass_stride * sizeof(float);
  const int64_t row_stride_in_bytes = context.guiding_params.stride * pixel_stride_in_bytes;

  if (use_pass_albedo_) {
    albedo_layer.data = d_guiding_buffer + context.guiding_params.pass_albedo * sizeof(float);
    albedo_layer.width = context.buffer_params.width;
    albedo_layer.height = context.buffer_params.height;
    albedo_layer.rowStrideInBytes = row_stride_in_bytes;
    albedo_layer.pixelStrideInBytes = pixel_stride_in_bytes;
    albedo_layer.format = OPTIX_PIXEL_FORMAT_FLOAT3;
  }

  if (use_pass_normal_) {
    normal_layer.data = d_guiding_buffer + context.guiding_params.pass_normal * sizeof(float);
    normal_layer.width = context.buffer_params.width;
    normal_layer.height = context.buffer_params.height;
    normal_layer.rowStrideInBytes = row_stride_in_bytes;
    normal_layer.pixelStrideInBytes = pixel_stride_in_bytes;
    normal_layer.format = OPTIX_PIXEL_FORMAT_FLOAT3;
  }

  if (use_pass_motion_) {
    flow_layer.data = d_guiding_buffer + context.guiding_params.pass_flow * sizeof(float);
    flow_layer.width = context.buffer_params.width;
    flow_layer.height = context.buffer_params.height;
    flow_layer.rowStrideInBytes = row_stride_in_bytes;
    flow_layer.pixelStrideInBytes = pixel_stride_in_bytes;
    flow_layer.format = OPTIX_PIXEL_FORMAT_FLOAT2;
  }

  /* Denoise in-place of the noisy input in the render buffers.
   * TODO: This is not valid for alpha with OPTIX_DENOISER_MODEL_KIND_UPSCALE2X +
   * OPTIX_DENOISER_ALPHA_MODE_COPY, since concurrent alpha reads/writes overlap. */
  {
    output_layer = color_layer;
    output_layer.width = context.denoised_buffer_params.width;
    output_layer.height = context.denoised_buffer_params.height;
    output_layer.rowStrideInBytes = output_layer.pixelStrideInBytes *
                                    context.denoised_buffer_params.stride;
  }

  OptixDenoiserGuideLayer guide_layers = {};
  guide_layers.albedo = albedo_layer;
  guide_layers.normal = normal_layer;
  guide_layers.flow = flow_layer;

  OptixDenoiserLayer image_layers = {};
  image_layers.input = color_layer;
  image_layers.previousOutput = prev_output_layer;
  image_layers.output = output_layer;

  /* Finally run denoising. */
  OptixDenoiserParams params = {}; /* All parameters are disabled/zero. */
  /* hdCycles: the previous output is valid (OptiX ignores it at 0). */
  params.temporalModeUsePreviousLayers = use_pass_motion_ && prev_output_layer.data != 0;

  /* hdCycles: the history holds the beauty. Other passes of a temporal frame (light groups,
   * shadow catcher) get the first frame's inputs: their own noisy image, no previous layers. */
  const bool beauty = pass.type == PASS_COMBINED && !pass.is_lightgroup;
  if (use_pass_motion_ && history_prev_ != -1 && !beauty) {
    prev_output_layer = color_layer;
    params.temporalModeUsePreviousLayers = 0;
  }

  /* hdCycles: the temporal models' internal guide layers (OptiX 8: required in temporal modes),
   * the beauty's kept with the history. A previous one not written by a temporal invoke is zero
   * and not used. */
  const size_t guide_pixel_size = sizes_.internalGuideLayerPixelSizeInBytes;
  if (use_pass_motion_ && guide_pixel_size > 0) {
    const BufferParams &denoised = context.denoised_buffer_params;
    const size_t guide_size = guide_pixel_size * denoised.width * denoised.height;
    const CUstream stream = static_cast<OptiXDeviceQueue *>(denoiser_queue_.get())->stream();
    device_ptr prev_guide, output_guide;
    if (beauty && history_prev_ != -1 && history_store_ != -1) {
      History &prev = history_[history_prev_];
      History &store = history_[history_store_];
      if (!prev.guide_valid || prev.guide.memory_size() != guide_size) {
        prev.guide.alloc_to_device(guide_size);
        cuda_device_assert(denoiser_device_,
                           cuMemsetD8Async(prev.guide.device_pointer, 0, guide_size, stream));
        params.temporalModeUsePreviousLayers = 0;
      }
      store.guide.alloc_to_device(guide_size);
      store.guide_valid = true;
      prev_guide = prev.guide.device_pointer;
      output_guide = store.guide.device_pointer;
    }
    else {
      guide_scratch_.alloc_to_device(guide_size * 2);
      cuda_device_assert(denoiser_device_,
                         cuMemsetD8Async(guide_scratch_.device_pointer, 0, guide_size, stream));
      params.temporalModeUsePreviousLayers = 0;
      prev_guide = guide_scratch_.device_pointer;
      output_guide = guide_scratch_.device_pointer + guide_size;
    }
    for (auto [layer, data] : {std::pair(&guide_layers.previousOutputInternalGuideLayer, prev_guide),
                               std::pair(&guide_layers.outputInternalGuideLayer, output_guide)})
    {
      layer->data = data;
      layer->width = denoised.width;
      layer->height = denoised.height;
      layer->pixelStrideInBytes = guide_pixel_size;
      layer->rowStrideInBytes = guide_pixel_size * denoised.width;
      layer->format = OPTIX_PIXEL_FORMAT_INTERNAL_GUIDE_LAYER;
    }
  }
  else if (history_store_ != -1 && beauty) {
    history_[history_store_].guide_valid = false;
  }

  optix_device_assert(denoiser_device_,
                      optixUtilDenoiserInvokeTiled(
                          optix_denoiser_,
                          static_cast<OptiXDeviceQueue *>(denoiser_queue_.get())->stream(),
                          &params,
                          state_.device_pointer,
                          sizes_.stateSizeInBytes,
                          &guide_layers,
                          &image_layers,
                          1,
                          state_.device_pointer + sizes_.stateSizeInBytes,
                          sizes_.withOverlapScratchSizeInBytes,
                          sizes_.overlapWindowSizeInPixels,
                          configured_size_.x,
                          configured_size_.y));

  /* hdCycles: the denoised beauty (before the sample scaling of the postprocess) is the next
   * frame's previous output. One 12 byte row per pixel: the buffer has no row padding. */
  if (history_store_ != -1 && pass.type == PASS_COMBINED && !pass.is_lightgroup) {
    const BufferParams &denoised = context.denoised_buffer_params;
    if (denoised.stride != denoised.width) {
      history_store_ = -1;
      return true;
    }
    History &store = history_[history_store_];
    CUDA_MEMCPY2D copy = {};
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice = output_layer.data;
    copy.srcPitch = output_layer.pixelStrideInBytes;
    copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.dstDevice = store.pixels.device_pointer;
    copy.dstPitch = sizeof(float) * 3;
    copy.WidthInBytes = sizeof(float) * 3;
    copy.Height = size_t(denoised.width) * denoised.height;
    cuda_device_assert(
        denoiser_device_,
        cuMemcpy2DAsync(&copy, static_cast<OptiXDeviceQueue *>(denoiser_queue_.get())->stream()));

    /* The spatial denoiser works on the image upside down (denoise_filter_color_flip_y). */
    if (!context.denoise_params.temporally_stable) {
      const int zero = 0;
      const int pass_stride = 3;
      const DeviceKernelArguments args(&store.pixels.device_pointer,
                                       &zero,
                                       &zero,
                                       &denoised.width,
                                       &denoised.height,
                                       &zero,
                                       &denoised.width,
                                       &pass_stride,
                                       &zero,
                                       &pass_stride);
      if (!denoiser_queue_->enqueue(
              DEVICE_KERNEL_FILTER_COLOR_FLIP_Y, denoised.width * denoised.height / 2, args))
      {
        return false;
      }
    }
  }

  return true;
}

CCL_NAMESPACE_END

#endif
