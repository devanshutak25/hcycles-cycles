/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "device/device.h"

#include "scene/background.h"
#include "scene/film.h"
#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/light_tree.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "scene/stats.h"

#include "integrator/shader_eval.h"

#include "util/hash.h"
#include "util/log.h"
#include "util/path.h"
#include "util/progress.h"
#include "util/set.h"
#include "util/time.h"

CCL_NAMESPACE_BEGIN

static void shade_background_pixels(Device *device,
                                    DeviceScene *dscene,
                                    const int width,
                                    const int height,
                                    vector<float3> &pixels,
                                    Progress &progress)
{
  /* Needs to be up to data for attribute access. */
  device->const_copy_to("data", &dscene->data, sizeof(dscene->data));

  const int size = width * height;
  const int num_channels = 3;
  pixels.resize(size);

  /* Evaluate shader on device. */
  ShaderEval shader_eval(device, progress);
  shader_eval.eval(
      SHADER_EVAL_BACKGROUND,
      size,
      num_channels,
      [&](device_vector<KernelShaderEvalInput> &d_input) {
        /* Fill coordinates for shading. */
        KernelShaderEvalInput *d_input_data = d_input.data();

        for (int y = 0; y < height; y++) {
          for (int x = 0; x < width; x++) {
            float const u = (x + 0.5f) / width;
            float const v = (y + 0.5f) / height;

            KernelShaderEvalInput in;
            /* Repurpose object and prim to pass resolution for ray differential. */
            in.object = width;
            in.prim = height;
            in.u = u;
            in.v = v;
            d_input_data[x + y * width] = in;
          }
        }

        return size;
      },
      [&](device_vector<float> &d_output) {
        /* Copy output to pixel buffer. */
        float *d_output_data = d_output.data();

        for (int y = 0; y < height; y++) {
          for (int x = 0; x < width; x++) {
            pixels[y * width + x].x = d_output_data[(y * width + x) * num_channels + 0];
            pixels[y * width + x].y = d_output_data[(y * width + x) * num_channels + 1];
            pixels[y * width + x].z = d_output_data[(y * width + x) * num_channels + 2];
          }
        }
      });
}

/* Light */

NODE_ABSTRACT_DEFINE(Light)
{
  NodeType *type = NodeType::add("light", nullptr, NodeType::NONE, Geometry::get_node_base_type());

  static NodeEnum type_enum;
  type_enum.insert("point", LIGHT_POINT);
  type_enum.insert("sun", LIGHT_SUN);
  type_enum.insert("background", LIGHT_BACKGROUND);
  type_enum.insert("area", LIGHT_AREA);
  type_enum.insert("spot", LIGHT_SPOT);
  SOCKET_ENUM(light_type, "Type", type_enum, LIGHT_POINT);

  SOCKET_COLOR(strength, "Strength", one_float3());

  SOCKET_BOOLEAN(cast_shadow, "Cast Shadow", true);
  SOCKET_BOOLEAN(use_mis, "Use Mis", false);
  SOCKET_BOOLEAN(use_caustics, "Shadow Caustics", false);

  SOCKET_INT(max_bounces, "Max Bounces", 1024);

  SOCKET_FLOAT(diffuse_factor, "Diffuse Factor", 1.0f);
  SOCKET_FLOAT(specular_factor, "Specular Factor", 1.0f);

  SOCKET_FLOAT(shadow_distance, "Shadow Distance", FLT_MAX);

  SOCKET_BOOLEAN(is_enabled, "Is Enabled", true);

  SOCKET_BOOLEAN(normalize, "Normalize", true);

  return type;
}

Light::Light(const NodeType *node_type, const Geometry::Type type) : Geometry(node_type, type) {}

NODE_DEFINE(PointLight)
{
  NodeType *type = NodeType::add(
      "pointlight", create, NodeType::NONE, Light::get_node_base_type());

  SOCKET_FLOAT(radius, "Radius", 0.0f);
  SOCKET_BOOLEAN(is_sphere, "Is Sphere", true);
  SOCKET_FLOAT(local_radius, "Local Radius", 0.0f);

  return type;
}

PointLight::PointLight() : Light(get_node_type(), Geometry::POINT_LIGHT)
{
  light_type = LIGHT_POINT;
}

float PointLight::ellipsoid_bound(const Transform &tfm) const
{
  if (!(local_radius > 0.0f) || !is_sphere || !is_point_light()) {
    return 0.0f;
  }
  const float3 x = transform_get_column(&tfm, 0);
  const float3 y = transform_get_column(&tfm, 1);
  const float3 z = transform_get_column(&tfm, 2);
  const float xx = dot(x, x), yy = dot(y, y), zz = dot(z, z);
  const float xy = fabsf(dot(x, y)), xz = fabsf(dot(x, z)), yz = fabsf(dot(y, z));
  const float scale_sq = max(xx, max(yy, zz));
  if (scale_sq - min(xx, min(yy, zz)) + xy + xz + yz <= 1e-5f * scale_sq ||
      !(fabsf(dot(x, cross(y, z))) > 1e-8f * scale_sq * sqrtf(scale_sq)))
  {
    return 0.0f;
  }
  /* Largest absolute row sum of M^T M bounds the squared maximum stretch, even with shear. */
  return local_radius * sqrtf(max(xx + xy + xz, max(yy + xy + yz, zz + xz + yz)));
}

float PointLight::area(const Transform &tfm) const
{
  if (ellipsoid_bound(tfm) > 0.0f) {
    /* Integrate |cofactor(M) n| over the unit sphere. Antipodal symmetry halves the
     * azimuth interval. Composite Simpson in inclination, periodic trapezoid in azimuth. */
    const float3 x = transform_get_column(&tfm, 0);
    const float3 y = transform_get_column(&tfm, 1);
    const float3 z = transform_get_column(&tfm, 2);
    const float3 u = cross(y, z), v = cross(z, x), w = cross(x, y);
    constexpr int steps = 64;
    constexpr float h = M_PI_F / steps;
    double sum = 0.0;
    for (int i = 1; i < steps; ++i) {
      const float s = sinf(i * h), c = cosf(i * h);
      for (int j = 0; j < steps; ++j) {
        const float3 p = u * (s * cosf(j * h)) + v * (s * sinf(j * h)) + w * c;
        sum += (i % 2 ? 4 : 2) * s * len(p);
      }
    }
    return float(sum * (2.0 / 3.0) * h * h * sqr(local_radius));
  }
  /* Sphere area. */
  const float area = 4.0f * M_PI_F * sqr(radius);
  return (area == 0.0f) ? 4.0f : area;
}

void PointLight::copy_to_kernel(KernelLight *klight,
                                const Scene *scene,
                                const Object *object) const
{
  const float invarea = normalize ? 1.0f / area(object->get_tfm()) : 1.0f;

  /* Convert radiant flux to radiance or radiant intensity. */
  const float eval_fac = invarea * M_1_PI_F;

  uint shader_flags = 0;
  if (use_mis && radius > 0.0f) {
    shader_flags |= SHADER_USE_MIS;
  }

  klight->co = transform_get_translation(&object->get_tfm());
  const Transform &tfm = object->get_tfm();
  const float bound = ellipsoid_bound(tfm);
  klight->spot.radius = bound > 0.0f ? bound : radius;
  klight->spot.local_radius = bound > 0.0f ? local_radius : 0.0f;
  klight->spot.abs_det = fabsf(dot(transform_get_column(&tfm, 0),
                                  cross(transform_get_column(&tfm, 1),
                                        transform_get_column(&tfm, 2))));
  klight->spot.eval_fac = eval_fac;
  klight->spot.is_sphere = is_sphere && radius != 0.0f;

  Light::copy_to_kernel(klight, scene, object, shader_flags);
}

NODE_DEFINE(SpotLight)
{
  NodeType *type = NodeType::add("spotlight", create, NodeType::NONE, PointLight::get_node_type());

  SOCKET_FLOAT(angle, "Angle", M_PI_4_F);
  SOCKET_FLOAT(smooth, "Smooth", 0.0f);

  return type;
}

SpotLight::SpotLight() : PointLight(get_node_type(), Geometry::SPOT_LIGHT)
{
  light_type = LIGHT_SPOT;
}

void SpotLight::copy_to_kernel(KernelLight *klight, const Scene *scene, const Object *object) const
{
  const float cos_half_spot_angle = cosf(angle * 0.5f);
  const float spot_smooth = 1.0f / ((1.0f - cos_half_spot_angle) * smooth);
  const float tan_half_spot_angle = tanf(angle * 0.5f);

  const float3 dir = -transform_get_column(&object->get_tfm(), 2);
  const float len_w_sq = len_squared(dir);
  const float len_u_sq = len_squared(transform_get_column(&object->get_tfm(), 0));
  const float len_v_sq = len_squared(transform_get_column(&object->get_tfm(), 1));
  const float tan_sq = sqr(tan_half_spot_angle);

  klight->spot.dir = safe_normalize(dir);
  klight->spot.cos_half_spot_angle = cos_half_spot_angle;
  klight->spot.half_cot_half_spot_angle = 0.5f / tan_half_spot_angle;
  klight->spot.spot_smooth = spot_smooth;
  /* Choose the angle which spans a larger cone. */
  klight->spot.cos_half_larger_spread = inversesqrtf(1.0f + tan_sq * fmaxf(len_u_sq, len_v_sq) /
                                                                len_w_sq);
  /* radius / sin(half_angle_small) */
  klight->spot.ray_segment_dp = radius *
                                sqrtf(1.0f + len_w_sq / (tan_sq * fminf(len_u_sq, len_v_sq)));
  PointLight::copy_to_kernel(klight, scene, object);
}

NODE_DEFINE(AreaLight)
{
  NodeType *type = NodeType::add("arealight", create, NodeType::NONE, Light::get_node_base_type());

  SOCKET_FLOAT(sizeu, "Size U", 1.0f);
  SOCKET_FLOAT(sizev, "Size V", 1.0f);
  SOCKET_BOOLEAN(ellipse, "Ellipse", false);
  SOCKET_FLOAT(spread, "Spread", M_PI_F);
  SOCKET_BOOLEAN(is_portal, "Is Portal", false);

  return type;
}

AreaLight::AreaLight() : Light(get_node_type(), Geometry::AREA_LIGHT)
{
  light_type = LIGHT_AREA;
}

float AreaLight::area(const Transform &tfm) const
{
  const float3 axisu = transform_get_column(&tfm, 0);
  const float3 axisv = transform_get_column(&tfm, 1);

  /* Rectangle area. */
  const float area = len(axisu * sizeu) * len(axisv * sizev);
  return ellipse ? area * M_PI_4_F : area;
}

void AreaLight::copy_to_kernel(KernelLight *klight, const Scene *scene, const Object *object) const
{
  const float3 extentu = transform_get_column(&object->get_tfm(), 0) * sizeu;
  const float3 extentv = transform_get_column(&object->get_tfm(), 1) * sizev;

  float len_u;
  float len_v;
  const float3 axis_u = normalize_len(extentu, &len_u);
  const float3 axis_v = normalize_len(extentv, &len_v);
  const float area_ = area(object->get_tfm());
  float invarea = ((normalize || is_portal) && area_ != 0.0f) ? 1.0f / area_ : 1.0f;

  if (ellipse) {
    /* Negative inverse area indicates ellipse. */
    invarea = -invarea;
  }

  klight->co = transform_get_translation(&object->get_tfm());
  klight->area.axis_u = axis_u;
  klight->area.len_u = len_u;
  klight->area.axis_v = axis_v;
  klight->area.len_v = len_v;
  klight->area.invarea = invarea;
  klight->area.dir = safe_normalize(-transform_get_column(&object->get_tfm(), 2));
  klight->object_id = object->index;

  if (is_portal) {
    return;
  }

  const float half_spread = 0.5f * fmaxf(spread, 0.0f);
  const float tan_half_spread = spread == M_PI_F ? FLT_MAX : tanf(half_spread);
  /* Normalization computed using:
   * integrate cos(x) * (1 - tan(x) / tan(a)) * sin(x) from x = 0 to a, a being half_spread.
   * Divided by tan_half_spread to simplify the attenuation computation in `area.h`. */
  /* Using third-order Taylor expansion at small angles for better accuracy. */
  const float normalize_spread = (half_spread > 0.0f) ?
                                     (half_spread > 0.05f ?
                                          1.0f / (tan_half_spread - half_spread) :
                                          3.0f / powf(half_spread, 3.0f)) :
                                     FLT_MAX;

  uint shader_flags = 0;
  if (use_mis && area_ != 0.0f && spread > 0.0f) {
    shader_flags |= SHADER_USE_MIS;
  }

  klight->area.tan_half_spread = tan_half_spread;
  klight->area.normalize_spread = normalize_spread;

  Light::copy_to_kernel(klight, scene, object, shader_flags);
}

NODE_DEFINE(SunLight)
{
  NodeType *type = NodeType::add("sunlight", create, NodeType::NONE, Light::get_node_base_type());

  SOCKET_FLOAT(angle, "Angle", 0.0f);

  return type;
}

SunLight::SunLight() : Light(get_node_type(), Geometry::SUN_LIGHT)
{
  light_type = LIGHT_SUN;
}

float SunLight::area(const Transform & /*tfm*/) const
{
  /* Sun disk area. */
  return (angle > 0.0f) ? M_PI_F * sqr(sinf(angle * 0.5f)) : 1.0f;
}

void SunLight::copy_to_kernel(KernelLight *klight, const Scene *scene, const Object *object) const
{
  uint shader_flags = 0;
  const float half_angle = angle / 2.0f;
  if (use_mis && half_angle > 0.0f) {
    shader_flags |= SHADER_USE_MIS;
  }

  const float one_minus_cosangle = 2.0f * sqr(sinf(0.5f * half_angle));
  const float pdf = (half_angle > 0.0f) ? (M_1_2PI_F / one_minus_cosangle) : 1.0f;

  klight->co = safe_normalize(-transform_get_column(&object->get_tfm(), 2));
  klight->sun.angle = half_angle;
  klight->sun.one_minus_cosangle = one_minus_cosangle;
  klight->sun.pdf = pdf;
  klight->sun.eval_fac = normalize ? 1.0f / area(object->get_tfm()) : 1.0f;
  klight->sun.half_inv_sin_half_angle = (half_angle == 0.0f) ? 0.0f :
                                                               0.5f / sinf(0.5f * half_angle);

  Light::copy_to_kernel(klight, scene, object, shader_flags);
}

NODE_DEFINE(BackgroundLight)
{
  NodeType *type = NodeType::add(
      "backgroundlight", create, NodeType::NONE, Light::get_node_base_type());

  SOCKET_INT(map_resolution, "Map Resolution", 0);
  SOCKET_FLOAT(average_radiance, "Average Radiance", 0.0f);

  return type;
}

BackgroundLight::BackgroundLight() : Light(get_node_type(), Geometry::BACKGROUND_LIGHT)
{
  light_type = LIGHT_BACKGROUND;
}

float BackgroundLight::area(const Transform & /*tfm*/) const
{
  return 1.0f;
}

void BackgroundLight::copy_to_kernel(KernelLight *klight,
                                     const Scene *scene,
                                     const Object *object) const
{
  const uint visibility = scene->background->get_visibility();

  uint shader_flags = SHADER_USE_MIS;

  if (!(visibility & PATH_RAY_VISIBILITY_DIFFUSE)) {
    shader_flags |= SHADER_EXCLUDE_DIFFUSE;
  }
  if (!(visibility & PATH_RAY_VISIBILITY_GLOSSY)) {
    shader_flags |= SHADER_EXCLUDE_GLOSSY;
  }
  if (!(visibility & PATH_RAY_VISIBILITY_TRANSMIT)) {
    shader_flags |= SHADER_EXCLUDE_TRANSMIT;
  }
  if (!(visibility & PATH_RAY_VISIBILITY_VOLUME_SCATTER)) {
    shader_flags |= SHADER_EXCLUDE_SCATTER;
  }
  Light::copy_to_kernel(klight, scene, object, shader_flags);
  /* The world's forward hits have no diffuse and glossy factors: keep light sampling equal. */
  klight->diffuse_fac = 1.0f;
  klight->glossy_fac = 1.0f;
}

void Light::tag_update(Scene *scene)
{
  if (is_modified()) {
    scene->light_manager->tag_update(scene, LightManager::LIGHT_MODIFIED);
  }
  else {
    for (const Node *node : get_used_shaders()) {
      if (node->is_modified()) {
        /* If the light shader is modified, the number of lights in the scene might change.
         * Tag light manager for update. */
        scene->light_manager->tag_update(scene, LightManager::LIGHT_MODIFIED);
        break;
      }
    }
  }
}

bool Light::has_contribution(const Scene *scene, const Object *object)
{
  if (strength == zero_float3()) {
    return false;
  }
  if (is_portal_light()) {
    return false;
  }
  if (is_background_light()) {
    /* Will be determined after finishing processing all the lights. */
    return true;
  }
  if (is_area_light()) {
    const AreaLight *light = static_cast<AreaLight *>(this);
    if ((light->get_sizeu() * light->get_sizev() == 0.0f) ||
        is_zero(transform_get_column(&object->get_tfm(), 0)) ||
        is_zero(transform_get_column(&object->get_tfm(), 1)))
    {
      /* Area light with a size of zero does not contribute to the scene. */
      return false;
    }
  }

  const Shader *effective_shader = (get_shader()) ? get_shader() : scene->default_light;
  return !is_zero(effective_shader->emission_estimate);
}

Shader *Light::get_shader() const
{
  return (used_shaders.empty()) ? nullptr : static_cast<Shader *>(used_shaders[0]);
}

void Light::compute_bounds()
{
  /* TODO: implement when this becomes actual geometry. */
}

void Light::apply_transform(const Transform & /*tfm*/, const bool /*apply_to_motion*/)
{
  /* TODO: implement when this becomes actual geometry. */
}

void Light::get_uv_tiles(ustring /*map*/, unordered_set<int> & /*tiles*/)
{
  /* TODO: implement when this becomes actual geometry. */
}

PrimitiveType Light::primitive_type() const
{
  return PRIMITIVE_LAMP;
}

static uint light_object_visibility_flags(const Object *object)
{
  const uint visibility = object->get_visibility();
  uint visibility_flag = 0;

  if (!(visibility & PATH_RAY_VISIBILITY_CAMERA)) {
    visibility_flag |= SHADER_EXCLUDE_CAMERA;
  }
  if (!(visibility & PATH_RAY_VISIBILITY_DIFFUSE)) {
    visibility_flag |= SHADER_EXCLUDE_DIFFUSE;
  }
  if (!(visibility & PATH_RAY_VISIBILITY_GLOSSY)) {
    visibility_flag |= SHADER_EXCLUDE_GLOSSY;
  }
  if (!(visibility & PATH_RAY_VISIBILITY_TRANSMIT)) {
    visibility_flag |= SHADER_EXCLUDE_TRANSMIT;
  }
  if (!(visibility & PATH_RAY_VISIBILITY_VOLUME_SCATTER)) {
    visibility_flag |= SHADER_EXCLUDE_SCATTER;
  }
  if (!(object->get_is_shadow_catcher())) {
    visibility_flag |= SHADER_EXCLUDE_SHADOW_CATCHER;
  }

  return visibility_flag;
}

void Light::copy_to_kernel(KernelLight *klight,
                           const Scene *scene,
                           const Object *object,
                           const uint shader_flags) const
{
  klight->type = light_type;

  const Shader *shader = (get_shader()) ? get_shader() : scene->default_light;
  int shader_id = scene->shader_manager->get_shader_id(shader);

  if (!cast_shadow) {
    shader_id &= ~SHADER_CAST_SHADOW;
  }

  shader_id |= light_object_visibility_flags(object);

  klight->shader_id = shader_id | shader_flags;
  klight->object_id = object->index;
  klight->max_bounces = max_bounces;
  copy_v3_v3(klight->strength, strength);
  klight->use_caustics = use_caustics;
  klight->diffuse_fac = max(diffuse_factor, 0.0f);
  klight->glossy_fac = max(specular_factor, 0.0f);
  klight->shadow_distance = max(shadow_distance, 0.0f);
}

/* Light Manager */

/* What the light tree build used besides the emitter energies. */
struct LightTreeRefitLight {
  int object_id;
  bool is_distant;
  float3 centroid;
  BoundBox bbox;
  OrientationBounds bcone;
  uint64_t light_set_membership;

  bool operator==(const LightTreeRefitLight &other) const
  {
    return object_id == other.object_id && is_distant == other.is_distant &&
           centroid == other.centroid && bbox.min == other.bbox.min &&
           bbox.max == other.bbox.max && bcone.axis == other.bcone.axis &&
           bcone.theta_o == other.bcone.theta_o && bcone.theta_e == other.bcone.theta_e &&
           light_set_membership == other.light_set_membership;
  }
};

struct LightTreeObject {
  const Geometry *geometry;
  int index;
  size_t num_rows;
  uint receiver_light_set;
  bool usable_as_light;
  uint64_t light_set_membership;

  bool operator==(const LightTreeObject &other) const = default;
};

struct LightTreeState {
  /* Frees old light trees off the update path. */
  TaskPool free_pool;

  /* The device arrays hold a tree built from the inputs below. */
  bool valid = false;
  uint64_t light_link_receiver_used = 1;
  vector<std::pair<const Shader *, EmissionSampling>> shaders;
  vector<LightTreeRefitLight> lights;
  vector<LightTreeObject> objects;
  /* The emission estimates in the energies of the tree. Compared with these, not with the ones
   * before an update, since an update can be cancelled after it evaluated new ones. */
  unordered_map<const Mesh *, vector<float>> triangle_emission;
};

/* The enabled lights in device order, as the light tree constructor adds them. */
static vector<LightTreeRefitLight> light_tree_refit_lights(Scene *scene)
{
  vector<LightTreeRefitLight> lights;
  int device_light_index = 0;
  for (Object *object : scene->objects) {
    if (!object->get_geometry()->is_light()) {
      continue;
    }
    const Light *light = static_cast<const Light *>(object->get_geometry());
    if (!light->get_is_enabled()) {
      continue;
    }
    const LightTreeEmitter emitter(scene, ~device_light_index++, object->index);
    lights.push_back({object->index,
                      light->is_distant_light(),
                      emitter.centroid,
                      emitter.measure.bbox,
                      emitter.measure.bcone,
                      emitter.light_set_membership});
  }
  return lights;
}

/* The objects in the order of their indices, which the tree stores. A transform does not count: a
 * moved emissive mesh tags the manager itself. */
static vector<LightTreeObject> light_tree_objects(const Scene *scene)
{
  vector<LightTreeObject> objects;
  objects.reserve(scene->objects.size());
  for (const Object *object : scene->objects) {
    if (!object->get_geometry()->is_light()) {
      objects.push_back({object->get_geometry(),
                         object->index,
                         object->num_rows(),
                         object->get_receiver_light_set(),
                         object->usable_as_light(),
                         object->get_light_set_membership()});
    }
  }
  return objects;
}

static vector<std::pair<const Shader *, EmissionSampling>> light_tree_refit_shaders(
    const Scene *scene)
{
  vector<std::pair<const Shader *, EmissionSampling>> shaders;
  shaders.reserve(scene->shaders.size());
  for (const Shader *shader : scene->shaders) {
    shaders.emplace_back(shader, shader->emission_sampling);
  }
  return shaders;
}

/* Add the time since `start` to the light update statistics. */
static void light_update_time(Scene *scene, const char *name, const double start)
{
  if (scene->update_stats) {
    scene->update_stats->light.times.add_entry({name, time_dt() - start});
  }
}

LightManager::LightManager() : light_tree_state(make_unique<LightTreeState>())
{
  update_flags = UPDATE_ALL;
  need_update_background = true;
  last_background_enabled = false;
  last_background_resolution = 0;
}

LightManager::~LightManager()
{
  /* The pool would cancel the pending frees. */
  light_tree_state->free_pool.wait_work();
}

bool LightManager::has_background_light(Scene *scene)
{
  for (Object *object : scene->objects) {
    if (!object->get_geometry()->is_light()) {
      continue;
    }

    Light *light = static_cast<Light *>(object->get_geometry());
    if (light->is_background_light() && light->is_enabled) {
      return true;
    }
  }
  return false;
}

void LightManager::test_enabled_lights(Scene *scene)
{
  /* Make all lights enabled by default, and perform some preliminary checks
   * needed for finer-tuning of settings (for example, check whether we've
   * got portals or not).
   */
  vector<std::pair<BackgroundLight *, const Object *>> background_lights;
  size_t num_lights = 0;
  bool has_portal = false;
  for (Object *object : scene->objects) {
    if (!object->get_geometry()->is_light()) {
      continue;
    }

    Light *light = static_cast<Light *>(object->get_geometry());
    light->is_enabled = light->has_contribution(scene, object);
    has_portal |= light->is_portal_light();

    if (light->is_background_light()) {
      background_lights.emplace_back(static_cast<BackgroundLight *>(light), object);
    }

    num_lights += light->is_enabled;
  }

  LOG_INFO << "Total " << num_lights << " lights.";

  bool background_enabled = false;
  int background_resolution = 0;

  if (!background_lights.empty()) {
    /* Ignore background light if:
     * - If unsupported on a device
     * - If we don't need it (no HDRs etc.)
     */
    Shader *shader = scene->background->get_shader(scene);
    /* hdCycles: so do `unoccluded;` light path expressions: only light samples see the world
     * behind a blocker. */
    const bool lpe_unoccluded = scene->dscene.data.kernel_features &
                                KERNEL_FEATURE_LPE_UNOCCLUDED;
    for (const auto &[light, object] : background_lights) {
      /* Shadow Color only tints light sampling, so a shadow-colored world needs it even when
       * the world is uniform. */
      const bool has_shadow_color = reduce_max(object->get_shadow_color()) > 0.0f;
      /* So does a linked world: the kernel finds its links through the enabled world light. Only
       * the sets it is a member of count. The world is no receiver or blocker, and those sets can
       * be other than 0 because of the links of other lights. */
      const bool is_linked = object->get_light_set_membership() != LIGHT_LINK_MASK_ALL ||
                             object->get_shadow_set_membership() != LIGHT_LINK_MASK_ALL;
      light->is_enabled = has_portal || (light->use_mis && (shader->has_surface_spatial_varying ||
                                                            has_shadow_color || lpe_unoccluded ||
                                                            is_linked));
      if (light->is_enabled) {
        background_enabled = true;
        background_resolution = light->get_map_resolution();
      }
    }

    if (!background_enabled) {
      LOG_INFO << "Background MIS has been disabled.";
    }
  }

  if (last_background_enabled != background_enabled ||
      last_background_resolution != background_resolution)
  {
    last_background_enabled = background_enabled;
    last_background_resolution = background_resolution;
    need_update_background = true;
  }
}

void LightManager::device_update_distribution(Device * /*unused*/,
                                              DeviceScene *dscene,
                                              Scene *scene,
                                              Progress &progress)
{
  KernelIntegrator *kintegrator = &dscene->data.integrator;
  if (kintegrator->use_light_tree) {
    dscene->light_distribution.free();
    return;
  }

  /* Update CDF over lights. */
  progress.set_status("Updating Lights", "Computing distribution");

  /* Counts emissive triangles in the scene. */
  size_t num_triangles = 0;

  const int num_lights = kintegrator->num_lights;
  const size_t max_num_triangles = std::numeric_limits<int>::max() - 1 - kintegrator->num_lights;
  for (Object *object : scene->objects) {
    if (progress.get_cancel()) {
      return;
    }

    if (!object->usable_as_light()) {
      continue;
    }

    /* Count emissive triangles. */
    Mesh *mesh = static_cast<Mesh *>(object->get_geometry());
    const int mesh_num_triangles = static_cast<int>(mesh->num_triangles());

    for (int i = 0; i < mesh_num_triangles; i++) {
      const int shader_index = mesh->get_shader()[i];
      Shader *shader = (shader_index < mesh->get_used_shaders().size()) ?
                           static_cast<Shader *>(mesh->get_used_shaders()[shader_index]) :
                           scene->default_surface;

      if (shader->emission_sampling != EMISSION_SAMPLING_NONE) {
        num_triangles += object->num_rows();
      }
    }

    if (num_triangles > max_num_triangles) {
      progress.set_error(
          "Number of emissive triangles exceeds the limit, consider using Light Tree or disabling "
          "Emission Sampling on some emissive materials");
    }
  }

  const size_t num_distribution = num_triangles + num_lights;

  /* Distribution size. */
  kintegrator->num_distribution = num_distribution;

  LOG_INFO << "Use light distribution with " << num_distribution << " emitters.";

  /* Emission area. */
  KernelLightDistribution *distribution = dscene->light_distribution.alloc(num_distribution + 1);
  float totarea = 0.0f;

  /* Triangles. */
  size_t offset = 0;

  for (Object *object : scene->objects) {
    if (progress.get_cancel()) {
      return;
    }

    if (!object->usable_as_light()) {
      continue;
    }
    /* Sum area. */
    Mesh *mesh = static_cast<Mesh *>(object->get_geometry());
    const bool transform_applied = mesh->transform_applied;
    const int visibility_flag = light_object_visibility_flags(object);

    const size_t mesh_num_triangles = mesh->num_triangles();
    const packed_float3 *mesh_positions = mesh->get_position();
    /* One entry per row of an instance array. */
    for (size_t k = 0; k < object->num_rows(); k++) {
      const int object_id = object->get_device_index(k);
      const Transform tfm = light_tree_row_tfm(object, object_id);
      for (size_t i = 0; i < mesh_num_triangles; i++) {
        const int shader_index = mesh->get_shader()[i];
        Shader *shader = (shader_index < mesh->get_used_shaders().size()) ?
                             static_cast<Shader *>(mesh->get_used_shaders()[shader_index]) :
                             scene->default_surface;

        if (shader->emission_sampling != EMISSION_SAMPLING_NONE) {
          distribution[offset].totarea = totarea;
          distribution[offset].prim = i + mesh->prim_offset;
          distribution[offset].visibility_flag = visibility_flag;
          distribution[offset].object_id = object_id;
          offset++;

          const Mesh::Triangle t = mesh->get_triangle(i);
          if (!t.valid(mesh_positions)) {
            continue;
          }
          float3 p1 = mesh_positions[t.v[0]];
          float3 p2 = mesh_positions[t.v[1]];
          float3 p3 = mesh_positions[t.v[2]];

          if (!transform_applied) {
            p1 = transform_point(&tfm, p1);
            p2 = transform_point(&tfm, p2);
            p3 = transform_point(&tfm, p3);
          }

          totarea += triangle_area(p1, p2, p3);
        }
      }
    }
  }

  const float trianglearea = totarea;

  /* Lights. */
  int light_index = 0;

  if (num_lights > 0) {
    const float lightarea = (totarea > 0.0f) ? totarea / num_lights : 1.0f;
    for (Object *object : scene->objects) {
      if (!object->get_geometry()->is_light()) {
        continue;
      }

      Light *light = static_cast<Light *>(object->get_geometry());
      if (!light->is_enabled) {
        continue;
      }

      distribution[offset].totarea = totarea;
      distribution[offset].prim = ~light_index;
      distribution[offset].object_id = object->index;
      distribution[offset].visibility_flag = 0;
      totarea += lightarea;

      light_index++;
      offset++;
    }
  }

  /* normalize cumulative distribution functions */
  distribution[num_distribution].totarea = totarea;
  distribution[num_distribution].prim = 0;
  distribution[num_distribution].object_id = OBJECT_NONE;
  distribution[num_distribution].visibility_flag = 0;

  if (totarea > 0.0f) {
    for (size_t i = 0; i < num_distribution; i++) {
      distribution[i].totarea /= totarea;
    }
    distribution[num_distribution].totarea = 1.0f;
  }

  if (progress.get_cancel()) {
    return;
  }

  /* Update integrator state. */
  kintegrator->use_direct_light = (totarea > 0.0f);

  /* Precompute pdfs for distribution sampling.
   * Sample one, with 0.5 probability of light or triangle. */
  kintegrator->distribution_pdf_triangles = 0.0f;
  kintegrator->distribution_pdf_lights = 0.0f;

  if (trianglearea > 0.0f) {
    kintegrator->distribution_pdf_triangles = 1.0f / trianglearea;
    if (num_lights) {
      kintegrator->distribution_pdf_triangles *= 0.5f;
    }
  }

  if (num_lights) {
    kintegrator->distribution_pdf_lights = 1.0f / num_lights;
    if (trianglearea > 0.0f) {
      kintegrator->distribution_pdf_lights *= 0.5f;
    }
  }

  /* Copy distribution to device. */
  dscene->light_distribution.copy_to_device();
}

/* Arguments for functions to convert the light tree to the kernel representation. */
struct LightTreeFlatten {
  const Scene *scene;
  const LightTreeEmitter *emitters;
  const uint *object_lookup_offset;
  uint *light_array;
  uint *triangle_array;

  /* Map from instance node to its node index. */
  std::unordered_map<LightTreeNode *, int> instances;
};

static void light_tree_node_copy_to_device(KernelLightTreeNode &knode,
                                           const LightTreeNode &node,
                                           const int left_child,
                                           const int right_child)
{
  /* Convert node to kernel representation. */
  knode.energy = node.measure.energy;

  knode.bbox.min = node.measure.bbox.min;
  knode.bbox.max = node.measure.bbox.max;

  knode.bcone.axis = node.measure.bcone.axis;
  knode.bcone.theta_o = node.measure.bcone.theta_o;
  knode.bcone.theta_e = node.measure.bcone.theta_e;

  knode.bit_trail = node.bit_trail;
  knode.bit_skip = 0;
  knode.type = static_cast<LightTreeNodeType>(node.type);

  if (node.is_leaf() || node.is_distant()) {
    knode.num_emitters = node.get_leaf().num_emitters;
    knode.leaf.first_emitter = node.get_leaf().first_emitter_index;
  }
  else if (node.is_inner()) {
    knode.num_emitters = -1;
    knode.inner.left_child = left_child;
    knode.inner.right_child = right_child;
  }
}

static int light_tree_flatten(LightTreeFlatten &flatten,
                              const LightTreeNode *node,
                              KernelLightTreeNode *knodes,
                              KernelLightTreeEmitter *kemitters,
                              int &next_node_index);

static void light_tree_leaf_emitters_copy_and_flatten(LightTreeFlatten &flatten,
                                                      const LightTreeNode &node,
                                                      KernelLightTreeNode *knodes,
                                                      KernelLightTreeEmitter *kemitters,
                                                      int &next_node_index)
{
  /* Convert emitters to kernel representation. */
  for (int i = 0; i < node.get_leaf().num_emitters; i++) {
    const int emitter_index = i + node.get_leaf().first_emitter_index;
    const LightTreeEmitter &emitter = flatten.emitters[emitter_index];
    KernelLightTreeEmitter &kemitter = kemitters[emitter_index];

    kemitter.energy = emitter.measure.energy;
    kemitter.theta_o = emitter.measure.bcone.theta_o;
    kemitter.theta_e = emitter.measure.bcone.theta_e;

    if (emitter.is_triangle()) {
      /* Triangle. */
      Object *object = light_tree_object_for_row(flatten.scene, emitter.object_id);
      Mesh *mesh = static_cast<Mesh *>(object->get_geometry());
      Shader *shader = static_cast<Shader *>(
          mesh->get_used_shaders()[mesh->get_shader()[emitter.prim_id]]);

      kemitter.triangle.id = emitter.prim_id + mesh->prim_offset;
      kemitter.visibility_flag = light_object_visibility_flags(object);
      kemitter.object_id = emitter.object_id;
      kemitter.triangle.emission_sampling = shader->emission_sampling;
      flatten.triangle_array[emitter.prim_id + flatten.object_lookup_offset[emitter.object_id]] =
          emitter_index;
    }
    else if (emitter.is_light()) {
      /* Light object. */
      kemitter.light.id = emitter.prim_id;
      kemitter.visibility_flag = 0;
      kemitter.object_id = emitter.object_id;
      flatten.light_array[emitter.object_id] = emitter_index;
    }
    else {
      /* Mesh instance. */
      assert(emitter.is_mesh());
      kemitter.mesh.object_id = emitter.object_id;
      kemitter.visibility_flag = 0;
      kemitter.object_id = OBJECT_NONE;
      flatten.light_array[emitter.object_id] = emitter_index;

      /* Create instance node. One instance node will be the same as the
       * reference node, and for that it will recursively build the subtree. */
      LightTreeNode *instance_node = emitter.root.get();
      LightTreeNode *reference_node = instance_node->get_reference();

      auto map_it = flatten.instances.find(reference_node);
      if (map_it == flatten.instances.end()) {
        if (instance_node != reference_node) {
          /* Flatten the node with the subtree first so the subsequent instances know the index.
           */
          std::swap(instance_node->type, reference_node->type);
          std::swap(instance_node->variant_type, reference_node->variant_type);
        }
        instance_node->type &= ~LIGHT_TREE_INSTANCE;
      }

      kemitter.mesh.node_id = light_tree_flatten(
          flatten, instance_node, knodes, kemitters, next_node_index);

      KernelLightTreeNode &kinstance_node = knodes[kemitter.mesh.node_id];
      kinstance_node.bit_trail = node.bit_trail;

      if (map_it != flatten.instances.end()) {
        kinstance_node.instance.reference = map_it->second;
      }
      else {
        flatten.instances[reference_node] = kemitter.mesh.node_id;
      }
    }
    kemitter.bit_trail = node.bit_trail;
  }
}

static int light_tree_flatten(LightTreeFlatten &flatten,
                              const LightTreeNode *node,
                              KernelLightTreeNode *knodes,
                              KernelLightTreeEmitter *kemitters,
                              int &next_node_index)
{
  /* Convert both inner nodes and primitives to device representation. */
  const int node_index = next_node_index++;
  int left_child = -1;
  int right_child = -1;

  if (node->is_leaf() || node->is_distant()) {
    light_tree_leaf_emitters_copy_and_flatten(flatten, *node, knodes, kemitters, next_node_index);
  }
  else if (node->is_inner()) {
    left_child = light_tree_flatten(flatten,
                                    node->get_inner().children[LightTree::left].get(),
                                    knodes,
                                    kemitters,
                                    next_node_index);
    right_child = light_tree_flatten(flatten,
                                     node->get_inner().children[LightTree::right].get(),
                                     knodes,
                                     kemitters,
                                     next_node_index);
  }
  else {
    /* Instance node that is not inner or leaf, but just references another. */
    assert(node->is_instance());
  }

  light_tree_node_copy_to_device(knodes[node_index], *node, left_child, right_child);

  return node_index;
}

static void light_tree_emitters_copy_and_flatten(LightTreeFlatten &flatten,
                                                 const LightTreeNode *node,
                                                 KernelLightTreeNode *knodes,
                                                 KernelLightTreeEmitter *kemitters,
                                                 int &next_node_index)
{
  /* Convert only emitters to device representation. */
  if (node->is_leaf() || node->is_distant()) {
    light_tree_leaf_emitters_copy_and_flatten(flatten, *node, knodes, kemitters, next_node_index);
  }
  else {
    assert(node->is_inner());

    light_tree_emitters_copy_and_flatten(flatten,
                                         node->get_inner().children[LightTree::left].get(),
                                         knodes,
                                         kemitters,
                                         next_node_index);
    light_tree_emitters_copy_and_flatten(flatten,
                                         node->get_inner().children[LightTree::right].get(),
                                         knodes,
                                         kemitters,
                                         next_node_index);
  }
}

static std::pair<int, LightTreeMeasure> light_tree_specialize_nodes_flatten(
    const LightTreeFlatten &flatten,
    LightTreeNode *node,
    const uint64_t light_link_mask,
    const int depth,
    vector<KernelLightTreeNode> &knodes,
    int &next_node_index,
    bool can_share = true)
{
  assert(!node->is_instance());

  /* Convert inner nodes to device representation, specialized for light linking. */
  int node_index;
  int left_child = -1;
  int right_child = -1;

  LightTreeNode new_node(LightTreeMeasure::empty, node->bit_trail);

  if (depth == 0 && !(node->light_link.set_membership & light_link_mask)) {
    /* Ensure there is always a root node. */
    node_index = next_node_index++;
    new_node.make_leaf(-1, 0);
  }
  else if (can_share && node->light_link.shareable && node->light_link.shared_node_index != -1) {
    /* Share subtree already built for another light link set. */
    return std::make_pair(node->light_link.shared_node_index, node->measure);
  }
  else if (node->is_leaf() || node->is_distant()) {
    /* Specialize leaf node. */
    node_index = next_node_index++;
    const LightTreeNode::Leaf &leaf = node->get_leaf();
    int first_emitter = -1;
    int last_emitter = -1;

    for (int i = leaf.first_emitter_index; i < leaf.first_emitter_index + leaf.num_emitters; i++) {
      if (flatten.emitters[i].light_set_membership & light_link_mask) {
        if (first_emitter == -1) {
          first_emitter = i;
        }
        last_emitter = i;
      }
    }

    assert(first_emitter != -1);

    /* LightTree::sort_leaf keeps the members together for most links, but with three kinds of
     * links or more, other emitters can be between them. Those are part of the leaf here, and
     * light_sample() rejects them. */
    for (int i = first_emitter; i <= last_emitter; i++) {
      new_node.measure.add(flatten.emitters[i].measure);
    }
    const int num_emitters = last_emitter - first_emitter + 1;

    /* Preserve the type of the node, so that the kernel can do proper decision when sampling
     * node with multiple distant lights in it. */
    if (node->is_leaf()) {
      new_node.make_leaf(first_emitter, num_emitters);
    }
    else {
      new_node.make_distant(first_emitter, num_emitters);
    }
  }
  else {
    assert(node->is_inner());
    assert(new_node.is_inner());

    /* Specialize inner node. */
    LightTreeNode *left_node = node->get_inner().children[LightTree::left].get();
    LightTreeNode *right_node = node->get_inner().children[LightTree::right].get();

    /* Skip nodes that have only one child. We have a single bit trail for each
     * primitive, bit_skip is incremented in the child node to skip the bit for
     * this parent node. */
    LightTreeNode *only_node = nullptr;
    if (!(left_node->light_link.set_membership & light_link_mask)) {
      only_node = right_node;
    }
    else if (!(right_node->light_link.set_membership & light_link_mask)) {
      only_node = left_node;
    }
    if (only_node) {
      /* Can not share the node as its bit_skip will be modified.
       * Also don't store shareable_index so other branches of the tree that do not skip any nodes
       * do not share node created here. */
      const auto [only_index, only_measure] = light_tree_specialize_nodes_flatten(
          flatten, only_node, light_link_mask, depth + 1, knodes, next_node_index, false);

      assert(only_index != -1);
      knodes[only_index].bit_skip++;
      return std::make_pair(only_index, only_measure);
    }

    /* Create inner node. */
    node_index = next_node_index++;

    const auto [left_index, left_measure] = light_tree_specialize_nodes_flatten(
        flatten, left_node, light_link_mask, depth + 1, knodes, next_node_index);
    const auto [right_index, right_measure] = light_tree_specialize_nodes_flatten(
        flatten, right_node, light_link_mask, depth + 1, knodes, next_node_index);

    new_node.measure = left_measure;
    new_node.measure.add(right_measure);

    left_child = left_index;
    right_child = right_index;
  }

  /* Convert to kernel node. */
  if (knodes.size() <= node_index) {
    knodes.resize(node_index + 1);
  }
  light_tree_node_copy_to_device(knodes[node_index], new_node, left_child, right_child);

  if (can_share && node->light_link.shareable) {
    node->light_link.shared_node_index = node_index;
  }

  return std::make_pair(node_index, new_node.measure);
}

void LightManager::device_update_tree(Device * /*unused*/,
                                      DeviceScene *dscene,
                                      Scene *scene,
                                      Progress &progress)
{
  KernelIntegrator *kintegrator = &dscene->data.integrator;

  if (!kintegrator->use_light_tree) {
    return;
  }

  /* Update light tree. */
  progress.set_status("Updating Lights", "Computing tree");

  /* TODO: For now, we'll start with a smaller number of max lights in a node.
   * More benchmarking is needed to determine what number works best. */
  double start = time_dt();
  unique_ptr<LightTree> light_tree_ptr = make_unique<LightTree>(scene, dscene, progress, 8);
  LightTree &light_tree = *light_tree_ptr;
  LightTreeNode *root = light_tree.build(scene, dscene);
  light_update_time(scene, "device_update_tree (build)", start);
  if (progress.get_cancel()) {
    return;
  }

  /* Create arguments for recursive tree flatten. */
  start = time_dt();
  LightTreeFlatten flatten;
  flatten.scene = scene;
  flatten.emitters = light_tree.get_emitters();
  flatten.object_lookup_offset = dscene->object_lookup_offset.data();
  /* We want to create separate arrays corresponding to triangles and lights,
   * which will be used to index back into the light tree for PDF calculations. */
  const size_t num_object_rows = scene->object_manager->get_num_object_rows();
  flatten.light_array = dscene->light_to_tree.alloc(num_object_rows);
  /* Lights not in the tree have no entry: keep their lookups deterministic. */
  std::fill_n(flatten.light_array, num_object_rows, 0u);
  flatten.triangle_array = dscene->triangle_to_tree.alloc(light_tree.num_triangles);

  /* Allocate emitters */
  const size_t num_emitters = light_tree.num_emitters();
  KernelLightTreeEmitter *kemitters = dscene->light_tree_emitters.alloc(num_emitters);

  /* Update integrator state. */
  kintegrator->use_direct_light = num_emitters > 0;

  /* Test if light linking is used. */
  const bool use_light_linking = root && (light_tree.light_link_receiver_used != 1);
  KernelLightLinkSet *klight_link_sets = dscene->data.light_link_sets;
  memset(klight_link_sets, 0, sizeof(dscene->data.light_link_sets));

  LOG_INFO << "Use light tree with " << num_emitters << " emitters and " << light_tree.num_nodes
           << " nodes.";

  if (!use_light_linking) {
    /* Regular light tree without linking. */
    KernelLightTreeNode *knodes = dscene->light_tree_nodes.alloc(light_tree.num_nodes);

    if (root) {
      int next_node_index = 0;
      light_tree_flatten(flatten, root, knodes, kemitters, next_node_index);
    }
  }
  else {
    int next_node_index = 0;

    vector<KernelLightTreeNode> light_link_nodes;

    /* Write primitives, and any subtrees for instances. */
    if (root) {
      /* Reserve enough size of all instance subtrees, then shrink back to
       * actual number of nodes used. */
      light_link_nodes.resize(light_tree.num_nodes);
      light_tree_emitters_copy_and_flatten(
          flatten, root, light_link_nodes.data(), kemitters, next_node_index);
      light_link_nodes.resize(next_node_index);
    }

    /* Specialized light trees for linking. */
    for (uint64_t tree_index = 0; tree_index < LIGHT_LINK_SET_MAX; tree_index++) {
      const uint64_t tree_mask = uint64_t(1) << tree_index;
      if (!(light_tree.light_link_receiver_used & tree_mask)) {
        continue;
      }

      if (root) {
        klight_link_sets[tree_index].light_tree_root =
            light_tree_specialize_nodes_flatten(
                flatten, root, tree_mask, 0, light_link_nodes, next_node_index)
                .first;
      }
    }

    /* Allocate and copy nodes into device array. */
    KernelLightTreeNode *knodes = dscene->light_tree_nodes.alloc(light_link_nodes.size());
    memcpy(knodes, light_link_nodes.data(), light_link_nodes.size() * sizeof(*knodes));

    LOG_INFO << "Specialized light tree for light linking, with "
             << light_link_nodes.size() - light_tree.num_nodes << " additional nodes.";
  }
  light_update_time(scene, "device_update_tree (flatten)", start);

  /* Copy arrays to device. */
  start = time_dt();
  dscene->light_tree_nodes.copy_to_device();
  dscene->light_tree_emitters.copy_to_device();
  dscene->light_to_tree.copy_to_device();
  dscene->object_lookup_offset.copy_to_device();
  dscene->triangle_to_tree.copy_to_device();
  light_update_time(scene, "device_update_tree (copy to device)", start);

  /* What the refit needs to tell an energy-only update. */
  LightTreeState &state = *light_tree_state;
  state.light_link_receiver_used = use_light_linking ? light_tree.light_link_receiver_used : 1;
  state.shaders = light_tree_refit_shaders(scene);
  state.lights = light_tree_refit_lights(scene);
  state.objects = light_tree_objects(scene);
  state.triangle_emission = triangle_emission;
  state.valid = true;

  /* Freeing the millions of nodes of a large tree takes about 0.1 s: do it off the update path,
   * the device arrays above no longer refer to the tree. Inline when there is no other thread. */
  LightTree *old_tree = light_tree_ptr.release();
  auto free_tree = [old_tree] {
    const double free_start = time_dt();
    delete old_tree;
    LOG_DEBUG << "Light tree freed in " << time_dt() - free_start << " s.";
  };
  /* The host may also limit TBB to one thread (husk -j 1): without workers the task only runs
   * when this thread waits, and the destructor waiting on another thread would hang. */
  if (TaskScheduler::max_concurrency() <= 1 ||
      tbb::global_control::active_value(tbb::global_control::max_allowed_parallelism) <= 1)
  {
    free_tree();
  }
  else {
    light_tree_state->free_pool.push(free_tree);
  }
}

const char *LightManager::light_tree_refit_blocker(Scene *scene) const
{
  /* Unset: interactive renders only, so final renders stay as before. 0: never, 1: always. */
  static const int refit_env = [] {
    const char *str = getenv("CYCLES_LIGHT_TREE_REFIT");
    return str ? atoi(str) : -1;
  }();
  const LightTreeState &state = *light_tree_state;

  if (refit_env == 0) {
    return "disabled by CYCLES_LIGHT_TREE_REFIT=0";
  }
  if (refit_env == -1 && scene->params.background) {
    return "final render";
  }
  if (!state.valid || !scene->integrator->get_use_light_tree()) {
    return "no light tree";
  }
  /* Geometry, added and removed objects, moved emissive objects, IES and the emitter set. */
  if (update_flags & ~(SHADER_MODIFIED | SHADER_COMPILED | LIGHT_MODIFIED | OBJECT_MODIFIED)) {
    return "not only emission and other objects changed";
  }
  /* The emission sampling decides which triangles are emitters and their bounding cones. */
  if (state.shaders != light_tree_refit_shaders(scene)) {
    return "emission sampling changed";
  }
  /* Enabled lights (whose device index the tree stores), their bounds, cones and light sets. */
  if (state.lights != light_tree_refit_lights(scene)) {
    return "lights changed";
  }
  /* Indices, visibility and light linking of the objects. */
  if ((update_flags & OBJECT_MODIFIED) && state.objects != light_tree_objects(scene)) {
    return "objects changed";
  }
  return nullptr;
}

static float light_tree_refit_node(KernelLightTreeNode *knodes,
                                   const KernelLightTreeEmitter *kemitters,
                                   const int index,
                                   vector<bool> &done);

/* The energy below a node: the sum of its emitters for a leaf, of its children otherwise. */
static float light_tree_refit_children(KernelLightTreeNode *knodes,
                                       const KernelLightTreeEmitter *kemitters,
                                       const int index,
                                       vector<bool> &done)
{
  const KernelLightTreeNode &knode = knodes[index];
  if (knode.type >= LIGHT_TREE_LEAF) {
    float energy = 0.0f;
    for (int i = 0; i < knode.num_emitters; i++) {
      energy += kemitters[knode.leaf.first_emitter + i].energy;
    }
    return energy;
  }
  assert(knode.type == LIGHT_TREE_INNER);
  return light_tree_refit_node(knodes, kemitters, knode.inner.left_child, done) +
         light_tree_refit_node(knodes, kemitters, knode.inner.right_child, done);
}

/* Set the energy of a node to the one below it. Nodes shared by light linking trees once. */
static float light_tree_refit_node(KernelLightTreeNode *knodes,
                                   const KernelLightTreeEmitter *kemitters,
                                   const int index,
                                   vector<bool> &done)
{
  if (!done[index]) {
    knodes[index].energy = light_tree_refit_children(knodes, kemitters, index, done);
    done[index] = true;
  }
  return knodes[index].energy;
}

/* The topology, bounds and cones of the light tree depend on geometry, the emission sampling and
 * the lights, not on energies, so an energy-only edit (emission strength or colour, light
 * strength) keeps them: recompute the energies of the emitters as the build does, sum them up the
 * flattened nodes and upload. The tree stays valid, the build's split heuristic would only have
 * chosen other splits for strongly non-uniform energy changes, which costs noise, not bias. */
bool LightManager::device_update_tree_refit(DeviceScene *dscene, Scene *scene)
{
  const double start = time_dt();
  KernelLightTreeEmitter *kemitters = dscene->light_tree_emitters.data();
  KernelLightTreeNode *knodes = dscene->light_tree_nodes.data();
  const int num_emitters = int(dscene->light_tree_emitters.size());
  const int num_nodes = int(dscene->light_tree_nodes.size());

  /* Lights and triangles. The kernel tells them apart like this (kernel/light/tree.h). */
  std::atomic<bool> valid = true;
  parallel_for(0, num_emitters, [&](const int i) {
    KernelLightTreeEmitter &kemitter = kemitters[i];
    int prim_id = kemitter.light.id;
    if (prim_id >= 0) {
      if (kemitter.object_id == OBJECT_NONE) {
        return; /* Mesh instance, below. */
      }
      const Object *object = light_tree_object_for_row(scene, kemitter.object_id);
      prim_id -= int(static_cast<const Mesh *>(object->get_geometry())->prim_offset);
    }
    const float energy = LightTreeEmitter(scene, prim_id, kemitter.object_id).measure.energy;
    /* The build leaves emitters without energy out of the bounds and cones of their nodes. */
    if (!isfinite_safe(energy) || (kemitter.energy == 0.0f && energy != 0.0f)) {
      valid = false;
    }
    kemitter.energy = energy;
  });
  if (!valid) {
    LOG_DEBUG << "Light tree refit not possible: an emitter gained energy or has no finite one.";
    return false;
  }

  /* Mesh instances: the energy of the mesh subtree (in object space unless the transform is
   * applied), transformed like the build does. */
  vector<bool> done(num_nodes, false);
  vector<std::pair<int, int>> mesh_emitters; /* Emitter, node holding the mesh subtree. */
  std::unordered_map<int, float> subtree_energy;
  for (int i = 0; i < num_emitters; i++) {
    const KernelLightTreeEmitter &kemitter = kemitters[i];
    if (kemitter.light.id < 0 || kemitter.object_id != OBJECT_NONE) {
      continue;
    }
    const KernelLightTreeNode &knode = knodes[kemitter.mesh.node_id];
    const int reference = (knode.type == LIGHT_TREE_INSTANCE) ? knode.instance.reference :
                                                                kemitter.mesh.node_id;
    mesh_emitters.emplace_back(i, reference);
    if (subtree_energy.find(reference) == subtree_energy.end()) {
      /* Not the reference node itself: its energy is the one of its own object. */
      subtree_energy[reference] = light_tree_refit_children(knodes, kemitters, reference, done);
    }
  }
  parallel_for(0, int(mesh_emitters.size()), [&](const int j) {
    KernelLightTreeEmitter &kemitter = kemitters[mesh_emitters[j].first];
    float energy = subtree_energy.find(mesh_emitters[j].second)->second;
    const int object_id = kemitter.mesh.object_id;
    Object *object = light_tree_object_for_row(scene, object_id);
    Mesh *mesh = static_cast<Mesh *>(object->get_geometry());
    float scale_squared;
    if (!mesh->transform_applied) {
      if (transform_uniform_scale(light_tree_row_tfm(object, object_id), scale_squared)) {
        energy *= scale_squared;
      }
      else {
        /* Non-uniform scale: the build counts the transformed triangles again. */
        energy = 0.0f;
        const size_t mesh_num_triangles = mesh->num_triangles();
        for (size_t i = 0; i < mesh_num_triangles; i++) {
          if (LightTree::triangle_usable_as_light(mesh, i)) {
            energy += LightTreeEmitter(scene, i, object_id, true).measure.energy;
          }
        }
      }
    }
    knodes[kemitter.mesh.node_id].energy = energy;
    kemitter.energy = energy;
  });

  /* The top level trees: one, or one per receiver light set with light linking. */
  if (num_nodes) {
    for (int tree_index = 0; tree_index < LIGHT_LINK_SET_MAX; tree_index++) {
      if (light_tree_state->light_link_receiver_used & (uint64_t(1) << tree_index)) {
        light_tree_refit_node(
            knodes, kemitters, dscene->data.light_link_sets[tree_index].light_tree_root, done);
      }
    }
  }
  light_tree_state->triangle_emission = triangle_emission;
  light_update_time(scene, "device_update_tree (refit)", start);

  const double copy_start = time_dt();
  dscene->light_tree_nodes.copy_to_device();
  dscene->light_tree_emitters.copy_to_device();
  light_update_time(scene, "device_update_tree (copy to device)", copy_start);

  LOG_INFO << "Light tree refit: updated the energies of " << num_emitters << " emitters and "
           << num_nodes << " nodes in " << time_dt() - start << " s, without a rebuild.";
  return true;
}

template<typename T> static vector<T> light_tree_array_copy(const device_vector<T> &array)
{
  return vector<T>(array.data(), array.data() + array.size());
}

template<typename T>
static void light_tree_array_restore(device_vector<T> &array, const vector<T> &copy)
{
  T *data = array.alloc(copy.size());
  std::copy(copy.begin(), copy.end(), data);
  array.copy_to_device();
}

/* CYCLES_LIGHT_TREE_VERIFY=1 (tests): after a refit, build the tree again and compare the energies
 * of the emitters and of the nodes (only the roots when the rebuild has another topology). A wrong
 * refit energy only adds noise, so renders cannot show it. The refit tree is put back afterwards. */
void LightManager::device_update_tree_refit_verify(Device *device,
                                                   DeviceScene *dscene,
                                                   Scene *scene,
                                                   Progress &progress)
{
  static const bool verify = [] {
    const char *str = getenv("CYCLES_LIGHT_TREE_VERIFY");
    return str && atoi(str) != 0;
  }();
  if (!verify) {
    return;
  }

  const vector<KernelLightTreeNode> nodes = light_tree_array_copy(dscene->light_tree_nodes);
  const vector<KernelLightTreeEmitter> emitters = light_tree_array_copy(
      dscene->light_tree_emitters);
  const vector<uint> light_to_tree = light_tree_array_copy(dscene->light_to_tree);
  const vector<uint> object_lookup_offset = light_tree_array_copy(dscene->object_lookup_offset);
  const vector<uint> triangle_to_tree = light_tree_array_copy(dscene->triangle_to_tree);
  KernelLightLinkSet light_link_sets[LIGHT_LINK_SET_MAX];
  memcpy(light_link_sets, dscene->data.light_link_sets, sizeof(light_link_sets));

  device_update_tree(device, dscene, scene, progress);
  if (progress.get_cancel()) {
    return;
  }

  const KernelLightTreeNode *knodes = dscene->light_tree_nodes.data();
  const KernelLightTreeEmitter *kemitters = dscene->light_tree_emitters.data();
  const size_t num_nodes = dscene->light_tree_nodes.size();
  const size_t num_emitters = dscene->light_tree_emitters.size();

  /* Emitter energies are equal, node sums only up to the float summation order. */
  const float tolerance = 1e-4f;
  auto differs = [tolerance](const float a, const float b) {
    return !(fabsf(a - b) <= tolerance * max(fabsf(a), fabsf(b)));
  };
  /* An emitter is a light (~device index), a triangle or a mesh instance (OBJECT_NONE). */
  auto key = [](const KernelLightTreeEmitter &kemitter) {
    return (uint64_t(uint(kemitter.object_id)) << 32) | uint(kemitter.light.id);
  };

  /* The rebuild may order the emitters differently. */
  std::unordered_map<uint64_t, float> rebuild_energy;
  for (size_t i = 0; i < num_emitters; i++) {
    rebuild_energy[key(kemitters[i])] = kemitters[i].energy;
  }
  bool same_topology = nodes.size() == num_nodes && emitters.size() == num_emitters &&
                       memcmp(light_link_sets,
                              dscene->data.light_link_sets,
                              sizeof(light_link_sets)) == 0;
  /* Emitters of the refit missing in the rebuild count as mismatches, extra ones of the rebuild
   * by the difference in count. */
  size_t emitter_mismatches = (num_emitters > emitters.size()) ? num_emitters - emitters.size() :
                                                                 0;
  size_t first_emitter = emitters.size();
  float first_emitter_refit = 0.0f;
  float first_emitter_rebuild = 0.0f;
  for (size_t i = 0; i < emitters.size(); i++) {
    const auto it = rebuild_energy.find(key(emitters[i]));
    /* -1: the rebuild has no such emitter. */
    const float rebuild = (it == rebuild_energy.end()) ? -1.0f : it->second;
    if (differs(emitters[i].energy, rebuild)) {
      if (first_emitter == emitters.size()) {
        first_emitter = i;
        first_emitter_refit = emitters[i].energy;
        first_emitter_rebuild = rebuild;
      }
      emitter_mismatches++;
    }
    if (same_topology &&
        (key(emitters[i]) != key(kemitters[i]) || emitters[i].bit_trail != kemitters[i].bit_trail))
    {
      same_topology = false;
    }
  }

  for (size_t i = 0; same_topology && i < num_nodes; i++) {
    const KernelLightTreeNode &a = nodes[i];
    const KernelLightTreeNode &b = knodes[i];
    same_topology = a.type == b.type && a.num_emitters == b.num_emitters &&
                    a.inner.left_child == b.inner.left_child &&
                    (a.type != LIGHT_TREE_INNER || a.inner.right_child == b.inner.right_child) &&
                    a.bit_trail == b.bit_trail && a.bit_skip == b.bit_skip;
  }
  /* Every node with the same topology, else the root of every light linking tree: its energy is
   * the sum of the whole tree whatever the splits. */
  vector<std::pair<uint, uint>> compare_nodes; /* Refit node, rebuild node. */
  if (same_topology) {
    for (size_t i = 0; i < num_nodes; i++) {
      compare_nodes.emplace_back(uint(i), uint(i));
    }
  }
  else if (!nodes.empty() && num_nodes) {
    for (int tree_index = 0; tree_index < LIGHT_LINK_SET_MAX; tree_index++) {
      if (light_tree_state->light_link_receiver_used & (uint64_t(1) << tree_index)) {
        compare_nodes.emplace_back(light_link_sets[tree_index].light_tree_root,
                                   dscene->data.light_link_sets[tree_index].light_tree_root);
      }
    }
  }
  size_t node_mismatches = 0;
  std::pair<uint, uint> first_node(0, 0);
  for (const std::pair<uint, uint> &node : compare_nodes) {
    if (differs(nodes[node.first].energy, knodes[node.second].energy)) {
      if (node_mismatches++ == 0) {
        first_node = node;
      }
    }
  }

  const char *compared = same_topology ? " nodes (same topology)" :
                                         " tree roots (the rebuild has another topology)";
  if (emitter_mismatches == 0 && node_mismatches == 0) {
    LOG_INFO << "light tree refit verify: OK, " << emitters.size() << " emitters and "
             << compare_nodes.size() << compared << " agree within " << tolerance
             << " relative.";
  }
  else {
    LOG_WARNING << "light tree refit verify: FAILED, " << emitter_mismatches << " of "
                << emitters.size() << " emitters (rebuild " << num_emitters << ") and "
                << node_mismatches << " of " << compare_nodes.size() << compared
                << " differ by more than " << tolerance << " relative. First emitter "
                << first_emitter << ": refit " << first_emitter_refit << ", rebuild "
                << first_emitter_rebuild << " (-1: missing); first node " << first_node.first
                << ": refit " << (node_mismatches ? nodes[first_node.first].energy : 0.0f)
                << ", rebuild " << (node_mismatches ? knodes[first_node.second].energy : 0.0f)
                << ".";
  }

  /* Render with the refit tree, as without the verify. */
  light_tree_array_restore(dscene->light_tree_nodes, nodes);
  light_tree_array_restore(dscene->light_tree_emitters, emitters);
  light_tree_array_restore(dscene->light_to_tree, light_to_tree);
  light_tree_array_restore(dscene->object_lookup_offset, object_lookup_offset);
  light_tree_array_restore(dscene->triangle_to_tree, triangle_to_tree);
  memcpy(dscene->data.light_link_sets, light_link_sets, sizeof(light_link_sets));
}

static void background_cdf(int start,
                           const int end,
                           const int res_x,
                           const int res_y,
                           const vector<float3> *pixels,
                           float2 *cond_cdf)
{
  const int cdf_width = res_x + 1;
  /* Conditional CDFs (rows, U direction). */
  for (int i = start; i < end; i++) {
    const float sin_theta = sinf(M_PI_F * (i + 0.5f) / res_y);
    float3 env_color = (*pixels)[i * res_x];
    float ave_luminance = average(fabs(env_color));

    cond_cdf[i * cdf_width].x = ave_luminance * sin_theta;
    cond_cdf[i * cdf_width].y = 0.0f;

    for (int j = 1; j < res_x; j++) {
      env_color = (*pixels)[i * res_x + j];
      ave_luminance = average(fabs(env_color));

      cond_cdf[i * cdf_width + j].x = ave_luminance * sin_theta;
      cond_cdf[i * cdf_width + j].y = cond_cdf[i * cdf_width + j - 1].y +
                                      cond_cdf[i * cdf_width + j - 1].x / res_x;
    }

    const float cdf_total = cond_cdf[i * cdf_width + res_x - 1].y +
                            cond_cdf[i * cdf_width + res_x - 1].x / res_x;

    /* stuff the total into the brightness value for the last entry, because
     * we are going to normalize the CDFs to 0.0 to 1.0 afterwards */
    cond_cdf[i * cdf_width + res_x].x = cdf_total;

    if (cdf_total > 0.0f) {
      const float cdf_total_inv = 1.0f / cdf_total;
      for (int j = 1; j < res_x; j++) {
        cond_cdf[i * cdf_width + j].y *= cdf_total_inv;
      }
    }

    cond_cdf[i * cdf_width + res_x].y = 1.0f;
  }
}

void LightManager::device_update_background(Device *device,
                                            DeviceScene *dscene,
                                            Scene *scene,
                                            Progress &progress)
{
  KernelIntegrator *kintegrator = &dscene->data.integrator;
  KernelBackground *kbackground = &dscene->data.background;
  BackgroundLight *background_light = nullptr;

  bool background_mis = false;

  /* find background light */
  for (Object *object : scene->objects) {
    if (!object->get_geometry()->is_light()) {
      continue;
    }

    Light *light = static_cast<Light *>(object->get_geometry());
    if (light->is_background_light() && light->is_enabled) {
      background_light = static_cast<BackgroundLight *>(light);
      background_mis |= light->use_mis;
    }
  }

  kbackground->portal_weight = kintegrator->num_portals > 0 ? 1.0f : 0.0f;
  kbackground->map_weight = background_mis ? 1.0f : 0.0f;
  kbackground->sun_weight = 0.0f;

  /* no background light found, signal renderer to skip sampling */
  if (!background_light || !background_light->is_enabled) {
    kbackground->map_res_x = 0;
    kbackground->map_res_y = 0;
    kbackground->map_dD = FLT_MAX;
    /* Portals only guide the sampling of a background light: without one, MIS would look up
     * the light tree with an invalid background object index. */
    kbackground->use_mis = false;
    return;
  }

  progress.set_status("Updating Lights", "Importance map");

  int2 environment_res = make_int2(0, 0);
  Shader *shader = scene->background->get_shader(scene);
  int num_suns = 0;
  float sun_average_radiance = 0.0f;
  for (ShaderNode *node : shader->graph->nodes) {
    if (node->type == EnvironmentTextureNode::get_node_type()) {
      EnvironmentTextureNode *env = (EnvironmentTextureNode *)node;
      if (!env->handle.empty()) {
        const ImageMetaData metadata = env->handle.metadata(progress);
        environment_res.x = max(environment_res.x, (int)metadata.width);
        environment_res.y = max(environment_res.y, (int)metadata.height);
      }
    }
    if (node->type == SkyTextureNode::get_node_type()) {
      SkyTextureNode *sky = (SkyTextureNode *)node;
      if (sky->get_sun_disc()) {
        /* Ensure that the input coordinates aren't transformed before they reach the node.
         * If that is the case, the logic used for sampling the Sun's location does not work
         * and we have to fall back to map-based sampling. */
        const ShaderInput *vec_in = sky->input("Vector");
        if (vec_in && vec_in->link && vec_in->link->parent) {
          ShaderNode *vec_src = vec_in->link->parent;
          if ((vec_src->type != TextureCoordinateNode::get_node_type()) ||
              (vec_in->link != vec_src->output("Generated")))
          {
            environment_res.x = max(environment_res.x, 4096);
            environment_res.y = max(environment_res.y, 2048);
            continue;
          }
        }

        /* Determine Sun direction from lat/long and texture mapping. */
        const float latitude = sky->get_sun_elevation();
        const float longitude = sky->get_sun_rotation() + M_PI_2_F;
        float3 sun_direction = make_float3(
            cosf(latitude) * cosf(longitude), cosf(latitude) * sinf(longitude), sinf(latitude));
        const Transform sky_transform = transform_inverse(sky->tex_mapping.compute_transform());
        sun_direction = transform_direction(&sky_transform, sun_direction);

        /* Pack Sun direction and size. */
        const float half_angle = sky->get_sun_size() * 0.5f;
        kbackground->sun = make_float4(sun_direction, half_angle);

        /* Empirical value */
        kbackground->sun_weight = 4.0f;
        sun_average_radiance = sky->get_sun_average_radiance();
        environment_res.x = max(environment_res.x, 512);
        environment_res.y = max(environment_res.y, 256);
        num_suns++;
      }
    }
  }

  /* If there's more than one Sun, fall back to map sampling instead. */
  kbackground->use_sun_guiding = (num_suns == 1);
  if (!kbackground->use_sun_guiding) {
    kbackground->sun_weight = 0.0f;
    if (num_suns > 1) {
      environment_res.x = max(environment_res.x, 4096);
      environment_res.y = max(environment_res.y, 2048);
    }
  }

  /* Enable MIS for background sampling if any strategy is active. */
  kbackground->use_mis = (kbackground->portal_weight + kbackground->map_weight +
                          kbackground->sun_weight) > 0.0f;

  /* get the resolution from the light's size (we stuff it in there) */
  int2 res = make_int2(background_light->get_map_resolution(),
                       background_light->get_map_resolution() / 2);
  /* If the resolution isn't set manually, try to find an environment texture. */
  if (res.x == 0) {
    res = environment_res;
    if (res.x > 0 && res.y > 0) {
      LOG_INFO << "Automatically set World MIS resolution to " << res.x << " by " << res.y;
    }
  }
  /* If it's still unknown, just use the default. */
  if (res.x == 0 || res.y == 0) {
    res = make_int2(1024, 512);
    LOG_INFO << "Setting World MIS resolution to default";
  }
  kbackground->map_res_x = res.x;
  kbackground->map_res_y = res.y;

  /* Minimum ray differential for one importance map pixels, using the minimum of both
   * dimensions to account for non-square maps.
   * See #background_light_clamp_dD for motivation. */
  kbackground->map_dD = (kbackground->map_weight > 0.0f && res.x > 0 && res.y > 0) ?
                            min(M_PI_F / res.y, M_2PI_F / res.x) :
                            FLT_MAX;

  /* Shader evaluation reads the per row object tables: upload them if still pending. */
  scene->object_manager->device_upload_row_tables(dscene);
  vector<float3> pixels;
  shade_background_pixels(device, dscene, res.x, res.y, pixels, progress);

  if (progress.get_cancel()) {
    return;
  }

  /* MIS compensation (Karlik et al. 2019, "MIS Compensation: Optimizing Sampling Techniques in
   * Multiple Importance Sampling"): BSDF sampling, MIS-combined with the map, already covers the
   * directions where the world is near its average, so sample the map by its excess over the
   * average only. Not when the world is uniform: nothing would be left to sample. The light tree
   * keeps the average radiance of the world itself. */
  float compensated_average_radiance = -1.0f;
  if (scene->integrator->get_use_background_mis_compensation()) {
    double weighted_sum = 0.0;
    for (int y = 0; y < res.y; y++) {
      const float sin_theta = sinf(M_PI_F * (y + 0.5f) / res.y);
      for (int x = 0; x < res.x; x++) {
        weighted_sum += average(fabs(pixels[y * res.x + x])) * sin_theta;
      }
    }
    /* Per solid angle: the sines of the rows sum to 2 / pi per pixel. */
    const float average_radiance = float(weighted_sum / (double(res.x) * res.y)) * M_PI_2_F;
    bool has_excess = false;
    for (const float3 &pixel : pixels) {
      has_excess |= average(fabs(pixel)) > average_radiance;
    }
    if (has_excess) {
      for (float3 &pixel : pixels) {
        pixel = make_float3(max(average(fabs(pixel)) - average_radiance, 0.0f));
      }
      compensated_average_radiance = average_radiance;
    }
    LOG_INFO << "Background MIS compensation " << (has_excess ? "on" : "off (uniform world)")
             << ", average radiance " << average_radiance;
  }

  /* build row distributions and column distribution for the infinite area environment light */
  const int cdf_width = res.x + 1;
  float2 *marg_cdf = dscene->light_background_marginal_cdf.alloc(res.y + 1);
  float2 *cond_cdf = dscene->light_background_conditional_cdf.alloc(cdf_width * res.y);

  const double time_start = time_dt();

  /* Create CDF in parallel. */
  const int rows_per_task = divide_up(10240, res.x);
  parallel_for(blocked_range<size_t>(0, res.y, rows_per_task),
               [&](const blocked_range<size_t> &r) {
                 background_cdf(r.begin(), r.end(), res.x, res.y, &pixels, cond_cdf);
               });

  /* marginal CDFs (column, V direction, sum of rows) */
  marg_cdf[0].x = cond_cdf[res.x].x;
  marg_cdf[0].y = 0.0f;

  for (int i = 1; i < res.y; i++) {
    marg_cdf[i].x = cond_cdf[i * cdf_width + res.x].x;
    marg_cdf[i].y = marg_cdf[i - 1].y + marg_cdf[i - 1].x / res.y;
  }

  const float cdf_total = marg_cdf[res.y - 1].y + marg_cdf[res.y - 1].x / res.y;
  marg_cdf[res.y].x = cdf_total;

  const float map_average_radiance = (compensated_average_radiance >= 0.0f) ?
                                         compensated_average_radiance :
                                         cdf_total * M_PI_2_F;
  if (sun_average_radiance > 0.0f) {
    /* The weighting here is just a heuristic that was empirically determined.
     * The Sun's average radiance is much higher than the map's average radiance,
     * but we don't want to weight the background light too much because
     * visibility is not accounted for anyway. */
    background_light->set_average_radiance(0.8f * map_average_radiance +
                                           0.2f * sun_average_radiance);
  }
  else {
    background_light->set_average_radiance(map_average_radiance);
  }

  if (cdf_total > 0.0f) {
    for (int i = 1; i < res.y; i++) {
      marg_cdf[i].y /= cdf_total;
    }
  }

  marg_cdf[res.y].y = 1.0f;

  LOG_DEBUG << "Background MIS build time " << time_dt() - time_start;

  /* update device */
  dscene->light_background_marginal_cdf.copy_to_device();
  dscene->light_background_conditional_cdf.copy_to_device();
}

/* The light tree's estimate of each emissive triangle of a mesh whose shader varies over it (a
 * texture): the average emission over the triangle, evaluated on the device at a few points per
 * triangle, in place of one estimate per shader (`LightTreeEmitter`). Triangles with constant
 * emission keep the shader's exact value. An instanced mesh shares the estimate of its first
 * object. */
void LightManager::device_update_triangle_emission(Device *device,
                                                   DeviceScene *dscene,
                                                   Scene *scene,
                                                   Progress &progress)
{
  /* IES profiles, and the tags of a host that asks for a full update. The shaders of lights tag
   * this manager too: Scene::device_update looks for the ones of geometry. */
  if (update_flags & ~(LIGHT_MODIFIED | LIGHT_ADDED | LIGHT_REMOVED | OBJECT_MANAGER |
                       OBJECT_MODIFIED | SHADER_MODIFIED | SHADER_COMPILED))
  {
    need_update_triangle_emission = true;
  }
  if (!dscene->data.integrator.use_light_tree ||
      !scene->integrator->get_use_light_tree_textured_emission())
  {
    triangle_emission.clear();
    need_update_triangle_emission = true;
    return;
  }
  if (!need_update_triangle_emission) {
    return;
  }
  triangle_emission.clear();

  /* Meshes with textured emission, the object row to evaluate them with, their triangles. */
  struct TexturedMesh {
    const Mesh *mesh;
    int object;
    vector<int> triangles;
  };
  vector<TexturedMesh> meshes;
  unordered_set<const Mesh *> seen;
  size_t num_triangles = 0;
  for (Object *object : scene->objects) {
    if (object->get_geometry()->is_light() || !object->usable_as_light()) {
      continue;
    }
    Mesh *mesh = static_cast<Mesh *>(object->get_geometry());
    if (!seen.insert(mesh).second) {
      continue;
    }
    TexturedMesh textured{mesh, object->get_device_index(0), {}};
    const size_t mesh_num_triangles = mesh->num_triangles();
    for (size_t i = 0; i < mesh_num_triangles; i++) {
      if (LightTree::triangle_usable_as_light(mesh, i) &&
          !static_cast<const Shader *>(mesh->get_used_shaders()[mesh->get_shader()[i]])
               ->emission_is_constant)
      {
        textured.triangles.push_back(int(i));
      }
    }
    if (!textured.triangles.empty()) {
      num_triangles += textured.triangles.size();
      meshes.push_back(std::move(textured));
    }
  }
  if (meshes.empty()) {
    need_update_triangle_emission = false;
    return;
  }

  /* About a million evaluations in all: many points per triangle for a few large triangles (a
   * textured quad), one per triangle for dense meshes. */
  const int num_samples = clamp(int((1 << 20) / num_triangles), 1, 64);
  /* A lone sample should integrate linear emission exactly. The usual R2 seed lands on
   * the opposite edge and misses the first vertex's contribution entirely. */
  const float sample_origin = (num_samples == 1) ? 1.0f / 3.0f : 0.5f;
  const int size = int(num_triangles) * num_samples;
  const double start = time_dt();

  progress.set_status("Updating Lights", "Textured emission");
  scene->object_manager->device_upload_row_tables(dscene);
  device->const_copy_to("data", &dscene->data, sizeof(dscene->data));
  ShaderEval shader_eval(device, progress);
  const bool success = shader_eval.eval(
      SHADER_EVAL_BACKGROUND,
      size,
      3,
      [&](device_vector<KernelShaderEvalInput> &d_input) {
        KernelShaderEvalInput *d_input_data = d_input.data();
        int k = 0;
        for (const TexturedMesh &textured : meshes) {
          for (const int triangle : textured.triangles) {
            for (int s = 0; s < num_samples; s++) {
              /* R2 sequence over the unit square, folded onto the triangle. */
              float u = fractf(sample_origin + s * 0.7548776662f);
              float v = fractf(sample_origin + s * 0.5698402910f);
              if (u + v > 1.0f) {
                u = 1.0f - u;
                v = 1.0f - v;
              }
              KernelShaderEvalInput in;
              /* A negative prim selects the triangle evaluation (kernel_triangle_emission_evaluate). */
              in.object = textured.object;
              in.prim = -1 - int(textured.mesh->prim_offset + triangle);
              in.u = u;
              in.v = v;
              d_input_data[k++] = in;
            }
          }
        }
        return size;
      },
      [&](device_vector<float> &d_output) {
        const float *d_output_data = d_output.data();
        int k = 0;
        for (const TexturedMesh &textured : meshes) {
          vector<float> &estimates = triangle_emission[textured.mesh];
          estimates.resize(textured.mesh->num_triangles(), -1.0f);
          double mesh_sum = 0.0;
          for (const int triangle : textured.triangles) {
            float sum = 0.0f;
            for (int s = 0; s < num_samples; s++, k++) {
              sum += (d_output_data[k * 3 + 0] + d_output_data[k * 3 + 1] +
                      d_output_data[k * 3 + 2]) *
                     (1.0f / 3.0f);
            }
            estimates[triangle] = sum / num_samples;
            mesh_sum += estimates[triangle];
          }
          /* A triangle whose points all missed a small bright spot keeps a share of the mesh's
           * average, so that light sampling still finds it. A mesh seen as black on every point
           * keeps the shader's estimate. */
          const float floor = 0.05f * float(mesh_sum / textured.triangles.size());
          if (floor == 0.0f) {
            triangle_emission.erase(textured.mesh);
            continue;
          }
          for (const int triangle : textured.triangles) {
            estimates[triangle] = max(estimates[triangle], floor);
          }
        }
      });

  /* A cancelled evaluation runs again. */
  if (!success || progress.get_cancel()) {
    return;
  }
  need_update_triangle_emission = false;

  LOG_INFO << "Light tree textured emission: " << num_triangles << " triangles of "
           << meshes.size() << " meshes, " << num_samples << " points each, in "
           << time_dt() - start << " s";
}

float LightManager::get_triangle_emission(const Mesh *mesh, const int prim) const
{
  const auto it = triangle_emission.find(mesh);
  return (it == triangle_emission.end()) ? -1.0f : it->second[prim];
}

void LightManager::count_lights(KernelIntegrator *kintegrator, const Scene *scene)
{
  size_t num_lights = 0;
  size_t num_portals = 0;
  size_t num_background_lights = 0;
  size_t num_distant_lights = 0;

  for (const Object *object : scene->objects) {
    if (!object->get_geometry()->is_light()) {
      continue;
    }

    const Light *light = static_cast<const Light *>(object->get_geometry());
    if (light->is_enabled) {
      num_lights++;
      num_distant_lights += light->is_distant_light();
      num_background_lights += light->is_background_light();
    }
    num_portals += light->is_portal_light();
  }

  /* Update integrator settings. */
  kintegrator->num_lights = num_lights;
  kintegrator->num_distant_lights = num_distant_lights;
  kintegrator->num_background_lights = num_background_lights;
  kintegrator->num_portals = num_portals;
  kintegrator->portal_offset = num_lights;
}

void LightManager::device_update_lights(DeviceScene *dscene, Scene *scene)
{
  KernelIntegrator *kintegrator = &dscene->data.integrator;
  kintegrator->use_light_tree = scene->integrator->get_use_light_tree();
  /* Keep the existing sampling distribution until the World noise changes are reviewed.
   * A process-wide setting keeps cached trees and their candidate estimates in sync. */
  static const bool world_radiance_only = [] {
    const char *str = getenv("CYCLES_LIGHT_TREE_WORLD_RADIANCE_ONLY");
    return str && atoi(str) == 1;
  }();
  kintegrator->use_world_radiance_only = world_radiance_only;
  kintegrator->use_light_mis = scene->use_light_mis();

  /* Create KernelLight for every portal and enabled light in the scene. */
  count_lights(kintegrator, scene);
  KernelLight *klights = dscene->lights.alloc(kintegrator->num_lights + kintegrator->num_portals);

  int light_index = 0;
  int portal_index = kintegrator->num_lights;

  for (const Object *object : scene->objects) {
    if (!object->get_geometry()->is_light()) {
      continue;
    }

    const Light *light = static_cast<const Light *>(object->get_geometry());
    if (light->is_portal_light()) {
      light->copy_to_kernel(klights + portal_index, scene, object);
      portal_index++;
    }
    else if (light->is_enabled) {
      light->copy_to_kernel(klights + light_index, scene, object);
      light_index++;
      /* The object manager picks the last background light, which may be disabled and so have
       * no light tree entry for the forward MIS lookup: use the enabled one. */
      if (light->is_background_light()) {
        dscene->data.background.object_index = object->index;
      }
    }
  }

  LOG_INFO << "Number of lights sent to the device: " << kintegrator->num_lights;

  dscene->lights.copy_to_device();
}

/* The light candidates' emission estimate of each light, without its strength: the shader's
 * constant emission, or for a light whose shader varies (a texture) the shader's average over the
 * light, evaluated on the device. An area light also gets the averages of the cells of a coarse
 * grid over it (LIGHT_EMISSION_GRID), after the lights' entries; `w` of its entry is the grid's
 * offset, 0 for none. Only with light candidates: one render without them needs none, and the
 * array is left out when every light is constant. */
void LightManager::device_update_light_emission(Device *device,
                                                DeviceScene *dscene,
                                                Scene *scene,
                                                Progress &progress)
{
  KernelIntegrator *kintegrator = &dscene->data.integrator;
  dscene->light_emission.free();
  kintegrator->use_light_emission = false;
  if ((scene->integrator->get_light_candidates() <= 1 &&
       scene->integrator->get_volume_light_candidates() <= 1) ||
      !kintegrator->use_light_tree)
  {
    return;
  }

  const int num_lights = kintegrator->num_lights;
  const KernelLight *klights = dscene->lights.data();
  const KernelShader *kshaders = dscene->shaders.data();
  vector<int> varying;
  for (int i = 0; i < num_lights; i++) {
    if (klights[i].type != LIGHT_BACKGROUND &&
        !(kshaders[klights[i].shader_id & SHADER_MASK].flags & SD_HAS_CONSTANT_EMISSION))
    {
      varying.push_back(i);
    }
  }
  if (varying.empty()) {
    return;
  }

  int num_grids = 0;
  for (const int i : varying) {
    num_grids += (klights[i].type == LIGHT_AREA);
  }
  constexpr int cells = LIGHT_EMISSION_GRID * LIGHT_EMISSION_GRID;
  float4 *emission = dscene->light_emission.alloc(num_lights + num_grids * cells);
  for (int i = 0; i < num_lights; i++) {
    const KernelShader &kshader = kshaders[klights[i].shader_id & SHADER_MASK];
    emission[i] = make_float4(kshader.constant_emission[0],
                              kshader.constant_emission[1],
                              kshader.constant_emission[2],
                              0.0f);
  }

  /* A stratified grid of points on each varying light, each seen from its own direction. */
  constexpr int grid = 16;
  constexpr int num_samples = grid * grid;
  const int size = int(varying.size()) * num_samples;
  device->const_copy_to("data", &dscene->data, sizeof(dscene->data));
  ShaderEval shader_eval(device, progress);
  shader_eval.eval(
      SHADER_EVAL_BACKGROUND,
      size,
      3,
      [&](device_vector<KernelShaderEvalInput> &d_input) {
        KernelShaderEvalInput *d_input_data = d_input.data();
        for (int l = 0; l < varying.size(); l++) {
          for (int s = 0; s < num_samples; s++) {
            KernelShaderEvalInput in;
            /* A negative object selects the light evaluation (kernel_light_emission_evaluate). */
            in.object = -1 - varying[l];
            in.prim = s;
            in.u = (s % grid + 0.5f) / grid;
            in.v = (s / grid + 0.5f) / grid;
            d_input_data[l * num_samples + s] = in;
          }
        }
        return size;
      },
      [&](device_vector<float> &d_output) {
        const float *d_output_data = d_output.data();
        int grid_offset = num_lights;
        for (int l = 0; l < varying.size(); l++) {
          constexpr int sub = grid / LIGHT_EMISSION_GRID;
          float3 cell_sum[cells] = {};
          int cell_count[cells] = {};
          for (int s = 0; s < num_samples; s++) {
            const float *out = d_output_data + (l * num_samples + s) * 3;
            if (out[0] >= 0.0f) {
              const int cell = (s / grid / sub) * LIGHT_EMISSION_GRID + (s % grid) / sub;
              cell_sum[cell] += make_float3(out[0], out[1], out[2]);
              cell_count[cell]++;
            }
          }
          float3 sum = zero_float3();
          int count = 0;
          for (int c = 0; c < cells; c++) {
            sum += cell_sum[c];
            count += cell_count[c];
          }
          /* No emission found keeps the shader's estimate: a target of 0 would never pick the
           * light where it does emit, which biases the render. */
          if (count == 0 || !(reduce_max(sum) > 0.0f)) {
            continue;
          }
          float3 average = sum / count;
          /* The same for each channel: the light's strength can select one that no point found. */
          average = max(average, make_float3(0.01f * reduce_max(average)));
          emission[varying[l]] = make_float4(average.x, average.y, average.z, 0.0f);
          if (klights[varying[l]].type == LIGHT_AREA) {
            /* A cell outside an ellipse is never sampled: it keeps the average. A dark cell keeps
             * a tenth of it, for the same reason as above. */
            for (int c = 0; c < cells; c++) {
              const float3 e = max(cell_count[c] ? cell_sum[c] / cell_count[c] : average,
                                   average * 0.1f);
              emission[grid_offset + c] = make_float4(e.x, e.y, e.z, 0.0f);
            }
            emission[varying[l]].w = float(grid_offset);
            grid_offset += cells;
          }
          LOG_DEBUG << "Light candidates: light " << varying[l] << " emission estimate "
                    << emission[varying[l]];
        }
      });

  dscene->light_emission.copy_to_device();
  kintegrator->use_light_emission = true;
}

void LightManager::device_update(Device *device,
                                 DeviceScene *dscene,
                                 Scene *scene,
                                 Progress &progress)
{
  /* An old tree is freed by the next update at the latest, also when the workers were busy
   * rendering: waiting runs a pending free on this thread. So at most one old tree is alive. */
  light_tree_state->free_pool.wait_work();

  if (!need_update()) {
    return;
  }

  const scoped_callback_timer timer([scene](double time) {
    if (scene->update_stats) {
      scene->update_stats->light.times.add_entry({"device_update", time});
    }
  });

  /* Detect which lights are enabled, also determines if we need to update the background. */
  test_enabled_lights(scene);

  /* Only emitter energies or objects without emission changed: keep the light tree. */
  const char *refit_blocker = light_tree_refit_blocker(scene);
  if (refit_blocker) {
    LOG_DEBUG << "Light tree refit not possible: " << refit_blocker << ".";
  }
  bool refit = refit_blocker == nullptr;

  device_free(device, dscene, need_update_background, !refit);

  device_update_lights(dscene, scene);
  if (progress.get_cancel()) {
    return;
  }

  /* Before the shader evaluations below (world map, light and triangle emission estimates): their
   * shaders can read IES textures. */
  device_update_ies(dscene);
  if (progress.get_cancel()) {
    return;
  }

  device_update_light_emission(device, dscene, scene, progress);
  if (progress.get_cancel()) {
    return;
  }

  if (need_update_background) {
    device_update_background(device, dscene, scene, progress);
    if (progress.get_cancel()) {
      return;
    }
  }

  device_update_distribution(device, dscene, scene, progress);
  if (progress.get_cancel()) {
    return;
  }

  device_update_triangle_emission(device, dscene, scene, progress);
  if (progress.get_cancel()) {
    return;
  }

  /* Only objects that emit nothing changed: the tree stays as it is. */
  const bool keep_tree = refit && !(update_flags & ~OBJECT_MODIFIED) &&
                         triangle_emission == light_tree_state->triangle_emission;
  if (keep_tree) {
    LOG_DEBUG << "Light tree kept.";
  }
  else if (refit && !device_update_tree_refit(dscene, scene)) {
    device_free_light_tree(dscene);
    refit = false;
  }
  if (refit) {
    device_update_tree_refit_verify(device, dscene, scene, progress);
  }
  else {
    device_update_tree(device, dscene, scene, progress);
  }
  if (progress.get_cancel()) {
    return;
  }

  update_flags = UPDATE_NONE;
  need_update_background = false;
}

void LightManager::device_free_light_tree(DeviceScene *dscene)
{
  dscene->light_tree_nodes.free();
  dscene->light_tree_emitters.free();
  dscene->light_to_tree.free();
  dscene->object_lookup_offset.free();
  dscene->triangle_to_tree.free();
  light_tree_state->valid = false;
}

void LightManager::device_free(Device * /*unused*/,
                               DeviceScene *dscene,
                               const bool free_background,
                               const bool free_light_tree)
{
  if (free_light_tree) {
    device_free_light_tree(dscene);
  }

  dscene->light_distribution.free();
  dscene->lights.free();
  dscene->light_emission.free();
  if (free_background) {
    dscene->light_background_marginal_cdf.free();
    dscene->light_background_conditional_cdf.free();
  }
  dscene->ies_lights.free();
}

void LightManager::tag_update(Scene * /*scene*/, uint32_t flag)
{
  update_flags |= flag;
}

bool LightManager::need_update() const
{
  return update_flags != UPDATE_NONE;
}

int LightManager::add_ies_from_file(const string &filename)
{
  string content;
  bool log_parsing_error = true;

  if (!filename.empty()) {
    if (!path_read_text(filename, content)) {
      LOG_ERROR << "Could not read IES file from " << filename;
      log_parsing_error = false;
    }
  }
  else {
    log_parsing_error = false;
  }

  return add_ies(content, log_parsing_error);
}

int LightManager::add_ies(const string &content, const bool log_parsing_error)
{
  const uint hash = hash_string(content.c_str());

  const thread_scoped_lock ies_lock(ies_mutex);

  /* Check whether this IES already has a slot. */
  size_t slot;
  for (slot = 0; slot < ies_slots.size(); slot++) {
    if (ies_slots[slot]->hash == hash) {
      ies_slots[slot]->users++;
      return slot;
    }
  }

  /* Try to find an empty slot for the new IES. */
  for (slot = 0; slot < ies_slots.size(); slot++) {
    if (ies_slots[slot]->users == 0 && ies_slots[slot]->hash == 0) {
      break;
    }
  }

  /* If there's no free slot, add one. */
  if (slot == ies_slots.size()) {
    ies_slots.push_back(make_unique<IESSlot>());
  }

  const bool valid_ies = ies_slots[slot]->ies.load(content);
  if (!valid_ies && log_parsing_error) {
    LOG_ERROR << "Could not parse IES file, invalid content";
  }

  ies_slots[slot]->users = 1;
  ies_slots[slot]->hash = hash;

  update_flags = UPDATE_ALL;
  need_update_background = true;

  return slot;
}

void LightManager::remove_ies(const int slot)
{
  const thread_scoped_lock ies_lock(ies_mutex);

  if (slot < 0 || slot >= ies_slots.size()) {
    assert(false);
    return;
  }

  assert(ies_slots[slot]->users > 0);
  ies_slots[slot]->users--;

  /* If the slot has no more users, update the device to remove it. */
  if (ies_slots[slot]->users == 0) {
    update_flags |= UPDATE_ALL;
    need_update_background = true;
  }
}

void LightManager::device_update_ies(DeviceScene *dscene)
{
  /* Clear empty slots. */
  for (const unique_ptr<IESSlot> &slot : ies_slots) {
    if (slot->users == 0) {
      slot->hash = 0;
      slot->ies.clear();
    }
  }

  /* Shrink the slot table by removing empty slots at the end. */
  int slot_end;
  for (slot_end = ies_slots.size(); slot_end; slot_end--) {
    if (ies_slots[slot_end - 1]->users > 0) {
      /* If the preceding slot has users, we found the new end of the table. */
      break;
    }
  }
  ies_slots.resize(slot_end);

  if (!ies_slots.empty()) {
    int packed_size = 0;
    for (const unique_ptr<IESSlot> &slot : ies_slots) {
      packed_size += slot->ies.packed_size();
    }

    /* ies_lights starts with an offset table that contains the offset of every slot,
     * or -1 if the slot is invalid.
     * Following that table, the packed valid IES lights are stored. */
    float *data = dscene->ies_lights.alloc(ies_slots.size() + packed_size);

    int offset = ies_slots.size();
    for (int i = 0; i < ies_slots.size(); i++) {
      const int size = ies_slots[i]->ies.packed_size();
      if (size > 0) {
        data[i] = __int_as_float(offset);
        ies_slots[i]->ies.pack(data + offset);
        offset += size;
      }
      else {
        data[i] = __int_as_float(-1);
      }
    }

    dscene->ies_lights.copy_to_device();
  }
}

bool Light::is_point_light() const
{
  return light_type == LIGHT_POINT;
}

bool Light::is_spot_light() const
{
  return light_type == LIGHT_SPOT;
}

bool Light::is_area_light() const
{
  return light_type == LIGHT_AREA;
}

bool Light::is_sun_light() const
{
  return light_type == LIGHT_SUN;
}

bool Light::is_background_light() const
{
  return light_type == LIGHT_BACKGROUND;
}

bool Light::is_distant_light() const
{
  return light_type == LIGHT_BACKGROUND || light_type == LIGHT_SUN;
}

CCL_NAMESPACE_END
