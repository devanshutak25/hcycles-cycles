/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/deep_output.h"
#include "integrator/path_trace_tile.h"

#include "util/log.h"
#include "util/path.h"

#include <OpenImageIO/deepdata.h>
#include <OpenImageIO/filesystem.h>
#include <OpenImageIO/imageio.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

const char *const kDeepPassPrefix = "Deep";
const char *const kDeepSampleCountPass = "DeepSampleCount";

namespace {

struct DeepSample {
  float z, zBack, coverage, rgb[3];
};

/* The slots of one pixel as deep samples (kernel/film/deep_passes.h). The Cryptomatte accessor
 * divided components 1 and 3 of each pass by the pixel's samples, not 0 and 2: those are divided
 * here. The depth is the weighted mean of the hits; coverage may be slightly negative from noise
 * (the throughput a transparent continuation carries on is subtracted per sample). */
void GatherSlots(const std::vector<std::vector<float>> &passes,
                 const size_t pixel,
                 const float samples,
                 std::vector<DeepSample> &out)
{
  out.clear();
  for (size_t s = 0; s + 1 < passes.size(); s += 2) {
    const float *a = passes[s].data() + pixel * 4;
    const float *b = passes[s + 1].data() + pixel * 4;
    const float weight = b[3];
    if (a[0] == 0.0f || !(weight > 0.0f)) {
      continue;
    }
    const float z = a[3] / weight;
    out.push_back({z, z, a[1], {b[0] / samples, b[1], b[2] / samples}});
  }
  std::sort(out.begin(), out.end(), [](const DeepSample &x, const DeepSample &y) {
    return x.z < y.z;
  });
}

}  // namespace

bool WriteDeepOutput(const CCL_NS::OutputDriver::Tile &tile,
                     const int slots,
                     const std::string &sampleCountPass,
                     const float exposure,
                     const std::string &path)
{
  const int width = tile.size.x;
  const int height = tile.size.y;
  const size_t numPixels = size_t(width) * height;

  /* Samples per pixel: the sample count pass holds the fraction of the tile's samples. */
  const auto *const pathTraceTile = dynamic_cast<const CCL_NS::PathTraceTile *>(&tile);
  std::vector<float> samples(numPixels);
  if (!pathTraceTile || !tile.get_pass_pixels(sampleCountPass, 1, samples.data())) {
    LOG_WARNING << "Deep output " << path << ": no sample count pass, not written";
    return false;
  }
  const float tileSamples = float(pathTraceTile->get_num_samples());
  for (float &count : samples) {
    count = std::round(count * tileSamples);
  }

  std::vector<std::vector<float>> passes(2 * size_t(slots), std::vector<float>(numPixels * 4));
  for (size_t i = 0; i < passes.size(); ++i) {
    char name[32];
    snprintf(name, sizeof(name), "%s%02d", kDeepPassPrefix, int(i));
    if (!tile.get_pass_pixels(name, 4, passes[i].data())) {
      LOG_WARNING << "Deep output " << path << ": no pass " << name << ", not written";
      return false;
    }
  }

  /* Cycles' rows go up, the file's down: the data window flipped in the display window. */
  OIIO::ImageSpec spec(width, height, 6, OIIO::TypeDesc::FLOAT);
  spec.x = tile.offset.x;
  spec.y = tile.full_size.y - (tile.offset.y + height);
  spec.full_x = 0;
  spec.full_y = 0;
  spec.full_width = tile.full_size.x;
  spec.full_height = tile.full_size.y;
  spec.channelnames = {"R", "G", "B", "A", "Z", "ZBack"};
  spec.alpha_channel = 3;
  spec.z_channel = 4;
  spec.deep = true;
  spec.attribute("compression", "zips");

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
        GatherSlots(passes, pixel, samples[pixel], gathered);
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
      deep.set_deep_value(pixel, 0, index, sample.rgb[0] * exposure / behind);
      deep.set_deep_value(pixel, 1, index, sample.rgb[1] * exposure / behind);
      deep.set_deep_value(pixel, 2, index, sample.rgb[2] * exposure / behind);
      deep.set_deep_value(pixel, 3, index, std::clamp(sample.coverage / behind, 0.0f, 1.0f));
      deep.set_deep_value(pixel, 4, index, sample.z);
      deep.set_deep_value(pixel, 5, index, sample.zBack);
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
  LOG_INFO << "Wrote deep output " << path;
  return true;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
