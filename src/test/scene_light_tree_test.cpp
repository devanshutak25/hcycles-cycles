/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "device/device.h"

#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/light_tree.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"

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

/* The bit trail of every light leads to its leaf in the tree of every light set it is a member of,
 * as light_tree_pdf() in the kernel follows it. Set 0 has no sun, so its tree skips the root. Set 1
 * must not share the nodes of that tree, they skip a bit. */
TEST(scene_light_tree, bit_trails_of_light_sets)
{
  ColorSpaceManager::init_fallback_config();
  Stats stats;
  Profiler profiler;
  const unique_ptr<Device> device = Device::create(
      Device::available_devices(DEVICE_MASK_CPU).front(), stats, profiler, true);
  SceneParams params;
  params.bvh_layout = BVH_LAYOUT_EMBREE;
  const unique_ptr<Scene> scene = make_unique<Scene>(params, device.get());
  scene->integrator->set_use_light_tree(true);

  Mesh *const mesh = scene->create_node<Mesh>();
  mesh->resize_mesh(3, 1);
  for (int i = 0; i < 3; i++) {
    mesh->get_triangles()[i] = i;
  }
  mesh->get_shader()[0] = 0;
  mesh->get_smooth()[0] = false;
  packed_float3 *P = mesh->attributes.add(ATTR_STD_POSITION)->data_for_write<packed_float3>();
  P[0] = make_float3(0.0f, 0.0f, 0.0f);
  P[1] = make_float3(1.0f, 0.0f, 0.0f);
  P[2] = make_float3(0.0f, 1.0f, 0.0f);
  array<Node *> shaders;
  shaders.push_back_slow(scene->default_surface);
  mesh->set_used_shaders(shaders);
  mesh->tag_update(scene.get(), true);
  for (const uint set : {0, 1}) {
    Object *const object = scene->create_node<Object>();
    object->set_geometry(mesh);
    object->set_tfm(transform_identity());
    object->set_receiver_light_set(set);
    object->tag_update(scene.get());
  }

  Shader *const light_shader = scene->create_node<Shader>();
  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
  EmissionNode *const emission = graph->create_node<EmissionNode>();
  graph->connect(emission->output("Emission"), graph->output()->input("Surface"));
  light_shader->set_graph(std::move(graph));
  light_shader->tag_update(scene.get());

  const auto add_light = [&](Light *light, const Transform &tfm, const uint64_t membership) {
    array<Node *> light_shaders;
    light_shaders.push_back_slow(light_shader);
    light->set_used_shaders(light_shaders);
    light->set_strength(one_float3());
    Object *const object = scene->create_node<Object>();
    object->set_geometry(light);
    object->set_tfm(tfm);
    object->set_light_set_membership(membership);
    object->tag_update(scene.get());
  };
  for (int i = 0; i < 64; i++) {
    add_light(scene->create_node<PointLight>(),
              transform_translate(float(i % 8), float(i / 8), 3.0f),
              LIGHT_LINK_MASK_ALL);
  }
  add_light(scene->create_node<SunLight>(), transform_identity(), uint64_t(1) << 1);

  Progress progress;
  scene->device_update(device.get(), progress);
  ASSERT_FALSE(progress.get_cancel() || progress.get_error()) << progress.get_error_message();

  const DeviceScene &dscene = scene->dscene;
  ASSERT_EQ(dscene.light_tree_emitters.size(), 65);
  const KernelLightTreeNode *knodes = dscene.light_tree_nodes.data();
  const int num_lights[] = {64, 65};
  for (const int set : {0, 1}) {
    int num_found = 0;
    for (int emitter = 0; emitter < 65; emitter++) {
      uint bit_trail = dscene.light_tree_emitters.data()[emitter].bit_trail;
      const KernelLightTreeNode *knode =
          &knodes[dscene.data.light_link_sets[set].light_tree_root];
      while (knode->type == LIGHT_TREE_INNER) {
        bit_trail >>= knode->bit_skip;
        knode = &knodes[(bit_trail & 1) ? knode->inner.right_child : knode->inner.left_child];
        bit_trail >>= 1;
      }
      num_found += emitter >= knode->leaf.first_emitter &&
                   emitter < knode->leaf.first_emitter + knode->num_emitters;
    }
    EXPECT_EQ(num_found, num_lights[set]) << "light set " << set;
  }
}

CCL_NAMESPACE_END
