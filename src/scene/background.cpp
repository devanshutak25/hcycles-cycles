/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "scene/background.h"
#include "device/device.h"
#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "scene/stats.h"

#include "util/colorspace.h"
#include "util/log.h"
#include "util/math.h"
#include "util/time.h"
#include "util/transform.h"

#include "sky_nishita.h"

CCL_NAMESPACE_BEGIN

NODE_DEFINE(Background)
{
  NodeType *type = NodeType::add("background", create);

  SOCKET_BOOLEAN(use_shader, "Use Shader", true);
  SOCKET_UINT(visibility, "Visibility", PATH_RAY_VISIBILITY_ALL);
  SOCKET_BOOLEAN(is_shadow_catcher, "Shadow Catcher", true);

  SOCKET_BOOLEAN(transparent, "Transparent", false);
  SOCKET_BOOLEAN(transparent_glass, "Transparent Glass", false);
  SOCKET_FLOAT(transparent_roughness_threshold, "Transparent Roughness Threshold", 0.0f);

  SOCKET_NODE(shader, "Shader", Shader::get_node_type());

  SOCKET_STRING(lightgroup, "Light Group", ustring());

  SOCKET_FLOAT(haze, "Haze", 0.0f);
  SOCKET_FLOAT(haze_scale, "Haze Scale", 0.001f);

  return type;
}

Background::Background() : Node(get_node_type())
{
  shader = nullptr;
}

Background::~Background()
{
  dereference_all_used_nodes();
}

/* The multiple scattering Sky Texture that alone gives the color of a world, and the constant
 * factor between the two, null for other worlds. Several worlds may be added. */
static SkyTextureNode *find_sky(const ShaderInput *input, float3 &strength)
{
  if (!input->link) {
    return nullptr;
  }
  ShaderNode *node = input->link->parent;
  if (node->type == SkyTextureNode::get_node_type()) {
    SkyTextureNode *sky = static_cast<SkyTextureNode *>(node);
    return (sky->get_sky_type() == NODE_SKY_MULTIPLE_SCATTERING) ? sky : nullptr;
  }
  if (node->type == BackgroundNode::get_node_type()) {
    if (node->input("Strength")->link) {
      return nullptr;
    }
    strength *= static_cast<BackgroundNode *>(node)->get_strength();
    return find_sky(node->input("Color"), strength);
  }
  if (node->type == AddClosureNode::get_node_type()) {
    for (const ShaderInput *closure : node->inputs) {
      float3 closure_strength = strength;
      if (SkyTextureNode *sky = find_sky(closure, closure_strength)) {
        strength = closure_strength;
        return sky;
      }
    }
    return nullptr;
  }
  if (node->type == VectorMathNode::get_node_type()) {
    const VectorMathNode *math = static_cast<VectorMathNode *>(node);
    const ShaderInput *vector1 = node->input("Vector1");
    const ShaderInput *vector2 = node->input("Vector2");
    if (math->get_math_type() != NODE_VECTOR_MATH_MULTIPLY || (vector1->link && vector2->link)) {
      return nullptr;
    }
    strength *= vector1->link ? math->get_vector2() : math->get_vector1();
    return find_sky(vector1->link ? vector1 : vector2, strength);
  }
  if (node->special_type == SHADER_SPECIAL_TYPE_AUTOCONVERT && node->inputs.size() == 1) {
    return find_sky(node->inputs[0], strength);
  }
  return nullptr;
}

/* The transform from the space of a sky texture to the world. */
static bool sky_to_world(SkyTextureNode *sky, Transform &tfm)
{
  tfm = transform_inverse(sky->tex_mapping.compute_transform());
  const ShaderOutput *source = sky->input("Vector")->link;
  if (!source) {
    return true;
  }
  if (source->parent->type != TextureCoordinateNode::get_node_type()) {
    return false;
  }
  if (source == source->parent->output("Generated")) {
    return true;
  }
  const TextureCoordinateNode *coordinate = static_cast<TextureCoordinateNode *>(source->parent);
  if (source == source->parent->output("Object") && coordinate->get_use_transform()) {
    tfm = coordinate->get_ob_tfm() * tfm;
    return true;
  }
  return false;
}

void Background::device_update_haze(DeviceScene *dscene, const Shader *shader)
{
  KernelBackground *kbackground = &dscene->data.background;
  kbackground->use_haze = false;
  if (!(haze > 0.0f) || !(haze_scale > 0.0f)) {
    return;
  }

  float3 strength = one_float3();
  Transform tfm;
  SkyTextureNode *sky = find_sky(shader->graph->output()->input("Surface"), strength);
  if (!sky || !sky_to_world(sky, tfm)) {
    LOG_WARNING << "Distance haze is off: the world is not a multiple scattering Sky Texture "
                   "through a Background of constant strength";
    return;
  }

  /* After the shaders are compiled, which patches the sun position (simplify_settings). */
  const float elevation = sky->get_sun_elevation();
  const float rotation = sky->get_sun_rotation() + M_PI_2_F;
  const float3 sun = make_float3(
      cosf(elevation) * cosf(rotation), cosf(elevation) * sinf(rotation), sinf(elevation));
  const float3 azimuth = make_float3(cosf(rotation), sinf(rotation), 0.0f);
  const float altitude = clamp(sky->get_altitude() * 0.001f, 0.001f, SKY_HAZE_MAX_ALTITUDE);
  const auto direction = [&](const float3 D) { return normalize(transform_direction(&tfm, D)); };
  kbackground->haze_up = make_float4(direction(make_float3(0.0f, 0.0f, 1.0f)), haze_scale);
  kbackground->haze_sun = make_float4(direction(sun), -altitude);
  kbackground->haze_sun_azimuth = make_float4(direction(azimuth), 0.0f);

  float white[3];
  float transmittance[2][3];
  float source[4][3];
  float horizon[3][3][3];
  SKY_multiple_scattering_haze(elevation,
                               sky->get_altitude(),
                               sky->get_air_density(),
                               sky->get_aerosol_density(),
                               sky->get_ozone_density(),
                               white,
                               transmittance,
                               source,
                               horizon);

  const Transform xyz_to_rgb = ColorSpaceManager::get_xyz_to_scene_linear_rgb();
  const auto rgb = [&](const float xyz[3]) {
    return transform_direction(&xyz_to_rgb, make_float3(xyz[0], xyz[1], xyz[2]));
  };
  /* The extinction that dims white light in scene linear like the wavelengths of the sky. */
  const auto extinction = [&](const float xyz[3]) {
    const float3 ratio = clamp(rgb(xyz) / rgb(white), make_float3(1e-30f), one_float3());
    return make_float4(-log(ratio) * (haze / SKY_HAZE_FIT_DISTANCE), 0.0f);
  };
  kbackground->haze_air_extinction = extinction(transmittance[0]);
  kbackground->haze_aerosol_extinction = extinction(transmittance[1]);

  const float3 density = strength * haze;
  kbackground->haze_air_sun = make_float4(rgb(source[0]) * density, 0.0f);
  kbackground->haze_air_sky = make_float4(rgb(source[1]) * density, 0.0f);
  kbackground->haze_aerosol_sun = make_float4(rgb(source[2]) * density, 0.0f);
  kbackground->haze_aerosol_sky = make_float4(rgb(source[3]) * density, 0.0f);

  /* Polynomials through the sky towards (1), beside (0) and opposite to (-1) the sun. */
  const auto fit = [&](const int part, float4 &c0, float4 &c1, float4 &c2) {
    const float3 toward = rgb(horizon[0][part]) * strength;
    const float3 beside = rgb(horizon[1][part]) * strength;
    const float3 opposite = rgb(horizon[2][part]) * strength;
    c0 = make_float4(beside, 0.0f);
    c1 = make_float4((toward - opposite) * 0.5f, 0.0f);
    c2 = make_float4((toward + opposite) * 0.5f - beside, 0.0f);
  };
  fit(0,
      kbackground->haze_horizon_sky_0,
      kbackground->haze_horizon_sky_1,
      kbackground->haze_horizon_sky_2);
  fit(1,
      kbackground->haze_horizon_air_0,
      kbackground->haze_horizon_air_1,
      kbackground->haze_horizon_air_2);
  fit(2,
      kbackground->haze_horizon_aerosol_0,
      kbackground->haze_horizon_aerosol_1,
      kbackground->haze_horizon_aerosol_2);
  kbackground->use_haze = true;
}

void Background::device_update(Device *device, DeviceScene *dscene, Scene *scene)
{
  if (!is_modified()) {
    return;
  }

  const scoped_callback_timer timer([scene](double time) {
    if (scene->update_stats) {
      scene->update_stats->background.times.add_entry({"device_update", time});
    }
  });

  device_free(device, dscene);

  Shader *bg_shader = get_shader(scene);

  /* set shader index and transparent option */
  KernelBackground *kbackground = &dscene->data.background;

  kbackground->transparent = transparent;
  kbackground->surface_shader = scene->shader_manager->get_shader_id(bg_shader);

  if (transparent && transparent_glass) {
    /* Square twice, once for principled BSDF convention, and once for
     * faster comparison in kernel with anisotropic roughness. */
    kbackground->transparent_roughness_squared_threshold = sqr(
        sqr(transparent_roughness_threshold));
  }
  else {
    kbackground->transparent_roughness_squared_threshold = -1.0f;
  }

  if (bg_shader->has_volume) {
    kbackground->volume_shader = kbackground->surface_shader;
  }
  else {
    kbackground->volume_shader = SHADER_NONE;
  }

  /* No background node, make world shader invisible to all rays, to skip evaluation in kernel. */
  if (bg_shader->graph->nodes.size() <= 1) {
    kbackground->surface_shader |= SHADER_EXCLUDE_ANY;
  }
  /* Background present, check visibilities */
  else {
    if (!(visibility & PATH_RAY_VISIBILITY_DIFFUSE)) {
      kbackground->surface_shader |= SHADER_EXCLUDE_DIFFUSE;
    }
    if (!(visibility & PATH_RAY_VISIBILITY_GLOSSY)) {
      kbackground->surface_shader |= SHADER_EXCLUDE_GLOSSY;
    }
    if (!(visibility & PATH_RAY_VISIBILITY_TRANSMIT)) {
      kbackground->surface_shader |= SHADER_EXCLUDE_TRANSMIT;
    }
    if (!(visibility & PATH_RAY_VISIBILITY_VOLUME_SCATTER)) {
      kbackground->surface_shader |= SHADER_EXCLUDE_SCATTER;
    }
    if (!(visibility & PATH_RAY_VISIBILITY_CAMERA)) {
      kbackground->surface_shader |= SHADER_EXCLUDE_CAMERA;
    }
    /* Rays that miss the scene: the background light's object only excludes sampled light. */
    if (!is_shadow_catcher) {
      kbackground->surface_shader |= SHADER_EXCLUDE_SHADOW_CATCHER;
    }
  }

  /* Light group. */
  auto it = scene->lightgroups.find(lightgroup);
  if (it != scene->lightgroups.end()) {
    kbackground->lightgroup = it->second;
  }
  else {
    kbackground->lightgroup = LIGHTGROUP_NONE;
  }

  device_update_haze(dscene, bg_shader);

  clear_modified();
}

void Background::device_free(Device * /*device*/, DeviceScene * /*dscene*/) {}

void Background::tag_update(Scene *scene)
{
  Shader *bg_shader = get_shader(scene);
  if (bg_shader && bg_shader->is_modified()) {
    /* Tag as modified to update the KernelBackground visibility information.
     * We only tag the use_shader socket as modified as it is related to the shader
     * and to avoid doing unnecessary updates anywhere else. */
    tag_use_shader_modified();
  }
}

Shader *Background::get_shader(const Scene *scene)
{
  return (use_shader) ? ((shader) ? shader : scene->default_background) : scene->default_empty;
}

CCL_NAMESPACE_END
