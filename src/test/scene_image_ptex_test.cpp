/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "scene/image_ptex.h"

#include "util/path.h"

CCL_NAMESPACE_BEGIN

/* The image manager shares an image between loaders that are equal. A file that was written again
 * must be loaded again. */
TEST(SceneImagePtex, equals_after_file_change)
{
  const string filepath = path_join(testing::TempDir(), "cycles_scene_image_ptex_test.ptx");
  string content = "1";
  ASSERT_TRUE(path_write_text(filepath, content));

  for (const PtexImageLoader::Mode mode : {PtexImageLoader::ATLAS, PtexImageLoader::TABLE}) {
    const PtexImageLoader before(filepath, mode, 1);
    EXPECT_TRUE(before.equals(PtexImageLoader(filepath, mode, 1)));
    EXPECT_FALSE(before.equals(PtexImageLoader(filepath, mode, 2)));

    /* Another size, so that the test does not depend on the resolution of the file time. */
    content += "2";
    ASSERT_TRUE(path_write_text(filepath, content));
    const PtexImageLoader after(filepath, mode, 1);
    EXPECT_FALSE(before.equals(after));
    EXPECT_TRUE(after.equals(PtexImageLoader(filepath, mode, 1)));

    /* A file that is missing at first and is exported later. */
    path_remove(filepath);
    const PtexImageLoader missing(filepath, mode, 1);
    ASSERT_TRUE(path_write_text(filepath, content));
    EXPECT_FALSE(missing.equals(PtexImageLoader(filepath, mode, 1)));
  }

  path_remove(filepath);
}

CCL_NAMESPACE_END
