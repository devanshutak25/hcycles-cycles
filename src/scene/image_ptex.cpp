/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#ifdef WITH_PTEX

#  include "scene/image_ptex.h"

#  include <algorithm>
#  include <cmath>
#  include <cstring>

#  include "util/image.h"
#  include "util/image_metadata.h"
#  include "util/log.h"
#  include "util/math_base.h"
#  include "util/unique_ptr.h"
#  include "util/vector.h"

#  include <Ptexture.h>

CCL_NAMESPACE_BEGIN

namespace {

struct PtexTextureRelease {
  void operator()(Ptex::PtexTexture *texture) const
  {
    texture->release();
  }
};
using PtexTexturePtr = unique_ptr<Ptex::PtexTexture, PtexTextureRelease>;

/* Tile of one face in the atlas, border included. Constant faces are one texel, no border. */
struct PtexAtlasRect {
  int x = 0, y = 0, w = 0, h = 0;
  bool constant = false;
};

struct PtexAtlasLayout {
  int width = 0, height = 0;
  vector<PtexAtlasRect> rects;
};

/* Largest atlas: stays inside the 2D texture limits of the GPU devices. */
constexpr int PTEX_ATLAS_MAX_WIDTH = 16384;
constexpr int PTEX_ATLAS_MAX_HEIGHT = 65000;
constexpr int PTEX_TABLE_MAX_WIDTH = 4096;

PtexTexturePtr ptex_open(const string &filepath)
{
  Ptex::String error;
  PtexTexturePtr texture(Ptex::PtexTexture::open(filepath.c_str(), error));
  if (!texture) {
    LOG_WARNING << "Ptex: can not open " << filepath << ": " << error.c_str();
    return nullptr;
  }
  if (texture->meshType() != Ptex::mt_quad) {
    LOG_WARNING << "Ptex: " << filepath << ": only quad mesh type files are supported";
    return nullptr;
  }
  if (texture->numFaces() <= 0 || texture->numChannels() <= 0) {
    LOG_WARNING << "Ptex: " << filepath << ": no faces or channels";
    return nullptr;
  }
  return texture;
}

/* Shelf packing, sorted by tile height then width. Deterministic, so the atlas and the table
 * loader compute the same layout independently. */
bool ptex_atlas_layout(Ptex::PtexTexture *texture,
                       const string &filepath,
                       PtexAtlasLayout &layout)
{
  const int num_faces = texture->numFaces();
  layout.rects.resize(num_faces);

  int64_t total_texels = 0;
  for (int f = 0; f < num_faces; f++) {
    const Ptex::FaceInfo &info = texture->getFaceInfo(f);
    PtexAtlasRect &rect = layout.rects[f];
    rect.constant = info.isConstant();
    rect.w = rect.constant ? 1 : info.res.u() + 2;
    rect.h = rect.constant ? 1 : info.res.v() + 2;
    total_texels += int64_t(rect.w) * rect.h;
  }

  const uint side = uint(std::min(std::ceil(std::sqrt(double(total_texels))), 1e9));
  layout.width = std::clamp(int(next_power_of_two(side)), 1024, PTEX_ATLAS_MAX_WIDTH);

  vector<int> order(num_faces);
  for (int f = 0; f < num_faces; f++) {
    order[f] = f;
  }
  std::stable_sort(order.begin(), order.end(), [&](const int a, const int b) {
    const PtexAtlasRect &ra = layout.rects[a];
    const PtexAtlasRect &rb = layout.rects[b];
    return (ra.h != rb.h) ? ra.h > rb.h : ra.w > rb.w;
  });

  int x = 0, y = 0, shelf_height = 0;
  for (const int f : order) {
    PtexAtlasRect &rect = layout.rects[f];
    if (rect.w > layout.width) {
      LOG_WARNING << "Ptex: " << filepath << ": face " << f << " is too large for the atlas";
      return false;
    }
    if (x + rect.w > layout.width) {
      y += shelf_height;
      x = 0;
      shelf_height = 0;
    }
    rect.x = x;
    rect.y = y;
    x += rect.w;
    shelf_height = std::max(shelf_height, rect.h);
  }
  layout.height = y + shelf_height;

  if (layout.height > PTEX_ATLAS_MAX_HEIGHT) {
    LOG_WARNING << "Ptex: " << filepath << ": file too large for one atlas (" << layout.width
                << " x " << layout.height << ")";
    return false;
  }
  return true;
}

template<typename StorageType>
void ptex_fill_atlas(Ptex::PtexTexture *texture,
                     const PtexAtlasLayout &layout,
                     const ImageMetaData &metadata,
                     StorageType *pixels)
{
  const int channels = metadata.channels;
  const int file_channels = texture->numChannels();
  const Ptex::DataType data_type = texture->dataType();
  const int64_t row_stride = metadata.width * channels;

  memset(pixels, 0, sizeof(StorageType) * row_stride * metadata.height);

  vector<uint8_t> data;
  vector<float> texels;

  for (int f = 0; f < int(layout.rects.size()); f++) {
    const PtexAtlasRect &rect = layout.rects[f];
    const Ptex::Res res = rect.constant ? Ptex::Res(0, 0) : texture->getFaceInfo(f).res;
    const int w = res.u();
    const int h = res.v();
    const int border = rect.constant ? 0 : 1;

    const size_t num_values = size_t(w) * h * file_channels;
    data.resize(num_values * Ptex::DataSize(data_type));
    texels.resize(num_values);
    texture->getData(f, data.data(), 0, res);
    Ptex::ConvertToFloat(texels.data(), data.data(), data_type, int(num_values));

    /* Ptex texel (0, 0) is at the first face vertex, rows go along v: the same as image row 0
     * at v = 0. The border repeats the face's own edge texels. */
    for (int ty = 0; ty < rect.h; ty++) {
      const int sy = std::clamp(ty - border, 0, h - 1);
      StorageType *dst = pixels + (int64_t(rect.y) + ty) * row_stride + int64_t(rect.x) * channels;
      for (int tx = 0; tx < rect.w; tx++) {
        const int sx = std::clamp(tx - border, 0, w - 1);
        const float *src = texels.data() + (size_t(sy) * w + sx) * file_channels;
        for (int c = 0; c < channels; c++) {
          dst[tx * channels + c] = util_image_cast_from_float<StorageType>(src[c]);
        }
      }
    }
  }

  metadata.conform_pixels(pixels);
}

}  // namespace

PtexImageLoader::PtexImageLoader(const string &filepath, const Mode mode)
    : filepath(filepath), mode(mode)
{
}

PtexImageLoader::~PtexImageLoader() = default;

bool PtexImageLoader::load_metadata(ImageMetaData &metadata,
                                    const ImageLoaderParams &params,
                                    Progress & /*progress*/)
{
  PtexTexturePtr texture = ptex_open(filepath);
  PtexAtlasLayout layout;
  if (!texture || !ptex_atlas_layout(texture.get(), filepath, layout)) {
    params.load_failure_num++;
    return false;
  }

  if (mode == TABLE) {
    const int num_faces = texture->numFaces();
    metadata.width = std::min(num_faces, PTEX_TABLE_MAX_WIDTH);
    metadata.height = divide_up(num_faces, int(metadata.width));
    metadata.channels = 4;
    metadata.type = IMAGE_DATA_TYPE_FLOAT4;
    metadata.colorspace = u_colorspace_data;
    metadata.ignore_resolution_limit = true;
    return true;
  }

  metadata.width = layout.width;
  metadata.height = layout.height;
  /* shortcut: the first 4 channels are used as RGBA, upgrade if files with the alpha channel
   * elsewhere show up. */
  metadata.channels = std::min(texture->numChannels(), 4);
  const bool rgba = metadata.channels > 1;
  switch (texture->dataType()) {
    case Ptex::dt_uint8:
      metadata.type = rgba ? IMAGE_DATA_TYPE_BYTE4 : IMAGE_DATA_TYPE_BYTE;
      break;
    case Ptex::dt_uint16:
      metadata.type = rgba ? IMAGE_DATA_TYPE_USHORT4 : IMAGE_DATA_TYPE_USHORT;
      break;
    case Ptex::dt_half:
      metadata.type = rgba ? IMAGE_DATA_TYPE_HALF4 : IMAGE_DATA_TYPE_HALF;
      break;
    case Ptex::dt_float:
      metadata.type = rgba ? IMAGE_DATA_TYPE_FLOAT4 : IMAGE_DATA_TYPE_FLOAT;
      break;
  }
  metadata.colorspace_file_format = "ptex";
  /* Ptex files store unpremultiplied colors (premultiply is a reader option). */
  metadata.is_unassociated_alpha = texture->alphaChannel() >= 0 && metadata.channels == 4;
  return true;
}

bool PtexImageLoader::load_pixels(const ImageMetaData &metadata, void *pixels)
{
  PtexTexturePtr texture = ptex_open(filepath);
  PtexAtlasLayout layout;
  if (!texture || !ptex_atlas_layout(texture.get(), filepath, layout)) {
    return false;
  }

  if (mode == TABLE) {
    if (metadata.type != IMAGE_DATA_TYPE_FLOAT4 ||
        int64_t(metadata.width) * metadata.height < int64_t(layout.rects.size()))
    {
      return false;
    }
    float *table = static_cast<float *>(pixels);
    memset(table, 0, sizeof(float) * 4 * metadata.width * metadata.height);
    const float inv_width = 1.0f / float(layout.width);
    const float inv_height = 1.0f / float(layout.height);
    for (size_t f = 0; f < layout.rects.size(); f++) {
      const PtexAtlasRect &rect = layout.rects[f];
      float *texel = table + f * 4;
      if (rect.constant) {
        /* Texel center, no extent: every (u, v) reads the constant color. */
        texel[0] = (float(rect.x) + 0.5f) * inv_width;
        texel[1] = (float(rect.y) + 0.5f) * inv_height;
        texel[2] = 0.0f;
        texel[3] = 0.0f;
      }
      else {
        texel[0] = float(rect.x + 1) * inv_width;
        texel[1] = float(rect.y + 1) * inv_height;
        texel[2] = float(rect.w - 2) * inv_width;
        texel[3] = float(rect.h - 2) * inv_height;
      }
    }
    metadata.conform_pixels(pixels);
    return true;
  }

  if (metadata.width != layout.width || metadata.height != layout.height) {
    return false;
  }

  switch (metadata.type) {
    case IMAGE_DATA_TYPE_BYTE:
    case IMAGE_DATA_TYPE_BYTE4:
      ptex_fill_atlas(texture.get(), layout, metadata, static_cast<uchar *>(pixels));
      break;
    case IMAGE_DATA_TYPE_USHORT:
    case IMAGE_DATA_TYPE_USHORT4:
      ptex_fill_atlas(texture.get(), layout, metadata, static_cast<uint16_t *>(pixels));
      break;
    case IMAGE_DATA_TYPE_HALF:
    case IMAGE_DATA_TYPE_HALF4:
      ptex_fill_atlas(texture.get(), layout, metadata, static_cast<half *>(pixels));
      break;
    case IMAGE_DATA_TYPE_FLOAT:
    case IMAGE_DATA_TYPE_FLOAT4:
      ptex_fill_atlas(texture.get(), layout, metadata, static_cast<float *>(pixels));
      break;
    default:
      return false;
  }
  return true;
}

string PtexImageLoader::name() const
{
  return (mode == TABLE) ? filepath + "#ptex_table" : filepath;
}

bool PtexImageLoader::equals(const ImageLoader &other) const
{
  const PtexImageLoader &other_loader = (const PtexImageLoader &)other;
  return filepath == other_loader.filepath && mode == other_loader.mode;
}

CCL_NAMESPACE_END

#endif /* WITH_PTEX */
