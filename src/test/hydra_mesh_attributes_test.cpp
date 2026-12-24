/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "hydra/mesh_attributes.h"

#include <set>

CCL_NAMESPACE_BEGIN

namespace {

/* Polygons with their own storage. */
struct TestMesh {
  std::vector<packed_float3> positions;
  std::vector<int> face_counts;
  std::vector<int> face_verts;

  void add_face(const std::vector<int> &verts)
  {
    face_counts.push_back(int(verts.size()));
    face_verts.insert(face_verts.end(), verts.begin(), verts.end());
  }

  PolygonMesh get(const bool flip = false) const
  {
    return {positions.data(),
            int(positions.size()),
            face_counts.data(),
            face_counts.size(),
            face_verts.data(),
            flip};
  }
};

/* Counter-clockwise from outside, every face with its own 4 vertices. */
TestMesh split_cube()
{
  const int quads[6][4] = {
      {0, 3, 2, 1}, {4, 5, 6, 7}, {0, 1, 5, 4}, {2, 3, 7, 6}, {1, 2, 6, 5}, {0, 4, 7, 3}};
  const float3 corners[8] = {make_float3(-1.0f, -1.0f, -1.0f),
                             make_float3(1.0f, -1.0f, -1.0f),
                             make_float3(1.0f, 1.0f, -1.0f),
                             make_float3(-1.0f, 1.0f, -1.0f),
                             make_float3(-1.0f, -1.0f, 1.0f),
                             make_float3(1.0f, -1.0f, 1.0f),
                             make_float3(1.0f, 1.0f, 1.0f),
                             make_float3(-1.0f, 1.0f, 1.0f)};
  TestMesh mesh;
  for (const auto &quad : quads) {
    const int first = int(mesh.positions.size());
    for (const int corner : quad) {
      mesh.positions.push_back(corners[corner]);
    }
    mesh.add_face({first, first + 1, first + 2, first + 3});
  }
  return mesh;
}

/* A flat grid of 3x3 quads with shared vertices, and a quad apart from it. */
TestMesh grid_and_quad()
{
  TestMesh mesh;
  for (int y = 0; y < 4; y++) {
    for (int x = 0; x < 4; x++) {
      mesh.positions.push_back(make_float3(float(x), float(y), 0.0f));
    }
  }
  for (int y = 0; y < 3; y++) {
    for (int x = 0; x < 3; x++) {
      const int v = y * 4 + x;
      mesh.add_face({v, v + 1, v + 5, v + 4});
    }
  }
  mesh.positions.push_back(make_float3(10.0f, 0.0f, 0.0f));
  mesh.positions.push_back(make_float3(11.0f, 0.0f, 0.0f));
  mesh.positions.push_back(make_float3(11.0f, 1.0f, 0.0f));
  mesh.positions.push_back(make_float3(10.0f, 1.0f, 0.0f));
  mesh.add_face({16, 17, 18, 19});
  return mesh;
}

/* The scan of Blender's attr_create_pointiness, which is quadratic for flat grids. */
std::vector<int> blender_weld(const std::vector<packed_float3> &positions)
{
  const int num_verts = int(positions.size());
  const auto P = [&](const int v) -> float3 { return positions[v]; };
  const auto sum = [&](const int v) { return P(v).x + P(v).y + P(v).z; };

  std::vector<int> sorted(num_verts);
  std::iota(sorted.begin(), sorted.end(), 0);
  std::sort(sorted.begin(), sorted.end(), [&](const int a, const int b) {
    if (P(a).x == P(b).x && P(a).y == P(b).y && P(a).z == P(b).z) {
      return a > b;
    }
    return sum(a) < sum(b);
  });

  std::vector<int> orig(num_verts);
  for (int s = 0; s < num_verts; s++) {
    const int v = sorted[s];
    orig[v] = v;
    for (int other = s + 1; other < num_verts; other++) {
      if (sum(sorted[other]) - sum(v) > 3 * FLT_EPSILON) {
        break;
      }
      if (len_squared(P(sorted[other]) - P(v)) < FLT_EPSILON) {
        orig[v] = sorted[other];
        break;
      }
    }
  }
  for (int v = 0; v < num_verts; v++) {
    while (orig[v] != orig[orig[v]]) {
      orig[v] = orig[orig[v]];
    }
  }
  return orig;
}

/* Triangles that share the edge from vertex 0 to 1, one per angle in degrees that they turn around
 * it. All are wound the same way. The first normal is +Z at 0 degrees. */
void set_hinge(Mesh &mesh, const std::vector<float> &degrees, const int step = 0)
{
  if (step == 0) {
    mesh.resize_mesh(2 + int(degrees.size()), int(degrees.size()));
  }
  packed_float3 *P = mesh.attributes.find(ATTR_STD_POSITION)->data_for_write<packed_float3>(step);
  P[0] = make_float3(0.0f, 0.0f, 0.0f);
  P[1] = make_float3(0.0f, 1.0f, 0.0f);
  for (int i = 0; i < int(degrees.size()); i++) {
    const float angle = degrees[i] * (M_PI_F / 180.0f);
    P[2 + i] = make_float3(cosf(angle), 0.0f, -sinf(angle));
    mesh.get_triangles()[i * 3] = 1;
    mesh.get_triangles()[i * 3 + 1] = 0;
    mesh.get_triangles()[i * 3 + 2] = 2 + i;
  }
}

/* Two triangles that open from 0 to 90 degrees in the shutter. The center is step 0. */
void set_moving_hinge(Mesh &mesh)
{
  set_hinge(mesh, {0.0f, 45.0f});
  mesh.set_use_motion_blur(true);
  mesh.set_motion_steps(3);
  mesh.attributes.find(ATTR_STD_POSITION)->add_motion(&mesh);
  set_hinge(mesh, {0.0f, 0.0f}, 1);
  set_hinge(mesh, {0.0f, 90.0f}, 2);
}

float3 hinge_normal(const float degrees)
{
  const float angle = degrees * (M_PI_F / 180.0f);
  return make_float3(sinf(angle), 0.0f, cosf(angle));
}

/* Authored normals per step, null for the steps after them. */
struct StepNormals {
  std::vector<std::vector<packed_float3>> steps;

  const packed_float3 *operator()(const int step) const
  {
    return step < int(steps.size()) ? steps[step].data() : nullptr;
  }
};

/* The stored normals, empty without the attribute. */
std::vector<float3> stored_normals(const Mesh &mesh,
                                   const AttributeStandard std,
                                   const size_t size,
                                   const int step)
{
  std::vector<float3> normals;
  const Attribute *attr = mesh.attributes.find(std);
  if (attr && step < attr->num_motion_steps()) {
    const packed_normal *N = attr->data<packed_normal>(step);
    for (size_t i = 0; i < size; i++) {
      normals.push_back(N[i].decode());
    }
  }
  return normals;
}

std::vector<float3> corner_normals(const Mesh &mesh, const int step = 0)
{
  return stored_normals(mesh, ATTR_STD_CORNER_NORMAL, mesh.get_triangles().size(), step);
}

std::vector<float3> vertex_normals(const Mesh &mesh, const int step = 0)
{
  return stored_normals(mesh, ATTR_STD_VERTEX_NORMAL, mesh.num_verts(), step);
}

void expect_normal(const float3 normal, const float3 expected)
{
  EXPECT_NEAR(normal.x, expected.x, 1e-4f);
  EXPECT_NEAR(normal.y, expected.y, 1e-4f);
  EXPECT_NEAR(normal.z, expected.z, 1e-4f);
}

}  // namespace

/* The split vertices of a corner are welded, so all read the same. */
TEST(HydraMeshAttributes, pointiness_cube)
{
  const TestMesh cube = split_cube();
  /* Normal (1, 1, 1) / sqrt(3), mean edge direction -(1, 1, 1) / 3. */
  const float convex = acosf(-1.0f / sqrtf(3.0f)) * M_1_PI_F;

  const std::vector<float> pointiness = compute_pointiness(cube.get());
  ASSERT_EQ(pointiness.size(), 24);
  for (const float value : pointiness) {
    EXPECT_NEAR(value, convex, 1e-4f);
  }

  /* The other winding turns the normals around, which makes the corners concave. */
  for (const float value : compute_pointiness(cube.get(true))) {
    EXPECT_NEAR(value, 1.0f - convex, 1e-4f);
  }
}

TEST(HydraMeshAttributes, pointiness_flat)
{
  const TestMesh mesh = grid_and_quad();
  const std::vector<float> pointiness = compute_pointiness(mesh.get());
  ASSERT_EQ(pointiness.size(), 20);
  for (const float value : pointiness) {
    EXPECT_NEAR(value, 0.5f, 1e-4f);
  }
}

TEST(HydraMeshAttributes, empty_mesh)
{
  const TestMesh mesh;
  EXPECT_TRUE(compute_pointiness(mesh.get()).empty());
  EXPECT_TRUE(compute_random_per_island(mesh.get()).empty());
}

TEST(HydraMeshAttributes, random_per_island)
{
  /* Faces that share vertices are one island. */
  const TestMesh mesh = grid_and_quad();
  const std::vector<float> random = compute_random_per_island(mesh.get());
  ASSERT_EQ(random.size(), 10);
  for (int face = 1; face < 9; face++) {
    EXPECT_EQ(random[face], random[0]);
  }
  EXPECT_NE(random[9], random[0]);
  for (const float value : random) {
    EXPECT_GE(value, 0.0f);
    EXPECT_LE(value, 1.0f);
  }

  /* Vertices at the same position do not connect faces. */
  const std::vector<float> split = compute_random_per_island(split_cube().get());
  EXPECT_EQ(std::set<float>(split.begin(), split.end()).size(), 6);
}

/* The weld uses a grid of the positions, with the same result as Blender's scan. */
TEST(HydraMeshAttributes, weld_matches_blender)
{
  /* The sums of the coordinates are equal along the diagonals of a flat grid. */
  std::vector<packed_float3> positions;
  for (int y = 0; y < 60; y++) {
    for (int x = 0; x < 60; x++) {
      positions.push_back(make_float3(x * 0.01f, y * 0.01f, 0.0f));
    }
  }
  const size_t num_flat = positions.size();
  for (size_t i = 0; i < num_flat; i += 7) {
    const float3 co = positions[i];
    /* A double, then two with the same sum below the weld distance. */
    positions.push_back(co);
    positions.push_back(co + make_float3(1e-7f, -1e-7f, 0.0f));
    positions.push_back(co + make_float3(2e-4f, -2e-4f, 0.0f));
    /* Above the weld distance, but not from the previous one. Then near, with a larger sum. */
    positions.push_back(co + make_float3(3e-4f, -3e-4f, 0.0f));
    positions.push_back(co + make_float3(0.0f, 0.0f, 1e-5f));
  }

  const PolygonMesh mesh = {positions.data(), int(positions.size()), nullptr, 0, nullptr, false};
  const std::vector<int> orig = polygon_mesh_weld(mesh);
  EXPECT_EQ(orig, blender_weld(positions));

  /* The first vertex welds with its double and along the chain, not with the larger sum. */
  EXPECT_EQ(orig[0], orig[num_flat]);
  EXPECT_EQ(orig[0], orig[num_flat + 3]);
  EXPECT_NE(orig[0], orig[num_flat + 4]);
}

/* Faces that turn less than the cusp angle stay smooth: Cycles computes those normals. */
TEST(HydraMeshAttributes, cusped_normals_smooth)
{
  Mesh mesh;
  set_hinge(mesh, {0.0f, 50.0f});
  std::vector<int> start, corners;
  EXPECT_FALSE(add_cusped_normals(&mesh, 60.0f, start, corners));
  EXPECT_TRUE(corner_normals(mesh).empty());
  EXPECT_TRUE(vertex_normals(mesh).empty());
}

/* Every corner averages the faces that turn less than the cusp angle from its own, weighted by
 * their angle at the vertex. */
TEST(HydraMeshAttributes, cusped_normals)
{
  Mesh mesh;
  set_hinge(mesh, {0.0f, 40.0f, 110.0f});
  /* The second triangle has its right angle at vertex 1 instead of 0. */
  mesh.attributes.find(ATTR_STD_POSITION)->data_for_write<packed_float3>()[3].y = 1.0f;

  std::vector<int> start, corners;
  EXPECT_TRUE(add_cusped_normals(&mesh, 60.0f, start, corners));
  EXPECT_TRUE(vertex_normals(mesh).empty());
  const std::vector<float3> N = corner_normals(mesh);
  ASSERT_EQ(N.size(), 9);

  const float3 a = hinge_normal(0.0f);
  const float3 b = hinge_normal(40.0f);
  const float3 c = hinge_normal(110.0f);
  /* The corners of each triangle: vertex 1, vertex 0, its own vertex. */
  expect_normal(N[0], normalize(a + 2.0f * b));
  expect_normal(N[1], normalize(2.0f * a + b));
  expect_normal(N[2], a);
  expect_normal(N[3], normalize(a + 2.0f * b));
  expect_normal(N[4], normalize(2.0f * a + b));
  expect_normal(N[5], b);
  for (int corner = 6; corner < 9; corner++) {
    expect_normal(N[corner], c);
  }
}

TEST(HydraMeshAttributes, faceted)
{
  /* Two flat faces, with normals and without. */
  std::vector<int> start, corners;
  Mesh hinge;
  set_hinge(hinge, {0.0f, 90.0f});
  EXPECT_FALSE(has_flat_normals(hinge));
  EXPECT_TRUE(has_large_facets(hinge));
  EXPECT_TRUE(add_cusped_normals(&hinge, 60.0f, start, corners));
  EXPECT_TRUE(has_flat_normals(hinge));

  /* A single plane. */
  Mesh plane;
  set_hinge(plane, {0.0f, 0.0f});
  plane.add_vertex_normals();
  EXPECT_FALSE(is_faceted(plane));

  /* A curved surface: every triangle has a direction of its own. */
  std::vector<float> angles;
  for (int i = 0; i < 300; i++) {
    angles.push_back(i * 1.0f);
  }
  Mesh curved;
  set_hinge(curved, angles);
  EXPECT_FALSE(is_faceted(curved));

  /* The same with many triangles in few directions beside it: a cut gem with bevels. */
  angles.resize(100);
  for (int i = 0; i < 150; i++) {
    angles.push_back(120.0f + 60.0f * (i % 3));
  }
  Mesh gem;
  set_hinge(gem, angles);
  EXPECT_FALSE(has_flat_normals(gem));
  EXPECT_TRUE(is_faceted(gem));
}

/* A triangle without area has no normal: it neither cusps nor changes the others. */
TEST(HydraMeshAttributes, cusped_normals_degenerate)
{
  for (const float degrees : {50.0f, 90.0f}) {
    Mesh mesh;
    set_hinge(mesh, {0.0f, degrees, 0.0f});
    mesh.get_triangles()[8] = 0;

    std::vector<int> start, corners;
    EXPECT_EQ(add_cusped_normals(&mesh, 60.0f, start, corners), degrees > 60.0f);
    const std::vector<float3> N = corner_normals(mesh);
    if (degrees > 60.0f) {
      ASSERT_EQ(N.size(), 9);
      for (int corner = 0; corner < 3; corner++) {
        expect_normal(N[corner], hinge_normal(0.0f));
        expect_normal(N[3 + corner], hinge_normal(degrees));
        EXPECT_NEAR(len(N[6 + corner]), 1.0f, 1e-4f);
      }
    }
  }
}

/* The corners of each vertex are kept while only the points move. */
TEST(HydraMeshAttributes, cusped_normals_moved_points)
{
  Mesh mesh;
  set_hinge(mesh, {0.0f, 50.0f});
  std::vector<int> start, corners;
  EXPECT_FALSE(add_cusped_normals(&mesh, 60.0f, start, corners));
  EXPECT_EQ(start, std::vector<int>({0, 2, 4, 5, 6}));
  EXPECT_EQ(corners, std::vector<int>({1, 4, 0, 3, 2, 5}));

  set_hinge(mesh, {0.0f, 90.0f});
  EXPECT_TRUE(add_cusped_normals(&mesh, 60.0f, start, corners));
  const std::vector<float3> N = corner_normals(mesh);
  ASSERT_EQ(N.size(), 6);
  for (int corner = 0; corner < 3; corner++) {
    expect_normal(N[corner], hinge_normal(0.0f));
    expect_normal(N[3 + corner], hinge_normal(90.0f));
  }
}

/* A normal that points against the winding would shade black. */
TEST(HydraMeshAttributes, normals_towards_winding)
{
  Mesh mesh;
  set_hinge(mesh, {0.0f, 20.0f});
  /* Vertex 3 points against its triangle. */
  const float3 tilted = normalize(make_float3(0.1f, 0.2f, 1.0f));
  add_normals_towards_winding(&mesh, StepNormals{{{tilted, tilted, tilted, -tilted}}});

  EXPECT_TRUE(corner_normals(mesh).empty());
  const std::vector<float3> N = vertex_normals(mesh);
  ASSERT_EQ(N.size(), 4);
  for (const float3 normal : N) {
    expect_normal(normal, tilted);
  }
}

/* Mesh::add_vertex_normals() drops corner normals that miss the motion steps. Here only the last
 * step turns more than the cusp angle. */
TEST(HydraMeshAttributes, cusped_normals_motion)
{
  Mesh mesh;
  set_moving_hinge(mesh);
  std::vector<int> start, corners;
  EXPECT_TRUE(add_cusped_normals(&mesh, 60.0f, start, corners));
  mesh.add_vertex_normals();

  const float degrees[3] = {45.0f, 0.0f, 90.0f};
  for (int step = 0; step < 3; step++) {
    const std::vector<float3> N = corner_normals(mesh, step);
    ASSERT_EQ(N.size(), 6);
    const float3 a = hinge_normal(0.0f);
    const float3 b = hinge_normal(degrees[step]);
    /* The corners at vertex 0, where both triangles have a right angle. */
    expect_normal(N[1], step == 2 ? a : normalize(a + b));
    expect_normal(N[4], step == 2 ? b : normalize(a + b));
  }
}

/* A triangle without area in a step is seen between the steps. It has its normal of the nearest
 * step there, not one of nothing. */
TEST(HydraMeshAttributes, cusped_normals_motion_degenerate)
{
  Mesh mesh;
  set_moving_hinge(mesh);
  /* The second triangle starts closed. At the center it is 80 degrees open, to cusp there. */
  set_hinge(mesh, {0.0f, 80.0f});
  mesh.attributes.find(ATTR_STD_POSITION)->data_for_write<packed_float3>(1)[3] = make_float3(
      0.0f, 0.5f, 0.0f);
  std::vector<int> start, corners;
  EXPECT_TRUE(add_cusped_normals(&mesh, 60.0f, start, corners));

  const std::vector<float3> N = corner_normals(mesh, 1);
  ASSERT_EQ(N.size(), 6);
  for (int corner = 0; corner < 3; corner++) {
    expect_normal(N[corner], hinge_normal(0.0f));
    expect_normal(N[3 + corner], hinge_normal(80.0f));
  }
}

/* Authored normals stay in every step, also when they are animated. */
TEST(HydraMeshAttributes, authored_normals_motion)
{
  const float3 a = normalize(make_float3(0.1f, 0.2f, 1.0f));
  const float3 b = normalize(make_float3(0.3f, 0.2f, 1.0f));
  const float3 c = normalize(make_float3(0.1f, 0.5f, 1.0f));
  const float3 animated[3] = {a, b, c};
  for (const bool animate : {false, true}) {
    StepNormals verts{{{-a, -a, -a, -a}}};
    StepNormals per_corner{{{-a, -a, -a, a, a, a}}};
    if (animate) {
      verts.steps.push_back({-b, -b, -b, -b});
      verts.steps.push_back({-c, -c, -c, -c});
      per_corner.steps.push_back({-b, -b, -b, a, a, a});
      per_corner.steps.push_back({-c, -c, -c, a, a, a});
    }

    Mesh mesh;
    set_moving_hinge(mesh);
    add_normals_towards_winding(&mesh, verts);
    mesh.add_vertex_normals();
    Mesh corner_mesh;
    set_moving_hinge(corner_mesh);
    add_corner_normals_towards_winding(&corner_mesh, per_corner);
    corner_mesh.add_vertex_normals();

    for (int step = 0; step < 3; step++) {
      const float3 expected = animate ? animated[step] : a;
      const std::vector<float3> vert_N = vertex_normals(mesh, step);
      ASSERT_EQ(vert_N.size(), 4);
      for (const float3 normal : vert_N) {
        expect_normal(normal, expected);
      }
      const std::vector<float3> corner_N = corner_normals(corner_mesh, step);
      ASSERT_EQ(corner_N.size(), 6);
      for (int corner = 0; corner < 3; corner++) {
        expect_normal(corner_N[corner], expected);
        expect_normal(corner_N[3 + corner], a);
      }
    }
  }
}

/* No single normal fits a vertex that triangles of both windings share. */
TEST(HydraMeshAttributes, normals_towards_both_windings)
{
  Mesh mesh;
  set_hinge(mesh, {0.0f, 180.0f});
  const packed_float3 up = make_float3(0.0f, 0.0f, 1.0f);
  add_normals_towards_winding(&mesh, StepNormals{{{up, up, up, up}}});

  EXPECT_TRUE(vertex_normals(mesh).empty());
  const std::vector<float3> N = corner_normals(mesh);
  ASSERT_EQ(N.size(), 6);
  for (int corner = 0; corner < 3; corner++) {
    expect_normal(N[corner], make_float3(0.0f, 0.0f, 1.0f));
    expect_normal(N[3 + corner], make_float3(0.0f, 0.0f, -1.0f));
  }
}

CCL_NAMESPACE_END
