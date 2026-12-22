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

CCL_NAMESPACE_END
