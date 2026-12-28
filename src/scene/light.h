/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/types.h"

#include "graph/node.h"

#include "scene/geometry.h"

#include "util/ies.h"
#include "util/map.h"
#include "util/thread.h"
#include "util/types.h"
#include "util/unique_ptr.h"
#include "util/vector.h"

#include <atomic>

CCL_NAMESPACE_BEGIN

class Device;
class DeviceScene;
class Object;
class Progress;
class Scene;
class Shader;
struct LightTreeState;

class Light : public Geometry {
 public:
  NODE_ABSTRACT_DECLARE;

  Light(const NodeType *node_type, const Geometry::Type type);

  NODE_SOCKET_API(LightType, light_type)
  NODE_SOCKET_API(float3, strength)

  NODE_SOCKET_API(bool, cast_shadow)
  NODE_SOCKET_API(bool, use_mis)
  NODE_SOCKET_API(bool, use_caustics)

  NODE_SOCKET_API(bool, is_enabled)

  NODE_SOCKET_API(int, max_bounces)

  /* Multipliers of the light's diffuse and glossy (specular) reflection, 1 is unchanged. */
  NODE_SOCKET_API(float, diffuse_factor)
  NODE_SOCKET_API(float, specular_factor)

  /* Only blockers this close to the shaded point cast shadows of the light (next event
   * estimation), FLT_MAX (default) for all. */
  NODE_SOCKET_API(float, shadow_distance)

  /* Normalize power by the surface area of the light. */
  NODE_SOCKET_API(bool, normalize)

  void tag_update(Scene *scene);

  /* Check whether the light has contribution the scene. */
  bool has_contribution(const Scene *scene, const Object *object);

  /* Shader */
  Shader *get_shader() const;

  virtual float area(const Transform &tfm) const = 0;

  /* Geometry */
  void compute_bounds() override;
  void apply_transform(const Transform &tfm, const bool apply_to_motion) override;
  void get_uv_tiles(ustring map, unordered_set<int> &tiles) override;
  PrimitiveType primitive_type() const override;

  void copy_to_kernel(KernelLight *klight,
                      const Scene *scene,
                      const Object *object,
                      const uint shader_flags) const;
  virtual void copy_to_kernel(KernelLight *klight,
                              const Scene *scene,
                              const Object *object) const = 0;

  virtual bool is_traceable() const = 0;

  bool is_spot_light() const;
  bool is_point_light() const;
  bool is_area_light() const;
  bool is_sun_light() const;
  bool is_background_light() const;
  bool is_distant_light() const;
  virtual bool is_portal_light() const
  {
    return false;
  }

  friend class LightManager;
  friend class LightTree;
};

class PointLight : public Light {
 public:
  NODE_DECLARE;

  PointLight();
  PointLight(const NodeType *node_type, const Geometry::Type type) : Light(node_type, type) {};

  float area(const Transform &tfm) const override;
  void copy_to_kernel(KernelLight *klight,
                      const Scene *scene,
                      const Object *object) const override;
  bool is_traceable() const override
  {
    return radius > 0.0f;
  };

  NODE_SOCKET_API(float, radius)
  NODE_SOCKET_API(bool, is_sphere)
  NODE_SOCKET_API(float, local_radius)

  /* Zero for ordinary world-space spheres and singular transforms. */
  float ellipsoid_bound(const Transform &tfm) const;
};

class SpotLight : public PointLight {
 public:
  NODE_DECLARE;

  SpotLight();
  void copy_to_kernel(KernelLight *klight,
                      const Scene *scene,
                      const Object *object) const override;

  NODE_SOCKET_API(float, angle)
  NODE_SOCKET_API(float, smooth)
};

class AreaLight : public Light {
 public:
  NODE_DECLARE;

  AreaLight();

  float area(const Transform &tfm) const override;
  void copy_to_kernel(KernelLight *klight,
                      const Scene *scene,
                      const Object *object) const override;
  bool is_traceable() const override
  {
    /* A negative size mirrors the light's UV (Hydra light materials). */
    return sizeu * sizev != 0.0f;
  };

  bool is_portal_light() const override
  {
    return is_portal;
  }

  NODE_SOCKET_API(float, sizeu)
  NODE_SOCKET_API(float, sizev)
  NODE_SOCKET_API(bool, ellipse)
  NODE_SOCKET_API(float, spread)
  NODE_SOCKET_API(bool, is_portal)
};

class SunLight : public Light {
 public:
  NODE_DECLARE;

  SunLight();

  float area(const Transform &tfm) const override;
  void copy_to_kernel(KernelLight *klight,
                      const Scene *scene,
                      const Object *object) const override;
  bool is_traceable() const override
  {
    return false;
  };

  NODE_SOCKET_API(float, angle)
};

class BackgroundLight : public Light {
 public:
  NODE_DECLARE;

  BackgroundLight();

  float area(const Transform &tfm) const override;
  void copy_to_kernel(KernelLight *klight,
                      const Scene *scene,
                      const Object *object) const override;
  bool is_traceable() const override
  {
    return false;
  };

  NODE_SOCKET_API(int, map_resolution)
  NODE_SOCKET_API(float, average_radiance)
};

class LightManager {
 public:
  enum : uint32_t {
    MESH_NEED_REBUILD = (1 << 0),
    EMISSIVE_MESH_MODIFIED = (1 << 1),
    LIGHT_MODIFIED = (1 << 2),
    LIGHT_ADDED = (1 << 3),
    LIGHT_REMOVED = (1 << 4),
    OBJECT_MANAGER = (1 << 5),
    SHADER_COMPILED = (1 << 6),
    SHADER_MODIFIED = (1 << 7),
    /* Objects changed, but none was added or removed and no geometry changed. */
    OBJECT_MODIFIED = (1 << 8),

    /* tag everything in the manager for an update */
    UPDATE_ALL = ~0u,

    UPDATE_NONE = 0u,
  };

  /* Need to update background (including multiple importance map) */
  bool need_update_background;

  /* The next update evaluates the emission estimates of textured mesh lights again. Set by
   * Scene::device_update for a change of what they depend on; an update that only changes lights
   * keeps them. */
  bool need_update_triangle_emission = true;

  LightManager();
  ~LightManager();

  /* IES texture management */
  int add_ies(const string &content, const bool log_parsing_error);
  int add_ies_from_file(const string &filename);
  void remove_ies(const int slot);

  void device_update(Device *device, DeviceScene *dscene, Scene *scene, Progress &progress);
  void device_free(Device *device,
                   DeviceScene *dscene,
                   const bool free_background = true,
                   const bool free_light_tree = true);

  void tag_update(Scene *scene, const uint32_t flag);

  bool need_update() const;

  /* Check whether there is a background light. */
  bool has_background_light(Scene *scene);

  /* The light tree's emission estimate of a triangle of a mesh light with textured emission, or
   * -1 for the estimate of its shader. */
  float get_triangle_emission(const Mesh *mesh, const int prim) const;

 protected:
  /* Optimization: disable light which is either unsupported or
   * which doesn't contribute to the scene or which is only used for MIS
   * and scene doesn't need MIS.
   */
  void test_enabled_lights(Scene *scene);
  /* Count lights in the scene. */
  void count_lights(KernelIntegrator *kintegrator, const Scene *scene);

  void device_update_lights(DeviceScene *dscene, Scene *scene);
  void device_update_light_emission(Device *device,
                                    DeviceScene *dscene,
                                    Scene *scene,
                                    Progress &progress);
  void device_update_distribution(Device *device,
                                  DeviceScene *dscene,
                                  Scene *scene,
                                  Progress &progress);
  void device_update_tree(Device *device, DeviceScene *dscene, Scene *scene, Progress &progress);
  /* Update only the energies of the light tree of the last build, when nothing else changed. */
  const char *light_tree_refit_blocker(Scene *scene) const;
  bool device_update_tree_refit(DeviceScene *dscene, Scene *scene);
  void device_update_tree_refit_verify(Device *device,
                                       DeviceScene *dscene,
                                       Scene *scene,
                                       Progress &progress);
  void device_free_light_tree(DeviceScene *dscene);
  void device_update_background(Device *device,
                                DeviceScene *dscene,
                                Scene *scene,
                                Progress &progress);
  void device_update_ies(DeviceScene *dscene);
  void device_update_triangle_emission(Device *device,
                                       DeviceScene *dscene,
                                       Scene *scene,
                                       Progress &progress);

  struct IESSlot {
    IESFile ies;
    uint hash;
    int users;
  };

  vector<unique_ptr<IESSlot>> ies_slots;
  thread_mutex ies_mutex;

  bool last_background_enabled;
  int last_background_resolution;

  /* Parallel sync can set this from multiple threads. */
  std::atomic<uint32_t> update_flags;

  /* Per mesh with textured emission, the emission estimate of each triangle (-1 for none). */
  unordered_map<const Mesh *, vector<float>> triangle_emission;

  /* State kept between light tree builds. */
  unique_ptr<LightTreeState> light_tree_state;
};

CCL_NAMESPACE_END
