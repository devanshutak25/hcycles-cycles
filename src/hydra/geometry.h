/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/instancer.h"
#include "hydra/mesh_light.h"
#include "hydra/object_settings.h"
#include "scene/attribute.h"

#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/rprim.h>
#include <pxr/imaging/hd/tokens.h>

#include <functional>
#include <utility>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Hydra syncs only the prims of the render tags a render pass draws: the render pass hides the
 * Cycles objects of the others (a mesh that became a guide, the viewer's purpose toggles). */
class HdCyclesRenderTagVisibility {
 public:
  virtual ~HdCyclesRenderTagVisibility() = default;
  /* With the scene locked. */
  virtual void SetRenderTagVisible(CCL_NS::Scene *scene, bool visible) = 0;
};

template<typename Base, typename CyclesBase>
class HdCyclesGeometry : public Base, public HdCyclesRenderTagVisibility {
 public:
  HdCyclesGeometry(const PXR_NS::SdfPath &rprimId);

  void SetRenderTagVisible(CCL_NS::Scene *scene, bool visible) override;

  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            PXR_NS::HdRenderParam *renderParam,
            PXR_NS::HdDirtyBits *dirtyBits,
            const PXR_NS::TfToken &reprToken) override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

  void Finalize(PXR_NS::HdRenderParam *renderParam) override;

 protected:
  /* Shader of the geometry without a material. */
  virtual CCL_NS::Shader *GetDefaultShader(CCL_NS::Scene *scene) const;

  void _InitRepr(const PXR_NS::TfToken &reprToken, PXR_NS::HdDirtyBits *dirtyBits) override;

  PXR_NS::HdDirtyBits _PropagateDirtyBits(PXR_NS::HdDirtyBits bits) const override;

  virtual void Populate(PXR_NS::HdSceneDelegate *sceneDelegate,
                        PXR_NS::HdDirtyBits dirtyBits,
                        bool &rebuild) = 0;

  /* Adds the shaders of geometry subsets to the used shaders, before the instance primvars those
   * read are synced. */
  virtual void PopulateSubsets(PXR_NS::HdSceneDelegate * /*sceneDelegate*/,
                               PXR_NS::HdDirtyBits /*dirtyBits*/)
  {
  }

  /* Object color of every instance, from a constant displayColor value. */
  void SetInstanceColor(const PXR_NS::VtValue &value);
  /* Object alpha of every instance, from a constant displayOpacity value. */
  void SetInstanceAlpha(const PXR_NS::VtValue &value);

  /* Export a primvar as the attribute `name`, see ApplyPrimvars. With `steps` (ReadPrimvarSteps(),
   * converted like the value) also its motion steps, unless they do not fit the attribute. */
  void SetPrimvarAttribute(CCL_NS::AttributeSet &attributes,
                           const CCL_NS::ustring &name,
                           const PXR_NS::VtValue &value,
                           CCL_NS::AttributeElement elem,
                           CCL_NS::AttributeStandard std,
                           bool dropExtraValues = false,
                           const std::vector<PXR_NS::VtValue> &steps = {});
  /* The primvar at the motion steps in the order of time, as floats, when it blurs (the object's
   * Primvar Motion setting) and moves over the shutter, else empty. */
  std::vector<PXR_NS::VtValue> ReadPrimvarSteps(const PXR_NS::HdPrimvarsSchema &primvars,
                                                const PXR_NS::TfToken &name) const;
  /* After the last primvar: remove the attributes of the previous sync that this one did not
   * export again, because their primvar is gone, blocked or has a wrong number of values. */
  void RemoveStalePrimvarAttributes(CCL_NS::AttributeSet &attributes);

  /* The first numPoints of the points primvar, at the motion steps when they move over the
   * shutter. `points` is its value at the current frame. `remap`, if set, converts the points
   * of every step (e.g. curve control points to Cycles curve keys) before that. */
  void SetPositions(
      CCL_NS::Attribute *attr_P,
      const PXR_NS::HdPrimvarsSchema &primvars,
      const PXR_NS::VtVec3fArray &points,
      size_t numPoints,
      const std::function<PXR_NS::VtVec3fArray(const PXR_NS::VtVec3fArray &)> &remap = {},
      const PXR_NS::TfToken &pointsPrimvar = PXR_NS::HdTokens->points);

  /* Times of the motion steps of this object: none when its motion blur is off, its own number
   * of steps or of transform (`deform` false) or deformation samples when set. `ds` is the
   * animated value, for samples from the time samples of the stage. */
  std::vector<float> GetObjectMotionTimes(const PXR_NS::HdSampledDataSourceHandle &ds = nullptr,
                                          bool deform = false) const;

  /* Constant "cycles:object:<setting>" primvar, empty if not authored. */
  static PXR_NS::VtValue GetObjectSetting(const PXR_NS::HdPrimvarsSchema &primvars,
                                          const std::string &setting);

  /* The motion times of the last SetPositions(), also when the positions do not move. Empty: no
   * motion. Values that move with the points are sampled at these, so that they have the same
   * steps. */
  std::vector<float> _positionTimes;

  CyclesBase *_geom = nullptr;
  std::vector<CCL_NS::Object *> _instances;
  /* _instances is one instance array object of all instances of the point instancer (rm64 M2d,
   * HdCyclesSession::UseInstanceArray), not one object per instance. */
  bool _instanceArray = false;
  /* False while a bake keeps the instances of an invisible instancer. */
  bool _instancerVisible = true;
  // Whether the render tag of the prim is drawn
  bool _renderTagVisible = true;
  /* Whether rays can see the prim at all, whatever its object settings are. */
  bool IsDrawn() const
  {
    return Base::IsVisible() && _instancerVisible && _renderTagVisible;
  }
  HdCyclesSession *_session = nullptr;
  /* Attributes that the last sync and the running one exported from primvars. With their standard,
   * because a computed attribute can have the name of a former primvar. */
  std::vector<std::pair<CCL_NS::ustring, CCL_NS::AttributeStandard>> _primvarAttributes;
  std::vector<std::pair<CCL_NS::ustring, CCL_NS::AttributeStandard>> _newPrimvarAttributes;

 private:
  /* Dirty bits of syncs skipped while the scene was locked (HdCyclesSession::CanDeferSync), and
   * the time_dt() of the first of them, 0 when none is. */
  PXR_NS::HdDirtyBits _deferredBits = 0;
  double _deferredSince = 0.0;
  // Refits for new points since the last BVH rebuild (dynamic BVH only)
  int _refitStreak = 0;
  // Whether the points of the last sync were all finite (dynamic BVH of the viewport only)
  bool _finitePoints = true;

  void Initialize(PXR_NS::HdRenderParam *renderParam);

  void InitializeInstance(const int index);
  void SetPrimIdAttribute(CCL_NS::Object *instance) const;
  void SetInstancePrimvars(CCL_NS::Scene *scene,
                           const PXR_NS::HdContainerDataSourceHandle &primDs,
                           const std::vector<HdCyclesInstancer::Primvar> &primvars);

  // Object settings of the prim and its instances, from the last sync of their primvars
  HdCyclesObjectSettings _settings;
  // The instance primvars allow an instance array: no per-instance settings, the same light
  // link categories for all instances
  bool _instancePrimvarsAllowArray = false;
  // hash_string() of the prim path, the random number of its instances (InitializeInstance)
  unsigned int _nameHash = 0;

  // UsdLux LightAPI / MeshLightAPI on the prim (Houdini's Geometry Light LOP)
  HdCyclesGeometryLight _light;

  // Per-object motion blur settings: 0 steps or samples use the Motion Steps render setting
  struct MotionSettings {
    int steps = 0;
    int transformSamples = 0;
    int deformSamples = 0;
    // Instance Motion Samples of the instancer, for the transforms
    int instanceSamples = 0;
    bool fromStage = false;
    // Karma's Velocity Blur: -1 not authored, 0 none, 1 velocity, 2 acceleration
    int velocityBlur = -1;
    // USD motion:blurScale: scales the motion over the shutter, 0 is none
    float blurScale = 1.0f;
    // Primvars and true displacement at the motion steps
    bool primvars = false;
    bool displacement = false;
    bool operator!=(const MotionSettings &other) const
    {
      return steps != other.steps || transformSamples != other.transformSamples ||
             deformSamples != other.deformSamples || instanceSamples != other.instanceSamples ||
             fromStage != other.fromStage || velocityBlur != other.velocityBlur ||
             blurScale != other.blurScale || primvars != other.primvars ||
             displacement != other.displacement;
    }
  };
  bool _useMotionBlur = true;
  MotionSettings _motion;
  /* The last transform sync of the objects had no motion steps (none of their motion is a
   * shutter sample). */
  bool _noMotionSteps = true;

  PXR_NS::GfMatrix4d _geomTransform;
  // Transforms at the motion steps when moving over the shutter, else empty
  std::vector<PXR_NS::GfMatrix4d> _geomTransformMotion;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
