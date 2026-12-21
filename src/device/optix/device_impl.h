/* SPDX-FileCopyrightText: 2019 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2019-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#ifdef WITH_OPTIX

#  include "device/cuda/device_impl.h"
#  include "device/optix/util.h"  // IWYU pragma: keep
#  include "kernel/osl/globals.h"

#  include "util/task.h"

CCL_NAMESPACE_BEGIN

class BVHOptiX;
class Object;
struct KernelParamsOptiX;

/* List of OptiX program groups. */
enum {
  /* Ray generation */
  PG_RGEN_INTERSECT_CLOSEST,
  PG_RGEN_INTERSECT_SHADOW,
  PG_RGEN_INTERSECT_SUBSURFACE,
  PG_RGEN_INTERSECT_VOLUME_STACK,
  PG_RGEN_INTERSECT_DEDICATED_LIGHT,
  PG_RGEN_INTERSECT_MNEE,
  PG_RGEN_SHADE_BACKGROUND,
  PG_RGEN_SHADE_LIGHT_NEE,
  PG_RGEN_SHADE_LIGHT_FORWARD,
  PG_RGEN_SHADE_SURFACE,
  PG_RGEN_SHADE_SURFACE_RAYTRACE,
  PG_RGEN_SHADE_VOLUME,
  PG_RGEN_SHADE_VOLUME_RAY_MARCHING,
  PG_RGEN_SHADE_SHADOW,
  PG_RGEN_SHADE_DEDICATED_LIGHT,
  PG_RGEN_EVAL_DISPLACE,
  PG_RGEN_EVAL_BACKGROUND,
  PG_RGEN_EVAL_CURVE_SHADOW_TRANSPARENCY,
  PG_RGEN_INIT_FROM_CAMERA,
  PG_RGEN_EVAL_VOLUME_DENSITY,

  /* Miss */
  PG_MISS,

  /* Hit */
  PG_HITD, /* Default hit group. */
  PG_HITS, /* __SHADOW_RECORD_ALL__ hit group. */
  PG_HITL, /* __BVH_LOCAL__ hit group (only used for triangles). */
  PG_HITV, /* __VOLUME__ hit group. */
  PG_HITD_MOTION,
  PG_HITS_MOTION,
  PG_HITL_MOTION,
  PG_HITV_MOTION,
  PG_HITD_CURVE_LINEAR,
  PG_HITS_CURVE_LINEAR,
  PG_HITV_CURVE_LINEAR,
  PG_HITL_CURVE_LINEAR,
  PG_HITD_CURVE_LINEAR_MOTION,
  PG_HITS_CURVE_LINEAR_MOTION,
  PG_HITV_CURVE_LINEAR_MOTION,
  PG_HITL_CURVE_LINEAR_MOTION,
  PG_HITD_CURVE_RIBBON,
  PG_HITS_CURVE_RIBBON,
  PG_HITV_CURVE_RIBBON,
  PG_HITL_CURVE_RIBBON,
  PG_HITD_POINTCLOUD,
  PG_HITS_POINTCLOUD,
  PG_HITV_POINTCLOUD,
  PG_HITL_POINTCLOUD,

  /* Callable */
  PG_CALL_SVM_AO,
  PG_CALL_SVM_BEVEL,

  NUM_PROGRAM_GROUPS
};

static const int MISS_PROGRAM_GROUP_OFFSET = PG_MISS;
static const int NUM_MISS_PROGRAM_GROUPS = 1;
static const int HIT_PROGAM_GROUP_OFFSET = PG_HITD;
static const int NUM_HIT_PROGRAM_GROUPS = 24;
static const int CALLABLE_PROGRAM_GROUPS_BASE = PG_CALL_SVM_AO;
static const int NUM_CALLABLE_PROGRAM_GROUPS = 2;

/* List of OptiX pipelines. */
enum { PIP_SHADE, PIP_INTERSECT, NUM_PIPELINES };

/* A single shader binding table entry. */
struct SbtRecord {
  char header[OPTIX_SBT_RECORD_HEADER_SIZE];
};

class OptiXDevice : public CUDADevice {
 public:
  OptixDeviceContext context = nullptr;

  OptixModule optix_module = nullptr;
  OptixModule mnee_module = nullptr;
  OptixModule shader_raytrace_module = nullptr;
  OptixModule builtin_modules[4] = {};
  OptixPipeline pipelines[NUM_PIPELINES] = {};
  OptixProgramGroup groups[NUM_PROGRAM_GROUPS] = {};
  OptixPipelineCompileOptions pipeline_options = {};

#  ifdef WITH_OSL
  OSLGlobals osl_globals;
  vector<OptixModule> osl_modules;
  vector<OptixProgramGroup> osl_groups;
  OptixModule osl_camera_module = nullptr;
  OptixModule osl_shadow_module = nullptr;
  OptixModule osl_shadow_curve_module = nullptr;
  OptixModule osl_volume_module = nullptr;
  device_vector<uint8_t> osl_colorsystem;
#  endif

  device_vector<SbtRecord> sbt_data;
  device_only_memory<KernelParamsOptiX> launch_params;

 private:
  OptixTraversableHandle tlas_handle = 0;
  vector<unique_ptr<device_only_memory<char>>> delayed_free_bvh_memory;
  thread_mutex delayed_free_bvh_mutex;
  /* Serialises acceleration structure builds on this device, see build_optix_bvh. */
  thread_mutex bvh_build_mutex;
  /* Temporary build memory reused by the builds of one update, grown when a build needs more
   * and freed by release_bvh_build_memory(). Only used under bvh_build_mutex. */
  unique_ptr<device_only_memory<char>> bvh_build_temp_mem;

  /* Instances and motion transforms of the last top level build, kept by interactive updates so
   * a following build where only some objects changed rewrites and uploads only theirs. */
  struct TopLevelSlot {
    Object *ob = nullptr;
    OptixTraversableHandle handle = 0;
    uint64_t generation = 0;
    int index = 0;
    size_t rows = 0;
    size_t first_instance = 0;
    size_t motion_transform_offset = SIZE_MAX;
    size_t motion_transform_size = 0;
  };
  struct TopLevelCache {
    const BVHOptiX *owner = nullptr;
    /* False while an update of the buffers or the build after it has not completed. */
    bool complete = false;
    bool motion_blur = false;
    size_t num_instances = 0;
    vector<TopLevelSlot> slots;
    /* Slot of each object of the structure, -1 when it has no instance. */
    vector<int> object_slot;
    unique_ptr<device_vector<OptixInstance>> instances;
    array<uint8_t> motion_host;
    device_ptr motion_pointer = 0;
  };
  unique_ptr<TopLevelCache> tlas_cache;
  /* The top level structure built last, to keep the buffers from its second build on. */
  const BVHOptiX *tlas_last_built = nullptr;
  /* The pipelines allow a top level split into chunks (KERNEL_FEATURE_TOP_LEVEL_SPLIT). */
  bool top_level_split = false;

  OptixTraversableHandle top_level_child_handle(const Object *ob) const;
  size_t top_level_motion_transform_size(const Object *ob) const;
  void assign_top_level_slots(BVHOptiX *bvh_optix, TopLevelCache &cache);
  void fill_top_level_instance(TopLevelCache &cache, size_t slot_index);
  void convert_top_level_motion_handle(TopLevelCache &cache, size_t slot_index);
  bool update_top_level_instances(BVHOptiX *bvh_optix, size_t &rewritten);
  bool verify_top_level_instances(BVHOptiX *bvh_optix, string &difference);
  bool build_top_level_chunks(BVHOptiX *bvh_optix,
                              const TopLevelCache &cache,
                              device_vector<OptixInstance> &roots);
  /* Deepest traversable graph: instance -> BLAS, plus a motion transform and a split level. */
  unsigned int max_traversable_graph_depth() const
  {
    return 2 + (pipeline_options.usesMotionBlur ? 1 : 0) + (top_level_split ? 1 : 0);
  }

 public:
  OptiXDevice(const DeviceInfo &info, Stats &stats, Profiler &profiler, bool headless);
  ~OptiXDevice() override;

  BVHLayoutMask get_bvh_layout_mask(uint64_t kernel_features) const override;

  string compile_kernel_get_common_cflags(uint64_t kernel_features);

  void create_optix_module(TaskPool &pool,
                           OptixModuleCompileOptions &module_options,
                           string &ptx_data,
                           OptixModule &module,
                           OptixResult &failure_reason);

  void cancel() override;

  bool load_kernels(uint64_t kernel_features) override;

  bool load_osl_kernels() override;

  /* free_instances: top level instances the caller does not keep, freed once the build copied
   * them, before the compaction allocates the compacted structure. */
  bool build_optix_bvh(BVHOptiX *bvh,
                       OptixBuildOperation operation,
                       const OptixBuildInput &build_input,
                       uint16_t num_motion_steps,
                       device_vector<OptixInstance> *free_instances = nullptr);

  void build_bvh(BVH *bvh, Progress &progress, bool refit) override;

  void release_bvh(BVH *bvh) override;
  void release_bvh_build_memory() override;
  void free_bvh_memory_delayed();

  void const_copy_to(const char *name, void *host, const size_t size) override;

  void update_launch_params(const size_t offset, void *data, const size_t data_size);

  unique_ptr<DeviceQueue> gpu_queue_create() override;

  OSLGlobals *get_cpu_osl_memory() override;
};

CCL_NAMESPACE_END

#endif /* WITH_OPTIX */
