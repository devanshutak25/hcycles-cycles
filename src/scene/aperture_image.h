/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Based on Image Iris of Cycles for Houdini
 * (https://github.com/karlisstigis/Cycles-for-Houdini, Apache-2.0). */

#pragma once

#include "util/string.h"
#include "util/types.h"
#include "util/vector.h"

CCL_NAMESPACE_BEGIN

/* The sampling table of an image that shapes the camera aperture (out of focus highlights), for
 * camera_sample_aperture_image in the kernel. */
class ApertureImage {
 public:
  int width = 0;
  int height = 0;
  /* CDF of the rows (height + 1), then the CDF of the pixels of each row (width + 1 each), then
   * the RGB of the pixels divided by its average. */
  vector<float> table;

  /* Read an image file. Its brightness is relative: only the shape matters, not the exposure.
   * False, with a warning, for files that can not be read or have no light. */
  bool load(const string &filepath);

  /* Build the table from scene linear RGBA pixels, bottom row first. False if all are black. */
  bool build(const float4 *pixels, const int width, const int height);
};

CCL_NAMESPACE_END
