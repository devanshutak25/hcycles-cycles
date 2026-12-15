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
#  include "util/path.h"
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
                       const int border,
                       PtexAtlasLayout &layout)
{
  const int num_faces = texture->numFaces();
  layout.rects.resize(num_faces);

  int64_t total_texels = 0;
  for (int f = 0; f < num_faces; f++) {
    const Ptex::FaceInfo &info = texture->getFaceInfo(f);
    PtexAtlasRect &rect = layout.rects[f];
    rect.constant = info.isConstant();
    rect.w = rect.constant ? 1 : info.res.u() + 2 * border;
    rect.h = rect.constant ? 1 : info.res.v() + 2 * border;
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

/* Texel (x, y) of a face for index i along its edge, counter-clockwise like the Ptex edges
 * (0 bottom, 1 right, 2 top, 3 left), in texel row `depth` from the edge: 0 is the first row
 * inside, -1 the first border row outside, -2 the second. Triangle faces (see
 * ptex_triangle_to_square) have edges 0 bottom (v = 0), 1 the diagonal (u + v = 1) and 2 left
 * (u = 0); inner diagonal rows are shorter, so their reads clamp to the left column. */
int2 ptex_edge_texel(
    const int edge, const int i, const int w, const int h, const int depth, const bool triangle)
{
  if (triangle && edge == 1) {
    return make_int2(std::max(w - 1 - i - depth, 0), i);
  }
  switch ((triangle && edge == 2) ? 3 : edge) {
    case 0:
      return make_int2(i, depth);
    case 1:
      return make_int2(w - 1 - depth, i);
    case 2:
      return make_int2(w - 1 - i, h - 1 - depth);
    default:
      return make_int2(depth, h - 1 - i);
  }
}

/* Replace the edge-replicated borders with the texels of the adjacent faces, so bilinear
 * filtering blends across face edges like Ptex's own filters. The interiors of all faces are in
 * the atlas already and borders only read interiors, so the face order does not matter. */
template<typename StorageType>
void ptex_fill_borders(Ptex::PtexTexture *texture,
                       const PtexAtlasLayout &layout,
                       const int border,
                       const int channels,
                       const int64_t row_stride,
                       StorageType *pixels)
{
  const int num_faces = int(layout.rects.size());
  const bool triangle = texture->meshType() == Ptex::mt_triangle;
  auto texel = [&](const PtexAtlasRect &rect, const int2 xy) {
    const int b = rect.constant ? 0 : border;
    return pixels + (int64_t(rect.y) + b + xy.y) * row_stride +
           (int64_t(rect.x) + b + xy.x) * channels;
  };

  for (int f = 0; f < num_faces; f++) {
    const PtexAtlasRect &rect = layout.rects[f];
    if (rect.constant) {
      continue;
    }
    const Ptex::FaceInfo &info = texture->getFaceInfo(f);
    const int w = rect.w - 2 * border;
    const int h = rect.h - 2 * border;

    for (int edge = 0; edge < (triangle ? 3 : 4); edge++) {
      const int nf = info.adjface(edge);
      if (nf < 0 || nf >= num_faces) {
        continue;
      }
      /* shortcut: a quad next to an n-gon sub-face shares only half its edge; that border
       * stays replicated, upgrade if seams show there. */
      const Ptex::FaceInfo &ninfo = texture->getFaceInfo(nf);
      if (ninfo.isSubface() != info.isSubface()) {
        continue;
      }
      const int nedge = info.adjedge(edge);
      const PtexAtlasRect &nrect = layout.rects[nf];
      const int nw = nrect.constant ? 1 : nrect.w - 2 * border;
      const int nh = nrect.constant ? 1 : nrect.h - 2 * border;
      const int len = (edge % 2 == 0) ? w : h;
      const int nlen = (nedge % 2 == 0) ? nw : nh;
      const int rows = (edge % 2 == 0) ? h : w;
      const int nrows = (nedge % 2 == 0) ? nh : nw;
      auto neighbor = [&](const int i, const int d, const int c) {
        return util_image_cast_to_float(
            texel(nrect, ptex_edge_texel(nedge, i, nw, nh, d, triangle))[c]);
      };

      /* Triangle diagonals (edge 1): row `depth` is centered depth / res from the edge (row 0
       * on it) and shifts half a texel along the edge per row. */
      const bool diag = triangle && edge == 1;
      const bool ndiag = triangle && nedge == 1;

      for (int d = 0; d < border; d++) {
        /* Border row d lies as deep in the neighbor as it is from the edge, in face units. */
        float dpos = (float(d) + 0.5f) / float(rows) * float(nrows) - 0.5f;
        if (triangle) {
          dpos = (diag ? float(d + 1) : float(d) + 0.5f) / float(rows) * float(nrows) -
                 (ndiag ? 0.0f : 0.5f);
        }
        dpos = std::clamp(dpos, 0.0f, float(nrows - 1));
        const int d0 = int(dpos);
        const int d1 = std::min(d0 + 1, nrows - 1);
        const float s = dpos - float(d0);
        for (int i = 0; i < len; i++) {
          /* The shared edge runs the other way in the neighbor; resample to its resolution. */
          float pos = (1.0f - (float(i) + 0.5f) / float(len)) * float(nlen) - 0.5f;
          if (triangle) {
            const float along = diag ? (float(i) - 0.5f * float(d)) / float(len) :
                                       (float(i) + 0.5f) / float(len);
            pos = (1.0f - along) * float(nlen) - (ndiag ? 0.5f * (1.0f + dpos) : 0.5f);
          }
          pos = std::clamp(pos, 0.0f, float(nlen - 1));
          const int i0 = int(pos);
          const int i1 = std::min(i0 + 1, nlen - 1);
          const float t = pos - float(i0);
          StorageType *dst = texel(rect, ptex_edge_texel(edge, i, w, h, -1 - d, triangle));
          for (int c = 0; c < channels; c++) {
            const float v0 = (1.0f - t) * neighbor(i0, d0, c) + t * neighbor(i1, d0, c);
            const float v1 = (1.0f - t) * neighbor(i0, d1, c) + t * neighbor(i1, d1, c);
            dst[c] = util_image_cast_from_float<StorageType>((1.0f - s) * v0 + s * v1);
          }
        }
      }
    }

    /* Corners: the mean of the two edge border texels in line with them (around extraordinary
     * vertices there is no single right value). */
    for (int y = -border; y < h + border; y = (y == -1) ? h : y + 1) {
      /* Only the border x and y: skip from -1 to the far border. */
      for (int x = -border; x < w + border; x = (x == -1) ? w : x + 1) {
        StorageType *dst = texel(rect, make_int2(x, y));
        const StorageType *a = texel(rect, make_int2(std::clamp(x, 0, w - 1), y));
        const StorageType *b = texel(rect, make_int2(x, std::clamp(y, 0, h - 1)));
        for (int c = 0; c < channels; c++) {
          dst[c] = util_image_cast_from_float<StorageType>(
              0.5f * (util_image_cast_to_float(a[c]) + util_image_cast_to_float(b[c])));
        }
      }
    }
  }
}

/* A Ptex triangle face of resolution r stores r * r sub-triangles packed in a square: the upright
 * sub-triangle of grid cell (i, j) at texel (i, j) (i + j < r), the inverted one at texel
 * (r - 1 - j, r - 1 - i) (PtexTriangleKernelIter: odd kernels flip u = 1 - v, v = 1 - u). Resample
 * to the (u, v) square the kernel looks up like a quad: a cell inside the triangle averages its
 * two sub-triangles, a cell on the diagonal takes its upright one, a cell outside mirrors the
 * inside across u + v = 1 so filters near the diagonal stay smooth.
 * shortcut: one texel per cell pair halves the file's detail; upgrade to a 2r grid if triangle
 * files look soft. */
void ptex_triangle_to_square(vector<float> &texels, const int r, const int channels)
{
  const vector<float> packed = texels;
  for (int j = 0; j < r; j++) {
    for (int i = 0; i < r; i++) {
      const bool inside = i + j < r;
      const int ci = inside ? i : r - 1 - j;
      const int cj = inside ? j : r - 1 - i;
      const float *up = &packed[(size_t(cj) * r + ci) * channels];
      const float *down = &packed[(size_t(r - 1 - ci) * r + (r - 1 - cj)) * channels];
      float *dst = &texels[(size_t(j) * r + i) * channels];
      for (int c = 0; c < channels; c++) {
        dst[c] = (ci + cj < r - 1) ? 0.5f * (up[c] + down[c]) : up[c];
      }
    }
  }
}

template<typename StorageType>
void ptex_fill_atlas(Ptex::PtexTexture *texture,
                     const PtexAtlasLayout &layout,
                     const int atlas_border,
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
    const int border = rect.constant ? 0 : atlas_border;

    const size_t num_values = size_t(w) * h * file_channels;
    data.resize(num_values * Ptex::DataSize(data_type));
    texels.resize(num_values);
    texture->getData(f, data.data(), 0, res);
    Ptex::ConvertToFloat(texels.data(), data.data(), data_type, int(num_values));
    if (texture->meshType() == Ptex::mt_triangle) {
      /* Triangle faces are square (the writer rejects other resolutions). */
      ptex_triangle_to_square(texels, w, file_channels);
    }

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

  ptex_fill_borders(texture, layout, atlas_border, channels, row_stride, pixels);

  metadata.conform_pixels(pixels);
}

}  // namespace

PtexImageLoader::PtexImageLoader(const string &filepath, const Mode mode, const int border)
    : filepath(filepath),
      mode(mode),
      border(border),
      file_mtime(path_modified_time(filepath)),
      file_size(path_file_size(filepath))
{
}

PtexImageLoader::~PtexImageLoader() = default;

bool PtexImageLoader::load_metadata(ImageMetaData &metadata,
                                    const ImageLoaderParams &params,
                                    Progress & /*progress*/)
{
  PtexTexturePtr texture = ptex_open(filepath);
  PtexAtlasLayout layout;
  if (!texture || !ptex_atlas_layout(texture.get(), filepath, border, layout)) {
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
    metadata.ptex_triangle = texture->meshType() == Ptex::mt_triangle;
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
  if (!texture || !ptex_atlas_layout(texture.get(), filepath, border, layout)) {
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
        texel[0] = float(rect.x + border) * inv_width;
        texel[1] = float(rect.y + border) * inv_height;
        texel[2] = float(rect.w - 2 * border) * inv_width;
        texel[3] = float(rect.h - 2 * border) * inv_height;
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
      ptex_fill_atlas(texture.get(), layout, border, metadata, static_cast<uchar *>(pixels));
      break;
    case IMAGE_DATA_TYPE_USHORT:
    case IMAGE_DATA_TYPE_USHORT4:
      ptex_fill_atlas(texture.get(), layout, border, metadata, static_cast<uint16_t *>(pixels));
      break;
    case IMAGE_DATA_TYPE_HALF:
    case IMAGE_DATA_TYPE_HALF4:
      ptex_fill_atlas(texture.get(), layout, border, metadata, static_cast<half *>(pixels));
      break;
    case IMAGE_DATA_TYPE_FLOAT:
    case IMAGE_DATA_TYPE_FLOAT4:
      ptex_fill_atlas(texture.get(), layout, border, metadata, static_cast<float *>(pixels));
      break;
    default:
      return false;
  }
  return true;
}

string PtexImageLoader::name() const
{
  const string name = (mode == TABLE) ? filepath + "#ptex_table" : filepath;
  return (border == 1) ? name : name + "#border" + std::to_string(border);
}

bool PtexImageLoader::equals(const ImageLoader &other) const
{
  const PtexImageLoader &other_loader = (const PtexImageLoader &)other;
  return filepath == other_loader.filepath && mode == other_loader.mode &&
         border == other_loader.border && file_mtime == other_loader.file_mtime &&
         file_size == other_loader.file_size;
}

CCL_NAMESPACE_END

#endif /* WITH_PTEX */
