/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "hydra/int_pixel.h"

CCL_NAMESPACE_BEGIN

/* The kernel sums the samples of a pass, the host reads sum * (1 / samples). */
TEST(hydra_int_pixel, average)
{
  std::vector<int> values;
  for (int i = 0; i <= 1000; i++) {
    values.push_back(i);
  }
  for (const int i : {4095, 9999, 12345, 30001, 65535, 65537, 99999}) {
    values.push_back(i);
  }
  for (const int value : values) {
    float sum = 0.0f;
    int wrong = 0;
    for (int samples = 1; samples <= 3000; samples++) {
      sum += float(value);
      /* The sum of a large value is not exact enough at more samples. */
      if (samples <= 300 || value <= 1000) {
        const float average = sum * (1.0f / float(samples));
        wrong += int_pixel_from_float(average) != value;
        wrong += int_pixel_from_float(-average) != -value;
      }
    }
    EXPECT_EQ(wrong, 0) << value;
  }
}

/* Above about 100000 the sum itself is off by more than half: one too many or too few. */
TEST(hydra_int_pixel, average_large)
{
  for (const int value : {123457, 500001, 1000000, 8388609}) {
    float sum = 0.0f;
    for (int samples = 1; samples <= 300; samples++) {
      sum += float(value);
      EXPECT_NEAR(int_pixel_from_float(sum * (1.0f / float(samples))), value, 1) << samples;
    }
  }
}

TEST(hydra_int_pixel, truncate)
{
  EXPECT_EQ(int_pixel_from_float(4.468f), 4);
  EXPECT_EQ(int_pixel_from_float(4.999f), 4);
  EXPECT_EQ(int_pixel_from_float(-0.34f), 0);
  EXPECT_EQ(int_pixel_from_float(-4.8f), -4);
  EXPECT_EQ(int_pixel_from_float(999.9f), 999);
  EXPECT_EQ(int_pixel_from_float(6.9999995f), 7);
  /* Too large to tell an error of the average from a fraction: the nearest. */
  EXPECT_EQ(int_pixel_from_float(12345.7f), 12346);
}

TEST(hydra_int_pixel, karma_ids)
{
  /* The IDs 0 and 6 and no hit. */
  float one[] = {1.0f, 6.9999995f, 0.0f};
  karma_ids_from_pass(one, 3, 1, -1.0f);
  EXPECT_EQ(std::vector<float>(one, one + 3), std::vector<float>({0, 6, -1}));

  float three[] = {1, 1, 1, 7, 7, 7, 0, 0, 0};
  karma_ids_from_pass(three, 3, 3, -1.0f);
  EXPECT_EQ(std::vector<float>(three, three + 9),
            std::vector<float>({0, 0, 0, 6, 0, 0, -1, 0, 0}));

  /* `ray:element`, and the alpha of the accessor. */
  float four[] = {7, 7, 7, 1, 0, 0, 0, 1};
  karma_ids_from_pass(four, 2, 4, 0.0f);
  EXPECT_EQ(std::vector<float>(four, four + 8), std::vector<float>({6, 0, 0, 0, 0, 0, 0, 0}));
}

TEST(hydra_int_pixel, id_read)
{
  using Format = AovIdRead::Format;
  for (const bool viewport : {false, true}) {
    for (const Format format : {Format::ScalarInt, Format::VectorInt, Format::Other}) {
      for (const char *name : {"primId", "instanceId", "elementId"}) {
        const AovIdRead ids{aov_id_source(name), format, viewport, false};
        EXPECT_TRUE(ids.holds_ids());
        EXPECT_EQ(ids.subtract_in_buffer(), viewport && format == Format::ScalarInt);
        float data[] = {0, 6.75f};
        ids.convert(data, 2, 1);
        ids.round_integer_ids(data, 2);
        EXPECT_EQ(data[0], 0);
        EXPECT_EQ(data[1], format == Format::Other ? 6.75f : 7.0f);
      }
      for (const char *name : {"ray:primid", "ray:objectid", "ray:element"}) {
        const AovIdRead ids{aov_id_source(name), format, viewport, false};
        const bool element = std::string_view(name) == "ray:element";
        EXPECT_TRUE(ids.holds_ids());
        EXPECT_EQ(ids.subtract_in_buffer(), !element && format == Format::ScalarInt);
        float data[] = {0, 6.75f};
        ids.convert(data, 2, 1);
        ids.round_integer_ids(data, 2);
        const int offset = ids.subtract_in_buffer() ? 1 : 0;
        EXPECT_EQ(data[0] - offset, element ? 0 : -1);
        EXPECT_EQ(data[1] - offset, 6);
      }
    }
  }
}

TEST(hydra_int_pixel, index_pass)
{
  for (const bool index : {false, true}) {
    const AovIdRead ids{aov_id_source("custom"), AovIdRead::Format::ScalarInt, true, index};
    EXPECT_EQ(ids.holds_ids(), index);
    EXPECT_FALSE(ids.subtract_in_buffer());
    float data[] = {0, 6.75f};
    ids.convert(data, 2, 1);
    ids.round_integer_ids(data, 2);
    EXPECT_EQ(data[0], 0);
    EXPECT_EQ(data[1], index ? 7.0f : 6.75f);
  }
}

TEST(hydra_int_pixel, range)
{
  EXPECT_EQ(int_pixel_from_float(1e10f), 2147483520);
  EXPECT_EQ(int_pixel_from_float(-1e10f), std::numeric_limits<int32_t>::min());
  EXPECT_EQ(int_pixel_from_float(std::numeric_limits<float>::infinity()), 2147483520);
  EXPECT_EQ(int_pixel_from_float(std::numeric_limits<float>::quiet_NaN()), 0);
}

CCL_NAMESPACE_END
