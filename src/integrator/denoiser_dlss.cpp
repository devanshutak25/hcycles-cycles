/* SPDX-FileCopyrightText: 2025 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#ifdef WITH_DLSS

#  include <cstdlib>
#  include <cstring>
#  include <vector>

#  include "integrator/denoiser_dlss.h"
#  include "integrator/pass_accessor_gpu.h"

#  include "session/buffers.h"

#  include "device/cuda/device_impl.h"

#  include "util/path.h"
#  include "util/thread.h"
#  include "util/version.h"

#  define NVSDK_NGX_HEADER_ONLY
#  include <nvsdk_ngx.h>
#  include <nvsdk_ngx_defs.h>
#  include <nvsdk_ngx_defs_dlssd.h>

CCL_NAMESPACE_BEGIN

/* hdCycles' own NGX project id: a random GUID generated once for hdCycles, never change it. Used
 * with NVSDK_NGX_ENGINE_TYPE_CUSTOM instead of an NVIDIA-issued application id (Blender's id
 * belongs to Blender; DLSS Programming Guide section 5.2.1). */
static constexpr char NGX_PROJECT_ID[] = "0b669f5b-ba99-4e6c-bd2d-f2172e5e9cb9";
static constexpr char NGX_ENGINE_VERSION[] = CYCLES_VERSION_STRING;

/* NGX initialized with a project id is process-wide on the current CUDA context (no NGX device),
 * so DLSS denoisers share it on one context and the last one shuts it down. */
static thread_mutex ngx_mutex;
static int ngx_users = 0;
static CUcontext ngx_context = nullptr;
/* hdCycles: NGX init with the project id failed (driver too old, ...): do not choose DLSS again. */
static bool ngx_init_failed = false;

/* hdCycles: NGX logs only through the Cycles log, so its lines show only when the Cycles log level
 * is raised. Its other sinks print to the console and write nvngx.log to the application data
 * path (the Cycles cache folder, which can be read-only). */
static void ngx_logging_info_set(NVSDK_NGX_LoggingInfo &info)
{
  info.LoggingCallback =
      [](const char *message, NVSDK_NGX_Logging_Level loggingLevel, NVSDK_NGX_Feature) {
        switch (loggingLevel) {
          case NVSDK_NGX_LOGGING_LEVEL_OFF:
          case NVSDK_NGX_LOGGING_LEVEL_NUM:
            assert(false);
            break;
          case NVSDK_NGX_LOGGING_LEVEL_ON:
            LOG_INFO << message;
            break;
          case NVSDK_NGX_LOGGING_LEVEL_VERBOSE:
            LOG_DEBUG << message;
            break;
        }
      };
  info.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
  info.DisableOtherLoggingSinks = true;
}

static PassType get_actual_display_pass_type(const BufferParams &buffer_params)
{
  return buffer_params.get_actual_display_pass(PASS_COMBINED, PassMode::DENOISED)->type;
}

bool DLSSDenoiser::CUDATexture::init(Device *device, int width, int height, int num_components)
{
  CUDA_ARRAY_DESCRIPTOR desc = {};
  desc.Width = width;
  desc.Height = height;
  desc.Format = CU_AD_FORMAT_FLOAT;
  desc.NumChannels = num_components;

  CUresult result = cuArrayCreate((CUarray *)&array, &desc);
  if (result != CUDA_SUCCESS) {
    device->set_error(
        string_printf("Failed to allocate CUDA texture for DLSS (%s)", cuewErrorString(result)));
    return false;
  }

  CUDA_TEXTURE_DESC tex_desc = {};
  tex_desc.addressMode[0] = CU_TR_ADDRESS_MODE_CLAMP;
  tex_desc.addressMode[1] = CU_TR_ADDRESS_MODE_CLAMP;
  tex_desc.addressMode[2] = CU_TR_ADDRESS_MODE_CLAMP;
  tex_desc.flags = CU_TRSF_NORMALIZED_COORDINATES;

  CUDA_RESOURCE_DESC res_desc = {};
  res_desc.resType = CU_RESOURCE_TYPE_ARRAY;
  res_desc.res.array.hArray = (CUarray)array;

  cuda_device_assert(
      device, cuTexObjectCreate((CUtexObject *)&texture_handle, &res_desc, &tex_desc, nullptr));
  cuda_device_assert(device, cuSurfObjectCreate((CUsurfObject *)&surface_handle, &res_desc));
  if (!texture_handle || !surface_handle) {
    return false;
  }

  return true;
}
void DLSSDenoiser::CUDATexture::destroy()
{
  cuSurfObjectDestroy((CUsurfObject)surface_handle);
  surface_handle = 0;
  cuTexObjectDestroy((CUtexObject)texture_handle);
  texture_handle = 0;

  cuArrayDestroy((CUarray)array);
  array = 0;
}

DLSSDenoiser::DLSSDenoiser(Device *denoiser_device, const DenoiseParams &params)
    : DenoiserGPU(denoiser_device, params),
      sr_input_(denoiser_device, "DLSS Super Resolution input")
{
  CUDADevice *const cuda_device = static_cast<CUDADevice *>(denoiser_device_);
  const CUDAContextScope scope(cuda_device);

  /* Path to optionally search for features, in addition to the executable directory and driver. */
  const wstring app_path = string_to_wstring(path_get());
  /* Application data path of NGX (its other log sinks are off, see ngx_logging_info_set). */
  const wstring app_data_path = string_to_wstring(path_cache_get());

  const wchar_t *const app_paths[] = {app_path.c_str()};

  NVSDK_NGX_FeatureCommonInfo feature_info = {};
  feature_info.PathListInfo.Path = app_paths;
  feature_info.PathListInfo.Length = 1;
  ngx_logging_info_set(feature_info.LoggingInfo);

  const thread_scoped_lock lock(ngx_mutex);
  if (ngx_users > 0) {
    if (ngx_context != cuda_device->cuContext) {
      /* No device error: Denoiser::create() falls back to another denoiser. */
      LOG_WARNING << "DLSS is not available on " << cuda_device->info.description
                  << ": NGX is already initialized on another CUDA context";
      return;
    }
    LOG_DEBUG << "NGX already initialized with the hdCycles project id, sharing it";
  }
  else if (ngx_init_failed) {
    return;
  }
  else {
    const NVSDK_NGX_Result result = NVSDK_NGX_CUDA_Init_with_ProjectID(NGX_PROJECT_ID,
                                                                       NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                                                                       NGX_ENGINE_VERSION,
                                                                       app_data_path.c_str(),
                                                                       &feature_info);
    if (NVSDK_NGX_FAILED(result)) {
      LOG_WARNING << "DLSS is not available on " << cuda_device->info.description
                  << ": "
                  << (result == NVSDK_NGX_Result_FAIL_OutOfDate ?
                          "driver too old for the DLSS project id" :
                          "NGX init with the hdCycles project id failed")
                  << " (result 0x" << std::hex << unsigned(result) << ")";
      /* No device error: Denoiser::create() falls back to another denoiser. */
      ngx_init_failed = true;
      return;
    }
    LOG_INFO << "NGX initialized with the hdCycles project id " << NGX_PROJECT_ID
             << " (engine version " << NGX_ENGINE_VERSION << ")";
    ngx_context = cuda_device->cuContext;
  }
  ++ngx_users;
  ngx_initialized_ = true;
}

DLSSDenoiser::~DLSSDenoiser()
{
  CUDADevice *const cuda_device = static_cast<CUDADevice *>(denoiser_device_);
  const CUDAContextScope scope(cuda_device);

  tex_color_.destroy();
  tex_depth_.destroy();
  tex_diffuse_albedo_.destroy();
  tex_specular_albedo_.destroy();
  tex_normal_roughness_.destroy();
  tex_motion_.destroy();
  tex_specular_motion_.destroy();
  tex_specular_hit_distance_.destroy();
  tex_output_.destroy();

  if (!ngx_initialized_) {
    return;
  }

  /* hdCycles: sessions on one GPU share one NGX instance, whose calls are not thread safe. */
  const thread_scoped_lock lock(ngx_mutex);
  if (handle_ != nullptr) {
    NVSDK_NGX_CUDA_ReleaseFeature(handle_);
  }

  if (--ngx_users == 0) {
    ngx_context = nullptr;

    const NVSDK_NGX_Result result = NVSDK_NGX_CUDA_Shutdown1(nullptr);

    if (NVSDK_NGX_FAILED(result)) {
      set_error("Failed to shutdown NGX driver");
    }
  }
}

bool DLSSDenoiser::is_device_supported(const DeviceInfo &device, const bool super_resolution)
{
  if (device.type != DEVICE_CUDA && device.type != DEVICE_OPTIX) {
    return false;
  }

  /* 'NVSDK_NGX_CUDA_GetFeatureRequirements' is an expensive call, so cache the result (since
   * 'is_device_supported' is called a lot). hdCycles: called on the session thread and Hydra's
   * threads since device enumeration no longer probes (device/cuda/device.cpp): the cache is
   * not locked during the query (a concurrent first query of the same GPU only repeats it),
   * which takes ngx_mutex like all NGX calls. */
  static thread_mutex supported_mutex;
  static ccl::map<int, NVSDK_NGX_Feature_Support_Result> supported_cache;
  /* hdCycles: one entry per GPU and feature. */
  const int cache_key = device.num * 2 + (super_resolution ? 1 : 0);
  const char *const name = super_resolution ? "DLSS Super Resolution" : "DLSS";
  {
    const thread_scoped_lock lock(supported_mutex);
    if (const auto it = supported_cache.find(cache_key); it != supported_cache.end()) {
      return it->second == NVSDK_NGX_FeatureSupportResult_Supported;
    }
  }

  /* Application data path of NGX (its other log sinks are off, see ngx_logging_info_set). */
  const wstring app_data_path = string_to_wstring(path_cache_get());
  /* hdCycles: the same feature search path as the NGX init, so an nvngx_dlssd.dll in the Cycles
   * root path is found. Without it, drivers that do not bundle the RR runtime (before 620) fail
   * the query with NotImplemented even though the DLL would work. */
  const wstring app_path = string_to_wstring(path_get());
  const wchar_t *const app_paths[] = {app_path.c_str()};
  NVSDK_NGX_FeatureCommonInfo feature_info = {};
  feature_info.PathListInfo.Path = app_paths;
  feature_info.PathListInfo.Length = 1;
  ngx_logging_info_set(feature_info.LoggingInfo);

  CUdevice cuDevice = 0;
  cuDeviceGet(&cuDevice, device.num);

  /* Query driver whether the DLSS-RR (or SR) feature is supported on this particular device. */
  NVSDK_NGX_FeatureDiscoveryInfo discovery_info = {};
  discovery_info.SDKVersion = NVSDK_NGX_Version_API;
  discovery_info.FeatureID = super_resolution ? NVSDK_NGX_Feature_SuperSampling :
                                                NVSDK_NGX_Feature_RayReconstruction;
  discovery_info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
  discovery_info.Identifier.v.ProjectDesc = {
      NGX_PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, NGX_ENGINE_VERSION};
  discovery_info.ApplicationDataPath = app_data_path.c_str();
  discovery_info.FeatureInfo = &feature_info;

  NVSDK_NGX_FeatureRequirement requirement = {NVSDK_NGX_FeatureSupportResult_Supported};

  NVSDK_NGX_Result result;
  {
    const thread_scoped_lock lock(ngx_mutex);
    result = NVSDK_NGX_CUDA_GetFeatureRequirements(cuDevice, &discovery_info, &requirement);
  }

  if (NVSDK_NGX_SUCCEED(result)) {
    const int support = requirement.FeatureSupported;
    if (support != NVSDK_NGX_FeatureSupportResult_Supported) {
      LOG_WARNING << name << " is not available on " << device.description << ": "
                  << ((support & NVSDK_NGX_FeatureSupportResult_DriverVersionUnsupported) ?
                          "driver too old" :
                      (support & NVSDK_NGX_FeatureSupportResult_AdapterUnsupported) ?
                          "GPU not supported" :
                      (support & NVSDK_NGX_FeatureSupportResult_OSVersionBelowMinimumSupported) ?
                          "OS too old" :
                          "feature not present")
                  << " (NGX support result " << support << ")";
    }
    const thread_scoped_lock lock(supported_mutex);
    supported_cache.emplace(cache_key, requirement.FeatureSupported);
    return requirement.FeatureSupported == NVSDK_NGX_FeatureSupportResult_Supported;
  }
  else {
    LOG_WARNING << name << " is not available on " << device.description
                << ": NGX feature query failed (result 0x" << std::hex << unsigned(result) << ")";
    /* Cache the failure too: warn once and skip the slow query on later calls. Not
     * FAIL_NotImplemented: the loader returns it after the last NGX shutdown, until the next init. */
    if (result != NVSDK_NGX_Result_FAIL_NotImplemented) {
      const thread_scoped_lock lock(supported_mutex);
      supported_cache.emplace(cache_key, NVSDK_NGX_FeatureSupportResult_AdapterUnsupported);
    }
    return false;
  }
}

bool DLSSDenoiser::is_ngx_available(Device *device)
{
  const thread_scoped_lock lock(ngx_mutex);
  if (ngx_init_failed) {
    return false;
  }
  /* NGX has one process-wide instance, on the CUDA context it was initialized with. */
  return ngx_users == 0 || ngx_context == static_cast<CUDADevice *>(device)->cuContext;
}

bool DLSSDenoiser::denoise_ensure(DenoiseContext &context)
{
  /* Below the feature's minimum size (a small viewport or Render Region) the image stays noisy.
   * That is expected, so do not log the creation failure as an error on every frame. */
  const BufferParams &params = context.denoised_buffer_params;
  if (min(params.width, params.height) < MIN_DENOISED_SIZE) {
    /* Still release the feature and textures of the previous, larger size. */
    denoise_create_if_needed(context);
    return false;
  }
  return DenoiserGPU::denoise_ensure(context);
}

bool DLSSDenoiser::denoise_create_if_needed(DenoiseContext &context)
{
  if (!ngx_initialized_) {
    return false;
  }
  const bool recreate_denoiser = last_width_ != context.denoised_buffer_params.width ||
                                 last_height_ != context.denoised_buffer_params.height ||
                                 last_upscale_factor_ != context.denoise_params.upscale_factor ||
                                 last_quality_ != context.denoise_params.quality;
  if (handle_ != nullptr && !recreate_denoiser) {
    return true;
  }

  CUDADevice *const cuda_device = static_cast<CUDADevice *>(denoiser_device_);
  const CUDAContextScope scope(cuda_device);

  if (handle_ != nullptr) {
    denoiser_queue_->synchronize();

    const thread_scoped_lock lock(ngx_mutex);
    NVSDK_NGX_CUDA_ReleaseFeature(handle_);
    handle_ = nullptr;
  }

  tex_color_.destroy();
  tex_depth_.destroy();
  tex_diffuse_albedo_.destroy();
  tex_specular_albedo_.destroy();
  tex_normal_roughness_.destroy();
  tex_motion_.destroy();
  tex_specular_motion_.destroy();
  tex_specular_hit_distance_.destroy();
  tex_output_.destroy();

  /* Feature creation fails below these dimensions.
   * Avoid hard error that stops rendering and only disable denoising for very small viewports. */
  if (context.denoised_buffer_params.width < MIN_DENOISED_SIZE ||
      context.denoised_buffer_params.height < MIN_DENOISED_SIZE)
  {
    last_width_ = 0;
    last_height_ = 0;
    return false;
  }

  NVSDK_NGX_Parameter *params = nullptr;
  if (NVSDK_NGX_FAILED(NVSDK_NGX_CUDA_AllocateParameters(&params))) {
    return false;
  }

  /* Input params (with resolution divider applied). */
  params->Set(NVSDK_NGX_Parameter_Width, context.buffer_params.width);
  params->Set(NVSDK_NGX_Parameter_Height, context.buffer_params.height);
  /* Output params. */
  params->Set(NVSDK_NGX_Parameter_OutWidth, context.denoised_buffer_params.width);
  params->Set(NVSDK_NGX_Parameter_OutHeight, context.denoised_buffer_params.height);

  /* Usually the DLSS quality mode is set first and then DLSS should be queried for the optimal
   * upscale factor to go along with it. In Cycles the upscale factor is already determined before
   * the denoiser is initialized though, so we do it backwards and instead try to find a
   * reasonable quality mode to match the denoiser settings here. */
  const bool super_resolution = context.denoise_params.super_resolution;
  const float upscale_factor = context.denoise_params.upscale_factor;
  NVSDK_NGX_PerfQuality_Value perf_quality_value = NVSDK_NGX_PerfQuality_Value_DLAA;
  if (super_resolution) {
    /* hdCycles: the quality is the denoiser's here, the mode follows from the Upscale Mode's
     * factor (HdCyclesDelegate::SetDenoiserSockets). */
    perf_quality_value = upscale_factor <= 1.0f        ? NVSDK_NGX_PerfQuality_Value_DLAA :
                         upscale_factor <= 1.5f        ? NVSDK_NGX_PerfQuality_Value_MaxQuality :
                         upscale_factor <= 1.0f / 0.58f ? NVSDK_NGX_PerfQuality_Value_Balanced :
                         upscale_factor <= 2.0f        ? NVSDK_NGX_PerfQuality_Value_MaxPerf :
                                                         NVSDK_NGX_PerfQuality_Value_UltraPerformance;
  }
  else if (upscale_factor > 1) {
    switch (context.denoise_params.quality) {
      default:
      case DENOISER_QUALITY_HIGH:
        perf_quality_value = NVSDK_NGX_PerfQuality_Value_MaxQuality;
        break;
      case DENOISER_QUALITY_BALANCED:
        perf_quality_value = NVSDK_NGX_PerfQuality_Value_Balanced;
        break;
      case DENOISER_QUALITY_FAST:
        perf_quality_value = NVSDK_NGX_PerfQuality_Value_MaxPerf;
        if (context.denoise_params.upscale_factor >= 3) {
          perf_quality_value = NVSDK_NGX_PerfQuality_Value_UltraPerformance;
        }
        break;
    }
  }
  params->Set(NVSDK_NGX_Parameter_PerfQualityValue, perf_quality_value);

  /* hdCycles: Super Resolution has no exposure of the render (scene linear, the film exposure is
   * applied later), so DLSS computes one (Programming Guide 3.9). */
  params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
              NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                  NVSDK_NGX_DLSS_Feature_Flags_AlphaUpscaling |
                  (super_resolution ? NVSDK_NGX_DLSS_Feature_Flags_AutoExposure : 0));
  params->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
  if (!super_resolution) {
    params->Set(NVSDK_NGX_Parameter_DLSS_Denoise_Mode, NVSDK_NGX_DLSS_Denoise_Mode_DLUnified);
    params->Set(NVSDK_NGX_Parameter_Use_HW_Depth, NVSDK_NGX_DLSS_Depth_Type_Linear);
    /* Normals and roughness are packed into one texture in 'denoise_filter_guiding_preprocess'. */
    params->Set(NVSDK_NGX_Parameter_DLSS_Roughness_Mode, NVSDK_NGX_DLSS_Roughness_Mode_Packed);
  }

  /* Free internal resources immediately on release instead of doing delayed destruction. This is
   * safe to do since the denoiser queue is synchronized before release above. */
  params->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);

  NVSDK_NGX_Result result;
  {
    const thread_scoped_lock lock(ngx_mutex);
    /* hdCycles: Super Resolution through CUDA: no SDK helper for it, so the parameters of
     * NGX_D3D11_CREATE_DLSS_EXT (nvsdk_ngx_helpers_d3d.h) by name. */
    result = NVSDK_NGX_CUDA_CreateFeature(super_resolution ? NVSDK_NGX_Feature_SuperSampling :
                                                             NVSDK_NGX_Feature_RayReconstruction,
                                          params,
                                          &handle_);
  }

  NVSDK_NGX_CUDA_DestroyParameters(params);

  if (NVSDK_NGX_FAILED(result)) {
    handle_ = nullptr;
    if (super_resolution) {
      /* hdCycles: no device error, PathTrace keeps the image of the denoiser instead. */
      LOG_WARNING << "Failed to create the DLSS Super Resolution feature (result 0x" << std::hex
                  << unsigned(result) << ")";
      return false;
    }
    set_error(string_printf("Failed to create DLSS instance (result 0x%x)", unsigned(result)));
    return false;
  }
  LOG_INFO << (super_resolution ? "DLSS Super Resolution" : "DLSS Ray Reconstruction")
           << " feature created: " << context.buffer_params.width << "x"
           << context.buffer_params.height << " to " << context.denoised_buffer_params.width
           << "x" << context.denoised_buffer_params.height << ", quality mode "
           << int(perf_quality_value);

  /* DLSS requires inputs and outputs in separate CUDA textures/surfaces, while Cycles stores them
   * in an interleaved buffer, so need to create these temporary textures and convert between the
   * two storage variants (in 'denoise_filter_color_preprocess',
   * 'denoise_filter_guiding_preprocess' and 'denoise_filter_color_postprocess'). */
  if (!tex_color_.init(
          cuda_device, context.buffer_params.width, context.buffer_params.height, 4) ||
      !tex_depth_.init(
          cuda_device, context.buffer_params.width, context.buffer_params.height, 1) ||
      !tex_diffuse_albedo_.init(
          cuda_device, context.buffer_params.width, context.buffer_params.height, 4) ||
      !tex_specular_albedo_.init(
          cuda_device, context.buffer_params.width, context.buffer_params.height, 4) ||
      !tex_normal_roughness_.init(
          cuda_device, context.buffer_params.width, context.buffer_params.height, 4) ||
      !tex_motion_.init(
          cuda_device, context.buffer_params.width, context.buffer_params.height, 2) ||
      !tex_specular_motion_.init(
          cuda_device, context.buffer_params.width, context.buffer_params.height, 2) ||
      !tex_specular_hit_distance_.init(
          cuda_device, context.buffer_params.width, context.buffer_params.height, 1) ||
      !tex_output_.init(cuda_device,
                        context.denoised_buffer_params.width,
                        context.denoised_buffer_params.height,
                        4))
  {
    {
      const thread_scoped_lock lock(ngx_mutex);
      NVSDK_NGX_CUDA_ReleaseFeature(handle_);
    }
    handle_ = nullptr;

    tex_color_.destroy();
    tex_depth_.destroy();
    tex_diffuse_albedo_.destroy();
    tex_specular_albedo_.destroy();
    tex_normal_roughness_.destroy();
    tex_motion_.destroy();
    tex_specular_motion_.destroy();
    tex_specular_hit_distance_.destroy();
    tex_output_.destroy();

    return false;
  }

  last_width_ = context.denoised_buffer_params.width;
  last_height_ = context.denoised_buffer_params.height;
  last_upscale_factor_ = context.denoise_params.upscale_factor;
  last_quality_ = context.denoise_params.quality;
  /* hdCycles: a new feature (new session, size, upscale factor or quality) starts without
   * history. */
  reset_history_ = true;

  return !cuda_device->have_error();
}

bool DLSSDenoiser::denoise_configure_if_needed(DenoiseContext & /*context*/)
{
  return true;
}

bool DLSSDenoiser::denoise_filter_color_preprocess(const DenoiseContext &context,
                                                   const DenoisePass &pass)
{
  if (pass.type != get_actual_display_pass_type(context.buffer_params)) {
    return DenoiserGPU::denoise_filter_color_preprocess(context, pass);
  }

  /* Input params (with resolution divider applied). */
  BufferParams buffer_params = context.buffer_params;
  device_ptr buffer = context.render_buffers->buffer.device_pointer;
  int pass_offset = pass.denoised_offset;
  if (context.denoise_params.super_resolution) {
    /* hdCycles: the RGBA pixels of denoise_color_read. */
    buffer = sr_input_.device_pointer;
    buffer_params.full_x = buffer_params.full_y = buffer_params.offset = pass_offset = 0;
    buffer_params.stride = buffer_params.width;
    buffer_params.pass_stride = 4;
  }

  const int work_size = buffer_params.width * buffer_params.height;

  const DeviceKernelArguments args(&tex_color_.surface_handle,
                                   &buffer,
                                   &buffer_params.full_x,
                                   &buffer_params.full_y,
                                   &buffer_params.width,
                                   &buffer_params.height,
                                   &buffer_params.offset,
                                   &buffer_params.stride,
                                   &buffer_params.pass_stride,
                                   &pass_offset,
                                   &pass.num_components);

  return denoiser_queue_->enqueue(
      DEVICE_KERNEL_FILTER_COLOR_PREPROCESS_TO_SURFACE, work_size, args);
}

void DLSSDenoiser::denoise_color_read(const DenoiseContext &context, const DenoisePass &pass)
{
  if (!context.denoise_params.super_resolution ||
      pass.type != get_actual_display_pass_type(context.buffer_params))
  {
    DenoiserGPU::denoise_color_read(context, pass);
    return;
  }

  /* hdCycles: Super Resolution upscales the image of the denoiser that ran before it
   * (PathTrace::denoise): its denoised pass, normalized like the noisy one, into a buffer of its
   * own (the pass accessor must not write the pass it reads). */
  const BufferParams &buffer_params = context.buffer_params;
  sr_input_.alloc_to_device(size_t(buffer_params.width) * buffer_params.height * 4);

  PassAccessor::PassAccessInfo pass_access_info;
  pass_access_info.type = pass.type;
  pass_access_info.mode = PassMode::DENOISED;
  pass_access_info.offset = pass.denoised_offset;

  const PassAccessorGPU pass_accessor(
      denoiser_queue_.get(), pass_access_info, 1.0f, context.num_samples);

  PassAccessor::Destination destination(pass_access_info.type, pass_access_info.mode);
  destination.d_pixels = sr_input_.device_pointer;
  destination.num_components = 4;

  BufferParams read_params = buffer_params;
  read_params.window_x = 0;
  read_params.window_y = 0;
  read_params.window_width = buffer_params.width;
  read_params.window_height = buffer_params.height;

  pass_accessor.get_render_tile_pixels(context.render_buffers, read_params, destination);
}

bool DLSSDenoiser::denoise_filter_color_postprocess(const DenoiseContext &context,
                                                    const DenoisePass &pass)
{
  if (pass.type != get_actual_display_pass_type(context.buffer_params)) {
    return DenoiserGPU::denoise_filter_color_postprocess(context, pass);
  }

  /* Output params. */
  const BufferParams &buffer_params = context.denoised_buffer_params;

  const int work_size = buffer_params.width * buffer_params.height;

  const DeviceKernelArguments args(&tex_output_.surface_handle,
                                   &context.render_buffers->buffer.device_pointer,
                                   &buffer_params.full_x,
                                   &buffer_params.full_y,
                                   &buffer_params.width,
                                   &buffer_params.height,
                                   &buffer_params.offset,
                                   &buffer_params.stride,
                                   &buffer_params.pass_stride,
                                   &context.num_samples,
                                   &pass.noisy_offset,
                                   &pass.denoised_offset,
                                   &context.pass_sample_count,
                                   &pass.num_components,
                                   &params_.upscale_factor);

  return denoiser_queue_->enqueue(
      DEVICE_KERNEL_FILTER_COLOR_POSTPROCESS_FROM_SURFACE, work_size, args);
}

bool DLSSDenoiser::denoise_filter_guiding_preprocess(DenoiseContext &context)
{
  const BufferParams &buffer_params = context.buffer_params;

  const int work_size = buffer_params.width * buffer_params.height;

  const int pass_depth = context.buffer_params.get_pass_offset(PASS_DENOISING_DEPTH);
  const int pass_specular_albedo = context.buffer_params.get_pass_offset(
      PASS_DENOISING_SPECULAR_ALBEDO);
  const int pass_roughness = context.buffer_params.get_pass_offset(PASS_DENOISING_ROUGHNESS);
  const int pass_backward_motion = context.buffer_params.get_pass_offset(
      PASS_DENOISING_BACKWARD_MOTION);
  const int pass_specular_motion = context.buffer_params.get_pass_offset(
      PASS_DENOISING_SPECULAR_MOTION);
  const int pass_specular_hit_distance = context.buffer_params.get_pass_offset(
      PASS_DENOISING_SPECULAR_HIT_DISTANCE);

  const DeviceKernelArguments args(&tex_depth_.surface_handle,
                                   &tex_diffuse_albedo_.surface_handle,
                                   &tex_specular_albedo_.surface_handle,
                                   &tex_normal_roughness_.surface_handle,
                                   &tex_motion_.surface_handle,
                                   &tex_specular_motion_.surface_handle,
                                   &tex_specular_hit_distance_.surface_handle,
                                   &context.render_buffers->buffer.device_pointer,
                                   &buffer_params.offset,
                                   &buffer_params.stride,
                                   &buffer_params.pass_stride,
                                   &context.pass_sample_count,
                                   &pass_depth,
                                   &context.pass_denoising_albedo,
                                   &pass_specular_albedo,
                                   &context.pass_denoising_normal,
                                   &pass_roughness,
                                   &pass_backward_motion,
                                   &pass_specular_motion,
                                   &pass_specular_hit_distance,
                                   &buffer_params.full_x,
                                   &buffer_params.full_y,
                                   &buffer_params.width,
                                   &buffer_params.height,
                                   &context.num_samples);

  return denoiser_queue_->enqueue(
      DEVICE_KERNEL_FILTER_GUIDING_PREPROCESS_TO_SURFACE, work_size, args);
}

/* Diagnostic readback only. Bound staging memory and ignore undefined color alpha. */
static uint64_t rr_fingerprint(void *array,
                               const BufferParams &size,
                               const int channels,
                               float *peak_component = nullptr)
{
  constexpr int rows = 32;
  const size_t pitch = size_t(size.width) * channels;
  std::vector<float> pixels(pitch * rows);
  CUDA_MEMCPY2D copy = {};
  copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
  copy.srcArray = static_cast<CUarray>(array);
  copy.dstMemoryType = CU_MEMORYTYPE_HOST;
  copy.dstHost = pixels.data();
  copy.WidthInBytes = copy.dstPitch = pitch * sizeof(float);

  uint64_t hash = 14695981039346656037ULL;
  for (int y = 0; y < size.height; y += rows) {
    copy.srcY = y;
    copy.Height = min(rows, size.height - y);
    const CUresult result = cuMemcpy2D(&copy);
    if (result != CUDA_SUCCESS) {
      LOG_WARNING << "RR replay readback failed: " << cuewErrorString(result);
      return 0;
    }
    for (size_t i = 0; i < pitch * copy.Height; i += channels) {
      for (int c = 0; c < min(channels, 3); c++) {
        if (peak_component) {
          *peak_component = max(*peak_component, fabsf(pixels[i + c]));
        }
        hash = (hash ^ __float_as_uint(pixels[i + c])) * 1099511628211ULL;
      }
    }
  }
  return hash;
}

static bool rr_option(const char *name)
{
  const char *value = std::getenv(name);
  return value && std::strcmp(value, "1") == 0;
}

bool DLSSDenoiser::denoise_run(const DenoiseContext &context, const DenoisePass &pass)
{
  if (pass.type != get_actual_display_pass_type(context.buffer_params)) {
    return true;
  }

  /* NGX picks its own stream without an NGX device, so finish the inputs written on the
   * (non-blocking) denoiser queue first, and the evaluation before the queue reads the output. */
  if (!denoiser_queue_->synchronize()) {
    return false;
  }

  NVSDK_NGX_Parameter *params = nullptr;
  if (NVSDK_NGX_FAILED(NVSDK_NGX_CUDA_AllocateParameters(&params))) {
    return false;
  }

  CUDADevice *const cuda_device = static_cast<CUDADevice *>(denoiser_device_);
  const CUDAContextScope scope(cuda_device);

  /* hdCycles: drop the history of another view (a camera cut, DenoiseParams::history_id) instead
   * of blending it in through motion vectors that do not connect the two views. */
  const DenoiseParams &denoise_params = context.denoise_params;
  /* Keep experiment settings fixed across evaluations so history never mixes variants. */
  static const bool trace = rr_option("CYCLES_RR_REPLAY");
  static const bool force_reset = rr_option("CYCLES_RR_FORCE_RESET");
  static const bool omit_motion = rr_option("CYCLES_RR_NO_SPECULAR_MOTION");
  const bool rr = !denoise_params.super_resolution;
  bool reset = (rr && force_reset) || reset_history_ ||
               last_history_id_ != denoise_params.history_id;
  /* hdCycles: a final render frame sequence (temporally stable) keeps the history only from the
   * frame before: the motion vectors lead there. A gap, the same frame denoised again or no frame
   * number starts again. */
  const bool final_render = denoise_params.temporally_stable;
  if (final_render) {
    reset |= denoise_params.frame == INT_MIN || last_frame_ == INT_MIN ||
             int64_t(denoise_params.frame) != int64_t(last_frame_) + 1;
    LOG_DEBUG << "DLSS final render frame " << denoise_params.frame
              << (reset ? ": no previous frame, history reset" : ": history kept");
  }
  params->Set(NVSDK_NGX_Parameter_Reset, reset ? 1 : 0);

  /* hdCycles: NGX takes the jitter as applied to the projection, i.e. the sample is at the pixel
   * centre minus the jitter. The camera samples at raster - pixel_jitter and the pixel centre is
   * at raster + 0.5 (see Integrator::device_update). Final renders accumulate their samples with
   * the pixel filter, centred on the pixel (no jitter), unless the host jitters each frame for
   * the upscale (custom jitter, the same convention). */
  const float2 jitter = context.pixel_jitter.x == FLT_MAX ?
                            zero_float2() :
                            context.pixel_jitter + make_float2(0.5f, 0.5f);
  params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, jitter.x);
  params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, jitter.y);

  params->Set(NVSDK_NGX_Parameter_Color, &tex_color_.texture_handle);
  params->Set(NVSDK_NGX_Parameter_Depth, &tex_depth_.texture_handle);
  params->Set(NVSDK_NGX_Parameter_MotionVectors, &tex_motion_.texture_handle);
  params->Set(NVSDK_NGX_Parameter_Output, &tex_output_.surface_handle);
  if (denoise_params.super_resolution) {
    /* hdCycles: NGX_D3D11_EVALUATE_DLSS_EXT's parameters (nvsdk_ngx_helpers_d3d.h): motion
     * vectors in render pixels like RR's, no sharpening. No guides. */
    params->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
    params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
    params->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
  }
  else {
    params->Set(NVSDK_NGX_Parameter_DiffuseAlbedo, &tex_diffuse_albedo_.texture_handle);
    params->Set(NVSDK_NGX_Parameter_SpecularAlbedo, &tex_specular_albedo_.texture_handle);
    params->Set(NVSDK_NGX_Parameter_GBuffer_Normals, &tex_normal_roughness_.texture_handle);
    params->Set(NVSDK_NGX_Parameter_GBuffer_Roughness, &tex_normal_roughness_.texture_handle);
    if (!omit_motion) {
      params->Set(NVSDK_NGX_Parameter_GBuffer_SpecularMvec, &tex_specular_motion_.texture_handle);
    }
  }

  /* Specular hit distance with the two matrices RR needs to use it (RR guide 3.4.9). NGX matrices
   * are row major with the vector on the left (v * M), so the transpose of the Cycles ones. They
   * have to stay alive until the evaluation below. */
  float world_to_view[16];
  float view_to_clip[16];
  if (context.buffer_params.get_pass_offset(PASS_DENOISING_SPECULAR_HIT_DISTANCE) != PASS_UNUSED)
  {
    /* NDC [0, 1] to clip [-1, 1], with Y flipped: Cycles raster Y (the texture rows) goes up,
     * while NGX takes the first row as the top of the image. */
    const ProjectionTransform view_to_clip_tfm = transform_translate(-1.0f, 1.0f, 0.0f) *
                                                 transform_scale(2.0f, -2.0f, 1.0f) *
                                                 context.denoise_params.cameratondc;
    const auto to_ngx = [](const ProjectionTransform &tfm, float *ngx) {
      const float4 rows[4] = {tfm.x, tfm.y, tfm.z, tfm.w};
      for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
          ngx[i * 4 + j] = rows[j][i];
        }
      }
    };
    to_ngx(context.denoise_params.worldtocamera, world_to_view);
    to_ngx(view_to_clip_tfm, view_to_clip);

    params->Set(NVSDK_NGX_Parameter_DLSSD_SpecularHitDistance,
                &tex_specular_hit_distance_.texture_handle);
    params->Set(NVSDK_NGX_Parameter_DLSS_WORLD_TO_VIEW_MATRIX, static_cast<void *>(world_to_view));
    params->Set(NVSDK_NGX_Parameter_DLSS_VIEW_TO_CLIP_MATRIX, static_cast<void *>(view_to_clip));
  }

  params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width,
              context.buffer_params.width);
  params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height,
              context.buffer_params.height);

  params->Set(NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis, 1);

  const bool replay = rr && trace && final_render;
  uint64_t color = 0, motion = 0, specular = 0;
  float specular_peak = 0.0f;
  if (replay) {
    const BufferParams &size = context.buffer_params;
    color = rr_fingerprint(tex_color_.array, size, 4);
    if (size.get_pass_offset(PASS_DENOISING_BACKWARD_MOTION) != PASS_UNUSED) {
      motion = rr_fingerprint(tex_motion_.array, size, 2);
    }
    if (size.get_pass_offset(PASS_DENOISING_SPECULAR_MOTION) != PASS_UNUSED) {
      specular = rr_fingerprint(tex_specular_motion_.array, size, 2, &specular_peak);
    }
  }

  NVSDK_NGX_Result result;
  {
    const thread_scoped_lock lock(ngx_mutex);
    result = NVSDK_NGX_CUDA_EvaluateFeature(handle_, params, nullptr);
    if (NVSDK_NGX_SUCCEED(result)) {
      const CUresult sync_result = cuCtxSynchronize();
      if (sync_result != CUDA_SUCCESS) {
        LOG_ERROR << "DLSS evaluation failed: " << cuewErrorString(sync_result);
        result = NVSDK_NGX_Result_Fail;
      }
    }
  }

  NVSDK_NGX_CUDA_DestroyParameters(params);

  /* hdCycles: the reset is done once an evaluation used it. */
  if (NVSDK_NGX_SUCCEED(result)) {
    if (reset) {
      LOG_DEBUG << "DLSS history reset, history id " << denoise_params.history_id;
    }
    if (replay) {
      const uint64_t output = rr_fingerprint(tex_output_.array, context.denoised_buffer_params, 4);
      LOG_INFO << "RR replay frame=" << denoise_params.frame << " view=" << denoise_params.history_id
               << " reset=" << int(reset) << " omit=" << int(omit_motion)
               << " spp=" << context.num_samples << " color=" << color << " motion=" << motion
               << " specular=" << specular << " output=" << output
               << " peak_pixels " << specular_peak;
    }
    reset_history_ = false;
    last_history_id_ = denoise_params.history_id;
    last_frame_ = final_render ? denoise_params.frame : INT_MIN;
  }
  else {
    LOG_WARNING << "DLSS evaluation failed (result 0x" << std::hex << unsigned(result) << ")";
  }

  return NVSDK_NGX_SUCCEED(result);
}

CCL_NAMESPACE_END

#endif
