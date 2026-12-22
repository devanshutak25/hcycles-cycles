/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* The samples of a deep file from the deep slots the kernel fills. Only the arithmetic of one
 * pixel, without USD, OpenImageIO or render buffers, so it can be checked outside the delegate.
 * Pure functions: any thread may call them. */

#include "util/defines.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

CCL_NAMESPACE_BEGIN

/* DEEP_KEY_VOLUME, DEEP_KEY_CATCHER and DEEP_KEY_BACKGROUND of kernel/film/deep_passes.h. */
const uint32_t kDeepKeyVolume = 0x00400000u;
const uint32_t kDeepKeyCatcher = 0x00200000u;
const uint32_t kDeepKeyBackground = 0x3F800000u;

/* The coverage of a sample with light and none of its own (see deep_samples_from_slots). */
const float kDeepMinCoverage = 1e-6f;

struct DeepSample {
  float z, z_back, coverage, rgb[3], id;
  /* Shadow catchers: the depth weight their coverage is shared by, else 0. */
  float catcher_weight;
};

/* The slots of one pixel as deep samples (kernel/film/deep_passes.h). The Cryptomatte accessor
 * divided components 1 and 3 of each pass by the pixel's samples, not 0 and 2: those are divided
 * here. The depth is the weighted mean of the hits; coverage may be slightly negative from noise
 * (the throughput a transparent continuation carries on is subtracted per sample). Volume slots
 * (DEEP_KEY_VOLUME in the key) hold their back depth where surfaces hold their object id.
 * Shadow catcher slots (DEEP_KEY_CATCHER) are black samples that cover what the beauty's alpha
 * `alpha` has beyond the other samples: the shadows Cycles composites into it (0 when it does
 * not, like Karma's Background holdouts).
 *
 * `passes` holds two passes of 4 floats per pixel for each slot, `samples` (above 0) is the sample
 * count of the pixel. The result in `out` is ordered front to back:
 * - Coverage is the share of the pixel, not yet the alpha that "over" needs.
 * - The colors add up to those of the slots. The coverages add up to those of the slots and the
 *   shadow, plus at most kDeepMinCoverage per sample.
 * - Depths rise strictly and no sample reaches behind the start of the next one. */
inline void deep_samples_from_slots(const std::vector<std::vector<float>> &passes,
                                    const size_t pixel,
                                    const float samples,
                                    const float alpha,
                                    std::vector<DeepSample> &out)
{
  out.clear();
  float covered = 0.0f;
  float catcher_weight = 0.0f;
  for (size_t s = 0; s + 1 < passes.size(); s += 2) {
    const float *a = passes[s].data() + pixel * 4;
    const float *b = passes[s + 1].data() + pixel * 4;
    const float weight = b[3];
    if (a[0] == 0.0f || !(weight > 1e-9f)) {
      continue;
    }
    uint32_t key;
    std::memcpy(&key, &a[0], sizeof(key));
    const float rgb[3] = {b[0] / samples, b[1], b[2] / samples};
    if (key != kDeepKeyBackground && (key & kDeepKeyCatcher)) {
      /* Kept without coverage too. Coverage and light of its own are other hits that overflowed
       * into the last slot. */
      out.push_back({a[3] / weight, a[3] / weight, a[1], {rgb[0], rgb[1], rgb[2]}, a[2], weight});
      covered += a[1];
      catcher_weight += weight;
      continue;
    }
    /* Nothing seen there (an empty volume bin, a black light): no sample. */
    if (a[1] == 0.0f && rgb[0] == 0.0f && rgb[1] == 0.0f && rgb[2] == 0.0f) {
      continue;
    }
    covered += a[1];
    if (key == kDeepKeyBackground) {
      /* The background and distant lights, at infinite depth like Karma's and Nuke's. */
      const float inf = std::numeric_limits<float>::infinity();
      out.push_back({inf, inf, a[1], {rgb[0], rgb[1], rgb[2]}, 0.0f, 0.0f});
      continue;
    }
    const float z = a[3] / weight;
    const bool volume = (key & kDeepKeyVolume) != 0;
    const float z_back = volume ? std::max(z, a[2] / (weight * samples)) : z;
    out.push_back({z, z_back, a[1], {rgb[0], rgb[1], rgb[2]}, volume ? 0.0f : a[2], 0.0f});
  }
  const float shadow = std::max(alpha - covered, 0.0f);
  if (catcher_weight > 0.0f) {
    for (DeepSample &sample : out) {
      sample.coverage += sample.catcher_weight * shadow / catcher_weight;
    }
  }
  else if (shadow > 1e-4f) {
    /* A shadow catcher that found all slots taken went into the last slot with another key:
     * its shadow goes to the deepest sample (not the background). */
    DeepSample *deepest = nullptr;
    for (DeepSample &sample : out) {
      if (std::isfinite(sample.z) && (!deepest || sample.z > deepest->z)) {
        deepest = &sample;
      }
    }
    if (deepest) {
      deepest->coverage += shadow;
    }
  }
  std::sort(out.begin(), out.end(), [](const DeepSample &x, const DeepSample &y) {
    return x.z < y.z;
  });
  /* Russian roulette noise can leave a slot with negative coverage, which no alpha can hold:
   * merge it into the sample in front (else behind), which keeps the flattened sum. */
  for (size_t i = 0; i < out.size() && out.size() > 1;) {
    if (!(out[i].coverage < 0.0f)) {
      ++i;
      continue;
    }
    DeepSample &into = out[i > 0 ? i - 1 : i + 1];
    into.coverage += out[i].coverage;
    for (int c = 0; c < 3; ++c) {
      into.rgb[c] += out[i].rgb[c];
    }
    out.erase(out.begin() + i);
    i = 0;
  }
  /* Light behind samples that already cover the pixel (noise, overlapping volume slices) would
   * need an infinite color: it goes to the sample in front, which keeps the flattened sum. */
  float front = 0.0f;
  for (size_t i = 0; i < out.size();) {
    if (i > 0 && front >= 1.0f - 1e-6f) {
      DeepSample &into = out[i - 1];
      into.coverage += out[i].coverage;
      for (int c = 0; c < 3; ++c) {
        into.rgb[c] += out[i].rgb[c];
      }
      out.erase(out.begin() + i);
      continue;
    }
    front += out[i].coverage;
    ++i;
  }
  /* Light seen through nothing that covers the pixel (visible lights, emissive volumes) is a
   * sample without alpha, which OpenEXR adds to the flattened sum but Nuke drops: it gets a tiny
   * coverage. Its depth stays; the flattened colour is unchanged and the alpha grows by at most
   * kDeepMinCoverage per such sample (nothing where the samples behind cover the pixel). */
  for (DeepSample &sample : out) {
    if (!(sample.coverage > 0.0f) &&
        (sample.rgb[0] != 0.0f || sample.rgb[1] != 0.0f || sample.rgb[2] != 0.0f))
    {
      sample.coverage = kDeepMinCoverage;
    }
  }
  /* Tidy samples: Nuke's volumetric flatten (DeepToImage's default) splits and mixes samples
   * whose [Z, ZBack] overlap (mean depths of a pixel's hits overlap), which is not the "over" in
   * depth order the beauty is. Each sample ends where the next one starts; one at the depth of
   * the one in front moves a float step back. Order, alpha and colour stay, so does the flattened
   * sum. Splitting the overlaps instead would composite them differently from the beauty. */
  for (size_t i = 1; i < out.size(); ++i) {
    if (!(out[i].z > out[i - 1].z)) {
      out[i].z = std::nextafter(out[i - 1].z, std::numeric_limits<float>::infinity());
      out[i].z_back = std::max(out[i].z_back, out[i].z);
    }
    out[i - 1].z_back = std::min(out[i - 1].z_back, out[i].z);
  }
}

CCL_NAMESPACE_END
