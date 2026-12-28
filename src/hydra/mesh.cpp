/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/mesh.h"
#include "hydra/geometry.inl"
#include "hydra/mesh_attributes.h"
#include "hydra/util.h"
#include "scene/mesh.h"
#include "util/tbb.h"

#include <algorithm>

#include <pxr/base/gf/vec2f.h>
#include <pxr/imaging/hd/geomSubsetSchema.h>
#include <pxr/imaging/hd/legacyDisplayStyleSchema.h>
#include <pxr/imaging/hd/meshSchema.h>
#include <pxr/imaging/hd/meshTopologySchema.h>
#include <pxr/imaging/hd/sceneIndex.h>
#include <pxr/imaging/hd/subdivisionTagsSchema.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

/* Remove the tangents of all UV maps: they follow the UVs, positions and normals, and Cycles
 * computes only missing ones. */
void RemoveTangents(AttributeSet &attributes)
{
  std::vector<ustring> uvNames;
  for (const Attribute &attr : attributes.attributes) {
    if (attr.type == TypeFloat2) {
      uvNames.push_back(attr.name);
    }
  }
  for (const ustring &name : uvNames) {
    for (const char *suffix :
         {".tangent", ".tangent_sign", ".undisplaced_tangent", ".undisplaced_tangent_sign"})
    {
      attributes.remove(ustring(name.string() + suffix));
    }
  }
  /* Tangents without a UV map. */
  for (const AttributeStandard std : {ATTR_STD_UV_TANGENT,
                                      ATTR_STD_UV_TANGENT_SIGN,
                                      ATTR_STD_UV_TANGENT_UNDISPLACED,
                                      ATTR_STD_UV_TANGENT_SIGN_UNDISPLACED})
  {
    while (attributes.find(std)) {
      attributes.remove(std);
    }
  }
}

template<typename T>
VtValue ComputeTriangulatedUniformPrimvar(VtValue value, const VtIntArray &primitiveParams)
{
  T output;
  output.reserve(primitiveParams.size());
  const T &input = value.Get<T>();

  for (size_t i = 0; i < primitiveParams.size(); ++i) {
    const int faceIndex = HdMeshUtil::DecodeFaceIndexFromCoarseFaceParam(primitiveParams[i]);

    output.push_back(input[faceIndex]);
  }

  return VtValue(output);
}

VtValue ComputeTriangulatedUniformPrimvar(VtValue value,
                                          const HdType valueType,
                                          const VtIntArray &primitiveParams)
{
  switch (valueType) {
    case HdTypeFloat:
      return ComputeTriangulatedUniformPrimvar<VtFloatArray>(value, primitiveParams);
    case HdTypeFloatVec2:
      return ComputeTriangulatedUniformPrimvar<VtVec2fArray>(value, primitiveParams);
    case HdTypeFloatVec3:
      return ComputeTriangulatedUniformPrimvar<VtVec3fArray>(value, primitiveParams);
    case HdTypeFloatVec4:
      return ComputeTriangulatedUniformPrimvar<VtVec4fArray>(value, primitiveParams);
    default:
      TF_RUNTIME_ERROR("Unsupported attribute type %d", static_cast<int>(valueType));
      return VtValue();
  }
}

/* Cycles reads the UV map as float2 per face corner (mikktspace tangents, primitive_uv), so expand
 * UVs at other interpolations to face-varying. */
VtVec2fArray ComputeFaceVaryingUV(const VtVec2fArray &uv,
                                  const HdInterpolation interpolation,
                                  const HdMeshTopology &topology)
{
  if (interpolation == HdInterpolationFaceVarying) {
    return uv;
  }
  const VtIntArray &counts = topology.GetFaceVertexCounts();
  const VtIntArray &indices = topology.GetFaceVertexIndices();
  VtVec2fArray result;
  result.reserve(indices.size());
  for (size_t face = 0, corner = 0; face < counts.size(); ++face) {
    for (int i = 0; i < counts[face]; ++i, ++corner) {
      const size_t index = (interpolation == HdInterpolationUniform)  ? face :
                           (interpolation == HdInterpolationConstant) ? 0 :
                           (corner < indices.size())                  ? size_t(indices[corner]) :
                                                                        uv.size();
      if (index >= uv.size()) {
        return {};
      }
      result.push_back(uv[index]);
    }
  }
  return result;
}

/* Call setCorner(triangle corner, face corner) for the triangles of the concave polygons, with the
 * indices into the corners of all triangles and into the face vertex indices. */
template<typename SetCorner>
void ForEachConcaveCorner(const std::vector<ConcavePolygon> &polygons,
                          const VtIntArray &primitiveParams,
                          const bool leftHanded,
                          const SetCorner &setCorner)
{
  for (const ConcavePolygon &polygon : polygons) {
    /* The triangles are in the order of the faces. Hole faces have none. */
    const auto first = std::ranges::lower_bound(
        primitiveParams, int(polygon.face), {}, HdMeshUtil::DecodeFaceIndexFromCoarseFaceParam);
    if (first == primitiveParams.end() ||
        HdMeshUtil::DecodeFaceIndexFromCoarseFaceParam(*first) != int(polygon.face))
    {
      continue;
    }
    const size_t triangleCorner = size_t(first - primitiveParams.begin()) * 3;
    for (size_t i = 0; i < polygon.corners.size(); ++i) {
      /* HdMeshUtil swaps the last two corners of left-handed triangles. */
      const size_t swapped = (leftHanded && i % 3 != 0) ? (i % 3 == 1 ? i + 1 : i - 1) : i;
      setCorner(triangleCorner + i, polygon.start + polygon.corners[swapped]);
    }
  }
}

/* How the polygons of the mesh are cut into triangles. */
struct Triangulation {
  HdMeshUtil &util;
  const VtIntArray &primitiveParams;
  const std::vector<ConcavePolygon> &concavePolygons;
  bool leftHanded;
};

template<typename T>
void SetConcaveCorners(const VtValue &source,
                       const Triangulation &triangulation,
                       VtValue &triangulated)
{
  const T &input = source.UncheckedGet<T>();
  T output = triangulated.UncheckedRemove<T>();
  auto *const data = output.data();
  ForEachConcaveCorner(triangulation.concavePolygons,
                       triangulation.primitiveParams,
                       triangulation.leftHanded,
                       [&](const size_t triangleCorner, const size_t faceCorner) {
                         if (triangleCorner < output.size() && faceCorner < input.size()) {
                           data[triangleCorner] = input.cdata()[faceCorner];
                         }
                       });
  triangulated = VtValue::Take(output);
}

VtValue ComputeTriangulatedFaceVaryingPrimvar(const VtValue &value,
                                              const HdType valueType,
                                              const Triangulation &triangulation)
{
  VtValue triangulated = value;
  if (triangulation.util.ComputeTriangulatedFaceVaryingPrimvar(
          HdGetValueData(value), value.GetArraySize(), valueType, &triangulated)
#if PXR_VERSION >= 2511
      == HdMeshComputationResult::Error
#else
      == false
#endif
  )
  {
    return VtValue();
  }
  if (triangulation.concavePolygons.empty()) {
    return triangulated;
  }
  switch (valueType) {
    case HdTypeFloat:
      SetConcaveCorners<VtFloatArray>(value, triangulation, triangulated);
      break;
    case HdTypeFloatVec2:
      SetConcaveCorners<VtVec2fArray>(value, triangulation, triangulated);
      break;
    case HdTypeFloatVec3:
      SetConcaveCorners<VtVec3fArray>(value, triangulation, triangulated);
      break;
    case HdTypeFloatVec4:
      SetConcaveCorners<VtVec4fArray>(value, triangulation, triangulated);
      break;
    default:
      TF_RUNTIME_ERROR("Unsupported attribute type %d", static_cast<int>(valueType));
      return VtValue();
  }
  return triangulated;
}

/* Topology from the scene: negative counts or indices, or counts that do not add up to the
 * indices, would be read out of bounds. */
bool ValidPolygons(const VtIntArray &counts, const VtIntArray &indices, const int numVerts)
{
  size_t numCorners = 0;
  for (const int count : counts) {
    if (count < 0) {
      return false;
    }
    numCorners += size_t(count);
  }
  return numCorners == indices.size() &&
         std::ranges::all_of(indices, [numVerts](const int v) { return v >= 0 && v < numVerts; });
}

/* Creases from the scene, for the same reason. The sharpnesses are one per crease or one per
 * edge. */
bool ValidCreases(const PxOsdSubdivTags &tags, const int numVerts)
{
  const VtIntArray lengths = tags.GetCreaseLengths();
  const VtIntArray indices = tags.GetCreaseIndices();
  const size_t numWeights = tags.GetCreaseWeights().size();
  return ValidPolygons(lengths, indices, numVerts) &&
         std::ranges::all_of(lengths, [](const int length) { return length > 0; }) &&
         (numWeights == lengths.size() || numWeights == indices.size() - lengths.size());
}

/* Karma in husk ignores a primvars:vm_cuspangle, so does this. */
float KarmaCuspAngle(const HdPrimvarsSchema &primvars)
{
  const VtValue angle = ReadPrimvar(primvars, TfToken("karma:object:cuspangle"));
  return VtValue::Cast<float>(angle).GetWithDefault(60.0f);
}

/* Reverse the winding of every face in an array of per-corner values, keeping the first
 * corner of each face in place. */
void ReverseFaceCorners(const VtIntArray &vertCounts,
                        char *corners,
                        const size_t stride,
                        const size_t numCorners)
{
  size_t start = 0;
  for (const int count : vertCounts) {
    if (count < 0 || start + count > numCorners) {
      return;
    }
    char *const face = corners + start * stride;
    for (int a = 1, b = count - 1; a < b; ++a, --b) {
      std::swap_ranges(face + a * stride, face + (a + 1) * stride, face + b * stride);
    }
    start += count;
  }
}

/* Pointiness and Random Per Island, which Blender's sync computes, when a shader reads them. Like
 * Blender, on the control mesh of subdivision meshes, interpolated by the tessellation. */
void PopulateIslandAttributes(Mesh *mesh,
                              Scene *scene,
                              const HdMeshTopology &topology,
                              const Triangulation &triangulation)
{
  const VtIntArray &primitiveParams = triangulation.primitiveParams;
  const bool subdivision = mesh->get_subdivision_type() != Mesh::SUBDIVISION_NONE;
  AttributeSet &attributes = subdivision ? mesh->subd_attributes : mesh->attributes;
  attributes.remove(ATTR_STD_POINTINESS);
  attributes.remove(ATTR_STD_RANDOM_PER_ISLAND);

  /* Karma's ray:primid (HdCyclesMaterial::AddPrimvarAOVs): the polygon index plus one.
   * shortcut: a float, exact up to 2^24 polygons; an int attribute if meshes get bigger. */
  const ustring faceIndex(HdCyclesMaterial::kFaceIndexAttribute);
  attributes.remove(faceIndex);
  if (mesh->need_attribute(scene, faceIndex)) {
    float *data = attributes.add(faceIndex, TypeFloat, ATTR_ELEMENT_FACE)->data_for_write<float>();
    if (subdivision) {
      for (int i = 0; i < topology.GetNumFaces(); ++i) {
        data[i] = float(i + 1);
      }
    }
    else {
      /* Per triangle, from the polygon it was cut from. */
      for (size_t i = 0; i < primitiveParams.size(); ++i) {
        data[i] = float(HdMeshUtil::DecodeFaceIndexFromCoarseFaceParam(primitiveParams[i]) + 1);
      }
    }
  }

  /* Karma's ray:hituv, per face corner: quads (s, t) from corner 0 (0, 0) to corner 2 (1, 1),
   * triangles the weights of vertex 1 and 2, interpolated over the triangles (or the subdivided
   * face). shortcut: exact for parallelogram quads, other quads are close to Karma's bilinear
   * (s, t); n-gons get corners on a circle, Karma's own n-gon parameters are not matched. */
  const ustring hitUv(HdCyclesMaterial::kHitUvAttribute);
  attributes.remove(hitUv);
  if (mesh->need_attribute(scene, hitUv)) {
    VtVec2fArray corners;
    corners.reserve(topology.GetFaceVertexIndices().size());
    for (const int count : topology.GetFaceVertexCounts()) {
      for (int i = 0; i < count; ++i) {
        if (count == 4) {
          corners.push_back(GfVec2f(float(i == 1 || i == 2), float(i >= 2)));
        }
        else if (count == 3) {
          corners.push_back(GfVec2f(float(i == 1), float(i == 2)));
        }
        else {
          const float angle = M_2PI_F * float(i) / float(count);
          corners.push_back(GfVec2f(0.5f + 0.5f * cosf(angle), 0.5f + 0.5f * sinf(angle)));
        }
      }
    }
    const VtValue value = subdivision ? VtValue(corners) :
                                        ComputeTriangulatedFaceVaryingPrimvar(
                                            VtValue(corners), HdTypeFloatVec2, triangulation);
    if (!value.IsEmpty()) {
      ApplyPrimvars(attributes, hitUv, value, ATTR_ELEMENT_CORNER, ATTR_STD_NONE);
      Attribute *const attr = attributes.find(hitUv);
      if (attr && subdivision && topology.GetOrientation() == HdTokens->leftHanded) {
        /* The face corners were reversed in PopulateTopology. */
        ReverseFaceCorners(topology.GetFaceVertexCounts(),
                           static_cast<char *>(attr->data_for_write<void>()),
                           attr->data_sizeof(),
                           corners.size());
      }
    }
  }

  /* Ptex coordinates of polygon meshes; the dicing writes them for subdivision meshes. Per face
   * corner the quad (u, v) from corner 0 (0, 0) along edge 0-1 to corner 2 (1, 1), per triangle
   * the Ptex face id, numbered like subd_ptex_offset (an n-gon takes n ids). Triangles are for
   * triangle mesh type files: corners (0, 0) (1, 0) (0, 1), so (u, v) are the weights of corners 1
   * and 2, and face id -(face index + 2), which quad files read as the Missing color. Left-handed
   * meshes need no swap here: the corners keep their authored order. */
  if (!subdivision) {
    attributes.remove(ATTR_STD_PTEX_UV);
    attributes.remove(ATTR_STD_PTEX_FACE_ID);
  }
  if (!subdivision && mesh->need_attribute(scene, ATTR_STD_PTEX_UV)) {
    VtVec2fArray corners;
    corners.reserve(topology.GetFaceVertexIndices().size());
    VtFloatArray faceIds;
    faceIds.reserve(topology.GetNumFaces());
    int ptexOffset = 0;
    size_t nonQuads = 0, triangles = 0;
    for (const int count : topology.GetFaceVertexCounts()) {
      for (int i = 0; i < count; ++i) {
        corners.push_back(count == 4 ? GfVec2f(float(i == 1 || i == 2), float(i >= 2)) :
                          count == 3 ? GfVec2f(float(i == 1), float(i == 2)) :
                                       GfVec2f(0.0f));
      }
      /* shortcut: n-gon sub-faces need the subdivision, without it they read the Missing color
       * (face id -1); split them here if polygon meshes with Ptex n-gons show up. */
      faceIds.push_back(count == 4 ? float(ptexOffset) :
                        count == 3 ? -float(faceIds.size() + 2) :
                                     -1.0f);
      nonQuads += count != 4;
      triangles += count == 3;
      ptexOffset += (count == 4) ? 1 : count;
    }
    /* An all-triangle mesh is for triangle mesh type files: no warning. */
    if (triangles == faceIds.size()) {
      nonQuads = 0;
    }
    const VtValue uv = ComputeTriangulatedFaceVaryingPrimvar(
        VtValue(corners), HdTypeFloatVec2, triangulation);
    if (uv.IsHolding<VtVec2fArray>() &&
        uv.UncheckedGet<VtVec2fArray>().size() == primitiveParams.size() * 3)
    {
      const VtVec2fArray &uvs = uv.UncheckedGet<VtVec2fArray>();
      float2 *dataUv = attributes.add(ATTR_STD_PTEX_UV)->data_for_write<float2>();
      for (size_t i = 0; i < uvs.size(); ++i) {
        dataUv[i] = make_float2(uvs[i][0], uvs[i][1]);
      }
      float *dataFace = attributes.add(ATTR_STD_PTEX_FACE_ID)->data_for_write<float>();
      for (size_t i = 0; i < primitiveParams.size(); ++i) {
        dataFace[i] = faceIds[HdMeshUtil::DecodeFaceIndexFromCoarseFaceParam(primitiveParams[i])];
      }
    }
    if (nonQuads) {
      const std::string message = string_printf(
          "%s: %zu non-quad faces render the Missing color with Ptex textures, they need "
          "subdivision",
          mesh->name.c_str(),
          nonQuads);
      TF_WARN("%s", message.c_str());
      /* husk hides TF warnings, the Cycles log reaches its output. */
      LOG_WARNING << message;
    }
  }

  const bool needPointiness = mesh->need_attribute(scene, ATTR_STD_POINTINESS);
  const bool needIsland = mesh->need_attribute(scene, ATTR_STD_RANDOM_PER_ISLAND);
  const Attribute *attr_P = attributes.find(ATTR_STD_POSITION);
  if ((!needPointiness && !needIsland) || !attr_P) {
    return;
  }

  const VtIntArray &counts = topology.GetFaceVertexCounts();
  const VtIntArray &indices = topology.GetFaceVertexIndices();
  const int numVerts = topology.GetNumPoints();
  if (attr_P->size < numVerts || !ValidPolygons(counts, indices, numVerts)) {
    return;
  }

  const PolygonMesh polygons = {attr_P->data<packed_float3>(),
                                numVerts,
                                counts.data(),
                                counts.size(),
                                indices.data(),
                                topology.GetOrientation() == HdTokens->leftHanded};

  if (needPointiness) {
    const std::vector<float> pointiness = compute_pointiness(polygons);
    std::ranges::copy(pointiness, attributes.add(ATTR_STD_POINTINESS)->data_for_write<float>());
  }
  if (needIsland) {
    const std::vector<float> island = compute_random_per_island(polygons);
    float *data = attributes.add(ATTR_STD_RANDOM_PER_ISLAND)->data_for_write<float>();
    if (subdivision) {
      std::ranges::copy(island, data);
    }
    else {
      /* Per triangle, from the polygon it was cut from. */
      for (size_t i = 0; i < primitiveParams.size(); ++i) {
        data[i] = island[HdMeshUtil::DecodeFaceIndexFromCoarseFaceParam(primitiveParams[i])];
      }
    }
  }
}

/* Blender's Generated coordinates: 0 to 1 over the bounds of the mesh, on its surface and for the
 * volume inside. Cycles uses the positions for both without these attributes. */
void PopulateGeneratedBounds(Mesh *mesh, const Scene *scene, const size_t numVerts)
{
  const bool subdivision = mesh->get_subdivision_type() != Mesh::SUBDIVISION_NONE;
  AttributeSet &attributes = subdivision ? mesh->subd_attributes : mesh->attributes;
  const Attribute *attr_P = attributes.find(ATTR_STD_POSITION);
  if (!attr_P || numVerts == 0 || attr_P->size < numVerts) {
    return;
  }
  const packed_float3 *P = attr_P->data<packed_float3>();
  BoundBox bounds = BoundBox::empty;
  for (size_t i = 0; i < numVerts; ++i) {
    bounds.grow(P[i]);
  }
  /* The middle along an axis without a size, like Blender. */
  const float3 size = bounds.size();
  const float3 scale = safe_divide(one_float3(), size);
  const float3 offset = select(size == 0.0f, make_float3(0.5f), -bounds.min * scale);
  const Transform transform = transform_translate(offset) * transform_scale(scale);

  if (mesh->need_attribute(scene, ATTR_STD_GENERATED)) {
    Attribute *const attr = attributes.add(ATTR_STD_GENERATED);
    packed_float3 *generated = attr->data_for_write<packed_float3>();
    /* Also when only the points moved and the attribute existed: a write does not mark it. */
    attr->modified = true;
    for (size_t i = 0; i < numVerts; ++i) {
      generated[i] = transform_point(&transform, P[i]);
    }
  }
  Attribute *const attr_transform = mesh->attributes.add(ATTR_STD_GENERATED_TRANSFORM);
  *attr_transform->data_for_write<Transform>() = transform;
  attr_transform->modified = true;
}

}  // namespace

Transform convert_transform(const GfMatrix4d &matrix)
{
  return make_transform(matrix[0][0],
                        matrix[1][0],
                        matrix[2][0],
                        matrix[3][0],
                        matrix[0][1],
                        matrix[1][1],
                        matrix[2][1],
                        matrix[3][1],
                        matrix[0][2],
                        matrix[1][2],
                        matrix[2][2],
                        matrix[3][2]);
}

HdCyclesMesh::HdCyclesMesh(const SdfPath &rprimId)
    : HdCyclesGeometry(rprimId), _util(&_topology, rprimId)
{
}

HdCyclesMesh::~HdCyclesMesh() = default;

bool HdCyclesMesh::RediceEnabled()
{
  static const bool enabled = TfGetenvBool("HD_CYCLES_REDICE", false);
  return enabled;
}

static bool HasPixelDicing(const Mesh *mesh)
{
  return mesh->get_subdivision_type() != Mesh::SUBDIVISION_NONE &&
         mesh->get_subd_adaptive_space() == Mesh::SUBDIVISION_ADAPTIVE_SPACE_PIXEL &&
         mesh->get_num_subd_faces() != 0;
}

/* The cage and its motion remain in subd_attributes. Drop data derived from the old
 * triangles just as for a points edit, before the next device update counts vertices. */
static void InvalidateDicing(Mesh *mesh)
{
  RemoveTangents(mesh->attributes);
  mesh->attributes.remove(ATTR_STD_VERTEX_NORMAL);
  mesh->attributes.remove(ATTR_STD_CORNER_NORMAL);
  mesh->attributes.remove(ATTR_STD_POSITION_UNDISPLACED);
  mesh->attributes.remove(ATTR_STD_NORMAL_UNDISPLACED);
  mesh->clear_tessellation();
  mesh->tag_position_modified();
}

void HdCyclesMesh::RediceForCamera(Scene *scene)
{
  for (Geometry *geom : scene->geometry) {
    if (geom->is_mesh()) {
      Mesh *mesh = static_cast<Mesh *>(geom);
      if (HasPixelDicing(mesh) && mesh->num_triangles() != 0) {
        InvalidateDicing(mesh);
        mesh->tag_update(scene, true);
      }
    }
  }
}

HdDirtyBits HdCyclesMesh::GetInitialDirtyBitsMask() const
{
  HdDirtyBits bits = HdCyclesGeometry::GetInitialDirtyBitsMask();
  bits |= HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyNormals |
          HdChangeTracker::DirtyPrimvar | HdChangeTracker::DirtyTopology |
          HdChangeTracker::DirtyDisplayStyle | HdChangeTracker::DirtySubdivTags;
  return bits;
}

HdDirtyBits HdCyclesMesh::_PropagateDirtyBits(HdDirtyBits bits) const
{
  if (bits & (HdChangeTracker::DirtyMaterialId)) {
    // Update used shaders from geometry subsets if any exist in the topology
    bits |= HdChangeTracker::DirtyTopology;
  }
  if (_invalidTopology && (bits & HdChangeTracker::DirtyPoints)) {
    /* The faces can be valid with the new points. */
    bits |= HdChangeTracker::DirtyTopology;
  }

  if (bits & (HdChangeTracker::DirtyTopology | HdChangeTracker::DirtyDisplayStyle |
              HdChangeTracker::DirtySubdivTags))
  {
    // Do full topology update when display style or subdivision changes
    bits |= HdChangeTracker::DirtyTopology | HdChangeTracker::DirtyDisplayStyle |
            HdChangeTracker::DirtySubdivTags;
  }

  if (bits & (HdChangeTracker::DirtyTopology)) {
    // Changing topology clears the geometry, so need to populate everything again
    bits |= HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyNormals |
            HdChangeTracker::DirtyPrimvar;
  }

  return bits;
}

void HdCyclesMesh::Populate(HdSceneDelegate *sceneDelegate, HdDirtyBits dirtyBits, bool &rebuild)
{
  /* Rebuild subdivision and displacement from the authored geometry when primvars change.
   * Decided here, under the scene lock, because displacement depends on shader state. */
  if ((dirtyBits & HdChangeTracker::DirtyPrimvar) &&
      (_geom->get_subdivision_type() != Mesh::SUBDIVISION_NONE || _geom->has_true_displacement() ||
       IsAdaptiveSubdivision(sceneDelegate) != _adaptiveSubdivision || _simplified))
  {
    dirtyBits |= HdChangeTracker::DirtyTopology | HdChangeTracker::DirtyPoints |
                 HdChangeTracker::DirtyNormals;
  }
  /* Subdivided meshes ignore authored normals. Removing their computed ones without new points or
   * a new topology, which populate the normals too, would leave the diced mesh without any. */
  if (_geom->get_subdivision_type() != Mesh::SUBDIVISION_NONE) {
    dirtyBits &= ~HdChangeTracker::DirtyNormals;
  }
  /* New normals displace the authored points again. */
  if ((dirtyBits & HdChangeTracker::DirtyNormals) && _geom->has_true_displacement()) {
    dirtyBits |= HdChangeTracker::DirtyPoints;
  }

  /* The cusp angle is a constant primvar, whose edits only dirty the primvars. */
  if (dirtyBits & HdChangeTracker::DirtyPrimvar) {
    const float cuspAngle = KarmaCuspAngle(
        HdPrimvarsSchema::GetFromParent(GetPrim(sceneDelegate, GetId()).dataSource));
    if (cuspAngle != _cuspAngle) {
      _cuspAngle = cuspAngle;
      dirtyBits |= HdChangeTracker::DirtyNormals;
    }
  }

  /* Read once, large arrays take a while. A new topology always comes with DirtyPoints. */
  VtValue points;
  if (dirtyBits & (HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyTopology)) {
    points = ReadPrimvar(
        HdPrimvarsSchema::GetFromParent(GetPrim(sceneDelegate, GetId()).dataSource),
        HdTokens->points);
  }
  /* The triangles follow the shape: moved points that need other ones are a new topology, so that
   * a frame does not depend on the frames before it. */
  if ((dirtyBits & HdChangeTracker::DirtyPoints) &&
      !HdChangeTracker::IsTopologyDirty(dirtyBits, GetId()) &&
      _geom->get_subdivision_type() == Mesh::SUBDIVISION_NONE &&
      FindConcavePolygons(points) != _concavePolygons)
  {
    dirtyBits |= HdChangeTracker::DirtyTopology | HdChangeTracker::DirtyNormals |
                 HdChangeTracker::DirtyPrimvar;
  }

  const bool topologyDirty = HdChangeTracker::IsTopologyDirty(dirtyBits, GetId());
  if (topologyDirty) {
    PopulateTopology(sceneDelegate, points);
  }

  if (dirtyBits & HdChangeTracker::DirtyPoints) {
    PopulatePoints(sceneDelegate, points);
  }

  // Must happen after topology update, so that normals attribute size can be calculated. Moved
  // points need it too: Cycles computes the normals of meshes without authored ones only when
  // the attribute is missing, and Hydra sends no DirtyNormals for them. A new topology resets
  // the flat faces of uniform normals.
  if (topologyDirty ||
      (dirtyBits & (HdChangeTracker::DirtyNormals | HdChangeTracker::DirtyPoints)))
  {
    PopulateNormals(sceneDelegate);
  }

  /* Moved points change the pointiness, and shader changes resync the primvars. Before the
   * attribute-only update is tagged. */
  if (dirtyBits & (HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyPrimvar)) {
    PopulateIslandAttributes(_geom,
                             (Scene *)_geom->get_owner(),
                             _topology,
                             {_util,
                              _primitiveParams,
                              _concavePolygons,
                              _topology.GetOrientation() == HdTokens->leftHanded});
  }

  if (dirtyBits & (HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyPrimvar)) {
    const bool generatedBounds =
        VtValue::Cast<bool>(
            GetObjectSetting(
                HdPrimvarsSchema::GetFromParent(GetPrim(sceneDelegate, GetId()).dataSource),
                "use_generated_bounds"))
            .GetWithDefault(false);
    if (generatedBounds) {
      PopulateGeneratedBounds(
          _geom, (const Scene *)_geom->get_owner(), size_t(_topology.GetNumPoints()));
    }
    else if (_generatedBounds) {
      for (AttributeSet *attributes : {&_geom->attributes, &_geom->subd_attributes}) {
        attributes->remove(ATTR_STD_GENERATED);
        attributes->remove(ATTR_STD_GENERATED_TRANSFORM);
      }
    }
    else if (dirtyBits & HdChangeTracker::DirtyPoints) {
      /* Mesh::update_generated copies the undisplaced positions only if Generated is missing.
       * Drop that copy when the points move, including on the subdivision control mesh. */
      AttributeSet &attributes = _geom->get_subdivision_type() == Mesh::SUBDIVISION_NONE ?
                                     _geom->attributes :
                                     _geom->subd_attributes;
      attributes.remove(ATTR_STD_GENERATED);
    }
    _generatedBounds = generatedBounds;
  }

  const bool attributesDirty = dirtyBits &
                               (HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyNormals |
                                HdChangeTracker::DirtyPrimvar);
  if (attributesDirty) {
    RemoveTangents(_geom->attributes);
  }

  // Must happen after topology update, so that appropriate attribute set can be selected
  if (dirtyBits & HdChangeTracker::DirtyPrimvar) {
    PopulatePrimvars(sceneDelegate);
  }

  if (attributesDirty && _geom->get_subdivision_type() == Mesh::SUBDIVISION_NONE &&
      !_geom->is_modified())
  {
    /* An attribute-only edit does not need a BVH update. */
    Scene *const scene = (Scene *)_geom->get_owner();
    _geom->add_vertex_normals();
    _geom->update_tangents(scene, true);
    _geom->update_tangents(scene, false);
    _geom->tag_update(scene, false);
  }

  /* Moved points of a subdivided mesh are diced again, into other triangles. Not from the modified
   * sockets: new positions tag all of them (Geometry::tag_position_modified). */
  rebuild = topologyDirty || ((dirtyBits & HdChangeTracker::DirtyPoints) &&
                              _geom->get_subdivision_type() != Mesh::SUBDIVISION_NONE);
  /* PopulatePoints already set the dicing transform for a new cage. Otherwise follow
   * the same first instance, including when only the instancer was dirtied. */
  if (!rebuild && RediceEnabled() && !_session->IsViewport() && HasPixelDicing(_geom) &&
      !_instances.empty())
  {
    const Transform tfm = _instanceArray ? _instances[0]->get_instance_tfm()[0] :
                                           _instances[0]->get_tfm();
    if (tfm != _geom->get_subd_objecttoworld()) {
      _geom->set_subd_objecttoworld(tfm);
      InvalidateDicing(_geom);
      rebuild = true;
    }
  }
}

void HdCyclesMesh::PopulatePoints(HdSceneDelegate *sceneDelegate, const VtValue &value)
{
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);

  /* Missing points are no points: the topology allocated the positions already. */
  const bool valid = value.IsHolding<VtVec3fArray>();
  if (!valid) {
    TF_WARN("Invalid points data for %s", GetId().GetText());
  }
  const VtVec3fArray points = value.GetWithDefault<VtVec3fArray>();
  const size_t numPoints = _topology.GetNumPoints();

  const bool subdivision = _geom->get_subdivision_type() != Mesh::SUBDIVISION_NONE;
  if (subdivision) {
    /* Drop the previous tessellation, like the topology update: Mesh::tessellate takes every
     * vertex of the mesh as a base vertex, and reads the positions past their end otherwise. */
    _geom->clear_tessellation();
    /* Diced where the first instance is now, also when only the points changed since then. The
     * object of an instance array has no transform of its own. */
    if (!_instances.empty()) {
      _geom->set_subd_objecttoworld(_instanceArray ? _instances[0]->get_instance_tfm()[0] :
                                                     _instances[0]->get_tfm());
    }
  }
  AttributeSet &attributes = (subdivision) ? _geom->subd_attributes : _geom->attributes;
  Attribute *attr_P = attributes.add(ATTR_STD_POSITION);
  if (points.size() < numPoints) {
    if (valid) {
      TF_WARN("Not enough points for %s", GetId().GetText());
    }
    /* The positions are already allocated and not initialized: collapse the mesh. Motion steps
     * from an earlier sync would still show it. */
    attr_P->remove_motion();
    std::fill_n(attr_P->data_for_write<packed_float3>(), numPoints, packed_float3(zero_float3()));
    _geom->tag_position_modified();
  }
  else {
    SetPositions(attr_P, primvars, points, numPoints);
  }

  /* New points make the undisplaced copy stale. It lives on the (tessellated) mesh attributes
   * for subdivision meshes too. */
  _geom->attributes.remove(ATTR_STD_POSITION_UNDISPLACED);
  _geom->attributes.remove(ATTR_STD_NORMAL_UNDISPLACED);
}

void HdCyclesMesh::PopulateNormals(HdSceneDelegate *sceneDelegate)
{
  _geom->attributes.remove(ATTR_STD_VERTEX_NORMAL);
  _geom->attributes.remove(ATTR_STD_CORNER_NORMAL);
  _geom->subd_attributes.remove(ATTR_STD_VERTEX_NORMAL);

  // Authored normals should only exist on triangle meshes
  if (_geom->get_subdivision_type() != Mesh::SUBDIVISION_NONE) {
    return;
  }

  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  /* Also for subdivision schemes: Karma uses the authored normals at refine level 0. */
  const HdInterpolation interpolation = ReadPrimvarInterpolation(primvars, HdTokens->normals);
  /* A polygon mesh (scheme "none") without normals is cusped like Karma: faceted where the faces
   * turn more than Karma's Cusp Angle (60 degrees by default). Cusp angle 0 is faceted, as USD
   * specifies. */
  const bool cusp = interpolation == HdInterpolationCount &&
                    _topology.GetScheme() == PxOsdOpenSubdivTokens->none;
  const float cuspAngle = cusp ? _cuspAngle : 180.0f;
  /* Uniform normals are the faces' own (Cycles computes them in the kernel): flat faces. */
  const bool faceted = interpolation == HdInterpolationUniform || cuspAngle <= 0.0f;
  const bool smooth = !_flatShading && !faceted;
  if (std::ranges::any_of(_geom->get_smooth(), [&](const bool s) { return s != smooth; })) {
    std::ranges::fill(_geom->get_smooth(), smooth);
    _geom->tag_smooth_modified();
  }
  if (interpolation == HdInterpolationCount) {
    if (smooth && cuspAngle < 180.0f) {
      /* Isolated: while waiting, this thread must not run another prim's sync, which would wait
       * for the scene lock this one holds. */
      isolate_task(
          [&] { add_cusped_normals(_geom, cuspAngle, _vertexCornersStart, _vertexCorners); });
      /* Only points edits use the corners again: final renders free them. */
      if (!_session->IsViewport()) {
        _vertexCornersStart = std::vector<int>();
        _vertexCorners = std::vector<int>();
      }
    }
    return;  // Without cusps Cycles computes smooth vertex normals
  }
  const VtValue value = ReadPrimvar(primvars, HdTokens->normals);

  if (!value.IsHolding<VtVec3fArray>()) {
    TF_WARN("Invalid normals data for %s", GetId().GetText());
    return;
  }

  const auto &normals = value.UncheckedGet<VtVec3fArray>();
  /* A value USD could not read arrives as an empty array of the right type. */
  size_t expected = 0;
  if (interpolation == HdInterpolationConstant) {
    expected = 1;
  }
  else if (interpolation == HdInterpolationVertex || interpolation == HdInterpolationVarying) {
    expected = _geom->num_verts();
  }
  if (normals.size() < expected) {
    TF_WARN("Not enough normals for %s", GetId().GetText());
    return;
  }

  if (interpolation == HdInterpolationUniform) {
    TF_VERIFY(normals.size() == static_cast<size_t>(_topology.GetNumFaces()));
    /* Nothing more to do, face normals are computed on demand in the kernel. */
    return;
  }
  if (interpolation == HdInterpolationFaceVarying) {
    TF_VERIFY(normals.size() == static_cast<size_t>(_topology.GetNumFaceVaryings()));
  }

  const Triangulation triangulation = {_util,
                                       _primitiveParams,
                                       _concavePolygons,
                                       _topology.GetOrientation() == HdTokens->leftHanded};
  /* Normals as the triangles need them: per vertex, or per corner in the order of the triangles.
   * Empty when they do not fit. */
  const auto expand = [&](const VtValue &value) -> VtVec3fArray {
    if (interpolation == HdInterpolationConstant) {
      return VtVec3fArray(_geom->num_verts(), value.UncheckedGet<VtVec3fArray>().AsConst()[0]);
    }
    if (interpolation != HdInterpolationFaceVarying) {
      return value.UncheckedGet<VtVec3fArray>();
    }
    const VtValue triangulated = ComputeTriangulatedFaceVaryingPrimvar(
        value, HdTypeFloatVec3, triangulation);
    return triangulated.IsHolding<VtVec3fArray>() &&
                   triangulated.GetArraySize() == _geom->num_triangles() * 3 ?
               triangulated.UncheckedGet<VtVec3fArray>() :
               VtVec3fArray();
  };

  /* With motion blur, animated normals are read at the times of the positions' steps. */
  const HdSampledDataSourceHandle normalsDs =
      primvars.GetPrimvar(HdTokens->normals).GetFlattenedPrimvarValue();
  const int numSteps = int(_positionTimes.size());
  const bool animated = mesh_normal_steps(*_geom) == numSteps &&
                        MovesOver(normalsDs, _positionTimes);
  const auto readStep = [&](const int step) {
    const int center = (numSteps - 1) / 2;
    const int time = step == 0 ? center : step <= center ? step - 1 : step;
    const VtValue stepValue = animated ? normalsDs->GetValue(_positionTimes[time]) : value;
    return expand(stepValue.IsHolding<VtVec3fArray>() &&
                          stepValue.GetArraySize() == normals.size() ?
                      stepValue :
                      value);
  };

  static_assert(sizeof(GfVec3f) == sizeof(packed_float3));
  VtVec3fArray current = readStep(0);
  int currentStep = 0;
  if (current.empty()) {
    return;
  }
  const auto stepNormals = [&](const int step) -> const packed_float3 * {
    if (step != currentStep) {
      if (!animated) {
        return nullptr;
      }
      current = VtVec3fArray(); /* Before the next one is made. */
      current = readStep(step);
      currentStep = step;
    }
    return reinterpret_cast<const packed_float3 *>(current.cdata());
  };
  if (interpolation == HdInterpolationFaceVarying) {
    add_corner_normals_towards_winding(_geom, stepNormals);
  }
  else {
    add_normals_towards_winding(_geom, stepNormals);
  }
}

void HdCyclesMesh::PopulatePrimvars(HdSceneDelegate *sceneDelegate)
{
  Scene *const scene = (Scene *)_geom->get_owner();

  const bool subdivision = _geom->get_subdivision_type() != Mesh::SUBDIVISION_NONE;
  AttributeSet &attributes = subdivision ? _geom->subd_attributes : _geom->attributes;

  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  const TfToken uvName = FindUVPrimvar(primvars);
  const size_t numPoints = ReadPrimvar(primvars, HdTokens->points).GetArraySize();
  /* The bake UV map of the bake target (or a point instancer prototype of it, by its USD
   * path), exported even when no shader reads it. */
  const BakeSettings bake = _session->GetBake();
  const bool isBakeTarget = !bake.object.empty() &&
                            (bake.object == GetId().GetString() ||
                             bake.object == UsdPrimPath(GetId().GetString()));
  const TfToken bakeUVName = isBakeTarget ? TfToken(bake.uvMap) : TfToken();

  const std::pair<HdInterpolation, AttributeElement> interpolations[] = {
      std::make_pair(HdInterpolationFaceVarying, ATTR_ELEMENT_CORNER),
      std::make_pair(HdInterpolationUniform, ATTR_ELEMENT_FACE),
      std::make_pair(HdInterpolationVertex, ATTR_ELEMENT_VERTEX),
      std::make_pair(HdInterpolationVarying, ATTR_ELEMENT_VERTEX),
      std::make_pair(HdInterpolationConstant, ATTR_ELEMENT_OBJECT),
  };

  for (const auto &interpolation : interpolations) {
    for (const TfToken &primvarName : PrimvarNamesAtInterpolation(primvars, interpolation.first)) {
      // Skip special primvars that are handled separately
      if (primvarName == HdTokens->points || primvarName == HdTokens->normals) {
        continue;
      }

      VtValue value = PrimvarAsFloats(ReadPrimvar(primvars, primvarName));
      if (value.IsEmpty()) {
        continue;
      }

      const AttributeStandard std = PrimvarStandard(primvars, primvarName, uvName);
      if (std == ATTR_STD_VERTEX_COLOR && interpolation.first == HdInterpolationConstant) {
        SetInstanceColor(value);
      }
      else if (primvarName == HdTokens->displayOpacity &&
               interpolation.first == HdInterpolationConstant)
      {
        SetInstanceAlpha(value);
      }

      // Skip attributes that are not needed
      std::vector<ustring> names = RequestedPrimvarNames(
          _geom, scene, primvars, primvarName, std);
      const bool bakeUV = !bakeUVName.IsEmpty() && primvarName == bakeUVName;
      if (bakeUV &&
          std::find(names.begin(), names.end(), ustring(primvarName.GetString())) == names.end())
      {
        names.emplace_back(primvarName.GetString());
      }
      if (names.empty()) {
        continue;
      }

      /* The bake UV map is read like the UV map: float2 per face corner (bake.cpp). */
      const bool isUV = std == ATTR_STD_UV || bakeUV;
      const HdInterpolation primvarInterpolation = isUV ? HdInterpolationFaceVarying :
                                                          interpolation.first;
      const AttributeElement elem = isUV ? ATTR_ELEMENT_CORNER : interpolation.second;

      /* The values as the attribute stores them, empty when they do not fit. */
      const auto convert = [&](VtValue value) -> VtValue {
        if (isUV) {
          const VtVec2fArray uv = ComputeFaceVaryingUV(
              PrimvarAsFloat2(value), interpolation.first, _topology);
          if (uv.empty()) {
            return {};
          }
          value = uv;
        }
        if (subdivision) {
          return value;
        }
        // Adjust attributes for polygons that were triangulated
        const HdType valueType = HdGetValueTupleType(value).type;
        if (primvarInterpolation == HdInterpolationUniform) {
          /* Read per face, a short array would be read out of bounds. */
          if (value.GetArraySize() != size_t(_topology.GetNumFaces())) {
            TF_WARN("Primvar %s has %zu values, expected %d",
                    primvarName.GetText(),
                    value.GetArraySize(),
                    _topology.GetNumFaces());
            return {};
          }
          return ComputeTriangulatedUniformPrimvar(value, valueType, _primitiveParams);
        }
        if (primvarInterpolation == HdInterpolationFaceVarying) {
          return ComputeTriangulatedFaceVaryingPrimvar(
              value,
              valueType,
              {_util,
               _primitiveParams,
               _concavePolygons,
               _topology.GetOrientation() == HdTokens->leftHanded});
        }
        return value;
      };
      std::vector<VtValue> steps = ReadPrimvarSteps(primvars, primvarName);
      for (VtValue &step : steps) {
        step = convert(step);
      }
      value = steps.empty() ? convert(value) : steps[steps.size() / 2];
      if (value.IsEmpty()) {
        continue;
      }

      /* A value for every point: the mesh only has the points up to the last one its faces use
       * (Houdini keeps unused points after a Blast), the values of the others are left out. */
      const bool unusedPoints = elem == ATTR_ELEMENT_VERTEX && value.GetArraySize() == numPoints;

      const ustring ownName(primvarName.GetString());
      for (const ustring &name : names) {
        /* Recreate, in case the type, role or interpolation changed. */
        if (Attribute *previous = attributes.find(name)) {
          if (previous->std == ATTR_STD_NONE || previous->std == ATTR_STD_UV ||
              previous->std == ATTR_STD_VERTEX_COLOR)
          {
            attributes.remove(name);
          }
        }
        SetPrimvarAttribute(attributes,
                            name,
                            value,
                            elem,
                            name == ownName ? std : ATTR_STD_NONE,
                            unusedPoints,
                            steps);
        if (subdivision && elem == ATTR_ELEMENT_CORNER &&
            _topology.GetOrientation() == HdTokens->leftHanded)
        {
          /* The face corners were reversed in PopulateTopology. */
          if (Attribute *const attr = attributes.find(name)) {
            for (int step = 0; step < attr->num_motion_steps(); ++step) {
              ReverseFaceCorners(_topology.GetFaceVertexCounts(),
                                 static_cast<char *>(attr->data_for_write<void>(step)),
                                 attr->data_sizeof(),
                                 _geom->get_subd_face_corners().size());
            }
          }
        }
        /* Copies of the UV map under other names subdivide smoothly like the UV map. */
        Attribute *attr = (std == ATTR_STD_UV) ? attributes.find(name) : nullptr;
        if (attr) {
          attr->flags |= ATTR_SUBDIVIDE_SMOOTH_FVAR;
        }
      }
    }
  }

  RemoveStalePrimvarAttributes(attributes);
}

bool HdCyclesMesh::IsAdaptiveSubdivision(HdSceneDelegate *sceneDelegate) const
{
  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  return VtValue::Cast<bool>(GetObjectSetting(HdPrimvarsSchema::GetFromParent(prim.dataSource),
                                              "use_adaptive_subdivision"))
      .GetWithDefault(false);
}

void HdCyclesMesh::PopulateSubsets(HdSceneDelegate *sceneDelegate, const HdDirtyBits dirtyBits)
{
  if (!HdChangeTracker::IsTopologyDirty(dirtyBits, GetId())) {
    return;
  }

  /* Geom subsets are published as child prims of the mesh in the scene index. */
  _geomSubsets.clear();
  _subsetShaders.clear();
  if (HdSceneIndexBaseRefPtr si = sceneDelegate->GetRenderIndex().GetTerminalSceneIndex()) {
    for (const SdfPath &childPath : si->GetChildPrimPaths(GetId())) {
      const HdSceneIndexPrim childPrim = si->GetPrim(childPath);
      if (childPrim.primType != HdPrimTypeTokens->geomSubset) {
        continue;
      }
      const HdGeomSubsetSchema subsetSchema = HdGeomSubsetSchema::GetFromParent(
          childPrim.dataSource);
      /* Only face subsets supported here, not point or curve subsets. */
      if (auto typeDs = subsetSchema.GetType()) {
        if (typeDs->GetTypedValue(0.0f) != HdGeomSubsetSchemaTokens->typeFaceSet) {
          continue;
        }
      }
      HdGeomSubset subset;
      subset.type = HdGeomSubset::TypeFaceSet;
      subset.id = childPath;
      if (auto ds = subsetSchema.GetIndices()) {
        subset.indices = ds->GetTypedValue(0.0f);
      }
      subset.materialId = GetMaterialBindingPath(childPrim.dataSource);
      _geomSubsets.push_back(subset);
    }
  }
  if (_geomSubsets.empty()) {
    return;
  }

  array<Node *> usedShaders = _geom->get_used_shaders();
  // Remove any previous materials except for the material assigned to the prim
  usedShaders.resize(1);

  std::unordered_map<SdfPath, int, SdfPath::Hash> materials;

  for (const HdGeomSubset &geomSubset : _geomSubsets) {
    int shader = 0;
    const auto it = materials.find(geomSubset.materialId);
    if (it != materials.end()) {
      shader = it->second;
    }
    else {
      const HdCyclesMaterial *const material = FindMaterial(sceneDelegate->GetRenderIndex(),
                                                            geomSubset.materialId);

      if (material && material->GetCyclesShader()) {
        material->GetCyclesShader()->tag_used((Scene *)_geom->get_owner());
        shader = static_cast<int>(usedShaders.size());
        usedShaders.push_back_slow(material->GetCyclesShader());

        materials.emplace(geomSubset.materialId, shader);
      }
      else if (!material && !geomSubset.materialId.IsEmpty()) {
        _session->materialUsers.Set(
            GetId(), TfToken(), geomSubset.materialId, HdCyclesMaterialUsers::MATERIAL_MISSING);
      }
    }
    _subsetShaders.push_back(shader);
  }

  _geom->set_used_shaders(usedShaders);
}

std::vector<ConcavePolygon> HdCyclesMesh::FindConcavePolygons(const VtValue &points) const
{
  if (!points.IsHolding<VtVec3fArray>() ||
      points.GetArraySize() < size_t(_topology.GetNumPoints()))
  {
    return {}; /* PopulatePoints collapses the mesh. */
  }
  static_assert(sizeof(GfVec3f) == sizeof(packed_float3));
  const PolygonMesh polygons = {
      reinterpret_cast<const packed_float3 *>(points.UncheckedGet<VtVec3fArray>().cdata()),
      _topology.GetNumPoints(),
      _topology.GetFaceVertexCounts().cdata(),
      _topology.GetFaceVertexCounts().size(),
      _topology.GetFaceVertexIndices().cdata(),
      false};
  std::vector<ConcavePolygon> result;
  /* Isolated: while waiting, this thread must not run another prim's sync, which would wait for
   * the scene lock this one holds. */
  isolate_task([&] { result = find_concave_polygons(polygons); });
  return result;
}

void HdCyclesMesh::PopulateTopology(HdSceneDelegate *sceneDelegate, const VtValue &points)
{
  // Clear geometry before populating it again with updated topology
  _geom->clear(true);
  _vertexCornersStart.clear();
  _vertexCorners.clear();
  _concavePolygons.clear();

  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdLegacyDisplayStyleSchema displayStyleSchema = HdLegacyDisplayStyleSchema::GetFromParent(
      prim.dataSource);

  int refineLevel = 0;
  if (auto ds = displayStyleSchema.GetRefineLevel()) {
    refineLevel = ds->GetTypedValue(0.0f);
  }
  /* Blender's Simplify Max Subdivision: like Blender's limit of subdivision surface levels, it
   * lowers the refine level only, not the adaptive Max Subdivisions. */
  const HdCyclesSession::DicingSettings &dicing = _session->GetDicing();
  const int simplifyLevel = _session->IsViewport() ? dicing.previewSimplifyLevel :
                                                     dicing.simplifyLevel;
  _simplified = dicing.simplify && refineLevel > simplifyLevel;
  if (_simplified) {
    refineLevel = simplifyLevel;
  }
  bool flatShadingEnabled = false;
  if (auto ds = displayStyleSchema.GetFlatShadingEnabled()) {
    flatShadingEnabled = ds->GetTypedValue(0.0f);
  }
  _flatShading = flatShadingEnabled;

  const HdMeshSchema meshSchema = HdMeshSchema::GetFromParent(prim.dataSource);
  const HdMeshTopologySchema topoSchema = meshSchema.GetTopology();

  TfToken scheme = PxOsdOpenSubdivTokens->none;
  if (auto ds = meshSchema.GetSubdivisionScheme()) {
    scheme = ds->GetTypedValue(0.0f);
  }
  TfToken orientation = HdTokens->rightHanded;
  if (auto ds = topoSchema.GetOrientation()) {
    orientation = ds->GetTypedValue(0.0f);
  }
  VtIntArray faceVertexCounts;
  if (auto ds = topoSchema.GetFaceVertexCounts()) {
    faceVertexCounts = ds->GetTypedValue(0.0f);
  }
  VtIntArray faceVertexIndices;
  if (auto ds = topoSchema.GetFaceVertexIndices()) {
    faceVertexIndices = ds->GetTypedValue(0.0f);
  }
  VtIntArray holeIndices;
  if (auto ds = topoSchema.GetHoleIndices()) {
    holeIndices = ds->GetTypedValue(0.0f);
  }
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  /* Hydra's triangulation checks the indices against their count only, and the mesh allocates
   * as many vertices as the largest index asks for. An empty mesh instead. */
  _invalidTopology = !ValidPolygons(
      faceVertexCounts, faceVertexIndices, int(points.GetArraySize()));
  if (_invalidTopology) {
    TF_WARN("Invalid topology for %s", GetId().GetText());
    faceVertexCounts = VtIntArray();
    faceVertexIndices = VtIntArray();
  }

  /* Blender's Adaptive Subdivision: Cycles dices the mesh to the dicing rate in pixels, up to
   * the Max Subdivisions render setting, also without a refine level. Without it, the mesh is
   * subdivided up to its refine level. */
  const bool adaptive = IsAdaptiveSubdivision(sceneDelegate);
  _adaptiveSubdivision = adaptive;
  /* Without the Cycles setting, Karma's Dicing Quality: quality 2 dices twice as finely, so half
   * the dicing rate (approximate, Karma's micropolygon size is not specified in pixels). */
  VtValue dicingRate = GetObjectSetting(primvars, "dicing_rate");
  if (dicingRate.IsEmpty()) {
    const float quality = VtValue::Cast<float>(
                              ReadPrimvar(primvars, TfToken("karma:object:dicingquality")))
                              .GetWithDefault(0.0f);
    if (quality > 0.0f) {
      dicingRate = VtValue(1.0f / quality);
    }
  }
  const float dicingScale = std::max(
      0.0f, VtValue::Cast<float>(dicingRate).GetWithDefault(1.0f));
  if (adaptive) {
    refineLevel = std::max(refineLevel, 1);
    /* Houdini's SOP Import authors polygon meshes as "none": dice them flat (Blender's Simple
     * subdivision), so displacement has vertices to move, like Karma dicing polygons. */
    if (scheme == PxOsdOpenSubdivTokens->none) {
      scheme = PxOsdOpenSubdivTokens->bilinear;
    }
  }

  /* Use refinement only for supported subdivision meshes, so triangle indices
   * and face-varying primvars agree about which holes to omit. */
  const bool useSubdivision = refineLevel > 0 && (scheme == PxOsdOpenSubdivTokens->bilinear ||
                                                  scheme == PxOsdOpenSubdivTokens->catmullClark);
  _topology = HdMeshTopology(scheme,
                             orientation,
                             faceVertexCounts,
                             faceVertexIndices,
                             holeIndices,
                             useSubdivision ? refineLevel : 0);

  _topology.SetGeomSubsets(_geomSubsets);

  const TfToken subdivScheme = _topology.GetScheme();
  if (subdivScheme == PxOsdOpenSubdivTokens->bilinear && _topology.GetRefineLevel() > 0) {
    _geom->set_subdivision_type(Mesh::SUBDIVISION_LINEAR);
  }
  else if (subdivScheme == PxOsdOpenSubdivTokens->catmullClark && _topology.GetRefineLevel() > 0) {
    _geom->set_subdivision_type(Mesh::SUBDIVISION_CATMULL_CLARK);
  }
  else {
    _geom->set_subdivision_type(Mesh::SUBDIVISION_NONE);
  }

  const bool smooth = !flatShadingEnabled;
  const bool subdivision = _geom->get_subdivision_type() != Mesh::SUBDIVISION_NONE;

  // Initialize lookup table from polygon face to material shader index
  VtIntArray faceShaders(_topology.GetNumFaces(), 0);

  for (size_t i = 0; i < _geomSubsets.size(); ++i) {
    size_t outOfRange = 0;
    for (const int face : _geomSubsets[i].indices) {
      if (face < 0 || face >= int(faceShaders.size())) {
        outOfRange++;
        continue;
      }
      faceShaders[face] = _subsetShaders[i];
    }
    if (outOfRange) {
      TF_WARN("%zu faces of %s out of range", outOfRange, _geomSubsets[i].id.GetText());
    }
  }

  const VtIntArray vertIndx = _topology.GetFaceVertexIndices();
  const VtIntArray vertCounts = _topology.GetFaceVertexCounts();

  if (!subdivision) {
    VtVec3iArray triangles;
    _util.ComputeTriangleIndices(&triangles, &_primitiveParams);

    _geom->resize_mesh(_topology.GetNumPoints(), triangles.size());

    int *geom_indices = _geom->get_triangles().data();
    for (size_t i = 0; i < _primitiveParams.size(); ++i) {
      const GfVec3i triangle = triangles[i];
      geom_indices[i * 3 + 0] = triangle[0];
      geom_indices[i * 3 + 1] = triangle[1];
      geom_indices[i * 3 + 2] = triangle[2];
    }

    _concavePolygons = FindConcavePolygons(points);
    ForEachConcaveCorner(_concavePolygons,
                         _primitiveParams,
                         orientation == HdTokens->leftHanded,
                         [&](const size_t triangleCorner, const size_t faceCorner) {
                           geom_indices[triangleCorner] = vertIndx.cdata()[faceCorner];
                         });

    int *shader = _geom->get_shader().data();
    for (size_t i = 0; i < _primitiveParams.size(); ++i) {
      const int faceIndex = HdMeshUtil::DecodeFaceIndexFromCoarseFaceParam(_primitiveParams[i]);
      shader[i] = faceShaders[faceIndex];
    }

    std::ranges::fill(_geom->get_smooth(), smooth);

    _geom->tag_triangles_modified();
    _geom->tag_shader_modified();
    _geom->tag_smooth_modified();
  }
  else {
    /* The subdivision tags are in the mesh schema (mesh.subdivisionTags). */
    const HdSubdivisionTagsSchema subdivSchema = meshSchema.GetSubdivisionTags();
    PxOsdSubdivTags subdivTags;
    if (auto ds = subdivSchema.GetInterpolateBoundary()) {
      subdivTags.SetVertexInterpolationRule(ds->GetTypedValue(0.0f));
    }
    if (auto ds = subdivSchema.GetFaceVaryingLinearInterpolation()) {
      subdivTags.SetFaceVaryingInterpolationRule(ds->GetTypedValue(0.0f));
    }
    if (auto ds = subdivSchema.GetTriangleSubdivisionRule()) {
      subdivTags.SetTriangleSubdivision(ds->GetTypedValue(0.0f));
    }
    if (auto ds = subdivSchema.GetCornerIndices()) {
      subdivTags.SetCornerIndices(ds->GetTypedValue(0.0f));
    }
    if (auto ds = subdivSchema.GetCornerSharpnesses()) {
      subdivTags.SetCornerWeights(ds->GetTypedValue(0.0f));
    }
    if (auto ds = subdivSchema.GetCreaseIndices()) {
      subdivTags.SetCreaseIndices(ds->GetTypedValue(0.0f));
    }
    if (auto ds = subdivSchema.GetCreaseLengths()) {
      subdivTags.SetCreaseLengths(ds->GetTypedValue(0.0f));
    }
    if (auto ds = subdivSchema.GetCreaseSharpnesses()) {
      subdivTags.SetCreaseWeights(ds->GetTypedValue(0.0f));
    }
    _topology.SetSubdivTags(subdivTags);

    size_t numCorners = 0;
    for (const int vertCount : vertCounts) {
      numCorners += vertCount;
    }

    _geom->resize_subd_faces(_topology.GetNumFaces(), numCorners);
    _geom->resize_mesh(_topology.GetNumPoints(), 0);
    Attribute *subd_attr_P = _geom->subd_attributes.add(ATTR_STD_POSITION);
    subd_attr_P->resize(_topology.GetNumPoints());

    int *subd_face_corners = _geom->get_subd_face_corners().data();
    std::copy_n(vertIndx.data(), vertIndx.size(), subd_face_corners);
    _geom->subd_corners_reversed = orientation == HdTokens->leftHanded;
    if (orientation == HdTokens->leftHanded) {
      /* Triangulation takes the orientation into account, subdivision faces are passed as
       * authored: without this every face of a left-handed mesh is inside out. */
      ReverseFaceCorners(vertCounts,
                         reinterpret_cast<char *>(subd_face_corners),
                         sizeof(int),
                         vertIndx.size());
    }

    int *subd_start_corner = _geom->get_subd_start_corner().data();
    int *subd_num_corners = _geom->get_subd_num_corners().data();
    int *subd_ptex_offset = _geom->get_subd_ptex_offset().data();

    /* Holes stay in the face list (indices of face-varying and per-face data unchanged) and are
     * left out of the dicing, the limit surface around them stays that of the full cage like
     * Karma and Storm (OpenSubdiv hole tags). */
    _geom->subd_face_holes.clear();
    for (const int hole : _topology.GetHoleIndices()) {
      if (hole >= 0 && hole < _topology.GetNumFaces()) {
        _geom->subd_face_holes.resize(_topology.GetNumFaces(), false);
        _geom->subd_face_holes[hole] = true;
      }
    }

    int ptex_offset = 0;
    size_t faceIndex = 0;
    size_t indexOffset = 0;
    for (const int vertCount : vertCounts) {
      subd_start_corner[faceIndex] = indexOffset;
      subd_num_corners[faceIndex] = vertCount;
      subd_ptex_offset[faceIndex] = ptex_offset;
      const int num_ptex = (vertCount == 4) ? 1 : vertCount;
      ptex_offset += num_ptex;

      faceIndex++;
      indexOffset += vertCount;
    }

    std::copy_n(faceShaders.data(), faceShaders.size(), _geom->get_subd_shader().data());
    std::ranges::fill(_geom->get_subd_smooth(), smooth);

    _geom->tag_subd_face_corners_modified();
    _geom->tag_subd_start_corner_modified();
    _geom->tag_subd_num_corners_modified();
    _geom->tag_subd_shader_modified();
    _geom->tag_subd_smooth_modified();
    _geom->tag_subd_ptex_offset_modified();

    const VtIntArray creaseLengths = subdivTags.GetCreaseLengths();
    if (!creaseLengths.empty() && !ValidCreases(subdivTags, _topology.GetNumPoints())) {
      TF_WARN("Invalid creases for %s", GetId().GetText());
    }
    else if (!creaseLengths.empty()) {
      size_t numCreases = 0;
      for (const int creaseLength : creaseLengths) {
        numCreases += creaseLength - 1;
      }

      _geom->reserve_subd_creases(numCreases);

      const VtIntArray creaseIndices = subdivTags.GetCreaseIndices();
      const VtFloatArray creaseWeights = subdivTags.GetCreaseWeights();

      indexOffset = 0;
      size_t creaseLengthOffset = 0;
      size_t createWeightOffset = 0;
      for (const int creaseLength : creaseLengths) {
        for (int j = 0; j < creaseLength - 1; ++j, ++createWeightOffset) {
          const int v0 = creaseIndices[indexOffset + j];
          const int v1 = creaseIndices[indexOffset + j + 1];

          const float weight = creaseWeights.size() == creaseLengths.size() ?
                                   creaseWeights[creaseLengthOffset] :
                                   creaseWeights[createWeightOffset];

          /* USD sharpness is OpenSubdiv's (10 = infinitely sharp), Cycles' crease is that / 10. */
          _geom->add_edge_crease(v0, v1, weight / 10.0f);
        }

        indexOffset += creaseLength;
        creaseLengthOffset++;
      }
    }

    /* Corners also without edge creases. */
    const VtIntArray cornerIndices = subdivTags.GetCornerIndices();
    const VtFloatArray cornerWeights = subdivTags.GetCornerWeights();
    for (size_t i = 0; i < std::min(cornerIndices.size(), cornerWeights.size()); ++i) {
      _geom->add_vertex_crease(cornerIndices[i], cornerWeights[i] / 10.0f);
    }

    /* Boundary and face-varying rules, with the USD fallbacks when not authored. */
    const TfToken boundary = subdivTags.GetVertexInterpolationRule();
    _geom->set_subdivision_boundary_interpolation(
        boundary == PxOsdOpenSubdivTokens->none     ? Mesh::SUBDIVISION_BOUNDARY_NONE :
        boundary == PxOsdOpenSubdivTokens->edgeOnly ? Mesh::SUBDIVISION_BOUNDARY_EDGE_ONLY :
                                                      Mesh::SUBDIVISION_BOUNDARY_EDGE_AND_CORNER);
    const TfToken fvar = subdivTags.GetFaceVaryingInterpolationRule();
    _geom->set_subdivision_fvar_interpolation(
        fvar == PxOsdOpenSubdivTokens->none         ? Mesh::SUBDIVISION_FVAR_LINEAR_NONE :
        fvar == PxOsdOpenSubdivTokens->cornersOnly  ? Mesh::SUBDIVISION_FVAR_LINEAR_CORNERS_ONLY :
        fvar == PxOsdOpenSubdivTokens->cornersPlus2 ? Mesh::SUBDIVISION_FVAR_LINEAR_CORNERS_PLUS2 :
        fvar == PxOsdOpenSubdivTokens->boundaries   ? Mesh::SUBDIVISION_FVAR_LINEAR_BOUNDARIES :
        fvar == PxOsdOpenSubdivTokens->all          ? Mesh::SUBDIVISION_FVAR_LINEAR_ALL :
                                                      Mesh::SUBDIVISION_FVAR_LINEAR_CORNERS_PLUS1);

    _geom->set_subd_max_triangles(dicing.maxTriangles);
    /* Diced in pixels of the dicing camera (the render camera, HdCyclesRenderPass), or to edges of
     * a length in the space of the mesh like Blender's Adaptive Space: no camera or transform
     * changes the triangles then. The viewport is as much coarser as with pixels. Without adaptive
     * subdivision, Uniform Subdivision dices every face exactly to the refine level, so the
     * triangles do not change with the camera either. */
    const bool objectSpace = adaptive &&
                             VtValue::Cast<TfToken>(GetObjectSetting(primvars, "adaptive_space"))
                                     .GetWithDefault(TfToken()) == "object";
    const bool uniform = !adaptive &&
                         VtValue::Cast<bool>(GetObjectSetting(primvars, "subdivision_uniform"))
                             .GetWithDefault(false);
    _geom->set_subd_adaptive_space(objectSpace ? Mesh::SUBDIVISION_ADAPTIVE_SPACE_OBJECT :
                                   uniform     ? Mesh::SUBDIVISION_ADAPTIVE_SPACE_UNIFORM :
                                                 Mesh::SUBDIVISION_ADAPTIVE_SPACE_PIXEL);
    if (objectSpace) {
      const float edgeLength = VtValue::Cast<float>(
                                   GetObjectSetting(primvars, "adaptive_object_edge_length"))
                                   .GetWithDefault(0.01f);
      _geom->set_subd_dicing_rate(
          std::max(1e-4f, edgeLength) *
          (_session->IsViewport() ? dicing.previewRate / dicing.rate : 1.0f));
      _geom->set_subd_max_level(dicing.maxLevel);
      _geom->set_subd_z_importance(1.0f);
    }
    else if (adaptive) {
      // Like Blender, at least 0.1 pixels
      _geom->set_subd_dicing_rate(std::max(
          0.1f, (_session->IsViewport() ? dicing.previewRate : dicing.rate) * dicingScale));
      _geom->set_subd_max_level(dicing.maxLevel);
      /* Karma's Dicing Z-Importance: lower values dice edge-on surfaces more coarsely. */
      _geom->set_subd_z_importance(std::max(
          0.0f,
          VtValue::Cast<float>(ReadPrimvar(primvars, TfToken("karma:object:dicingzimportance")))
              .GetWithDefault(1.0f)));
    }
    else {
      /* Refine level caps one-pixel dicing. Mesh::clear keeps the previous adaptive
       * Z-importance, so restore full edge lengths when adaptive subdivision is disabled. */
      _geom->set_subd_dicing_rate(1.0f);
      _geom->set_subd_max_level(_topology.GetRefineLevel());
      _geom->set_subd_z_importance(1.0f);
    }
  }
}

void HdCyclesMesh::Finalize(PXR_NS::HdRenderParam *renderParam)
{
  _topology = HdMeshTopology();
  _primitiveParams.clear();
  _concavePolygons.clear();

  HdCyclesGeometry<PXR_NS::HdMesh, Mesh>::Finalize(renderParam);
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
