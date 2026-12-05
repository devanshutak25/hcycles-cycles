/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/globals.h"
#include "kernel/types.h"

#include "kernel/geom/gsplat_intersect.h"

CCL_NAMESPACE_BEGIN

/* Depth peeling of Gaussian splats: the splats along a ray segment are collected in depth order
 * in a small buffer (the k-buffer of [3dgrt2024]), composited front to back, and collected again
 * behind the last one until the segment is opaque or has no more splats.
 *
 * Splat objects with SD_OBJECT_GSPLAT_PEEL are never hit by rays with a visibility in
 * KernelBVH::gsplat_peel_visibility: the intersection functions skip them, the peel query of the
 * BVH backend records them instead. */

#if defined(__POINTCLOUD__) && defined(__GSPLATS__)

/* Splats collected by one peel query. Small on the GPU, which keeps it in local memory; on the CPU
 * each query is a full Embree traversal, so fewer and larger rounds are faster. */
#  ifdef __KERNEL_GPU__
#    define GSPLAT_PEEL_SIZE 16
#  else
#    define GSPLAT_PEEL_SIZE 64
#  endif
/* Splats with a lower opacity are skipped and the opacity is clamped, as in [3dgs2023]. Keeping
 * the faint splats changes a scan's coverage by under 1 % at 2-3 times the cost. */
#  define GSPLAT_PEEL_ALPHA_MIN (1.0f / 255.0f)
#  define GSPLAT_PEEL_ALPHA_MAX 0.99f

struct GSplatPeelBuffer {
  /* Sort key of the last composited splat: splats at or before it are not collected again. */
  float last_t;
  int last_object;
  int last_prim;

  int num;
  float t[GSPLAT_PEEL_SIZE];
  float alpha[GSPLAT_PEEL_SIZE];
  int object[GSPLAT_PEEL_SIZE];
  int prim[GSPLAT_PEEL_SIZE];
};

ccl_device_forceinline bool gsplat_peel_object(KernelGlobals kg,
                                               const int object,
                                               const uint visibility)
{
  return (visibility & kernel_data.bvh.gsplat_peel_visibility) &&
         !(visibility & PATH_RAY_VISIBILITY_GSPLAT_NO_PEEL) &&
         (kernel_data_fetch(object_flag, object) & SD_OBJECT_GSPLAT_PEEL);
}

/* Depth order, ties broken by object and primitive so every splat has one place. */
ccl_device_forceinline bool gsplat_peel_key_less(
    const float t0, const int object0, const int prim0, const float t1, const int object1,
    const int prim1)
{
  return t0 < t1 || (t0 == t1 && (object0 < object1 || (object0 == object1 && prim0 < prim1)));
}

ccl_device_forceinline void gsplat_peel_insert(ccl_private GSplatPeelBuffer &buffer,
                                               const float t,
                                               const float alpha,
                                               const int object,
                                               const int prim)
{
  if (!gsplat_peel_key_less(buffer.last_t, buffer.last_object, buffer.last_prim, t, object, prim))
  {
    return;
  }
  int i = buffer.num;
  if (i == GSPLAT_PEEL_SIZE) {
    if (!gsplat_peel_key_less(t,
                              object,
                              prim,
                              buffer.t[i - 1],
                              buffer.object[i - 1],
                              buffer.prim[i - 1]))
    {
      return;
    }
    i--;
  }
  /* A primitive can be reported more than once in one traversal (OptiX). */
  for (int j = 0; j < buffer.num; j++) {
    if (buffer.t[j] == t && buffer.object[j] == object && buffer.prim[j] == prim) {
      return;
    }
  }
  if (buffer.num < GSPLAT_PEEL_SIZE) {
    buffer.num++;
  }
  for (; i > 0 && gsplat_peel_key_less(t,
                                        object,
                                        prim,
                                        buffer.t[i - 1],
                                        buffer.object[i - 1],
                                        buffer.prim[i - 1]);
       i--)
  {
    buffer.t[i] = buffer.t[i - 1];
    buffer.alpha[i] = buffer.alpha[i - 1];
    buffer.object[i] = buffer.object[i - 1];
    buffer.prim[i] = buffer.prim[i - 1];
  }
  buffer.t[i] = t;
  buffer.alpha[i] = alpha;
  buffer.object[i] = object;
  buffer.prim[i] = prim;
}

/* Record a splat met by a peel query. Returns true when the buffer is full, so the caller can
 * shorten the ray to the last collected splat. */
ccl_device_forceinline bool gsplat_peel_record(KernelGlobals kg,
                                               ccl_private GSplatPeelBuffer &buffer,
                                               const float3 ray_P,
                                               const float3 ray_D,
                                               const float ray_tmin,
                                               const float ray_tmax,
                                               const uint visibility,
                                               const int object,
                                               const int prim,
                                               const float time,
                                               const int primitive_type)
{
  if (!(primitive_type & PRIMITIVE_GSPLAT) || !gsplat_peel_object(kg, object, visibility)) {
    return false;
  }
  float t;
  float opacity;
  if (gsplat_intersect_response(kg,
                                ray_P,
                                ray_D,
                                ray_tmin,
                                ray_tmax,
                                object,
                                prim,
                                time,
                                primitive_type,
                                t,
                                opacity) &&
      opacity >= GSPLAT_PEEL_ALPHA_MIN)
  {
    gsplat_peel_insert(buffer, t, fminf(opacity, GSPLAT_PEEL_ALPHA_MAX), object, prim);
  }
  return buffer.num == GSPLAT_PEEL_SIZE;
}

#endif

CCL_NAMESPACE_END
