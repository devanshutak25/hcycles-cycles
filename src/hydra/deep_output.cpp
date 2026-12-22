/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/deep_output.h"
#include "hydra/deep_samples.h"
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
#include <filesystem>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

const char *const kDeepPassPrefix = "Deep";
const char *const kDeepSampleCountPass = "DeepSampleCount";
const char *const kDeepBeautyPass = "DeepBeauty";

namespace {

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
