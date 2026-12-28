/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "graph/node.h"

/* included as Object::set_particle_system defined through NODE_SOCKET_API does
 * not select the right Node::set overload as it does not know that ParticleSystem
 * is a Node */
#include "scene/geometry.h"
#include "scene/particles.h"
#include "scene/scene.h"

#include "util/array.h"
#include "util/boundbox.h"
#include "util/param.h"
#include "util/transform.h"
#include "util/types.h"
#include "util/vector.h"

#include <atomic>

CCL_NAMESPACE_BEGIN

class Device;
class DeviceScene;
class Geometry;
class ParticleSystem;
class Progress;
class Scene;
struct Transform;
struct UpdateObjectTransformState;
class ObjectManager;

/* Object */

class Object : public Node {
 public:
  NODE_DECLARE

  NODE_SOCKET_API(Geometry *, geometry)
  /* Use base API because we need custom setter for tfm. */
  NODE_SOCKET_API_BASE(Transform, tfm, "tfm")
  BoundBox bounds;
  NODE_SOCKET_API(uint, random_id)
  NODE_SOCKET_API(int, pass_id)
  NODE_SOCKET_API(float3, color)
  NODE_SOCKET_API(float, alpha)
  NODE_SOCKET_API(ustring, asset_name)
  /* Names in the Cryptomatte passes instead of the name and asset_name, empty for those. */
  NODE_SOCKET_API(ustring, cryptomatte_name)
  NODE_SOCKET_API(ustring, cryptomatte_asset)
  vector<ParamValue> attributes;
  NODE_SOCKET_API(uint, visibility)
  NODE_SOCKET_API_ARRAY(array<Transform>, motion)
  NODE_SOCKET_API(bool, hide_on_missing_motion)
  NODE_SOCKET_API(bool, use_holdout)
  NODE_SOCKET_API(bool, is_shadow_catcher)
  NODE_SOCKET_API(float, shadow_terminator_shading_offset)
  NODE_SOCKET_API(float, shadow_terminator_geometry_offset)

  NODE_SOCKET_API(bool, is_caustics_caster)
  NODE_SOCKET_API(bool, is_caustics_receiver)

  NODE_SOCKET_API(bool, is_bake_target)

  /* The emission is a light's: the visible lights pass gets it instead of the emission pass. */
  NODE_SOCKET_API(bool, is_geometry_light)

  NODE_SOCKET_API(float3, dupli_generated)
  NODE_SOCKET_API(float2, dupli_uv)

  NODE_SOCKET_API(ParticleSystem *, particle_system);
  NODE_SOCKET_API(int, particle_index);

  NODE_SOCKET_API(float, ao_distance)

  /* Nested dielectric priority, overriding the one of the shaders when 0 or more. */
  NODE_SOCKET_API(int, dielectric_priority)
  NODE_SOCKET_API(int, face_culling)

  /* Shadow color of a light or of a geometry light's emissive mesh: what an occluded light still
   * contributes, L * (T + (1 - T) * color) with T the shadow transmission. Black (default) is a
   * regular shadow, white none. */
  NODE_SOCKET_API(float3, shadow_color)

  NODE_SOCKET_API(ustring, lightgroup)
  NODE_SOCKET_API(uint, receiver_light_set)
  /* Bit i: receives the light filters linked to filter link category i (KernelObject). */
  NODE_SOCKET_API(uint, filter_link_bits)
  NODE_SOCKET_API(uint64_t, light_set_membership)
  NODE_SOCKET_API(uint, blocker_shadow_set)
  NODE_SOCKET_API(uint64_t, shadow_set_membership)

  /* Trace sets (Karma): bit i set = member of set i, bit 31 reserved. Local queries with a trace
   * set mask (AO, Raycast) see the members of the set instead of only the object itself; Bevel,
   * and random walk subsurface with the object's SSS trace set, see the members as well as the
   * object itself. 0 = none. Only the CPU (Embree) and OptiX kernels use them; other devices and
   * a CPU on BVH2 keep the old local queries. */
  NODE_SOCKET_API(uint, trace_set_membership)
  NODE_SOCKET_API(uint, sss_trace_set)

  /* Instance array: when not empty, the object is instance_tfm.size() instances ("rows") of its
   * geometry, row k with device index index + k and transform instance_tfm[k] (tfm and motion are
   * not used), sharing all other sockets. Only for the Embree and OptiX BVH layouts, without
   * motion and volumes. Per row: random_id is hash_uint2(random_id, k), and color and alpha are
   * instance_color[k] and instance_alpha[k] when not empty. */
  NODE_SOCKET_API_ARRAY(array<Transform>, instance_tfm)
  NODE_SOCKET_API_ARRAY(array<packed_float3>, instance_color)
  NODE_SOCKET_API_ARRAY(array<float>, instance_alpha)

  /* Object attributes with a value per row, like attributes (same update rules). values holds
   * num_rows() values of type: TypeFloat, TypeFloat2, a 3 float type, TypeFloat4 or TypeRGBA. With
   * motion, `steps` values per row instead, one after the other and the center one first, for the
   * motion steps of the geometry. An entry of attributes can have such values too. */
  struct InstanceAttribute {
    ustring name;
    TypeDesc type;
    array<float> values;
    int steps = 1;
  };
  vector<InstanceAttribute> instance_attributes;

  /* Set during device update. */
  bool intersects_volume;
  /* Set during device update: the object has SD_OBJECT_GSPLAT_PEEL. */
  bool gsplat_peel = false;

  /* Specifies the position of the object in scene->objects and
   * in the device vectors. Gets set in device_update. */
  int index = -1;
  /* Position of the object's KernelObject record in the device objects table, shared by all rows
   * (CYCLES_OBJECT_CLASSES=0: one record per row from here on). Set in device_update. */
  int class_index = -1;

  /* Unique value set whenever the object manager writes a modified object (never 0 after the
   * first write), so a device can tell which objects changed since it last read them. */
  uint64_t update_generation = 0;

  Object();
  ~Object() override;

  void tag_update(Scene *scene);

  void compute_bounds(bool motion_blur);
  void apply_transform(bool apply_to_motion);

  /* Convert between normalized -1..1 motion time and index
   * in the motion array. */
  bool use_motion() const;
  float motion_time(const int step) const;
  int motion_step(const float time) const;
  void update_motion(Scene::MotionType need_motion);

  /* Maximum number of motion steps supported (due to Embree). */
  static const uint MAX_MOTION_STEPS = 129;

  /* Check whether object is traceable and it worth adding it to
   * kernel scene.
   */
  bool is_traceable() const;

  /* Combine object's visibility with all possible internal run-time
   * determined flags which denotes trace-time visibility.
   */
  uint visibility_for_tracing() const;

  /* Returns the index that is used in the kernel for this object. */
  int get_device_index() const;
  /* Device index of row k of an instance array (k = 0 for other objects). */
  int get_device_index(const size_t k) const
  {
    return index + int(k);
  }

  bool is_instance_array() const
  {
    return !instance_tfm.empty();
  }
  /* Number of kernel objects (rows), 1 unless an instance array. */
  size_t num_rows() const
  {
    return instance_tfm.empty() ? 1 : instance_tfm.size();
  }

  /* Compute step size from attributes, shaders, transforms. */
  float compute_volume_step_size(Progress &progress) const;

  /* Check whether this object can be used as light-emissive. */
  bool usable_as_light() const;

  /* Check whether the object participates in light or shadow linking, either as a receiver/blocker
   * or emitter. */
  bool has_light_linking() const;
  bool has_shadow_linking() const;

  /* Transform of some object types need to be modified to prevent render issues. */
  void adjust_volume_tfm(Transform &tfm);
  void set_tfm(Transform tfm);
  bool tfm_equals(Transform tfm);
  void set_motion_tfm(Transform tfm, const int step_index);

 protected:
  /* Reference to the attribute map with object attributes,
   * or 0 if none. Set in update_svm_attributes. */
  size_t attr_map_offset;

  /* Instance array: instance_tfm of the previous device update, for the rows' motion in the
   * interactive motion pass (like motion[0] of other objects). Empty in other modes. */
  array<Transform> instance_tfm_prev;

  friend class ObjectManager;
  friend class GeometryManager;
};

/* Object Manager */

class ObjectManager {
  /* Parallel sync can set this from multiple threads. */
  std::atomic<uint32_t> update_flags;
  /* Number of kernel objects, set in device_update. */
  size_t num_object_rows = 0;
  /* Number of KernelObject records (object table size), set in device_update. */
  size_t num_object_classes = 0;
  bool have_instance_arrays = false;

 public:
  enum : uint32_t {
    PARTICLE_MODIFIED = (1 << 0),
    GEOMETRY_MANAGER = (1 << 1),
    MOTION_BLUR_MODIFIED = (1 << 2),
    OBJECT_ADDED = (1 << 3),
    OBJECT_REMOVED = (1 << 4),
    OBJECT_MODIFIED = (1 << 5),
    HOLDOUT_MODIFIED = (1 << 6),
    TRANSFORM_MODIFIED = (1 << 7),
    VISIBILITY_MODIFIED = (1 << 8),
    /* Integrator::use_gsplat_peeling changed: SD_OBJECT_GSPLAT_PEEL of every splat object. */
    GSPLAT_PEEL_MODIFIED = (1 << 9),

    /* tag everything in the manager for an update */
    UPDATE_ALL = ~0u,

    UPDATE_NONE = 0u,
  };

  bool need_flags_update;

  /* State of the last complete object table write, used to write and copy only the modified
   * objects when nothing else the table depends on changed. */
  bool object_table_complete = false;
  bool object_indices_changed = false;
  int object_table_need_motion = -1;
  map<ustring, int> object_table_lightgroups;
  /* CYCLES_VERIFY_OBJECT_TABLE: a partial write is compared with a full rewrite at the end of the
   * scene update (see verify_object_table). */
  bool object_table_verify_pending = false;
  bool object_table_force_full = false;
  /* Device copies of a full object table write still to be made (UPLOAD_* bits), see
   * device_upload_row_tables. Kept until made, also over a cancelled scene update. */
  enum : uint32_t { UPLOAD_ROWS = 1, UPLOAD_MOTION_PASS = 2, UPLOAD_MOTION = 4 };
  uint32_t pending_row_uploads = 0;

  /* Copy the per row tables of the last full object table write (object_rows and the motion
   * tables) to the device. With instance arrays they are the largest object tables, so the scene
   * update makes this copy after the scene BVH build, unless a shader kernel needs them earlier.
   * CYCLES_DEFER_OBJECT_UPLOAD=0 copies them in device_update_transforms as before. */
  void device_upload_row_tables(DeviceScene *dscene);

  /* Verification only, after the object flags of a scene update: when the object table was
   * written partially, rewrite every object and report any difference as a scene update error. */
  void verify_object_table(Device *device, DeviceScene *dscene, Scene *scene, Progress &progress);

  ObjectManager();
  ~ObjectManager();

  void update_interactive_motion(Scene *scene);

  void device_update(Device *device, DeviceScene *dscene, Scene *scene, Progress &progress);
  void device_update_transforms(DeviceScene *dscene, Scene *scene, Progress &progress);
  void device_update_prim_offsets(Device *device, DeviceScene *dscene, Scene *scene);

  void device_update_flags(Device *device,
                           DeviceScene *dscene,
                           Scene *scene,
                           Progress &progress,
                           bool bounds_valid = true);
  void device_update_geom_offsets(Device *device, DeviceScene *dscene, Scene *scene);

  void device_free(Device *device, DeviceScene *dscene, bool force_free);

  /* notify_geometry false: the change concerns light objects only, which are not in any
   * acceleration structure, so the geometry manager is not tagged. */
  void tag_update(Scene *scene, const uint32_t flag, const bool notify_geometry = true);

  bool need_update() const;

  /* Size of the per kernel object tables (sum of Object::num_rows()), valid after device_update.
   * Equals the object count when no object is an instance array. */
  size_t get_num_object_rows() const
  {
    return num_object_rows;
  }
  bool get_have_instance_arrays() const
  {
    return have_instance_arrays;
  }
  /* The object of a kernel object index (row), nullptr if out of range. */
  static Object *object_for_row(Scene *scene, const int row);

  void apply_static_transforms(DeviceScene *dscene, Scene *scene, Progress &progress);

  string get_cryptomatte_objects(Scene *scene);
  string get_cryptomatte_assets(Scene *scene);

 protected:
  void device_update_object_transform(UpdateObjectTransformState *state,
                                      Object *ob,
                                      bool update_all,
                                      const Scene *scene);
  void device_update_object_transform_task(UpdateObjectTransformState *state);
  bool device_update_object_transform_pop_work(UpdateObjectTransformState *state,
                                               int *start_index,
                                               int *num_objects);
};

CCL_NAMESPACE_END
