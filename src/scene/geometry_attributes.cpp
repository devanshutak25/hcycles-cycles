/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "bvh/bvh.h"

#include "device/device.h"

#include "scene/attribute.h"
#include "scene/camera.h"
#include "scene/geometry.h"
#include "scene/hair.h"
#include "scene/light.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/pointcloud.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "scene/shader_nodes.h"

#include "util/map.h"
#include "util/progress.h"
#include "util/set.h"

CCL_NAMESPACE_BEGIN

bool Geometry::need_attribute(const Scene *scene, AttributeStandard std)
{
  if (std == ATTR_STD_NONE) {
    return false;
  }

  if (scene->need_global_attribute(std)) {
    return true;
  }

  for (Node *node : used_shaders) {
    Shader *shader = static_cast<Shader *>(node);
    if (shader->attributes.find(std)) {
      return true;
    }
  }

  return false;
}

bool Geometry::need_attribute(Scene *scene, ustring name)
{
  if (name.empty()) {
    return false;
  }

  for (const Shader *shader : scene->shaders) {
    if (shader->global_attributes.find(name)) {
      return true;
    }
  }

  for (Node *node : used_shaders) {
    Shader *shader = static_cast<Shader *>(node);
    if (shader->attributes.find(name)) {
      return true;
    }
  }

  return false;
}

AttributeRequestSet Geometry::needed_attributes()
{
  AttributeRequestSet result;

  for (Node *node : used_shaders) {
    Shader *shader = static_cast<Shader *>(node);
    result.add(shader->attributes);
  }

  return result;
}

bool Geometry::has_voxel_attributes() const
{
  for (const Attribute &attr : attributes.attributes) {
    if (attr.element & ATTR_ELEMENT_VOXEL) {
      return true;
    }
  }

  return false;
}

/* Generate a normal attribute map entry from an attribute descriptor. */
static void emit_attribute_map_entry(AttributeMap *attr_map,
                                     const size_t index,
                                     const uint64_t id,
                                     const AttributeRequest &req)
{
  const TypeDesc type = req.type;
  const AttributeDescriptor &desc = req.desc;
  attr_map[index].id = id;
  attr_map[index].steps = uint8_t(req.row_steps);
  attr_map[index].element = desc.element;
  attr_map[index].offset = as_uint(desc.offset);

  if (type == TypeFloat) {
    attr_map[index].type = NODE_ATTR_FLOAT;
  }
  else if (type == TypeMatrix) {
    attr_map[index].type = NODE_ATTR_MATRIX;
  }
  else if (type == TypeFloat2) {
    attr_map[index].type = NODE_ATTR_FLOAT2;
  }
  else if (type == TypeFloat4) {
    attr_map[index].type = NODE_ATTR_FLOAT4;
  }
  else if (type == TypeRGBA) {
    attr_map[index].type = NODE_ATTR_RGBA;
  }
  else if (type == TypeQuaternion) {
    attr_map[index].type = NODE_ATTR_QUATERNION;
  }
  else if (type == TypePackedSphericalHarmonicsRest) {
    attr_map[index].type = NODE_ATTR_SPHERICAL_HARMONICS_REST;
  }
  else {
    attr_map[index].type = NODE_ATTR_FLOAT3;
  }
}

/* Generate an attribute map end marker, optionally including a link to another map.
 * Links are used to connect object attribute maps to mesh attribute maps. */
static void emit_attribute_map_terminator(AttributeMap *attr_map,
                                          const size_t index,
                                          const bool chain,
                                          const uint chain_link)
{
  for (int j = 0; j < ATTR_PRIM_TYPES; j++) {
    attr_map[index + j].id = ATTR_STD_NONE;
    attr_map[index + j].element = chain;                     /* link is valid flag */
    attr_map[index + j].offset = chain ? chain_link + j : 0; /* link to the correct sub-entry */
    attr_map[index + j].type = 0;
  }
}

/* Generate all necessary attribute map entries from the attribute request. */
static void emit_attribute_mapping(AttributeMap *attr_map,
                                   const size_t index,
                                   const uint64_t id,
                                   AttributeRequest &req)
{
  emit_attribute_map_entry(attr_map, index, id, req);
}

void GeometryManager::update_svm_attributes(Device * /*unused*/,
                                            DeviceScene *dscene,
                                            Scene *scene,
                                            vector<AttributeRequestSet> &geom_attributes,
                                            vector<AttributeRequestSet> &object_attributes)
{
  /* for SVM, the attributes_map table is used to lookup the offset of an
   * attribute, based on a unique shader attribute id. */
  const bool use_osl = scene->shader_manager->use_osl();

  /* compute array stride */
  size_t attr_map_size = 0;

  for (size_t i = 0; i < scene->geometry.size(); i++) {
    Geometry *geom = scene->geometry[i];
    geom->attr_map_offset = attr_map_size;

    size_t attr_count = 0;
    if (use_osl) {
      for (const AttributeRequest &req : geom_attributes[i].requests) {
        if (req.std != ATTR_STD_NONE &&
            scene->shader_manager->get_attribute_id(req.std) != (uint64_t)req.std)
        {
          attr_count += 2;
        }
        else {
          attr_count += 1;
        }
      }
    }
    else {
      attr_count = geom_attributes[i].size();
    }

    attr_map_size += (attr_count + 1) * ATTR_PRIM_TYPES;
  }

  const size_t geom_attr_map_size = attr_map_size;
  for (size_t i = 0; i < scene->objects.size(); i++) {
    Object *object = scene->objects[i];

    /* only allocate a table for the object if it actually has attributes */
    if (object->is_instance_array()) {
      /* Instance arrays always have one, it starts with an entry holding the first row. */
      object->attr_map_offset = attr_map_size;
      attr_map_size += (object_attributes[i].size() + 2) * ATTR_PRIM_TYPES;
    }
    else if (object_attributes[i].size() == 0) {
      object->attr_map_offset = 0;
    }
    else {
      object->attr_map_offset = attr_map_size;
      attr_map_size += (object_attributes[i].size() + 1) * ATTR_PRIM_TYPES;
    }
  }

  if (attr_map_size == 0) {
    return;
  }

  /* Object maps can change without changing the size: the name, type and offset of the attributes,
   * which no realloc flag covers, and the first row of an instance array. */
  if ((attr_map_size == dscene->attributes_map.size()) && !dscene->attributes_map.need_realloc() &&
      attr_map_size == geom_attr_map_size)
  {
    return;
  }

  /* create attribute map */
  AttributeMap *attr_map = dscene->attributes_map.alloc(attr_map_size);
  memset(attr_map, 0, dscene->attributes_map.size() * sizeof(*attr_map));

  for (size_t i = 0; i < scene->geometry.size(); i++) {
    Geometry *geom = scene->geometry[i];
    AttributeRequestSet &attributes = geom_attributes[i];

    /* set geometry attributes */
    size_t index = geom->attr_map_offset;

    for (AttributeRequest &req : attributes.requests) {
      uint64_t id;
      if (req.std == ATTR_STD_NONE) {
        id = scene->shader_manager->get_attribute_id(req.name);
      }
      else {
        id = scene->shader_manager->get_attribute_id(req.std);
      }

      emit_attribute_mapping(attr_map, index, id, req);
      index += ATTR_PRIM_TYPES;

      if (use_osl) {
        /* Some standard attributes are explicitly referenced via their standard ID, so add those
         * again in case they were added under a different attribute ID. */
        if (req.std != ATTR_STD_NONE && id != (uint64_t)req.std) {
          emit_attribute_mapping(attr_map, index, (uint64_t)req.std, req);
          index += ATTR_PRIM_TYPES;
        }
      }
    }

    emit_attribute_map_terminator(attr_map, index, false, 0);
  }

  for (size_t i = 0; i < scene->objects.size(); i++) {
    Object *object = scene->objects[i];
    AttributeRequestSet &attributes = object_attributes[i];

    /* set object attributes */
    if (attributes.size() > 0 || object->is_instance_array()) {
      size_t index = object->attr_map_offset;

      if (object->is_instance_array()) {
        for (int j = 0; j < ATTR_PRIM_TYPES; j++) {
          attr_map[index + j].id = ATTR_STD_INSTANCE_BASE;
          attr_map[index + j].offset = object->get_device_index();
          attr_map[index + j].element = ATTR_ELEMENT_NONE;
          attr_map[index + j].type = 0;
          attr_map[index + j].steps = 1;
        }
        index += ATTR_PRIM_TYPES;
      }

      for (AttributeRequest &req : attributes.requests) {
        uint64_t id;
        if (req.std == ATTR_STD_NONE) {
          id = scene->shader_manager->get_attribute_id(req.name);
        }
        else {
          id = scene->shader_manager->get_attribute_id(req.std);
        }

        emit_attribute_mapping(attr_map, index, id, req);
        index += ATTR_PRIM_TYPES;
      }

      emit_attribute_map_terminator(attr_map, index, true, object->geometry->attr_map_offset);
    }
  }

  /* copy to device */
  dscene->attributes_map.copy_to_device();
}

template<typename T> struct AttributeTableEntry {
  device_vector<T> &data;
  size_t offset;
  size_t size;
  /* Tag the table only for values that differ from the ones it has. */
  bool compare = false;

  /* alloc() replaces the host buffer when the size changes, which drops retained data. */
  bool resized() const
  {
    return data.size() != size;
  }

  void reserve(const size_t attr_size)
  {
    size += attr_size;
  }

  /* Templated on U since we'll want to assign float3 values to a packed_float3 device_vector. */
  template<typename U> size_t add(const U *attr_data, const size_t attr_size, const bool modified)
  {
    assert(data.size() >= offset + attr_size);
    size_t start_offset = offset;
    if (modified) {
      bool changed = !compare;
      for (size_t k = 0; k < attr_size; k++) {
        const T value = attr_data[k];
        changed = changed || memcmp(&data[offset + k], &value, sizeof(T)) != 0;
        data[offset + k] = value;
      }
      if (changed) {
        data.tag_modified();
      }
    }
    offset += attr_size;
    return start_offset;
  }

  void alloc()
  {
    data.alloc(size);
  }
};

/* Steps to upload. The kernel reads the undisplaced positions at the shutter center only, their
 * other steps are for the host (see `read_shader_output()`). */
static int num_device_steps(const Attribute &attr)
{
  return attr.std == ATTR_STD_POSITION_UNDISPLACED ? 1 : attr.num_motion_steps();
}

/* Whether shaders read the attribute at the ray time, see `primitive_surface_attribute_motion()`.
 * The others with motion have their own readers. */
static bool has_shading_motion(const Geometry &geom, const Attribute &attr)
{
  switch (attr.std) {
    case ATTR_STD_NONE:
    case ATTR_STD_UV:
    case ATTR_STD_UV_TANGENT:
    case ATTR_STD_UV_TANGENT_SIGN:
    case ATTR_STD_UV_TANGENT_UNDISPLACED:
    case ATTR_STD_UV_TANGENT_SIGN_UNDISPLACED:
    case ATTR_STD_VERTEX_COLOR:
      /* The kernel only knows the number of steps of the geometry. */
      return attr.has_motion() && attr.num_motion_steps() == int(geom.get_motion_steps());
    default:
      return false;
  }
}

class AttributeTableBuilder {
 public:
  AttributeTableBuilder(DeviceScene *dscene)
      : attr_float{dscene->attributes_float, 0, 0},
        attr_float2{dscene->attributes_float2, 0, 0},
        attr_float3{dscene->attributes_float3, 0, 0},
        attr_float4{dscene->attributes_float4, 0, 0},
        attr_uchar4{dscene->attributes_uchar4, 0, 0},
        attr_normal{dscene->attributes_normal, 0, 0},
        attr_quaternion{dscene->attributes_quaternion, 0, 0},
        attr_spherical_harmonics_rest{dscene->attributes_spherical_harmonics_rest, 0, 0},
        tri_verts{dscene->tri_verts, 0, 0},
        curve_keys{dscene->curve_keys, 0, 0},
        points{dscene->points, 0, 0}
  {
  }

  AttributeTableEntry<float> attr_float;
  AttributeTableEntry<float2> attr_float2;
  AttributeTableEntry<packed_float3> attr_float3;
  AttributeTableEntry<float4> attr_float4;
  AttributeTableEntry<uchar4> attr_uchar4;
  AttributeTableEntry<packed_normal> attr_normal;
  AttributeTableEntry<Quaternion> attr_quaternion;
  AttributeTableEntry<PackedSphericalHarmonicsRest> attr_spherical_harmonics_rest;

  /* Positions in dedicated arrays, gives better BVH2 performance. */
  AttributeTableEntry<packed_float3> tri_verts;
  AttributeTableEntry<float4> curve_keys;
  AttributeTableEntry<float4> points;

  void add(Geometry *geom,
           Attribute *mattr,
           AttributePrimitive prim,
           TypeDesc &type,
           AttributeDescriptor &desc,
           const bool force_copy)
  {
    if (mattr == nullptr) {
      /* attribute not found */
      desc.element = ATTR_ELEMENT_NONE;
      desc.offset = 0;
      return;
    }

    /* For hair and pointcloud, pack combined position + radius as float4. */
    if (mattr->std == ATTR_STD_POSITION && (geom->is_hair() || geom->is_pointcloud())) {
      add_position_radius(geom, mattr, type, desc, force_copy);
      return;
    }
    if (mattr->std == ATTR_STD_RADIUS && (geom->is_hair() || geom->is_pointcloud())) {
      desc.element = ATTR_ELEMENT_NONE;
      desc.offset = 0;
      return;
    }

    /* Store element and type. */
    desc.element = mattr->element;
    if (has_shading_motion(*geom, *mattr)) {
      desc.element = AttributeElement(desc.element | ATTR_ELEMENT_IS_MOTION);
    }
    type = mattr->type;

    /* Store attribute data in arrays, including possible motion steps. */
    const size_t per_step = Attribute::element_size(geom, mattr->element, prim);
    const int num_motion = num_device_steps(*mattr) - 1;
    const bool modified = mattr->modified || force_copy;

    const AttributeElement &element = desc.element;
    int &offset = desc.offset;

    if (mattr->element & ATTR_ELEMENT_VOXEL) {
      /* store slot in offset value */
      const ImageHandle &handle = mattr->data_voxel();
      offset = handle.kernel_id();
    }
    else if (mattr->element & ATTR_ELEMENT_IS_BYTE) {
      offset = attr_uchar4.add(mattr->data<uchar4>(), per_step, modified);
      for (int step = 1; step <= num_motion; step++) {
        attr_uchar4.add(mattr->data<uchar4>(step), per_step, modified);
      }
    }
    else if (mattr->element & ATTR_ELEMENT_IS_NORMAL) {
      offset = attr_normal.add(mattr->data<packed_normal>(), per_step, modified);
      for (int step = 1; step <= num_motion; step++) {
        attr_normal.add(mattr->data<packed_normal>(step), per_step, modified);
      }
    }
    else if (mattr->type == TypeFloat) {
      offset = attr_float.add(mattr->data<float>(), per_step, modified);
      for (int step = 1; step <= num_motion; step++) {
        attr_float.add(mattr->data<float>(step), per_step, modified);
      }
    }
    else if (mattr->type == TypeFloat2) {
      offset = attr_float2.add(mattr->data<float2>(), per_step, modified);
      for (int step = 1; step <= num_motion; step++) {
        attr_float2.add(mattr->data<float2>(step), per_step, modified);
      }
    }
    else if (mattr->type == TypeMatrix) {
      offset = attr_float4.add(
          (const float4 *)mattr->data<Transform>(), per_step * 3, modified);
      for (int step = 1; step <= num_motion; step++) {
        attr_float4.add(
            (const float4 *)mattr->data<Transform>(step), per_step * 3, modified);
      }
    }
    else if (mattr->type == TypeQuaternion) {
      offset = attr_quaternion.add(mattr->data<Quaternion>(), per_step, modified);
      for (int step = 1; step <= num_motion; step++) {
        attr_quaternion.add(mattr->data<Quaternion>(step), per_step, modified);
      }
    }
    else if (mattr->type == TypePackedSphericalHarmonicsRest) {
      offset = attr_spherical_harmonics_rest.add(
          mattr->data<PackedSphericalHarmonicsRest>(), per_step, modified);
      for (int step = 1; step <= num_motion; step++) {
        attr_spherical_harmonics_rest.add(
            mattr->data<PackedSphericalHarmonicsRest>(step), per_step, modified);
      }
    }
    else if (mattr->type == TypeFloat4 || mattr->type == TypeRGBA) {
      offset = attr_float4.add(mattr->data<float4>(), per_step, modified);
      for (int step = 1; step <= num_motion; step++) {
        attr_float4.add(mattr->data<float4>(step), per_step, modified);
      }
    }
    else {
      AttributeTableEntry<packed_float3> &table = (mattr->std == ATTR_STD_POSITION) ? tri_verts :
                                                                                      attr_float3;
      offset = table.add(mattr->data<packed_float3>(), per_step, modified);
      for (int step = 1; step <= num_motion; step++) {
        table.add(mattr->data<packed_float3>(step), per_step, modified);
      }
    }

    /* Primitive index is global, not per object, so we sneak a correction
     * for that in here. Vertex index is per object. */
    if (geom->is_mesh() || geom->is_volume()) {
      Mesh *mesh = static_cast<Mesh *>(geom);
      if (element & ATTR_ELEMENT_FACE) {
        offset -= mesh->prim_offset;
      }
      else if (element & ATTR_ELEMENT_CORNER) {
        offset -= 3 * mesh->prim_offset;
      }
    }
    else if (geom->is_hair()) {
      Hair *hair = static_cast<Hair *>(geom);
      if (element & ATTR_ELEMENT_CURVE) {
        offset -= hair->prim_offset;
      }
    }
    else if (geom->is_pointcloud()) {
      if (element & ATTR_ELEMENT_VERTEX) {
        offset -= geom->prim_offset;
      }
    }
  }

  void reserve(Geometry *geom, Attribute *mattr, AttributePrimitive prim)
  {
    if (mattr == nullptr) {
      return;
    }

    /* Must match the number of steps written by add(), which is derived from
     * the attribute's own stored motion steps rather than geom->get_motion_steps(). */
    const int steps = num_device_steps(*mattr);
    const size_t size = Attribute::element_size(geom, mattr->element, prim) * steps;

    if (mattr->element & ATTR_ELEMENT_VOXEL) {
      /* pass */
    }
    else if (mattr->element & ATTR_ELEMENT_IS_BYTE) {
      attr_uchar4.reserve(size);
    }
    else if (mattr->element & ATTR_ELEMENT_IS_NORMAL) {
      attr_normal.reserve(size);
    }
    else if (mattr->type == TypeFloat) {
      attr_float.reserve(size);
    }
    else if (mattr->type == TypeFloat2) {
      attr_float2.reserve(size);
    }
    else if (mattr->type == TypeMatrix) {
      attr_float4.reserve(size * 3);
    }
    else if (mattr->type == TypeFloat4 || mattr->type == TypeRGBA) {
      attr_float4.reserve(size);
    }
    else if (mattr->type == TypeQuaternion) {
      attr_quaternion.reserve(size);
    }
    else if (mattr->type == TypePackedSphericalHarmonicsRest) {
      attr_spherical_harmonics_rest.reserve(size);
    }
    else {
      AttributeTableEntry<packed_float3> &table = (mattr->std == ATTR_STD_POSITION) ? tri_verts :
                                                                                      attr_float3;
      table.reserve(size);
    }
  }

  /* Steps to upload per row: only the center one when they are not those of the geometry. */
  static int num_instance_steps(const Object &object, const Object::InstanceAttribute &attr)
  {
    return attr.steps == int(object.get_geometry()->get_motion_steps()) ? attr.steps : 1;
  }

  /* Instance array attribute, one value per row and motion step. 0 components: unsupported type or
   * size. */
  static int instance_attribute_components(const Object &object,
                                           const Object::InstanceAttribute &attr)
  {
    const TypeDesc type = attr.type;
    const int components = (type == TypeFloat)                      ? 1 :
                           (type == TypeFloat2)                     ? 2 :
                           (type == TypeFloat4 || type == TypeRGBA) ? 4 :
                           (type.basetype == TypeDesc::FLOAT && type.aggregate == TypeDesc::VEC3 &&
                            type.arraylen == 0) ?
                                                                      3 :
                                                                      0;
    return attr.values.size() == object.num_rows() * attr.steps * components ? components : 0;
  }

  void reserve_instance(const Object &object, const Object::InstanceAttribute &attr)
  {
    const size_t rows = object.num_rows() * num_instance_steps(object, attr);
    switch (instance_attribute_components(object, attr)) {
      case 1:
        attr_float.reserve(rows);
        break;
      case 2:
        attr_float2.reserve(rows);
        break;
      case 3:
        attr_float3.reserve(rows);
        break;
      case 4:
        attr_float4.reserve(rows);
        break;
    }
  }

  void add_instance(const Object &object,
                    const Object::InstanceAttribute &attr,
                    TypeDesc &type,
                    AttributeDescriptor &desc)
  {
    const int steps = num_instance_steps(object, attr);
    const size_t rows = object.num_rows() * steps;
    const int components = instance_attribute_components(object, attr);
    if (components == 0) {
      desc.element = ATTR_ELEMENT_NONE;
      desc.offset = 0;
      return;
    }

    /* Given again every update, like other object attributes. */
    const float *v = attr.values.data();
    vector<float> center_values;
    if (steps != attr.steps) {
      center_values.reserve(rows * components);
      for (size_t k = 0; k < rows; k++) {
        const float *row = v + k * attr.steps * components;
        center_values.insert(center_values.end(), row, row + components);
      }
      v = center_values.data();
    }
    switch (components) {
      case 1:
        desc.offset = attr_float.add(v, rows, true);
        type = TypeFloat;
        break;
      case 2:
        desc.offset = attr_float2.add(reinterpret_cast<const float2 *>(v), rows, true);
        type = TypeFloat2;
        break;
      case 3:
        desc.offset = attr_float3.add(reinterpret_cast<const packed_float3 *>(v), rows, true);
        type = attr.type;
        break;
      case 4:
        /* The values are not float4 aligned. */
        {
          vector<float4> values(rows);
          memcpy(values.data(), v, rows * sizeof(float4));
          desc.offset = attr_float4.add(values.data(), rows, true);
        }
        type = attr.type;
        break;
    }
    desc.element = AttributeElement(ATTR_ELEMENT_OBJECT | ATTR_ELEMENT_IS_INSTANCED |
                                    (steps > 1 ? ATTR_ELEMENT_IS_MOTION : 0));
  }

  /* From here on object attributes, which are given again at every update: without this a moved
   * object uploads the complete tables. */
  void begin_object_attributes()
  {
    attr_float.compare = true;
    attr_float2.compare = true;
    attr_float3.compare = true;
    attr_float4.compare = true;
  }

  /* Pack combined position + radius for hair and point cloud. */
  void add_position_radius(Geometry *geom,
                           Attribute *attr_P,
                           TypeDesc &type,
                           AttributeDescriptor &desc,
                           const bool force_copy)
  {
    Attribute *attr_R = geom->attributes.find(ATTR_STD_RADIUS);
    const size_t base_size = attr_P->size;
    const int steps = attr_P->has_motion() ? geom->get_motion_steps() : 1;
    const size_t total_size = base_size * steps;
    const bool modified = attr_P->modified || attr_R->modified || force_copy;

    /* The table reads the values only when they are modified. */
    vector<float4> combined(modified ? total_size : 0);
    for (int step = 0; modified && step < steps; step++) {
      const packed_float3 *P = attr_P->data<packed_float3>(step);
      const float *R = attr_R->data<float>(step);
      const size_t dst_offset = size_t(step) * base_size;
      for (size_t i = 0; i < base_size; i++) {
        combined[dst_offset + i] = make_float4(P[i], R[i]);
      }
    }

    desc.element = attr_P->element;
    type = TypeFloat4;

    int &offset = desc.offset;
    AttributeTableEntry<float4> &table = geom->is_hair() ? curve_keys : points;
    offset = table.add(combined.data(), total_size, modified);

    /* Pointcloud uses global primitive index. */
    if (geom->is_pointcloud()) {
      offset -= geom->prim_offset;
    }
  }

  void reserve_position_radius(Geometry *geom, Attribute *attr_P)
  {
    const int steps = attr_P->has_motion() ? geom->get_motion_steps() : 1;
    const size_t total_size = attr_P->size * steps;
    AttributeTableEntry<float4> &table = geom->is_hair() ? curve_keys : points;
    table.reserve(total_size);
  }

  void alloc()
  {
    attr_float.alloc();
    attr_float2.alloc();
    attr_float3.alloc();
    attr_float4.alloc();
    attr_uchar4.alloc();
    attr_normal.alloc();
    attr_quaternion.alloc();
    attr_spherical_harmonics_rest.alloc();
    tri_verts.alloc();
    curve_keys.alloc();
    points.alloc();
  }

  void copy_to_device_if_modified()
  {
    attr_float.data.copy_to_device_if_modified();
    attr_float2.data.copy_to_device_if_modified();
    attr_float3.data.copy_to_device_if_modified();
    attr_float4.data.copy_to_device_if_modified();
    attr_uchar4.data.copy_to_device_if_modified();
    attr_normal.data.copy_to_device_if_modified();
    attr_quaternion.data.copy_to_device_if_modified();
    attr_spherical_harmonics_rest.data.copy_to_device_if_modified();
    tri_verts.data.copy_to_device_if_modified();
    curve_keys.data.copy_to_device_if_modified();
    points.data.copy_to_device_if_modified();
  }
};

void GeometryManager::device_update_attributes(Device *device,
                                               DeviceScene *dscene,
                                               Scene *scene,
                                               Progress &progress)
{
  progress.set_status("Updating Mesh", "Computing attributes");

  /* gather per mesh requested attributes. as meshes may have multiple
   * shaders assigned, this merges the requested attributes that have
   * been set per shader by the shader manager */
  vector<AttributeRequestSet> geom_attributes(scene->geometry.size());
  AttributeRequestSet global_attributes;
  scene->need_global_attributes(global_attributes);

  for (size_t i = 0; i < scene->geometry.size(); i++) {
    Geometry *geom = scene->geometry[i];

    geom->index = i;
    geom_attributes[i].add(global_attributes);

    for (Node *node : geom->get_used_shaders()) {
      Shader *shader = static_cast<Shader *>(node);
      geom_attributes[i].add(shader->attributes);
    }

    for (const Attribute &attr : geom->attributes.attributes) {
      switch (attr.std) {
        case ATTR_STD_POSITION:
        case ATTR_STD_VERTEX_NORMAL:
        case ATTR_STD_CORNER_NORMAL:
        case ATTR_STD_SHADOW_TRANSPARENCY:
        /* Point existence is a traversal property (shadows and motion-disabled rays too), it cannot
         * depend on shader requests. Only geometry with it gets the attribute map row. */
        case ATTR_STD_POINT_LIFETIME:
          geom_attributes[i].add(attr.std);
          break;
        default:
          break;
      }
      if (geom->is_pointcloud() &&
          static_cast<PointCloud *>(geom)->get_render_as() == PointCloud::RENDER_AS_GSPLATS)
      {
        switch (attr.std) {
          case ATTR_STD_GSPLAT_RADIANCE_BASE:
          case ATTR_STD_GSPLAT_RADIANCE_SPHERICAL_HARMONICS_REST:
          case ATTR_STD_GSPLAT_SCALE:
          case ATTR_STD_GSPLAT_ROTATION:
            geom_attributes[i].add(attr.std);
            break;
          default:
            break;
        }
      }
    }
  }

  /* convert object attributes to use the same data structures as geometry ones */
  vector<AttributeRequestSet> object_attributes(scene->objects.size());
  vector<AttributeSet> object_attribute_values;

  object_attribute_values.reserve(scene->objects.size());

  /* The per row attribute of an instance array for a request, if any. */
  const auto find_instance_attribute = [](const Object *object,
                                          const AttributeRequest &req) {
    for (const Object::InstanceAttribute &attr : object->instance_attributes) {
      if (req.std == ATTR_STD_NONE && attr.name == req.name) {
        return &attr;
      }
    }
    return static_cast<const Object::InstanceAttribute *>(nullptr);
  };

  for (size_t i = 0; i < scene->objects.size(); i++) {
    Object *object = scene->objects[i];
    Geometry *geom = object->geometry;
    const size_t geom_idx = geom->index;

    assert(geom_idx < scene->geometry.size() && scene->geometry[geom_idx] == geom);

    object_attribute_values.push_back(AttributeSet(geom, ATTR_PRIM_GEOMETRY));

    AttributeRequestSet &geom_requests = geom_attributes[geom_idx];
    AttributeRequestSet &attributes = object_attributes[i];
    AttributeSet &values = object_attribute_values[i];

    for (size_t j = 0; j < object->attributes.size(); j++) {
      const ParamValue &param = object->attributes[j];

      /* add attributes that are requested and not already handled by the mesh */
      if (geom_requests.find(param.name()) && !geom->attributes.find(param.name()) &&
          !find_instance_attribute(object, AttributeRequest(param.name())))
      {
        attributes.add(param.name());

        Attribute *attr = values.add(param.name(), param.type(), ATTR_ELEMENT_OBJECT);
        assert(attr->size == 1);
        /* The center step, then the other ones when they are those of the geometry. */
        const size_t value_size = param.datasize() / param.nvalues();
        memcpy(attr->data_for_write(), param.data(), value_size);
        if (param.nvalues() > 1 && param.nvalues() == int(geom->get_motion_steps())) {
          attr->add_motion(geom);
          for (int step = 1; step < param.nvalues(); step++) {
            memcpy(attr->data_for_write(step),
                   static_cast<const char *>(param.data()) + step * value_size,
                   value_size);
          }
        }
      }
    }

    for (const Object::InstanceAttribute &attr : object->instance_attributes) {
      if (geom_requests.find(attr.name) && !geom->attributes.find(attr.name)) {
        attributes.add(attr.name);
      }
    }
  }

  /* mesh attribute are stored in a single array per data type. here we fill
   * those arrays, and set the offset and element type to create attribute
   * maps next */

  /* Pre-allocate attributes to avoid arrays re-allocation which would
   * take 2x of overall attribute memory usage.
   */
  AttributeTableBuilder builder(dscene);
  vector<AttributeLayoutSpan> next_layout[int(AttrKernelDataType::NUM) + 3];
  const auto layout_index = [](const Geometry *geom, const Attribute *attr) -> int {
    if (attr->element & ATTR_ELEMENT_VOXEL) {
      return -1;
    }
    if (attr->std == ATTR_STD_POSITION) {
      return int(AttrKernelDataType::NUM) + (geom->is_hair() ? 1 : geom->is_pointcloud() ? 2 : 0);
    }
    return int(Attribute::kernel_type(*attr));
  };
  const auto record_layout = [&](const Node *owner, Geometry *geom, const Attribute *attr) {
    if (!attr) {
      return;
    }
    const int index = layout_index(geom, attr);
    if (index < 0) {
      return;
    }
    const bool combined = attr->std == ATTR_STD_POSITION &&
                          (geom->is_hair() || geom->is_pointcloud());
    const size_t count = combined ?
                             attr->size :
                             Attribute::element_size(geom, attr->element, ATTR_PRIM_GEOMETRY);
    const int steps = combined ? (attr->has_motion() ? geom->get_motion_steps() : 1) :
                                 num_device_steps(*attr);
    next_layout[index].push_back(
        {owner, attr->std, attr->name, attr->type, attr->element, count, steps});
  };

  for (size_t i = 0; i < scene->geometry.size(); i++) {
    Geometry *geom = scene->geometry[i];
    AttributeRequestSet &attributes = geom_attributes[i];
    unordered_set<const Attribute *> reserved;
    for (AttributeRequest &req : attributes.requests) {
      Attribute *attr = geom->attributes.find(req);
      if (attr && !reserved.insert(attr).second) {
        /* Store attribute requested in different ways once. */
        continue;
      }
      if (attr && (geom->is_hair() || geom->is_pointcloud())) {
        /* Special cases for packed position + radius. */
        if (attr->std == ATTR_STD_POSITION) {
          builder.reserve_position_radius(geom, attr);
          record_layout(geom, geom, attr);
          continue;
        }
        if (attr->std == ATTR_STD_RADIUS) {
          continue;
        }
      }
      builder.reserve(geom, attr, ATTR_PRIM_GEOMETRY);
      record_layout(geom, geom, attr);
    }
  }

  for (size_t i = 0; i < scene->objects.size(); i++) {
    Object *object = scene->objects[i];

    for (Attribute &attr : object_attribute_values[i].attributes) {
      builder.reserve(object->geometry, &attr, ATTR_PRIM_GEOMETRY);
    }
    for (const AttributeRequest &req : object_attributes[i].requests) {
      if (const Object::InstanceAttribute *attr = find_instance_attribute(object, req)) {
        builder.reserve_instance(*object, *attr);
      }
    }
  }

  /* Object attributes are not recorded as spans, one per instance would cost far more than the
   * table itself. They follow all geometry spans and are freshly created (modified) every update,
   * so they are always written, and uploaded when a value differs; only a table resize, which
   * drops the host buffer, matters. */
  /* table_resized and attributes_need_realloc list the AttrKernelDataType tables by hand. */
  static_assert(int(AttrKernelDataType::NUM) == 8, "Update the per-table flag arrays");
  const bool table_resized[int(AttrKernelDataType::NUM) + 3] = {
      builder.attr_float.resized(),
      builder.attr_float2.resized(),
      builder.attr_float3.resized(),
      builder.attr_float4.resized(),
      builder.attr_uchar4.resized(),
      builder.attr_normal.resized(),
      builder.attr_quaternion.resized(),
      builder.attr_spherical_harmonics_rest.resized(),
      builder.tri_verts.resized(),
      builder.curve_keys.resized(),
      builder.points.resized(),
  };
  bool layout_changed[int(AttrKernelDataType::NUM) + 3];
  for (int index = 0; index < int(AttrKernelDataType::NUM) + 3; ++index) {
    layout_changed[index] = !attribute_layout_valid || table_resized[index] ||
                            next_layout[index] != attribute_layout[index];
  }
  /* A cancelled upload cannot leave a partially rewritten table certified. */
  attribute_layout_valid = false;
  builder.alloc();

  /* The order of those flags needs to match that of AttrKernelDataType. */
  const bool attributes_need_realloc[int(AttrKernelDataType::NUM)] = {
      dscene->attributes_float.need_realloc(),
      dscene->attributes_float2.need_realloc(),
      dscene->attributes_float3.need_realloc(),
      dscene->attributes_float4.need_realloc(),
      dscene->attributes_uchar4.need_realloc(),
      dscene->attributes_normal.need_realloc(),
      dscene->attributes_quaternion.need_realloc(),
      dscene->attributes_spherical_harmonics_rest.need_realloc(),
  };

  /* Position and radius use dedicated primitive buffers, even though their
   * socket types share an ordinary attribute pool. Reallocating that pool must
   * not mark unrelated primitive data for copying. */
  const auto attribute_needs_realloc = [&](const Geometry *geom, const Attribute *attr) {
    const int index = layout_index(geom, attr);
    if (index >= 0 && layout_changed[index]) {
      return true;
    }
    if (attr->std == ATTR_STD_POSITION ||
        (attr->std == ATTR_STD_RADIUS && (geom->is_hair() || geom->is_pointcloud())))
    {
      if (geom->is_hair()) {
        return dscene->curve_keys.need_realloc();
      }
      if (geom->is_pointcloud()) {
        return dscene->points.need_realloc();
      }
      return dscene->tri_verts.need_realloc();
    }
    return attributes_need_realloc[int(Attribute::kernel_type(*attr))];
  };

  /* Fill in attributes. */
  for (size_t i = 0; i < scene->geometry.size(); i++) {
    Geometry *geom = scene->geometry[i];
    AttributeRequestSet &attributes = geom_attributes[i];

    unordered_map<const Attribute *, const AttributeRequest *> added;

    for (AttributeRequest &req : attributes.requests) {
      Attribute *attr = geom->attributes.find(req);

      if (attr) {
        const auto it = added.find(attr);
        if (it != added.end()) {
          /* Store attribute requested in different ways once. */
          req.type = it->second->type;
          req.desc = it->second->desc;
          continue;
        }
        added[attr] = &req;
      }

      /* A packed device buffer can move even when this mesh's CPU values did
       * not change. Keep that copy requirement separate from source dirty
       * flags, which drive displacement, BVHs and retained emitter trees. */
      const bool force_copy = attr && attribute_needs_realloc(geom, attr);
      builder.add(geom, attr, ATTR_PRIM_GEOMETRY, req.type, req.desc, force_copy);

      if (progress.get_cancel()) {
        return;
      }
    }
  }

  builder.begin_object_attributes();
  for (size_t i = 0; i < scene->objects.size(); i++) {
    Object *object = scene->objects[i];
    AttributeRequestSet &attributes = object_attributes[i];
    AttributeSet &values = object_attribute_values[i];

    unordered_map<const Attribute *, const AttributeRequest *> added;

    for (AttributeRequest &req : attributes.requests) {
      if (const Object::InstanceAttribute *instance_attr = find_instance_attribute(object, req)) {
        builder.add_instance(*object, *instance_attr, req.type, req.desc);
        req.row_steps = instance_attr->steps;
        continue;
      }

      Attribute *attr = values.find(req);

      if (attr) {
        const auto it = added.find(attr);
        if (it != added.end()) {
          /* Store attribute requested in different ways once. */
          req.type = it->second->type;
          req.desc = it->second->desc;
          continue;
        }
        added[attr] = &req;
      }

      const bool force_copy = attr && attribute_needs_realloc(object->geometry, attr);
      builder.add(object->geometry, attr, ATTR_PRIM_GEOMETRY, req.type, req.desc, force_copy);

      if (progress.get_cancel()) {
        return;
      }
    }
  }

  /* create attribute lookup maps */
  if (scene->shader_manager->use_osl()) {
    update_osl_globals(device, scene);
  }

  update_svm_attributes(device, dscene, scene, geom_attributes, object_attributes);

  if (progress.get_cancel()) {
    return;
  }

  /* copy to device */
  progress.set_status("Updating Mesh", "Copying Attributes to device");

  builder.copy_to_device_if_modified();

  if (progress.get_cancel()) {
    return;
  }

  /* After mesh attributes and patch tables have been copied to device memory,
   * we need to update offsets in the objects. */
  scene->object_manager->device_update_geom_offsets(device, dscene, scene);
  if (progress.get_cancel()) {
    return;
  }
  for (int index = 0; index < int(AttrKernelDataType::NUM) + 3; ++index) {
    attribute_layout[index] = std::move(next_layout[index]);
  }
  attribute_layout_valid = true;
}

CCL_NAMESPACE_END
