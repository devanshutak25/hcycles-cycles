/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include <functional>

#include "device/device.h"

#include "scene/camera.h"
#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/light_tree.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/scene_attributes.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"

#include "util/colorspace.h"
#include "util/profiling.h"
#include "util/progress.h"
#include "util/stats.h"

CCL_NAMESPACE_BEGIN

namespace {

/* A mesh light of one triangle, lit by the output of a node, and a point light. */
struct EmissionScene {
  Stats stats;
  Profiler profiler;
  unique_ptr<Device> device;
  unique_ptr<Scene> scene;
  Shader *shader;
  Mesh *mesh;
  Object *object;
  PointLight *light;
  Object *light_object;

  using CreateNode = std::function<ShaderOutput *(ShaderGraph *)>;

  explicit EmissionScene(const CreateNode &create_node)
  {
    ColorSpaceManager::init_fallback_config();
    device = Device::create(
        Device::available_devices(DEVICE_MASK_CPU).front(), stats, profiler, true);
    SceneParams params;
    params.bvh_layout = BVH_LAYOUT_EMBREE;
    /* As in a viewport. */
    params.bvh_type = BVH_TYPE_DYNAMIC;
    scene = make_unique<Scene>(params, device.get());
    scene->integrator->set_use_light_tree_textured_emission(true);

    shader = scene->create_node<Shader>();
    set_graph(create_node);

    mesh = scene->create_node<Mesh>();
    mesh->resize_mesh(3, 1);
    mesh->get_triangles()[0] = 0;
    mesh->get_triangles()[1] = 1;
    mesh->get_triangles()[2] = 2;
    mesh->get_shader()[0] = 0;
    mesh->get_smooth()[0] = false;
    set_positions(1.0f);
    set_uv(1.0f);
    array<Node *> used_shaders;
    used_shaders.push_back_slow(shader);
    mesh->set_used_shaders(used_shaders);
    mesh->tag_update(scene.get(), true);

    object = scene->create_node<Object>();
    object->set_geometry(mesh);
    object->set_tfm(transform_identity());
    object->tag_update(scene.get());

    light = scene->create_node<PointLight>();
    array<Node *> light_shaders;
    light_shaders.push_back_slow(scene->default_light);
    light->set_used_shaders(light_shaders);
    light->set_strength(one_float3());
    light_object = scene->create_node<Object>();
    light_object->set_geometry(light);
    light_object->set_tfm(transform_identity());
    light_object->tag_update(scene.get());
  }

  void set_graph(const CreateNode &create_node)
  {
    unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
    EmissionNode *emission = graph->create_node<EmissionNode>();
    emission->set_strength(10.0f);
    graph->connect(create_node(graph.get()), emission->input("Color"));
    graph->connect(emission->output("Emission"), graph->output()->input("Surface"));
    shader->set_graph(std::move(graph));
    shader->tag_update(scene.get());
  }

  void set_positions(const float size)
  {
    packed_float3 *P =
        mesh->attributes.add(ATTR_STD_POSITION)->data_for_write<packed_float3>();
    P[0] = make_float3(1.0f, 1.0f, 1.0f);
    P[1] = make_float3(1.0f + size, 1.0f, 1.0f);
    P[2] = make_float3(1.0f, 1.0f + size, 1.0f);
    mesh->tag_position_modified();
  }

  void set_uv(const float scale)
  {
    Attribute *attr = mesh->attributes.find(ustring("uv"));
    if (!attr) {
      attr = mesh->attributes.add(ustring("uv"), TypeFloat2, ATTR_ELEMENT_CORNER);
    }
    float2 *uv = attr->data_for_write<float2>();
    uv[0] = make_float2(scale, scale);
    uv[1] = make_float2(2.0f * scale, scale);
    uv[2] = make_float2(scale, 2.0f * scale);
    attr->modified = true;
  }

  /* Move the point light. */
  void move_light(const float x)
  {
    light_object->set_tfm(transform_translate(x, 0.0f, 5.0f));
    light_object->tag_update(scene.get());
  }

  float update()
  {
    Progress progress;
    scene->device_update(device.get(), progress);
    EXPECT_FALSE(progress.get_cancel() || progress.get_error()) << progress.get_error_message();
    return scene->light_manager->get_triangle_emission(mesh, 0);
  }
};

template<class T> EmissionScene::CreateNode node_output(const char *output)
{
  return [output](ShaderGraph *graph) { return graph->create_node<T>()->output(output); };
}

/* An edit gives the estimate of a new scene with the edited data, also when lights changed in the
 * same update or in one of their own. */
void test_edit(const EmissionScene::CreateNode &create_node,
               const std::function<void(EmissionScene &)> &edit)
{
  EmissionScene fresh(create_node);
  edit(fresh);
  const float expected = fresh.update();
  EXPECT_GT(expected, 0.0f);

  EmissionScene live(create_node);
  const float start = live.update();
  EXPECT_GT(start, 0.0f);
  EXPECT_NE(start, expected);
  live.move_light(1.0f);
  EXPECT_EQ(live.update(), start);

  edit(live);
  live.move_light(2.0f);
  EXPECT_EQ(live.update(), expected);
  live.move_light(3.0f);
  EXPECT_EQ(live.update(), expected);
}

}  // namespace

TEST(scene_light_emission, shader)
{
  test_edit(node_output<GeometryNode>("Position"), [](EmissionScene &s) {
    s.set_graph([](ShaderGraph *graph) {
      VectorMathNode *math = graph->create_node<VectorMathNode>();
      math->set_math_type(NODE_VECTOR_MATH_ADD);
      math->set_vector2(make_float3(3.0f, 0.0f, 0.0f));
      graph->connect(graph->create_node<GeometryNode>()->output("Position"),
                     math->input("Vector1"));
      return math->output("Vector");
    });
  });
}

TEST(scene_light_emission, positions)
{
  test_edit(node_output<GeometryNode>("Position"), [](EmissionScene &s) {
    s.set_positions(3.0f);
    s.mesh->tag_update(s.scene.get(), false);
  });
}

TEST(scene_light_emission, transform)
{
  test_edit(node_output<GeometryNode>("Position"), [](EmissionScene &s) {
    s.object->set_tfm(transform_translate(2.0f, 0.0f, 0.0f));
    s.object->tag_update(s.scene.get());
  });
}

TEST(scene_light_emission, uv)
{
  test_edit(
      [](ShaderGraph *graph) {
        AttributeNode *node = graph->create_node<AttributeNode>();
        node->set_attribute(ustring("uv"));
        return node->output("Vector");
      },
      [](EmissionScene &s) {
        s.set_uv(3.0f);
        s.mesh->tag_update(s.scene.get(), false);
      });
}

/* Light candidates of surfaces and those of volumes both use the estimates of textured lamps, also
 * when they are turned on after the first update. */
TEST(scene_light_emission, light_candidates)
{
  const std::function<void(Integrator *, int)> settings[] = {
      [](Integrator *integrator, int num) { integrator->set_light_candidates(num); },
      [](Integrator *integrator, int num) { integrator->set_volume_light_candidates(num); }};
  for (const auto &set_candidates : settings) {
    EmissionScene s(node_output<GeometryNode>("Position"));
    s.scene->integrator->set_use_light_tree(true);
    array<Node *> light_shaders;
    light_shaders.push_back_slow(s.shader);
    s.light->set_used_shaders(light_shaders);
    for (const int num : {1, 4, 1}) {
      set_candidates(s.scene->integrator, num);
      s.update();
      EXPECT_EQ(s.scene->dscene.data.integrator.use_light_emission, num > 1);
      EXPECT_EQ(s.scene->dscene.light_emission.size(), num > 1 ? 1 : 0);
    }
  }
}

/* A channel that no evaluated point has keeps a small estimate: the texture can have it between the
 * points, and a light of that color would never be picked. */
TEST(scene_light_emission, light_candidates_missing_channel)
{
  EmissionScene s([](ShaderGraph *graph) {
    VectorMathNode *math = graph->create_node<VectorMathNode>();
    math->set_math_type(NODE_VECTOR_MATH_MULTIPLY);
    math->set_vector2(make_float3(1.0f, 0.0f, 0.0f));
    graph->connect(graph->create_node<GeometryNode>()->output("Position"), math->input("Vector1"));
    return math->output("Vector");
  });
  s.scene->integrator->set_use_light_tree(true);
  s.scene->integrator->set_light_candidates(4);
  s.light->set_radius(1.0f);
  array<Node *> light_shaders;
  light_shaders.push_back_slow(s.shader);
  s.light->set_used_shaders(light_shaders);
  s.update();
  ASSERT_EQ(s.scene->dscene.light_emission.size(), 1);
  const float4 emission = s.scene->dscene.light_emission[0];
  EXPECT_GT(emission.x, 0.0f);
  EXPECT_FLOAT_EQ(emission.y, 0.01f * emission.x);
  EXPECT_FLOAT_EQ(emission.z, 0.01f * emission.x);
}

/* A world of one color is sampled as a light when it is linked. The receiver and blocker set that
 * the links of other lights give its object do not link it. */
TEST(scene_light_emission, uniform_world_links)
{
  EmissionScene s(node_output<GeometryNode>("Position"));
  BackgroundLight *world = s.scene->create_node<BackgroundLight>();
  array<Node *> light_shaders;
  light_shaders.push_back_slow(s.scene->default_background);
  world->set_used_shaders(light_shaders);
  world->set_use_mis(true);
  world->set_map_resolution(16);
  world->set_strength(one_float3());
  Object *object = s.scene->create_node<Object>();
  object->set_geometry(world);
  object->set_tfm(transform_identity());

  const auto is_sampled = [&]() {
    world->tag_update(s.scene.get());
    object->tag_update(s.scene.get());
    s.update();
    return bool(s.scene->dscene.data.background.use_mis);
  };
  EXPECT_FALSE(is_sampled());
  object->set_receiver_light_set(1);
  object->set_blocker_shadow_set(1);
  EXPECT_FALSE(is_sampled());
  object->set_light_set_membership(1);
  EXPECT_TRUE(is_sampled());
  object->set_light_set_membership(LIGHT_LINK_MASK_ALL);
  EXPECT_FALSE(is_sampled());
  object->set_shadow_set_membership(1);
  EXPECT_TRUE(is_sampled());

  /* A linked World stays in the tree. Its map already includes the shader strength. */
  world->set_average_radiance(2.0f);
  s.scene->default_background->emission_estimate = make_float3(5.0f);
  const auto energy = [&]() {
    return LightTreeEmitter(s.scene.get(), -1, object->get_device_index()).measure.energy;
  };
  s.scene->dscene.data.integrator.use_world_radiance_only = false;
  EXPECT_FLOAT_EQ(energy(), 10.0f * M_PI_F);
  s.scene->dscene.data.integrator.use_world_radiance_only = true;
  EXPECT_FLOAT_EQ(energy(), 2.0f * M_PI_F);
}

/* Object attributes are no sockets: only the object manager is told. */
TEST(scene_light_emission, object_attribute)
{
  const auto set_value = [](EmissionScene &s, const float value) {
    s.object->attributes.clear();
    s.object->attributes.push_back(ParamValue(ustring("glow"), TypeFloat, 1, &value));
    s.scene->object_manager->tag_update(s.scene.get(), ObjectManager::OBJECT_MODIFIED);
  };
  test_edit(
      [](ShaderGraph *graph) {
        /* Position keeps the emission from being constant without the attribute. */
        AttributeNode *node = graph->create_node<AttributeNode>();
        node->set_attribute(ustring("glow"));
        VectorMathNode *math = graph->create_node<VectorMathNode>();
        math->set_math_type(NODE_VECTOR_MATH_ADD);
        graph->connect(node->output("Vector"), math->input("Vector1"));
        graph->connect(graph->create_node<GeometryNode>()->output("Position"),
                       math->input("Vector2"));
        return math->output("Vector");
      },
      [&](EmissionScene &s) { set_value(s, 4.0f); });
}

TEST(scene_light_emission, camera)
{
  test_edit(node_output<TextureCoordinateNode>("Camera"), [](EmissionScene &s) {
    s.scene->camera->set_matrix(transform_translate(4.0f, 2.0f, -3.0f));
  });
}

TEST(scene_light_emission, scene_time)
{
  test_edit(
      [](ShaderGraph *graph) {
        VectorMathNode *math = graph->create_node<VectorMathNode>();
        math->set_math_type(NODE_VECTOR_MATH_ADD);
        graph->connect(graph->create_node<SceneTimeNode>()->output("Seconds"),
                       math->input("Vector1"));
        graph->connect(graph->create_node<GeometryNode>()->output("Position"),
                       math->input("Vector2"));
        return math->output("Vector");
      },
      [](EmissionScene &s) {
        s.scene->scene_attribute->set_time(5.0f);
        s.scene->scene_attribute->tag_update(s.scene.get(), SceneAttributes::UPDATE_ALL);
      });
}

CCL_NAMESPACE_END
