/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/volume.h"
#include "hydra/field.h"
#include "hydra/geometry.inl"
#include "hydra/util.h"
#include "scene/integrator.h"
#include "scene/volume.h"

#include <pxr/imaging/hd/sceneGlobalsSchema.h>
#include <pxr/imaging/hd/volumeFieldBindingSchema.h>

#include <unordered_map>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

/* A menu setting: Houdini authors tokens, other clients strings. Empty if not authored. */
std::string GetMenuSetting(const VtValue &value)
{
  return value.IsHolding<TfToken>() ? value.UncheckedGet<TfToken>().GetString() :
                                      VtValue::Cast<std::string>(value).GetWithDefault(
                                          std::string());
}

}  // namespace

HdCyclesVolume::HdCyclesVolume(const SdfPath &rprimId) : HdCyclesGeometry(rprimId) {}

HdCyclesVolume::~HdCyclesVolume() = default;

HdDirtyBits HdCyclesVolume::GetInitialDirtyBitsMask() const
{
  HdDirtyBits bits = HdCyclesGeometry::GetInitialDirtyBitsMask();
  bits |= HdChangeTracker::DirtyVolumeField;
  return bits;
}

void HdCyclesVolume::MergeVelocity(Scene *scene)
{
  const Attribute *const x = _geom->attributes.find(ATTR_STD_VOLUME_VELOCITY_X);
  const Attribute *const y = _geom->attributes.find(ATTR_STD_VOLUME_VELOCITY_Y);
  const Attribute *const z = _geom->attributes.find(ATTR_STD_VOLUME_VELOCITY_Z);
  if (!(x && y && z) || _geom->attributes.find(ATTR_STD_VOLUME_VELOCITY)) {
    return;
  }

  const std::array<ImageHandle, 3> components = {
      x->data_voxel(), y->data_voxel(), z->data_voxel()};
  if (!_mergedVelocity.empty() && components == _velocityComponents) {
    _geom->attributes.add(ATTR_STD_VOLUME_VELOCITY)->data_voxel_for_write() = _mergedVelocity;
    return;
  }

  /* An edit of one field, or another volume with the same fields, gives images that have freed
   * their grids already. */
  std::array<bool, 3> reloaded;
  for (size_t i = 0; i < components.size(); i++) {
    reloaded[i] = HdCyclesField::ReloadGrid(components[i]);
  }

  _geom->merge_grids(scene);

  for (size_t i = 0; i < components.size(); i++) {
    if (reloaded[i]) {
      HdCyclesField::FreeGrid(components[i]);
    }
  }

  const Attribute *const merged = _geom->attributes.find(ATTR_STD_VOLUME_VELOCITY);
  _mergedVelocity = merged ? merged->data_voxel() : ImageHandle();
  _velocityComponents = components;
}

void HdCyclesVolume::Populate(HdSceneDelegate *sceneDelegate, HdDirtyBits dirtyBits, bool &rebuild)
{
  Scene *const scene = (Scene *)_geom->get_owner();

  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, GetId());
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);

  /* Motion blur from a velocity field: the kernel moves the density by velocity times
   * velocity_scale over the shutter. Blender's volume Velocity Scale and Unit, with Blender's
   * defaults (1, Second): velocities per second are scaled by the shutter length in seconds, at
   * the frame rate velocities of points use (HdsiVelocityMotionResolvingSceneIndex); like
   * Blender, velocities per frame are not scaled by the shutter length. A deformation, so with
   * the deformation samples. */
  const std::vector<float> motionTimes = GetObjectMotionTimes(nullptr, true);
  float velocityScale = 0.0f;
  /* Not for a motion pass without motion blur: the kernel would move the density to the center of
   * the shutter. */
  const bool motionBlur = scene->integrator->get_motion_blur();
  if (motionBlur && motionTimes.size() > 1) {
    velocityScale = VtValue::Cast<float>(GetObjectSetting(primvars, "volume_velocity_scale"))
                        .GetWithDefault(1.0f);
    if (GetMenuSetting(GetObjectSetting(primvars, "volume_velocity_unit")) != "frame") {
      double fps = 24.0;
      if (HdDoubleDataSourceHandle fpsDs =
              HdSceneGlobalsSchema::GetFromSceneIndex(
                  sceneDelegate->GetRenderIndex().GetTerminalSceneIndex())
                  .GetTimeCodesPerSecond())
      {
        fps = fpsDs->GetTypedValue(0.0f);
      }
      if (!(fps > 0.0)) {
        fps = 24.0;
      }
      velocityScale *= float((motionTimes.back() - motionTimes.front()) / fps);
    }
  }
  /* Without motion blur or with a scale of 0, the velocity field is only loaded for shaders. */
  const bool motionChanged = (velocityScale != 0.0f) != (_geom->get_velocity_scale() != 0.0f);
  _geom->set_velocity_scale(velocityScale);
  /* Cycles only compiles the kernel with object motion for objects or geometry with motion. */
  _geom->set_use_motion_blur(velocityScale != 0.0f);

  /* Blender's volume Clipping (density below it is empty space) and Precision of the NanoVDB
   * grids of scalar fields (Full 32 bits, Half 16, Variable), with Blender's defaults. */
  const float clipping = std::max(
      0.0f,
      VtValue::Cast<float>(GetObjectSetting(primvars, "volume_clipping")).GetWithDefault(0.001f));
  const std::string precisionName = GetMenuSetting(
      GetObjectSetting(primvars, "volume_precision"));
  const int precision = precisionName == "full" ? 32 : precisionName == "variable" ? 0 : 16;
  /* Blender's Simplify Volume Resolution: viewport only (BKE_volume_simplify_level). */
  const HdCyclesSession::DicingSettings &simplify = _session->GetDicing();
  const float resolution = simplify.simplify && _session->IsViewport() ?
                               simplify.previewVolumeResolution :
                               1.0f;
  const bool gridsChanged = clipping != _clipping || precision != _precision ||
                            resolution != _resolution;
  _clipping = clipping;
  _precision = precision;
  _resolution = resolution;

  /* Another material can read other fields. */
  if ((dirtyBits & (HdChangeTracker::DirtyVolumeField | HdChangeTracker::DirtyMaterialId)) ||
      motionChanged || gridsChanged)
  {
    HdVolumeFieldBindingSchema bindings = HdVolumeFieldBindingSchema::GetFromParent(
        prim.dataSource);

    /* Only the fields the shaders read now: the volume mesh is built from all voxel attributes,
     * which the volume keeps when it is rebuilt. */
    for (auto it = _geom->attributes.attributes.begin(); it != _geom->attributes.attributes.end();)
    {
      if (it->element & ATTR_ELEMENT_VOXEL) {
        _geom->attributes.remove(it++);
      }
      else {
        ++it;
      }
    }

    if (gridsChanged) {
      /* The fields only drop images of other settings that no volume holds (GetImageHandle). */
      _velocityComponents = {};
      _mergedVelocity.clear();
    }

    /* Without velocity blur a motion pass would still ask for the velocity
     * (Scene::need_global_attribute): only what the shaders read then. */
    const auto needStandard = [&](const AttributeStandard std) {
      return velocityScale != 0.0f ? _geom->need_attribute(scene, std) :
                                     _geom->needed_attributes().find(std);
    };

    /* A field kept for the bounds when the shaders need none (density first). */
    bool anyLoaded = false;
    HdCyclesField *boundsField = nullptr;
    ustring boundsName;

    for (const TfToken &fieldName : bindings.GetVolumeFieldBindingNames()) {
      auto pathDs = bindings.GetVolumeFieldBinding(fieldName);
      if (!pathDs) {
        continue;
      }
      const SdfPath fieldId = pathDs->GetTypedValue(0.0f);

      HdCyclesField *openvdbAsset = FindField(sceneDelegate->GetRenderIndex(), fieldId);
      if (openvdbAsset) {
        /* Houdini's velocity is "vel" (a vector grid, or native volumes that SOP Import binds
         * as vel_x/_y/_z, which Cycles merges into one grid) or "v" (rasterized points). */
        static const std::unordered_map<std::string, std::string> aliases = {
            {"vel", "velocity"},
            {"v", "velocity"},
            {"vel_x", "velocity_x"},
            {"vel_y", "velocity_y"},
            {"vel_z", "velocity_z"},
        };
        const ustring authored(fieldName.GetString());
        const auto alias = aliases.find(authored.string());
        const ustring name(alias != aliases.end() ? alias->second : authored.string());

        const AttributeStandard std = Attribute::name_volume_standard(name);

        /* Shaders that read `velocity` need the three fields it is merged from. */
        const bool isComponent = std == ATTR_STD_VOLUME_VELOCITY_X ||
                                 std == ATTR_STD_VOLUME_VELOCITY_Y ||
                                 std == ATTR_STD_VOLUME_VELOCITY_Z;

        // Skip attributes that are not needed
        if ((std != ATTR_STD_NONE && needStandard(std)) || _geom->need_attribute(scene, name) ||
            (isComponent && needStandard(ATTR_STD_VOLUME_VELOCITY)))
        {
          Attribute *const attr = (std != ATTR_STD_NONE) ?
                                      _geom->attributes.add(std) :
                                      _geom->attributes.add(name, TypeFloat, ATTR_ELEMENT_VOXEL);
          attr->data_voxel_for_write() = openvdbAsset->GetImageHandle(
              scene, clipping, precision, resolution);
          anyLoaded = true;
        }
        /* Shaders can also read a velocity field by its own name. */
        if (name != authored && _geom->need_attribute(scene, authored)) {
          _geom->attributes.add(authored, TypeFloat, ATTR_ELEMENT_VOXEL)->data_voxel_for_write() =
              openvdbAsset->GetImageHandle(scene, clipping, precision, resolution);
          anyLoaded = true;
        }
        if (!boundsField || std == ATTR_STD_VOLUME_DENSITY) {
          boundsField = openvdbAsset;
          boundsName = name;
        }
      }
    }

    /* Cycles builds the volume mesh from the loaded fields: with none (an absorption or emission
     * shader reading no field) the volume rendered empty, Karma fills the field's extent. */
    if (!anyLoaded && boundsField) {
      const AttributeStandard std = Attribute::name_volume_standard(boundsName);
      Attribute *const attr = (std != ATTR_STD_NONE) ?
                                  _geom->attributes.add(std) :
                                  _geom->attributes.add(boundsName, TypeFloat, ATTR_ELEMENT_VOXEL);
      attr->data_voxel_for_write() = boundsField->GetImageHandle(
          scene, clipping, precision, resolution);
    }

    MergeVelocity(scene);

    rebuild = true;
    _geom->tag_modified();
  }

  /* Also when the instance primvars replaced the object attributes (HdCyclesGeometry::Sync). */
  if (dirtyBits & (HdChangeTracker::DirtyPrimvar | HdChangeTracker::DirtyInstancer |
                   HdChangeTracker::DirtyMaterialId))
  {
    /* Blender's volume Step Size, in object space: 0 is automatic (from the voxel size). */
    _geom->set_step_size(std::max(
        0.0f,
        VtValue::Cast<float>(GetObjectSetting(primvars, "volume_step_size")).GetWithDefault(0.0f)));
    /* Blender's volume Space: the step size in object space (default, the USD/Hydra convention
     * for density) or world space. */
    _geom->set_object_space(GetMenuSetting(GetObjectSetting(primvars, "volume_space")) != "world");

    /* Constant primvars are object attributes: Cycles clears the other attributes of a volume when
     * it builds the volume mesh. Fields of the same name win, like any geometry attribute. Set
     * after the instance primvars, so they win over those like any prototype primvar. */
    for (const TfToken &primvarName :
         PrimvarNamesAtInterpolation(primvars, HdInterpolationConstant))
    {
      const VtValue value = PrimvarAsFloats(ReadPrimvar(primvars, primvarName));
      if (PrimvarStandard(primvars, primvarName, TfToken()) == ATTR_STD_VERTEX_COLOR) {
        SetInstanceColor(value);
      }
      else if (primvarName == HdTokens->displayOpacity) {
        SetInstanceAlpha(value);
      }
      const std::vector<ustring> names = RequestedPrimvarNames(
          _geom, scene, primvars, primvarName, ATTR_STD_NONE);
      for (const ustring &name : names) {
        for (Object *instance : _instances) {
          SetObjectAttribute(instance, name, value);
        }
      }
    }
  }
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
