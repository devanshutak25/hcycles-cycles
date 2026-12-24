/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* Triangles of concave polygons, and of polygons with holes joined to the outline by a bridge edge
 * (Houdini). HdMeshUtil cuts every polygon as a fan from its first corner, which is wrong where a
 * triangle of the fan is turned over. Only those polygons get other triangles, always as many as
 * the fan has. Only depends on Cycles, without USD types, so it can be checked outside the
 * delegate. */

#include "hydra/mesh_attributes.h"

#include "util/math.h"
#include "util/tbb.h"
#include "util/types.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <vector>

CCL_NAMESPACE_BEGIN

namespace polygon_detail {

/* Double precision: the shape of a large polygon with small holes is lost in float. */
struct Vec3 {
  double x, y, z;
};

inline Vec3 operator-(const Vec3 &a, const Vec3 &b)
{
  return {a.x - b.x, a.y - b.y, a.z - b.z};
}
inline Vec3 cross(const Vec3 &a, const Vec3 &b)
{
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline double dot(const Vec3 &a, const Vec3 &b)
{
  return a.x * b.x + a.y * b.y + a.z * b.z;
}

/* A polygon in its plane, counter-clockwise. */
struct Outline {
  std::vector<double> x, y;
  /* What rounding of the authored positions can move a point by. */
  double noise = 0.0;

  int size() const
  {
    return int(x.size());
  }

  /* Twice the area of a triangle, negative when it is turned over, 0 within the rounding. */
  double area(const int a, const int b, const int c) const
  {
    const double abx = x[b] - x[a], aby = y[b] - y[a];
    const double acx = x[c] - x[a], acy = y[c] - y[a];
    const double value = abx * acy - aby * acx;
    const double limit = noise * (std::abs(abx) + std::abs(aby) + std::abs(acx) + std::abs(acy));
    return std::abs(value) <= limit ? 0.0 : value;
  }

  /* The turned over area of triangles (three corners each). */
  double flipped_area(const std::vector<int> &corners) const
  {
    double result = 0.0;
    for (size_t i = 0; i + 2 < corners.size(); i += 3) {
      result -= std::min(0.0, area(corners[i], corners[i + 1], corners[i + 2]));
    }
    return result;
  }
};

/* Project along the area normal. False without a usable one: no area, or not finite. */
inline bool project_polygon(const packed_float3 *positions,
                            const int *verts,
                            const int count,
                            Outline &outline)
{
  std::vector<Vec3> points(count);
  double largest = 0.0;
  for (int i = 0; i < count; ++i) {
    const packed_float3 &p = positions[verts[i]];
    points[i] = {p.x, p.y, p.z};
    largest = std::max(
        {largest, std::abs(points[i].x), std::abs(points[i].y), std::abs(points[i].z)});
  }
  outline.noise = largest * 0x1p-21;

  Vec3 normal = {0.0, 0.0, 0.0};
  double perimeter = 0.0;
  for (int i = 0; i < count; ++i) {
    const Vec3 a = points[i] - points[0];
    const Vec3 b = points[(i + 1) % count] - points[0];
    const Vec3 c = cross(a, b);
    normal = {normal.x + c.x, normal.y + c.y, normal.z + c.z};
    perimeter += std::sqrt(dot(b - a, b - a));
  }
  const double length = std::sqrt(dot(normal, normal));
  /* Also false for NaN. */
  if (!(length > outline.noise * perimeter) || !std::isfinite(length)) {
    return false;
  }
  normal = {normal.x / length, normal.y / length, normal.z / length};

  const double nx = std::abs(normal.x), ny = std::abs(normal.y), nz = std::abs(normal.z);
  const Vec3 axis = (nx <= ny && nx <= nz) ? Vec3{1.0, 0.0, 0.0} :
                    (ny <= nz)             ? Vec3{0.0, 1.0, 0.0} :
                                             Vec3{0.0, 0.0, 1.0};
  Vec3 u = cross(axis, normal);
  const double ulength = std::sqrt(dot(u, u));
  u = {u.x / ulength, u.y / ulength, u.z / ulength};
  const Vec3 v = cross(normal, u);

  outline.x.resize(count);
  outline.y.resize(count);
  for (int i = 0; i < count; ++i) {
    const Vec3 p = points[i] - points[0];
    outline.x[i] = dot(p, u);
    outline.y[i] = dot(p, v);
  }
  return true;
}

/* Ear clipping. The corners that can be inside an ear are found by their x coordinate. */
class EarClipper {
 public:
  explicit EarClipper(const Outline &outline)
      : outline_(outline),
        count_(outline.size()),
        prev_(count_),
        next_(count_),
        clipped_(count_, false),
        by_x_(count_)
  {
    for (int i = 0; i < count_; ++i) {
      prev_[i] = (i + count_ - 1) % count_;
      next_[i] = (i + 1) % count_;
    }
    std::iota(by_x_.begin(), by_x_.end(), 0);
    std::sort(by_x_.begin(), by_x_.end(), [&](const int a, const int b) {
      return outline_.x[a] < outline_.x[b];
    });
  }

  /* Always count - 2 triangles, also for outlines that cross themselves. */
  std::vector<int> run()
  {
    std::vector<int> corners;
    corners.reserve(size_t(count_ - 2) * 3);
    int level = EAR_CLEAR;
    int tip = 1;
    for (int left = count_, tries = 0; left > 2;) {
      /* Bounded work for outlines without ears: the rest is cut as it comes. */
      if (work_ > MAX_WORK) {
        level = EAR_ANY;
      }
      if (left > 3 && !is_ear(tip, level)) {
        tip = next_[tip];
        if (++tries >= left) {
          tries = 0;
          ++level;
        }
        continue;
      }
      const int before = prev_[tip], after = next_[tip];
      corners.insert(corners.end(), {before, tip, after});
      next_[before] = after;
      prev_[after] = before;
      clipped_[tip] = true;
      tip = after;
      --left;
      tries = 0;
      level = std::min(level, int(EAR_FLAT));
    }
    return corners;
  }

 private:
  /* What counts as an ear, from the best on. */
  enum Level {
    /* No other corner on the diagonal: leaves no corners without area. */
    EAR_CLEAR,
    /* The outline may touch the ear, but does not enter it. */
    EAR_TOUCHED,
    /* Corners on a straight line. */
    EAR_FLAT,
    /* The outline crosses itself. */
    EAR_CROSSED,
    EAR_ANY,
  };
  static constexpr int64_t MAX_WORK = 10000000;

  bool is_ear(const int tip, const int level)
  {
    const int before = prev_[tip], after = next_[tip];
    ++work_;
    if (level >= EAR_ANY) {
      return true;
    }
    const double area = outline_.area(before, tip, after);
    if (area == 0.0) {
      return level >= EAR_FLAT;
    }
    return area > 0.0 &&
           (level >= EAR_CROSSED || !is_blocked(before, tip, after, level == EAR_CLEAR));
  }

  bool is_blocked(const int a, const int b, const int c, const bool strict)
  {
    const std::vector<double> &x = outline_.x, &y = outline_.y;
    const auto [xmin, xmax] = std::minmax({x[a], x[b], x[c]});
    const auto [ymin, ymax] = std::minmax({y[a], y[b], y[c]});
    auto it = std::lower_bound(by_x_.begin(),
                               by_x_.end(),
                               xmin,
                               [&](const int i, const double value) { return x[i] < value; });
    for (; it != by_x_.end() && x[*it] <= xmax; ++it) {
      const int q = *it;
      ++work_;
      if (clipped_[q] || q == a || q == b || q == c || y[q] < ymin || y[q] > ymax) {
        continue;
      }
      const double ab = outline_.area(a, b, q);
      const double bc = outline_.area(b, c, q);
      const double ca = outline_.area(c, a, q);
      if (ab < 0.0 || bc < 0.0 || ca < 0.0) {
        continue;
      }
      if (ab > 0.0 && bc > 0.0 && (ca > 0.0 || strict)) {
        return true;
      }
      /* On the border, like the second copy of a bridge corner: only in the way when an edge goes
       * from here into the ear. */
      for (const int r : {prev_[q], next_[q]}) {
        if ((ab > 0.0 || outline_.area(a, b, r) > 0.0) &&
            (bc > 0.0 || outline_.area(b, c, r) > 0.0) &&
            (ca > 0.0 || outline_.area(c, a, r) > 0.0))
        {
          return true;
        }
      }
    }
    return false;
  }

  const Outline &outline_;
  const int count_;
  std::vector<int> prev_, next_;
  std::vector<bool> clipped_;
  std::vector<int> by_x_;
  int64_t work_ = 0;
};

}  // namespace polygon_detail

/* Whether a polygon is certainly right as a fan: the quick test for large meshes. */
inline bool polygon_is_simple(const packed_float3 *positions, const int *verts, const int count)
{
  if (count < 4) {
    return true;
  }
  const float3 p0 = positions[verts[0]];
  const auto edge = [&](const int i) { return float3(positions[verts[i]]) - p0; };
  if (count == 4) {
    const float3 diagonal = edge(2);
    return dot(cross(edge(1), diagonal), cross(diagonal, edge(3))) >= 0.0f;
  }
  float3 normal = zero_float3();
  for (int i = 2; i < count; ++i) {
    normal += cross(edge(i - 1), edge(i));
  }
  for (int i = 2; i < count; ++i) {
    if (!(dot(cross(edge(i - 1), edge(i)), normal) >= 0.0f)) {
      return false;
    }
  }
  return true;
}

/* Triangles for a polygon the fan from its first corner is wrong for: the corners (0 to count - 1)
 * of count - 2 triangles, wound like the polygon. Empty where the fan is right, or as good as it
 * gets (no area, positions that are not finite). */
inline std::vector<int> triangulate_polygon(const packed_float3 *positions,
                                            const int *verts,
                                            const int count)
{
  if (polygon_is_simple(positions, verts, count)) {
    return {};
  }
  polygon_detail::Outline outline;
  if (!polygon_detail::project_polygon(positions, verts, count, outline)) {
    return {};
  }
  /* Triangles that are all the right way around cover the inside once and the holes not at all,
   * because the signed areas add up to those of the outline. */
  std::vector<int> fan;
  fan.reserve(size_t(count - 2) * 3);
  for (int i = 2; i < count; ++i) {
    fan.insert(fan.end(), {0, i - 1, i});
  }
  const double fan_flipped = outline.flipped_area(fan);
  if (fan_flipped == 0.0) {
    return {};
  }
  std::vector<int> corners = (count == 4) ? std::vector<int>{1, 2, 3, 1, 3, 0} :
                                            polygon_detail::EarClipper(outline).run();
  /* An outline that crosses itself. */
  if (outline.flipped_area(corners) >= fan_flipped) {
    return {};
  }
  return corners;
}

/* A polygon that is not cut as a fan. */
struct ConcavePolygon {
  size_t face;
  /* The first corner in the face vertex indices. */
  size_t start;
  /* As triangulate_polygon() returns them. */
  std::vector<int> corners;

  bool operator==(const ConcavePolygon &) const = default;
};

/* All polygons of the mesh that need other triangles than the fan, by face. */
inline std::vector<ConcavePolygon> find_concave_polygons(const PolygonMesh &mesh)
{
  constexpr size_t block_size = 16384;
  const size_t num_blocks = (mesh.num_faces + block_size - 1) / block_size;
  std::vector<size_t> starts(num_blocks);
  size_t start = 0;
  for (size_t face = 0; face < mesh.num_faces; ++face) {
    if (face % block_size == 0) {
      starts[face / block_size] = start;
    }
    start += mesh.face_counts[face];
  }

  std::vector<std::vector<ConcavePolygon>> found(num_blocks);
  parallel_for(size_t(0), num_blocks, [&](const size_t block) {
    size_t corner = starts[block];
    const size_t end = std::min(mesh.num_faces, (block + 1) * block_size);
    for (size_t face = block * block_size; face < end; corner += mesh.face_counts[face++]) {
      std::vector<int> corners = triangulate_polygon(
          mesh.positions, mesh.face_verts + corner, mesh.face_counts[face]);
      if (!corners.empty()) {
        found[block].push_back({face, corner, std::move(corners)});
      }
    }
  });

  std::vector<ConcavePolygon> result;
  for (std::vector<ConcavePolygon> &polygons : found) {
    std::move(polygons.begin(), polygons.end(), std::back_inserter(result));
  }
  return result;
}

CCL_NAMESPACE_END
