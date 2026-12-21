/* SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#if defined(WITH_PATH_GUIDING)
#  include <openpgl/cpp/OpenPGL.h>  // IWYU pragma: export
#  include <openpgl/version.h>      // IWYU pragma: export
/* Guided Russian roulette needs the radiance caches and the image-space guiding buffer, both
 * experimental Open PGL build options. */
#  if defined(OPENPGL_RADIANCE_CACHES) && defined(OPENPGL_IMAGE_SPACE_GUIDING_BUFFER)
#    define WITH_GUIDED_RUSSIAN_ROULETTE
#  endif
#endif

#include "util/system.h"  // IWYU pragma: keep

CCL_NAMESPACE_BEGIN

static int guiding_device_type()
{
#if defined(WITH_PATH_GUIDING)
#  if defined(__ARM_NEON)
  return 8;
#  else
  if (system_cpu_support_avx2()) {
    return 8;
  }
  if (system_cpu_support_sse42()) {
    return 4;
  }
  return 0;
#  endif
#else
  return 0;
#endif
}

static inline bool guiding_supported()
{
  return guiding_device_type() != 0;
}

CCL_NAMESPACE_END
