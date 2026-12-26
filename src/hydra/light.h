/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/light_filter.h"
#include "util/transform.h"
#include "util/types.h"

#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/vt/types.h>
#include <pxr/imaging/hd/changeTracker.h>
#include <pxr/imaging/hd/dataSource.h>
#include <pxr/imaging/hd/light.h>
#include <pxr/usd/sdf/path.h>

#include <string>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* The objects of a light that is instanced by a point instancer or a native instance. Hydra has
 * no instancing for sprims: UsdImaging gives the prototype's light sprim its instancer in the
 * instancedBy schema. The light's own object is the first instance, the objects of the others
 * share its light (or mesh) and copy its settings. */
class HdCyclesLightInstances {
 public:
  /* Reads the light transform and, for an instanced light, syncs its instancer and the instance
   * transforms. An instancer change makes the light DirtyTransform. */
  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            const PXR_NS::SdfPath &id,
            const PXR_NS::HdContainerDataSourceHandle &primDs,
            PXR_NS::HdDirtyBits *dirtyBits);
  /* World transform of the light's own object. */
  CCL_NS::Transform GetTransform() const;
  /* An instanced light without instances, to hide. */
  bool IsEmpty() const;
  /* Objects of the other instances, copies of the light's own `object`; `normalize` for a light
   * whose strength is normalized by its size, `twoSided` for one more object per instance that
   * emits from the back. Scene locked. */
  void Update(CCL_NS::Scene *scene,
              HdCyclesSession *session,
              const CCL_NS::Object *object,
              bool normalize = false,
              bool twoSided = false);
  void Finalize(HdCyclesSession *session, const PXR_NS::SdfPath &id);

 private:
  PXR_NS::GfMatrix4d _xform = PXR_NS::GfMatrix4d(1.0);
  PXR_NS::SdfPath _instancerId;
  PXR_NS::VtMatrix4dArray _transforms;
  std::vector<CCL_NS::Object *> _objects;
  /* Light of its own of an object, null when it shares the light of the first. */
  std::vector<CCL_NS::Light *> _lights;
  PXR_NS::HdChangeTracker *_tracker = nullptr;
};

class HdCyclesLight final : public PXR_NS::HdLight {
 public:
  HdCyclesLight(const PXR_NS::SdfPath &sprimId, const PXR_NS::TfToken &lightType);
  ~HdCyclesLight() override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            PXR_NS::HdRenderParam *renderParam,
            PXR_NS::HdDirtyBits *dirtyBits) override;

  void Finalize(PXR_NS::HdRenderParam *renderParam) override;

  /* The scene's sun changed: the sky of a Karma atmosphere follows it (HdCyclesSession::SetSun).
   * Scene locked. */
  void SetSun(PXR_NS::HdRenderParam *renderParam);

 private:
  void Initialize(PXR_NS::HdRenderParam *renderParam);

  /* Karma's Physical Sky on a dome light (HdCyclesGeometryLightSceneIndex): its sky dome or its
   * atmosphere, read from the light container with the Karma defaults, warning once about what
   * Cycles' sky texture cannot do. */
  struct Sky {
    bool dome = false;
    bool atmosphere = false;
    // Atmosphere with enableatmosphere 0: lights nothing
    bool off = false;
    float altitude = 45.0f;  // degrees above the horizon
    float azimuth = 0.0f;    // degrees from -Z towards +X
    float turbidity = 3.0f;
    float horizonBlur = 0.5f;  // degrees below the horizon
    CCL_NS::float3 groundAlbedo = CCL_NS::make_float3(0.5f, 0.5f, 0.5f);
    CCL_NS::float3 groundColor = CCL_NS::zero_float3();
    // Densities of the multiple scattering model, 1 being Earth's
    float air = 1.0f;
    float aerosol = 1.0f;
    float ozone = 1.0f;
    // The dome's poleAxis and the stage's upAxis (HdLightTokens->domeOffset), as texture domes
    CCL_NS::Transform offset = CCL_NS::transform_identity();
  };
  void ReadSky(const PXR_NS::HdContainerDataSourceHandle &lightDs,
               PXR_NS::HdRenderParam *renderParam);
  CCL_NS::ShaderOutput *SkyColor(CCL_NS::ShaderGraph *graph, const HdCyclesSession *session) const;

  void PopulateShaderGraph(const PXR_NS::HdContainerDataSourceHandle &lightContainer,
                           PXR_NS::HdRenderParam *renderParam);

  CCL_NS::Object *_object = nullptr;
  HdCyclesLightInstances _instances;
  CCL_NS::Light *_light = nullptr;
  // The light's own shader: a dome light uses its world material's shader instead when it has one
  // (HdCyclesSession::SetWorldMaterial)
  CCL_NS::Shader *_shader = nullptr;
  PXR_NS::TfToken _lightType;
  // Color times intensity of a dome light, baked into its world shader
  CCL_NS::float3 _domeStrength = CCL_NS::one_float3();
  // Quick adjustments of a dome light's world (Cycles tab): factor (its exposure times the weight
  // of the viewport light mix), factor, radians around +Y
  float _worldStrength = 1.0f;
  float _worldSaturation = 1.0f;
  float _worldRotation = 0.0f;
  // Rect and disk lights: emits from its back too
  bool _twoSided = false;
  // Color space of the texture:file image (its colorSpace metadata), empty for automatic
  std::string _textureColorSpace;
  HdCyclesLightFilters _filters;
  Sky _sky;
  /* Dirty bits of syncs skipped while the scene was locked (HdCyclesSession::CanDeferSync), and
   * the time_dt() of the first of them, 0 when none is. */
  PXR_NS::HdDirtyBits _deferredBits = 0;
  double _deferredSince = 0.0;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
