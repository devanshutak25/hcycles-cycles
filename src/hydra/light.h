/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "util/transform.h"
#include "util/types.h"

#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/vt/types.h>
#include <pxr/imaging/hd/changeTracker.h>
#include <pxr/imaging/hd/dataSource.h>
#include <pxr/imaging/hd/light.h>
#include <pxr/usd/sdf/path.h>

#include <map>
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
   * whose strength is normalized by its size. Scene locked. */
  void Update(CCL_NS::Scene *scene,
              HdCyclesSession *session,
              const CCL_NS::Object *object,
              bool normalize = false);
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

/* A Karma light filter of a light (kma_lfilter_gobo, _gel, _barndoor or _blocker,
 * "light:filters"). */
struct HdCyclesLightFilter {
  PXR_NS::SdfPath path;
  PXR_NS::TfToken id;
  /* Authored values over the schema defaults. */
  std::map<PXR_NS::TfToken, PXR_NS::VtValue> params;
  /* Connected inputs: upstream node and output. */
  std::map<PXR_NS::TfToken, std::pair<PXR_NS::TfToken, PXR_NS::TfToken>> links;
  /* Material network of the filter and its prim, for the connected inputs. */
  PXR_NS::HdContainerDataSourceHandle network, primDs;
  /* A blocker's space: the world transform of the prim its shape is in. */
  PXR_NS::GfMatrix4d space = PXR_NS::GfMatrix4d(1.0);
  /* Linked to objects (filterLink): the link category (HdsiLightLinkingSceneIndex, empty for
   * all objects), its bit of Object::filter_link_bits (LinkLightFilters, -1 for all objects) and
   * the filter's constant part as a factor of the light (ApplyLightFilterColor). */
  PXR_NS::TfToken linkCategory;
  int linkBit = -1;
  CCL_NS::float3 linkFactor = CCL_NS::one_float3();
};

/* The gobo, gel, barndoor, blocker and attenuation light filters of a light of type `lightType`,
 * warning once about the rest. */
std::vector<HdCyclesLightFilter> ReadLightFilters(PXR_NS::HdSceneDelegate *sceneDelegate,
                                                  const PXR_NS::HdContainerDataSourceHandle &lightDs,
                                                  const PXR_NS::SdfPath &id,
                                                  const PXR_NS::TfToken &lightType);
/* The bits of the light filters linked to objects (HdCyclesSession::SetFilterLinks). `sprimType`
 * is empty for a geometry light. */
void LinkLightFilters(HdCyclesSession *session,
                      const std::string &light,
                      const PXR_NS::TfToken &sprimType,
                      std::vector<HdCyclesLightFilter> &filters);
/* The light color (in USD units) through the constant parts of the light filters not linked to
 * objects; sets the linkFactor of the linked ones. */
CCL_NS::float3 ApplyLightFilterColor(CCL_NS::float3 light,
                                     std::vector<HdCyclesLightFilter> &filters);
/* The gobo, barndoor and blocker filters of a cylinder light (HdCyclesCylinderLight) as nodes
 * that multiply the color of its emission node: as for a light without a cone, along its -Z. */
void BuildCylinderLightFilterNodes(CCL_NS::ShaderGraph *graph,
                                   const std::vector<HdCyclesLightFilter> &filters,
                                   CCL_NS::ShaderNode *emission);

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
  // Color space of the texture:file image (its colorSpace metadata), empty for automatic
  std::string _textureColorSpace;
  std::vector<HdCyclesLightFilter> _filters;
  Sky _sky;
  /* Dirty bits of syncs skipped while the scene was locked (HdCyclesSession::CanDeferSync), and
   * the time_dt() of the first of them, 0 when none is. */
  PXR_NS::HdDirtyBits _deferredBits = 0;
  double _deferredSince = 0.0;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
