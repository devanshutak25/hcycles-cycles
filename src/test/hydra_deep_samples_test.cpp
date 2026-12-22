/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "hydra/deep_samples.h"

#include "kernel/integrator/state_util.h"

#include "kernel/film/deep_passes.h"

#include <random>

CCL_NAMESPACE_BEGIN

namespace {

constexpr float SAMPLES = 16.0f;

/* Keys as film_deep_key() makes them. */
constexpr uint32_t SURFACE = 0x3F800001u;
constexpr uint32_t VOLUME = SURFACE | DEEP_KEY_VOLUME;
constexpr uint32_t CATCHER = SURFACE | DEEP_KEY_CATCHER;
constexpr uint32_t BACKGROUND = DEEP_KEY_BACKGROUND;

/* What a slot stands for, per pixel sample. */
struct Slot {
  uint32_t key;
  float z;
  float coverage;
  float color = 0.0f;
  /* Volumes only. */
  float z_back = 0.0f;
  float weight = 1.0f;
};

constexpr float SURFACE_ID = 7.0f;

/* The channels are multiples of the slot's color, to notice swapped ones. */
constexpr float CHANNEL[3] = {1.0f, 2.0f, 3.0f};

/* The samples of a pixel with these slots. The accessor of the passes divides components 1 and 3
 * by the samples, 0 and 2 are still sums. */
std::vector<DeepSample> gather(const std::vector<Slot> &slots, const float alpha = 0.0f)
{
  /* The second pixel of two, the other one must not be read. */
  std::vector<std::vector<float>> passes(slots.size() * 2, std::vector<float>(8, 1e10f));
  for (size_t i = 0; i < slots.size(); i++) {
    const Slot &slot = slots[i];
    float *a = passes[i * 2].data() + 4;
    float *b = passes[i * 2 + 1].data() + 4;
    memcpy(a, &slot.key, sizeof(float));
    a[1] = slot.coverage;
    a[2] = (slot.key != BACKGROUND && (slot.key & DEEP_KEY_VOLUME)) ?
               slot.weight * slot.z_back * SAMPLES :
               SURFACE_ID;
    a[3] = slot.weight * slot.z;
    b[0] = slot.color * CHANNEL[0] * SAMPLES;
    b[1] = slot.color * CHANNEL[1];
    b[2] = slot.color * CHANNEL[2] * SAMPLES;
    b[3] = slot.weight;
  }
  std::vector<DeepSample> samples(3); /* Left from another pixel. */
  deep_samples_from_slots(passes, 1, SAMPLES, alpha, samples);
  return samples;
}

/* What Nuke makes of the file: "over" front to back, without the samples that have no alpha. The
 * alpha and color of a sample are its share of the pixel divided by what the samples in front
 * leave, as WriteDeepOutput() writes them. */
struct Flat {
  double rgb[3] = {0.0, 0.0, 0.0};
  double alpha = 0.0;
};

Flat flatten(const std::vector<DeepSample> &samples)
{
  Flat flat;
  double covered = 0.0;
  for (const DeepSample &sample : samples) {
    const double behind = std::max(1.0 - covered, 1e-6);
    const double alpha = std::clamp(sample.coverage / behind, 0.0, 1.0);
    if (alpha > 0.0) {
      for (int c = 0; c < 3; c++) {
        flat.rgb[c] += (1.0 - flat.alpha) * sample.rgb[c] / behind;
      }
      flat.alpha += (1.0 - flat.alpha) * alpha;
    }
    covered += sample.coverage;
  }
  return flat;
}

void expect_color(const Flat &flat, const float color)
{
  for (int c = 0; c < 3; c++) {
    EXPECT_NEAR(flat.rgb[c], color * CHANNEL[c], 1e-3);
  }
}

void expect_tidy(const std::vector<DeepSample> &samples)
{
  for (size_t i = 0; i < samples.size(); i++) {
    EXPECT_GE(samples[i].z_back, samples[i].z);
    if (i > 0) {
      EXPECT_GT(samples[i].z, samples[i - 1].z);
      EXPECT_LE(samples[i - 1].z_back, samples[i].z);
    }
  }
}

}  // namespace

/* The header copies the keys, since it cannot include the kernel. */
TEST(HydraDeepSamples, keys_match_kernel)
{
  EXPECT_EQ(kDeepKeyVolume, DEEP_KEY_VOLUME);
  EXPECT_EQ(kDeepKeyCatcher, DEEP_KEY_CATCHER);
  EXPECT_EQ(kDeepKeyBackground, DEEP_KEY_BACKGROUND);
}

TEST(HydraDeepSamples, slot_layout)
{
  /* Back to front, with an empty slot and a volume bin that saw nothing. */
  const std::vector<DeepSample> samples = gather({{BACKGROUND, 0.0f, 0.0f, 0.5f},
                                                  {VOLUME, 4.0f, 0.25f, 0.2f, 6.0f, 0.5f},
                                                  {0, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
                                                  {VOLUME, 3.0f, 0.0f, 0.0f, 4.0f},
                                                  {SURFACE, 2.0f, 0.5f, 0.1f, 0.0f, 0.25f}});
  ASSERT_EQ(samples.size(), 3);

  EXPECT_FLOAT_EQ(samples[0].z, 2.0f);
  EXPECT_FLOAT_EQ(samples[0].z_back, 2.0f);
  EXPECT_FLOAT_EQ(samples[0].coverage, 0.5f);
  EXPECT_EQ(samples[0].id, SURFACE_ID);
  for (int c = 0; c < 3; c++) {
    EXPECT_FLOAT_EQ(samples[0].rgb[c], 0.1f * CHANNEL[c]);
  }

  EXPECT_FLOAT_EQ(samples[1].z, 4.0f);
  EXPECT_FLOAT_EQ(samples[1].z_back, 6.0f);
  EXPECT_EQ(samples[1].id, 0.0f);

  EXPECT_EQ(samples[2].z, std::numeric_limits<float>::infinity());
  EXPECT_EQ(samples[2].id, 0.0f);
}

/* Light behind samples that cover the pixel can not be seen through them: it goes to the sample in
 * front, not into a color divided by nearly nothing. */
TEST(HydraDeepSamples, light_behind_full_coverage)
{
  const std::vector<DeepSample> samples = gather({{VOLUME, 1.0f, 0.6f, 0.1f, 2.0f},
                                                  {VOLUME, 2.0f, 0.4f, 0.1f, 3.0f},
                                                  {SURFACE, 5.0f, 0.1f, 0.3f}});
  ASSERT_EQ(samples.size(), 2);
  EXPECT_NEAR(samples[1].rgb[0], 0.4f, 1e-6f);
  EXPECT_EQ(samples[1].z, 2.0f);
  expect_color(flatten(samples), 0.5f);
}

/* Light seen through nothing that covers the pixel: Nuke drops samples without alpha. */
TEST(HydraDeepSamples, light_without_coverage)
{
  const std::vector<DeepSample> samples = gather(
      {{SURFACE, 1.0f, 0.0f, 5.0f}, {SURFACE, 3.0f, 0.5f, 0.2f}, {BACKGROUND, 0.0f, 0.0f, 1.0f}});
  ASSERT_EQ(samples.size(), 3);
  EXPECT_EQ(samples[0].z, 1.0f);
  EXPECT_GT(samples[0].coverage, 0.0f);
  EXPECT_LE(samples[0].coverage, kDeepMinCoverage);
  EXPECT_EQ(samples[1].coverage, 0.5f);
  const Flat flat = flatten(samples);
  expect_color(flat, 6.2f);
  EXPECT_NEAR(flat.alpha, 0.5, 1e-5);
}

/* Nuke's volumetric flatten splits and mixes samples that overlap in depth. */
TEST(HydraDeepSamples, no_overlap)
{
  /* A volume slice that reaches behind the start of the next one, and two surfaces at the depth
   * of the last one. */
  const std::vector<DeepSample> samples = gather({{VOLUME, 1.0f, 0.2f, 0.1f, 4.0f},
                                                  {VOLUME, 3.0f, 0.2f, 0.1f, 5.0f},
                                                  {SURFACE, 5.0f, 0.2f, 0.1f},
                                                  {SURFACE, 5.0f, 0.2f, 0.1f}});
  ASSERT_EQ(samples.size(), 4);
  EXPECT_EQ(samples[0].z_back, 3.0f);
  EXPECT_EQ(samples[1].z_back, 5.0f);
  EXPECT_EQ(samples[2].z, 5.0f);
  EXPECT_EQ(samples[3].z, std::nextafter(5.0f, 6.0f));
  expect_tidy(samples);
  expect_color(flatten(samples), 0.4f);
}

/* Shadow catchers share what the beauty's alpha has beyond the other samples, by their weight. */
TEST(HydraDeepSamples, catcher_shadow)
{
  const std::vector<Slot> slots = {{SURFACE, 1.0f, 0.2f, 0.1f},
                                   {CATCHER, 2.0f, 0.0f, 0.0f, 0.0f, 0.75f},
                                   {CATCHER, 3.0f, 0.0f, 0.0f, 0.0f, 0.25f}};
  const std::vector<DeepSample> samples = gather(slots, 0.6f);
  ASSERT_EQ(samples.size(), 3);
  EXPECT_FLOAT_EQ(samples[0].coverage, 0.2f);
  EXPECT_FLOAT_EQ(samples[1].coverage, 0.3f);
  EXPECT_FLOAT_EQ(samples[2].coverage, 0.1f);

  /* No shadow in the alpha, no coverage. */
  EXPECT_EQ(gather(slots)[1].coverage, 0.0f);
}

/* A catcher that found all slots taken is in another sample: the deepest one gets its shadow. */
TEST(HydraDeepSamples, catcher_without_slot)
{
  const std::vector<DeepSample> samples = gather(
      {{SURFACE, 3.0f, 0.2f, 0.1f}, {SURFACE, 1.0f, 0.2f, 0.1f}, {BACKGROUND, 0.0f, 0.0f, 0.1f}},
      0.7f);
  ASSERT_EQ(samples.size(), 3);
  EXPECT_FLOAT_EQ(samples[0].coverage, 0.2f);
  EXPECT_FLOAT_EQ(samples[1].coverage, 0.5f);
  EXPECT_LE(samples[2].coverage, kDeepMinCoverage);
}

/* Noise can leave a slot with a negative coverage, which no alpha can hold. */
TEST(HydraDeepSamples, negative_coverage)
{
  /* Into the sample in front. */
  std::vector<DeepSample> samples = gather(
      {{SURFACE, 1.0f, 0.5f, 0.1f}, {SURFACE, 2.0f, -0.1f, 0.1f}});
  ASSERT_EQ(samples.size(), 1);
  EXPECT_EQ(samples[0].z, 1.0f);
  EXPECT_FLOAT_EQ(samples[0].coverage, 0.4f);
  EXPECT_FLOAT_EQ(samples[0].rgb[0], 0.2f);

  /* Into the one behind, without one in front. */
  samples = gather({{SURFACE, 1.0f, -0.1f, 0.1f}, {SURFACE, 2.0f, 0.5f, 0.1f}});
  ASSERT_EQ(samples.size(), 1);
  EXPECT_EQ(samples[0].z, 2.0f);
  EXPECT_FLOAT_EQ(samples[0].coverage, 0.4f);

  /* Alone, its light stays. */
  samples = gather({{SURFACE, 1.0f, -0.1f, 0.1f}});
  ASSERT_EQ(samples.size(), 1);
  EXPECT_EQ(samples[0].coverage, kDeepMinCoverage);
  expect_color(flatten(samples), 0.1f);
}

/* Whatever the slots hold, the samples are tidy and flatten to the sum of the slots. */
TEST(HydraDeepSamples, random_slots)
{
  std::mt19937 rng(1);
  const auto random = [&]() { return float(rng() >> 8) / float(1 << 24); };

  for (int pixel = 0; pixel < 20000; pixel++) {
    SCOPED_TRACE(pixel);
    std::vector<Slot> slots(1 + rng() % 8);
    float color = 0.0f;
    float covered = 0.0f;
    bool catcher = false;
    bool finite = false;
    for (size_t i = 0; i < slots.size(); i++) {
      /* Few depths, so that some are equal. Some slots without coverage, some below 0. */
      Slot &slot = slots[i];
      const uint32_t keys[4] = {SURFACE, VOLUME, CATCHER, i == 0 ? BACKGROUND : SURFACE};
      slot.key = keys[rng() % 4];
      slot.z = 1.0f + float(rng() % 8) * 0.5f;
      slot.z_back = slot.z + random() * 2.0f;
      slot.weight = 0.1f + random();
      slot.coverage = rng() % 4 ? random() * 0.6f - 0.1f : 0.0f;
      slot.color = 0.01f + random();
      color += slot.color;
      covered += slot.coverage;
      catcher |= slot.key == CATCHER;
      finite |= slot.key != BACKGROUND;
    }
    const float alpha = rng() % 2 ? random() : 0.0f;
    const float shadow = std::max(alpha - covered, 0.0f);
    const float expected = covered + (catcher || (finite && shadow > 1e-4f) ? shadow : 0.0f);

    const std::vector<DeepSample> samples = gather(slots, alpha);
    expect_tidy(samples);
    expect_color(flatten(samples), color);

    float coverage = 0.0f;
    for (const DeepSample &sample : samples) {
      EXPECT_LT(coverage, 1.0f);
      EXPECT_GT(sample.coverage, 0.0f);
      coverage += sample.coverage;
    }
    /* A pixel with less than nothing gets the smallest coverage. */
    EXPECT_NEAR(coverage, std::max(expected, 0.0f), 1e-5f);
    if (HasFailure()) {
      break;
    }
  }
}

CCL_NAMESPACE_END
