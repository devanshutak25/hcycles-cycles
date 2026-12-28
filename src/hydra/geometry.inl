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

#include <algorithm>
#include <cstring>
#include <type_traits>

HDCYCLES_NAMESPACE_OPEN_SCOPE

extern Transform convert_transform(const GfMatrix4d &matrix);

/* Node sockets include triangle indices, smooth flags and shader assignments. Positions,
 * normals and requested primvars live outside those sockets. Fail closed on differences
 * in attribute order too. Never infer identity from a prototype path. */
static inline bool SamePrototypeMesh(const Mesh &a, const Mesh &b)
{
  const auto &left = a.attributes.attributes;
  const auto &right = b.attributes.attributes;
  return !b.transform_applied && a.num_triangles() == b.num_triangles() &&
         a.num_verts() == b.num_verts() && left.size() == right.size() &&
         std::equal(left.begin(), left.end(), right.begin(), [](const Attribute &x,
                                                               const Attribute &y) {
           return x.name == y.name && x.std == y.std && x.type == y.type &&
                  x.element == y.element && x.flags == y.flags && x.size == y.size &&
                  x.motion.empty() && y.motion.empty() && x.size > 0 && x.center.data &&
                  y.center.data && !(x.element & ATTR_ELEMENT_VOXEL) &&
                  std::memcmp(x.center.data, y.center.data, x.size * x.data_sizeof()) == 0;
         }) &&
         a.equals(b);
}

/* True if another rprim still owns the node. Remove even a sole user's entry before
 * modifying it so a formerly eligible mesh can never be found after an incompatible edit. */
static inline bool ReleasePrototype(HdCyclesSession *session, Geometry *geom, const SdfPath &id)
{
  auto &pool = session->prototypeUsers;
  const auto it = pool.find(geom);
  if (it == pool.end()) {
    return false;
  }
  auto &users = it->second;
  users.erase(id);
  if (users.empty()) {
    pool.erase(it);
    return false;
  }
  geom->name = users.begin()->GetString();
  return true;
}

/* Whether the points are finite at every motion step. */
static inline bool HasFinitePositions(const Geometry &geom)
{
  const Attribute *const attr_P = geom.attributes.find(ATTR_STD_POSITION);
  if (!attr_P) {
    return true;
  }
  for (int step = 0; step < attr_P->num_motion_steps(); ++step) {
    const packed_float3 *const P = attr_P->data<packed_float3>(step);
    if (!std::all_of(
            P, P + attr_P->size, [](const packed_float3 &p) { return isfinite_safe(float3(p)); }))
    {
      return false;
    }
  }
  return true;
}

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

  if constexpr (std::is_same_v<CyclesBase, Mesh>) {
    if (ReleasePrototype(session, _geom, id)) {
      /* Even a visibility sync can update shaders or a geometry light. Recreate from
       * Hydra before any writes, retaining each object's own identity and attributes. */
      _geom = lock.scene->create_node<Mesh>();
      _geom->name = id.GetString();
      for (Object *instance : _instances) {
        instance->set_geometry(_geom);
      }
      *dirtyBits |= GetInitialDirtyBitsMask();
    }
  }

  Base::_UpdateInstancer(sceneDelegate, dirtyBits);
  SyncInstancer(sceneDelegate->GetRenderIndex(), Base::GetInstancerId());
  Base::_UpdateVisibility(sceneDelegate, dirtyBits);

  const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);
  const HdContainerDataSourceHandle &primDs = prim.dataSource;

  /* A material that gains or loses a volume resyncs the primvars of the rprims
   * (HdCyclesMaterial::Sync), not their binding. */
  const bool syncMaterial = (*dirtyBits & HdChangeTracker::DirtyMaterialId) ||
                            (_geom->is_volume() && (*dirtyBits & HdChangeTracker::DirtyPrimvar));
  if (syncMaterial) {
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
      session->UpdateStaleDefaultSurface();
      usedShaders[0] = GetDefaultShader(lock.scene);
    }

    for (Node *shader : usedShaders) {
      static_cast<Shader *>(shader)->tag_used(lock.scene);
    }

    _geom->set_used_shaders(usedShaders);
  }
  /* The missing materials, with those of the subsets, whose edits dirty the topology only. */
  if (syncMaterial || HdChangeTracker::IsTopologyDirty(*dirtyBits, id)) {
    session->materialUsers.Remove(id);
    if (!Base::GetMaterialId().IsEmpty() &&
        !FindMaterial(sceneDelegate->GetRenderIndex(), Base::GetMaterialId()))
    {
      session->materialUsers.Set(
          id, TfToken(), Base::GetMaterialId(), HdCyclesMaterialUsers::MATERIAL_MISSING);
    }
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
    const auto switches = HdCyclesObjectSettings::ReadMotionSwitches(
        id, primvars, FindInstancer(&sceneDelegate->GetRenderIndex(), Base::GetInstancerId()));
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
    motion.primvars = switches.primvars;
    motion.displacement = switches.displacement;
    /* Also when switched off by an instancer, whose edits dirty no primvars of the prototype: they
     * would keep their motion steps. */
    if (motion.primvars != _motion.primvars) {
      *dirtyBits |= HdChangeTracker::DirtyPrimvar;
    }
    if (switches.blur != _useMotionBlur || motion != _motion) {
      _useMotionBlur = switches.blur;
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
    if (const HdCyclesInstancer *const instancer = FindInstancer(&sceneDelegate->GetRenderIndex(),
                                                                 Base::GetInstancerId()))
    {
      /* One value per instance on native instances: the instances move at the same motion
       * steps, so the most any of them asks for. */
      for (const VtValue &value :
           instancer->ReadInstanceSetting(id, TfToken("karma:object:instance_samples")))
      {
        _motion.instanceSamples = std::max(_motion.instanceSamples,
                                           VtValue::Cast<int>(value).GetWithDefault(0));
      }
    }

    _geomTransform = GfMatrix4d(1.0);
    _geomTransformMotion.clear();
    if (auto matrixDs = HdXformSchema::GetFromParent(primDs).GetMatrix()) {
      _geomTransform = matrixDs->GetTypedValue(0.0f);

      // Motion blur: transforms at the motion steps, rendered at the center one
      const std::vector<float> motionTimes = GetObjectMotionTimes(matrixDs);
      if (MovesOver(matrixDs, motionTimes)) {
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
    /* Values only of the instance primvars SetInstancePrimvars can use: the Object Info color and
     * alpha, the names the shaders read (a superset: aliases are not checked), and Karma's fake
     * caustics, which decide whether shaders read theirs. */
    const auto wanted = [&](const TfToken &name) {
      static const TfToken Cd("Cd");
      return name == HdTokens->displayColor || name == Cd || name == HdTokens->displayOpacity ||
             TfStringStartsWith(name.GetString(), "karma:object:fakecaustics") ||
             !RequestedPrimvarNames(
                  _geom, lock.scene, [](const TfToken &) { return false; }, name, ATTR_STD_NONE)
                  .empty();
    };
    /* Hidden bake inputs need individual objects, still invisible to all rays. Other hidden
     * instancers can skip even their local transforms when an ancestor is invisible. */
    const bool baking = !session->GetBakeObject().empty();
    _instancerVisible = !baking || !instancer || instancer->IsVisible();
    const bool skipHidden = !_instancerVisible &&
                            (!_geom->is_mesh() ||
                             !NeedsHiddenBakeInstances(
                                 &sceneDelegate->GetRenderIndex(), session->GetBake(), id));
    /* Instance primvars blur like the prim's own, at the motion steps of its points. */
    std::vector<float> primvarTimes;
    if (_motion.primvars && lock.scene->integrator->get_motion_blur()) {
      /* Gaussian splats have "positions", see SetPositions(). */
      static const TfToken splatPositions("positions");
      const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(primDs);
      const TfToken &name = primvars.GetPrimvar(HdTokens->points) ? HdTokens->points :
                                                                    splatPositions;
      primvarTimes = GetObjectMotionTimes(primvars.GetPrimvar(name).GetPrimvarValue(), true);
    }
    const auto computeTransforms = [&] {
      if (skipHidden) {
        stepTransforms = {VtMatrix4dArray()};
      }
      else if (instancer) {
        stepTransforms = instancer->ComputeInstanceTransforms(
            id,
            GetObjectMotionTimes(HdXformSchema::GetFromParent(primDs).GetMatrix()),
            instancePrimvarsDirty ? &instancePrimvars : nullptr,
            wanted,
            !_instancerVisible,
            primvarTimes);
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
            if (pv.elements.empty() || pv.constant || IsUnsupportedKarmaSetting(pv.name)) {
              return true;
            }
            /* Object settings and categories: one value for all instances. The instances of a
             * point instancer share one list of categories (no comparison of tokens). */
            return pv.elements.size() == numInstances &&
                   std::all_of(pv.elements.begin(),
                               pv.elements.end(),
                               [&](const VtValue &value) { return value == pv.elements.front(); });
          });
      _settings = HdCyclesObjectSettings(
          id, HdPrimvarsSchema::GetFromParent(primDs), instancePrimvars);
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
     * renders only. Instances that differ in these settings are no array already. */
    const auto usesCulling = [&] {
      static const TfToken cameraCull("cycles:object:use_camera_cull");
      static const TfToken distanceCull("cycles:object:use_distance_cull");
      return session->CanCull(
          VtValue::Cast<bool>(_settings.Get(cameraCull)).GetWithDefault(false),
          VtValue::Cast<bool>(_settings.Get(distanceCull)).GetWithDefault(false));
    };
    const bool useArray = instancer && numInstances > 0 && _instancePrimvarsAllowArray &&
                          stepTransforms.size() == 1 && _geomTransformMotion.empty() &&
                          !HdLightSchema::GetFromParent(primDs).GetContainer() &&
                          !baking && !hasVolume() && !usesCulling() &&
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
      SetInstancePrimvars(lock.scene, primDs, instancePrimvars);
      /* Light linking categories of the instances, from their instancers. */
      const std::vector<VtValue> *categories = nullptr;
      for (const HdCyclesInstancer::Primvar &pv : instancePrimvars) {
        if (pv.name == HdCyclesInstancer::CategoriesPrimvar()) {
          categories = &pv.elements;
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
    ApplyObjectSettings(session, id, IsDrawn(), _settings, _instances);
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
    using Style = HdCyclesSession::DisplacementStyle;
    const VtValue value = ReadPrimvar(primvars, TfToken("karma:object:truedisplace"));
    const int ordinal = value.GetWithDefault(-1);
    Style style = ordinal >= 0 && ordinal <= 3 ? static_cast<Style>(ordinal) : Style::Material;
    if (HdLightSchema::GetFromParent(primDs).GetContainer()) {
      map.clear();
      style = Style::Material;
    }
    const float threshold = VtValue::Cast<float>(
                                ReadPrimvar(primvars, TfToken("karma:object:stencilthresh")))
                                .GetWithDefault(0.0f);
    array<Node *> shaders = _geom->get_used_shaders();
    bool changed = false;
    for (Node *&node : shaders) {
      Shader *const shader = session->StencilShader(
          static_cast<Shader *>(node), map, threshold, style);
      if (shader != node) {
        node = shader;
        shader->tag_used(lock.scene);
        changed = true;
      }
    }
    if (changed) {
      /* A switch to bump or disabled no longer reports true displacement in Populate().
       * Restore the original points and normals before replacing the displaced shader. */
      if (_geom->has_true_displacement()) {
        *dirtyBits |= HdChangeTracker::DirtyTopology | HdChangeTracker::DirtyPoints |
                      HdChangeTracker::DirtyNormals | HdChangeTracker::DirtyPrimvar;
      }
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

  /* The primvars blur at the motion steps of the points, which can have changed. */
  if (_motion.primvars && (*dirtyBits & HdChangeTracker::DirtyPoints)) {
    *dirtyBits |= HdChangeTracker::DirtyPrimvar;
  }

  // Must happen after material ID update, so that attribute decisions can be made
  // based on it (e.g. check whether an attribute is actually needed)
  bool rebuild = false;
  const uint motionSteps = _geom->get_motion_steps();
  const bool motionBlur = _geom->has_motion_blur();
  /* Isolated: while a parallel loop waits, this thread must not run another prim's sync, which
   * would wait for the scene lock this one holds. */
  isolate_task([&] { Populate(sceneDelegate, *dirtyBits, rebuild); });
  /* A refit keeps the time steps the BVH was built with, and their buffers that changing the
   * motion steps freed. Compared by value: new positions tag every socket as modified
   * (Geometry::tag_position_modified). */
  rebuild |= _geom->get_motion_steps() != motionSteps || _geom->has_motion_blur() != motionBlur;

  if (_light.Sync(static_cast<HdCyclesSession *>(renderParam),
                  lock.scene,
                  sceneDelegate,
                  id,
                  primDs,
                  _geom,
                  _instances,
                  _settings))
  {
    ApplyObjectSettings(session, id, IsDrawn(), _settings, _instances);
  }

  bool reused = false;
  if constexpr (std::is_same_v<CyclesBase, Mesh>) {
    static const bool share = TfGetenvBool("HD_CYCLES_SHARE_PROTOTYPES", false);
    /* Every participant must independently prevent static BVH transform baking, even
     * when every other rprim disappears. Accept only the default or one resolved direct
     * binding, never a missing material or a derived stencil/style shader. Node::equals
     * compares used_shaders by pointer, including the order of the slots. */
    const auto shareableSurface = [&]() {
      const auto &used = _geom->get_used_shaders();
      if (used.size() != 1) {
        return false;
      }
      if (Base::GetMaterialId().IsEmpty()) {
        return used[0] == lock.scene->default_surface;
      }
      const HdCyclesMaterial *material = FindMaterial(sceneDelegate->GetRenderIndex(),
                                                      Base::GetMaterialId());
      const Shader *shader = material ? material->GetCyclesShader() : nullptr;
      /* Preview surfaces default to DISPLACE_BOTH even without a displacement
       * connection. The mesh's has_true_displacement() checks both conditions. */
      return shader && used[0] == shader && !shader->has_volume_connected;
    };
    if (share && !session->keep_nodes && !Base::GetInstancerId().IsEmpty() &&
        (_instances.size() > 1 || (!_instances.empty() && _instances[0]->is_instance_array())) &&
        _noMotionSteps && _geomTransformMotion.empty() && !_geom->get_motion_steps() &&
        !_geom->transform_applied && _geom->num_triangles() && _geom->num_verts() &&
        _geom->get_subdivision_type() == Mesh::SUBDIVISION_NONE &&
        _geom->subd_attributes.attributes.empty() && !_geom->has_true_displacement() &&
        shareableSurface() &&
        !HdLightSchema::GetFromParent(primDs).GetContainer() &&
        session->GetBakeObject().empty() && session->GetMaterialOverride().empty() &&
        std::all_of(_instances.begin(), _instances.end(), [](const Object *object) {
          return object->get_motion().empty();
        }))
    {
      for (const auto &entry : session->prototypeUsers) {
        Mesh *const mesh = static_cast<Mesh *>(entry.first);
        if (!SamePrototypeMesh(*_geom, *mesh)) {
          continue;
        }
        for (Object *instance : _instances) {
          instance->set_geometry(mesh);
        }
        session->DeleteNode(_geom);
        _geom = mesh;
        reused = true;
        LOG_INFO << "hdCycles: shared prototype mesh " << id << " with " << mesh->name.c_str();
        break;
      }
      auto &users = session->prototypeUsers[_geom];
      users.insert(id);
      _geom->name = users.begin()->GetString();
    }
  }

  if (!reused && (_geom->is_modified() || rebuild)) {
    /* A refit keeps the node layout of the last build, which gets worse as the points move
     * further from it: rebuild after max_refit_streak refits for new points. Only a dynamic BVH
     * refits. The rebuild also reallocates the device arrays of all geometry of this type.
     * Final renders always rebuild: they trace for longer than the build takes, and their Embree
     * BVH reads the position buffers of the geometry (BVHParams::copy_mesh_buffers).
     * An OptiX BVH has no triangles for points that are not finite: a refit cannot add them.
     * shortcut: curves and points always rebuild; refit them if moving ones update slowly. */
    constexpr int max_refit_streak = 16;
    if (_geom->position_is_modified() || _geom->radius_is_modified()) {
      const bool canRefit = lock.scene->params.bvh_type == BVH_TYPE_DYNAMIC &&
                            !lock.scene->params.background && _geom->is_mesh();
      const bool finite = canRefit && HasFinitePositions(*_geom);
      rebuild |= !finite || !_finitePoints || ++_refitStreak > max_refit_streak;
      _finitePoints = finite;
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
  if (_instances.empty()) {
    return; /* Not synced yet: there is no session either. */
  }
  ApplyObjectVisibility(_session, Base::GetId(), IsDrawn(), _settings, _instances);
  for (Object *instance : _instances) {
    instance->tag_update(scene);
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
        assert(pv.values.size() == numInstances * pv.width * pv.steps);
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
        colors.resize(numInstances);
        for (size_t i = 0; i < numInstances; ++i) {
          const float *const value = &color->values[i * color->steps * 3];
          colors[i] = make_float3(value[0], value[1], value[2]);
        }
      }
      else {
        instance->set_color(make_float3(0.8f, 0.8f, 0.8f));
      }
    }
    if (!ownAlpha) {
      if (alpha && alpha->width == 1) {
        alphas.resize(numInstances);
        for (size_t i = 0; i < numInstances; ++i) {
          alphas[i] = alpha->values[i * alpha->steps];
        }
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
      attribute.steps = int(pv->steps);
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
      const float *const value = (color && color->width == 3) ?
                                     &color->values[i * color->steps * 3] :
                                     nullptr;
      instance->set_color(value ? make_float3(value[0], value[1], value[2]) :
                                  make_float3(0.8f, 0.8f, 0.8f));
    }
    if (!ownAlpha) {
      instance->set_alpha((alpha && alpha->width == 1) ? alpha->values[i * alpha->steps] : 1.0f);
    }

    /* Keep the instanceId, the primId and the fake caustics state (ApplyObjectSettings). */
    instance->attributes.erase(std::remove_if(instance->attributes.begin() + 2,
                                              instance->attributes.end(),
                                              [](const ParamValue &attribute) {
                                                return attribute.name() !=
                                                       KarmaFakeCaustics::objectAttribute;
                                              }),
                               instance->attributes.end());
    for (const auto &[name, pv] : attributes) {
      SetObjectAttribute(
          instance, name, pv->width, &pv->values[i * pv->width * pv->steps], int(pv->steps));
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
                                                             const bool dropExtraValues,
                                                             const std::vector<VtValue> &steps)
{
  /* ApplyPrimvars writes nothing for other sizes. */
  const size_t size = Attribute::element_size(_geom, elem, attributes.prim);
  const bool fits = value.GetArraySize() == size ||
                    (dropExtraValues && value.GetArraySize() > size);
  if (fits) {
    _newPrimvarAttributes.emplace_back(name, std);
  }

  /* Normals have readers of their own, without motion. */
  const HdType type = HdGetValueTupleType(value).type;
  const bool motion = fits && !steps.empty() && std != ATTR_STD_VERTEX_NORMAL &&
                      std::ranges::all_of(steps, [&](const VtValue &step) {
                        return HdGetValueTupleType(step).type == type &&
                               step.GetArraySize() == value.GetArraySize();
                      });
  /* Another number of steps is a new attribute, so that the attribute map is built again. */
  if (const Attribute *const previous = attributes.find(name);
      previous && previous->num_motion_steps() != (motion ? int(steps.size()) : 1))
  {
    attributes.remove(name);
  }
  ApplyPrimvars(attributes, name, value, elem, std, dropExtraValues);

  Attribute *const attr = motion ? attributes.find(name) : nullptr;
  if (!attr) {
    return;
  }
  attr->add_motion(_geom);
  for (int step = 0; step < int(steps.size()); ++step) {
    const int attrStep = attr->time_step_to_attr_step(step, int(steps.size()));
    if (attrStep != 0) {
      std::memcpy(attr->data_for_write(attrStep),
                  HdGetValueData(steps[step]),
                  attr->size * attr->data_sizeof());
    }
  }
}

template<typename Base, typename CyclesBase>
std::vector<VtValue> HdCyclesGeometry<Base, CyclesBase>::ReadPrimvarSteps(
    const HdPrimvarsSchema &primvars, const TfToken &name) const
{
  std::vector<VtValue> steps;
  if (!_motion.primvars || _positionTimes.size() != _geom->get_motion_steps()) {
    return steps;
  }
  const HdSampledDataSourceHandle ds = primvars.GetPrimvar(name).GetFlattenedPrimvarValue();
  if (MovesOver(ds, _positionTimes)) {
    for (const float time : _positionTimes) {
      steps.push_back(PrimvarAsFloats(ds->GetValue(time)));
      if (steps.back().IsEmpty() || steps.back().GetArraySize() != steps.front().GetArraySize()) {
        return {}; /* No numbers, or a changing topology. */
      }
    }
  }
  return steps;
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
  _positionTimes = GetObjectMotionTimes(pointsDs, true);
  std::vector<VtVec3fArray> motionPoints;
  if (MovesOver(pointsDs, _positionTimes)) {
    for (const float time : _positionTimes) {
      const VtValue stepValue = pointsDs->GetValue(time);
      if (!stepValue.IsHolding<VtVec3fArray>() || stepValue.GetArraySize() != points.size()) {
        motionPoints.clear(); /* Changing topology. */
        break;
      }
      motionPoints.push_back(remap ? remap(stepValue.UncheckedGet<VtVec3fArray>()) :
                                     stepValue.UncheckedGet<VtVec3fArray>());
    }
  }

  const bool motionBlur = _session->session->scene->integrator->get_motion_blur();
  if constexpr (std::is_same_v<CyclesBase, Mesh>) {
    /* The offsets can differ over the shutter without moving points: animated primvars, a texture
     * in world space on a moving object. */
    const bool motionDisplacement = motionBlur && _motion.displacement &&
                                    _positionTimes.size() > 1 && _geom->has_true_displacement();
    _geom->set_motion_displacement(motionDisplacement);
    if (motionDisplacement && motionPoints.empty()) {
      motionPoints.assign(_positionTimes.size(), points);
    }
  }

  /* Like Blender, the motion pass only needs the positions, motion blur also the motion BVH.
   * Primvars that blur have the same steps, also when the positions do not move. */
  _geom->set_use_motion_blur(!motionPoints.empty() && motionBlur);
  _geom->set_motion_steps(uint(motionBlur && _motion.primvars ? _positionTimes.size() :
                                                                motionPoints.size()));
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
  static_cast<HdCyclesSession *>(renderParam)->SetHideOnMaterialOverride(Base::GetId(), false);
  static_cast<HdCyclesSession *>(renderParam)->materialUsers.Remove(Base::GetId());
  _light.Finalize(static_cast<HdCyclesSession *>(renderParam), keep_nodes);

  if (!keep_nodes) {
    HdCyclesSession *const session = static_cast<HdCyclesSession *>(renderParam);
    for (Object *instance : _instances) {
      session->DeleteNode(instance);
    }
    if (!ReleasePrototype(session, _geom, Base::GetId())) {
      session->DeleteNode(_geom);
    }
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
  // Pass Index of the object, like in Blender (ApplyObjectSettings)
  if (index > 0) {
    instance->set_pass_id(_instances[0]->get_pass_id());
  }

  // Cryptomatte object and asset names: the prim and its parent
  instance->name = _geom->name;
  instance->set_asset_name(index > 0 ? _instances[0]->get_asset_name() :
                                       ustring(Base::GetId().GetParentPath().GetString()));
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
