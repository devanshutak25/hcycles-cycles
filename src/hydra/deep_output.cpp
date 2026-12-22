/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/deep_output.h"
#include "integrator/path_trace_tile.h"

#include "util/log.h"
#include "util/path.h"
#include "util/time.h"

#include <OpenImageIO/deepdata.h>
#include <OpenImageIO/filesystem.h>
#include <OpenImageIO/imageio.h>

#ifdef WITH_OCIO
#  include <OpenColorIO/OpenColorIO.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <filesystem>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

const char *const kDeepPassPrefix = "Deep";
const char *const kDeepSampleCountPass = "DeepSampleCount";
const char *const kDeepBeautyPass = "DeepBeauty";

namespace {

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
 * not, like Karma's Background holdouts). */
void deep_samples_from_slots(const std::vector<std::vector<float>> &passes,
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

#ifdef WITH_OCIO
namespace OCIO = OCIO_NAMESPACE;

/* The conversion husk applies to the beauty of an EXR at `path`: from scene linear (or `source`)
 * to `output`, else to the OCIO file rule's space of the path; none when only the Default rule
 * matches, as husk does. Null when it changes nothing or fails (logged). `space` is set to the
 * output space, empty on failure. */
OCIO::ConstCPUProcessorRcPtr ColorProcessor(const std::string &path,
                                            const std::string &source,
                                            const std::string &output,
                                            std::string &space)
{
  space.clear();
  try {
    const OCIO::ConstConfigRcPtr config = OCIO::GetCurrentConfig();
    const std::string from = source.empty() ? OCIO::ROLE_SCENE_LINEAR : source;
    const std::string to = !output.empty() ? output :
                           config->filepathOnlyMatchesDefaultRule(path.c_str()) ?
                                             from :
                                             config->getColorSpaceFromFilepath(path.c_str());
    const OCIO::ConstProcessorRcPtr processor = config->getProcessor(from.c_str(), to.c_str());
    OCIO::ConstCPUProcessorRcPtr cpu = processor->isNoOp() ? nullptr :
                                                             processor->getDefaultCPUProcessor();
    const OCIO::ConstColorSpaceRcPtr toSpace = config->getColorSpace(to.c_str());
    space = toSpace ? toSpace->getName() : to;
    return cpu;
  }
  catch (const OCIO::Exception &exception) {
    LOG_WARNING << "Deep output " << path << ": colors left in scene linear, "
                << exception.what();
  }
  return nullptr;
}
#endif

}  // namespace

bool WriteDeepOutput(const CCL_NS::OutputDriver::Tile &tile,
                     const int slots,
                     const std::string &sampleCountPass,
                     const std::string &beautyPass,
                     const float exposure,
                     const CCL_NS::int2 origin,
                     const CCL_NS::int2 displaySize,
                     const bool colorOpacity,
                     const std::string &sourceColorSpace,
                     const std::string &outputColorSpace,
                     const std::string &path)
{
  const double startTime = CCL_NS::time_dt();
  const int width = tile.size.x;
  const int height = tile.size.y;
  const size_t numPixels = size_t(width) * height;

  const auto *const pathTraceTile = dynamic_cast<const CCL_NS::PathTraceTile *>(&tile);
  if (!pathTraceTile) {
    LOG_WARNING << "Deep output " << path << ": no path trace tile, not written";
    return false;
  }

  /* The sample count, the slots and the beauty, in one sweep over the render buffers. */
  std::vector<float> samples(numPixels);
  std::vector<std::vector<float>> passes(2 * size_t(slots), std::vector<float>(numPixels * 4));
  std::vector<float> beauty(numPixels * 4, 0.0f);
  CCL_NS::vector<CCL_NS::PathTraceTile::PassPixels> reads;
  reads.push_back({sampleCountPass, 1, samples.data()});
  for (size_t i = 0; i < passes.size(); ++i) {
    char name[32];
    snprintf(name, sizeof(name), "%s%02d", kDeepPassPrefix, int(i));
    reads.push_back({name, 4, passes[i].data()});
  }
  if (!beautyPass.empty()) {
    reads.push_back({beautyPass, 4, beauty.data()});
  }
  pathTraceTile->get_passes_pixels(reads);
  for (size_t i = 0; i <= passes.size(); ++i) {
    if (!reads[i].read) {
      LOG_WARNING << "Deep output " << path << ": no pass " << reads[i].pass_name
                  << ", not written";
      return false;
    }
  }
  const double readTime = CCL_NS::time_dt() - startTime;

  /* Samples per pixel: the sample count pass holds the fraction of the tile's samples. */
  const float tileSamples = float(pathTraceTile->get_num_samples());
  for (float &count : samples) {
    count = std::round(count * tileSamples);
  }

  /* The beauty's alpha, which holds the shadows of shadow catchers (Film's approximate shadow
   * catcher). Without it, shadow catchers are samples without coverage. */
  if (!beautyPass.empty() && !reads.back().read) {
    std::fill(beauty.begin(), beauty.end(), 0.0f);
  }

  /* Cycles' rows go up, the file's down: the data window flipped in the display window. Karma's
   * channel order; id is the object's Cryptomatte id (its name's hash). */
  const int opacity = colorOpacity ? 3 : 0;
  OIIO::ImageSpec spec(width, height, 7 + opacity, OIIO::TypeDesc::FLOAT);
  spec.x = origin.x;
  spec.y = displaySize.y - (origin.y + height);
  spec.full_x = 0;
  spec.full_y = 0;
  spec.full_width = displaySize.x;
  spec.full_height = displaySize.y;
  spec.channelnames = {"R", "G", "B", "A"};
  if (colorOpacity) {
    spec.channelnames.insert(spec.channelnames.end(), {"RA", "GA", "BA"});
  }
  spec.channelnames.insert(spec.channelnames.end(), {"Z", "ZBack", "id"});
  spec.alpha_channel = 3;
  spec.z_channel = 4 + opacity;
  spec.deep = true;
  spec.attribute("compression", "zips");

  /* The colors in the space husk writes the beauty in, tagged. A linear conversion of each
   * sample's share of the pixel keeps the flattened sum the converted beauty. */
  std::string colorSpace;
#ifdef WITH_OCIO
  const OCIO::ConstCPUProcessorRcPtr toFile = ColorProcessor(
      path, sourceColorSpace, outputColorSpace, colorSpace);
#endif
  if (!colorSpace.empty()) {
    spec.attribute("oiio:ColorSpace", colorSpace);
  }

  /* "Over" samples front to back: a pixel's slot holds the coverage c_k it takes of the pixel,
   * the sample alpha is c_k / (1 - sum of c_j in front), the color the same way, so the
   * flattened sum is the sum of the slots. */
  OIIO::DeepData deep;
  deep.init(spec);
  std::vector<std::vector<DeepSample>> pixelSamples(numPixels);
  std::vector<unsigned int> counts(numPixels, 0);
  std::vector<DeepSample> gathered;
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const size_t pixel = size_t(y) * width + x;
      const size_t filePixel = size_t(height - 1 - y) * width + x;
      if (samples[pixel] > 0.0f) {
        deep_samples_from_slots(passes, pixel, samples[pixel], beauty[pixel * 4 + 3], gathered);
        pixelSamples[filePixel] = gathered;
        counts[filePixel] = unsigned(gathered.size());
      }
    }
  }
  deep.set_all_samples(counts);
  for (size_t pixel = 0; pixel < numPixels; ++pixel) {
    float covered = 0.0f;
    int index = 0;
    for (const DeepSample &sample : pixelSamples[pixel]) {
      const float behind = std::max(1.0f - covered, 1e-6f);
      float rgb[3] = {
          sample.rgb[0] * exposure, sample.rgb[1] * exposure, sample.rgb[2] * exposure};
#ifdef WITH_OCIO
      if (toFile) {
        toFile->applyRGB(rgb);
      }
#endif
      for (int c = 0; c < 3; ++c) {
        deep.set_deep_value(pixel, c, index, rgb[c] / behind);
      }
      const float alpha = std::clamp(sample.coverage / behind, 0.0f, 1.0f);
      for (int c = 3; c < 4 + opacity; ++c) {
        deep.set_deep_value(pixel, c, index, alpha);
      }
      deep.set_deep_value(pixel, 4 + opacity, index, sample.z);
      deep.set_deep_value(pixel, 5 + opacity, index, sample.z_back);
      deep.set_deep_value(pixel, 6 + opacity, index, sample.id);
      covered += sample.coverage;
      ++index;
    }
  }

  /* Written next to the file, then moved over it: readers never see half a file. */
  path_create_directories(path);
  const std::string temporary = OIIO::Filesystem::unique_path(path + ".%%%%%%%%.tmp.exr");
  const std::unique_ptr<OIIO::ImageOutput> out = OIIO::ImageOutput::create(path);
  if (!out || !out->open(temporary, spec) || !out->write_deep_image(deep) || !out->close()) {
    LOG_WARNING << "Deep output " << path << ": "
                << (out ? out->geterror() : OIIO::geterror());
    std::error_code ec;
    std::filesystem::remove(temporary, ec);
    return false;
  }
  std::error_code ec;
  std::filesystem::rename(temporary, path, ec);
  if (ec) {
    LOG_WARNING << "Deep output " << path << ": " << ec.message();
    std::filesystem::remove(temporary, ec);
    return false;
  }
  LOG_INFO << "Wrote deep output " << path << " (read " << readTime << " s, total "
           << CCL_NS::time_dt() - startTime << " s)";
  return true;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
