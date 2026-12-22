/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include <random>

#include "device/device.h"

#include "kernel/light/tree.h"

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

namespace {

/* Receivers in the light sets 0 to `num_sets` - 1, and lights with a membership in these sets. */
struct LightSetScene {
  Stats stats;
  Profiler profiler;
  unique_ptr<Device> device;
  unique_ptr<Scene> scene;
  Shader *light_shader;

  explicit LightSetScene(const uint num_sets)
  {
    ColorSpaceManager::init_fallback_config();
    device = Device::create(
        Device::available_devices(DEVICE_MASK_CPU).front(), stats, profiler, true);
    SceneParams params;
    params.bvh_layout = BVH_LAYOUT_EMBREE;
    scene = make_unique<Scene>(params, device.get());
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
    for (uint set = 0; set < num_sets; set++) {
      Object *const object = scene->create_node<Object>();
      object->set_geometry(mesh);
      object->set_tfm(transform_identity());
      object->set_receiver_light_set(set);
      object->tag_update(scene.get());
    }

    light_shader = scene->create_node<Shader>();
    unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
    EmissionNode *const emission = graph->create_node<EmissionNode>();
    graph->connect(emission->output("Emission"), graph->output()->input("Surface"));
    light_shader->set_graph(std::move(graph));
    light_shader->tag_update(scene.get());
  }

  template<class T> void add_light(const Transform &tfm, const uint64_t membership)
  {
    T *const light = scene->create_node<T>();
    array<Node *> light_shaders;
    light_shaders.push_back_slow(light_shader);
    light->set_used_shaders(light_shaders);
    light->set_strength(one_float3());
    Object *const object = scene->create_node<Object>();
    object->set_geometry(light);
    object->set_tfm(tfm);
    object->set_light_set_membership(membership);
    object->tag_update(scene.get());
  }

  void update()
  {
    Progress progress;
    scene->device_update(device.get(), progress);
    ASSERT_FALSE(progress.get_cancel() || progress.get_error()) << progress.get_error_message();
  }
};

}  // namespace

/* The bit trail of every light leads to its leaf in the tree of every light set it is a member of,
 * as light_tree_pdf() in the kernel follows it. Set 0 has no sun, so its tree skips the root. Set
 * 1 must not share the nodes of that tree, they skip a bit. */
TEST(scene_light_tree, bit_trails_of_light_sets)
{
  LightSetScene s(2);
  for (int i = 0; i < 64; i++) {
    s.add_light<PointLight>(transform_translate(float(i % 8), float(i / 8), 3.0f),
                            LIGHT_LINK_MASK_ALL);
  }
  s.add_light<SunLight>(transform_identity(), uint64_t(1) << 1);
  s.update();

  const DeviceScene &dscene = s.scene->dscene;
  ASSERT_EQ(dscene.light_tree_emitters.size(), 65);
  const KernelLightTreeNode *knodes = dscene.light_tree_nodes.data();
  const int num_lights[] = {64, 65};
  for (const int set : {0, 1}) {
    int num_found = 0;
    for (int emitter = 0; emitter < 65; emitter++) {
      uint bit_trail = dscene.light_tree_emitters.data()[emitter].bit_trail;
      const KernelLightTreeNode *knode = &knodes[dscene.data.light_link_sets[set].light_tree_root];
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

/* With random links, the kernel can sample every light that lights a receiver, with the
 * probability that light_tree_pdf() gives a bounce ray which hits the light. */
TEST(scene_light_tree, random_light_links)
{
  constexpr int num_sets = 6;
  std::mt19937 rng(1);
  const auto rand = [&rng](const int n) { return int(rng() % uint(n)); };

  for (int run = 0; run < 40; run++) {
    SCOPED_TRACE(run);
    LightSetScene s(num_sets);
    /* A few kinds of links, as in a scene. The first run is the smallest failure of the past: one
     * light for set 1 only, one for set 2 only and one for all. */
    vector<uint64_t> links = {uint64_t(1) << 1, uint64_t(1) << 2, LIGHT_LINK_MASK_ALL};
    if (run > 0) {
      links.resize(2 + rand(5));
      for (uint64_t &link : links) {
        link = rand(4) ? uint64_t(1 + rand((1 << num_sets) - 1)) : LIGHT_LINK_MASK_ALL;
      }
    }
    const int num_suns = run ? rand(9) : 3;
    const int num_points = run ? 1 + rand(40) : 0;
    for (int i = 0; i < num_suns; i++) {
      s.add_light<SunLight>(transform_identity(), run ? links[rand(links.size())] : links[i]);
    }
    for (int i = 0; i < num_points; i++) {
      s.add_light<PointLight>(
          transform_translate(float(rand(20)), float(rand(20)), -1.0f - rand(5)),
          links[rand(links.size())]);
    }
    s.update();

    DeviceScene &dscene = s.scene->dscene;
    ThreadKernelGlobalsCPU kg(KernelGlobalsCPU(), nullptr, s.profiler, 0);
    kg.data = dscene.data;
    const auto fetch = [](auto &array, const auto &memory) {
      array.data = memory.data();
      array.width = int(memory.size());
    };
    fetch(kg.object_records, dscene.objects);
    fetch(kg.object_rows, dscene.object_rows);
    fetch(kg.lights, dscene.lights);
    fetch(kg.light_tree_nodes, dscene.light_tree_nodes);
    fetch(kg.light_tree_emitters, dscene.light_tree_emitters);
    fetch(kg.light_to_tree, dscene.light_to_tree);

    const int num_emitters = num_suns + num_points;
    ASSERT_EQ(dscene.light_tree_emitters.size(), num_emitters);
    /* The suns and the points are on this side of the receiver. */
    const float3 P = make_float3(5.0f, 5.0f, 0.0f);
    const float3 N = make_float3(0.0f, 0.0f, -1.0f);

    for (int receiver = 0; receiver < num_sets; receiver++) {
      SCOPED_TRACE(receiver);
      const uint set = dscene.objects[dscene.object_rows[receiver].klass].receiver_light_set;
      vector<float> pdf(num_emitters);
      float sum = 0.0f;
      for (int emitter = 0; emitter < num_emitters; emitter++) {
        pdf[emitter] = light_tree_pdf<false>(
            &kg, P, N, 0.0f, PATH_RAY_MIS_HAD_TRANSMISSION, 0, emitter, receiver);
        sum += pdf[emitter];
        const int object = dscene.light_tree_emitters[emitter].object_id;
        const KernelObject &light = dscene.objects[dscene.object_rows[object].klass];
        if (light.light_set_membership & (uint64_t(1) << set)) {
          EXPECT_GT(pdf[emitter], 0.0f) << "light " << emitter << " is not reachable";
        }
      }

      /* Forward: the same probability for each sample, and the right number of samples. */
      constexpr int num_samples = 2000;
      vector<int> count(num_emitters, 0);
      int num_found = 0;
      for (int i = 0; i < num_samples; i++) {
        LightSample ls;
        if (light_tree_sample<false>(&kg,
                                     (i + 0.5f) / num_samples,
                                     P,
                                     N,
                                     0.0f,
                                     receiver,
                                     SR_BSDF_HAS_TRANSMISSION,
                                     &ls))
        {
          ASSERT_NEAR(ls.pdf_selection, pdf[ls.emitter_id], 1e-4f * pdf[ls.emitter_id]);
          count[ls.emitter_id]++;
          num_found++;
        }
      }
      if (num_found) {
        EXPECT_EQ(num_found, num_samples);
        EXPECT_NEAR(sum, 1.0f, 1e-4f);
      }
      for (int emitter = 0; emitter < num_emitters; emitter++) {
        EXPECT_NEAR(float(count[emitter]) / num_samples, pdf[emitter], 0.01f);
      }
    }
  }
}

CCL_NAMESPACE_END
