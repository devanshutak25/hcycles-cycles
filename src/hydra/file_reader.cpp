/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/file_reader.h"
#include "hydra/camera.h"
#include "hydra/render_delegate.h"
#include "hydra/resync_scene_index.h"
#include "hydra/session.h"
#include "hydra/si_observer.h"

#include "util/log.h"
#include "util/path.h"
#include "util/unique_ptr.h"

#include "scene/scene.h"

#include <pxr/base/plug/registry.h>
#include <pxr/imaging/hd/flatteningSceneIndex.h>
#include <pxr/imaging/hd/legacyTaskFactory.h>
#include <pxr/imaging/hd/legacyTaskSchema.h>
#include <pxr/imaging/hd/materialBindingsSchema.h>
#include <pxr/imaging/hd/mergingSceneIndex.h>
#include <pxr/imaging/hd/purposeSchema.h>
#include <pxr/imaging/hd/renderDelegate.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/retainedSceneIndex.h>
#include <pxr/imaging/hd/rprimCollection.h>
#include <pxr/imaging/hd/task.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hdsi/extComputationPrimvarPruningSceneIndex.h>
#include <pxr/imaging/hdsi/legacyDisplayStyleOverrideSceneIndex.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/relationship.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/usd/usdGeom/metrics.h>
#include <pxr/usdImaging/usdImaging/flattenedDataSourceProviders.h>
#include <pxr/usdImaging/usdImaging/materialBindingsResolvingSceneIndex.h>
#include <pxr/usdImaging/usdImaging/niPrototypePropagatingSceneIndex.h>
#include <pxr/usdImaging/usdImaging/piPrototypePropagatingSceneIndex.h>
#include <pxr/usdImaging/usdImaging/stageSceneIndex.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Dummy task whose only purpose is to provide render tag tokens to the render index. */
class DummyHdTask : public HdTask {
 public:
  DummyHdTask(HdSceneDelegate * /*delegate*/, const SdfPath &id)
      : HdTask(id), tags({HdRenderTagTokens->geometry, HdRenderTagTokens->render})
  {
  }

 protected:
  void Sync(HdSceneDelegate * /*delegate*/,
            HdTaskContext * /*ctx*/,
            HdDirtyBits * /*dirtyBits*/) override
  {
  }

  void Prepare(HdTaskContext * /*ctx*/, HdRenderIndex * /*render_index*/) override {}

  void Execute(HdTaskContext * /*ctx*/) override {}

  const TfTokenVector &GetRenderTags() const override
  {
    return tags;
  }

  TfTokenVector tags;
};

bool HdCyclesFileReader::read(Session *session, const char *filepath, const bool use_camera)
{
  /* Initialize USD. */
  PlugRegistry::GetInstance().RegisterPlugins(path_get("usd"));

  /* Open Stage. */
  const UsdStageRefPtr stage = UsdStage::Open(filepath);
  if (!stage) {
    LOG_ERROR << "USD failed to read " << filepath;
    return false;
  }

  /* Init paths. */
  const SdfPath root_path = SdfPath::AbsoluteRootPath();
  const SdfPath task_path("/_hdCycles/DummyHdTask");

  /* Create render delegate. */
  HdRenderSettingsMap settings_map;
  settings_map.insert(std::make_pair(HdCyclesRenderSettingsTokens->stageMetersPerUnit,
                                     VtValue(UsdGeomGetStageMetersPerUnit(stage))));

  settings_map.insert(std::make_pair(HdCyclesRenderSettingsTokens->stageUpAxis,
                                     VtValue(UsdGeomGetStageUpAxis(stage))));

  HdCyclesDelegate render_delegate(settings_map, session, true);

  /* Create render index. */
  unique_ptr<HdRenderIndex> render_index(HdRenderIndex::New(&render_delegate, {}));

  /* Set up scene index from USD stage for easy consumption.
   * Do ext computation (e.g. skinning), flattening and resolve material bindings. */
  UsdImagingStageSceneIndexRefPtr stage_si = UsdImagingStageSceneIndex::New(nullptr);
  stage_si->SetStage(stage);
  /* The start frame like husk: at the default time, time-sampled attributes (Houdini writes the
   * camera transform so) have no value and the camera sits at the origin. */
  const UsdTimeCode time = stage->HasAuthoredTimeCodeRange() ?
                               UsdTimeCode(stage->GetStartTimeCode()) :
                               UsdTimeCode::Default();
  stage_si->SetTime(time);

  HdSceneIndexBaseRefPtr filtered = stage_si;
  filtered = HdSiExtComputationPrimvarPruningSceneIndex::New(filtered);
  /* Point instancers and native instances, as UsdImagingCreateSceneIndices does. Without these a
   * point instancer prototype renders once at its own place and native instances not at all. */
  filtered = UsdImagingPiPrototypePropagatingSceneIndex::New(filtered);
  filtered = UsdImagingNiPrototypePropagatingSceneIndex::New(
      filtered,
      {HdMaterialBindingsSchema::GetSchemaToken(), HdPurposeSchema::GetSchemaToken()},
      nullptr);
  filtered = HdFlatteningSceneIndex::New(filtered, UsdImagingFlattenedDataSourceProviders());
  filtered = UsdImagingMaterialBindingsResolvingSceneIndex::New(filtered, nullptr);
  /* The end of the Cycles chain in hdCycles (plugin.cpp): the scene index observer owns the prim
   * types renamed there. Without it the observer's geometry finds no observer instancer. */
  filtered = HdCyclesRetypeSceneIndex::New(HdCyclesResyncSceneIndex::New(filtered));

  /* Provide DummyHdTask as a task prim to the scene index. */
  HdRprimCollection collection(HdTokens->geometry, HdReprSelector(HdReprTokens->smoothHull));
  collection.SetRootPath(root_path);

  const TfTokenVector render_tags = {HdRenderTagTokens->geometry, HdRenderTagTokens->render};

  HdContainerDataSourceHandle task_ds =
      HdLegacyTaskSchema::Builder()
          .SetFactory(HdRetainedTypedSampledDataSource<HdLegacyTaskFactorySharedPtr>::New(
              HdMakeLegacyTaskFactory<DummyHdTask>()))
          .SetCollection(HdRetainedTypedSampledDataSource<HdRprimCollection>::New(collection))
          .SetRenderTags(HdRetainedTypedSampledDataSource<TfTokenVector>::New(render_tags))
          .Build();

  HdRetainedSceneIndexRefPtr task_si = HdRetainedSceneIndex::New();
  task_si->AddPrims(
      {{task_path,
        HdPrimTypeTokens->task,
        HdRetainedContainerDataSource::New(HdLegacyTaskSchema::GetSchemaToken(), task_ds)}});

  HdMergingSceneIndexRefPtr merging_si = HdMergingSceneIndex::New();
  merging_si->AddInputScene(filtered, root_path);
  merging_si->AddInputScene(task_si, root_path);

  const bool needs_prefixing = false;
  render_index->InsertSceneIndex(merging_si, root_path, needs_prefixing);

  stage_si->ApplyPendingUpdates();

  render_index->EnqueueCollectionToSync(collection);

  /* Sync prims. */
  HdTaskContext task_context;
  HdTaskSharedPtrVector tasks;
  if (HdTaskSharedPtr const &task = render_index->GetTask(task_path)) {
    tasks.push_back(task);
  }

  render_index->SyncAll(&tasks, &task_context);
  render_delegate.CommitResources(&render_index->GetChangeTracker());

  /* Lights sync before the materials bound to them, whose first sync asks for the lights again.
   * Without a render pass the delegate does not send these requests. Adding an existing prim again
   * makes the render index sync it: an input without its data, as merging only passes on notices
   * of the prims an input has. */
  HdRetainedSceneIndex::AddedPrimEntries lights;
  auto *renderParam = static_cast<HdCyclesSession *>(render_delegate.GetRenderParam());
  for (const auto &[id, type] : renderParam->resync.TakeDeferredForFileReader()) {
    lights.push_back({id, type, nullptr});
  }
  if (!lights.empty()) {
    task_si->AddPrims(lights);
    render_index->SyncAll(&tasks, &task_context);
    render_delegate.CommitResources(&render_index->GetChangeTracker());
  }

  /* The render settings camera like husk (the first product's, else the settings'), else the
   * first camera in the stage. */
  if (use_camera) {
    UsdGeomCamera camera;
    const auto cameraAt = [&](const SdfPath &path) {
      return path.IsEmpty() ? UsdGeomCamera() : UsdGeomCamera(stage->GetPrimAtPath(path));
    };
    /* The projectors of decals are cameras too, but not to render through. */
    const auto isDecal = [](const UsdPrim &prim) {
      bool enable = false;
      const UsdAttribute attribute = prim.GetAttribute(TfToken("primvars:cycles:decal:enable"));
      return attribute && attribute.Get(&enable) && enable;
    };
    const auto relTarget = [](const UsdPrim &prim) {
      SdfPathVector targets;
      if (prim) {
        if (const UsdRelationship rel = prim.GetRelationship(TfToken("camera"))) {
          rel.GetForwardedTargets(&targets);
        }
      }
      return targets.empty() ? SdfPath() : targets[0];
    };
    /* Generic prim API: the standalone does not link usdRender. */
    std::string settingsPath;
    stage->GetMetadata(TfToken("renderSettingsPrimPath"), &settingsPath);
    UsdPrim settings = settingsPath.empty() ? UsdPrim() :
                                              stage->GetPrimAtPath(SdfPath(settingsPath));
    for (const UsdPrim &prim : stage->Traverse()) {
      if (settings) {
        break;
      }
      if (prim.GetTypeName() == TfToken("RenderSettings")) {
        settings = prim;
      }
    }
    if (settings) {
      SdfPathVector products;
      if (const UsdRelationship rel = settings.GetRelationship(TfToken("products"))) {
        rel.GetForwardedTargets(&products);
      }
      if (!products.empty()) {
        camera = cameraAt(relTarget(stage->GetPrimAtPath(products[0])));
      }
      if (!camera) {
        camera = cameraAt(relTarget(settings));
      }
    }
    if (camera && isDecal(camera.GetPrim())) {
      camera = UsdGeomCamera();
    }
    for (const UsdPrim &prim : stage->Traverse()) {
      if (camera) {
        break;
      }
      if (prim.IsA<UsdGeomCamera>() && !isDecal(prim)) {
        camera = UsdGeomCamera(prim);
      }
    }
    if (camera) {
      if (const HdCyclesCamera *sprim = dynamic_cast<HdCyclesCamera *>(
              render_index->GetSprim(HdPrimTypeTokens->camera, camera.GetPath())))
      {
        sprim->ApplyCameraSettings(
            render_delegate.GetRenderParam(), session->scene->camera, sprim->GetWindowPolicy());
      }
      else {
        /* Houdini's USD registers its camera adapter in its own plug-in (hdHoudini), so
         * UsdImaging makes no camera sprim here: read the prim itself.
         * shortcut: no Cycles camera settings (panoramas) and no motion blur, upgrade if
         * the standalone needs them with Houdini's USD. */
        HdCyclesCamera::ApplyCameraSettings(render_delegate.GetRenderParam(),
                                            camera.GetCamera(time),
                                            CameraUtilFit,
                                            session->scene->camera);
      }
      return true;
    }
  }
  return false;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
