/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 * SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

/* Mesh attributes that Blender's sync computes on the host (intern/cycles/blender/mesh.cpp):
 * Geometry > Pointiness and Random Per Island. Ported for Hydra polygon meshes. And the normals of
 * polygon meshes as Karma shades them. Only depends on Cycles, without USD types, so it can be
 * checked outside the delegate.
 *
 * The functions that add normals change the Mesh: the caller holds the scene lock and has removed
 * the old normals. */

#include "scene/mesh.h"

#include "util/disjoint_set.h"
#include "util/hash.h"
#include "util/math.h"
#include "util/tbb.h"
#include "util/types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <numeric>
#include <unordered_map>
#include <unordered_set>
#include <vector>

CCL_NAMESPACE_BEGIN

/* Polygons as face vertex counts and the vertex index of each corner (USD topology). */
struct PolygonMesh {
  const packed_float3 *positions;
  int num_verts;
  const int *face_counts;
  size_t num_faces;
  const int *face_verts;
  /* Faces wound clockwise (USD leftHanded), the normals point the other way. */
  bool flip;
};

/* Unique edges of the polygons, with the vertices mapped through vert_map. */
inline std::vector<std::pair<int, int>> polygon_mesh_edges(const PolygonMesh &mesh,
                                                            const std::vector<int> &vert_map)
{
  std::vector<std::pair<int, int>> edges;
  std::unordered_set<uint64_t> visited;
  for (size_t face = 0, start = 0; face < mesh.num_faces; start += mesh.face_counts[face++]) {
    const int count = mesh.face_counts[face];
    for (int i = 0; i < count; ++i) {
      const int v0 = vert_map[mesh.face_verts[start + i]];
      const int v1 = vert_map[mesh.face_verts[start + (i + 1) % count]];
      /* Welded away, a zero length edge has no direction. */
      if (v0 == v1) {
        continue;
      }
      const uint64_t key = (uint64_t(std::min(v0, v1)) << 32) | uint32_t(std::max(v0, v1));
      if (visited.insert(key).second) {
        edges.emplace_back(v0, v1);
      }
    }
  }
  return edges;
}

/* Vertex normals weighted by corner angle (Blender's), polygon normals by Newell's method. */
inline std::vector<float3> polygon_mesh_vertex_normals(const PolygonMesh &mesh)
{
  std::vector<float3> normals(mesh.num_verts, zero_float3());
  for (size_t face = 0, start = 0; face < mesh.num_faces; start += mesh.face_counts[face++]) {
    const int count = mesh.face_counts[face];
    const int *verts = mesh.face_verts + start;
    const auto co = [&](const int i) -> float3 { return mesh.positions[verts[i % count]]; };
    float3 face_normal = zero_float3();
    for (int i = 0; i < count; ++i) {
      face_normal += cross(co(i), co(i + 1));
    }
    face_normal = safe_normalize(mesh.flip ? -face_normal : face_normal);
    for (int i = 0; i < count; ++i) {
      const float3 prev = safe_normalize(co(i + count - 1) - co(i));
      const float3 next = safe_normalize(co(i + 1) - co(i));
      normals[verts[i]] += face_normal * safe_acosf(dot(prev, next));
    }
  }
  return normals;
}

/* Blender's weld of attr_create_pointiness: each vertex points to the first vertex after it, in
 * the order of the sum of the coordinates, whose sum is at most 3 * FLT_EPSILON larger and whose
 * squared distance is below FLT_EPSILON, then to the end of that chain. Blender scans the sorted
 * vertices, which is quadratic when many have equal sums (flat grids): the candidates come from a
 * grid of the positions here instead, with the same result. */
inline std::vector<int> polygon_mesh_weld(const PolygonMesh &mesh)
{
  const int num_verts = mesh.num_verts;
  const auto P = [&](const int v) -> float3 { return mesh.positions[v]; };
  const auto sum = [](const float3 co) { return co.x + co.y + co.z; };

  std::vector<int> sorted(num_verts);
  std::iota(sorted.begin(), sorted.end(), 0);
  std::sort(sorted.begin(), sorted.end(), [&](const int a, const int b) {
    const float3 va = P(a);
    const float3 vb = P(b);
    if (va.x == vb.x && va.y == vb.y && va.z == vb.z) {
      return a > b; /* Doubles in a fixed order. */
    }
    return sum(va) < sum(vb);
  });
  std::vector<int> rank(num_verts);
  for (int s = 0; s < num_verts; ++s) {
    rank[sorted[s]] = s;
  }

  /* Cells twice the weld distance (padded for rounding), so a vertex's neighbors are in at most
   * 2 cells per axis. Non-finite positions never weld. */
  const double radius = std::sqrt(double(FLT_EPSILON)) * 1.01;
  const double cell_size = 2.0 * radius;
  const auto cell = [&](const float x, const double offset) {
    /* Clamped: far away cells share one, which only adds candidates. */
    return int64_t(std::clamp(std::floor((double(x) + offset) / cell_size), -4e18, 4e18));
  };
  const auto cell_key = [](const int64_t x, const int64_t y, const int64_t z) {
    return (uint64_t(x) * 73856093u) ^ (uint64_t(y) * 19349663u) ^ (uint64_t(z) * 83492791u);
  };
  const auto finite = [](const float3 co) {
    return std::isfinite(co.x) && std::isfinite(co.y) && std::isfinite(co.z);
  };
  /* Vertices of a cell (key collisions only add candidates) as linked lists. */
  std::unordered_map<uint64_t, int> head;
  head.reserve(num_verts);
  std::vector<int> next(num_verts, -1);
  for (int v = 0; v < num_verts; ++v) {
    const float3 co = P(v);
    if (finite(co)) {
      const auto [it, inserted] = head.try_emplace(
          cell_key(cell(co.x, 0.0), cell(co.y, 0.0), cell(co.z, 0.0)), v);
      if (!inserted) {
        next[v] = it->second;
        it->second = v;
      }
    }
  }

  std::vector<int> orig(num_verts);
  for (int v = 0; v < num_verts; ++v) {
    orig[v] = v;
    const float3 co = P(v);
    if (!finite(co)) {
      continue;
    }
    int best = num_verts;
    for (int64_t x = cell(co.x, -radius); x <= cell(co.x, radius); ++x) {
      for (int64_t y = cell(co.y, -radius); y <= cell(co.y, radius); ++y) {
        for (int64_t z = cell(co.z, -radius); z <= cell(co.z, radius); ++z) {
          const auto it = head.find(cell_key(x, y, z));
          if (it == head.end()) {
            continue;
          }
          for (int other = it->second; other != -1; other = next[other]) {
            const float3 other_co = P(other);
            if (rank[other] > rank[v] && rank[other] < best &&
                sum(other_co) - sum(co) <= 3 * FLT_EPSILON &&
                len_squared(other_co - co) < FLT_EPSILON)
            {
              best = rank[other];
            }
          }
        }
      }
    }
    if (best < num_verts) {
      orig[v] = sorted[best];
    }
  }
  for (int v = 0; v < num_verts; ++v) {
    int o = orig[v];
    while (o != orig[o]) {
      o = orig[o];
    }
    orig[v] = o;
  }
  return orig;
}

/* Blender's attr_create_pointiness: per vertex, the angle between the vertex normal and the mean
 * direction of its edges (0.5 flat, above convex, below concave), blurred once over the edges.
 * Vertices at the same position are welded, so split seams don't show. */
inline std::vector<float> compute_pointiness(const PolygonMesh &mesh)
{
  const int num_verts = mesh.num_verts;
  const auto P = [&](const int v) -> float3 { return mesh.positions[v]; };
  std::vector<float> data(num_verts, 0.0f);
  if (num_verts == 0) {
    return data;
  }

  /* Step 1: point duplicated vertices to a single original vertex. */
  const std::vector<int> orig = polygon_mesh_weld(mesh);

  /* Step 2: vertex normals of the welded vertices. */
  const std::vector<float3> vert_normals = polygon_mesh_vertex_normals(mesh);
  std::vector<float3> normal(num_verts, zero_float3());
  for (int v = 0; v < num_verts; ++v) {
    /* Blender's vertex normals are unit length. */
    normal[orig[v]] += safe_normalize(vert_normals[v]);
  }

  /* Step 3: pointiness of the one ring neighborhood. */
  const std::vector<std::pair<int, int>> edges = polygon_mesh_edges(mesh, orig);
  std::vector<int> counter(num_verts, 0);
  std::vector<float3> edge_accum(num_verts, zero_float3());
  for (const auto &[v0, v1] : edges) {
    const float3 edge = safe_normalize(P(v1) - P(v0));
    edge_accum[v0] += edge;
    edge_accum[v1] -= edge;
    ++counter[v0];
    ++counter[v1];
  }
  std::vector<float> raw(num_verts, 0.0f);
  for (int v = 0; v < num_verts; ++v) {
    if (orig[v] == v && counter[v] > 0) {
      raw[v] = safe_acosf(dot(safe_normalize(normal[v]), edge_accum[v] / float(counter[v]))) *
               M_1_PI_F;
    }
  }

  /* Step 4: blur to approximate the two ring neighborhood. */
  data = raw;
  std::fill(counter.begin(), counter.end(), 0);
  for (const auto &[v0, v1] : edges) {
    data[v0] += raw[v1];
    data[v1] += raw[v0];
    ++counter[v0];
    ++counter[v1];
  }
  for (int v = 0; v < num_verts; ++v) {
    data[v] /= float(counter[v] + 1);
  }

  /* Step 5: copy to the duplicated vertices. */
  for (int v = 0; v < num_verts; ++v) {
    data[v] = data[orig[v]];
  }
  return data;
}

/* Blender's attr_create_random_per_island: a random value per face, the same for all faces
 * connected by edges (vertex indices, not welded by position). */
inline std::vector<float> compute_random_per_island(const PolygonMesh &mesh)
{
  std::vector<float> data(mesh.num_faces, 0.0f);
  if (mesh.num_verts == 0) {
    return data;
  }
  DisjointSet islands(mesh.num_verts);
  for (size_t face = 0, start = 0; face < mesh.num_faces; start += mesh.face_counts[face++]) {
    const int count = mesh.face_counts[face];
    for (int i = 0; i < count; ++i) {
      islands.join(mesh.face_verts[start + i], mesh.face_verts[start + (i + 1) % count]);
    }
  }
  for (size_t face = 0, start = 0; face < mesh.num_faces; start += mesh.face_counts[face++]) {
    if (mesh.face_counts[face] > 0) {
      data[face] = hash_uint_to_float(uint(islands.find(mesh.face_verts[start])));
    }
  }
  return data;
}

/* The attribute steps (0 is the shutter center) that normals need: all steps of the positions when
 * the mesh deforms under motion blur. Mesh::add_vertex_normals() drops corner normals without
 * them, and replaces the vertex normals of the other steps by its own. */
inline int mesh_normal_steps(const Mesh &mesh)
{
  const Attribute *attr_P = mesh.attributes.find(ATTR_STD_POSITION);
  return attr_P && mesh.has_motion_blur() ? attr_P->num_motion_steps() : 1;
}

inline Attribute *add_normal_attribute(Mesh *geom,
                                       const AttributeStandard std,
                                       const int num_steps)
{
  Attribute *attr = geom->attributes.add(std);
  if (num_steps > 1) {
    attr->add_motion(geom);
  }
  return attr;
}

/* Store authored normals per corner of the triangles, turned to the side their triangles wind
 * towards at the shutter center. On a backface the kernel flips the shading normal along with the
 * geometric one, so a normal pointing against the winding would end up facing away from the viewer
 * and shade black.
 *
 * `step_normals(step)` returns the normals of an attribute step, one per corner or `per_vertex`,
 * and null when they are the same as at the center. It is called once per step from 0 upwards, and
 * its array is only read until the next call: only one step has to be in memory. */
template<typename StepNormals>
inline void add_corner_normals_towards_winding(Mesh *geom,
                                               StepNormals step_normals,
                                               const bool per_vertex = false)
{
  const array<int> &tris = geom->get_triangles();
  const Attribute *attr_P = geom->attributes.find(ATTR_STD_POSITION);
  const packed_float3 *verts = attr_P ? attr_P->data<packed_float3>() : nullptr;
  const int num_steps = mesh_normal_steps(*geom);
  Attribute *attr_N = add_normal_attribute(geom, ATTR_STD_CORNER_NORMAL, num_steps);
  const packed_normal *center_N = attr_N->data<packed_normal>();
  array<bool> flip(tris.size());

  for (int step = 0; step < num_steps; ++step) {
    const packed_float3 *normals = step_normals(step);
    packed_normal *const N = attr_N->data_for_write<packed_normal>(step);
    if (!normals) {
      std::copy_n(center_N, tris.size(), N);
      continue;
    }
    /* Isolated: the waiting thread must not start another task that wants the scene lock. */
    const blocked_range<size_t> all_tris(0, tris.size() / 3, 4096);
    isolate_task([&] {
      parallel_for(all_tris, [&](const blocked_range<size_t> &range) {
        for (size_t t = range.begin() * 3; t != range.end() * 3; t += 3) {
          const float3 P0 = verts ? float3(verts[tris[t]]) : zero_float3();
          const float3 ng = verts ? cross(float3(verts[tris[t + 1]]) - P0,
                                          float3(verts[tris[t + 2]]) - P0) :
                                    zero_float3();
          for (size_t corner = t; corner < t + 3; ++corner) {
            const float3 n = float3(normals[per_vertex ? tris[corner] : corner]);
            if (step == 0) {
              flip[corner] = dot(n, ng) < 0.0f;
            }
            N[corner] = packed_normal(flip[corner] ? -n : n);
          }
        }
      });
    });
  }
}

/* Whether few flat faces that point in different directions make up half of the area, as those of
 * a box or a cut gem, also with smooth bevels between them. Not a single plane, nor a curved
 * surface, where every triangle has a direction of its own. */
inline bool has_large_facets(const Mesh &mesh)
{
  const size_t max_facets = 64;
  const Attribute *attr_P = mesh.attributes.find(ATTR_STD_POSITION);
  if (!attr_P) {
    return false;
  }
  const packed_float3 *const verts = attr_P->data<packed_float3>();
  const array<int> &tris = mesh.get_triangles();
  /* Rounded, so that the triangles of one polygon have the same direction. */
  std::map<std::array<int, 3>, double> areas;
  double total = 0.0;
  for (size_t c = 0; c < tris.size(); c += 3) {
    const float3 P0 = float3(verts[tris[c]]);
    const float3 cr = cross(float3(verts[tris[c + 1]]) - P0, float3(verts[tris[c + 2]]) - P0);
    const float area = len(cr);
    if (!(area > 0.0f)) {
      continue;
    }
    const float3 n = cr / area * 256.0f;
    areas[{int(lroundf(n.x)), int(lroundf(n.y)), int(lroundf(n.z))}] += area;
    total += area;
  }
  if (areas.size() < 2) {
    return false;
  }
  std::vector<double> sorted;
  for (const auto &[direction, area] : areas) {
    sorted.push_back(area);
  }
  const size_t num = std::min(max_facets, sorted.size());
  std::partial_sort(sorted.begin(), sorted.begin() + num, sorted.end(), std::greater<>());
  return sorted[0] < 0.95 * total &&
         std::accumulate(sorted.begin(), sorted.begin() + num, 0.0) > 0.5 * total;
}

/* Whether the stored normals show flat faces that meet at hard edges, however many, as those of
 * a box. Not a single plane. */
inline bool has_flat_normals(const Mesh &mesh)
{
  const Attribute *attr_cN = mesh.attributes.find(ATTR_STD_CORNER_NORMAL);
  const Attribute *attr_N = attr_cN ? attr_cN : mesh.attributes.find(ATTR_STD_VERTEX_NORMAL);
  if (!attr_N) {
    return false;
  }
  const packed_normal *const normals = attr_N->data<packed_normal>();
  const array<int> &tris = mesh.get_triangles();
  const auto normal = [&](const size_t corner) {
    return normals[attr_cN ? corner : tris[corner]].decode();
  };
  /* Well above the precision of a packed normal, below 0.02 degrees. */
  const auto differ = [](const float3 a, const float3 b) { return len_squared(a - b) > 1e-7f; };
  bool hard_edges = false;
  for (size_t c = 0; c < tris.size(); c += 3) {
    const float3 n = normal(c);
    if (differ(n, normal(c + 1)) || differ(n, normal(c + 2))) {
      return false;
    }
    hard_edges |= differ(n, normal(0));
  }
  return hard_edges;
}

/* Manifold next event estimation finds hardly any path through such a mesh. */
inline bool is_faceted(const Mesh &mesh)
{
  return has_flat_normals(mesh) || has_large_facets(mesh);
}

/* The same for one normal per vertex, also in `step_normals`, which returns those of step 0 a
 * second time when asked.
 *
 * Where triangles of both windings share a vertex no single normal fits all of them, and the
 * normals are stored per corner instead. */
template<typename StepNormals>
inline void add_normals_towards_winding(Mesh *geom, StepNormals step_normals)
{
  const array<int> &tris = geom->get_triangles();
  const Attribute *attr_P = geom->attributes.find(ATTR_STD_POSITION);
  const packed_float3 *verts = attr_P ? attr_P->data<packed_float3>() : nullptr;
  const packed_float3 *normals = step_normals(0);

  enum { KEPT = 1, FLIPPED = 2 };
  std::vector<uint8_t> vert_sides(geom->num_verts(), 0);

  for (size_t t = 0; verts && t + 2 < tris.size(); t += 3) {
    const float3 P0 = float3(verts[tris[t]]);
    const float3 ng = cross(float3(verts[tris[t + 1]]) - P0, float3(verts[tris[t + 2]]) - P0);
    for (size_t corner = t; corner < t + 3; corner++) {
      const int vert = tris[corner];
      vert_sides[vert] |= dot(float3(normals[vert]), ng) < 0.0f ? FLIPPED : KEPT;
      if (vert_sides[vert] == (KEPT | FLIPPED)) {
        add_corner_normals_towards_winding(geom, step_normals, true);
        return;
      }
    }
  }

  const int num_steps = mesh_normal_steps(*geom);
  Attribute *attr_N = add_normal_attribute(geom, ATTR_STD_VERTEX_NORMAL, num_steps);
  const packed_normal *center_N = attr_N->data<packed_normal>();
  for (int step = 0; step < num_steps; ++step) {
    if (step > 0) {
      normals = step_normals(step);
    }
    packed_normal *const N = attr_N->data_for_write<packed_normal>(step);
    if (!normals) {
      std::copy_n(center_N, geom->num_verts(), N);
      continue;
    }
    for (size_t i = 0; i < geom->num_verts(); ++i) {
      const float3 n = float3(normals[i]);
      N[i] = packed_normal(vert_sides[i] == FLIPPED ? -n : n);
    }
  }
}

/* Karma's normals for a polygon mesh without normals: smooth, but cusped where the faces turn
 * more than the cusp angle. Stores corner normals, the angle-weighted normals of the triangles
 * around each corner's vertex that turn less than the cusp angle from the corner's triangle.
 * Returns false when nothing is cusped: Cycles' own vertex normals are smooth then. With motion
 * blur every step is cusped by its own positions, and none is left out when any of them cusps. A
 * triangle without area in a step has its normal of the nearest step there: it is seen between.
 * `start` and `corners` list the corners of each vertex. They only depend on the triangles: built
 * here when empty, and kept by the caller until the topology changes.
 * Waits for other threads: call it in isolate_task() while holding the scene lock.
 * Compares the triangles around a vertex, not across edges, like Houdini's vertex normals. */
inline bool add_cusped_normals(Mesh *geom,
                               const float cusp_degrees,
                               std::vector<int> &start,
                               std::vector<int> &corners)
{
  const array<int> &tris = geom->get_triangles();
  const Attribute *attr_P = geom->attributes.find(ATTR_STD_POSITION);
  if (!attr_P || tris.empty()) {
    return false;
  }
  const int num_steps = mesh_normal_steps(*geom);
  const size_t num_tris = tris.size() / 3;
  const size_t num_verts = geom->num_verts();

  const blocked_range<size_t> all_tris(0, num_tris, 4096);
  const blocked_range<size_t> all_corners(0, tris.size(), 4096);

  const auto triangle_normal = [&](const int step, const size_t t) {
    const packed_float3 *verts = attr_P->data<packed_float3>(step);
    const float3 P0 = float3(verts[tris[t * 3]]);
    const float3 n = cross(float3(verts[tris[t * 3 + 1]]) - P0,
                           float3(verts[tris[t * 3 + 2]]) - P0);
    /* Degenerate triangles neither cusp nor contribute. */
    return len_squared(n) > 1e-24f ? normalize(n) : zero_float3();
  };
  /* The triangle normals of one step, made again when needed: all steps take too much memory. Not
   * std::vector, whose zero fill on one thread lets the worker threads go to sleep. */
  array<float3> tri_N(num_tris);
  int tri_N_step = -1;
  const auto use_step = [&](const int step) {
    if (tri_N_step != step) {
      parallel_for(all_tris, [&](const blocked_range<size_t> &range) {
        for (size_t t = range.begin(); t != range.end(); ++t) {
          tri_N[t] = triangle_normal(step, t);
        }
      });
      tri_N_step = step;
    }
  };

  /* The corners of each vertex. */
  if (start.empty()) {
    start.assign(num_verts + 1, 0);
    for (const int v : tris) {
      start[v + 1]++;
    }
    for (size_t v = 0; v < num_verts; ++v) {
      start[v + 1] += start[v];
    }
    std::vector<int> fill(start.begin(), start.end() - 1);
    corners.resize(tris.size());
    for (size_t c = 0; c < tris.size(); ++c) {
      corners[fill[tris[c]]++] = int(c);
    }
  }

  const float cos_cusp = cosf(cusp_degrees * (M_PI_F / 180.0f));
  const auto inside = [&](const float3 &a, const float3 &b) {
    return is_zero(a) || is_zero(b) || dot(a, b) >= cos_cusp;
  };
  std::atomic<bool> cusped = false;
  for (int step = 0; step < num_steps && !cusped; ++step) {
    use_step(step);
    parallel_for(all_corners, [&](const blocked_range<size_t> &range) {
      for (size_t c = range.begin(); c != range.end() && !cusped; ++c) {
        const int v = tris[c];
        for (int k = start[v]; k < start[v + 1]; ++k) {
          if (!inside(tri_N[c / 3], tri_N[corners[k] / 3])) {
            cusped = true;
            return;
          }
        }
      }
    });
  }
  if (!cusped) {
    return false;
  }

  /* The normal of a triangle at the nearest step where it has an area, else 0. */
  const auto nearest_normal = [&](const int time_step, const size_t t) {
    const int towards_center = time_step < num_steps / 2 ? 1 : -1;
    for (int distance = 1; distance < num_steps; ++distance) {
      for (const int other :
           {time_step + distance * towards_center, time_step - distance * towards_center})
      {
        if (other >= 0 && other < num_steps) {
          const float3 n = triangle_normal(attr_P->time_step_to_attr_step(other, num_steps), t);
          if (!is_zero(n)) {
            return n;
          }
        }
      }
    }
    return zero_float3();
  };

  Attribute *attr_N = add_normal_attribute(geom, ATTR_STD_CORNER_NORMAL, num_steps);
  array<float> corner_angle(tris.size());
  for (int time_step = 0; time_step < num_steps; ++time_step) {
    const int step = attr_P->time_step_to_attr_step(time_step, num_steps);
    const packed_float3 *verts = attr_P->data<packed_float3>(step);
    use_step(step);
    /* The angle of each corner, the weight of its triangle's normal at the vertex. */
    parallel_for(all_corners, [&](const blocked_range<size_t> &range) {
      for (size_t c = range.begin(); c != range.end(); ++c) {
        const size_t t = c / 3 * 3;
        const float3 P = float3(verts[tris[c]]);
        const float3 a = float3(verts[tris[t + (c - t + 1) % 3]]) - P;
        const float3 b = float3(verts[tris[t + (c - t + 2) % 3]]) - P;
        corner_angle[c] = precise_angle(safe_normalize(a), safe_normalize(b));
      }
    });
    packed_normal *const N = attr_N->data_for_write<packed_normal>(step);
    parallel_for(all_corners, [&](const blocked_range<size_t> &range) {
      for (size_t c = range.begin(); c != range.end(); ++c) {
        const float3 own = is_zero(tri_N[c / 3]) ? nearest_normal(time_step, c / 3) : tri_N[c / 3];
        const int v = tris[c];
        float3 n = zero_float3();
        for (int k = start[v]; k < start[v + 1]; ++k) {
          const float3 other = tri_N[corners[k] / 3];
          if (!is_zero(own) && dot(own, other) >= cos_cusp) {
            n += corner_angle[corners[k]] * other;
          }
        }
        /* Triangles without area in all steps (never hit) still need a unit normal. */
        N[c] = packed_normal(!is_zero(n)   ? normalize(n) :
                             !is_zero(own) ? own :
                                             make_float3(0, 0, 1));
      }
    });
  }
  return true;
}

CCL_NAMESPACE_END
