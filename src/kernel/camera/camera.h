/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/globals.h"

#include "kernel/camera/projection.h"
#include "kernel/sample/mapping.h"
#include "kernel/util/colorspace.h"
#include "kernel/util/differential.h"
#include "kernel/util/lookup_table.h"

#ifdef WITH_OSL
#  include "kernel/osl/camera.h"
#endif

CCL_NAMESPACE_BEGIN

/* Projection at a shutter time, interpolated from the shutter samples. A negative time, or no
 * samples, gives the projection of the requested frame. */
ccl_device_inline KernelCameraIntrinsic camera_intrinsic_at(ccl_constant KernelCamera *cam,
                                                           const ccl_global KernelCameraIntrinsic *motion,
                                                           const float time)
{
  if (time < 0.0f || !cam->num_intrinsic_motion_steps || motion == nullptr) {
    return cam->intrinsic;
  }
  const float position = saturatef(time) * float(cam->num_intrinsic_motion_steps - 1);
  const int index = min(int(position), cam->num_intrinsic_motion_steps - 2);
  const float t = position - float(index);
  const ccl_global KernelCameraIntrinsic *a = &motion[index];
  const ccl_global KernelCameraIntrinsic *b = &motion[index + 1];
  KernelCameraIntrinsic result;
  result.projection = a->projection * (1.0f - t) + b->projection * t;
  result.fisheye = a->fisheye * (1.0f - t) + b->fisheye * t;
  result.equirectangular_range = a->equirectangular_range * (1.0f - t) +
                                 b->equirectangular_range * t;
  result.cylindrical_range = a->cylindrical_range * (1.0f - t) + b->cylindrical_range * t;
  result.polynomial = a->polynomial * (1.0f - t) + b->polynomial * t;
  result.extra = a->extra * (1.0f - t) + b->extra * t;
  return result;
}

/* Raster to camera space for a sampled perspective or orthographic projection. */
ccl_device_inline float3 camera_intrinsic_raster(ccl_constant KernelCamera *cam,
                                                 const KernelCameraIntrinsic intrinsic,
                                                 const float2 raster)
{
  const bool perspective = cam->type == CAMERA_PERSPECTIVE;
  const float scale = perspective ? intrinsic.projection.z : intrinsic.projection.w;
  return make_float3((cam->intrinsic_raster.x + raster.x * cam->intrinsic_raster.z) * scale,
                     (cam->intrinsic_raster.y + raster.y * cam->intrinsic_raster.w) * scale,
                     perspective ? 1.0f : 0.0f);
}

/* Camera space to NDC for a sampled perspective or orthographic projection. */
ccl_device_inline float3 camera_intrinsic_project(ccl_constant KernelCamera *cam,
                                                  const KernelCameraIntrinsic intrinsic,
                                                  const float3 point)
{
  const bool perspective = cam->type == CAMERA_PERSPECTIVE;
  /* Match transform_perspective at a shutter endpoint on the lens plane. */
  if (perspective && point.z == 0.0f) {
    return zero_float3();
  }
  const float scale = perspective ? intrinsic.projection.z : intrinsic.projection.w;
  const float inverse_z = perspective ? 1.0f / point.z : 1.0f;
  return make_float3(((point.x * inverse_z / scale) - cam->intrinsic_raster.x) /
                         (cam->intrinsic_raster.z * cam->width),
                     ((point.y * inverse_z / scale) - cam->intrinsic_raster.y) /
                         (cam->intrinsic_raster.w * cam->height),
                     0.0f);
}

/* Perspective Camera */

ccl_device_inline float4 camera_sample_dof(ccl_constant KernelCamera *cam,
                                          const ccl_global float4 *motion,
                                          const float time)
{
  if (cam->num_dof_motion_steps && motion != nullptr) {
    const float position = saturatef(time) * float(cam->num_dof_motion_steps - 1);
    const int index = min(int(position), cam->num_dof_motion_steps - 2);
    const float fraction = position - float(index);
    /* Preserve unwrapped authored rotation, including multiple turns. The
     * weighted form also avoids overflowing b-a for opposite large values. */
    return motion[index] * (1.0f - fraction) + motion[index + 1] * fraction;
  }
  return make_float4(cam->aperturesize, cam->focaldistance, cam->bladesrotation,
                     cam->aperture_ratio);
}

ccl_device_inline float3 camera_dof_normalize(const float3 value)
{
  const float scale = max(1.0f, max(fabsf(value.x), max(fabsf(value.y), fabsf(value.z))));
  return normalize(value / scale);
}

/* Pick an interval of a CDF and remap the random number to the position in it. Intervals without
 * probability are never picked: cdf[first] <= u < cdf[last] holds all the time. */
ccl_device_inline int camera_aperture_cdf_sample(const ccl_global float *cdf,
                                                 const int size,
                                                 ccl_private float &u)
{
  int first = 0;
  int last = size;
  while (last - first > 1) {
    const int middle = (first + last) / 2;
    if (cdf[middle] <= u) {
      first = middle;
    }
    else {
      last = middle;
    }
  }
  u = (u - cdf[first]) / (cdf[last] - cdf[first]);
  return first;
}

/* Sample the pixels of the aperture image by their brightness. The image keeps its aspect ratio
 * and its longer side spans the diameter of the round aperture. Layout of the table: CDF of the
 * rows (bottom first), then the CDF of the pixels of each row, then the RGB of the pixels.
 *
 * The pixels are sampled by the average of their RGB, and the RGB in the table is divided by it.
 * So the average of `weight` is 1 for every sample, and the average of the path throughput, which
 * the film takes as coverage (alpha, Cryptomatte, mist, deep output), does not change with the
 * color. */
ccl_device float2 camera_sample_aperture_image(ccl_constant KernelCamera *cam,
                                               const ccl_global float *image,
                                               const float rotation,
                                               const float2 rand,
                                               ccl_private Spectrum *weight)
{
  const int width = cam->aperture_image_width;
  const int height = cam->aperture_image_height;
  /* Not rand itself: Metal does not bind a reference to a vector element. */
  float u = rand.x;
  float v = rand.y;
  const int y = camera_aperture_cdf_sample(image, height, v);
  const int x = camera_aperture_cdf_sample(image + (height + 1) + y * (width + 1), width, u);

  if (cam->aperture_image_color) {
    const ccl_global float *rgb = image + (height + 1) + height * (width + 1) +
                                  3 * (y * width + x);
    *weight = rgb_to_spectrum(make_float3(rgb[0], rgb[1], rgb[2]));
  }

  const float2 p = make_float2(2.0f * (x + u) - width, 2.0f * (y + v) - height) /
                   float(max(width, height));
  const float cr = cosf(rotation);
  const float sr = sinf(rotation);
  return make_float2(cr * p.x - sr * p.y, sr * p.x + cr * p.y);
}

ccl_device float2 camera_sample_aperture(ccl_constant KernelCamera *cam,
                                         const ccl_global float *image,
                                         const float rotation,
                                         const float inverse_ratio,
                                         const float2 rand,
                                         ccl_private Spectrum *weight)
{
  float2 bokeh;
  *weight = one_spectrum();

  /* The host samples the lens center without the table. */
  if (cam->aperture_image_width && image != nullptr) {
    bokeh = camera_sample_aperture_image(cam, image, rotation, rand, weight);
  }
  else if (cam->blades == 0.0f) {
    /* sample disk */
    bokeh = sample_uniform_disk(rand);
  }
  else {
    /* sample polygon */
    bokeh = regular_polygon_sample(cam->blades, rotation, rand);
  }

  /* anamorphic lens bokeh */
  bokeh.x *= inverse_ratio;

  return bokeh;
}

ccl_device Spectrum camera_sample_perspective(KernelGlobals kg,
                                              const float2 raster_xy,
                                              const float2 rand_lens,
                                              ccl_private Ray *ray)
{
  /* create ray form raster position */
  const ProjectionTransform rastertocamera = kernel_data.cam.rastertocamera;
  const float3 raster = make_float3(raster_xy);
  float3 Pcamera = transform_perspective(&rastertocamera, raster);

  /* Shutter-sampled projection (zoom), only with motion blur. */
  const bool sampled_intrinsic = kernel_data.cam.num_intrinsic_motion_steps &&
                                 kernel_data.cam.shuttertime != -1.0f;
  const KernelCameraIntrinsic intrinsic = camera_intrinsic_at(
      &kernel_data.cam,
      kernel_data_array(camera_intrinsic_motion),
      sampled_intrinsic ? ray->time : -1.0f);
  if (sampled_intrinsic) {
    Pcamera = camera_intrinsic_raster(&kernel_data.cam, intrinsic, raster_xy);
  }
  if (!sampled_intrinsic && kernel_data.cam.have_perspective_motion) {
    /* TODO(sergey): Currently we interpolate projected coordinate which
     * gives nice looking result and which is simple, but is in fact a bit
     * different comparing to constructing projective matrix from an
     * interpolated field of view.
     */
    if (ray->time < 0.5f) {
      const ProjectionTransform rastertocamera_pre = kernel_data.cam.perspective_pre;
      const float3 Pcamera_pre = transform_perspective(&rastertocamera_pre, raster);
      Pcamera = interp(Pcamera_pre, Pcamera, ray->time * 2.0f);
    }
    else {
      const ProjectionTransform rastertocamera_post = kernel_data.cam.perspective_post;
      const float3 Pcamera_post = transform_perspective(&rastertocamera_post, raster);
      Pcamera = interp(Pcamera, Pcamera_post, (ray->time - 0.5f) * 2.0f);
    }
  }

  float3 P = zero_float3();
  float3 D = Pcamera;
  Spectrum weight = one_spectrum();

  /* modify ray for depth of field */
  const float4 optics = camera_sample_dof(&kernel_data.cam,
                                         kernel_data_array(camera_dof_motion), ray->time);
  const float aperturesize = optics.x;

  if (aperturesize > 0.0f) {
    /* sample point on aperture */
    const float2 lens_uv = camera_sample_aperture(&kernel_data.cam,
                                                  kernel_data_array(camera_aperture_image),
                                                  optics.z,
                                                  1.0f / optics.w,
                                                  rand_lens,
                                                  &weight) *
                           aperturesize;

    /* compute point on plane of focus */
    /* Divide by focus before normalizing: a valid large focus distance must
     * not overflow an intermediate focus-plane point. */
    P = make_float3(lens_uv);
    D = camera_dof_normalize(make_float3(D.x / D.z - P.x / optics.y,
                                        D.y / D.z - P.y / optics.y, 1.0f));
  }

  /* transform ray from camera to world */
  Transform cameratoworld = kernel_data.cam.cameratoworld;

  if (kernel_data.cam.num_motion_steps) {
    transform_motion_array_interpolate(&cameratoworld,
                                       kernel_data_array(camera_motion),
                                       kernel_data.cam.num_motion_steps,
                                       ray->time);
  }

  P = transform_point(&cameratoworld, P);
  D = normalize(transform_direction(&cameratoworld, D));

  const bool use_stereo = kernel_data.cam.interocular_offset != 0.0f;
  if (!use_stereo) {
    /* No stereo */
    ray->P = P;
    ray->D = D;

#ifdef __RAY_DIFFERENTIALS__
    const float3 Dcenter = transform_direction(&cameratoworld, Pcamera);
    const float3 Dcenter_normalized = normalize(Dcenter);

    /* TODO: can this be optimized to give compact differentials directly? */
    ray->dP = differential_zero_compact();
    differential3 dD;
    if (sampled_intrinsic) {
      const float3 Dx = camera_intrinsic_raster(
          &kernel_data.cam, intrinsic, raster_xy + make_float2(1.0f, 0.0f));
      const float3 Dy = camera_intrinsic_raster(
          &kernel_data.cam, intrinsic, raster_xy + make_float2(0.0f, 1.0f));
      dD.dx = normalize(transform_direction(&cameratoworld, Dx)) - Dcenter_normalized;
      dD.dy = normalize(transform_direction(&cameratoworld, Dy)) - Dcenter_normalized;
    }
    else {
      dD.dx = normalize(Dcenter + make_float3(kernel_data.cam.dx)) - Dcenter_normalized;
      dD.dy = normalize(Dcenter + make_float3(kernel_data.cam.dy)) - Dcenter_normalized;
    }
    ray->dD = differential_make_compact(dD) * kernel_data.cam.differential_scale;
#endif
  }
  else {
    /* Spherical stereo */
    spherical_stereo_transform(&kernel_data.cam, &P, &D);
    ray->P = P;
    ray->D = D;

#ifdef __RAY_DIFFERENTIALS__
    /* Ray differentials, computed from scratch using the raster coordinates
     * because we don't want to be affected by depth of field. We compute
     * ray origin and direction for the center and two neighboring pixels
     * and simply take their differences. */
    const float3 Pnostereo = transform_point(&cameratoworld, zero_float3());

    float3 Pcenter = Pnostereo;
    float3 Dcenter = Pcamera;
    Dcenter = normalize(transform_direction(&cameratoworld, Dcenter));
    spherical_stereo_transform(&kernel_data.cam, &Pcenter, &Dcenter);

    float3 Px = Pnostereo;
    float3 Dx = transform_perspective(&rastertocamera,
                                      make_float3(raster.x + 1.0f, raster.y, 0.0f));
    Dx = normalize(transform_direction(&cameratoworld, Dx));
    spherical_stereo_transform(&kernel_data.cam, &Px, &Dx);

    differential3 dP;
    differential3 dD;

    dP.dx = Px - Pcenter;
    dD.dx = Dx - Dcenter;

    float3 Py = Pnostereo;
    float3 Dy = transform_perspective(&rastertocamera,
                                      make_float3(raster.x, raster.y + 1.0f, 0.0f));
    Dy = normalize(transform_direction(&cameratoworld, Dy));
    spherical_stereo_transform(&kernel_data.cam, &Py, &Dy);

    dP.dy = Py - Pcenter;
    dD.dy = Dy - Dcenter;
    ray->dD = differential_make_compact(dD) * kernel_data.cam.differential_scale;
    ray->dP = differential_make_compact(dP) * kernel_data.cam.differential_scale;
#endif
  }

  /* clipping */
  const float z_inv = 1.0f / normalize(Pcamera).z;
  const float nearclip = intrinsic.projection.x * z_inv;
  ray->P += nearclip * ray->D;
  ray->dP += nearclip * ray->dD;
  ray->tmin = 0.0f;
  ray->tmax = (intrinsic.projection.y - intrinsic.projection.x) * z_inv;

  return weight;
}

/* Orthographic Camera */
ccl_device Spectrum camera_sample_orthographic(KernelGlobals kg,
                                               const float2 raster_xy,
                                               const float2 rand_lens,
                                               ccl_private Ray *ray)
{
  /* create ray form raster position */
  const ProjectionTransform rastertocamera = kernel_data.cam.rastertocamera;
  /* Shutter-sampled projection (orthographic scale), only with motion blur. */
  const bool sampled_intrinsic = kernel_data.cam.num_intrinsic_motion_steps &&
                                 kernel_data.cam.shuttertime != -1.0f;
  const KernelCameraIntrinsic intrinsic = camera_intrinsic_at(
      &kernel_data.cam,
      kernel_data_array(camera_intrinsic_motion),
      sampled_intrinsic ? ray->time : -1.0f);
  const float3 Pcamera = sampled_intrinsic ?
                             camera_intrinsic_raster(&kernel_data.cam, intrinsic, raster_xy) :
                             transform_perspective(&rastertocamera, make_float3(raster_xy));

  float3 P;
  float3 D = make_float3(0.0f, 0.0f, 1.0f);
  Spectrum weight = one_spectrum();

  /* modify ray for depth of field */
  const float4 optics = camera_sample_dof(&kernel_data.cam,
                                         kernel_data_array(camera_dof_motion), ray->time);
  const float aperturesize = optics.x;

  if (aperturesize > 0.0f) {
    /* sample point on aperture */
    const float2 lens_uv = camera_sample_aperture(&kernel_data.cam,
                                                  kernel_data_array(camera_aperture_image),
                                                  optics.z,
                                                  1.0f / optics.w,
                                                  rand_lens,
                                                  &weight) *
                           aperturesize;

    /* compute point on plane of focus */
    const float3 lens_uvw = make_float3(lens_uv);
    const float3 focus_direction = make_float3(-lens_uvw.x / optics.y,
                                               -lens_uvw.y / optics.y, 1.0f);
    D = camera_dof_normalize(focus_direction);
    /* Compute position the ray will be if it traveled until it intersected the near clip plane.
     * This allows for correct DOF while allowing near clipping. */
    P = Pcamera + lens_uvw + focus_direction * intrinsic.projection.x;
  }
  else {
    P = Pcamera + make_float3(0.0f, 0.0f, intrinsic.projection.x);
  }
  /* transform ray from camera to world */
  Transform cameratoworld = kernel_data.cam.cameratoworld;

  if (kernel_data.cam.num_motion_steps) {
    transform_motion_array_interpolate(&cameratoworld,
                                       kernel_data_array(camera_motion),
                                       kernel_data.cam.num_motion_steps,
                                       ray->time);
  }

  ray->P = transform_point(&cameratoworld, P);
  ray->D = normalize(transform_direction(&cameratoworld, D));

#ifdef __RAY_DIFFERENTIALS__
  /* ray differential */
  differential3 dP;
  const float intrinsic_scale = sampled_intrinsic ?
                                    intrinsic.projection.w /
                                        kernel_data.cam.intrinsic.projection.w :
                                    1.0f;
  dP.dx = make_float3(kernel_data.cam.dx) * intrinsic_scale;
  dP.dy = make_float3(kernel_data.cam.dy) * intrinsic_scale;

  ray->dP = differential_make_compact(dP) * kernel_data.cam.differential_scale;
  ray->dD = differential_zero_compact();
#endif

  /* clipping */
  ray->tmin = 0.0f;
  ray->tmax = intrinsic.projection.y - intrinsic.projection.x;

  return weight;
}

/* Custom Camera */

ccl_device_inline void camera_sample_to_ray(ccl_constant KernelCamera *cam,
                                            const ccl_global DecomposedTransform *cam_motion,
                                            float3 P,
                                            float3 D,
#ifdef __RAY_DIFFERENTIALS__
                                            float3 Pcenter,
                                            float3 Dcenter,
                                            float3 Px,
                                            float3 Dx,
                                            float3 Py,
                                            float3 Dy,
#endif
                                            ccl_private Ray *ray)
{
  /* Transform the ray from camera to world. */
  Transform cameratoworld = cam->cameratoworld;

  if (cam->num_motion_steps) {
    transform_motion_array_interpolate(
        &cameratoworld, cam_motion, cam->num_motion_steps, ray->time);
  }

  /* Stereo transform */
  const bool use_stereo = cam->interocular_offset != 0.0f;
  if (use_stereo) {
    spherical_stereo_transform(cam, &P, &D);
  }

  P = transform_point(&cameratoworld, P);
  D = normalize(transform_direction(&cameratoworld, D));

  ray->P = P;
  ray->D = D;

#ifdef __RAY_DIFFERENTIALS__
  if (use_stereo) {
    spherical_stereo_transform(cam, &Pcenter, &Dcenter);
    spherical_stereo_transform(cam, &Px, &Dx);
    spherical_stereo_transform(cam, &Py, &Dy);

    differential3 dP;
    Pcenter = transform_point(&cameratoworld, Pcenter);
    dP.dx = transform_point(&cameratoworld, Px) - Pcenter;
    dP.dy = transform_point(&cameratoworld, Py) - Pcenter;
    ray->dP = differential_make_compact(dP) * cam->differential_scale;
  }
  else {
    ray->dP = differential_zero_compact();
  }

  differential3 dD;
  Dcenter = normalize(transform_direction(&cameratoworld, Dcenter));
  dD.dx = normalize(transform_direction(&cameratoworld, Dx)) - Dcenter;
  dD.dy = normalize(transform_direction(&cameratoworld, Dy)) - Dcenter;
  ray->dD = differential_make_compact(dD) * cam->differential_scale;
#endif

  /* clipping */
  const float nearclip = cam->nearclip;
  ray->P += nearclip * ray->D;
  ray->dP += nearclip * ray->dD;
  ray->tmin = 0.0f;
  ray->tmax = cam->cliplength;
}

ccl_device_inline Spectrum camera_sample_custom(KernelGlobals kg,
                                                ccl_constant KernelCamera *cam,
                                                const ccl_global DecomposedTransform *cam_motion,
                                                const float2 raster,
                                                const float2 rand_lens,
                                                ccl_private Ray *ray,
                                                ccl_private int &r_cache_miss)
{
#ifdef WITH_OSL
  /* Transform raster position to camera space. */
  const ProjectionTransform rastertocamera = cam->rastertocamera;
  float3 sensor = transform_perspective(&rastertocamera, make_float3(raster.x, raster.y, 0.0f));
  float3 dSdx = transform_perspective_direction(&rastertocamera, make_float3(1.0f, 0.0f, 0.0f));
  float3 dSdy = transform_perspective_direction(&rastertocamera, make_float3(0.0f, 1.0f, 0.0f));

  ShaderDataTinyStorage sd_storage = {};
  ccl_private ShaderData *sd = AS_SHADER_DATA(&sd_storage);
  sd->object = OBJECT_NONE;
  sd->prim = PRIM_NONE;
  sd->shader = SHADER_NONE;
  sd->type = PRIMITIVE_NONE;
  sd->runtime_flag = 0;
  sd->opposite_ior = 1.0f;
  sd->medium_ior = 1.0f;
  sd->shader_flag = 0;

  /* Execute OSL shader to sample position, direction, transmission and clip range. */
  packed_float3 P, dPdx, dPdy, D, dDdx, dDdy, throughput;
  float2 clip;
  r_cache_miss = false;
  throughput = osl_eval_camera(
      kg, sd, sensor, dSdx, dSdy, rand_lens, P, dPdx, dPdy, D, dDdx, dDdy, clip);
  if (sd->runtime_flag & SR_CACHE_MISS) {
    r_cache_miss = true;
    return zero_spectrum();
  }
  /* Zero throughput indicates failed sampling. */
  if (is_zero(throughput)) {
    return zero_spectrum();
  }

  camera_sample_to_ray(cam,
                       cam_motion,
                       P,
                       D,
#  ifdef __RAY_DIFFERENTIALS__
                       P,
                       D,
                       P + dPdx,
                       D + dDdx,
                       P + dPdy,
                       D + dDdy,
#  endif
                       ray);

  /* A clip range output (near, far distance along the ray from the position) replaces the
   * camera's clip start and end. Shaders without it leave (0, 0). */
  if (clip.y > clip.x && clip.x >= 0.0f) {
    const float shift = clip.x - cam->nearclip;
    ray->P += shift * ray->D;
    ray->dP += shift * ray->dD;
    ray->tmax = clip.y - clip.x;
  }

  return throughput;
#else
  (void)kg;
  (void)cam;
  (void)cam_motion;
  (void)raster;
  (void)rand_lens;
  (void)ray;
  (void)r_cache_miss;
  return zero_spectrum();
#endif
}

/* Panorama Camera */

ccl_device_inline float3 camera_panorama_direction(ccl_constant KernelCamera *cam,
                                                   const float x,
                                                   const float y,
                                                   const KernelCameraIntrinsic intrinsic)
{
  const ProjectionTransform rastertocamera = cam->rastertocamera;
  const float3 Pcamera = transform_perspective(&rastertocamera, make_float3(x, y, 0.0f));
  return panorama_to_direction(cam, intrinsic, Pcamera.x, Pcamera.y);
}

ccl_device_inline Spectrum
camera_sample_panorama(ccl_constant KernelCamera *cam,
                       const ccl_global DecomposedTransform *cam_motion,
                       const ccl_global float4 *dof_motion,
                       const ccl_global KernelCameraIntrinsic *intrinsic_motion,
                       const ccl_global float *aperture_image,
                       const float2 raster,
                       const float2 rand_lens,
                       ccl_private Ray *ray)
{
  /* Create ray from raster position. */
  float3 P = zero_float3();
  Spectrum weight = one_spectrum();
  /* Shutter-sampled panorama parameters, only with motion blur. */
  const bool sampled_intrinsic = cam->num_intrinsic_motion_steps && intrinsic_motion != nullptr &&
                                 cam->shuttertime != -1.0f;
  const KernelCameraIntrinsic intrinsic = camera_intrinsic_at(
      cam, intrinsic_motion, sampled_intrinsic ? ray->time : -1.0f);
  float3 D = camera_panorama_direction(cam, raster.x, raster.y, intrinsic);

#ifdef __RAY_DIFFERENTIALS__
  /* Ray differentials, computed from scratch using the raster coordinates
   * because we don't want to be affected by depth of field. We compute
   * ray origin and direction for the center and two neighboring pixels
   * and simply take their differences. */
  float3 Dcenter = D;
  float3 Dx = camera_panorama_direction(cam, raster.x + 1.0f, raster.y, intrinsic);
  float3 Dy = camera_panorama_direction(cam, raster.x, raster.y + 1.0f, intrinsic);
#endif

  /* Here, zero indicates failed sampling, e.g. when the raster position is outside
   * the fisheye lens. */
  if (is_zero(D)) {
    return zero_spectrum();
  }

  /* Perform depth-of-field sampling. */
  const float4 optics = camera_sample_dof(cam, dof_motion, ray->time);
  const float aperturesize = optics.x;

  if (aperturesize > 0.0f) {
    /* Sample a point on the aperture. */
    const float2 lens_uv =
        camera_sample_aperture(
            cam, aperture_image, optics.z, 1.0f / optics.w, rand_lens, &weight) *
        aperturesize;

    /* Compute the intersection of the original ray with the focal plane. */
    const float3 Dfocus = normalize(D);

    /* Calculate orthonormal coordinate system perpendicular to Dfocus. The first axis is the view
     * direction of the camera, so U turns around the image center: an aperture image needs U to the
     * right and V up instead. */
    float3 U = (cam->aperture_image_width) ?
                   cross(Dfocus, make_float3(0.0f, 0.0f, 1.0f)) :
                   make_float3(1.0f, 0.0f, 0.0f) - Dfocus.x * Dfocus;
    if (len_squared(U) < 1e-12f) {
      U = make_float3(0.0f, 1.0f, 0.0f) - Dfocus.y * Dfocus;
    }
    U = normalize(U);
    const float3 V = normalize((cam->aperture_image_width) ? cross(U, Dfocus) :
                                                             cross(Dfocus, U));

    /* Compute new ray by shifting its origin (to account for aperture position) and
     * setting its direction to meet the original ray at the focal plane. */
    P = U * lens_uv.x + V * lens_uv.y;
    D = camera_dof_normalize(Dfocus - P / optics.y);
  }

  camera_sample_to_ray(cam,
                       cam_motion,
                       P,
                       D,
#ifdef __RAY_DIFFERENTIALS__
                       zero_float3(),
                       Dcenter,
                       zero_float3(),
                       Dx,
                       zero_float3(),
                       Dy,
#endif
                       ray);

  if (sampled_intrinsic) {
    /* camera_sample_to_ray clipped with the requested-frame planes. */
    const float clip_delta = intrinsic.projection.x - cam->nearclip;
    ray->P += clip_delta * ray->D;
    ray->dP += clip_delta * ray->dD;
    ray->tmax = intrinsic.projection.y - intrinsic.projection.x;
  }
  return weight;
}

/* Common */

/* Generates an outgoing camera ray for the given raster position and random inputs.
 * Returns camera sensitivity (used to initialize path throughput). */
ccl_device_inline Spectrum camera_sample(KernelGlobals kg,
                                         const int x,
                                         const int y,
                                         const float2 filter_uv,
                                         const float time,
                                         const float2 lens_uv,
                                         ccl_private Ray *ray,
                                         ccl_private int &r_cache_miss)
{
  float2 raster = make_float2(x, y);

  /* pixel filter */
  if (kernel_data.integrator.pixel_jitter.x == FLT_MAX) {
    const int filter_table_offset = kernel_data.tables.filter_table_offset;
    raster.x += lookup_table_read(kg, filter_uv.x, filter_table_offset, FILTER_TABLE_SIZE);
    raster.y += lookup_table_read(kg, filter_uv.y, filter_table_offset, FILTER_TABLE_SIZE);
  }
  else {
    raster += -kernel_data.integrator.pixel_jitter;
    /* hdCycles: the pixel filter around the jittered point (Pixel Filter jitter of a DLSS final
     * upscale). The table is centred on 0.5. */
    if (kernel_data.integrator.pixel_jitter_filter) {
      const int table_offset = kernel_data.tables.filter_table_offset;
      raster.x += lookup_table_read(kg, filter_uv.x, table_offset, FILTER_TABLE_SIZE) - 0.5f;
      raster.y += lookup_table_read(kg, filter_uv.y, table_offset, FILTER_TABLE_SIZE) - 0.5f;
    }
  }

  /* motion blur */
  if (kernel_data.cam.shuttertime == -1.0f) {
    ray->time = 0.5f;
  }
  else {
    /* TODO(sergey): Such lookup is unneeded when there's rolling shutter
     * effect in use but rolling shutter duration is set to 0.0.
     */
    const int shutter_table_offset = kernel_data.cam.shutter_table_offset;
    ray->time = lookup_table_read(kg, time, shutter_table_offset, SHUTTER_TABLE_SIZE);
    /* TODO(sergey): Currently single rolling shutter effect type only
     * where scan-lines are acquired from top to bottom and whole scan-line
     * is acquired at once (no delay in acquisition happens between pixels
     * of single scan-line).
     *
     * Might want to support more models in the future.
     */
    if (kernel_data.cam.rolling_shutter_type) {
      /* Time corresponding to a fully rolling shutter only effect:
       * top of the frame is time 0.0, bottom of the frame is time 1.0.
       */
      const float time = 1.0f - (float)y / kernel_data.cam.height;
      const float duration = kernel_data.cam.rolling_shutter_duration;
      if (duration != 0.0f) {
        /* This isn't fully physical correct, but lets us to have simple
         * controls in the interface. The idea here is basically sort of
         * linear interpolation between how much rolling shutter effect
         * exist on the frame and how much of it is a motion blur effect.
         */
        ray->time = (ray->time - 0.5f) * duration;
        ray->time += (time - 0.5f) * (1.0f - duration) + 0.5f;
      }
      else {
        ray->time = time;
      }
    }
  }

  /* sample */
  r_cache_miss = false;
  if (kernel_data.cam.type == CAMERA_PERSPECTIVE) {
    return camera_sample_perspective(kg, raster, lens_uv, ray);
  }
  if (kernel_data.cam.type == CAMERA_ORTHOGRAPHIC) {
    return camera_sample_orthographic(kg, raster, lens_uv, ray);
  }
  if (kernel_data.cam.type == CAMERA_PANORAMA) {
    const ccl_global DecomposedTransform *cam_motion = kernel_data_array(camera_motion);
    return camera_sample_panorama(&kernel_data.cam,
                                  cam_motion,
                                  kernel_data_array(camera_dof_motion),
                                  kernel_data_array(camera_intrinsic_motion),
                                  kernel_data_array(camera_aperture_image),
                                  raster,
                                  lens_uv,
                                  ray);
  }
  if (kernel_data.cam.type == CAMERA_CUSTOM) {
    const ccl_global DecomposedTransform *cam_motion = kernel_data_array(camera_motion);
    return camera_sample_custom(
        kg, &kernel_data.cam, cam_motion, raster, lens_uv, ray, r_cache_miss);
  }
  kernel_assert(false);
  return zero_spectrum();
}

/* Utilities */

ccl_device_inline float3 camera_position(KernelGlobals kg)
{
  const Transform cameratoworld = kernel_data.cam.cameratoworld;
  return make_float3(cameratoworld.x.w, cameratoworld.y.w, cameratoworld.z.w);
}

ccl_device_inline float camera_distance(KernelGlobals kg, const float3 P)
{
  const Transform cameratoworld = kernel_data.cam.cameratoworld;
  const float3 camP = make_float3(cameratoworld.x.w, cameratoworld.y.w, cameratoworld.z.w);

  if (kernel_data.cam.type == CAMERA_ORTHOGRAPHIC) {
    const float3 camD = make_float3(cameratoworld.x.z, cameratoworld.y.z, cameratoworld.z.z);
    return fabsf(dot((P - camP), camD));
  }
  return len(P - camP);
}

ccl_device_inline float camera_z_depth(KernelGlobals kg, const float3 P)
{
  if (kernel_data.cam.type == CAMERA_PERSPECTIVE || kernel_data.cam.type == CAMERA_ORTHOGRAPHIC) {
    const Transform worldtocamera = kernel_data.cam.worldtocamera;
    return transform_point(&worldtocamera, P).z;
  }
  const Transform cameratoworld = kernel_data.cam.cameratoworld;
  const float3 camP = make_float3(cameratoworld.x.w, cameratoworld.y.w, cameratoworld.z.w);
  return len(P - camP);
}

ccl_device_inline float3 camera_direction_from_point(KernelGlobals kg, const float3 P)
{
  const Transform cameratoworld = kernel_data.cam.cameratoworld;

  if (kernel_data.cam.type == CAMERA_ORTHOGRAPHIC) {
    const float3 camD = make_float3(cameratoworld.x.z, cameratoworld.y.z, cameratoworld.z.z);
    return -camD;
  }
  const float3 camP = make_float3(cameratoworld.x.w, cameratoworld.y.w, cameratoworld.z.w);
  return normalize(camP - P);
}

ccl_device_inline float3 camera_world_to_ndc(KernelGlobals kg,
                                             ccl_private ShaderData *sd,
                                             float3 P)
{
  /* Shutter-sampled projection at the shading time, only with motion blur. */
  const bool sampled_intrinsic = kernel_data.cam.num_intrinsic_motion_steps &&
                                 kernel_data.cam.shuttertime != -1.0f;
  const KernelCameraIntrinsic intrinsic = camera_intrinsic_at(
      &kernel_data.cam,
      kernel_data_array(camera_intrinsic_motion),
      sampled_intrinsic ? sd->time : -1.0f);
  if (sampled_intrinsic &&
      (kernel_data.cam.type == CAMERA_PERSPECTIVE || kernel_data.cam.type == CAMERA_ORTHOGRAPHIC))
  {
    if (sd->object == PRIM_NONE && kernel_data.cam.type == CAMERA_PERSPECTIVE) {
      P += camera_position(kg);
    }
    const Transform tfm = kernel_data.cam.worldtocamera;
    return camera_intrinsic_project(&kernel_data.cam, intrinsic, transform_point(&tfm, P));
  }
  if (kernel_data.cam.type == CAMERA_PERSPECTIVE || kernel_data.cam.type == CAMERA_ORTHOGRAPHIC) {
    /* perspective / ortho */
    if (sd->object == PRIM_NONE && kernel_data.cam.type == CAMERA_PERSPECTIVE) {
      P += camera_position(kg);
    }

    const ProjectionTransform tfm = kernel_data.cam.worldtondc;
    return transform_perspective(&tfm, P);
  }
  /* panorama or custom */
  const Transform tfm = kernel_data.cam.worldtocamera;

  if (sd->object != OBJECT_NONE) {
    P = normalize(transform_point(&tfm, P));
  }
  else {
    P = normalize(transform_direction(&tfm, P));
  }

  if (kernel_data.cam.type == CAMERA_PANORAMA) {
    return make_float3(direction_to_panorama(&kernel_data.cam, intrinsic, P));
  }
  /* TODO: Fall back to camera coordinates until we have inverse mappings for custom cameras. */
  return P;
}

/* Panoramic longitude repeats every full turn, including partial or offset
 * longitude windows. Motion follows the shortest angular displacement across
 * the seam, rather than a jump by the complete image period. */
ccl_device_inline float panorama_motion_wrap(ccl_constant KernelCamera *cam,
                                             const KernelCameraIntrinsic intrinsic,
                                             const float delta)
{
  float span;
  if (cam->panorama_type == PANORAMA_EQUIRECTANGULAR) {
    span = fabsf(intrinsic.equirectangular_range.x);
  }
  else if (cam->panorama_type == PANORAMA_CENTRAL_CYLINDRICAL) {
    span = fabsf(intrinsic.cylindrical_range.y - intrinsic.cylindrical_range.x);
  }
  else {
    return delta;
  }
  const float period = cam->width * (M_2PI_F / span);
  return isfinite_safe(period) && period > 0.0f ? delta - roundf(delta / period) * period : delta;
}

/* Camera space to raster for sampled projections, used by the motion pass. */
ccl_device_inline float3 camera_intrinsic_to_raster(ccl_constant KernelCamera *cam,
                                                    const KernelCameraIntrinsic intrinsic,
                                                    const float3 Pcamera)
{
  const float3 P = (cam->type == CAMERA_PANORAMA) ?
                       make_float3(direction_to_panorama(cam, intrinsic, normalize(Pcamera))) :
                       camera_intrinsic_project(cam, intrinsic, Pcamera);
  return make_float3(P.x * cam->width, P.y * cam->height, 0.0f);
}

/* Motion vector for motion pass */

ccl_device_forceinline float4 camera_motion_vector(KernelGlobals kg,
                                                   float3 motion_center,
                                                   float3 motion_pre,
                                                   float3 motion_post)
{
  Transform tfm;

  /* Full intrinsic samples use world-to-camera endpoint transforms followed
   * by their own projection. The static/legacy perspective path below retains
   * precomputed world-to-raster matrices; custom inverse mapping is unchanged. */
  const KernelCameraIntrinsic pre_intrinsic = camera_intrinsic_at(
      &kernel_data.cam, kernel_data_array(camera_intrinsic_motion), 0.0f);
  const KernelCameraIntrinsic post_intrinsic = camera_intrinsic_at(
      &kernel_data.cam, kernel_data_array(camera_intrinsic_motion), 1.0f);
  if (kernel_data.cam.num_intrinsic_motion_steps && kernel_data.cam.type != CAMERA_CUSTOM) {
    tfm = kernel_data.cam.worldtocamera;
    motion_center = camera_intrinsic_to_raster(
        &kernel_data.cam, kernel_data.cam.intrinsic, transform_point(&tfm, motion_center));
    tfm = kernel_data.cam.motion_pass_pre;
    motion_pre = camera_intrinsic_to_raster(
        &kernel_data.cam, pre_intrinsic, transform_point(&tfm, motion_pre));
    tfm = kernel_data.cam.motion_pass_post;
    motion_post = camera_intrinsic_to_raster(
        &kernel_data.cam, post_intrinsic, transform_point(&tfm, motion_post));
  }
  else if (kernel_data.cam.type == CAMERA_CUSTOM) {
    /* TODO: Custom cameras don't have inverse mappings yet, so we fall back to
     * camera-space vectors here for now. */
    tfm = kernel_data.cam.worldtocamera;
    motion_center = normalize(transform_point(&tfm, motion_center));

    tfm = kernel_data.cam.motion_pass_pre;
    motion_pre = normalize(transform_point(&tfm, motion_pre));

    tfm = kernel_data.cam.motion_pass_post;
    motion_post = normalize(transform_point(&tfm, motion_post));
  }
  else if (kernel_data.cam.type != CAMERA_PANORAMA) {
    /* Perspective and orthographics camera use the world-to-raster matrix. */
    ProjectionTransform projection = kernel_data.cam.worldtoraster;
    motion_center = transform_perspective(&projection, motion_center);

    projection = kernel_data.cam.perspective_pre;
    motion_pre = transform_perspective(&projection, motion_pre);

    projection = kernel_data.cam.perspective_post;
    motion_post = transform_perspective(&projection, motion_post);
  }
  else {
    /* Panorama cameras have their own inverse mappings. */
    tfm = kernel_data.cam.worldtocamera;
    motion_center = normalize(transform_point(&tfm, motion_center));
    motion_center = make_float3(direction_to_panorama(&kernel_data.cam, motion_center));
    motion_center.x *= kernel_data.cam.width;
    motion_center.y *= kernel_data.cam.height;

    tfm = kernel_data.cam.motion_pass_pre;
    motion_pre = normalize(transform_point(&tfm, motion_pre));
    motion_pre = make_float3(direction_to_panorama(&kernel_data.cam, motion_pre));
    motion_pre.x *= kernel_data.cam.width;
    motion_pre.y *= kernel_data.cam.height;

    tfm = kernel_data.cam.motion_pass_post;
    motion_post = normalize(transform_point(&tfm, motion_post));
    motion_post = make_float3(direction_to_panorama(&kernel_data.cam, motion_post));
    motion_post.x *= kernel_data.cam.width;
    motion_post.y *= kernel_data.cam.height;
  }

  motion_pre = motion_pre - motion_center;
  motion_post = motion_center - motion_post;
  if (kernel_data.cam.type == CAMERA_PANORAMA) {
    motion_pre.x = panorama_motion_wrap(&kernel_data.cam, pre_intrinsic, motion_pre.x);
    motion_post.x = panorama_motion_wrap(&kernel_data.cam, post_intrinsic, motion_post.x);
  }

  return make_float4(motion_pre.x, motion_pre.y, motion_post.x, motion_post.y);
}

/* With motion blur, pre and post are at the shutter ends (camera motion_pass_pre/post and the
 * object and vertex motion at shutter times 0 and 1) and the hit is at any time between them.
 * The centre cancels in the sum of both halves, which is the motion over the shutter: scaled to
 * one frame (shuttertime is in frames), both halves are that motion at constant speed. Without
 * motion blur shuttertime is -1 and the frame vectors stay as they are. */
ccl_device_forceinline float4 camera_motion_vector_shutter(KernelGlobals kg, const float4 motion)
{
  const float shuttertime = kernel_data.cam.shuttertime;
  if (!(shuttertime > 0.0f)) {
    return motion;
  }
  const float x = (motion.x + motion.z) / shuttertime;
  const float y = (motion.y + motion.w) / shuttertime;
  return make_float4(x, y, x, y);
}

ccl_device_forceinline float4 camera_motion_vector_direction(KernelGlobals kg,
                                                             const float3 P,
                                                             const float3 D)
{
  Transform tfm;
  float3 motion_center;
  float3 motion_pre;
  float3 motion_post;

  /* Camera motion, for perspective/orthographic motion.pre/post will be a
   * world-to-raster matrix, for panorama it's world-to-camera, for custom
   * we fall back to the world position until we have inverse mapping for it */
  const KernelCameraIntrinsic pre_intrinsic = camera_intrinsic_at(
      &kernel_data.cam, kernel_data_array(camera_intrinsic_motion), 0.0f);
  const KernelCameraIntrinsic post_intrinsic = camera_intrinsic_at(
      &kernel_data.cam, kernel_data_array(camera_intrinsic_motion), 1.0f);
  if (kernel_data.cam.num_intrinsic_motion_steps && kernel_data.cam.type != CAMERA_CUSTOM) {
    tfm = kernel_data.cam.worldtocamera;
    motion_center = camera_intrinsic_to_raster(
        &kernel_data.cam, kernel_data.cam.intrinsic, transform_direction(&tfm, D));
    tfm = kernel_data.cam.motion_pass_pre;
    motion_pre = camera_intrinsic_to_raster(
        &kernel_data.cam, pre_intrinsic, transform_direction(&tfm, D));
    tfm = kernel_data.cam.motion_pass_post;
    motion_post = camera_intrinsic_to_raster(
        &kernel_data.cam, post_intrinsic, transform_direction(&tfm, D));
  }
  else if (kernel_data.cam.type == CAMERA_CUSTOM) {
    /* TODO: Custom cameras don't have inverse mappings yet, so we fall back to
     * camera-space vectors here for now. */
    tfm = kernel_data.cam.worldtocamera;
    motion_center = normalize(transform_direction(&tfm, D));

    tfm = kernel_data.cam.motion_pass_pre;
    motion_pre = normalize(transform_direction(&tfm, D));

    tfm = kernel_data.cam.motion_pass_post;
    motion_post = normalize(transform_direction(&tfm, D));
  }
  else if (kernel_data.cam.type == CAMERA_ORTHOGRAPHIC) {
    /* For one orthographic camera matrix, all rays meet at the same point at infinity. When
     * rotating the camera, the motion vectors become infinite. To get reasonable values for both
     * translation/zoom and rotation, we use points far away:
     * - Rotation produces very large motion vectors pointing to outside the image, leading to
     * rejection of the history.
     * - Translation/zoom produce valid background motion vectors. */
    float3 point_far = P + D * 1e4f;

    ProjectionTransform projection = kernel_data.cam.worldtoraster;
    motion_center = transform_perspective(&projection, point_far);

    projection = kernel_data.cam.perspective_pre;
    motion_pre = transform_perspective(&projection, point_far);

    projection = kernel_data.cam.perspective_post;
    motion_post = transform_perspective(&projection, point_far);
  }
  else if (kernel_data.cam.type != CAMERA_PANORAMA) {
    /* Perspective and orthographics camera use the world-to-raster matrix. */
    ProjectionTransform projection = kernel_data.cam.worldtoraster;
    motion_center = transform_perspective_direction(&projection, D);

    projection = kernel_data.cam.perspective_pre;
    motion_pre = transform_perspective_direction(&projection, D);

    projection = kernel_data.cam.perspective_post;
    motion_post = transform_perspective_direction(&projection, D);
  }
  else {
    /* Panorama cameras have their own inverse mappings. */
    tfm = kernel_data.cam.worldtocamera;
    motion_center = normalize(transform_direction(&tfm, D));
    motion_center = make_float3(direction_to_panorama(&kernel_data.cam, motion_center));
    motion_center.x *= kernel_data.cam.width;
    motion_center.y *= kernel_data.cam.height;

    tfm = kernel_data.cam.motion_pass_pre;
    motion_pre = normalize(transform_direction(&tfm, D));
    motion_pre = make_float3(direction_to_panorama(&kernel_data.cam, motion_pre));
    motion_pre.x *= kernel_data.cam.width;
    motion_pre.y *= kernel_data.cam.height;

    tfm = kernel_data.cam.motion_pass_post;
    motion_post = normalize(transform_direction(&tfm, D));
    motion_post = make_float3(direction_to_panorama(&kernel_data.cam, motion_post));
    motion_post.x *= kernel_data.cam.width;
    motion_post.y *= kernel_data.cam.height;
  }

  motion_pre = motion_pre - motion_center;
  motion_post = motion_center - motion_post;
  if (kernel_data.cam.type == CAMERA_PANORAMA) {
    motion_pre.x = panorama_motion_wrap(&kernel_data.cam, pre_intrinsic, motion_pre.x);
    motion_post.x = panorama_motion_wrap(&kernel_data.cam, post_intrinsic, motion_post.x);
  }

  return make_float4(motion_pre.x, motion_pre.y, motion_post.x, motion_post.y);
}

CCL_NAMESPACE_END
