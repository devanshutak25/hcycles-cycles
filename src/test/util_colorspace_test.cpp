/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <algorithm>

#include <gtest/gtest.h>

#include "util/colorspace.h"

#include <OpenColorIO/OpenColorIO.h>
namespace OCIO = OCIO_NAMESPACE;

CCL_NAMESPACE_BEGIN

/* Detect scene linear interop ID, using the builtin OpenColorIO default config with the
 * scene_linear role changed to the given colorspace. */
static std::string scene_linear_interop_id(const char *scene_linear, const bool srgb_encoded)
{
  const OCIO::ConstConfigRcPtr prev_config = OCIO::GetCurrentConfig();

  const OCIO::ConfigRcPtr config =
      OCIO::Config::CreateFromFile("ocio://default")->createEditableCopy();
  config->setRole("scene_linear", scene_linear);
  OCIO::SetCurrentConfig(config);

  const std::string interop_id = ColorSpaceManager::get_scene_linear_interop_id(srgb_encoded);

  OCIO::SetCurrentConfig(prev_config);
  return interop_id;
}

TEST(util_colorspace, scene_linear_interop_id)
{
  EXPECT_EQ(scene_linear_interop_id("Linear Rec.709 (sRGB)", false), "lin_rec709_scene");
  EXPECT_EQ(scene_linear_interop_id("Linear Rec.709 (sRGB)", true), "srgb_rec709_scene");

  EXPECT_EQ(scene_linear_interop_id("Linear Rec.2020", false), "lin_rec2020_scene");
  EXPECT_EQ(scene_linear_interop_id("Linear Rec.2020", true), "srgb_rec2020_scene");

  EXPECT_EQ(scene_linear_interop_id("ACEScg", false), "lin_ap1_scene");
  EXPECT_EQ(scene_linear_interop_id("ACEScg", true), "srgb_ap1_scene");

  EXPECT_EQ(scene_linear_interop_id("Linear P3-D65", false), "unknown");
}

/* Linear Rec.709 has a matrix to other scene linear spaces, also when the configuration has no
 * space of that name. */
TEST(util_colorspace, builtin_rec709)
{
  const OCIO::ConstConfigRcPtr prev_config = OCIO::GetCurrentConfig();
  const OCIO::ConfigRcPtr config =
      OCIO::Config::CreateFromFile("ocio://default")->createEditableCopy();

  config->setRole("scene_linear", "Linear Rec.709 (sRGB)");
  OCIO::SetCurrentConfig(config->createEditableCopy());
  EXPECT_EQ(ColorSpaceManager::detect_known_colorspace(u_colorspace_rec709, "", "", true),
            u_colorspace_scene_linear);

  config->setRole("scene_linear", "ACEScg");
  OCIO::SetCurrentConfig(config->createEditableCopy());
  EXPECT_EQ(ColorSpaceManager::detect_known_colorspace(u_colorspace_rec709, "", "", true),
            u_colorspace_rec709);
  float pixel[4] = {0.8f, 0.4f, 0.2f, 1.0f};
  ColorSpaceManager::to_scene_linear(u_colorspace_rec709, pixel, 1, 1, 4, true, false, true);
  EXPECT_NEAR(pixel[0], 0.6358f, 1e-3f);
  EXPECT_NEAR(pixel[1], 0.4254f, 1e-3f);
  EXPECT_NEAR(pixel[2], 0.2343f, 1e-3f);

  OCIO::SetCurrentConfig(prev_config);
}

/* Alpha of a texture is coverage: a color space with an RGBA matrix does not change it, and other
 * color spaces convert the color as before. */
TEST(util_colorspace, alpha_is_coverage)
{
  const OCIO::ConstConfigRcPtr prev_config = OCIO::GetCurrentConfig();
  const OCIO::ConfigRcPtr config =
      OCIO::Config::CreateFromFile("ocio://default")->createEditableCopy();
  const OCIO::MatrixTransformRcPtr matrix = OCIO::MatrixTransform::Create();
  const double m44[16] = {2, 0, 0, 0.5, 0, 1, 0, 0, 0, 0, 1, 0, 0.25, 0, 0, 0.5};
  matrix->setMatrix(m44);
  const OCIO::ColorSpaceRcPtr space = OCIO::ColorSpace::Create();
  space->setName("rgba_matrix");
  space->setTransform(matrix, OCIO::COLORSPACE_DIR_TO_REFERENCE);
  config->addColorSpace(space);
  config->setRole("scene_linear", "ACES2065-1");
  OCIO::SetCurrentConfig(config);

  const ustring name("rgba_matrix");
  EXPECT_TRUE(ColorSpaceManager::colorspace_uses_alpha(name));
  EXPECT_FALSE(ColorSpaceManager::colorspace_uses_alpha(ustring("ACEScg")));
  /* Automatic is one of the default roles. */
  EXPECT_FALSE(ColorSpaceManager::colorspace_uses_alpha(u_colorspace_auto));
  config->setRole("default_float", "rgba_matrix");
  OCIO::SetCurrentConfig(config->createEditableCopy());
  EXPECT_TRUE(ColorSpaceManager::colorspace_uses_alpha(u_colorspace_auto));
  EXPECT_TRUE(ColorSpaceManager::colorspace_uses_alpha(u_colorspace_srgb_float));
  EXPECT_FALSE(ColorSpaceManager::colorspace_uses_alpha(u_colorspace_srgb));

  /* A row longer than the image, whose padding stays as it is. */
  float pixels[2 * 3 * 4];
  std::fill_n(pixels, 24, 7.0f);
  for (const int i : {0, 1, 3, 4}) {
    const float alpha = (i == 0) ? 0.0f : 0.25f * i;
    const float pixel[4] = {0.1f * i, 0.5f, 0.25f, alpha};
    std::copy_n(pixel, 4, pixels + i * 4);
  }
  ColorSpaceManager::to_scene_linear(name, pixels, 2, 2, 12, true, false, true);
  for (const int i : {0, 1, 3, 4}) {
    EXPECT_NEAR(pixels[i * 4], 0.2f * i, 1e-6f);
    EXPECT_NEAR(pixels[i * 4 + 1], 0.5f, 1e-6f);
    EXPECT_EQ(pixels[i * 4 + 3], (i == 0) ? 0.0f : 0.25f * i);
  }
  for (const int i : {2, 5}) {
    EXPECT_EQ(pixels[i * 4], 7.0f);
  }

  /* The same bits as with alpha in the conversion, for color spaces that do not touch it. */
  const OCIO::ConstCPUProcessorRcPtr processor =
      config->getProcessor("sRGB - Texture", "scene_linear")->getDefaultCPUProcessor();
  for (int i = 0; i < 100; i++) {
    float pixel[4] = {0.013f * i, 1.0f - 0.007f * i, 0.0021f * i * i, 0.3f};
    float expected[4];
    std::copy_n(pixel, 4, expected);
    processor->applyRGBA(expected);
    ColorSpaceManager::to_scene_linear(
        ustring("sRGB - Texture"), pixel, 1, 1, 4, true, false, true);
    for (int c = 0; c < 4; c++) {
      EXPECT_EQ(pixel[c], expected[c]);
    }
  }

  OCIO::SetCurrentConfig(prev_config);
}

/* Without an OCIO variable the default role is raw data, which byte images known to be sRGB are
 * not. Images on automatic keep the role. */
TEST(util_colorspace, srgb_byte_raw_config)
{
  const OCIO::ConstConfigRcPtr prev_config = OCIO::GetCurrentConfig();
  OCIO::SetCurrentConfig(OCIO::Config::CreateRaw());

  EXPECT_EQ(ColorSpaceManager::detect_known_colorspace(u_colorspace_srgb_float, "", "", false),
            u_colorspace_scene_linear_srgb);
  EXPECT_EQ(ColorSpaceManager::detect_known_colorspace(u_colorspace_auto, "", "", false),
            u_colorspace_data);

  OCIO::SetCurrentConfig(prev_config);
}

/* Caches made for another configuration are not used, also not for one without the role. */
TEST(util_colorspace, config_id)
{
  const OCIO::ConstConfigRcPtr prev_config = OCIO::GetCurrentConfig();
  const OCIO::ConfigRcPtr config =
      OCIO::Config::CreateFromFile("ocio://default")->createEditableCopy();
  OCIO::SetCurrentConfig(config->createEditableCopy());
  const std::string id = ColorSpaceManager::get_config_id();
  EXPECT_FALSE(id.empty());

  config->setRole("scene_linear", "Linear Rec.709 (sRGB)");
  OCIO::SetCurrentConfig(config->createEditableCopy());
  EXPECT_NE(ColorSpaceManager::get_config_id(), id);

  OCIO::SetCurrentConfig(prev_config);
}

CCL_NAMESPACE_END
