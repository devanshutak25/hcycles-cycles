/* SPDX-FileCopyrightText: 2025 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "bvh/octree.h"

#include "scene/object.h"
#include "scene/shader_nodes.h"
#include "scene/volume.h"

#include "integrator/shader_eval.h"

#include "util/image_metadata.h"
#include "util/log.h"
#include "util/nanovdb.h"
#include "util/progress.h"

#ifdef WITH_OPENVDB
#  include <openvdb/tools/FindActiveValues.h>
#endif

#include <fstream>

CCL_NAMESPACE_BEGIN

__forceinline int Octree::flatten_index(int x, int y, int z) const
{
  return x + resolution_ * (y + z * resolution_);
}

Extrema<float> Octree::get_extrema(const int3 index_min, const int3 index_max) const
{
  const blocked_range3d<int> range(
      index_min.x, index_max.x, 32, index_min.y, index_max.y, 32, index_min.z, index_max.z, 32);

  const Extrema<float> identity = {FLT_MAX, -FLT_MAX};

  auto reduction_func = [&](const blocked_range3d<int> &r, Extrema<float> init) -> Extrema<float> {
    for (int z = r.cols().begin(); z < r.cols().end(); ++z) {
      for (int y = r.rows().begin(); y < r.rows().end(); ++y) {
        for (int x = r.pages().begin(); x < r.pages().end(); ++x) {
          init = merge(init, sigmas_[flatten_index(x, y, z)]);
        }
      }
    }
    return init;
  };

  auto join_func = [](Extrema<float> a, Extrema<float> b) -> Extrema<float> {
    return merge(a, b);
  };

  return parallel_reduce(range, identity, reduction_func, join_func);
}

__forceinline float3 Octree::position_to_index(const float3 p) const
{
  return (p - bbox_min) * position_to_index_scale_;
}

int3 Octree::position_to_floor_index(const float3 p) const
{
  const float3 index = round(position_to_index(p));
  return clamp(make_int3(int(index.x), int(index.y), int(index.z)), 0, resolution_ - 1);
}

int3 Octree::position_to_ceil_index(const float3 p) const
{
  if (any_zero(position_to_index_scale_)) {
    /* Octree with degenerate shape, force max index. */
    return make_int3(resolution_);
  }
  const float3 index = round(position_to_index(p));
  return clamp(make_int3(int(index.x), int(index.y), int(index.z)), 1, resolution_);
}

__forceinline float3 Octree::index_to_position(int x, int y, int z) const
{
  return bbox_min + make_float3(x, y, z) * index_to_position_scale_;
}

__forceinline float3 Octree::voxel_size() const
{
  return index_to_position_scale_;
}

bool Octree::should_split(std::shared_ptr<OctreeNode> &node) const
{
  const int3 index_min = position_to_floor_index(node->bbox.min);
  const int3 index_max = position_to_ceil_index(node->bbox.max);
  node->sigma = get_extrema(index_min, index_max);

  const float3 bbox_size = node->bbox.size();
  if (any_zero(bbox_size)) {
    /* Octree with degenerate shape, can happen for implicit volume. */
    return false;
  }

  /* The threshold is set so that ideally only one sample needs to be taken per node. Value taken
   * from "Volume Rendering for Pixar's Elemental". */
  return (node->sigma.range() * len(bbox_size) * scale_ > 1.442f &&
          node->depth < VOLUME_OCTREE_MAX_DEPTH);
}

#ifdef WITH_OPENVDB
/* Check if a interior mask grid intersects with a bounding box defined by `p_min` and `p_max`. */
static bool vdb_voxel_intersect(const float3 p_min,
                                const float3 p_max,
                                openvdb::BoolGrid::ConstPtr &grid,
                                const openvdb::tools::FindActiveValues<openvdb::BoolTree> &find)
{
  if (grid->empty()) {
    /* Non-mesh volume or open mesh. */
    return true;
  }

  const openvdb::math::CoordBBox coord_bbox(
      openvdb::Coord::floor(grid->worldToIndex({p_min.x, p_min.y, p_min.z})),
      openvdb::Coord::ceil(grid->worldToIndex({p_max.x, p_max.y, p_max.z})));

  /* Check if the bounding box lies inside or partially overlaps the mesh.
   * For interior mask grids, all the interior voxels are active. */
  return find.anyActiveValues(coord_bbox, true);
}
#endif

/* Fill in coordinates for shading the volume density. */
static void fill_shader_input(device_vector<KernelShaderEvalInput> &d_input,
                              const Octree *octree,
                              const Object *object,
                              const Shader *shader,
#ifdef WITH_OPENVDB
                              openvdb::BoolGrid::ConstPtr &interior_mask,
#endif
                              const int resolution)
{
  const int object_id = object->get_device_index();
  const uint shader_id = shader->id;

  KernelShaderEvalInput *d_input_data = d_input.data();

  const float3 voxel_size = octree->voxel_size();
  /* Dilate the voxel in case we miss features at the boundary. */
  const float3 pad = 0.2f * voxel_size;
  const float3 padded_size = voxel_size + pad * 2.0f;

  const blocked_range3d<int> range(0, resolution, 8, 0, resolution, 8, 0, resolution, 8);
  parallel_for(range, [&](const blocked_range3d<int> &r) {
#ifdef WITH_OPENVDB
    /* One accessor per thread is important for cached access. */
    const auto find = openvdb::tools::FindActiveValues(interior_mask->tree());
#endif

    for (int z = r.cols().begin(); z < r.cols().end(); ++z) {
      for (int y = r.rows().begin(); y < r.rows().end(); ++y) {
        for (int x = r.pages().begin(); x < r.pages().end(); ++x) {
          const int offset = octree->flatten_index(x, y, z);
          const float3 p = octree->index_to_position(x, y, z);

#ifdef WITH_OPENVDB
          /* Zero density for cells outside of the mesh. */
          if (!vdb_voxel_intersect(p, p + voxel_size, interior_mask, find)) {
            d_input_data[offset * 2].object = OBJECT_NONE;
            d_input_data[offset * 2 + 1].object = SHADER_NONE;
            continue;
          }
#endif

          KernelShaderEvalInput in;
          in.object = object_id;
          in.prim = __float_as_int(p.x - pad.x);
          in.u = p.y - pad.y;
          in.v = p.z - pad.z;
          d_input_data[offset * 2] = in;

          in.object = shader_id;
          in.prim = __float_as_int(padded_size.x);
          in.u = padded_size.y;
          in.v = padded_size.z;
          d_input_data[offset * 2 + 1] = in;
        }
      }
    }
  });
}

/* Read back the volume density. */
static void read_shader_output(const device_vector<float> &d_output,
                               const Octree *octree,
                               const int num_channels,
                               const int resolution,
                               vector<Extrema<float>> &sigmas)
{
  const float *d_output_data = d_output.data();
  const blocked_range3d<int> range(0, resolution, 32, 0, resolution, 32, 0, resolution, 32);

  parallel_for(range, [&](const blocked_range3d<int> &r) {
    for (int z = r.cols().begin(); z < r.cols().end(); ++z) {
      for (int y = r.rows().begin(); y < r.rows().end(); ++y) {
        for (int x = r.pages().begin(); x < r.pages().end(); ++x) {
          const int index = octree->flatten_index(x, y, z);
          sigmas[index].min = d_output_data[index * num_channels + 0];
          sigmas[index].max = d_output_data[index * num_channels + 1];
        }
      }
    }
  });
}

#if defined(WITH_NANOVDB) && \
    (NANOVDB_MAJOR_VERSION_NUMBER > 32 || \
     (NANOVDB_MAJOR_VERSION_NUMBER == 32 && NANOVDB_MINOR_VERSION_NUMBER >= 6))
#  define CCL_VOLUME_GRID_BOUNDS

/* Visit the stored values, including inactive voxels and constant tiles. The converter disables
 * NanoVDB statistics, so leaf.maximum() is not reliable. Use small blocks to limit the spread
 * of a peak across thin cloud layers. No dense copy or per-cell VDB lookups. */
template<typename Node, typename Emit>
static void visit_density_blocks(const Node &node, const Emit &emit, Progress &progress)
{
  if constexpr (Node::LEVEL == 0) {
    static_assert(Node::DIM == 8);
    const auto origin = node.origin();
    for (int x = 0; x < 8; x += 4) {
      for (int y = 0; y < 8; y += 4) {
        for (int z = 0; z < 8; z += 4) {
          float peak = 0.0f;
          for (int i = x; i < x + 4; ++i) {
            for (int j = y; j < y + 4; ++j) {
              for (int k = z; k < z + 4; ++k) {
                peak = max(peak, node.getValue(uint32_t(64 * i + 8 * j + k)));
              }
            }
          }
          if (peak > 0.0f) {
            emit(make_float3(origin[0] + x, origin[1] + y, origin[2] + z), 4, peak);
          }
        }
      }
    }
  }
  else {
    for (auto tile = node.cbeginValueAll(); tile; ++tile) {
      if (*tile > 0.0f) {
        const auto p = tile.getOrigin();
        emit(make_float3(p[0], p[1], p[2]), Node::ChildNodeType::DIM, *tile);
      }
    }
    for (auto child = node.cbeginChild(); child; ++child) {
      if constexpr (Node::LEVEL > 1) {
        if (progress.get_cancel()) {
          return;
        }
      }
      visit_density_blocks(*child, emit, progress);
    }
  }
}

static void bound_grid_density(const Shader *shader,
                               const ImageHandle &handle,
                               const Transform &to_index,
                               const float3 bbox_min,
                               const float3 cell_size,
                               const int resolution,
                               Progress &progress,
                               vector<Extrema<float>> &sigmas)
{
  const char *mode = getenv("CYCLES_VOLUME_GRID_BOUNDS");
  if (!mode || string(mode) != "1" || any_zero(cell_size) || !shader->graph ||
      shader->get_volume_interpolation_method() != VOLUME_INTERPOLATION_LINEAR)
  {
    return;
  }
  /* Only a single constant Principled Volume with unit-bounded color. Its extinction is
   * at most Density * density_grid after the bake divides out object_volume_density. */
  ShaderOutput *link = shader->graph->output()->input("Volume")->link;
  if (!link || link->parent->type != PrincipledVolumeNode::get_node_type()) {
    return;
  }
  auto *node = static_cast<PrincipledVolumeNode *>(link->parent);
  for (const auto *input : node->inputs) {
    if (input->link) {
      return;
    }
  }
  if (node->get_density_attribute() != ustring("density") ||
      !node->get_color_attribute().empty() || !(node->get_density() > 0.0f) ||
      reduce_max(node->get_color()) > 1.0f || reduce_min(node->get_color()) < 0.0f ||
      node->get_emission_strength() > 0.0f || node->get_blackbody_intensity() > 0.0f)
  {
    return;
  }
  device_image *image = handle.vdb_image_memory();
  if (!image || !image->host_pointer || image->info.data_type == IMAGE_DATA_TYPE_NANOVDB_EMPTY ||
      !is_nanovdb_type(image->info.data_type))
  {
    return;
  }
  nanovdb::GridHandle grid(
      nanovdb::HostBuffer::createFull(image->memory_size(), image->host_pointer));
  const Transform to_cell = transform_scale(one_float3() / cell_size) *
                            transform_translate(-bbox_min) * transform_inverse(to_index);
  /* A voxel at i contributes over [i-1,i+1] for both linear and stochastic linear filtering.
   * Transform the whole support box, including rotations, reflections and shear. */
  const float3 extent = fabs(transform_direction(&to_cell, make_float3(1, 0, 0))) +
                        fabs(transform_direction(&to_cell, make_float3(0, 1, 0))) +
                        fabs(transform_direction(&to_cell, make_float3(0, 0, 1)));
  if (!isfinite_safe(extent) || any_zero(extent)) {
    return;
  }
  const float density_scale = node->get_density() * 1.00001f;
  size_t raised = 0, recovered = 0;
  auto emit = [&](const float3 origin, const int width, const float peak) {
    const float3 center = transform_point(&to_cell, origin + make_float3(0.5f * (width - 1)));
    const float3 radius = extent * (0.5f * (width + 1)) + make_float3(0.001f);
    const float3 limit = make_float3(float(resolution));
    const int3 lo = make_int3(clamp(floor(center - radius), zero_float3(), limit));
    const int3 hi = make_int3(clamp(ceil(center + radius), zero_float3(), limit));
    const float upper = peak * density_scale;
    for (int z = lo.z; z < hi.z; ++z) {
      for (int y = lo.y; y < hi.y; ++y) {
        for (int x = lo.x; x < hi.x; ++x) {
          auto &sigma = sigmas[x + resolution * (y + resolution * z)];
          sigma.min = 0.0f;
          if (upper > sigma.max) {
            recovered += sigma.max == 0.0f;
            ++raised;
            sigma.max = upper;
          }
        }
      }
    }
  };
  auto visit = [&](const auto *data) {
    if (!data || data->tree().background() != 0.0f) {
      return false;
    }
    /* Limit the scan to roughly a billion stored leaf voxels per octree. */
    if (data->tree().nodeCount(0) > 2000000) {
      LOG_INFO_IMPORTANT << "Volume grid bounds skipped: more than two million leaves";
      return false;
    }
    visit_density_blocks(data->tree().root(), emit, progress);
    return true;
  };
  if (visit(grid.grid<float>()) || visit(grid.grid<nanovdb::Fp16>()) ||
      visit(grid.grid<nanovdb::FpN>()))
  {
    LOG_INFO_IMPORTANT << "Volume grid bounds: " << recovered << " zero cells raised, " << raised
                       << " maximum updates";
  }
}
#endif

/* A thin edge of a wide density grid can fall between all 16 bake samples. In particular,
 * scaling the sampled majorant cannot recover a zero. Include the neighboring estimates along
 * under-resolved axes before reducing the tree, so parents and leaves see the same bounds.
 * This remains an estimate: isolated features missed by the entire neighborhood can be lost. */
static void expand_density_extrema(const Object *object,
                                   const Shader *shader,
                                   const float3 bbox_min,
                                   Progress &progress,
                                   const int resolution,
                                   const float3 cell_size,
                                   vector<Extrema<float>> &sigmas)
{
  const Geometry *geometry = object->get_geometry();
  if (resolution == 1 || !geometry->is_volume()) {
    return;
  }
  const Attribute *density = geometry->attributes.find(ATTR_STD_VOLUME_DENSITY);
  if (!density || density->element != ATTR_ELEMENT_VOXEL) {
    return;
  }
  ImageHandle handle = density->data_voxel();
  const ImageMetaData metadata = handle.metadata(progress);
  if (!metadata.nanovdb_byte_size || !metadata.use_transform_3d) {
    return;
  }

  /* The baked positions are already in world space if the transform was applied. */
  const Transform to_index = geometry->transform_applied ?
                                 metadata.transform_3d * transform_inverse(object->get_tfm()) :
                                 metadata.transform_3d;

  /* A separable one-cell dilation. Each line is independent. Save the unmodified previous
   * value to avoid propagating a maximum down the whole line. */
  bool undersampled = false;
  for (int axis = 0, stride = 1; axis < 3; ++axis, stride *= resolution) {
    float3 edge = zero_float3();
    edge[axis] = cell_size[axis];
    /* Only expand where one bake cell spans more than a VDB leaf. */
    if (len(transform_direction(&to_index, edge)) <= 8.0f) {
      continue;
    }
    undersampled = true;
    parallel_for(0, resolution * resolution, [&](int line) {
      int index = (line / stride) * stride * resolution + line % stride;
      Extrema<float> previous = sigmas[index];
      for (int i = 0; i < resolution; ++i, index += stride) {
        const Extrema<float> current = sigmas[index];
        const Extrema<float> next = i + 1 < resolution ? sigmas[index + stride] : current;
        sigmas[index] = merge(merge(previous, current), next);
        previous = current;
      }
    });
  }
#ifdef CCL_VOLUME_GRID_BOUNDS
  if (undersampled && !geometry->attributes.find(ATTR_STD_VOLUME_VELOCITY)) {
    bound_grid_density(shader, handle, to_index, bbox_min, cell_size, resolution, progress, sigmas);
  }
#else
  (void)undersampled;
  (void)shader;
  (void)bbox_min;
#endif
}

void Octree::evaluate_volume_density(Device *device,
                                     Progress &progress,
#ifdef WITH_OPENVDB
                                     openvdb::BoolGrid::ConstPtr &interior_mask,
#endif
                                     const Object *object,
                                     const Shader *shader)
{
  /* For heterogeneous volume, the grid resolution is 2^max_depth in each 3D dimension;
   * for homogeneous volume, only one grid is needed. */
  resolution_ = VolumeManager::is_homogeneous_volume(object, shader) ?
                    1 :
                    power_of_2(VOLUME_OCTREE_MAX_DEPTH);
  index_to_position_scale_ = root_->bbox.size() / float(resolution_);
  position_to_index_scale_ = safe_divide(one_float3(), index_to_position_scale_);

  /* Initialize density field. */
  /* TODO(weizhen): maybe lower the resolution depending on the object size. */
  const int size = resolution_ * resolution_ * resolution_;
  sigmas_.resize(size);
  parallel_for(0, size, [&](int i) { sigmas_[i] = {0.0f, 0.0f}; });

  /* Min and max. */
  const int num_channels = 2;

  /* Need the size of two `KernelShaderEvalInput`s per voxel for evaluating the shader. */
  const int num_inputs = size * 2;

  /* Evaluate shader on device. */
  ShaderEval shader_eval(device, progress);
  shader_eval.eval(
      SHADER_EVAL_VOLUME_DENSITY,
      num_inputs,
      num_channels,
      [&](device_vector<KernelShaderEvalInput> &d_input) {
#ifdef WITH_OPENVDB
        fill_shader_input(d_input, this, object, shader, interior_mask, resolution_);
#else
        fill_shader_input(d_input, this, object, shader, resolution_);
#endif
        return size;
      },
      [&](device_vector<float> &d_output) {
        read_shader_output(d_output, this, num_channels, resolution_, sigmas_);
      });
  if (!progress.get_cancel()) {
    expand_density_extrema(object, shader, bbox_min, progress, resolution_, voxel_size(), sigmas_);
  }
}

float Octree::volume_scale(const Object *object) const
{
  const Geometry *geom = object->get_geometry();
  if (geom->is_volume()) {
    const Volume *volume = static_cast<const Volume *>(geom);
    if (volume->get_object_space()) {
      /* The density changes with object scale, we scale the density accordingly in the final
       * render. */
      if (volume->transform_applied) {
        const float3 unit = normalize(one_float3());
        return 1.0f / len(transform_direction(&object->get_tfm(), unit));
      }
    }
    else {
      /* The density does not change with object scale, we scale the node in the viewport to it's
       * true size. */
      if (!volume->transform_applied) {
        const float3 unit = normalize(one_float3());
        return len(transform_direction(&object->get_tfm(), unit));
      }
    }
  }
  else {
    /* TODO(weizhen): use the maximal scale of all instances. */
    if (!geom->transform_applied) {
      const float3 unit = normalize(one_float3());
      return len(transform_direction(&object->get_tfm(), unit));
    }
  }

  return 1.0f;
}

std::shared_ptr<OctreeInternalNode> Octree::make_internal(std::shared_ptr<OctreeNode> &node)
{
  num_nodes_ += 8;
  auto internal = std::make_shared<OctreeInternalNode>(*node);

  /* Create bounding boxes for children. */
  const float3 center = internal->bbox.center();
  for (int i = 0; i < 8; i++) {
    const float3 t = make_float3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
    const BoundBox bbox(mix(internal->bbox.min, center, t), mix(center, internal->bbox.max, t));
    internal->children_[i] = std::make_shared<OctreeNode>(bbox, internal->depth + 1);
  }

  return internal;
}

void Octree::recursive_build(std::shared_ptr<OctreeNode> &octree_node)
{
  if (!should_split(octree_node)) {
    return;
  }

  /* Make the current node an internal node. */
  auto internal = make_internal(octree_node);

  for (auto &child : internal->children_) {
    task_pool_.push([&] { recursive_build(child); });
  }

  octree_node = internal;
}

void Octree::flatten(KernelOctreeNode *knodes,
                     const int current_index,
                     const std::shared_ptr<OctreeNode> &node,
                     int &child_index) const
{
  KernelOctreeNode &knode = knodes[current_index];
  knode.sigma = node->sigma;

  if (auto internal_ptr = std::dynamic_pointer_cast<OctreeInternalNode>(node)) {
    knode.first_child = child_index;
    child_index += 8;
    /* Loop through all the children and flatten in breadth-first manner, so that children are
     * stored in contiguous indices. */
    for (int i = 0; i < 8; i++) {
      knodes[knode.first_child + i].parent = current_index;
      flatten(knodes, knode.first_child + i, internal_ptr->children_[i], child_index);
    }
  }
  else {
    knode.first_child = -1;
  }
}

void Octree::set_flattened(const bool flattened)
{
  is_flattened_ = flattened;
}

bool Octree::is_flattened() const
{
  return is_flattened_;
}

void Octree::build(Device *device,
                   Progress &progress,
#ifdef WITH_OPENVDB
                   openvdb::BoolGrid::ConstPtr &interior_mask,
#endif
                   const Object *object,
                   const Shader *shader)
{
  const char *name = object->get_asset_name().c_str();
  progress.set_substatus(string_printf("Evaluating density for %s", name));

#ifdef WITH_OPENVDB
  evaluate_volume_density(device, progress, interior_mask, object, shader);
#else
  evaluate_volume_density(device, progress, object, shader);
#endif
  if (progress.get_cancel()) {
    return;
  }

  progress.set_substatus(string_printf("Building octree for %s", name));

  scale_ = volume_scale(object);
  recursive_build(root_);

  task_pool_.wait_work();

  is_built_ = true;
  sigmas_.clear();
}

Octree::Octree(const BoundBox &bbox)
{
  bbox_min = bbox.min;
  root_ = std::make_shared<OctreeNode>(bbox, 0);
  is_built_ = false;
  is_flattened_ = false;
}

bool Octree::is_built() const
{
  return is_built_;
}

int Octree::get_num_nodes() const
{
  return num_nodes_;
}

std::shared_ptr<OctreeNode> Octree::get_root() const
{
  return root_;
}

void OctreeNode::visualize(std::string &str) const
{
  const auto *internal = dynamic_cast<const OctreeInternalNode *>(this);

  if (!internal) {
    /* Skip leaf nodes. */
    return;
  }

  /* Create three orthogonal faces for inner nodes. */
  const float3 mid = bbox.center();
  const float3 max = bbox.max;
  const float3 min = bbox.min;
  const std::string mid_x = to_string(mid.x), mid_y = to_string(mid.y), mid_z = to_string(mid.z),
                    min_x = to_string(min.x), min_y = to_string(min.y), min_z = to_string(min.z),
                    max_x = to_string(max.x), max_y = to_string(max.y), max_z = to_string(max.z);
  // clang-format off
  str += "(" + mid_x + "," + mid_y + "," + min_z + "), "
         "(" + mid_x + "," + mid_y + "," + max_z + "), "
         "(" + mid_x + "," + max_y + "," + max_z + "), "
         "(" + mid_x + "," + max_y + "," + min_z + "), "
         "(" + mid_x + "," + min_y + "," + min_z + "), "
         "(" + mid_x + "," + min_y + "," + max_z + "), ";
  str += "(" + min_x + "," + mid_y + "," + mid_z + "), "
         "(" + max_x + "," + mid_y + "," + mid_z + "), "
         "(" + max_x + "," + mid_y + "," + max_z + "), "
         "(" + min_x + "," + mid_y + "," + max_z + "), "
         "(" + min_x + "," + mid_y + "," + min_z + "), "
         "(" + max_x + "," + mid_y + "," + min_z + "), ";
  str += "(" + mid_x + "," + min_y + "," + mid_z + "), "
         "(" + mid_x + "," + max_y + "," + mid_z + "), "
         "(" + max_x + "," + max_y + "," + mid_z + "), "
         "(" + max_x + "," + min_y + "," + mid_z + "), "
         "(" + min_x + "," + min_y + "," + mid_z + "), "
         "(" + min_x + "," + max_y + "," + mid_z + "), ";
  // clang-format on
  for (const auto &child : internal->children_) {
    child->visualize(str);
  }
}

void Octree::visualize(std::ofstream &file, const std::string object_name) const
{
  std::string str = "vertices = [";
  root_->visualize(str);
  str +=
      "]\nr = range(len(vertices))\n"
      "edges = [(i, i+1 if i%6<5 else i-4) for i in r]\n"
      "mesh = bpy.data.meshes.new('Octree')\n"
      "mesh.from_pydata(vertices, edges, [])\n"
      "mesh.update()\n"
      "obj = bpy.data.objects.new('" +
      object_name +
      "', mesh)\n"
      "octree.objects.link(obj)\n"
      "bpy.context.view_layer.objects.active = obj\n"
      "bpy.ops.object.mode_set(mode='EDIT')\n";
  file << str;

  const float3 center = root_->bbox.center();
  const float3 size = root_->bbox.size() * 0.5f;
  file << "bpy.ops.mesh.primitive_cube_add(location = " << center << ", scale = " << size << ")\n";
  file << "bpy.ops.mesh.delete(type='ONLY_FACE')\n"
          "bpy.ops.object.mode_set(mode='OBJECT')\n"
          "obj.select_set(True)\n";
}

CCL_NAMESPACE_END
