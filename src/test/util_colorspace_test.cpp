/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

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
