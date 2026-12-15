/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#ifdef WITH_PTEX

#  include "scene/image_loader.h"

CCL_NAMESPACE_BEGIN

/* Loads a Ptex file as two ordinary images (triangle faces are resampled to the (u, v) square):
 * - ATLAS: all face textures packed into one image, each with a border of `border` texels (1 for
 *   closest and linear interpolation, 2 for cubic) filled from the adjacent faces.
 * - TABLE: one FLOAT4 texel per Ptex face with its atlas rectangle (u0, v0, du, dv) in normalized
 *   atlas coordinates. The table ignores the texture size limit.
 * Both modes compute the same deterministic layout from the file's face info. */
class PtexImageLoader : public ImageLoader {
 public:
  enum Mode { ATLAS, TABLE };

  PtexImageLoader(const string &filepath, Mode mode, int border = 1);
  ~PtexImageLoader() override;

  bool load_metadata(ImageMetaData &metadata,
                     const ImageLoaderParams &params,
                     Progress &progress) override;
  bool load_pixels(const ImageMetaData &metadata, void *pixels) override;
  string name() const override;
  bool equals(const ImageLoader &other) const override;

 protected:
  string filepath;
  Mode mode;
  int border;
  /* The file as it was on disk when the image was added, like OIIOImageLoader: the atlas and the
   * table are loaded again together when the file changed. */
  uint64_t file_mtime = 0;
  size_t file_size = 0;
};

CCL_NAMESPACE_END

#endif /* WITH_PTEX */
