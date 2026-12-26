/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "scene/aperture_image.h"

#include "kernel/camera/camera.h"

CCL_NAMESPACE_BEGIN

/* Samples of a regular grid of random numbers, counted per pixel of the image. */
static vector<float> histogram(const ApertureImage &image, const float rotation = 0.0f)
{
  KernelCamera cam = {};
  cam.aperture_image_width = image.width;
  cam.aperture_image_height = image.height;
  const int size = max(image.width, image.height);
  const int num = 400;
  vector<float> count(size * size, 0.0f);
  for (int i = 0; i < num * num; i++) {
    const float2 rand = make_float2((i % num + 0.5f) / num, (i / num + 0.5f) / num);
    Spectrum weight;
    const float2 p = camera_sample_aperture(
        &cam, image.table.data(), rotation, 1.0f, rand, &weight);
    const int x = clamp(int((p.x * 0.5f + 0.5f) * size), 0, size - 1);
    const int y = clamp(int((p.y * 0.5f + 0.5f) * size), 0, size - 1);
    count[y * size + x] += 1.0f / (num * num);
  }
  return count;
}

TEST(ApertureImage, distribution)
{
  /* Dark pixels in the corners and a dark first row. */
  const float value[4][4] = {{0, 0, 0, 0}, {0, 1, 2, 0}, {3, 0, 0, 4}, {0, 5, 1, 0}};
  vector<float4> pixels;
  for (const auto &row : value) {
    for (const float v : row) {
      pixels.push_back(make_float4(v, v, v, 1.0f) * 7.0f);
    }
  }
  ApertureImage image;
  EXPECT_TRUE(image.build(pixels.data(), 4, 4));
  const vector<float> count = histogram(image);
  /* Quarter turn to the left: (x, y) -> (-y, x). */
  const vector<float> turned = histogram(image, M_PI_2_F);
  for (int y = 0; y < 4; y++) {
    for (int x = 0; x < 4; x++) {
      EXPECT_NEAR(count[y * 4 + x], value[y][x] / 16.0f, 2e-3f);
      EXPECT_NEAR(turned[x * 4 + (3 - y)], value[y][x] / 16.0f, 2e-3f);
    }
  }
}

TEST(ApertureImage, dark_pixels_get_no_samples)
{
  /* One bright pixel: also the ends of the random numbers must hit it. */
  vector<float4> pixels(5 * 3, zero_float4());
  pixels[1 * 5 + 3] = make_float4(0.0f, 1e-6f, 0.0f, 1.0f);
  ApertureImage image;
  EXPECT_TRUE(image.build(pixels.data(), 5, 3));
  KernelCamera cam = {};
  cam.aperture_image_width = 5;
  cam.aperture_image_height = 3;
  for (const float u : {0.0f, 0.5f, 0.99999994f}) {
    Spectrum weight;
    const float2 p = camera_sample_aperture(
        &cam, image.table.data(), 0.0f, 1.0f, make_float2(u, u), &weight);
    /* The image keeps its aspect ratio: 5 pixels span 2. */
    EXPECT_NEAR(p.x, (3.0f + u) * 0.4f - 1.0f, 1e-6f);
    EXPECT_NEAR(p.y, (1.0f + u) * 0.4f - 0.6f, 1e-6f);
  }
}

TEST(ApertureImage, color)
{
  const float4 pixels[4] = {make_float4(1.0f, 0.0f, 0.0f, 1.0f),
                            make_float4(0.2f, 0.4f, 0.9f, 1.0f),
                            zero_float4(),
                            make_float4(0.0f, 5.0f, 0.0f, 1.0f)};
  ApertureImage image;
  EXPECT_TRUE(image.build(pixels, 2, 2));
  KernelCamera cam = {};
  cam.aperture_image_width = 2;
  cam.aperture_image_height = 2;
  const int num = 300;
  float3 sum = zero_float3();
  for (int i = 0; i < num * num; i++) {
    const float2 rand = make_float2((i % num + 0.5f) / num, (i / num + 0.5f) / num);
    Spectrum weight;
    cam.aperture_image_color = false;
    camera_sample_aperture(&cam, image.table.data(), 0.0f, 1.0f, rand, &weight);
    EXPECT_EQ(average(weight), 1.0f);
    EXPECT_EQ(weight.x, 1.0f);
    cam.aperture_image_color = true;
    camera_sample_aperture(&cam, image.table.data(), 0.0f, 1.0f, rand, &weight);
    /* Coverage does not depend on the color. */
    EXPECT_NEAR(average(weight), 1.0f, 1e-6f);
    sum += weight / float(num * num);
  }
  /* The mean color of the image, with an average of 1. */
  const float scale = 3.0f / 7.5f;
  EXPECT_NEAR(sum.x, 1.2f * scale, 3e-3f);
  EXPECT_NEAR(sum.y, 5.4f * scale, 3e-3f);
  EXPECT_NEAR(sum.z, 0.9f * scale, 3e-3f);
}

TEST(ApertureImage, invalid)
{
  const vector<float4> black(6, make_float4(0.0f, -1.0f, 0.0f, 1.0f));
  ApertureImage image;
  EXPECT_FALSE(image.build(black.data(), 3, 2));
  EXPECT_FALSE(image.load("no_such_file.png"));
}

CCL_NAMESPACE_END
