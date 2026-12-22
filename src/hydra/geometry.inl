/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/geometry.h"
#include "hydra/instancer.h"
#include "hydra/material.h"
#include "hydra/session.h"
#include "hydra/si_observer.h"
#include "hydra/node_util.h"
#include "hydra/util.h"
#include "scene/geometry.h"
#include "scene/integrator.h"
#include "scene/mesh.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
#include "session/session.h"
#include "util/hash.h"
#include "util/log.h"
#include "util/tbb.h"
#include "util/time.h"

#include <pxr/base/tf/getenv.h>
#include <pxr/imaging/hd/categoriesSchema.h>
#include <pxr/imaging/hd/lightSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/xformSchema.h>
#include <pxr/usd/sdf/assetPath.h>

#include <type_traits>

HDCYCLES_NAMESPACE_OPEN_SCOPE

extern Transform convert_transform(const GfMatrix4d &matrix);

template<typename Base, typename CyclesBase>
HdCyclesGeometry<Base, CyclesBase>::HdCyclesGeometry(const SdfPath &rprimId)
    : Base(rprimId), _geomTransform(1.0)
{
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::_InitRepr(const TfToken &reprToken,
                                                   HdDirtyBits *dirtyBits)
{
  TF_UNUSED(reprToken);
  TF_UNUSED(dirtyBits);
}

template<typename Base, typename CyclesBase>
HdDirtyBits HdCyclesGeometry<Base, CyclesBase>::GetInitialDirtyBitsMask() const
{
  return HdChangeTracker::DirtyPrimID | HdChangeTracker::DirtyTransform |
         HdChangeTracker::DirtyMaterialId | HdChangeTracker::DirtyVisibility |
         HdChangeTracker::DirtyInstancer | HdChangeTracker::DirtyPrimvar |
         HdChangeTracker::DirtyCategories;
}

template<typename Base, typename CyclesBase>
HdDirtyBits HdCyclesGeometry<Base, CyclesBase>::_PropagateDirtyBits(HdDirtyBits bits) const
{
  return bits;
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::Sync(HdSceneDelegate *sceneDelegate,
                                              HdRenderParam *renderParam,
                                              HdDirtyBits *dirtyBits,
                                              const TfToken &reprToken)
{
  TF_UNUSED(reprToken);

  if (*dirtyBits == HdChangeTracker::Clean) {
    return;
  }

  auto *const session = static_cast<HdCyclesSession *>(renderParam);
  const SdfPath &id = Base::GetId();

  /* The scene index observer's materials, before this binds them (not under the scene lock,
   * which their sync takes). */
  SyncObserverMaterials(sceneDelegate->GetRenderIndex());

  /* The viewport does not wait for the session thread's scene update to edit an existing prim,
   * like HdCyclesMaterial::Sync: it keeps the dirty bits itself, clears them in the change
   * tracker (which ignores a resync of bits still set there) and asks for a sync again
   * (SendResync). The first sync creates the geometry with its own lock and always waits.
   * Locked before the instancer and visibility updates, which clear their dirty bits; the
   * instancer sync takes no scene lock. */
  const bool tryLock = _geom && session->CanDeferSync(_deferredSince);
  Initialize(renderParam);
  const SceneLock lock(renderParam, tryLock);
  if (!lock.OwnsLock()) {
    if (_deferredSince == 0.0) {
      _deferredSince = time_dt();
    }
    _deferredBits |= *dirtyBits;
    *dirtyBits = HdChangeTracker::Clean;
    session->DeferSync(id, TfToken());
    return;
  }
  _deferredSince = 0.0;
  *dirtyBits |= std::exchange(_deferredBits, HdDirtyBits(0));
  /* HD_CYCLES_TIMING_LOCK: how long this sync holds the scene lock, printed by CommitResources. */
  static const bool timeLock = TfGetenvBool("HD_CYCLES_TIMING_LOCK", false);
  const double heldStart = timeLock ? time_dt() : 0.0;

  Base::_UpdateInstancer(sceneDelegate, dirtyBits);
  SyncInstancer(sceneDelegate->GetRenderIndex(), Base::GetInstancerId());
  Base::_UpdateVisibility(sceneDelegate, dirtyBits);

  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);
  const HdContainerDataSourceHandle &primDs = prim.dataSource;

  /* A material that gains or loses a volume resyncs the primvars of the rprims
   * (HdCyclesMaterial::Sync), not their binding. */
  if ((*dirtyBits & HdChangeTracker::DirtyMaterialId) ||
      (_geom->is_volume() && (*dirtyBits & HdChangeTracker::DirtyPrimvar)))
  {
    Base::SetMaterialId(GetMaterialBindingPath(primDs));

    const HdCyclesMaterial *const material = FindMaterial(sceneDelegate->GetRenderIndex(),
                                                          Base::GetMaterialId());

    array<Node *> usedShaders(1);
    /* Like Karma, a volume whose material has no volume output (a surface material inherited
     * from a parent) shows its density instead of nothing. */
    if (material && material->GetCyclesShader() &&
        !(_geom->is_volume() && !material->GetCyclesShader()->has_volume_connected))
    {
      usedShaders[0] = material->GetCyclesShader();
    }
    else {
      usedShaders[0] = GetDefaultShader(lock.scene);
      if (!material && !Base::GetMaterialId().IsEmpty()) {
        session->AddUnboundGeometry(Base::GetMaterialId().GetString(), id.GetString());
      }
    }

    for (Node *shader : usedShaders) {
      static_cast<Shader *>(shader)->tag_used(lock.scene);
    }

    _geom->set_used_shaders(usedShaders);
  }
  PopulateSubsets(sceneDelegate, *dirtyBits);

  /* Light linking categories the prim belongs to (HdsiLightLinkingSceneIndex). */
  if (*dirtyBits & HdChangeTracker::DirtyCategories) {
    VtArray<TfToken> categories;
    if (HdCategoriesSchema categoriesSchema = HdCategoriesSchema::GetFromParent(primDs)) {
      categories = categoriesSchema.GetIncludedCategoryNames();
    }
    static_cast<HdCyclesSession *>(renderParam)->SetCategories(id.GetString(), categories);
  }

  /* A prototype that no point of its instancer uses has no instances. */
  if (HdChangeTracker::IsPrimIdDirty(*dirtyBits, id) && !_instances.empty()) {
    for (Object *instance : _instances) {
      SetPrimIdAttribute(instance);
    }
  }

  /* Per-object motion blur: transforms and points again at the object's motion steps. */
  if ((*dirtyBits & HdChangeTracker::DirtyPrimvar) ||
      HdChangeTracker::IsInstancerDirty(*dirtyBits, id))
  {
    const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(primDs);
    /* The Cycles setting of the prim or else of its instancer (on a point instancer, or one value
     * per instance on native instances: UsdImaging moves those of instanceable prims to their
     * instancer), then Karma's Enable Motion Blur (Render Geometry Settings LOP) in the same
     * order, like in UpdateObjectSettings. Values per instance: off when off for all.
     * shortcut: instances that differ all keep their blur; the instances share the deformation,
     * so an instance without blur would need its own geometry. */
    static const TfToken motionBlurSettings[] = {TfToken("cycles:object:use_motion_blur"),
                                                 TfToken("karma:object:mblur")};
    const HdPrimvarsSchema instancerPrimvars =
        Base::GetInstancerId().IsEmpty() ?
            HdPrimvarsSchema(nullptr) :
            HdPrimvarsSchema::GetFromParent(
                GetPrim(sceneDelegate, Base::GetInstancerId()).dataSource);
    VtValue useMotionBlurValue;
    for (const TfToken &name : motionBlurSettings) {
      useMotionBlurValue = ReadPrimvar(primvars, name);
      if (useMotionBlurValue.IsEmpty()) {
        useMotionBlurValue = ReadPrimvar(instancerPrimvars, name);
      }
      if (!useMotionBlurValue.IsEmpty()) {
        break;
      }
    }
    if (useMotionBlurValue.IsHolding<VtBoolArray>()) {
      const VtBoolArray &values = useMotionBlurValue.UncheckedGet<VtBoolArray>();
      useMotionBlurValue = VtValue(values.empty() ||
                                   std::find(values.begin(), values.end(), true) != values.end());
    }
    const bool useMotionBlur = VtValue::Cast<bool>(useMotionBlurValue).GetWithDefault(true);
    /* Number of samples from the Cycles setting, else Karma's (0: not authored). */
    const auto samples = [&](const char *setting, const char *karma) {
      VtValue value = GetObjectSetting(primvars, setting);
      if (value.IsEmpty()) {
        value = ReadPrimvar(primvars, TfToken(std::string("karma:object:") + karma));
      }
      return std::max(0, VtValue::Cast<int>(value).GetWithDefault(0));
    };
    VtValue fromStage = GetObjectSetting(primvars, "samples_from_stage");
    if (fromStage.IsEmpty()) {
      fromStage = ReadPrimvar(primvars, TfToken("karma:object:samplesfromstage"));
    }
    MotionSettings motion = _motion;
    motion.steps = std::max(
        0, VtValue::Cast<int>(GetObjectSetting(primvars, "motion_steps")).GetWithDefault(0));
    motion.transformSamples = samples("transform_samples", "xformsamples");
    motion.deformSamples = samples("deform_samples", "geosamples");
    /* Unlike Karma, off when not authored: the motion steps stay what they were. */
    motion.fromStage = VtValue::Cast<bool>(fromStage).GetWithDefault(false);
    motion.velocityBlur = VelocityBlurMode(ReadPrimvar(primvars, TfToken("karma:object:vblur")));
    /* USD motion:blurScale (UsdGeomMotionAPI): UsdImaging resolves the inherited value. */
    motion.blurScale = std::max(
        0.0f,
        VtValue::Cast<float>(ReadPrimvar(primvars, HdTokens->blurScale)).GetWithDefault(1.0f));
    if (useMotionBlur != _useMotionBlur || motion != _motion) {
      _useMotionBlur = useMotionBlur;
      _motion = motion;
      *dirtyBits |= HdChangeTracker::DirtyTransform | HdChangeTracker::DirtyPoints;
    }
  }

  /* The instances move over the motion steps of the prototype: sampled again with the instancer,
   * which can have its own number of samples. */
  if (HdChangeTracker::IsTransformDirty(*dirtyBits, id) ||
      HdChangeTracker::IsInstancerDirty(*dirtyBits, id))
  {
    /* Karma's Instance Motion Samples of the instancer. */
    _motion.instanceSamples = 0;
    if (!Base::GetInstancerId().IsEmpty()) {
      const HdPrimvarsSchema instancerPrimvars = HdPrimvarsSchema::GetFromParent(
          GetPrim(sceneDelegate, Base::GetInstancerId()).dataSource);
      const VtValue samples = ReadPrimvar(instancerPrimvars,
                                          TfToken("karma:object:instance_samples"));
      _motion.instanceSamples = std::max(0, VtValue::Cast<int>(samples).GetWithDefault(0));
      /* One value per instance on native instances: the instances move at the same motion
       * steps, so the most any of them asks for. */
      if (samples.IsHolding<VtIntArray>()) {
        for (const int value : samples.UncheckedGet<VtIntArray>()) {
          _motion.instanceSamples = std::max(_motion.instanceSamples, value);
        }
      }
    }

    _geomTransform = GfMatrix4d(1.0);
    _geomTransformMotion.clear();
    if (auto matrixDs = HdXformSchema::GetFromParent(primDs).GetMatrix()) {
      _geomTransform = matrixDs->GetTypedValue(0.0f);

      // Motion blur: transforms at the motion steps, rendered at the center one
      const std::vector<float> motionTimes = GetObjectMotionTimes(matrixDs);
      std::vector<float> sampleTimes;
      if (!motionTimes.empty() && matrixDs->GetContributingSampleTimesForInterval(
                                      motionTimes.front(), motionTimes.back(), &sampleTimes))
      {
        for (const float time : motionTimes) {
          _geomTransformMotion.push_back(matrixDs->GetTypedValue(time));
        }
        _geomTransform = _geomTransformMotion[motionTimes.size() / 2];
      }
    }
  }

  /* Shader and AOV changes (DirtyMaterialId, DirtyPrimvar) change which instance primvars are
   * needed. */
  bool instancePrimvarsDirty = HdChangeTracker::IsInstancerDirty(*dirtyBits, id) ||
                               (*dirtyBits &
                                (HdChangeTracker::DirtyPrimvar | HdChangeTracker::DirtyMaterialId));
  if (HdChangeTracker::IsTransformDirty(*dirtyBits, id) || instancePrimvarsDirty) {
    HdCyclesInstancer *const instancer = FindInstancer(&sceneDelegate->GetRenderIndex(),
                                                       Base::GetInstancerId());

    /* Instance transforms at the motion steps when the instances move, else only at the current
     * frame. */
    std::vector<VtMatrix4dArray> stepTransforms;
    std::vector<HdCyclesInstancer::Primvar> instancePrimvars;
    static const TfToken karmaCaustics("karma:object:causticsenable");
    const auto isFakeCaustics = [](const TfToken &name) {
      return name == karmaCaustics ||
             TfStringStartsWith(name.GetString(), "karma:object:fakecaustics");
    };
    /* Values only of the instance primvars SetInstancePrimvars can use: the Object Info color and
     * alpha, the names the shaders read (a superset: aliases are not checked), and Karma's fake
     * caustics, which decide whether shaders read theirs. */
    const auto wanted = [&](const TfToken &name) {
      static const TfToken Cd("Cd");
      return name == HdTokens->displayColor || name == Cd || name == HdTokens->displayOpacity ||
             isFakeCaustics(name) ||
             !RequestedPrimvarNames(
                  _geom, lock.scene, [](const TfToken &) { return false; }, name, ATTR_STD_NONE)
                  .empty();
    };
    const auto computeTransforms = [&] {
      if (instancer) {
        stepTransforms = instancer->ComputeInstanceTransforms(
            id,
            GetObjectMotionTimes(HdXformSchema::GetFromParent(primDs).GetMatrix()),
            instancePrimvarsDirty ? &instancePrimvars : nullptr,
            wanted);
      }
      else {
        // Default to a single instance with an identity transform
        stepTransforms.assign(1, VtMatrix4dArray(1, GfMatrix4d(1.0)));
      }
    };
    computeTransforms();
    const size_t numInstances = stepTransforms[stepTransforms.size() / 2].size();

    /* All instances of a point instancer as one instance array object (rm64 M2d) when they
     * differ only in transform, random number, color, alpha and primvars: no motion blur, the
     * same object settings, the same light link categories, no volume, no geometry
     * light, no texture bake, no Simplify culling. Else one object per instance.
     * A material that gains or loses a volume resyncs the rprims (HdCyclesMaterial::Sync); the
     * core ignores the volume of an array until then.
     * shortcut: a geometry light added without a sync of the prototype keeps the array. */
    if (instancePrimvarsDirty) {
      _instancePrimvarsAllowArray = std::all_of(
          instancePrimvars.begin(),
          instancePrimvars.end(),
          [&](const HdCyclesInstancer::Primvar &pv) {
            if (pv.name == karmaCaustics) {
              return false; /* Fake caustics on or off per instance (UpdateObjectSettings). */
            }
            if (pv.elements.empty() || pv.constant) {
              return true;
            }
            /* Object settings and categories: one value for all instances. The instances of a
             * point instancer share one list of categories (no comparison of tokens). */
            return pv.elements.size() == numInstances &&
                   std::all_of(pv.elements.begin(),
                               pv.elements.end(),
                               [&](const VtValue &value) { return value == pv.elements.front(); });
          });
    }
    const auto hasVolume = [&] {
      if (_geom->is_volume()) {
        return true;
      }
      for (const Node *node : _geom->get_used_shaders()) {
        /* has_volume is set when the shader compiles, after this for new materials. */
        const Shader *shader = static_cast<const Shader *>(node);
        if (shader->has_volume || shader->has_volume_connected) {
          return true;
        }
      }
      return false;
    };
    /* Simplify culls objects, not the instances of an array (SetObjectVisibility), in final
     * renders only. */
    const auto usesCulling = [&] {
      if (!session->session->params.background) {
        return false;
      }
      const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(primDs);
      return VtValue::Cast<bool>(GetObjectSetting(primvars, "use_camera_cull"))
                 .GetWithDefault(false) ||
             VtValue::Cast<bool>(GetObjectSetting(primvars, "use_distance_cull"))
                 .GetWithDefault(false);
    };
    const bool useArray = instancer && numInstances > 0 && _instancePrimvarsAllowArray &&
                          stepTransforms.size() == 1 && _geomTransformMotion.empty() &&
                          !HdLightSchema::GetFromParent(primDs).GetContainer() &&
                          session->GetBakeObject().empty() && !hasVolume() && !usesCulling() &&
                          session->UseInstanceArray(numInstances);
    if (useArray != _instanceArray) {
      for (Object *instance : _instances) {
        session->DeleteNode(instance);
      }
      _instances.clear();
      _instanceArray = useArray;
      /* The new objects need the instance primvars, the object settings and the prototype's
       * own color and alpha (Populate) again. */
      *dirtyBits |= HdChangeTracker::DirtyPrimvar | HdChangeTracker::DirtyVisibility;
      if (!instancePrimvarsDirty) {
        instancePrimvarsDirty = true;
        computeTransforms();
      }
      LOG_INFO << "hdCycles: " << id << ": "
               << (useArray ? "instance array of " : "one object per instance, ") << numInstances
               << " instances";
    }
    const VtMatrix4dArray &transforms = stepTransforms[stepTransforms.size() / 2];

    const size_t oldSize = _instances.size();
    const size_t newSize = useArray ? 1 : transforms.size();

    // Resize instance list
    for (size_t i = newSize; i < oldSize; ++i) {
      static_cast<HdCyclesSession *>(renderParam)->DeleteNode(_instances[i]);
    }
    _instances.resize(newSize);
    for (size_t i = oldSize; i < newSize; ++i) {
      _instances[i] = lock.scene->create_node<Object>();
      InitializeInstance(static_cast<int>(i));
    }
    if (oldSize == 0 && newSize > 0) {
      /* No instance kept the prototype's own color and alpha: Populate sets them again. */
      *dirtyBits |= HdChangeTracker::DirtyPrimvar;
    }
    if (newSize > oldSize) {
      static_cast<HdCyclesSession *>(renderParam)->TagLightLinking();
    }

    static const ustring instanceIdName(HdAovTokens->instanceId.GetString());
    if (useArray) {
      /* Row i is instance i: its transform, the instanceId i and, from the object's random_id,
       * the random number hash_uint2(_nameHash, i) of InitializeInstance. */
      Object *const instance = _instances.front();
      array<Transform> rows(transforms.size());
      /* Isolated: while waiting, this thread must not run another prim's sync, which would wait
       * for the scene lock this one holds. */
      isolate_task([&] {
        parallel_for(blocked_range<size_t>(0, transforms.size(), 4096),
                     [&](const blocked_range<size_t> &range) {
                       for (size_t i = range.begin(); i != range.end(); ++i) {
                         rows[i] = convert_transform(_geomTransform * transforms[i]);
                       }
                     });
      });
      instance->set_instance_tfm(rows);
      instance->set_random_id(_nameHash);
      /* The first instance attribute, before the instance primvars (SetInstancePrimvars). */
      vector<Object::InstanceAttribute> &attributes = instance->instance_attributes;
      if (attributes.empty()) {
        attributes.push_back({instanceIdName, TypeFloat, array<float>()});
      }
      if (attributes.front().values.size() != transforms.size()) {
        array<float> &ids = attributes.front().values;
        ids.resize(transforms.size());
        for (size_t i = 0; i < ids.size(); ++i) {
          ids[i] = float(i);
        }
        /* Object attributes are no sockets: upload them again. */
        lock.scene->object_manager->tag_update(lock.scene, ObjectManager::OBJECT_MODIFIED);
      }
    }
    else {
      // Update transforms and instance IDs of all instances. The prototype and the instances move
      // over the same motion steps, or one of them does not move.
      const size_t numSteps = std::max(_geomTransformMotion.size(),
                                       stepTransforms.size() > 1 ? stepTransforms.size() : 0);
      /* Without motion steps the interactive motion pass (the DLSS guides) moves an object from
       * where the previous render saw it, like the camera (SetInteractiveCameraMotion):
       * ObjectManager::update_interactive_motion stores that transform in motion[0] after each
       * device update. Not after a sync with motion steps: motion[0] can be a shutter sample of
       * motion blur then. */
      const bool keepPrevious = numSteps == 0 && _noMotionSteps &&
                                lock.scene->need_motion() == Scene::MOTION_PASS_INTERACTIVE;
      _noMotionSteps = numSteps == 0;
      for (size_t i = 0; i < transforms.size(); ++i) {
        Object *const instance = _instances[i];
        const Transform tfm = convert_transform(_geomTransform * transforms[i]);
        instance->set_tfm(tfm);

        // The first object attribute is the instanceId, see InitializeInstance()
        const float instanceId = instancer ? static_cast<float>(i) : -1.0f;
        instance->attributes.front() = ParamValue(instanceIdName, TypeFloat, 1, &instanceId);

        array<Transform> motion(numSteps);
        for (size_t step = 0; step < numSteps; ++step) {
          const GfMatrix4d &geomTransform = _geomTransformMotion.empty() ?
                                                _geomTransform :
                                                _geomTransformMotion[step];
          const GfMatrix4d &instanceTransform = stepTransforms.size() > 1 ?
                                                    stepTransforms[step][i] :
                                                    transforms[i];
          motion[step] = convert_transform(geomTransform * instanceTransform);
        }
        if (keepPrevious && !instance->get_motion().empty()) {
          /* Instances are matched by index, like the rows of an instance array. Three steps: the
           * center one is at ray time 0.5, which Embree instances interpolate at. */
          const Transform previous = instance->get_motion()[0];
          motion.resize(3);
          motion[0] = previous;
          motion[1] = motion[2] = tfm;
        }
        instance->set_motion(motion);
      }
    }

    if (instancePrimvarsDirty) {
      /* Karma's fake caustics per instance (instance_override in Karma): the values reach the
       * shaders as instance primvars, causticsenable as the object state (UpdateObjectSettings). */
      _instanceFakeCaustics = false;
      _instanceCausticsEnable.clear();
      for (const HdCyclesInstancer::Primvar &pv : instancePrimvars) {
        _instanceFakeCaustics |= pv.width > 0 && isFakeCaustics(pv.name);
        if (pv.name == karmaCaustics && pv.width == 1) {
          _instanceCausticsEnable = pv.values;
        }
      }
      SetInstancePrimvars(lock.scene, primDs, instancePrimvars);
      _instanceSettings.clear();
      /* Light linking categories of the instances, from their instancers. */
      const std::vector<VtValue> *categories = nullptr;
      for (HdCyclesInstancer::Primvar &pv : instancePrimvars) {
        if (pv.name == HdCyclesInstancer::CategoriesPrimvar()) {
          categories = &pv.elements;
        }
        else if (!pv.elements.empty()) {
          _instanceSettings.push_back(std::move(pv));
        }
      }
      /* Kept per prototype, without light linking only a removal. */
      session->SetInstanceCategories(id.GetString(), _instances, categories);
    }
  }

  if (HdChangeTracker::IsVisibilityDirty(*dirtyBits, id) ||
      HdChangeTracker::IsInstancerDirty(*dirtyBits, id) ||
      (*dirtyBits & HdChangeTracker::DirtyPrimvar))
  {
    UpdateObjectSettings(primDs);
  }

  /* Karma's Stencil Map and Stencil Threshold (Render Geometry Settings, polygon meshes only like
   * Karma): the materials' stencil copies, before Populate() reads which primvars they need. Not
   * on geometry lights, whose light shader replaces the materials (HdCyclesGeometryLight). */
  if constexpr (std::is_same_v<CyclesBase, Mesh>) {
    const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(primDs);
    const VtValue mapValue = ReadPrimvar(primvars, TfToken("karma:object:stencilmap"));
    std::string map;
    if (mapValue.IsHolding<SdfAssetPath>()) {
      const SdfAssetPath &path = mapValue.UncheckedGet<SdfAssetPath>();
      map = path.GetResolvedPath().empty() ? path.GetAssetPath() : path.GetResolvedPath();
    }
    else {
      map = VtValue::Cast<std::string>(mapValue).GetWithDefault(std::string());
    }
    if (HdLightSchema::GetFromParent(primDs).GetContainer()) {
      map.clear();
    }
    const float threshold = VtValue::Cast<float>(
                                ReadPrimvar(primvars, TfToken("karma:object:stencilthresh")))
                                .GetWithDefault(0.0f);
    array<Node *> shaders = _geom->get_used_shaders();
    bool changed = false;
    for (Node *&node : shaders) {
      Shader *const shader = session->StencilShader(static_cast<Shader *>(node), map, threshold);
      if (shader != node) {
        node = shader;
        shader->tag_used(lock.scene);
        changed = true;
      }
    }
    if (changed) {
      _geom->set_used_shaders(shaders);
    }
  }

  /* A static BVH (final renders) moved the positions and normals of single user geometry to
   * world space (ObjectManager::apply_static_transforms). A new transform or instance count, or
   * new points, normals or primvars would mix them with object space data, and a material that
   * adds SSS or displacement stops the transform from being applied: rebuild it from the stage,
   * like Blender (blender/geometry.cpp sync_geometry). The clear resets the flag. */
  if (_geom->transform_applied &&
      (*dirtyBits & (HdChangeTracker::DirtyMaterialId | HdChangeTracker::DirtyTransform |
                     HdChangeTracker::DirtyInstancer |
                     HdChangeTracker::DirtyInstanceIndex | HdChangeTracker::DirtyPoints |
                     HdChangeTracker::DirtyNormals | HdChangeTracker::DirtyWidths |
                     HdChangeTracker::DirtyPrimvar)))
  {
    _geom->clear(true);
    *dirtyBits |= HdChangeTracker::DirtyTopology | HdChangeTracker::DirtyPoints |
                  HdChangeTracker::DirtyNormals | HdChangeTracker::DirtyWidths |
                  HdChangeTracker::DirtyPrimvar;
  }

  // Must happen after material ID update, so that attribute decisions can be made
  // based on it (e.g. check whether an attribute is actually needed)
  bool rebuild = false;
  /* Isolated: while a parallel loop waits, this thread must not run another prim's sync, which
   * would wait for the scene lock this one holds. */
  isolate_task([&] { Populate(sceneDelegate, *dirtyBits, rebuild); });
  /* A refit keeps the time steps the BVH was built with, and their buffers that changing the
   * motion steps freed. */
  rebuild |= _geom->motion_steps_is_modified() || _geom->use_motion_blur_is_modified();

  static const TfToken cyclesLightgroup("cycles:object:lightgroup");
  const auto instanceGroups = std::find_if(
      _instanceSettings.begin(),
      _instanceSettings.end(),
      [](const HdCyclesInstancer::Primvar &pv) { return pv.name == cyclesLightgroup; });
  const bool ownGroup =
      !GetObjectSetting(HdPrimvarsSchema::GetFromParent(primDs), "lightgroup").IsEmpty();
  if (_light.Sync(static_cast<HdCyclesSession *>(renderParam),
                  lock.scene,
                  sceneDelegate,
                  id,
                  primDs,
                  _geom,
                  _instances,
                  ownGroup || instanceGroups == _instanceSettings.end() ? nullptr :
                                                                          &*instanceGroups))
  {
    UpdateObjectSettings(primDs);
  }

  if (_geom->is_modified() || rebuild) {
    /* A refit keeps the node layout of the last build, which gets worse as the points move
     * further from it: rebuild after max_refit_streak refits for new points. Only a dynamic BVH
     * refits. The rebuild also reallocates the device arrays of all geometry of this type. */
    constexpr int max_refit_streak = 16;
    if (!rebuild && lock.scene->params.bvh_type == BVH_TYPE_DYNAMIC &&
        (*dirtyBits & (HdChangeTracker::DirtyPoints | HdChangeTracker::DirtyWidths)))
    {
      rebuild = ++_refitStreak > max_refit_streak;
    }
    if (rebuild) {
      _refitStreak = 0;
    }
    _geom->tag_update(lock.scene, rebuild);
  }

  for (Object *instance : _instances) {
    instance->tag_update(lock.scene);
  }

  *dirtyBits = HdChangeTracker::Clean;

  if (timeLock && _geom->geometry_type <= Geometry::POINTCLOUD) {
    HdCyclesSession::SyncHold &hold = session->syncHolds[_geom->geometry_type];
    const int64_t us = int64_t((time_dt() - heldStart) * 1e6);
    ++hold.syncs;
    hold.heldUs += us;
    /* Serialized by the scene lock, still held here. Stage time of deferred syncs and of Stage
     * calls that staged nothing is not counted. */
    if (us > hold.heldMaxUs) {
      hold.heldMaxUs = us;
    }
  }
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::SetRenderTagVisible(Scene *scene, const bool visible)
{
  if (visible == _renderTagVisible) {
    return;
  }
  _renderTagVisible = visible;
  for (size_t i = 0; i < _instances.size(); ++i) {
    _session->SetObjectVisibility(
        _instances[i],
        visible ? (i < _instanceVisibility.size() ? _instanceVisibility[i] : _visibility) : 0,
        _cameraCull,
        _distanceCull);
    _instances[i]->tag_update(scene);
  }
}

/* The object attribute KarmaFakeCaustics::objectAttribute, removed when unset. */
inline void SetFakeCausticsAttribute(Scene *scene,
                                     Object *instance,
                                     const std::optional<float> value)
{
  static const ustring name(KarmaFakeCaustics::objectAttribute);
  const auto it = std::find_if(
      instance->attributes.begin() + 2,
      instance->attributes.end(),
      [&](const ParamValue &attribute) { return attribute.name() == name; });
  const std::optional<float> old = it != instance->attributes.end() ?
                                       std::optional(*static_cast<const float *>(it->data())) :
                                       std::nullopt;
  if (value == old) {
    return;
  }
  if (value) {
    SetObjectAttribute(instance, name, 1, &*value);
  }
  else {
    instance->attributes.erase(it);
  }
  /* Object attributes are no sockets: upload them again. */
  scene->object_manager->tag_update(scene, ObjectManager::OBJECT_MODIFIED);
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::UpdateObjectSettings(
    const HdContainerDataSourceHandle &primDs)
{
  // Per-object settings from constant "cycles:object:<setting>" primvars, like Blender's object
  // Visibility panel. "visible_<ray>" hides the object from a ray type, the others set the
  // Cycles object socket of the same name.
  static const std::unordered_map<std::string, uint> rayVisibility = {
      {"visible_camera", PATH_RAY_VISIBILITY_CAMERA},
      {"visible_diffuse", PATH_RAY_VISIBILITY_DIFFUSE},
      {"visible_glossy", PATH_RAY_VISIBILITY_GLOSSY},
      {"visible_transmission", PATH_RAY_VISIBILITY_TRANSMIT},
      {"visible_volume_scatter", PATH_RAY_VISIBILITY_VOLUME_SCATTER},
      {"visible_shadow", PATH_RAY_VISIBILITY_SHADOW},
      {"visible_raycast", PATH_RAY_VISIBILITY_RAYCAST},
  };
  static const ustring objectSettings[] = {
      ustring("is_shadow_catcher"),
      ustring("use_holdout"),
      ustring("is_caustics_caster"),
      ustring("is_caustics_receiver"),
      ustring("shadow_terminator_geometry_offset"),
      ustring("shadow_terminator_shading_offset"),
      ustring("ao_distance"),
      ustring("lightgroup"),
      ustring("pass_id"),
      ustring("dielectric_priority"),
  };
  // Settings of the geometry, read where it is synced
  static const std::string geometrySettings[] = {
      "use_motion_blur",
      "motion_steps",
      "transform_samples",
      "deform_samples",
      "samples_from_stage",
      "use_adaptive_subdivision",
      "dicing_rate",
      "volume_step_size",
      "volume_space",
      "volume_clipping",
      "volume_precision",
      "volume_velocity_scale",
      "volume_velocity_unit",
      "use_camera_cull",
      "use_distance_cull",
      "curve_shape",
  };
  static const std::string prefix = "cycles:object:";

  /* The ray types (`ray`) or the object socket a setting sets, neither for geometry settings. */
  const auto findSetting = [&](const TfToken &primvarName, uint &ray) -> const SocketType * {
    const std::string setting = primvarName.GetString().substr(prefix.size());
    const auto rayIt = rayVisibility.find(setting);
    ray = rayIt != rayVisibility.end() ? rayIt->second : 0;
    if (ray || std::find(std::begin(geometrySettings), std::end(geometrySettings), setting) !=
                   std::end(geometrySettings))
    {
      return nullptr;
    }

    const ustring socketName(setting);
    const bool known = std::find(std::begin(objectSettings),
                                 std::end(objectSettings),
                                 socketName) != std::end(objectSettings);
    const SocketType *socket = known ? Object::get_node_type()->find_input(socketName) : nullptr;
    if (!socket) {
      TF_WARN("Unknown Cycles object setting %s on %s",
              primvarName.GetText(),
              Base::GetId().GetText());
    }
    return socket;
  };

  const uint visibleRays = Base::IsVisible() ? PATH_RAY_VISIBILITY_OBJECT_ALL : 0;
  uint visibility = visibleRays;
  uint cyclesRays = 0; /* Ray types a Cycles setting decides. */
  std::vector<std::pair<const SocketType *, VtValue>> values;
  TfTokenVector ownSettings;

  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(primDs);
  for (const TfToken &primvarName : PrimvarNamesAtInterpolation(primvars, HdInterpolationConstant))
  {
    ownSettings.push_back(primvarName);
    if (!TfStringStartsWith(primvarName.GetString(), prefix)) {
      continue;
    }
    const VtValue value = ReadPrimvar(primvars, primvarName);

    uint ray;
    const SocketType *socket = findSetting(primvarName, ray);
    if (ray) {
      cyclesRays |= ray;
      if (!VtValue::Cast<bool>(value).GetWithDefault(true)) {
        visibility &= ~ray;
      }
    }
    else if (socket) {
      values.emplace_back(socket, value);
    }
  }

  /* Settings of native instances, which UsdImaging moves from the instanceable prim to the
   * instancer. Like for shader primvars, the prim's own setting wins. */
  struct InstanceSetting {
    uint ray;
    const SocketType *socket;
    const HdCyclesInstancer::Primvar *elements;
  };
  std::vector<InstanceSetting> instanceSettings;
  bool instanceRays = false;
  static const TfToken karmaLpeTag("karma:object:lpetag");
  static const TfToken karmaVisibility("karma:object:rendervisibility");
  static const TfToken karmaHoldout("karma:object:holdoutmode");
  static const TfToken karmaPriority("karma:object:dielectricpriority");
  static const TfToken karmaSmoothP("karma:object:smoothp");
  const HdCyclesInstancer::Primvar *instanceLpeTags = nullptr;
  /* Karma's settings of native instances, converted per instance like the prim's below. */
  std::vector<const HdCyclesInstancer::Primvar *> karmaInstanceSettings;
  bool instancePriority = false;
  for (const HdCyclesInstancer::Primvar &pv : _instanceSettings) {
    if (pv.name == karmaLpeTag) {
      instanceLpeTags = &pv;
      continue;
    }
    if (std::find(ownSettings.begin(), ownSettings.end(), pv.name) != ownSettings.end()) {
      continue;
    }
    if (!TfStringStartsWith(pv.name.GetString(), prefix)) {
      const auto set = std::find_if(pv.elements.begin(),
                                    pv.elements.end(),
                                    [](const VtValue &value) { return !value.IsEmpty(); });
      if (set != pv.elements.end()) {
        WarnUnsupportedKarmaSetting(pv.name, *set, Base::GetId());
      }
      karmaInstanceSettings.push_back(&pv);
      instanceRays |= pv.name == karmaVisibility;
      instancePriority |= pv.name == karmaPriority;
      continue;
    }
    uint ray;
    const SocketType *socket = findSetting(pv.name, ray);
    if (ray || socket) {
      instanceSettings.push_back({ray, socket, &pv});
      instanceRays |= ray != 0;
    }
  }

  /* Karma's Render Visibility for the ray types without a Cycles setting, so scenes set up for
   * Karma (and Houdini's SOP Import, which makes Gaussian splats invisible to shadows) work. */
  const auto karmaHidden = [&](const VtValue &karma) -> uint {
    if (!karma.IsHolding<std::string>() && !karma.IsHolding<TfToken>()) {
      return 0;
    }
    const uint karmaRays = PATH_RAY_VISIBILITY_CAMERA | PATH_RAY_VISIBILITY_SHADOW |
                           PATH_RAY_VISIBILITY_DIFFUSE | PATH_RAY_VISIBILITY_GLOSSY |
                           PATH_RAY_VISIBILITY_TRANSMIT | PATH_RAY_VISIBILITY_VOLUME_SCATTER;
    const uint visible = KarmaRenderVisibility(karma.IsHolding<TfToken>() ?
                                                   karma.UncheckedGet<TfToken>().GetString() :
                                                   karma.UncheckedGet<std::string>());
    return karmaRays & ~cyclesRays & ~visible;
  };
  visibility &= ~karmaHidden(ReadPrimvar(primvars, karmaVisibility));
  /* Karma's Holdout Mode: Matte is a Cycles holdout, Background a shadow catcher. */
  const int holdout = VtValue::Cast<int>(ReadPrimvar(primvars, karmaHoldout)).GetWithDefault(0);
  const auto authored = [&](const char *name) {
    return std::any_of(values.begin(), values.end(), [&](const auto &value) {
      return value.first->name == name;
    });
  };
  if (holdout == 1 && !authored("use_holdout")) {
    values.emplace_back(Object::get_node_type()->find_input(ustring("use_holdout")),
                        VtValue(true));
  }
  else if (holdout == 2 && !authored("is_shadow_catcher")) {
    values.emplace_back(Object::get_node_type()->find_input(ustring("is_shadow_catcher")),
                        VtValue(true));
  }
  /* Karma's Fix Shadow Terminator off: no geometry offset. On is Cycles' default offset. */
  if (!VtValue::Cast<bool>(ReadPrimvar(primvars, karmaSmoothP)).GetWithDefault(true) &&
      !authored("shadow_terminator_geometry_offset"))
  {
    values.emplace_back(
        Object::get_node_type()->find_input(ustring("shadow_terminator_geometry_offset")),
        VtValue(0.0f));
  }
  static const TfToken karmaUnsupported[] = {TfToken("karma:object:cull_backface"),
                                             TfToken("karma:object:thinwallatrefractlimit")};
  for (const TfToken &name : karmaUnsupported) {
    WarnUnsupportedKarmaSetting(name, ReadPrimvar(primvars, name), Base::GetId());
  }
  /* Karma's Dielectric Priority (nested dielectrics). It beats the one of Karma Material
   * Properties, as in Karma. While Karma priorities are used, dielectrics without one take Karma's
   * default 0, the highest priority, as in Karma. */
  const VtValue priority = VtValue::Cast<int>(ReadPrimvar(primvars, karmaPriority));
  if (!priority.IsEmpty() && !authored("dielectric_priority")) {
    values.emplace_back(Object::get_node_type()->find_input(ustring("dielectric_priority")),
                        VtValue(KarmaDielectricPriority(priority.UncheckedGet<int>())));
  }
  _session->SetKarmaDielectricPriority(Base::GetId(), !priority.IsEmpty() || instancePriority);
  /* Karma's LPE tag, as the light group: light path expressions name tags as light groups
   * (Film::update_lightgroups). */
  const VtValue lpeTag = ReadPrimvar(primvars, karmaLpeTag);
  if ((lpeTag.IsHolding<std::string>() || lpeTag.IsHolding<TfToken>()) &&
      !authored("lightgroup"))
  {
    values.emplace_back(Object::get_node_type()->find_input(ustring("lightgroup")), lpeTag);
  }
  /* First, so that the Cycles light group of a native instance wins over its tag. */
  if (instanceLpeTags && !authored("lightgroup")) {
    instanceSettings.insert(
        instanceSettings.begin(),
        {0, Object::get_node_type()->find_input(ustring("lightgroup")), instanceLpeTags});
  }
  /* Karma's trace sets: the object is a member of its custom sets and of its SSS set, which
   * random walk subsurface traces against. Set always, so a removed primvar clears them.
   * Instances take the prototype's, as in Karma (no per-instance trace sets). */
  static const TfToken karmaTraceSets[] = {TfToken("karma:object:custom_tracesets"),
                                           TfToken("karma:object:tracesets")};
  static const TfToken karmaSssTraceSet("karma:object:sss_traceset");
  const uint sssTraceSet = KarmaTraceSetBits(ReadPrimvar(primvars, karmaSssTraceSet));
  uint traceSets = sssTraceSet;
  for (const TfToken &name : karmaTraceSets) {
    traceSets |= KarmaTraceSetBits(ReadPrimvar(primvars, name));
  }
  values.emplace_back(Object::get_node_type()->find_input(ustring("trace_set_membership")),
                      VtValue(traceSets));
  if (traceSets) {
    _session->WarnIfTraceSetsIgnored();
  }
  values.emplace_back(Object::get_node_type()->find_input(ustring("sss_trace_set")),
                      VtValue(sssTraceSet));
  /* Karma's fake caustics of the object (rm41 M3): shaders read its values as attributes of the
   * karma:object:* primvars, and whether it has them from KarmaFakeCaustics::objectAttribute. A
   * Cycles MNEE caustics caster has none unless causticsenable is authored (rm41 Q5): MNEE
   * already casts its shadow caustics, fake caustics would add the light again.
   * The instancers' causticsenable per instance wins over the caster, the prim's own over both.
   * shortcut: per-instance caster settings of native instances are not read, only the prim's. */
  static const TfToken karmaCaustics("karma:object:causticsenable");
  static const TfToken karmaFakeCaustics[] = {TfToken("karma:object:fakecausticsbsdfenable"),
                                              TfToken("karma:object:fakecausticscolor"),
                                              TfToken("karma:object:fakecausticsopacity"),
                                              TfToken("karma:object:fakecausticsfresneldarken")};
  const VtValue causticsEnable = VtValue::Cast<int>(ReadPrimvar(primvars, karmaCaustics));
  bool fakeCausticsAuthored = !causticsEnable.IsEmpty() || _instanceFakeCaustics;
  for (const TfToken &name : karmaFakeCaustics) {
    fakeCausticsAuthored |= !ReadPrimvar(primvars, name).IsEmpty();
  }
  const bool causticsCaster = VtValue::Cast<bool>(GetObjectSetting(primvars, "is_caustics_caster"))
                                  .GetWithDefault(false);
  const std::optional<float> fakeCaustics =
      !causticsEnable.IsEmpty() ? std::optional(causticsEnable.UncheckedGet<int>() ? 1.0f : 0.0f) :
      causticsCaster            ? std::optional(1.0f) :
      fakeCausticsAuthored      ? std::optional(-1.0f) :
                                  std::nullopt;
  _session->SetKarmaFakeCaustics(Base::GetId(), fakeCausticsAuthored);

  /* Selected to Active, like Blender: the bake target (the baked instance) and the cage are
   * hidden from all rays, so they do not shadow or occlude the sources. The kernel shades the
   * source surfaces the bake object pass names and traces no ray to the target. SetBake()
   * resyncs the rprims, which restores them when the bake changes. A point instancer prototype
   * matches by its USD path, as FindBakeObject does.
   * shortcut: hides every copy of the prototype (other instancers, its own path), not only the
   * one baked; track the baked object if scenes bake one of several. */
  const BakeSettings bake = _session->GetBake();
  const std::string &path = Base::GetId().GetString();
  const std::string usdPath = UsdPrimPath(path);
  const bool isBakeObject = !bake.object.empty() &&
                            (path == bake.object || usdPath == bake.object);
  int bakeHidden = -1;
  if (bake.useSources()) {
    bakeHidden = isBakeObject                                ? bake.instance :
                 path == bake.cage || usdPath == bake.cage ? 0 :
                                                             -1;
  }
  /* Like Blender, the Shadow bake makes the baked instance a shadow catcher. */
  const int bakeCatcher = isBakeObject && _session->BakesShadowCatcher() ? bake.instance : -1;
  instanceRays |= bakeHidden >= 0 && size_t(bakeHidden) < _instances.size();

  _visibility = visibility;
  /* Blender's object Culling settings (HdCyclesSession::CullObjects).
   * shortcut: per-instance values of native instances are not read, only the prim's. */
  _cameraCull = VtValue::Cast<bool>(GetObjectSetting(primvars, "use_camera_cull"))
                    .GetWithDefault(false);
  _distanceCull = VtValue::Cast<bool>(GetObjectSetting(primvars, "use_distance_cull"))
                      .GetWithDefault(false);
  _instanceVisibility.assign(instanceRays ? _instances.size() : 0, visibility);
  // Looked up once, not for each of maybe millions of instances
  static const std::vector<const SocketType *> objectSettingSockets = [] {
    std::vector<const SocketType *> sockets;
    for (const ustring &socketName : objectSettings) {
      sockets.push_back(Object::get_node_type()->find_input(socketName));
    }
    return sockets;
  }();
  for (size_t i = 0; i < _instances.size(); ++i) {
    Object *const instance = _instances[i];
    // Settings without a primvar go back to their default
    for (const SocketType *socket : objectSettingSockets) {
      instance->set_default_value(*socket);
    }
    for (const auto &[socket, value] : values) {
      SetNodeValue(instance, *socket, value);
    }
    /* Before the Cycles settings of the instance, which win. */
    for (const HdCyclesInstancer::Primvar *pv : karmaInstanceSettings) {
      const VtValue &value = pv->Element(i);
      if (value.IsEmpty()) {
        continue;
      }
      if (pv->name == karmaVisibility) {
        _instanceVisibility[i] &= ~karmaHidden(value);
      }
      else if (pv->name == karmaHoldout) {
        const int mode = VtValue::Cast<int>(value).GetWithDefault(0);
        if (mode == 1 && !authored("use_holdout")) {
          instance->set_use_holdout(true);
        }
        else if (mode == 2 && !authored("is_shadow_catcher")) {
          instance->set_is_shadow_catcher(true);
        }
      }
      else if (pv->name == karmaPriority && !authored("dielectric_priority")) {
        const VtValue priority = VtValue::Cast<int>(value);
        if (!priority.IsEmpty()) {
          instance->set_dielectric_priority(KarmaDielectricPriority(priority.UncheckedGet<int>()));
        }
      }
      else if (pv->name == karmaSmoothP && !authored("shadow_terminator_geometry_offset") &&
               !VtValue::Cast<bool>(value).GetWithDefault(true))
      {
        instance->set_shadow_terminator_geometry_offset(0.0f);
      }
    }
    for (const InstanceSetting &setting : instanceSettings) {
      const VtValue &value = setting.elements->Element(i);
      if (value.IsEmpty()) {
        continue;
      }
      if (setting.ray) {
        uint &rays = _instanceVisibility[i];
        rays = VtValue::Cast<bool>(value).GetWithDefault(true) ?
                   rays | (visibleRays & setting.ray) :
                   rays & ~setting.ray;
      }
      else {
        SetNodeValue(instance, *setting.socket, value);
      }
    }
    SetFakeCausticsAttribute(_session->session->scene.get(),
                             instance,
                             causticsEnable.IsEmpty() && i < _instanceCausticsEnable.size() ?
                                 std::optional(_instanceCausticsEnable[i] != 0.0f ? 1.0f : 0.0f) :
                                 fakeCaustics);
    if (int(i) == bakeHidden) {
      _instanceVisibility[i] = 0;
    }
    if (int(i) == bakeCatcher) {
      instance->set_is_shadow_catcher(true);
    }
    _session->SetObjectVisibility(
        instance,
        _renderTagVisible ? (instanceRays ? _instanceVisibility[i] : visibility) : 0,
        _cameraCull,
        _distanceCull);
  }
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::SetInstancePrimvars(
    Scene *scene,
    const HdContainerDataSourceHandle &primDs,
    const std::vector<HdCyclesInstancer::Primvar> &primvars)
{
  static const TfToken Cd("Cd");
  const size_t numInstances = _instanceArray ? _instances.front()->get_instance_tfm().size() :
                                               _instances.size();
  const auto find = [&](const TfToken &name) -> const HdCyclesInstancer::Primvar * {
    for (const HdCyclesInstancer::Primvar &pv : primvars) {
      if (pv.name == name && pv.width > 0) {
        assert(pv.values.size() == numInstances * pv.width);
        return &pv;
      }
    }
    return nullptr;
  };

  /* Instance primvars are object attributes, only the names that shaders read. Cycles uses one
   * only where the prototype has no attribute of that name, so the prototype's own primvar wins,
   * like Karma. */
  std::vector<std::pair<ustring, const HdCyclesInstancer::Primvar *>> attributes;
  for (const HdCyclesInstancer::Primvar &pv : primvars) {
    if (pv.width == 0) {
      continue; /* Not numeric (object settings only). */
    }
    for (const ustring &name : RequestedPrimvarNames(
             _geom,
             scene,
             [&](const TfToken &primvarName) { return find(primvarName) != nullptr; },
             pv.name,
             ATTR_STD_NONE))
    {
      attributes.emplace_back(name, &pv);
    }
  }

  /* The Object Info color from a per-instance displayColor (or Cd), unless the prototype has its
   * own constant color (SetInstanceColor), with a value: a blocked one is none. */
  const HdPrimvarsSchema ownPrimvars = HdPrimvarsSchema::GetFromParent(primDs);
  const auto ownConstant = [&](const TfToken &name) {
    return ReadPrimvarInterpolation(ownPrimvars, name) == HdInterpolationConstant &&
           PrimvarAsFloats(ReadPrimvar(ownPrimvars, name)).GetArraySize() == 1;
  };
  bool ownColor = false;
  for (const TfToken &name : {HdTokens->displayColor, Cd}) {
    ownColor |= ownConstant(name) &&
                PrimvarStandard(ownPrimvars, name, TfToken()) == ATTR_STD_VERTEX_COLOR;
  }
  const HdCyclesInstancer::Primvar *color = find(HdTokens->displayColor);
  if (!color) {
    color = find(Cd);
  }
  /* The Object Info alpha from a per-instance displayOpacity, like the color. */
  const bool ownAlpha = ownConstant(HdTokens->displayOpacity);
  const HdCyclesInstancer::Primvar *alpha = find(HdTokens->displayOpacity);

  if (_instanceArray) {
    /* The same values per row. Empty color and alpha arrays: the object's, for all rows. */
    Object *const instance = _instances.front();
    array<packed_float3> colors;
    array<float> alphas;
    if (!ownColor) {
      if (color && color->width == 3) {
        static_assert(sizeof(packed_float3) == 3 * sizeof(float));
        colors.resize(numInstances);
        memcpy(colors.data(), color->values.data(), numInstances * sizeof(packed_float3));
      }
      else {
        instance->set_color(make_float3(0.8f, 0.8f, 0.8f));
      }
    }
    if (!ownAlpha) {
      if (alpha && alpha->width == 1) {
        alphas.resize(numInstances);
        std::copy_n(alpha->values.data(), numInstances, alphas.data());
      }
      else {
        instance->set_alpha(1.0f);
      }
    }
    instance->set_instance_color(colors);
    instance->set_instance_alpha(alphas);

    /* After the instanceId (Sync). */
    static const TypeDesc types[] = {TypeFloat, TypeFloat2, TypeVector, TypeFloat4};
    vector<Object::InstanceAttribute> &instanceAttributes = instance->instance_attributes;
    instanceAttributes.resize(1);
    for (const auto &[name, pv] : attributes) {
      Object::InstanceAttribute &attribute = instanceAttributes.emplace_back();
      attribute.name = name;
      attribute.type = types[pv->width - 1];
      attribute.values.resize(pv->values.size());
      std::copy_n(pv->values.data(), pv->values.size(), attribute.values.data());
    }
    /* Object attributes are no sockets: upload them again. */
    scene->object_manager->tag_update(scene, ObjectManager::OBJECT_MODIFIED);
    return;
  }

  for (size_t i = 0; i < _instances.size(); ++i) {
    Object *instance = _instances[i];
    if (!ownColor) {
      instance->set_color((color && color->width == 3) ? make_float3(color->values[i * 3],
                                                                     color->values[i * 3 + 1],
                                                                     color->values[i * 3 + 2]) :
                                                         make_float3(0.8f, 0.8f, 0.8f));
    }
    if (!ownAlpha) {
      instance->set_alpha((alpha && alpha->width == 1) ? alpha->values[i] : 1.0f);
    }

    /* Keep the instanceId, the primId and the fake caustics state (UpdateObjectSettings). */
    instance->attributes.erase(std::remove_if(instance->attributes.begin() + 2,
                                              instance->attributes.end(),
                                              [](const ParamValue &attribute) {
                                                return attribute.name() !=
                                                       KarmaFakeCaustics::objectAttribute;
                                              }),
                               instance->attributes.end());
    for (const auto &[name, pv] : attributes) {
      SetObjectAttribute(instance, name, pv->width, &pv->values[i * pv->width]);
    }
  }
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::SetInstanceColor(const VtValue &value)
{
  if (value.IsHolding<VtVec3fArray>() && value.GetArraySize() == 1) {
    const GfVec3f color = value.UncheckedGet<VtVec3fArray>()[0];
    for (Object *instance : _instances) {
      instance->set_color(make_float3(color[0], color[1], color[2]));
    }
  }
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::SetInstanceAlpha(const VtValue &value)
{
  /* Like Blender's object color alpha, which the Object Info node reads. */
  float alpha = 1.0f;
  if (value.IsHolding<VtFloatArray>() && value.GetArraySize() == 1) {
    alpha = value.UncheckedGet<VtFloatArray>()[0];
  }
  else if (value.IsHolding<float>()) {
    alpha = value.UncheckedGet<float>();
  }
  else {
    return;
  }
  for (Object *instance : _instances) {
    instance->set_alpha(alpha);
  }
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::SetPrimvarAttribute(AttributeSet &attributes,
                                                             const ustring &name,
                                                             const VtValue &value,
                                                             const AttributeElement elem,
                                                             const AttributeStandard std,
                                                             const bool dropExtraValues)
{
  /* ApplyPrimvars writes nothing for other sizes. */
  const size_t size = Attribute::element_size(_geom, elem, attributes.prim);
  if (value.GetArraySize() == size || (dropExtraValues && value.GetArraySize() > size)) {
    _newPrimvarAttributes.emplace_back(name, std);
  }
  ApplyPrimvars(attributes, name, value, elem, std, dropExtraValues);
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::RemoveStalePrimvarAttributes(AttributeSet &attributes)
{
  for (const auto &[name, standard] : _primvarAttributes) {
    const Attribute *const attr = attributes.find(name);
    if (attr && attr->std == standard &&
        std::ranges::none_of(_newPrimvarAttributes,
                             [&](const auto &written) { return written.first == attr->name; }))
    {
      attributes.remove(attr->name);
    }
  }
  _primvarAttributes = std::exchange(_newPrimvarAttributes, {});
}

template<typename Base, typename CyclesBase>
Shader *HdCyclesGeometry<Base, CyclesBase>::GetDefaultShader(Scene *scene) const
{
  /* Like Karma and Storm, show volumes without a material by their density. */
  return _geom->is_volume() ? scene->default_volume : scene->default_surface;
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::SetPositions(
    Attribute *attr_P,
    const HdPrimvarsSchema &primvars,
    const VtVec3fArray &points,
    const size_t numPoints,
    const std::function<VtVec3fArray(const VtVec3fArray &)> &remap,
    const TfToken &pointsPrimvar)
{
  static_assert(sizeof(GfVec3f) == sizeof(packed_float3));

  /* Motion blur: positions at the motion steps, from time samples of the points (the scene index
   * resolves velocities into those). Rendered at the center step. */
  const HdSampledDataSourceHandle pointsDs = primvars.GetPrimvar(pointsPrimvar).GetPrimvarValue();
  const std::vector<float> motionTimes = GetObjectMotionTimes(pointsDs, true);
  std::vector<VtVec3fArray> motionPoints;
  std::vector<float> sampleTimes;
  if (!motionTimes.empty() && pointsDs &&
      pointsDs->GetContributingSampleTimesForInterval(
          motionTimes.front(), motionTimes.back(), &sampleTimes))
  {
    for (const float time : motionTimes) {
      const VtValue stepValue = pointsDs->GetValue(time);
      if (!stepValue.IsHolding<VtVec3fArray>() || stepValue.GetArraySize() != points.size()) {
        motionPoints.clear(); /* Changing topology. */
        break;
      }
      motionPoints.push_back(remap ? remap(stepValue.UncheckedGet<VtVec3fArray>()) :
                                     stepValue.UncheckedGet<VtVec3fArray>());
    }
  }

  /* Like Blender, the motion pass only needs the positions, motion blur also the motion BVH. */
  _geom->set_use_motion_blur(!motionPoints.empty() &&
                             _session->session->scene->integrator->get_motion_blur());
  _geom->set_motion_steps(uint(motionPoints.size()));
  if (motionPoints.empty()) {
    attr_P->remove_motion();
  }
  else {
    attr_P->add_motion(_geom);
  }

  const VtVec3fArray remapped = (remap && motionPoints.empty()) ? remap(points) : VtVec3fArray();
  const VtVec3fArray &center = !motionPoints.empty() ? motionPoints[motionPoints.size() / 2] :
                               remap                 ? remapped :
                                                       points;
  std::copy_n(reinterpret_cast<const packed_float3 *>(center.data()),
              numPoints,
              attr_P->data_for_write<packed_float3>());
  for (int step = 0; step < int(motionPoints.size()); ++step) {
    const int attrStep = attr_P->time_step_to_attr_step(step, int(motionPoints.size()));
    if (attrStep != 0) {
      std::copy_n(reinterpret_cast<const packed_float3 *>(motionPoints[step].data()),
                  numPoints,
                  attr_P->data_for_write<packed_float3>(attrStep));
    }
  }
  _geom->tag_position_modified();
}

template<typename Base, typename CyclesBase>
std::vector<float> HdCyclesGeometry<Base, CyclesBase>::GetObjectMotionTimes(
    const HdSampledDataSourceHandle &ds, const bool deform) const
{
  if (!_useMotionBlur) {
    return {};
  }
  int samples = _motion.instanceSamples > 0 ? _motion.instanceSamples : _motion.transformSamples;
  if (deform) {
    /* Like Karma: Velocity Blur replaces deformation blur, Acceleration Blur samples it with the
     * deformation samples (at least two). */
    samples = _motion.velocityBlur == 1 ? 0 :
              _motion.velocityBlur == 2 && _motion.deformSamples > 0 ?
                                          std::max(_motion.deformSamples, 2) :
                                          _motion.deformSamples;
  }
  /* motion:blurScale samples the motion over a scaled shutter, about the frame time. Not the
   * motion pass of renders without motion blur (the previous and next frame). */
  const float blurScale = _session->session->scene->integrator->get_motion_blur() ?
                              _motion.blurScale :
                              1.0f;
  if (blurScale == 0.0f) {
    return {};
  }
  const auto scaled = [&](std::vector<float> times) {
    for (float &time : times) {
      time *= blurScale;
    }
    return times;
  };
  /* Samples from the stage: enough for the time samples of the value inside the shutter. Cycles
   * needs evenly spaced ones, the time samples between them are interpolated. */
  if (_motion.fromStage && ds) {
    const std::vector<float> times = scaled(_session->GetMotionTimes(_motion.steps));
    std::vector<float> stageTimes;
    if (!times.empty() &&
        ds->GetContributingSampleTimesForInterval(times.front(), times.back(), &stageTimes))
    {
      samples = 2 + int(std::count_if(stageTimes.begin(), stageTimes.end(), [&](const float t) {
                  return t > times.front() && t < times.back();
                }));
    }
  }
  return scaled(_session->GetMotionTimes(_motion.steps, samples));
}

template<typename Base, typename CyclesBase>
VtValue HdCyclesGeometry<Base, CyclesBase>::GetObjectSetting(const HdPrimvarsSchema &primvars,
                                                             const std::string &setting)
{
  return ReadPrimvar(primvars, TfToken("cycles:object:" + setting));
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::SetPrimIdAttribute(Object *instance) const
{
  /* The primId AOV (Houdini's viewport picking) is written by every shader from this attribute,
   * like the instanceId, because the object's pass index is the Blender Pass Index. Plus one, so
   * the background is -1 after the conversion of ID AOVs. */
  static const ustring primIdName(HdAovTokens->primId.GetString());
  const float primId = static_cast<float>(Base::GetPrimId() + 1);
  instance->attributes[1] = ParamValue(primIdName, TypeFloat, 1, &primId);
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::Finalize(HdRenderParam *renderParam)
{
  if (!_geom && _instances.empty()) {
    return;
  }

  const SceneLock lock(renderParam);
  const bool keep_nodes = static_cast<const HdCyclesSession *>(renderParam)->keep_nodes;
  static_cast<HdCyclesSession *>(renderParam)->RemoveLinking(Base::GetId().GetString());
  static_cast<HdCyclesSession *>(renderParam)->SetKarmaDielectricPriority(Base::GetId(), false);
  static_cast<HdCyclesSession *>(renderParam)->SetKarmaFakeCaustics(Base::GetId(), false);
  _light.Finalize(static_cast<HdCyclesSession *>(renderParam), keep_nodes);

  if (!keep_nodes) {
    HdCyclesSession *const session = static_cast<HdCyclesSession *>(renderParam);
    for (Object *instance : _instances) {
      session->DeleteNode(instance);
    }
    session->DeleteNode(_geom);
  }
  _instances.clear();
  _instances.shrink_to_fit();

  _geom = nullptr;
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::Initialize(HdRenderParam *renderParam)
{
  if (_geom) {
    return;
  }

  _session = static_cast<HdCyclesSession *>(renderParam);
  const SceneLock lock(renderParam);

  // Create geometry
  _geom = lock.scene->create_node<CyclesBase>();
  _geom->name = Base::GetId().GetString();
  _nameHash = hash_string(_geom->name.c_str());

  // Create default instance
  _instances.push_back(lock.scene->create_node<Object>());
  InitializeInstance(0);
}

template<typename Base, typename CyclesBase>
void HdCyclesGeometry<Base, CyclesBase>::InitializeInstance(int index)
{
  Object *instance = _instances[index];
  instance->set_geometry(_geom);

  // Value is set in Sync()
  static const ustring instanceIdName(HdAovTokens->instanceId.GetString());
  const float instanceId = -1.0f;
  instance->attributes.reserve(2);
  instance->attributes.emplace_back(instanceIdName, TypeFloat, 1, &instanceId);
  instance->attributes.emplace_back();
  SetPrimIdAttribute(instance);

  instance->set_color(index > 0 ? _instances[0]->get_color() : make_float3(0.8f, 0.8f, 0.8f));
  instance->set_alpha(index > 0 ? _instances[0]->get_alpha() : 1.0f);
  instance->set_random_id(hash_uint2(_nameHash, index));
  // Pass Index of the object, like in Blender (UpdateObjectSettings)
  if (index > 0) {
    instance->set_pass_id(_instances[0]->get_pass_id());
  }

  // Cryptomatte object and asset names: the prim and its parent
  instance->name = _geom->name;
  instance->set_asset_name(index > 0 ? _instances[0]->get_asset_name() :
                                       ustring(Base::GetId().GetParentPath().GetString()));
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
