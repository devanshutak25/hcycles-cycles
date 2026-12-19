/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "device/device.h"

#include "scene/light_tree.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/scene.h"

#include "util/colorspace.h"
#include "util/profiling.h"
#include "util/progress.h"
#include "util/stats.h"

CCL_NAMESPACE_BEGIN

/* Objects in a light set past the maximum use set 0, they do not mark another set as used. */
TEST(scene_light_tree, receiver_sets_past_maximum)
{
  ColorSpaceManager::init_fallback_config();
  Stats stats;
  Profiler profiler;
  const DeviceInfo device_info;
  const unique_ptr<Device> device = Device::create(device_info, stats, profiler, true);
  const unique_ptr<Scene> scene = make_unique<Scene>(SceneParams(), device.get());
  Mesh *const mesh = scene->create_node<Mesh>();
  for (const uint set : {3, LIGHT_LINK_SET_MAX - 1, LIGHT_LINK_SET_MAX + 5}) {
    Object *const object = scene->create_node<Object>();
    object->set_geometry(mesh);
    object->set_receiver_light_set(set);
  }

  Progress progress;
  const LightTree light_tree(scene.get(), &scene->dscene, progress, 8);
  EXPECT_EQ(light_tree.light_link_receiver_used,
            uint64_t(1) | (uint64_t(1) << 3) | (uint64_t(1) << (LIGHT_LINK_SET_MAX - 1)));
}

CCL_NAMESPACE_END
