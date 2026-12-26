/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include <atomic>

#include "device/device.h"

#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"

#include "subd/dice.h"

#include "util/colorspace.h"
#include "util/profiling.h"
#include "util/progress.h"
#include "util/stats.h"

CCL_NAMESPACE_BEGIN

namespace {

/* A quad facing +Z that moves by one unit in Z over three motion steps, with true displacement. */
struct DisplacedQuad {
  Stats stats;
  Profiler profiler;
  unique_ptr<Device> device;
  unique_ptr<Scene> scene;
  Shader *shader;
  Mesh *mesh;

  DisplacedQuad()
  {
    ColorSpaceManager::init_fallback_config();
    device = Device::create(
        Device::available_devices(DEVICE_MASK_CPU).front(), stats, profiler, true);
    SceneParams params;
    params.bvh_layout = BVH_LAYOUT_EMBREE;
    scene = make_unique<Scene>(params, device.get());

    shader = scene->create_node<Shader>();
    shader->set_displacement_method(DISPLACE_TRUE);
    mesh = scene->create_node<Mesh>();
    array<Node *> shaders;
    shaders.push_back_slow(shader);
    mesh->set_used_shaders(shaders);
    mesh->resize_mesh(4, 2);
    const int triangles[6] = {0, 1, 2, 0, 2, 3};
    std::copy_n(triangles, 6, mesh->get_triangles().data());
    for (int i = 0; i < 2; i++) {
      mesh->get_shader()[i] = 0;
      mesh->get_smooth()[i] = true;
    }
    mesh->set_use_motion_blur(true);
    mesh->set_motion_steps(3);
    Attribute *attr_P = mesh->attributes.add(ATTR_STD_POSITION);
    attr_P->add_motion(mesh);
    set_corners([](const int step) { return make_float3(0.0f, 0.0f, 0.5f * step); },
                [](const int /*step*/) { return make_float3(1.0f, 0.0f, 0.0f); });

    Object *const object = scene->create_node<Object>();
    object->set_geometry(mesh);
    object->set_tfm(transform_identity());
    object->tag_update(scene.get());
  }

  /* One corner and the edge to the next one at each motion step, the other edge is along Y. */
  template<typename Corner, typename Edge> void set_corners(const Corner &corner, const Edge &edge)
  {
    Attribute *attr_P = mesh->attributes.find(ATTR_STD_POSITION);
    for (int step = 0; step < 3; step++) {
      packed_float3 *P = attr_P->data_for_write<packed_float3>(
          attr_P->time_step_to_attr_step(step, 3));
      for (int i = 0; i < 4; i++) {
        P[i] = corner(step) + float(i == 1 || i == 2) * edge(step) +
               make_float3(0.0f, float(i >= 2), 0.0f);
      }
    }
    mesh->tag_update(scene.get(), true);
  }

  void displace(const float height)
  {
    unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
    DisplacementNode *const node = graph->create_node<DisplacementNode>();
    node->set_height(height);
    node->set_midlevel(0.0f);
    node->set_scale(1.0f);
    graph->connect(node->output("Displacement"), graph->output()->input("Displacement"));
    shader->set_graph(std::move(graph));
    shader->tag_update(scene.get());
    Progress progress;
    scene->device_update(device.get(), progress);
    ASSERT_FALSE(progress.get_cancel() || progress.get_error()) << progress.get_error_message();
  }

  float3 corner(const int step) const
  {
    const Attribute *const attr_P = mesh->attributes.find(ATTR_STD_POSITION);
    return attr_P->data<packed_float3>(attr_P->time_step_to_attr_step(step, 3))[0];
  }
};

}  // namespace

/* An edit of the displacement starts again from the undisplaced positions of every motion step,
 * the host does not send them again. */
TEST(SceneMesh, displacement_edit_of_moving_mesh)
{
  DisplacedQuad quad;
  for (const float height : {0.25f, 0.5f, 0.125f}) {
    quad.displace(height);
    for (int step = 0; step < 3; step++) {
      EXPECT_FLOAT_EQ(quad.corner(step).z, 0.5f * step + height) << "motion step " << step;
    }
  }
}

/* A quad that turns over the shutter moves along its normal at the shutter center, or with motion
 * displacement along that of each motion step, also after an edit. */
TEST(SceneMesh, motion_displacement)
{
  for (const bool motion_displacement : {false, true}) {
    SCOPED_TRACE(motion_displacement);
    DisplacedQuad quad;
    quad.mesh->set_motion_displacement(motion_displacement);
    const float3 edges[3] = {make_float3(0.6f, 0.0f, -0.8f),
                             make_float3(1.0f, 0.0f, 0.0f),
                             make_float3(0.0f, 0.0f, 1.0f)};
    quad.set_corners([](const int /*step*/) { return zero_float3(); },
                     [&](const int step) { return edges[step]; });
    for (const float height : {0.25f, 0.5f}) {
      quad.displace(height);
      for (int step = 0; step < 3; step++) {
        const float3 edge = edges[motion_displacement ? step : 1];
        const float3 expected = height * cross(edge, make_float3(0.0f, 1.0f, 0.0f));
        /* The normals are stored with 16 bits per component. */
        EXPECT_NEAR(len(quad.corner(step) - expected), 0.0f, 1e-4f) << "motion step " << step;
      }
    }
  }
}

/* A host that fills the same mesh again for every update must not keep the creases of the previous
 * topology. */
TEST(SceneMesh, clear_removes_creases)
{
  Mesh mesh;
  mesh.add_edge_crease(0, 1, 1.0f);
  mesh.add_vertex_crease(5, 1.0f);

  mesh.clear(true);

  EXPECT_EQ(mesh.get_subd_creases_edge().size(), 0);
  EXPECT_EQ(mesh.get_subd_creases_weight().size(), 0);
  EXPECT_EQ(mesh.get_subd_vert_creases().size(), 0);
  EXPECT_EQ(mesh.get_subd_vert_creases_weight().size(), 0);

  /* The corner moved to another vertex. */
  mesh.add_vertex_crease(7, 0.5f);
  ASSERT_EQ(mesh.get_subd_vert_creases().size(), 1);
  EXPECT_EQ(mesh.get_subd_vert_creases()[0], 7);
  ASSERT_EQ(mesh.get_subd_vert_creases_weight().size(), 1);
  EXPECT_EQ(mesh.get_subd_vert_creases_weight()[0], 0.5f);
}

/* An edit from 0 to -0 is a change, as in the hashes of the values, but padding is not. */
TEST(SceneMesh, socket_signed_zero)
{
  Mesh mesh;
  mesh.set_subd_dicing_rate(0.0f);
  mesh.clear_modified();
  mesh.set_subd_dicing_rate(0.0f);
  EXPECT_FALSE(mesh.subd_dicing_rate_is_modified());
  mesh.set_subd_dicing_rate(-0.0f);
  EXPECT_TRUE(mesh.subd_dicing_rate_is_modified());

  Transform tfm = transform_identity();
  mesh.set_subd_objecttoworld(tfm);
  mesh.clear_modified();
  mesh.set_subd_objecttoworld(tfm);
  EXPECT_FALSE(mesh.subd_objecttoworld_is_modified());
  /* From an integer, fast math drops the assignment of a constant that compares equal. */
  tfm.x.w = __uint_as_float(0x80000000u);
  mesh.set_subd_objecttoworld(tfm);
  EXPECT_TRUE(mesh.subd_objecttoworld_is_modified());
}

/* A square of 1 x 1 units with n x n faces, in waves. */
static void make_grid(Mesh &mesh, const Mesh::SubdivisionType type, const int n)
{
  mesh.set_subdivision_type(type);
  mesh.resize_mesh((n + 1) * (n + 1), 0);
  mesh.resize_subd_faces(n * n, n * n * 4);
  packed_float3 *P = mesh.subd_attributes.add(ATTR_STD_POSITION)->data_for_write<packed_float3>();
  for (int i = 0; i < (n + 1) * (n + 1); i++) {
    const float x = (i % (n + 1)) / float(n);
    const float y = (i / (n + 1)) / float(n);
    P[i] = make_float3(x, y, 0.1f * sinf(7.0f * x + 3.0f * y));
  }
  for (int f = 0; f < n * n; f++) {
    const int v = f / n * (n + 1) + f % n;
    const int corners[4] = {v, v + 1, v + n + 2, v + n + 1};
    std::copy_n(corners, 4, &mesh.get_subd_face_corners()[f * 4]);
    mesh.get_subd_start_corner()[f] = f * 4;
    mesh.get_subd_num_corners()[f] = 4;
    mesh.get_subd_shader()[f] = 0;
    mesh.get_subd_smooth()[f] = true;
    mesh.get_subd_ptex_offset()[f] = f;
  }
}

static void expect_same_tessellation(Mesh &a, Mesh &b)
{
  ASSERT_EQ(a.num_verts(), b.num_verts());
  ASSERT_EQ(a.num_triangles(), b.num_triangles());
  EXPECT_EQ(memcmp(a.get_triangles().data(),
                   b.get_triangles().data(),
                   a.num_triangles() * 3 * sizeof(int)),
            0);
  EXPECT_EQ(memcmp(a.get_position(), b.get_position(), a.num_verts() * sizeof(packed_float3)), 0);
}

/* Few faces are split in one thread, many in several. */
static const int grid_sizes[] = {2, 150};

/* Above the limit the dicing gets coarser, below it nothing changes. */
TEST(SceneMesh, tessellate_triangle_limit)
{
  for (const Mesh::SubdivisionType type :
       {Mesh::SUBDIVISION_LINEAR, Mesh::SUBDIVISION_CATMULL_CLARK})
  {
    for (const int n : grid_sizes) {
      Mesh unlimited;
      make_grid(unlimited, type, n);
      SubdParams params(&unlimited);
      params.dicing_rate = 0.1f / n;
      unlimited.tessellate(params);
      const int64_t num_triangles = unlimited.num_triangles();
      EXPECT_GT(num_triangles, n * n * 150);

      Mesh below;
      make_grid(below, type, n);
      SubdParams params_below(&below);
      params_below.dicing_rate = 0.1f / n;
      params_below.max_triangles = num_triangles;
      below.tessellate(params_below);
      expect_same_tessellation(unlimited, below);

      Mesh above;
      make_grid(above, type, n);
      SubdParams params_above(&above);
      params_above.dicing_rate = 0.1f / n;
      params_above.max_triangles = num_triangles / 5;
      above.tessellate(params_above);
      EXPECT_LE(above.num_triangles(), num_triangles / 5);
      EXPECT_GT(above.num_triangles(), num_triangles / 20);

      /* The cage is above the limit already: as coarse as possible, not empty. */
      Mesh cage;
      make_grid(cage, type, n);
      SubdParams params_cage(&cage);
      params_cage.dicing_rate = 0.1f / n;
      params_cage.max_triangles = 1;
      cage.tessellate(params_cage);
      EXPECT_EQ(cage.num_triangles(), n * n * 8);
    }
  }
}

/* Every edge of the cage gets 2 ^ level segments, also of n-gons, whatever its length. */
TEST(SceneMesh, tessellate_uniform)
{
  for (const Mesh::SubdivisionType type :
       {Mesh::SUBDIVISION_LINEAR, Mesh::SUBDIVISION_CATMULL_CLARK})
  {
    for (const int level : {1, 2, 3, 6}) {
      Mesh mesh;
      make_grid(mesh, type, 3);
      SubdParams params(&mesh);
      params.uniform = true;
      params.max_level = level;
      params.dicing_rate = 1000.0f;
      mesh.tessellate(params);
      EXPECT_EQ(mesh.num_triangles(), 9 * 2 << (2 * level));
      EXPECT_EQ(mesh.num_verts(), ((3 << level) + 1) * ((3 << level) + 1));

      /* Whole levels less to fit in the limit. */
      if (level > 1) {
        Mesh limited;
        make_grid(limited, type, 3);
        SubdParams params_limited(&limited);
        params_limited.uniform = true;
        params_limited.max_level = level;
        params_limited.max_triangles = mesh.num_triangles() - 1;
        limited.tessellate(params_limited);
        EXPECT_EQ(limited.num_triangles() * 4, mesh.num_triangles());
      }

      /* A triangle and a pentagon with a shared edge. */
      Mesh ngons;
      ngons.set_subdivision_type(type);
      ngons.resize_mesh(6, 0);
      ngons.resize_subd_faces(2, 8);
      packed_float3 *P =
          ngons.subd_attributes.add(ATTR_STD_POSITION)->data_for_write<packed_float3>();
      const float2 points[6] = {make_float2(0.0f, 0.0f),
                                make_float2(1.0f, 0.0f),
                                make_float2(0.0f, 9.0f),
                                make_float2(2.0f, 1.0f),
                                make_float2(3.0f, 4.0f),
                                make_float2(1.0f, 8.0f)};
      for (int i = 0; i < 6; i++) {
        P[i] = make_float3(points[i].x, points[i].y, 0.0f);
      }
      const int corners[8] = {0, 1, 2, 1, 3, 4, 5, 2};
      std::copy_n(corners, 8, ngons.get_subd_face_corners().data());
      for (int f = 0; f < 2; f++) {
        ngons.get_subd_start_corner()[f] = f * 3;
        ngons.get_subd_num_corners()[f] = f ? 5 : 3;
        ngons.get_subd_shader()[f] = 0;
        ngons.get_subd_smooth()[f] = true;
        ngons.get_subd_ptex_offset()[f] = f * 3;
      }
      SubdParams params_ngons(&ngons);
      params_ngons.uniform = true;
      params_ngons.max_level = level;
      ngons.tessellate(params_ngons);
      EXPECT_EQ(ngons.num_triangles(), 8 * 2 << (2 * (level - 1)));
    }
  }
}

/* Cancelled at any point, the mesh is complete again after the next tessellation. */
TEST(SceneMesh, tessellate_cancel)
{
  for (const int n : grid_sizes) {
    Mesh expected;
    make_grid(expected, Mesh::SUBDIVISION_CATMULL_CLARK, n);
    SubdParams params(&expected);
    params.dicing_rate = 0.1f / n;
    std::atomic<int> num_checks = 0;
    Progress count;
    count.set_cancel_callback([&] { num_checks++; });
    params.progress = &count;
    expected.tessellate(params);
    EXPECT_GT(num_checks, 10);

    Mesh mesh;
    make_grid(mesh, Mesh::SUBDIVISION_CATMULL_CLARK, n);
    params.mesh = &mesh;
    for (const float at : {0.0f, 0.3f, 0.6f, 0.9f}) {
      const int cancel_at = int(at * num_checks);
      std::atomic<int> checks = 0;
      Progress progress;
      progress.set_cancel_callback([&] {
        if (checks++ == cancel_at) {
          progress.set_cancel("test");
        }
      });
      params.progress = &progress;
      EXPECT_THROW(mesh.tessellate(params), SubdCancelled);
    }
    params.progress = nullptr;
    mesh.tessellate(params);
    expect_same_tessellation(expected, mesh);
  }
}

/* A cage that lost its motion must not keep the motion steps of the previous tessellation. */
TEST(SceneMesh, tessellate_removes_stale_motion)
{
  for (const Mesh::SubdivisionType type :
       {Mesh::SUBDIVISION_LINEAR, Mesh::SUBDIVISION_CATMULL_CLARK})
  {
    Mesh mesh;
    mesh.set_subdivision_type(type);
    mesh.resize_mesh(4, 0);
    mesh.resize_subd_faces(1, 4);
    mesh.get_subd_start_corner()[0] = 0;
    mesh.get_subd_num_corners()[0] = 4;
    mesh.get_subd_shader()[0] = 0;
    mesh.get_subd_smooth()[0] = true;
    mesh.get_subd_ptex_offset()[0] = 0;
    for (int i = 0; i < 4; i++) {
      mesh.get_subd_face_corners()[i] = i;
    }

    const packed_float3 corners[4] = {make_float3(0.0f, 0.0f, 0.0f),
                                      make_float3(1.0f, 0.0f, 0.0f),
                                      make_float3(1.0f, 1.0f, 0.0f),
                                      make_float3(0.0f, 1.0f, 0.0f)};
    Attribute *subd_P = mesh.subd_attributes.add(ATTR_STD_POSITION);
    subd_P->resize(4);
    mesh.set_motion_steps(3);
    subd_P->add_motion(&mesh);
    for (int step = 0; step < 3; step++) {
      std::copy_n(corners, 4, subd_P->data_for_write<packed_float3>(step));
    }

    SubdParams params(&mesh);
    params.dicing_rate = 0.1f;
    mesh.tessellate(params);
    EXPECT_EQ(mesh.attributes.find(ATTR_STD_POSITION)->num_motion_steps(), 3);

    mesh.set_motion_steps(0);
    subd_P->remove_motion();
    mesh.clear_tessellation();
    /* Already now: the object flags are written before the tessellation. */
    EXPECT_FALSE(mesh.attributes.find(ATTR_STD_POSITION)->has_motion());
    mesh.tessellate(params);
    EXPECT_GT(mesh.num_verts(), 4);
    EXPECT_FALSE(mesh.attributes.find(ATTR_STD_POSITION)->has_motion());
    EXPECT_FALSE(mesh.attributes.find(ATTR_STD_VERTEX_NORMAL)->has_motion());
  }
}

CCL_NAMESPACE_END
