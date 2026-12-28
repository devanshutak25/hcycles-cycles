/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "scene/object.h"

#include "bvh/params.h"
#include "device/device.h"
#include "kernel/types.h"
#include "scene/camera.h"
#include "scene/curves.h"
#include "scene/hair.h"
#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/mesh.h"
#include "scene/particles.h"
#include "scene/pointcloud.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/stats.h"
#include "scene/volume.h"

#include "util/boundbox_overlap.h"
#include "util/hash.h"
#include "util/log.h"
#include "util/map.h"
#include "util/murmurhash.h"
#include "util/progress.h"
#include "util/set.h"
#include "util/tbb.h"
#include "util/vector.h"

#include "kernel/geom/attribute.h"
#include <algorithm>
#include <atomic>
#include <cstring>

#include <cstdlib>

CCL_NAMESPACE_BEGIN

/* Source of Object::update_generation. Shared by all scenes, so a value is never reused for
 * another object. */
static std::atomic<uint64_t> object_update_generation{0};

/* Global state of object transform update. */

struct UpdateObjectTransformState {
  /* Global state used by device_update_object_transform().
   * Common for both threaded and non-threaded update.
   */

  /* Type of the motion required by the scene settings. */
  Scene::MotionType need_motion;

  /* Mapping from particle system to a index in packed particle array.
   * Only used for read.
   */
  map<ParticleSystem *, int> particle_offset;

  /* Motion offsets for each object. */
  array<uint> motion_offset;

  /* Index of the object's first pair in object_motion_pass, by class index, or
   * OBJECT_MOTION_PASS_NONE. */
  array<uint> motion_pass_offset;

  /* Packed object arrays. Those will be filled in. */
  uint *object_flag;
  uint *object_visibility;
  KernelObject *objects;
  KernelObjectRow *object_rows;
  Transform *object_motion_pass;
  DecomposedTransform *object_motion;

  /* Flags which will be synchronized to Integrator. */
  bool have_motion;
  bool have_curves;
  bool have_points;
  bool have_volumes;
  bool have_gsplat_peel;
  /* Object::gsplat_peel changed for an object: its visibility in the scene BVH changes. */
  bool gsplat_peel_modified;

  /* ** Scheduling queue. ** */
  Scene *scene;

  /* First unused object index in the queue. */
  int queue_start_object;
};

/* Kernel object records: one per Object, shared by the rows of an instance array (the rows only
 * differ in their KernelObjectRow). CYCLES_OBJECT_CLASSES=0 writes one record per row instead, as
 * a reference for the shared layout (same kernel, same images). */
static bool use_object_classes()
{
  static const bool use = [] {
    const char *env = getenv("CYCLES_OBJECT_CLASSES");
    return !(env && env[0] == '0');
  }();
  return use;
}

/* Number of KernelObject records of an object, from Object::class_index on. */
static size_t object_num_classes(const Object *ob)
{
  return use_object_classes() ? 1 : ob->num_rows();
}

/* Object */

NODE_DEFINE(Object)
{
  NodeType *type = NodeType::add("object", create);

  SOCKET_NODE(geometry, "Geometry", Geometry::get_node_base_type());
  SOCKET_TRANSFORM(tfm, "Transform", transform_identity());
  SOCKET_UINT(visibility, "Visibility", PATH_RAY_VISIBILITY_OBJECT_ALL);
  SOCKET_COLOR(color, "Color", zero_float3());
  SOCKET_FLOAT(alpha, "Alpha", 0.0f);
  SOCKET_UINT(random_id, "Random ID", 0);
  SOCKET_INT(pass_id, "Pass ID", 0);
  SOCKET_BOOLEAN(use_holdout, "Use Holdout", false);
  SOCKET_BOOLEAN(hide_on_missing_motion, "Hide on Missing Motion", false);
  SOCKET_POINT(dupli_generated, "Dupli Generated", zero_float3());
  SOCKET_POINT2(dupli_uv, "Dupli UV", zero_float2());
  SOCKET_TRANSFORM_ARRAY(motion, "Motion", array<Transform>());
  SOCKET_FLOAT(shadow_terminator_shading_offset, "Shadow Terminator Shading Offset", 0.0f);
  SOCKET_FLOAT(shadow_terminator_geometry_offset, "Shadow Terminator Geometry Offset", 0.1f);
  SOCKET_STRING(asset_name, "Asset Name", ustring());
  SOCKET_STRING(cryptomatte_name, "Cryptomatte Name", ustring());
  SOCKET_STRING(cryptomatte_asset, "Cryptomatte Asset", ustring());

  SOCKET_BOOLEAN(is_shadow_catcher, "Shadow Catcher", false);

  SOCKET_BOOLEAN(is_caustics_caster, "Cast Shadow Caustics", false);
  SOCKET_BOOLEAN(is_caustics_receiver, "Receive Shadow Caustics", false);

  SOCKET_BOOLEAN(is_bake_target, "Bake Target", false);

  SOCKET_BOOLEAN(is_geometry_light, "Geometry Light", false);

  SOCKET_NODE(particle_system, "Particle System", ParticleSystem::get_node_type());
  SOCKET_INT(particle_index, "Particle Index", 0);

  SOCKET_FLOAT(ao_distance, "AO Distance", 0.0f);

  SOCKET_INT(dielectric_priority, "Dielectric Priority", -1);
  SOCKET_INT(face_culling, "Face Culling", 0);

  SOCKET_COLOR(shadow_color, "Shadow Color", zero_float3());

  SOCKET_STRING(lightgroup, "Light Group", ustring());
  SOCKET_UINT(receiver_light_set, "Light Set Index", 0);
  SOCKET_UINT(filter_link_bits, "Filter Link Bits", 0);
  SOCKET_UINT64(light_set_membership, "Light Set Membership", LIGHT_LINK_MASK_ALL);
  SOCKET_UINT(blocker_shadow_set, "Shadow Set Index", 0);
  SOCKET_UINT64(shadow_set_membership, "Shadow Set Membership", LIGHT_LINK_MASK_ALL);

  SOCKET_UINT(trace_set_membership, "Trace Set Membership", 0);
  SOCKET_UINT(sss_trace_set, "SSS Trace Set", 0);

  SOCKET_TRANSFORM_ARRAY(instance_tfm, "Instance Transforms", array<Transform>());
  SOCKET_COLOR_ARRAY(instance_color, "Instance Colors", array<packed_float3>());
  SOCKET_FLOAT_ARRAY(instance_alpha, "Instance Alphas", array<float>());

  return type;
}

Object::Object() : Node(get_node_type())
{
  particle_system = nullptr;
  particle_index = 0;
  attr_map_offset = 0;
  bounds = BoundBox::empty;
  intersects_volume = false;
}

Object::~Object() = default;

void Object::update_motion(const Scene::MotionType need_motion)
{
  if (!use_motion()) {
    return;
  }

  bool have_motion = false;

  for (size_t i = 0; i < motion.size(); i++) {
    if (motion[i] == transform_empty()) {
      /* Motion passes enabled for interactive denoising should not cause
       * objects in the current frame to become hidden. */
      if (hide_on_missing_motion && need_motion != Scene::MOTION_PASS_INTERACTIVE) {
        /* Hide objects that have no valid previous or next
         * transform, for example particle that stop existing. It
         * would be better to handle this in the kernel and make
         * objects invisible outside certain motion steps. */
        tfm = transform_empty();
        motion.clear();
        return;
      }

      if (have_motion && i == (motion.size() - 1)) {
        /* Remove last motion when it is not actually set. */
        motion.resize(motion.size() - 1);
        return;
      }

      /* Otherwise just copy center motion. */
      motion[i] = tfm;
    }

    /* Test if any of the transforms are actually different. */
    have_motion = have_motion || motion[i] != tfm;
  }

  /* Clear motion array if there is no actual motion. */
  if (!have_motion) {
    motion.clear();
  }
}

void Object::compute_bounds(bool motion_blur)
{
  const BoundBox mbounds = geometry->bounds;

  if (is_instance_array()) {
    /* Union of the rows, which have no motion. */
    bounds = parallel_reduce(
        blocked_range<size_t>(0, instance_tfm.size(), 4096),
        BoundBox(BoundBox::empty),
        [&](const blocked_range<size_t> &r, BoundBox rows_bounds) {
          for (size_t k = r.begin(); k != r.end(); k++) {
            rows_bounds.grow(mbounds.transformed(&instance_tfm[k]));
          }
          return rows_bounds;
        },
        [](BoundBox a, const BoundBox &b) {
          a.grow(b);
          return a;
        });
  }
  else if (motion_blur && use_motion()) {
    array<DecomposedTransform> decomp(motion.size());
    transform_motion_decompose(decomp.data(), motion.data(), motion.size());

    bounds = BoundBox::empty;

    /* TODO: this is really terrible. according to PBRT there is a better
     * way to find this iteratively, but did not find implementation yet
     * or try to implement myself */
    for (float t = 0.0f; t < 1.0f; t += (1.0f / 128.0f)) {
      Transform ttfm;

      transform_motion_array_interpolate(&ttfm, decomp.data(), motion.size(), t);
      bounds.grow(mbounds.transformed(&ttfm));
    }
  }
  else {
    /* No motion blur case. */
    if (geometry->transform_applied) {
      bounds = mbounds;
    }
    else {
      bounds = mbounds.transformed(&tfm);
    }
  }
}

void Object::apply_transform(bool apply_to_motion)
{
  if (!geometry || tfm == transform_identity()) {
    return;
  }

  geometry->apply_transform(tfm, apply_to_motion);

  /* we keep normals pointing in same direction on negative scale, notify
   * geometry about this in it (re)calculates normals */
  if (transform_negative_scale(tfm)) {
    geometry->transform_negative_scaled = true;
  }

  if (bounds.valid()) {
    geometry->compute_bounds();
    compute_bounds(false);
  }

  /* tfm is not reset to identity, all code that uses it needs to check the
   * transform_applied boolean */
}

/* Light objects are not traceable (see is_traceable) and their geometry has no bounds, so a
 * change of a light object needs no acceleration structure, bounds or attribute update: only
 * the object table and the light manager. A static BVH needs the geometry manager anyway: only
 * it sets SD_OBJECT_TRANSFORM_APPLIED again (apply_static_transforms) after the object table
 * rewrote the flags. CYCLES_LIGHT_OBJECT_GEOMETRY_UPDATE=1 tags the geometry manager as before,
 * as a reference. */
static bool light_objects_need_geometry_update(const Scene *scene)
{
  static const bool light_geometry_update = [] {
    const char *str = getenv("CYCLES_LIGHT_OBJECT_GEOMETRY_UPDATE");
    return str && atoi(str) != 0;
  }();
  return scene->params.bvh_type != BVH_TYPE_DYNAMIC || light_geometry_update;
}

void Object::tag_update(Scene *scene)
{
  uint32_t flag = ObjectManager::UPDATE_NONE;

  if (is_modified()) {
    flag |= ObjectManager::OBJECT_MODIFIED;

    if (use_holdout_is_modified()) {
      flag |= ObjectManager::HOLDOUT_MODIFIED;
    }

    /* Camera visibility decides whether a shadow catcher catches, see Scene::is_shadow_catcher. */
    if (is_shadow_catcher_is_modified() || visibility_is_modified()) {
      scene->tag_shadow_catcher_modified();
      flag |= ObjectManager::VISIBILITY_MODIFIED;
    }
  }

  if (geometry) {
    if (tfm_is_modified() || motion_is_modified() || instance_tfm_is_modified()) {
      flag |= ObjectManager::TRANSFORM_MODIFIED;
      if (geometry->has_volume) {
        scene->volume_manager->tag_update({this}, flag);
      }
    }

    if (visibility_is_modified()) {
      flag |= ObjectManager::VISIBILITY_MODIFIED;
    }

    for (Node *node : geometry->get_used_shaders()) {
      Shader *shader = static_cast<Shader *>(node);
      if (shader->emission_sampling != EMISSION_SAMPLING_NONE) {
        scene->light_manager->tag_update(scene,
                                         geometry->is_light() ?
                                             LightManager::LIGHT_MODIFIED :
                                             LightManager::EMISSIVE_MESH_MODIFIED);
      }
    }
  }

  scene->camera->need_flags_update = true;
  /* A new geometry may replace a traceable one, whose BVH instance must go. */
  const bool light_only = geometry && geometry->is_light() && !geometry_is_modified() &&
                          !light_objects_need_geometry_update(scene);
  scene->object_manager->tag_update(scene, flag, !light_only);
}

bool Object::use_motion() const
{
  return (motion.size() > 1);
}

float Object::motion_time(const int step) const
{
  return (use_motion()) ? 2.0f * step / (motion.size() - 1) - 1.0f : 0.0f;
}

int Object::motion_step(const float time) const
{
  if (use_motion()) {
    for (size_t step = 0; step < motion.size(); step++) {
      if (time == motion_time(step)) {
        return step;
      }
    }
  }

  return -1;
}

bool Object::is_traceable() const
{
  /* Not supported for lights yet. */
  if (geometry->is_light()) {
    return false;
  }
  /* Mesh itself can be empty,can skip all such objects. */
  if (!bounds.valid() || bounds.size() == zero_float3()) {
    return false;
  }
  /* TODO(sergey): Check for mesh vertices/curves. visibility flags. */
  return true;
}

uint Object::visibility_for_tracing() const
{
  assert((visibility & ~uint(PATH_RAY_VISIBILITY_OBJECT_ALL)) == 0);
  return SHADOW_CATCHER_OBJECT_VISIBILITY(is_shadow_catcher, visibility);
}

float Object::compute_volume_step_size(Progress &progress) const
{
  if (geometry->is_light()) {
    /* World volume. */
    assert(static_cast<const Light *>(geometry)->is_background_light());
    for (const Node *node : geometry->get_used_shaders()) {
      const Shader *shader = static_cast<const Shader *>(node);
      if (shader->has_volume) {
        return shader->get_volume_step_rate();
      }
    }
    assert(false);
    return FLT_MAX;
  }

  if (!geometry->is_mesh() && !geometry->is_volume()) {
    return FLT_MAX;
  }

  Mesh *mesh = static_cast<Mesh *>(geometry);

  if (!mesh->has_volume) {
    return FLT_MAX;
  }

  /* Compute step rate from shaders. */
  float step_rate = FLT_MAX;

  for (Node *node : mesh->get_used_shaders()) {
    Shader *shader = static_cast<Shader *>(node);
    if (shader->has_volume) {
      if (shader->has_volume_spatial_varying || shader->has_volume_attribute_dependency) {
        step_rate = fminf(shader->get_volume_step_rate(), step_rate);
      }
    }
  }

  if (step_rate == FLT_MAX) {
    return FLT_MAX;
  }

  /* Compute step size from voxel grids. */
  float step_size = FLT_MAX;

  if (geometry->is_volume()) {
    Volume *volume = static_cast<Volume *>(geometry);

    for (Attribute &attr : volume->attributes.attributes) {
      if (attr.element == ATTR_ELEMENT_VOXEL) {
        ImageHandle &handle = attr.data_voxel_for_write();
        const ImageMetaData &metadata = handle.metadata(progress);
        if (metadata.nanovdb_byte_size == 0) {
          continue;
        }

        /* User specified step size. */
        float voxel_step_size = volume->get_step_size();

        if (voxel_step_size == 0.0f) {
          /* Auto detect step size.
           * Step size is transformed from voxel to world space. */
          Transform voxel_tfm = tfm;
          if (metadata.use_transform_3d) {
            voxel_tfm = tfm * transform_inverse(metadata.transform_3d);
          }
          voxel_step_size = reduce_min(fabs(transform_direction(&voxel_tfm, one_float3())));
        }
        else if (volume->get_object_space()) {
          /* User specified step size in object space. */
          const float3 size = make_float3(voxel_step_size, voxel_step_size, voxel_step_size);
          voxel_step_size = reduce_min(fabs(transform_direction(&tfm, size)));
        }

        if (voxel_step_size > 0.0f) {
          step_size = fminf(voxel_step_size, step_size);
        }
      }
    }
  }

  if (step_size == FLT_MAX) {
    /* Fall back to 1/10th of bounds for procedural volumes. */
    assert(bounds.valid());
    step_size = 0.1f * average(bounds.size());
  }

  step_size *= step_rate;

  return step_size;
}

int Object::get_device_index() const
{
  return index;
}

bool Object::usable_as_light() const
{
  Geometry *geom = get_geometry();
  if (!geom->is_mesh() && !geom->is_volume()) {
    return false;
  }
  /* Skip non-traceable objects. */
  if (!is_traceable()) {
    return false;
  }
  /* Skip if we are not visible for BSDFs. */
  if (!(get_visibility() & (PATH_RAY_VISIBILITY_DIFFUSE | PATH_RAY_VISIBILITY_GLOSSY |
                            PATH_RAY_VISIBILITY_TRANSMIT | PATH_RAY_VISIBILITY_VOLUME_SCATTER)))
  {
    return false;
  }
  /* Skip if we have no emission shaders. */
  /* TODO(sergey): Ideally we want to avoid such duplicated loop, since it'll
   * iterate all geometry shaders twice (when counting and when calculating
   * triangle area.
   */
  for (Node *node : geom->get_used_shaders()) {
    Shader *shader = static_cast<Shader *>(node);
    if (shader->emission_sampling != EMISSION_SAMPLING_NONE) {
      return true;
    }
  }
  return false;
}

bool Object::has_light_linking() const
{
  if (get_receiver_light_set()) {
    return true;
  }

  if (get_light_set_membership() != LIGHT_LINK_MASK_ALL) {
    return true;
  }

  /* Light filters linked to objects read the receiver of the light linking state. */
  if (get_filter_link_bits()) {
    return true;
  }

  return false;
}

bool Object::has_shadow_linking() const
{
  if (get_blocker_shadow_set()) {
    return true;
  }

  if (get_shadow_set_membership() != LIGHT_LINK_MASK_ALL) {
    return true;
  }

  return false;
}

void Object::adjust_volume_tfm(Transform &tfm)
{
  if (geometry) {
    if (geometry->is_volume()) {
      /* Slightly offset vertex coordinates to avoid overlapping faces with other volumes or
       * meshes. The proper solution would be to improve intersection in the kernel to support
       * robust handling of multiple overlapping faces or use an all-hit intersection similar to
       * shadows. */
      const uint name_hash = hash_string(name.c_str());
      const float3 offset = transform_direction(&tfm,
                                                make_float3(hash_uint2_to_float(name_hash, 0),
                                                            hash_uint2_to_float(name_hash, 1),
                                                            hash_uint2_to_float(name_hash, 2)) *
                                                    0.001f);
      transform_translate(tfm, offset);
    }
  }
}

void Object::set_tfm(Transform tfm)
{
  adjust_volume_tfm(tfm);
  const SocketType *socket = get_tfm_socket();
  set(*socket, tfm);
}

bool Object::tfm_equals(Transform tfm)
{
  adjust_volume_tfm(tfm);
  return tfm == get_tfm();
}

void Object::set_motion_tfm(Transform tfm, const int step_index)
{
  adjust_volume_tfm(tfm);
  array<Transform> motion = get_motion();
  motion[step_index] = tfm;
  set_motion(motion);
}

/* Object Manager */

ObjectManager::ObjectManager()
{
  update_flags = UPDATE_ALL;
  need_flags_update = true;
}

ObjectManager::~ObjectManager() = default;

void ObjectManager::update_interactive_motion(Scene *scene)
{
  bool update = false;
  /* Motion of light objects only needs no geometry update, see Object::tag_update. */
  bool update_geometry = false;

  parallel_for(blocked_range<size_t>(0, scene->objects.size(), 32),
               [&](const blocked_range<size_t> &r) {
                 for (size_t i = r.begin(); i != r.end(); i++) {
                   Object *ob = scene->objects[i];

                   if (ob->is_instance_array()) {
                     /* The rows moved in this update: write them again with their current
                      * transforms as the previous ones, like motion[0] below. */
                     if (ob->instance_tfm_prev.size() == ob->instance_tfm.size() &&
                         ob->instance_tfm_prev != ob->instance_tfm)
                     {
                       ob->tag_instance_tfm_modified();
                       update = true;
                     }
                     ob->instance_tfm_prev = ob->instance_tfm;
                     continue;
                   }

                   const bool use_motion = ob->use_motion();

                   array<Transform> motion = ob->get_motion();
                   if (motion.empty()) {
                     /* Can always store current matrix in motion array with a single element,
                      * since that still causes 'use_motion()' to return false. */
                     motion.resize(1);
                   }
                   motion[0] = ob->tfm;

                   /* Trigger another update if there was motion compared to previous frame, so
                    * that last movement does not stick around. */
                   ob->set_motion(motion);

                   if (use_motion && ob->motion_is_modified()) {
                     update = true;
                     if (!(ob->get_geometry() && ob->get_geometry()->is_light())) {
                       update_geometry = true;
                     }
                   }
                 }
               });

  if (update) {
    tag_update(scene,
               TRANSFORM_MODIFIED,
               update_geometry || light_objects_need_geometry_update(scene));
  }
}

static float object_volume_density(const Transform &tfm, Geometry *geom)
{
  if (geom->is_volume()) {
    /* Volume density automatically adjust to object scale. */
    if (static_cast<Volume *>(geom)->get_object_space()) {
      const float3 unit = normalize(one_float3());
      return 1.0f / len(transform_direction(&tfm, unit));
    }
  }

  return 1.0f;
}

static ustring cryptomatte_object_name(const Object *ob)
{
  return ob->get_cryptomatte_name().empty() ? ob->name : ob->get_cryptomatte_name();
}

static ustring cryptomatte_asset_name(const Object *ob)
{
  return ob->get_cryptomatte_asset().empty() ? ob->get_asset_name() : ob->get_cryptomatte_asset();
}

static int object_num_motion_verts(Geometry *geom)
{
  return (geom->is_mesh() || geom->is_volume()) ? static_cast<Mesh *>(geom)->num_verts() :
         geom->is_hair()                        ? static_cast<Hair *>(geom)->num_keys() :
         geom->is_pointcloud()                  ? static_cast<PointCloud *>(geom)->num_points() :
                                                  0;
}

void ObjectManager::device_update_object_transform(UpdateObjectTransformState *state,
                                                   Object *ob,
                                                   bool update_all,
                                                   const Scene *scene)
{
  KernelObject &kobject = state->objects[ob->class_index];
  KernelObjectRow &krow = state->object_rows[ob->index];
  const uint previous_motion_offset = update_all ? 0 : krow.motion_offset;
  Transform *object_motion_pass = state->object_motion_pass;

  Geometry *geom = ob->geometry;
  uint flag = 0;

  /* Compute transformations. */
  const Transform tfm = ob->tfm;
  const Transform itfm = transform_inverse(tfm);

  const float3 color = ob->color;
  const float pass_id = ob->pass_id;
  const float random_number = (float)ob->random_id * (1.0f / (float)0xFFFFFFFF);
  const int particle_index = (ob->particle_system) ?
                                 ob->particle_index + state->particle_offset[ob->particle_system] :
                                 0;

  krow.tfm = tfm;
  krow.itfm = itfm;
  krow.klass = ob->class_index;
  krow.random_number = random_number;
  krow.motion_offset = 0;
  krow.alpha = ob->alpha;
  krow.color[0] = color.x;
  krow.color[1] = color.y;
  krow.color[2] = color.z;
  krow.motion_pass_offset = OBJECT_MOTION_PASS_NONE;
  kobject.pass_id = pass_id;
  kobject.particle_index = particle_index;
  kobject.first_row = ob->index;
  kobject.first_class = ob->class_index;
  kobject.position_offset = ATTR_STD_NOT_FOUND;
  kobject.ao_distance = ob->ao_distance;
  kobject.receiver_light_set = ob->receiver_light_set >= LIGHT_LINK_SET_MAX ?
                                   0 :
                                   ob->receiver_light_set;
  kobject.light_set_membership = ob->light_set_membership;
  kobject.filter_link_bits = ob->filter_link_bits;
  kobject.blocker_shadow_set = ob->blocker_shadow_set >= LIGHT_LINK_SET_MAX ?
                                   0 :
                                   ob->blocker_shadow_set;
  kobject.shadow_set_membership = ob->shadow_set_membership;

  if (geom->get_use_motion_blur()) {
    state->have_motion = true;
  }

  if (transform_negative_scale(tfm)) {
    flag |= SD_OBJECT_NEGATIVE_SCALE;
  }

  if (geom->is_hair()) {
    const Attribute *attr_P = geom->attributes.find(ATTR_STD_POSITION);
    if (attr_P->has_motion()) {
      flag |= SD_OBJECT_HAS_VERTEX_MOTION;
    }
  }
  else if (geom->is_pointcloud()) {
    const PointCloud *pointcloud = static_cast<PointCloud *>(geom);
    if (pointcloud->primitive_type() & PRIMITIVE_GSPLAT) {
      /* NOTE: scale, rotation, and radiance base attributes are required.
       * The value here does not really matter as it'll be overwritten by a proper offset. Keep the
       * initialization to allow catching logical errors with asserts. */
      kobject.gsplat.scale_offset_and_flag = ATTR_STD_NOT_FOUND;
      kobject.gsplat.rotation_offset_and_flag = ATTR_STD_NOT_FOUND;
      kobject.gsplat.radiance_base_offset_and_flag = ATTR_STD_NOT_FOUND;

      kobject.gsplat.radiance_spherical_harmonics_rest_offset = ATTR_STD_NOT_FOUND;
    }
    const Attribute *attr_P = geom->attributes.find(ATTR_STD_POSITION);
    if (attr_P->has_motion()) {
      flag |= SD_OBJECT_HAS_VERTEX_MOTION;
    }
    if (geom->attributes.find(ATTR_STD_POINT_LIFETIME)) {
      flag |= SD_OBJECT_HAS_POINT_LIFETIME;
    }
  }
  else if (geom->is_volume()) {
    Volume *volume = static_cast<Volume *>(geom);
    if (volume->attributes.find(ATTR_STD_VOLUME_VELOCITY) && volume->get_velocity_scale() != 0.0f)
    {
      flag |= SD_OBJECT_HAS_VOLUME_MOTION;
      kobject.mesh_volume.volume_velocity_scale = volume->get_velocity_scale();
    }
  }
  else if (geom->is_mesh()) {
    Mesh *mesh = static_cast<Mesh *>(geom);
    const Attribute *attr_P = mesh->attributes.find(ATTR_STD_POSITION);
    const Attribute *subd_attr_P = (mesh->get_subdivision_type() != Mesh::SUBDIVISION_NONE) ?
                                       mesh->subd_attributes.find(ATTR_STD_POSITION) :
                                       nullptr;
    if (attr_P->has_motion() || (subd_attr_P && subd_attr_P->has_motion())) {
      flag |= SD_OBJECT_HAS_VERTEX_MOTION;
    }
    else if (mesh->attributes.find(ATTR_STD_CORNER_NORMAL)) {
      flag |= SD_OBJECT_HAS_CORNER_NORMALS;
    }
  }

  if (state->need_motion == Scene::MOTION_PASS ||
      state->need_motion == Scene::MOTION_PASS_INTERACTIVE)
  {
    /* Clear motion array if there is no actual motion. */
    ob->update_motion(state->need_motion);

    /* Compute motion transforms. */
    Transform tfm_pre;
    Transform tfm_post;
    if (ob->use_motion()) {
      tfm_pre = ob->motion[0];
      tfm_post = ob->motion[ob->motion.size() - 1];
    }
    else {
      tfm_pre = tfm;
      tfm_post = tfm;
    }

    /* Motion transformations, is world/object space depending if mesh
     * comes with deformed position in object space, or if we transform
     * the shading point in world space. */
    if (!(flag & SD_OBJECT_HAS_VERTEX_MOTION)) {
      if (ob->use_motion()) {
        tfm_pre = tfm_pre * itfm;
        tfm_post = tfm_post * itfm;
      }
      else {
        /* Use identity to avoid numerical inaccuracy of tfm * transform_inverse(tfm). */
        tfm_pre = transform_identity();
        tfm_post = transform_identity();
      }
    }

    krow.motion_pass_offset = state->motion_pass_offset[ob->class_index];
    if (krow.motion_pass_offset != OBJECT_MOTION_PASS_NONE) {
      const size_t motion_pass_offset = size_t(krow.motion_pass_offset) * OBJECT_MOTION_PASS_SIZE;
      object_motion_pass[motion_pass_offset + 0] = tfm_pre;
      object_motion_pass[motion_pass_offset + 1] = tfm_post;
    }
  }
  else if (state->need_motion == Scene::MOTION_BLUR) {
    if (ob->use_motion()) {
      krow.motion_offset = state->motion_offset[ob->index];

      /* Decompose transforms for interpolation. */
      if (ob->tfm_is_modified() || ob->motion_is_modified() || update_all ||
          previous_motion_offset != krow.motion_offset)
      {
        DecomposedTransform *decomp = state->object_motion + krow.motion_offset;
        transform_motion_decompose(decomp, ob->motion.data(), ob->motion.size());
      }

      flag |= SD_OBJECT_MOTION;
      state->have_motion = true;
    }
  }

  /* Dupli object coords and motion info. */
  kobject.dupli_generated[0] = ob->dupli_generated[0];
  kobject.dupli_generated[1] = ob->dupli_generated[1];
  kobject.dupli_generated[2] = ob->dupli_generated[2];
  kobject.dupli_uv[0] = ob->dupli_uv[0];
  kobject.dupli_uv[1] = ob->dupli_uv[1];
  kobject.num_geom_steps = geom->get_motion_steps();
  kobject.num_tfm_steps = ob->motion.size();
  kobject.numverts = object_num_motion_verts(geom);
  if (geom->is_mesh() || geom->is_volume()) {
    kobject.mesh_volume.volume_density = object_volume_density(tfm, geom);
    kobject.mesh_volume.num_prims = static_cast<Mesh *>(geom)->num_triangles();
    kobject.mesh_volume.normal_offset = ATTR_STD_NOT_FOUND;
  }
  kobject.attribute_map_offset = 0;

  if (ob->asset_name_is_modified() || ob->cryptomatte_name_is_modified() ||
      ob->cryptomatte_asset_is_modified() || update_all)
  {
    const ustring name = cryptomatte_object_name(ob);
    const ustring asset = cryptomatte_asset_name(ob);
    const uint32_t hash_name = util_murmur_hash3(name.c_str(), name.length(), 0);
    const uint32_t hash_asset = util_murmur_hash3(asset.c_str(), asset.length(), 0);
    kobject.cryptomatte_object = util_hash_to_float(hash_name);
    kobject.cryptomatte_asset = util_hash_to_float(hash_asset);
  }

  kobject.shadow_terminator_shading_offset = 1.0f /
                                             (1.0f - 0.5f * ob->shadow_terminator_shading_offset);
  kobject.shadow_terminator_geometry_offset = ob->shadow_terminator_geometry_offset;

  kobject.visibility = ob->visibility_for_tracing();
  kobject.primitive_type = geom->primitive_type();
  kobject.dielectric_priority = ob->dielectric_priority;
  kobject.shadow_color[0] = max(ob->shadow_color.x, 0.0f);
  kobject.shadow_color[1] = max(ob->shadow_color.y, 0.0f);
  kobject.shadow_color[2] = max(ob->shadow_color.z, 0.0f);

  /* Object shadow caustics flag */
  if (ob->is_caustics_caster) {
    flag |= SD_OBJECT_CAUSTICS_CASTER;
  }
  if (ob->is_caustics_receiver) {
    flag |= SD_OBJECT_CAUSTICS_RECEIVER;
  }

  /* Object flag. */
  if (ob->use_holdout) {
    flag |= SD_OBJECT_HOLDOUT_MASK;
  }
  if (ob->is_geometry_light) {
    flag |= SD_OBJECT_GEOMETRY_LIGHT;
  }
  if (ob->face_culling == 1) {
    flag |= SD_OBJECT_CULL_BACKFACE;
  }
  else if (ob->face_culling == 2) {
    flag |= SD_OBJECT_CULL_FRONTFACE;
  }
  /* Only splats of the default shader have an emission to composite, holdouts and shadow
   * catchers need the hit, so those stay stochastic. */
  if (scene->integrator->get_use_gsplat_peeling() && geom->is_pointcloud() &&
      (static_cast<const PointCloud *>(geom)->primitive_type() & PRIMITIVE_GSPLAT) &&
      geom->get_used_shaders().size() == 1 &&
      geom->get_used_shaders()[0] == scene->default_gsplat && !ob->use_holdout &&
      !ob->is_shadow_catcher)
  {
    flag |= SD_OBJECT_GSPLAT_PEEL;
    state->have_gsplat_peel = true;
  }
  if (ob->gsplat_peel != ((flag & SD_OBJECT_GSPLAT_PEEL) != 0)) {
    ob->gsplat_peel = !ob->gsplat_peel;
    /* The OptiX top level rewrites the instance of the object (its mask). */
    ob->update_generation = ++object_update_generation;
    state->gsplat_peel_modified = true;
  }
  state->object_flag[ob->index] = flag;

  /* Have curves. */
  if (geom->is_hair()) {
    state->have_curves = true;
  }
  if (geom->is_pointcloud()) {
    state->have_points = true;
  }
  if (geom->is_volume()) {
    state->have_volumes = true;
  }

  /* Light group. */
  auto it = scene->lightgroups.find(ob->lightgroup);
  if (it != scene->lightgroups.end()) {
    kobject.lightgroup = it->second;
  }
  else {
    kobject.lightgroup = LIGHTGROUP_NONE;
  }

  if (ob->is_instance_array()) {
    /* The rows share the object's data, except for the transform and what depends on it, the
     * random number, color and alpha. No volumes (see device_update_flags). */
    assert(!ob->use_motion());
    const KernelObject base = kobject;
    const KernelObjectRow base_row = krow;
    const bool class_per_row = object_num_classes(ob) > 1;
    const uint base_flag = flag & ~SD_OBJECT_NEGATIVE_SCALE;
    const bool vertex_motion = (flag & SD_OBJECT_HAS_VERTEX_MOTION) != 0;
    /* Interactive motion pass: the rows move from their previous transforms, row k to row k
     * (rows added or removed: no motion). */
    if (state->need_motion != Scene::MOTION_PASS_INTERACTIVE) {
      ob->instance_tfm_prev.clear();
    }
    const bool row_motion = ob->instance_tfm_prev.size() == ob->num_rows();
    parallel_for(
        blocked_range<size_t>(0, ob->num_rows(), 1024), [&](const blocked_range<size_t> &r) {
          for (size_t k = r.begin(); k != r.end(); k++) {
            const int row = ob->get_device_index(k);
            const Transform &row_tfm = ob->instance_tfm[k];
            KernelObjectRow &krow = state->object_rows[row];
            krow = base_row;
            krow.tfm = row_tfm;
            krow.itfm = transform_inverse(row_tfm);
            if (class_per_row) {
              krow.klass = ob->class_index + uint(k);
              state->objects[krow.klass] = base;
            }
            krow.random_number = (float)hash_uint2(ob->random_id, uint(k)) *
                                 (1.0f / (float)0xFFFFFFFF);
            if (k < ob->instance_color.size()) {
              krow.color[0] = ob->instance_color[k].x;
              krow.color[1] = ob->instance_color[k].y;
              krow.color[2] = ob->instance_color[k].z;
            }
            if (k < ob->instance_alpha.size()) {
              krow.alpha = ob->instance_alpha[k];
            }
            state->object_flag[row] = base_flag | (transform_negative_scale(row_tfm) ?
                                                       SD_OBJECT_NEGATIVE_SCALE :
                                                       0);
            if (base_row.motion_pass_offset != OBJECT_MOTION_PASS_NONE) {
              /* Like the code above, with the previous transform as motion[0]: a row that did
               * not move has no object motion. */
              krow.motion_pass_offset = base_row.motion_pass_offset + uint(k);
              const Transform motion_tfm = vertex_motion ? row_tfm : transform_identity();
              Transform tfm_pre = motion_tfm;
              if (row_motion && ob->instance_tfm_prev[k] != row_tfm) {
                tfm_pre = vertex_motion ? ob->instance_tfm_prev[k] :
                                          ob->instance_tfm_prev[k] * krow.itfm;
              }
              const size_t motion_pass_offset = size_t(krow.motion_pass_offset) *
                                                OBJECT_MOTION_PASS_SIZE;
              object_motion_pass[motion_pass_offset + 0] = tfm_pre;
              object_motion_pass[motion_pass_offset + 1] = motion_tfm;
            }
          }
        });
  }
}

void ObjectManager::device_update_prim_offsets(Device * /*device*/,
                                               DeviceScene *dscene,
                                               Scene *scene)
{
  /* Currently only OptiX and BVH2 do not require object_prim_offset (unless light trees are used).
   * While it is possible to save some computation time here and device memory, the logic for it
   * becomes tricky and fragile. */
#if 0
  if (!scene->integrator->get_use_light_tree()) {
    const BVHLayoutMask layout_mask = device->get_bvh_layout_mask(dscene->data.kernel_features);
    if (layout_mask != BVH_LAYOUT_METAL && layout_mask != BVH_LAYOUT_MULTI_METAL &&
        layout_mask != BVH_LAYOUT_MULTI_METAL_EMBREE && layout_mask != BVH_LAYOUT_HIPRT &&
        layout_mask != BVH_LAYOUT_MULTI_HIPRT && layout_mask != BVH_LAYOUT_MULTI_HIPRT_EMBREE)
    {
      return;
    }
  }
#endif

  /* On MetalRT, primitive / curve segment offsets can't be baked at BVH build time. Intersection
   * handlers need to apply the offset manually. */
  uint *object_prim_offset = dscene->object_prim_offset.alloc(num_object_rows);
  for (Object *ob : scene->objects) {
    uint32_t prim_offset = 0;
    if (Geometry *const geom = ob->geometry) {
      if (geom->is_hair()) {
        prim_offset = ((Hair *)geom)->curve_segment_offset;
      }
      else {
        prim_offset = geom->prim_offset;
      }
    }
    for (size_t k = 0; k < ob->num_rows(); k++) {
      object_prim_offset[ob->get_device_index(k)] = prim_offset;
    }
  }

  dscene->object_prim_offset.copy_to_device();
  dscene->object_prim_offset.clear_modified();
}

void ObjectManager::device_update_transforms(DeviceScene *dscene, Scene *scene, Progress &progress)
{
  const size_t previous_motion_size = dscene->object_motion.size();
  UpdateObjectTransformState state;
  state.need_motion = scene->need_motion();
  state.have_motion = false;
  state.have_curves = false;
  state.have_points = false;
  state.have_volumes = false;
  state.have_gsplat_peel = false;
  state.gsplat_peel_modified = false;
  state.scene = scene;
  state.queue_start_object = 0;

  state.objects = dscene->objects.alloc(num_object_classes);
  state.object_rows = dscene->object_rows.alloc(num_object_rows);
  state.object_flag = dscene->object_flag.alloc(num_object_rows);
  state.object_motion = nullptr;
  state.object_motion_pass = nullptr;

  /* When only some objects changed their own settings or transforms, and nothing else the object
   * table depends on changed (geometry, an object's geometry, light groups, particles, motion
   * type, motion sizes, object count or order), write and copy only those objects: the other
   * entries of the host tables are the ones on the device. CYCLES_FULL_OBJECT_TABLE_UPDATE writes
   * every object as before, as a reference. */
  static const bool full_table = getenv("CYCLES_FULL_OBJECT_TABLE_UPDATE") != nullptr;
  vector<Object *> partial_objects;
  bool partial = !full_table && !object_table_force_full && object_table_complete &&
                 pending_row_uploads == 0 && !object_indices_changed &&
                 !dscene->objects.need_realloc() && !dscene->object_motion.need_realloc() &&
                 (update_flags & ~(OBJECT_MODIFIED | TRANSFORM_MODIFIED | VISIBILITY_MODIFIED |
                                   HOLDOUT_MODIFIED)) == 0 &&
                 object_table_need_motion == int(state.need_motion) &&
                 object_table_lightgroups == scene->lightgroups;
  if (partial) {
    /* Light geometries add nothing to the object table, and a light edit does not run the
     * geometry manager that clears their modified state. */
    for (const Geometry *geom : scene->geometry) {
      if (geom->is_modified() && !geom->is_light()) {
        partial = false;
        break;
      }
    }
  }
  if (partial) {
    const size_t num_objects = scene->objects.size();
    vector<uint8_t> modified(num_objects);
    parallel_for(blocked_range<size_t>(0, num_objects, 4096), [&](const blocked_range<size_t> &r) {
      for (size_t i = r.begin(); i != r.end(); i++) {
        modified[i] = scene->objects[i]->is_modified() ? 1 : 0;
      }
    });
    for (size_t i = 0; i < num_objects && partial; i++) {
      if (modified[i]) {
        Object *ob = scene->objects[i];
        partial = !ob->geometry_is_modified();
        partial_objects.push_back(ob);
      }
    }
    if (partial && state.need_motion == Scene::MOTION_PASS) {
      /* The pass transform offsets of the previous write hold only when no object starts or
       * stops having object motion. */
      for (Object *ob : partial_objects) {
        ob->update_motion(state.need_motion);
        if (ob->use_motion() !=
            (state.object_rows[ob->index].motion_pass_offset != OBJECT_MOTION_PASS_NONE))
        {
          partial = false;
          break;
        }
      }
    }
    if (partial && state.need_motion == Scene::MOTION_BLUR) {
      /* The motion offsets of the previous write hold only when no object changes its number of
       * motion steps (written as num_tfm_steps). */
      for (Object *ob : partial_objects) {
        ob->update_motion(state.need_motion);
        if (ob->motion.size() != state.objects[ob->class_index].num_tfm_steps) {
          partial = false;
          break;
        }
      }
    }
  }
  object_table_complete = false;

  if (state.need_motion == Scene::MOTION_PASS ||
      state.need_motion == Scene::MOTION_PASS_INTERACTIVE)
  {
    /* In final renders objects without object motion (instance arrays never have it) get no pass
     * transforms: the kernel uses their transform (vertex motion) or the identity. Interactive
     * updates keep a pair per row, for the objects and rows that moved since the previous update
     * (their motion comes and goes with every move). */
    uint *motion_pass_offsets = state.motion_pass_offset.resize(num_object_classes);
    size_t num_motion_pass = 0;
    for (Object *ob : scene->objects) {
      ob->update_motion(state.need_motion);
      if (state.need_motion == Scene::MOTION_PASS && !ob->use_motion()) {
        motion_pass_offsets[ob->class_index] = OBJECT_MOTION_PASS_NONE;
      }
      else {
        motion_pass_offsets[ob->class_index] = uint(num_motion_pass);
        num_motion_pass += ob->num_rows();
      }
    }
    state.object_motion_pass = dscene->object_motion_pass.alloc(OBJECT_MOTION_PASS_SIZE *
                                                                num_motion_pass);
  }
  else if (state.need_motion == Scene::MOTION_BLUR && partial) {
    /* Instance arrays have no motion: only first rows have an offset. */
    uint *motion_offsets = state.motion_offset.resize(num_object_rows);
    for (Object *ob : partial_objects) {
      motion_offsets[ob->index] = state.object_rows[ob->index].motion_offset;
    }
    state.object_motion = dscene->object_motion.alloc(previous_motion_size);
  }
  else if (state.need_motion == Scene::MOTION_BLUR) {
    /* Set object offsets into global object motion array. */
    uint *motion_offsets = state.motion_offset.resize(num_object_rows);
    uint motion_offset = 0;

    for (Object *ob : scene->objects) {
      /* Indexed by the first row: instance arrays have no motion. */
      motion_offsets[ob->index] = motion_offset;

      /* Clear motion array if there is no actual motion. */
      ob->update_motion(state.need_motion);
      motion_offset += ob->motion.size();
    }

    state.object_motion = dscene->object_motion.alloc(motion_offset);
  }

  /* Particle system device offsets
   * 0 is dummy particle, index starts at 1.
   */
  int numparticles = 1;
  for (ParticleSystem *psys : scene->particle_systems) {
    state.particle_offset[psys] = numparticles;
    numparticles += psys->particles.size();
  }

  /* Motion storage has a variable number of transforms per object. Changing
   * one object's samples can reallocate it without changing the object count.
   * Rebuild every decomposition when storage changes; unchanged-size layouts
   * are handled by checking each object's previous motion offset above. */
  const bool update_all = dscene->objects.need_realloc() || dscene->object_motion.need_realloc() ||
                          previous_motion_size != dscene->object_motion.size() ||
                          object_table_force_full;
  /* Cannot happen by the conditions above. */
  assert(!(partial && update_all));

  /* Parallel object update, with grain size to avoid too much threading overhead
   * for individual objects. */
  static const int OBJECTS_PER_TASK = 32;
  if (partial) {
    parallel_for(
        blocked_range<size_t>(0, partial_objects.size(), OBJECTS_PER_TASK),
        [&](const blocked_range<size_t> &r) {
          for (size_t i = r.begin(); i != r.end(); i++) {
            Object *ob = partial_objects[i];
            /* The attribute update restores the attribute offsets from the attribute map, which
             * did not change: keep the current ones. The rows of an instance array share them. */
            const KernelObject previous = state.objects[ob->class_index];
            device_update_object_transform(&state, ob, false, scene);
            const Geometry *geom = ob->geometry;
            const bool gsplat = geom->is_pointcloud() &&
                                (static_cast<const PointCloud *>(geom)->primitive_type() &
                                 PRIMITIVE_GSPLAT);
            for (size_t k = 0; k < object_num_classes(ob); k++) {
              KernelObject &kobject = state.objects[ob->class_index + k];
              kobject.attribute_map_offset = previous.attribute_map_offset;
              kobject.position_offset = previous.position_offset;
              if (geom->is_mesh() || geom->is_volume()) {
                kobject.mesh_volume.normal_offset = previous.mesh_volume.normal_offset;
              }
              else if (gsplat) {
                kobject.gsplat = previous.gsplat;
              }
            }
          }
        });
    /* No geometry changed and every modified object keeps its motion steps, so the flags that
     * describe all objects are those of the previous write. */
    state.have_motion = dscene->data.bvh.have_motion;
    state.have_curves = dscene->data.bvh.have_curves;
    state.have_points = dscene->data.bvh.have_points;
    state.have_volumes = dscene->data.bvh.have_volumes;
    /* Stays on when a modified object stops peeling: the peel query then finds nothing. */
    state.have_gsplat_peel = state.have_gsplat_peel ||
                             dscene->data.bvh.gsplat_peel_visibility != 0;
  }
  else {
    parallel_for(blocked_range<size_t>(0, scene->objects.size(), OBJECTS_PER_TASK),
                 [&](const blocked_range<size_t> &r) {
                   for (size_t i = r.begin(); i != r.end(); i++) {
                     Object *ob = state.scene->objects[i];
                     device_update_object_transform(&state, ob, update_all, scene);
                   }
                 });
  }

  if (progress.get_cancel()) {
    return;
  }

  if (partial) {
    /* Byte ranges of the written entries in index order, adjacent ones merged. Falls back to
     * copying the whole buffer where the device cannot copy ranges. */
    const auto copy_ranges = [&](auto &buffer, const auto &range_of) {
      vector<DeviceMemoryRange> rows;
      rows.reserve(partial_objects.size());
      for (const Object *ob : partial_objects) {
        const DeviceMemoryRange row = range_of(ob);
        if (row.size) {
          rows.push_back(row);
        }
      }
      std::sort(rows.begin(), rows.end(), [](const DeviceMemoryRange &a, const DeviceMemoryRange &b) {
        return a.offset < b.offset;
      });
      vector<DeviceMemoryRange> ranges;
      for (const DeviceMemoryRange &row : rows) {
        if (!ranges.empty() && ranges.back().offset + ranges.back().size >= row.offset) {
          ranges.back().size = std::max(ranges.back().offset + ranges.back().size,
                                        row.offset + row.size) -
                               ranges.back().offset;
        }
        else {
          ranges.push_back(row);
        }
      }
      if (!buffer.copy_to_device_ranges(ranges)) {
        buffer.copy_to_device();
      }
    };
    copy_ranges(dscene->objects, [](const Object *ob) {
      return DeviceMemoryRange{size_t(ob->class_index) * sizeof(KernelObject),
                               object_num_classes(ob) * sizeof(KernelObject)};
    });
    copy_ranges(dscene->object_rows, [](const Object *ob) {
      return DeviceMemoryRange{size_t(ob->index) * sizeof(KernelObjectRow),
                               ob->num_rows() * sizeof(KernelObjectRow)};
    });
    if (state.need_motion == Scene::MOTION_PASS ||
        state.need_motion == Scene::MOTION_PASS_INTERACTIVE)
    {
      copy_ranges(dscene->object_motion_pass, [&](const Object *ob) {
        const uint offset = state.motion_pass_offset[ob->class_index];
        return offset == OBJECT_MOTION_PASS_NONE ?
                   DeviceMemoryRange{0, 0} :
                   DeviceMemoryRange{size_t(offset) * OBJECT_MOTION_PASS_SIZE * sizeof(Transform),
                                     ob->num_rows() * OBJECT_MOTION_PASS_SIZE *
                                         sizeof(Transform)};
      });
    }
    else if (state.need_motion == Scene::MOTION_BLUR) {
      copy_ranges(dscene->object_motion, [&](const Object *ob) {
        return ob->use_motion() ?
                   DeviceMemoryRange{size_t(state.motion_offset[ob->index]) *
                                         sizeof(DecomposedTransform),
                                     ob->motion.size() * sizeof(DecomposedTransform)} :
                   DeviceMemoryRange{0, 0};
      });
    }
    if (scene->update_stats) {
      /* A count, not a time: the objects of a partial write, for tests and profiles. */
      scene->update_stats->object.times.add_entry(
          {"partial object table objects (count)", double(partial_objects.size())});
    }
    static const bool verify = getenv("CYCLES_VERIFY_OBJECT_TABLE") != nullptr;
    object_table_verify_pending = verify;
  }
  else {
    dscene->objects.copy_to_device_if_modified();
    if (dscene->object_rows.is_modified()) {
      pending_row_uploads |= UPLOAD_ROWS;
    }
    if (state.need_motion == Scene::MOTION_PASS ||
        state.need_motion == Scene::MOTION_PASS_INTERACTIVE)
    {
      pending_row_uploads |= UPLOAD_MOTION_PASS;
    }
    else if (state.need_motion == Scene::MOTION_BLUR) {
      pending_row_uploads |= UPLOAD_MOTION;
    }
    static const bool defer = getenv("CYCLES_DEFER_OBJECT_UPLOAD") == nullptr ||
                              string(getenv("CYCLES_DEFER_OBJECT_UPLOAD")) != "0";
    if (!defer) {
      device_upload_row_tables(dscene);
    }
  }

  /* Trace sets, uploaded only when used. Bit 31 is reserved (the OptiX local query flag). */
  bool have_trace_sets = false;
  for (const Object *ob : scene->objects) {
    if ((ob->trace_set_membership | ob->sss_trace_set) & 0x7fffffffu) {
      have_trace_sets = true;
      break;
    }
  }
  if (have_trace_sets) {
    uint2 *trace_sets = dscene->object_trace_sets.alloc(num_object_rows);
    for (const Object *ob : scene->objects) {
      for (size_t k = 0; k < ob->num_rows(); k++) {
        trace_sets[ob->get_device_index(k)] = make_uint2(ob->trace_set_membership & 0x7fffffffu,
                                                         ob->sss_trace_set & 0x7fffffffu);
      }
    }
    dscene->object_trace_sets.copy_to_device();
  }
  else {
    dscene->object_trace_sets.free();
  }

  dscene->data.bvh.have_trace_sets = have_trace_sets;
  dscene->data.bvh.have_motion = state.have_motion;
  dscene->data.bvh.have_curves = state.have_curves;
  dscene->data.bvh.have_points = state.have_points;
  dscene->data.bvh.have_volumes = state.have_volumes;
  dscene->data.bvh.gsplat_peel_visibility = state.have_gsplat_peel ?
                                                PATH_RAY_VISIBILITY_GSPLAT_PEEL :
                                                0;
  if (state.gsplat_peel_modified) {
    /* The BVH of OptiX hides depth-peeled splat objects from these rays (device_impl.cpp). */
    scene->geometry_manager->tag_update(
        scene, GeometryManager::VISIBILITY_MODIFIED | GeometryManager::OBJECT_MANAGER);
  }

  dscene->objects.clear_modified();
  dscene->object_rows.clear_modified();
  dscene->object_motion_pass.clear_modified();
  dscene->object_motion.clear_modified();

  object_table_complete = true;
  object_table_need_motion = int(state.need_motion);
  object_table_lightgroups = scene->lightgroups;
}

void ObjectManager::device_upload_row_tables(DeviceScene *dscene)
{
  if (pending_row_uploads & UPLOAD_ROWS) {
    dscene->object_rows.copy_to_device();
  }
  if (pending_row_uploads & UPLOAD_MOTION_PASS) {
    dscene->object_motion_pass.copy_to_device();
  }
  if (pending_row_uploads & UPLOAD_MOTION) {
    dscene->object_motion.copy_to_device();
  }
  pending_row_uploads = 0;
}

void ObjectManager::verify_object_table(Device *device,
                                        DeviceScene *dscene,
                                        Scene *scene,
                                        Progress &progress)
{
  if (!object_table_verify_pending) {
    return;
  }
  object_table_verify_pending = false;
  const char *prefix = "Object table verification failed: ";

  /* The host tables of the partial write, then a full rewrite of every object. The device copies
   * are not read back: CYCLES_FULL_OBJECT_TABLE_UPDATE renders compare those. */
  const size_t rows = dscene->object_rows.size();
  const vector<KernelObject> objects(dscene->objects.data(),
                                     dscene->objects.data() + dscene->objects.size());
  const vector<KernelObjectRow> object_rows(dscene->object_rows.data(),
                                            dscene->object_rows.data() + rows);
  const vector<uint> flags(dscene->object_flag.data(), dscene->object_flag.data() + rows);
  const vector<DecomposedTransform> motion(dscene->object_motion.data(),
                                           dscene->object_motion.data() +
                                               dscene->object_motion.size());
  const vector<Transform> motion_pass(dscene->object_motion_pass.data(),
                                      dscene->object_motion_pass.data() +
                                          dscene->object_motion_pass.size());
  const KernelBVH bvh = dscene->data.bvh;

  object_table_force_full = true;
  device_update_transforms(dscene, scene, progress);
  object_table_force_full = false;
  device_update_geom_offsets(device, dscene, scene);
  need_flags_update = true;
  device_update_flags(device, dscene, scene, progress);
  if (progress.get_cancel()) {
    return;
  }

  for (const Object *ob : scene->objects) {
    for (size_t k = 0; k < object_num_classes(ob); k++) {
      const size_t c = ob->class_index + k;
      if (std::memcmp(&objects[c], dscene->objects.data() + c, sizeof(KernelObject)) != 0) {
        const char *a = reinterpret_cast<const char *>(&objects[c]);
        const char *b = reinterpret_cast<const char *>(dscene->objects.data() + c);
        size_t byte = 0;
        while (a[byte] == b[byte]) {
          byte++;
        }
        progress.set_error(prefix + string_printf("object %s record %zu differs at byte %zu",
                                                  ob->name.c_str(),
                                                  c,
                                                  byte));
        return;
      }
    }
    for (size_t k = 0; k < ob->num_rows(); k++) {
      const size_t row = ob->get_device_index(k);
      if (std::memcmp(&object_rows[row], dscene->object_rows.data() + row, sizeof(KernelObjectRow)))
      {
        progress.set_error(prefix + string_printf("object %s row %zu row record differs",
                                                  ob->name.c_str(),
                                                  row));
        return;
      }
      if (flags[row] != dscene->object_flag.data()[row]) {
        progress.set_error(prefix + string_printf("object %s row %zu flags %x instead of %x",
                                                  ob->name.c_str(),
                                                  row,
                                                  flags[row],
                                                  dscene->object_flag.data()[row]));
        return;
      }
    }
  }
  if (motion.size() != dscene->object_motion.size() ||
      (!motion.empty() && std::memcmp(motion.data(),
                                      dscene->object_motion.data(),
                                      motion.size() * sizeof(DecomposedTransform)) != 0))
  {
    progress.set_error(string(prefix) + "object motion table");
    return;
  }
  if (motion_pass.size() != dscene->object_motion_pass.size() ||
      (!motion_pass.empty() && std::memcmp(motion_pass.data(),
                                           dscene->object_motion_pass.data(),
                                           motion_pass.size() * sizeof(Transform)) != 0))
  {
    progress.set_error(string(prefix) + "object motion pass table");
    return;
  }
  if (bvh.have_motion != dscene->data.bvh.have_motion ||
      bvh.have_curves != dscene->data.bvh.have_curves ||
      bvh.have_points != dscene->data.bvh.have_points ||
      bvh.have_volumes != dscene->data.bvh.have_volumes)
  {
    progress.set_error(string(prefix) + "scene object flags (motion, curves, points, volumes)");
  }
}

void ObjectManager::device_update(Device *device,
                                  DeviceScene *dscene,
                                  Scene *scene,
                                  Progress &progress)
{
  /* Here and not in Integrator::tag_update(): a client may change the socket without calling it,
   * and the integrator clears its modified state after the objects are written. */
  if (scene->integrator->use_gsplat_peeling_is_modified()) {
    update_flags |= GSPLAT_PEEL_MODIFIED;
  }
  if (!need_update()) {
    return;
  }

  /* Kernel objects: one per object, or per instance of an instance array. */
  size_t num_rows = 0;
  size_t num_classes = 0;
  bool have_arrays = false;
  /* A row count change of an array shifts the indices of the objects after it, with no object
   * added or removed: their tables (cryptomatte, volume roots and step sizes) need a full update. */
  bool indices_changed = false;
  for (const Object *object : scene->objects) {
    indices_changed |= object->index != int(num_rows);
    num_rows += object->num_rows();
    num_classes += object_num_classes(object);
    have_arrays |= object->is_instance_array();
  }

  if (have_arrays) {
    const BVHLayout bvh_layout = BVHParams::best_bvh_layout(
        scene->params.bvh_layout, device->get_bvh_layout_mask(dscene->data.kernel_features));
    if (!bvh_layout_supports_instance_arrays(bvh_layout)) {
      progress.set_error(string_printf("Instance arrays are not supported by the %s BVH layout",
                                       bvh_layout_name(bvh_layout)));
      return;
    }
  }

  if ((update_flags & (OBJECT_ADDED | OBJECT_REMOVED)) || indices_changed ||
      num_rows != num_object_rows || num_classes != num_object_classes)
  {
    dscene->objects.tag_realloc();
    dscene->object_rows.tag_realloc();
    dscene->object_motion_pass.tag_realloc();
    dscene->object_motion.tag_realloc();
    dscene->object_flag.tag_realloc();
    dscene->volume_step_size.tag_realloc();

    /* If objects are added to the scene or deleted, the object indices might change, so we need to
     * update the root indices of the volume octrees. */
    scene->volume_manager->tag_update_indices();
  }

  if (update_flags & HOLDOUT_MODIFIED) {
    dscene->object_flag.tag_modified();
  }

  if (update_flags & PARTICLE_MODIFIED) {
    dscene->objects.tag_modified();
  }

  num_object_rows = num_rows;
  num_object_classes = num_classes;
  have_instance_arrays = have_arrays;

  LOG_INFO << "Total " << scene->objects.size() << " objects.";
  if (have_arrays) {
    LOG_INFO << "Total " << num_rows << " kernel objects with instance arrays.";
  }

  device_free(device, dscene, false);

  if (scene->objects.empty()) {
    return;
  }

  {
    /* Assign object IDs. */
    const scoped_callback_timer timer([scene](double time) {
      if (scene->update_stats) {
        scene->update_stats->object.times.add_entry({"device_update (assign index)", time});
      }
    });

    int index = 0;
    int class_index = 0;
    object_indices_changed = indices_changed;
    for (Object *object : scene->objects) {
      object->index = index;
      index += int(object->num_rows());
      object->class_index = class_index;
      class_index += int(object_num_classes(object));

      /* this is a bit too broad, however a bigger refactor might be needed to properly separate
       * update each type of data (transform, flags, etc.) */
      if (object->is_modified()) {
        object->update_generation = ++object_update_generation;
        dscene->objects.tag_modified();
        dscene->object_rows.tag_modified();
        dscene->object_motion_pass.tag_modified();
        dscene->object_motion.tag_modified();
        dscene->object_flag.tag_modified();
        dscene->volume_step_size.tag_modified();
      }

      /* Update world object index. */
      if (!object->get_geometry()->is_light()) {
        continue;
      }

      const Light *light = static_cast<const Light *>(object->get_geometry());
      if (light->is_background_light()) {
        dscene->data.background.object_index = object->index;
      }
    }
  }

  {
    /* set object transform matrices, before applying static transforms */
    const scoped_callback_timer timer([scene](double time) {
      if (scene->update_stats) {
        scene->update_stats->object.times.add_entry(
            {"device_update (copy objects to device)", time});
      }
    });

    progress.set_status("Updating Objects", "Copying Transformations to device");
    device_update_transforms(dscene, scene, progress);
  }

  for (Object *object : scene->objects) {
    object->clear_modified();
  }

  /* The object table was written again above, which resets the attribute offsets of the objects.
   * They are restored by the geometry manager's attribute update; when only light objects
   * changed it does not run, so restore them here from the current attribute map. */
  if (!scene->geometry_manager->need_update()) {
    if (scene->geometry_manager->attribute_tables_valid()) {
      device_update_geom_offsets(device, dscene, scene);
    }
    else {
      scene->geometry_manager->tag_update(scene, GeometryManager::OBJECT_MANAGER);
    }
  }
}

void ObjectManager::device_update_flags(Device * /*unused*/,
                                        DeviceScene *dscene,
                                        Scene *scene,
                                        Progress & /*progress*/,
                                        bool bounds_valid)
{
  if (!need_update() && !need_flags_update) {
    return;
  }

  const scoped_callback_timer timer([scene](double time) {
    if (scene->update_stats) {
      scene->update_stats->object.times.add_entry({"device_update_flags", time});
    }
  });

  if (bounds_valid) {
    /* Object flags and calculations related to volume depend on proper bounds calculated, which
     * might not be available yet when object flags are updated for displacement or hair
     * transparency calculation. In this case do not clear the need_flags_update, so that these
     * values which depend on bounds are re-calculated when the device_update process comes back
     * here from the "Updating Objects Flags" stage. */
    update_flags = UPDATE_NONE;
    need_flags_update = false;
  }

  if (scene->objects.empty()) {
    return;
  }

  /* Object info flag. */
  uint *object_flag = dscene->object_flag.data();

  /* Object volume intersection. */
  vector<BoundBoxOverlapIndex::Entry> volume_bounds;
  bool has_volume_objects = false;
  /* Instance arrays are never volumes: their rows have no octree roots and step sizes (the
   * kernel enters a volume only with SD_OBJECT_HAS_VOLUME). Hydra makes such prototypes one
   * object per instance; this only guards against a material that gained a volume. */
  const auto object_has_volume = [](const Object *object) {
    return object->geometry->has_volume && !object->is_instance_array();
  };
  for (Object *object : scene->objects) {
    if (object->geometry->has_volume && object->is_instance_array()) {
      static bool warned = false;
      if (!warned) {
        warned = true;
        LOG_WARNING << "Instance array " << object->name
                    << " has a volume shader, which is not supported: volume ignored.";
      }
    }
    if (object_has_volume(object)) {
      /* If the bounds are not valid it is not always possible to calculate the volume step, and
       * the step size is not needed for the displacement. So, delay calculation of the volume
       * step size until the final bounds are known. */
      if (bounds_valid) {
        volume_bounds.push_back({&object->bounds, object});
      }
      has_volume_objects = true;
    }
  }

  const BoundBoxOverlapIndex volume_objects(std::move(volume_bounds));

  for (Object *object : scene->objects) {
    if (object_has_volume(object)) {
      object_flag[object->index] |= SD_OBJECT_HAS_VOLUME;
      object_flag[object->index] &= ~SD_OBJECT_HAS_VOLUME_ATTRIBUTES;

      for (const Attribute &attr : object->geometry->attributes.attributes) {
        if (attr.element == ATTR_ELEMENT_VOXEL) {
          object_flag[object->index] |= SD_OBJECT_HAS_VOLUME_ATTRIBUTES;
        }
      }
    }
    else {
      object_flag[object->index] &= ~(SD_OBJECT_HAS_VOLUME | SD_OBJECT_HAS_VOLUME_ATTRIBUTES);
    }

    if (object->is_shadow_catcher) {
      object_flag[object->index] |= SD_OBJECT_SHADOW_CATCHER;
    }
    else {
      object_flag[object->index] &= ~SD_OBJECT_SHADOW_CATCHER;
    }

    /* Corner normals might get removed by subdivision and displacement. */
    if (object->geometry->attributes.find(ATTR_STD_CORNER_NORMAL)) {
      object_flag[object->index] |= SD_OBJECT_HAS_CORNER_NORMALS;
    }
    else {
      object_flag[object->index] &= ~SD_OBJECT_HAS_CORNER_NORMALS;
    }

    if (bounds_valid) {
      object->intersects_volume = false;
      if (volume_objects.intersects(object->bounds, object)) {
        object_flag[object->index] |= SD_OBJECT_INTERSECTS_VOLUME;
        object->intersects_volume = true;
      }
    }
    else if (has_volume_objects) {
      /* Not really valid, but can't make more reliable in the case
       * of bounds not being up to date.
       */
      object_flag[object->index] |= SD_OBJECT_INTERSECTS_VOLUME;
    }

    if (object->is_instance_array()) {
      /* The rows differ only in SD_OBJECT_NEGATIVE_SCALE, set with the transforms. */
      const uint mask = SD_OBJECT_HAS_VOLUME | SD_OBJECT_HAS_VOLUME_ATTRIBUTES |
                        SD_OBJECT_SHADOW_CATCHER | SD_OBJECT_HAS_CORNER_NORMALS |
                        SD_OBJECT_INTERSECTS_VOLUME;
      const uint row_flag = object_flag[object->index] & mask;
      for (size_t k = 1; k < object->num_rows(); k++) {
        uint &flag = object_flag[object->get_device_index(k)];
        flag = (flag & ~mask) | row_flag;
      }
    }
  }

  /* Copy object flag. */
  dscene->object_flag.copy_to_device();
  dscene->object_flag.clear_modified();
}

/* NOTE: Only use for attributes that are guaranteed to exist.
 * Otherwise it is not possible to encode offset and motion flag. */
static bool update_gsplat_std_point_attribute_offset_and_flag(const DeviceScene &dscene,
                                                              const PointCloud &pointcloud,
                                                              const size_t attr_map_offset,
                                                              const AttributeStandard std,
                                                              int &kobject_offset_and_flag)
{
  const Attribute *attribute = pointcloud.attributes.find(std);
  const int offset =
      find_attribute(dscene.attributes_map.data(), attr_map_offset, PRIMITIVE_GSPLAT, std).offset;

  /* The function is only working correctly for attributes that are required.
   * Also check that the offset fits in 31 bits, as one bit is lost during encoding. The offset
   * can be negative since point cloud attribute offsets are relative to the primitive offset. */
  assert(offset != ATTR_STD_NOT_FOUND);
  assert(offset > -(1 << 30) && offset < (1 << 30));

  const int offset_and_flag = (offset << 1) | (attribute ? attribute->has_motion() : 0);

  if (kobject_offset_and_flag == offset_and_flag) {
    return false;
  }
  kobject_offset_and_flag = offset_and_flag;
  return true;
}

static bool update_gsplat_std_point_attribute_offset(const DeviceScene &dscene,
                                                     const size_t attr_map_offset,
                                                     const AttributeStandard std,
                                                     int &kobject_offset)
{
  const int offset =
      find_attribute(dscene.attributes_map.data(), attr_map_offset, PRIMITIVE_GSPLAT, std).offset;
  if (kobject_offset == offset) {
    return false;
  }
  kobject_offset = offset;
  return true;
}

void ObjectManager::device_update_geom_offsets(Device * /*unused*/,
                                               DeviceScene *dscene,
                                               Scene *scene)
{
  if (dscene->objects.size() == 0) {
    return;
  }

  KernelObject *kobjects = dscene->objects.data();

  bool update = false;

  for (Object *object : scene->objects) {
    Geometry *geom = object->geometry;

    KernelObject &kobject = kobjects[object->class_index];

    /* An object attribute map cannot have a zero offset because mesh maps come first. */
    size_t attr_map_offset = object->attr_map_offset;
    if (attr_map_offset == 0) {
      attr_map_offset = geom->attr_map_offset;
    }

    if (kobject.attribute_map_offset != attr_map_offset) {
      kobject.attribute_map_offset = attr_map_offset;
      update = true;
    }

    /* Cached attribute offsets for quick lookup. */
    int position_offset = ATTR_STD_NOT_FOUND;
    if (geom->is_mesh() || geom->is_volume()) {
      int normal_offset = ATTR_STD_NOT_FOUND;
      position_offset = find_attribute(dscene->attributes_map.data(),
                                       attr_map_offset,
                                       PRIMITIVE_TRIANGLE,
                                       ATTR_STD_POSITION)
                            .offset;

      normal_offset = find_attribute(dscene->attributes_map.data(),
                                     attr_map_offset,
                                     PRIMITIVE_TRIANGLE,
                                     ATTR_STD_CORNER_NORMAL)
                          .offset;
      if (normal_offset == ATTR_STD_NOT_FOUND) {
        normal_offset = find_attribute(dscene->attributes_map.data(),
                                       attr_map_offset,
                                       PRIMITIVE_TRIANGLE,
                                       ATTR_STD_VERTEX_NORMAL)
                            .offset;
      }
      assert(position_offset != ATTR_STD_NOT_FOUND ||
             static_cast<Mesh *>(geom)->num_triangles() == 0);
      assert(normal_offset != ATTR_STD_NOT_FOUND ||
             static_cast<Mesh *>(geom)->num_triangles() == 0);
      if (kobject.mesh_volume.normal_offset != normal_offset) {
        kobject.mesh_volume.normal_offset = normal_offset;
        update = true;
      }
      /* Motion corner normals use it as stride. Transforms are updated before tessellation,
       * so refresh it here for the tessellated mesh, like numverts below. */
      const int num_prims = static_cast<Mesh *>(geom)->num_triangles();
      if (kobject.mesh_volume.num_prims != num_prims) {
        kobject.mesh_volume.num_prims = num_prims;
        update = true;
      }
    }
    else if (geom->is_hair()) {
      position_offset = find_attribute(dscene->attributes_map.data(),
                                       attr_map_offset,
                                       PRIMITIVE_CURVE_THICK,
                                       ATTR_STD_POSITION)
                            .offset;
      assert(position_offset != ATTR_STD_NOT_FOUND || static_cast<Hair *>(geom)->num_keys() == 0);
      const int normal_offset = static_cast<Hair *>(geom)->traced_oriented() ?
                                    find_attribute(dscene->attributes_map.data(),
                                                   attr_map_offset,
                                                   PRIMITIVE_CURVE_RIBBON,
                                                   ATTR_STD_VERTEX_NORMAL)
                                        .offset :
                                    ATTR_STD_NOT_FOUND;
      const int flat_normals = static_cast<Hair *>(geom)->curve_flat_normals;
      const int num_curves = static_cast<Hair *>(geom)->num_curves();
      if (kobject.curve.normal_offset != normal_offset ||
          kobject.curve.flat_normals != flat_normals || kobject.curve.num_curves != num_curves)
      {
        kobject.curve.normal_offset = normal_offset;
        kobject.curve.flat_normals = flat_normals;
        kobject.curve.num_curves = num_curves;
        update = true;
      }
    }
    else if (geom->is_pointcloud()) {
      const PointCloud *pointcloud = static_cast<const PointCloud *>(geom);
      position_offset = find_attribute(dscene->attributes_map.data(),
                                       attr_map_offset,
                                       PRIMITIVE_POINT,
                                       ATTR_STD_POSITION)
                            .offset;
      assert(position_offset != ATTR_STD_NOT_FOUND || pointcloud->num_points() == 0);
      if (pointcloud->primitive_type() & PRIMITIVE_POINT) {
        const int shape = pointcloud->traced_point_shape();
        const int normal_offset = shape == POINT_DISC_ORIENTED ?
                                      find_attribute(dscene->attributes_map.data(),
                                                     attr_map_offset,
                                                     PRIMITIVE_POINT,
                                                     ATTR_STD_VERTEX_NORMAL)
                                          .offset :
                                      ATTR_STD_NOT_FOUND;
        if (kobject.point.shape != shape || kobject.point.normal_offset != normal_offset) {
          kobject.point.shape = shape;
          kobject.point.normal_offset = normal_offset;
          update = true;
        }
      }
      else if (pointcloud->primitive_type() & PRIMITIVE_GSPLAT) {
        update |= update_gsplat_std_point_attribute_offset_and_flag(
            *dscene,
            *pointcloud,
            attr_map_offset,
            ATTR_STD_GSPLAT_RADIANCE_BASE,
            kobject.gsplat.radiance_base_offset_and_flag);
        update |= update_gsplat_std_point_attribute_offset_and_flag(
            *dscene,
            *pointcloud,
            attr_map_offset,
            ATTR_STD_GSPLAT_SCALE,
            kobject.gsplat.scale_offset_and_flag);
        update |= update_gsplat_std_point_attribute_offset_and_flag(
            *dscene,
            *pointcloud,
            attr_map_offset,
            ATTR_STD_GSPLAT_ROTATION,
            kobject.gsplat.rotation_offset_and_flag);

        update |= update_gsplat_std_point_attribute_offset(
            *dscene,
            attr_map_offset,
            ATTR_STD_GSPLAT_RADIANCE_SPHERICAL_HARMONICS_REST,
            kobject.gsplat.radiance_spherical_harmonics_rest_offset);
      }
    }
    if (kobject.position_offset != position_offset) {
      kobject.position_offset = position_offset;
      update = true;
    }

    const int numverts = object_num_motion_verts(geom);
    if (kobject.numverts != numverts) {
      kobject.numverts = numverts;
      update = true;
    }

    if (object_num_classes(object) > 1) {
      /* CYCLES_OBJECT_CLASSES=0: the records of the rows are copies, and the transform update
       * rewrites them in all rows at once. */
      for (size_t k = 1; k < object_num_classes(object); k++) {
        KernelObject &krow = kobjects[object->class_index + k];
        if (krow.attribute_map_offset != kobject.attribute_map_offset ||
            krow.position_offset != kobject.position_offset ||
            krow.numverts != kobject.numverts ||
            memcmp(&krow.mesh_volume, &kobject.mesh_volume, sizeof(krow.mesh_volume)) != 0)
        {
          krow.attribute_map_offset = kobject.attribute_map_offset;
          krow.position_offset = kobject.position_offset;
          krow.numverts = kobject.numverts;
          krow.mesh_volume = kobject.mesh_volume;
          update = true;
        }
      }
    }
  }

  if (update) {
    dscene->objects.copy_to_device();
  }
}

void ObjectManager::device_free(Device * /*unused*/, DeviceScene *dscene, bool force_free)
{
  if (force_free) {
    object_table_complete = false;
    pending_row_uploads = 0;
  }
  dscene->objects.free_if_need_realloc(force_free);
  dscene->object_rows.free_if_need_realloc(force_free);
  dscene->object_motion_pass.free_if_need_realloc(force_free);
  dscene->object_motion.free_if_need_realloc(force_free);
  dscene->object_flag.free_if_need_realloc(force_free);
  dscene->object_prim_offset.free_if_need_realloc(force_free);
  dscene->object_trace_sets.free_if_need_realloc(force_free);
}

void ObjectManager::apply_static_transforms(DeviceScene *dscene, Scene *scene, Progress &progress)
{
  /* todo: normals and displacement should be done before applying transform! */
  /* todo: create objects/geometry in right order! */

  /* counter geometry users */
  map<Geometry *, int> geometry_users;
  const Scene::MotionType need_motion = scene->need_motion();
  const bool motion_blur = need_motion == Scene::MOTION_BLUR;
  const bool apply_to_motion = need_motion != Scene::MOTION_PASS &&
                               need_motion != Scene::MOTION_PASS_INTERACTIVE;
  for (Object *object : scene->objects) {
    const map<Geometry *, int>::iterator it = geometry_users.find(object->geometry);

    if (it == geometry_users.end()) {
      geometry_users[object->geometry] = 1;
    }
    else {
      it->second++;
    }
  }

  if (progress.get_cancel()) {
    return;
  }

  uint *object_flag = dscene->object_flag.data();

  /* apply transforms for objects with single user geometry */
  for (Object *object : scene->objects) {
    /* Annoying feedback loop here: we can't use is_instanced() because
     * it'll use uninitialized transform_applied flag.
     *
     * Could be solved by moving reference counter to Geometry.
     */
    Geometry *geom = object->geometry;
    bool apply = (geometry_users[geom] == 1) && !geom->has_surface_bssrdf &&
                 !geom->has_true_displacement() && !object->is_instance_array();

    if (geom->is_mesh()) {
      Mesh *mesh = static_cast<Mesh *>(geom);
      apply = apply && mesh->get_subdivision_type() == Mesh::SUBDIVISION_NONE;
    }
    else if (geom->is_hair() || geom->is_pointcloud()) {
      /* Can't apply non-uniform scale to curves and points, this can't be
       * represented by control points and radius alone. */
      float scale;
      apply = apply && transform_uniform_scale(object->tfm, scale);
    }

    /* Applying transform on Gaussian splats is not trivial as in general case it requires
     * non-trivial math for rotating spherical harmonics. */
    if (geom->is_pointcloud()) {
      const PointCloud *pointcloud = static_cast<const PointCloud *>(geom);
      apply = apply && ((pointcloud->primitive_type() & PRIMITIVE_GSPLAT) == 0);
      /* The kernel transforms the object space normals of oriented discs. */
      apply = apply && pointcloud->traced_point_shape() != POINT_DISC_ORIENTED;
    }
    /* Hair::apply_transform() does not transform the normals of oriented ribbons. */
    if (geom->is_hair()) {
      apply = apply && !static_cast<const Hair *>(geom)->traced_oriented();
    }

    if (apply) {
      if (!(motion_blur && object->use_motion())) {
        if (!geom->transform_applied) {
          object->apply_transform(apply_to_motion);
          geom->transform_applied = true;

          if (progress.get_cancel()) {
            return;
          }
        }

        object_flag[object->index] |= SD_OBJECT_TRANSFORM_APPLIED;
      }
    }
  }
}

void ObjectManager::tag_update(Scene *scene, const uint32_t flag, const bool notify_geometry)
{
  update_flags |= flag;

  /* avoid infinite loops if the geometry manager tagged us for an update */
  if ((flag & GEOMETRY_MANAGER) == 0 && notify_geometry) {
    uint32_t geometry_flag = GeometryManager::OBJECT_MANAGER;

    /* Also notify in case added or removed objects were instances, as no Geometry might have been
     * added or removed, but the BVH still needs to updated. */
    if ((flag & (OBJECT_ADDED | OBJECT_REMOVED)) != 0) {
      geometry_flag |= (GeometryManager::GEOMETRY_ADDED | GeometryManager::GEOMETRY_REMOVED);
    }

    if ((flag & TRANSFORM_MODIFIED) != 0) {
      geometry_flag |= GeometryManager::TRANSFORM_MODIFIED;
    }

    if ((flag & VISIBILITY_MODIFIED) != 0) {
      geometry_flag |= GeometryManager::VISIBILITY_MODIFIED;
    }

    scene->geometry_manager->tag_update(scene, geometry_flag);
  }

  const uint32_t modified_flags = OBJECT_MODIFIED | HOLDOUT_MODIFIED | TRANSFORM_MODIFIED |
                                  VISIBILITY_MODIFIED;
  scene->light_manager->tag_update(scene,
                                   (flag & ~modified_flags) ? LightManager::OBJECT_MANAGER :
                                                              LightManager::OBJECT_MODIFIED);

  /* Integrator's shadow catcher settings depends on object visibility settings. */
  if (flag & (OBJECT_ADDED | OBJECT_REMOVED | OBJECT_MODIFIED)) {
    scene->integrator->tag_update(scene, Integrator::OBJECT_MANAGER);
  }

  if (flag & OBJECT_REMOVED) {
    /* Camera inside volume detection depends on the objects in the scene. */
    scene->camera->need_flags_update = true;
  }
}

bool ObjectManager::need_update() const
{
  return update_flags != UPDATE_NONE;
}

Object *ObjectManager::object_for_row(Scene *scene, const int row)
{
  /* Objects are in index order, see device_update. */
  auto &objects = scene->objects;
  const auto it = std::upper_bound(
      objects.begin(), objects.end(), row, [](const int row, const Object *object) {
        return row < object->index;
      });
  if (row < 0 || it == objects.begin()) {
    return nullptr;
  }
  Object *object = *(it - 1);
  return size_t(row - object->index) < object->num_rows() ? object : nullptr;
}

/* Lights write no Cryptomatte (shade_light), so they have no ID to look up. */
static bool object_is_light(const Object *object)
{
  return object->get_geometry() && object->get_geometry()->is_light();
}

string ObjectManager::get_cryptomatte_objects(Scene *scene)
{
  string manifest = "{";

  unordered_set<ustring> objects;
  for (Object *object : scene->objects) {
    const ustring name = cryptomatte_object_name(object);
    if (object_is_light(object) || !objects.insert(name).second) {
      continue;
    }
    const uint32_t hash_name = util_murmur_hash3(name.c_str(), name.length(), 0);
    manifest += string_printf(
        "\"%s\":\"%08x\",", string_escape_json(name.string()).c_str(), hash_name);
  }
  /* Drop the trailing comma; an empty list must still be valid JSON. */
  if (manifest.back() == ',') {
    manifest.pop_back();
  }
  return manifest + "}";
}

string ObjectManager::get_cryptomatte_assets(Scene *scene)
{
  string manifest = "{";
  unordered_set<ustring> assets;
  for (Object *ob : scene->objects) {
    const ustring name = cryptomatte_asset_name(ob);
    if (object_is_light(ob) || !assets.insert(name).second) {
      continue;
    }
    const uint32_t hash_asset = util_murmur_hash3(name.c_str(), name.length(), 0);
    manifest += string_printf(
        "\"%s\":\"%08x\",", string_escape_json(name.string()).c_str(), hash_asset);
  }
  /* Drop the trailing comma; an empty list must still be valid JSON. */
  if (manifest.back() == ',') {
    manifest.pop_back();
  }
  return manifest + "}";
}

CCL_NAMESPACE_END
