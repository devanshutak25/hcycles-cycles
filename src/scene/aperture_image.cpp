/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Based on Image Iris of Cycles for Houdini
 * (https://github.com/karlisstigis/Cycles-for-Houdini, Apache-2.0). */

#include "scene/aperture_image.h"

#include <algorithm>

#include <OpenImageIO/imagebuf.h>
#include <OpenImageIO/imagebufalgo.h>

#include "util/color.h"
#include "util/image_metadata.h"
#include "util/log.h"
#include "util/math.h"

CCL_NAMESPACE_BEGIN

/* The kernel samples constant pixels: enlarge small images smoothly, so that they show no pixels
 * in large highlights, and shrink large ones to save memory. */
static constexpr int APERTURE_IMAGE_MIN_SIZE = 256;
static constexpr int APERTURE_IMAGE_MAX_SIZE = 1024;

bool ApertureImage::load(const string &filepath)
{
  ImageMetaData metadata;
  metadata.colorspace = u_colorspace_auto;
  if (!metadata.oiio_load_metadata(filepath)) {
    LOG_WARNING << "Aperture image " << filepath << " can not be read, rendering without it.";
    return false;
  }
  const int64_t size = std::max(metadata.width, metadata.height);
  if (size < 1) {
    LOG_WARNING << "Aperture image " << filepath << " has no pixels.";
    return false;
  }

  /* Detect the color space from the type of the file, then read as float. */
  metadata.finalize();
  metadata.make_float();
  const int64_t num_pixels = metadata.width * metadata.height;
  vector<float> file_pixels(num_pixels * max(metadata.channels, 4));
  if (!metadata.oiio_load_pixels(filepath, file_pixels.data())) {
    LOG_WARNING << "Aperture image " << filepath << " failed to load.";
    return false;
  }
  metadata.conform_pixels(file_pixels.data());

  vector<float4> pixels(num_pixels);
  for (int64_t i = 0; i < num_pixels; i++) {
    const float *p = file_pixels.data() + i * (metadata.is_rgba() ? 4 : 1);
    pixels[i] = metadata.is_rgba() ? make_float4(p[0], p[1], p[2], p[3]) :
                                     make_float4(p[0], p[0], p[0], 1.0f);
    if (metadata.is_compressible_as_srgb) {
      pixels[i] = color_srgb_to_linear_v4(pixels[i]);
    }
  }

  int new_width = int(metadata.width);
  int new_height = int(metadata.height);
  if (size < APERTURE_IMAGE_MIN_SIZE) {
    const int scale = int(divide_up(APERTURE_IMAGE_MIN_SIZE, size));
    new_width *= scale;
    new_height *= scale;
  }
  else if (size > APERTURE_IMAGE_MAX_SIZE) {
    new_width = max(int(metadata.width * APERTURE_IMAGE_MAX_SIZE / size), 1);
    new_height = max(int(metadata.height * APERTURE_IMAGE_MAX_SIZE / size), 1);
  }
  if (new_width != metadata.width || new_height != metadata.height) {
    const OIIO::ImageBuf source(
        OIIO::ImageSpec(int(metadata.width), int(metadata.height), 4, TypeDesc::FLOAT),
        pixels.data());
    vector<float4> new_pixels(size_t(new_width) * new_height);
    OIIO::ImageBuf resized(OIIO::ImageSpec(new_width, new_height, 4, TypeDesc::FLOAT),
                           new_pixels.data());
    if (!OIIO::ImageBufAlgo::resize(resized, source, "triangle")) {
      LOG_WARNING << "Aperture image " << filepath << " failed to resize: " << resized.geterror();
      return false;
    }
    pixels.swap(new_pixels);
  }

  if (!build(pixels.data(), new_width, new_height)) {
    LOG_WARNING << "Aperture image " << filepath << " is black.";
    return false;
  }
  return true;
}

bool ApertureImage::build(const float4 *pixels, const int width, const int height)
{
  /* Running sum in double precision, then divided by the last sum. The last interval with light
   * and all after it end at exactly 1, so that no interval without light can be picked. */
  const auto normalize_cdf = [](const vector<double> &sums, float *cdf) {
    const double total = sums.back();
    for (size_t i = 0; i < sums.size(); i++) {
      cdf[i] = (total > 0.0) ? float(sums[i] / total) : 0.0f;
    }
  };

  this->width = width;
  this->height = height;
  table.clear();
  table.resize((height + 1) + size_t(height) * (width + 1) + size_t(height) * width * 3);
  float *rgb = table.data() + (height + 1) + size_t(height) * (width + 1);

  vector<double> row_sums(height + 1, 0.0);
  vector<double> sums(width + 1, 0.0);
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x++) {
      const float3 color = max(make_float3(pixels[size_t(y) * width + x]), zero_float3());
      const float brightness = average(color);
      sums[x + 1] = sums[x] + brightness;
      const float3 weight = (brightness > 0.0f) ? color / brightness : one_float3();
      *rgb++ = weight.x;
      *rgb++ = weight.y;
      *rgb++ = weight.z;
    }
    normalize_cdf(sums, table.data() + (height + 1) + size_t(y) * (width + 1));
    row_sums[y + 1] = row_sums[y] + sums[width];
  }
  normalize_cdf(row_sums, table.data());

  return row_sums[height] > 0.0;
}

CCL_NAMESPACE_END
