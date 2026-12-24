/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "hydra/triangulate.h"

#include <limits>
#include <random>

CCL_NAMESPACE_BEGIN

namespace {

using Points = std::vector<packed_float3>;

std::vector<int> triangulate(const Points &points, const std::vector<int> &verts)
{
  return triangulate_polygon(points.data(), verts.data(), int(verts.size()));
}

std::vector<int> triangulate(const Points &points)
{
  std::vector<int> verts(points.size());
  std::iota(verts.begin(), verts.end(), 0);
  return triangulate(points, verts);
}

/* The triangles as given, or the fan. */
std::vector<int> with_fan(std::vector<int> corners, const int count)
{
  for (int i = 2; corners.empty() && i < count; ++i) {
    corners.reserve(size_t(count) * 3);
    for (int j = 2; j < count; ++j) {
      corners.insert(corners.end(), {0, j - 1, j});
    }
  }
  return corners;
}

/* How many triangles cover a point of the XY plane, minus those that are turned over. */
int coverage(const Points &points,
             const std::vector<int> &verts,
             const std::vector<int> &corners,
             const float x,
             const float y,
             int &flipped)
{
  int result = 0;
  for (size_t i = 0; i < corners.size(); i += 3) {
    int inside = 0;
    for (int j = 0; j < 3; ++j) {
      const packed_float3 &a = points[verts[corners[i + j]]];
      const packed_float3 &b = points[verts[corners[i + (j + 1) % 3]]];
      inside += ((b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x)) > 0.0f ? 1 : -1;
    }
    result += (inside == 3);
    flipped += (inside == -3);
  }
  return result;
}

/* Even-odd rule on the outline. The two sides of a bridge cancel. */
bool is_inside(const Points &points, const std::vector<int> &verts, const float x, const float y)
{
  bool inside = false;
  for (size_t i = 0, j = verts.size() - 1; i < verts.size(); j = i++) {
    const packed_float3 &a = points[verts[i]];
    const packed_float3 &b = points[verts[j]];
    if ((a.y > y) != (b.y > y) && x < (b.x - a.x) * (y - a.y) / (b.y - a.y) + a.x) {
      inside = !inside;
    }
  }
  return inside;
}

/* The triangles cover the polygon once and nothing else. */
void expect_exact(const Points &points, const std::vector<int> &verts, const char *name)
{
  const int count = int(verts.size());
  const std::vector<int> corners = with_fan(triangulate(points, verts), count);
  ASSERT_EQ(corners.size(), size_t(count - 2) * 3) << name;
  packed_float3 low = points[0], high = points[0];
  for (const packed_float3 &p : points) {
    low = packed_float3(min(float3(low), float3(p)));
    high = packed_float3(max(float3(high), float3(p)));
  }
  std::mt19937 random(1);
  std::uniform_real_distribution<float> ux(low.x, high.x), uy(low.y, high.y);
  int wrong = 0, flipped = 0;
  for (int i = 0; i < 2000; ++i) {
    const float x = ux(random), y = uy(random);
    wrong += coverage(points, verts, corners, x, y, flipped) !=
             int(is_inside(points, verts, x, y));
  }
  EXPECT_EQ(wrong, 0) << name;
  EXPECT_EQ(flipped, 0) << name;
}

std::vector<int> all_verts(const Points &points)
{
  std::vector<int> verts(points.size());
  std::iota(verts.begin(), verts.end(), 0);
  return verts;
}

packed_float3 point(const float x, const float y, const float z = 0.0f)
{
  return packed_float3(make_float3(x, y, z));
}

/* A square with square holes, each joined to the outline by a bridge from the first corner of the
 * hole, like Houdini's Hole SOP writes them. */
Points square_with_holes(const int holes, std::vector<int> &verts)
{
  Points points = {point(0, 0), point(10, 0), point(10, 10), point(0, 10)};
  verts = {0, 1, 2, 3};
  int from = 2;
  for (int i = holes - 1; i >= 0; --i) {
    /* On a diagonal, bridged one to the next. */
    const float a = 1.0f + 8.0f * i / holes, b = a + 4.0f / holes;
    const int first = int(points.size());
    points.insert(points.end(), {point(a, a), point(a, b), point(b, b), point(b, a)});
    const std::vector<int> loop = {first + 2, first + 3, first, first + 1, first + 2, from};
    const auto at = std::find(verts.begin(), verts.end(), from) + 1;
    verts.insert(at, loop.begin(), loop.end());
    from = first;
  }
  return points;
}

}  // namespace

TEST(HydraTriangulate, convex_polygons_keep_the_fan)
{
  EXPECT_TRUE(triangulate({point(0, 0), point(1, 0), point(0, 1)}).empty());
  EXPECT_TRUE(triangulate({point(0, 0), point(1, 0), point(1, 1), point(0, 1)}).empty());
  /* Clockwise. */
  EXPECT_TRUE(triangulate({point(0, 0), point(0, 1), point(1, 1), point(1, 0)}).empty());
  /* Bent. */
  EXPECT_TRUE(triangulate({point(0, 0), point(1, 0), point(1, 1, 0.8f), point(0, 1)}).empty());
  /* Corners on a straight line, at a slope that rounds, far from the origin. */
  Points points;
  for (int side = 0; side < 4; ++side) {
    for (int i = 0; i < 7; ++i) {
      const float t = i / 7.0f;
      const float x = (side == 0) ? t : (side == 1) ? 1.0f : (side == 2) ? 1.0f - t : 0.0f;
      const float y = (side == 0) ? 0.0f : (side == 1) ? t : (side == 2) ? 1.0f : 1.0f - t;
      points.push_back(
          point(731.3f + 0.6f * x - 0.8f * y, 52.7f + 0.8f * x + 0.6f * y, 0.37f * x));
    }
  }
  EXPECT_TRUE(triangulate(points).empty());
}

/* Every first corner, wound both ways: the fan from some corners is right. */
TEST(HydraTriangulate, concave_polygons)
{
  const std::pair<const char *, Points> shapes[] = {
      {"arrow", {point(0, 0), point(4, -3), point(1, 0), point(4, 3)}},
      {"L", {point(0, 0), point(4, 0), point(4, 1), point(1, 1), point(1, 4), point(0, 4)}},
      {"U",
       {point(0, 0),
        point(4, 0),
        point(4, 4),
        point(3, 4),
        point(3, 1),
        point(1, 1),
        point(1, 4),
        point(0, 4)}},
      {"comb",
       {point(0, 0), point(9, 0), point(9, 5), point(8, 5), point(8, 1), point(7, 1), point(7, 5),
        point(6, 5), point(6, 1), point(5, 1), point(5, 5), point(4, 5), point(4, 1), point(3, 1),
        point(3, 5), point(2, 5), point(2, 1), point(1, 1), point(1, 5), point(0, 5)}},
      {"straight corners",
       {point(0, 0),
        point(2, 0),
        point(4, 0),
        point(4, 1),
        point(2, 1),
        point(1, 1),
        point(1, 2),
        point(1, 4),
        point(0, 4),
        point(0, 2)}},
  };
  for (const auto &[name, shape] : shapes) {
    Points points = shape;
    for (size_t i = 0; i < points.size(); ++i) {
      std::rotate(points.begin(), points.begin() + 1, points.end());
      expect_exact(points, all_verts(points), name);
      std::vector<int> verts = all_verts(points);
      std::reverse(verts.begin(), verts.end());
      /* Wound like the polygon: all turned over seen from +Z. */
      const std::vector<int> corners = with_fan(triangulate(points, verts), int(verts.size()));
      int flipped = 0;
      EXPECT_EQ(coverage(points, verts, corners, 0.5f, 0.5f, flipped), 0) << name;
    }
  }
}

TEST(HydraTriangulate, bridged_holes)
{
  /* What Houdini's Hole SOP and SOP Import write. */
  const Points points = {point(-1, -1),
                         point(1, -1),
                         point(1, 1),
                         point(-1, 1),
                         point(-0.5f, -0.5f),
                         point(-0.5f, 0.5f),
                         point(0.5f, 0.5f),
                         point(0.5f, -0.5f)};
  std::vector<int> verts = {0, 1, 2, 3, 5, 6, 7, 4, 5, 3};
  for (size_t i = 0; i < verts.size(); ++i) {
    std::rotate(verts.begin(), verts.begin() + 1, verts.end());
    expect_exact(points, verts, "one hole");
  }
  for (const int holes : {2, 5, 40}) {
    std::vector<int> many;
    const Points grid = square_with_holes(holes, many);
    expect_exact(grid, many, "holes on a diagonal");
  }
}

/* Random star outlines, large enough to need the search by coordinate. */
TEST(HydraTriangulate, many_corners)
{
  std::mt19937 random(7);
  for (const int count : {5, 6, 9, 30, 300, 5000}) {
    std::uniform_real_distribution<float> radius(0.3f, 1.0f);
    Points points;
    for (int i = 0; i < count; ++i) {
      const float angle = M_2PI_F * i / count, r = radius(random);
      points.push_back(point(r * cosf(angle), r * sinf(angle)));
    }
    /* Points close to the many edges at the middle are not decided by float. */
    if (count <= 300) {
      expect_exact(points, all_verts(points), "star");
    }
    else {
      EXPECT_EQ(triangulate(points).size(), size_t(count - 2) * 3);
    }
  }
}

/* No crash, no endless loop, and none or all of the triangles. */
TEST(HydraTriangulate, broken_polygons)
{
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const float inf = std::numeric_limits<float>::infinity();
  const Points shapes[] = {
      Points(6, point(1, 2, 3)),
      {point(0, 0), point(1, 0), point(2, 0), point(1, 0), point(0.5f, 0)},
      {point(0, 0), point(1, 1), point(1, 0), point(0, 1)},
      {point(0, 0), point(3, 3), point(3, 0), point(0, 2)},
      {point(0, 0), point(4, 4), point(4, 0), point(0, 4), point(2, 6), point(-3, 1)},
      {point(0, 0), point(1, 0), point(nan, 1), point(0, 1)},
      {point(0, 0), point(4, 0), point(1, 1), point(0, inf), point(0, 4)},
      {point(1e30f, 0), point(0, 1e30f), point(1e29f, 1e29f), point(0, -1e30f)},
      {point(0, 0), point(0, 0), point(4, 0), point(4, 0), point(1, 1), point(1, 1), point(0, 4)},
  };
  for (const Points &points : shapes) {
    const std::vector<int> corners = triangulate(points);
    EXPECT_TRUE(corners.empty() || corners.size() == (points.size() - 2) * 3);
  }
  EXPECT_TRUE(triangulate({}).empty());
  EXPECT_TRUE(triangulate({point(0, 0), point(1, 0)}).empty());

  std::mt19937 random(3);
  std::uniform_real_distribution<float> any(-1.0f, 1.0f);
  for (int i = 0; i < 2000; ++i) {
    /* Few different values, so that corners meet and lie on edges. */
    const float steps = (i % 2) ? 3.0f : 1000.0f;
    Points points;
    for (int j = 0; j < 4 + i % 40; ++j) {
      points.push_back(point(roundf(any(random) * steps) / steps,
                             roundf(any(random) * steps) / steps,
                             (i % 3) ? 0.0f : 0.2f * any(random)));
    }
    const std::vector<int> corners = triangulate(points);
    EXPECT_TRUE(corners.empty() || corners.size() == (points.size() - 2) * 3);
    for (const int corner : corners) {
      EXPECT_TRUE(corner >= 0 && corner < int(points.size()));
    }
  }
  /* A scribble that no ear fits. */
  Points scribble;
  for (int i = 0; i < 20000; ++i) {
    scribble.push_back(point(any(random), any(random)));
  }
  const std::vector<int> corners = triangulate(scribble);
  EXPECT_TRUE(corners.empty() || corners.size() == (scribble.size() - 2) * 3);
}

TEST(HydraTriangulate, finds_the_polygons_of_a_mesh)
{
  /* More faces than a block of the parallel loop, an arrow among squares and triangles. */
  const Points points = {point(0, 0), point(1, 0), point(1, 1), point(0, 1), point(0.3f, 0.7f)};
  std::vector<int> counts, verts;
  std::vector<std::pair<size_t, size_t>> expected;
  for (int face = 0; face < 50000; ++face) {
    if (face % 9973 == 5) {
      expected.push_back({counts.size(), verts.size()});
      verts.insert(verts.end(), {4, 2, 3, 0});
      std::rotate(verts.end() - 4, verts.end() - 3, verts.end());
      counts.push_back(4);
    }
    else if (face % 3 == 0) {
      verts.insert(verts.end(), {0, 1, 2});
      counts.push_back(3);
    }
    else {
      verts.insert(verts.end(), {0, 1, 2, 3});
      counts.push_back(4);
    }
  }
  const std::vector<ConcavePolygon> found = find_concave_polygons(
      {points.data(), int(points.size()), counts.data(), counts.size(), verts.data(), false});
  ASSERT_EQ(found.size(), expected.size());
  for (size_t i = 0; i < found.size(); ++i) {
    EXPECT_EQ(found[i].face, expected[i].first);
    EXPECT_EQ(found[i].start, expected[i].second);
    EXPECT_EQ(found[i].corners.size(), 6);
  }
}

CCL_NAMESPACE_END
