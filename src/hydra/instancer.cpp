/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/instancer.h"
#include "hydra/object_settings.h"
#include "hydra/si_observer.h"
#include "hydra/util.h"
#include "util/log.h"

#include <pxr/base/gf/quatd.h>
#include <pxr/base/gf/quatf.h>
#include <pxr/base/gf/quath.h>
#include <pxr/base/tf/diagnostic.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/base/vt/traits.h>
#include <pxr/base/vt/typeHeaders.h> /* The element types VtVisitValue visits. */
#include <pxr/base/vt/visitValue.h>
#include <pxr/imaging/hd/categoriesSchema.h>
#include <pxr/imaging/hd/instanceCategoriesSchema.h>
#include <pxr/imaging/hd/instancedBySchema.h>
#include <pxr/imaging/hd/instancerTopologySchema.h>
#include <pxr/imaging/hd/primvarSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/sceneGlobalsSchema.h>
#include <pxr/imaging/hd/visibilitySchema.h>
#include <pxr/imaging/hd/xformSchema.h>

#include <algorithm>

HDCYCLES_NAMESPACE_OPEN_SCOPE

HdCyclesInstancer::HdCyclesInstancer(HdSceneDelegate *delegate, const SdfPath &instancerId)
    : HdInstancer(delegate, instancerId)
{
}

HdCyclesInstancer::HdCyclesInstancer(const HdCyclesSceneIndexObserver *observer,
                                     const SdfPath &instancerId)
    : HdInstancer(nullptr, instancerId), _observer(observer)
{
}

HdCyclesInstancer::~HdCyclesInstancer() = default;

const HdSceneIndexBase *HdCyclesInstancer::GetSceneIndex() const
{
  return _observer ? _observer->GetSceneIndex() :
                     get_pointer(GetDelegate()->GetRenderIndex().GetTerminalSceneIndex());
}

HdCyclesInstancer *HdCyclesInstancer::FindInstancer(const SdfPath &id) const
{
  return _observer ?
             _observer->FindInstancer(id) :
             static_cast<HdCyclesInstancer *>(GetDelegate()->GetRenderIndex().GetInstancer(id));
}

HdCyclesInstancer *HdCyclesInstancer::FindParentInstancer(const HdSceneIndexPrim &prim) const
{
  HdInstancedBySchema instancedBy = HdInstancedBySchema::GetFromParent(prim.dataSource);
  SdfPath parentId;
  if (auto pathsDs = instancedBy.GetPaths()) {
    const VtArray<SdfPath> parentPaths = pathsDs->GetTypedValue(0.0f);
    if (!parentPaths.empty()) {
      parentId = parentPaths.front();
    }
  }
  if (parentId.IsEmpty()) {
    parentId = GetParentId();
  }
  return parentId.IsEmpty() ? nullptr : FindInstancer(parentId);
}

std::vector<VtValue> HdCyclesInstancer::ReadInstanceSetting(const SdfPath &prototypeId,
                                                            const TfToken &name) const
{
  const HdSceneIndexBase *const sceneIndex = GetSceneIndex();
  const HdSceneIndexPrim prim = sceneIndex ? sceneIndex->GetPrim(GetId()) : HdSceneIndexPrim();
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  const VtValue value = ReadPrimvar(primvars, name);
  std::vector<VtValue> values;
  if (!value.IsEmpty()) {
    VtVisitValue(value, [&](const auto &held) {
      if constexpr (!VtIsArray<std::decay_t<decltype(held)>>::value) {
        values.emplace_back(held);
      }
      else if (ReadPrimvarInterpolation(primvars, name) != HdInterpolationInstance) {
        values.assign(held.begin(), held.end());
      }
      else if (HdInstancerTopologySchema topology = HdInstancerTopologySchema::GetFromParent(
                   prim.dataSource))
      {
        for (const int index : topology.ComputeInstanceIndicesForProto(prototypeId)) {
          if (size_t(index) < held.size()) {
            values.emplace_back(held[index]);
          }
        }
      }
    });
  }
  if (values.empty()) {
    if (const HdCyclesInstancer *const parent = FindParentInstancer(prim)) {
      return parent->ReadInstanceSetting(GetId(), name);
    }
  }
  return values;
}

bool HdCyclesInstancer::ReadVisibility() const
{
  const HdSceneIndexBase *const sceneIndex = GetSceneIndex();
  const HdBoolDataSourceHandle visibility =
      sceneIndex ? HdVisibilitySchema::GetFromParent(sceneIndex->GetPrim(GetId()).dataSource)
                       .GetVisibility() :
                   nullptr;
  return !visibility || visibility->GetTypedValue(0.0f);
}

bool HdCyclesInstancer::IsVisible() const
{
  if (!_visible) {
    return false;
  }
  const HdSceneIndexBase *const sceneIndex = GetSceneIndex();
  const HdCyclesInstancer *const parent = FindParentInstancer(
      sceneIndex ? sceneIndex->GetPrim(GetId()) : HdSceneIndexPrim());
  return !parent || parent->IsVisible();
}

bool HdCyclesInstancer::IsVisibilityModified() const
{
  return ReadVisibility() != _visible;
}

const TfToken &HdCyclesInstancer::CategoriesPrimvar()
{
  static const TfToken name("__categories");
  return name;
}

void HdCyclesInstancer::Sync(HdSceneDelegate *sceneDelegate,
                             HdRenderParam * /*renderParam*/,
                             HdDirtyBits *dirtyBits)
{
  /* The observer's instancers find their parent through instancedBy (ComputeInstanceTransforms)
   * and their edits reach their prims through the observer. */
  if (sceneDelegate) {
    _UpdateInstancer(sceneDelegate, dirtyBits);
  }

  _visible = ReadVisibility();

  /* Sampled again for the prototypes, the transform or the instance transforms changed. */
  _samples.clear();

  if (HdChangeTracker::IsAnyPrimvarDirty(*dirtyBits, GetId()) ||
      (*dirtyBits & HdChangeTracker::DirtyCategories))
  {
    SyncPrimvars();
  }
}

const std::vector<HdCyclesInstancer::Sample> &HdCyclesInstancer::GetSamples(
    const std::vector<float> &times)
{
  /* Velocities move the instances by the frame rate, which changes without syncing instancers. */
  double fps = 0.0;
  const HdSceneIndexBase *const sceneIndex = GetSceneIndex();
  /* What HdSceneGlobalsSchema::GetFromSceneIndex reads. */
  if (HdDoubleDataSourceHandle fpsDs =
          sceneIndex ?
              HdSceneGlobalsSchema::GetFromParent(
                  sceneIndex->GetPrim(HdSceneGlobalsSchema::GetDefaultPrimPath()).dataSource)
                  .GetTimeCodesPerSecond() :
              nullptr)
  {
    fps = fpsDs->GetTypedValue(0.0f);
  }
  if (!_samples.empty() && times == _sampleTimes && fps == _sampleFps) {
    return _samples;
  }
  _sampleTimes = times;
  _sampleFps = fps;
  _samples.clear();

  const HdSceneIndexPrim prim = sceneIndex ? sceneIndex->GetPrim(GetId()) : HdSceneIndexPrim();
  const HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);
  const HdMatrixDataSourceHandle matrixDs =
      HdXformSchema::GetFromParent(prim.dataSource).GetMatrix();
  auto primvarDs = [&](const TfToken &name) -> HdSampledDataSourceHandle {
    return primvars.GetPrimvar(name).GetPrimvarValue();
  };
  const HdSampledDataSourceHandle translateDs = primvarDs(HdInstancerTokens->instanceTranslations);
  const HdSampledDataSourceHandle rotateDs = primvarDs(HdInstancerTokens->instanceRotations);
  const HdSampledDataSourceHandle scaleDs = primvarDs(HdInstancerTokens->instanceScales);
  const HdSampledDataSourceHandle transformDs = primvarDs(HdInstancerTokens->instanceTransforms);

  /* Like the rprim transforms, only sampled over the shutter when something moves. The scene
   * index resolves velocities into time samples of the instance transforms. */
  bool moving = false;
  for (const HdSampledDataSourceHandle &ds :
       {HdSampledDataSourceHandle(matrixDs), translateDs, rotateDs, scaleDs, transformDs})
  {
    moving |= MovesOver(ds, times);
  }

  for (const float time : moving ? times : std::vector<float>{0.0f}) {
    Sample &sample = _samples.emplace_back();
    if (matrixDs) {
      sample.xform = matrixDs->GetTypedValue(time);
    }

    auto read_array = [&](const HdSampledDataSourceHandle &ds, auto &out) {
      using T = std::remove_reference_t<decltype(out)>;
      if (ds) {
        const VtValue v = ds->GetValue(time);
        if (v.IsHolding<T>()) {
          out = v.UncheckedGet<T>();
        }
      }
    };
    read_array(translateDs, sample.translate);
    read_array(scaleDs, sample.scale);
    read_array(transformDs, sample.instanceTransform);

    /* Accept different array types for quaternions. */
    if (rotateDs) {
      const VtValue v = rotateDs->GetValue(time);
      if (v.IsHolding<VtVec4fArray>()) {
        sample.rotate = v.UncheckedGet<VtVec4fArray>();
      }
      else if (v.IsHolding<VtQuatfArray>()) {
        const VtQuatfArray &src = v.UncheckedGet<VtQuatfArray>();
        sample.rotate.reserve(src.size());
        for (const GfQuatf &q : src) {
          const GfVec3f &im = q.GetImaginary();
          sample.rotate.push_back(GfVec4f(q.GetReal(), im[0], im[1], im[2]));
        }
      }
      else if (v.IsHolding<VtQuathArray>()) {
        const VtQuathArray &src = v.UncheckedGet<VtQuathArray>();
        sample.rotate.reserve(src.size());
        for (const GfQuath &q : src) {
          const GfVec3h &im = q.GetImaginary();
          sample.rotate.push_back(GfVec4f(q.GetReal(), im[0], im[1], im[2]));
        }
      }
    }
  }

  /* Instances can only be matched over the shutter while their number stays the same. */
  const Sample &center = _samples[_samples.size() / 2];
  for (const Sample &sample : _samples) {
    if (sample.translate.size() != center.translate.size() ||
        sample.rotate.size() != center.rotate.size() ||
        sample.scale.size() != center.scale.size() ||
        sample.instanceTransform.size() != center.instanceTransform.size())
    {
      _samples = {Sample(center)};
      break;
    }
  }
  return _samples;
}

void HdCyclesInstancer::SyncPrimvars()
{
  HdSceneDelegate *const sceneDelegate = GetDelegate();
  const SdfPath &id = GetId();
  const HdSceneIndexBase *const sceneIndex = GetSceneIndex();
  const HdSceneIndexPrim prim = sceneIndex ? sceneIndex->GetPrim(id) : HdSceneIndexPrim();
  HdPrimvarsSchema primvars = HdPrimvarsSchema::GetFromParent(prim.dataSource);

  /* Per-instance primvars for the prototypes' shaders. Constant ones need nothing here: UsdImaging
   * already passes them on to prototypes below a point instancer (not to others, for which
   * ComputeInstanceTransforms adds them), and turns the constant primvars of native instances into
   * instance primvars of their instancer. */
  _primvars.clear();
  std::string ignored;
  for (const TfToken &name : PrimvarNamesAtInterpolation(primvars, HdInterpolationInstance)) {
    if (TfStringStartsWith(name.GetString(), "hydra:")) {
      continue; /* Instance transforms. */
    }
    /* Values are read when a prototype needs them (ComputeInstanceTransforms). */
    Primvar &pv = _primvars.emplace_back(Primvar{name, 0, {}, {}});
    /* Object settings of native instances, like the light group: UsdImaging moves the constant
     * primvars of instanceable prims here. Kept with their own type, strings too. */
    if (HdCyclesObjectSettings::IsInstanceSetting(name)) {
      VtVisitValue(ReadPrimvar(primvars, name), [&](const auto &array) {
        if constexpr (VtIsArray<std::decay_t<decltype(array)>>::value) {
          pv.elements.assign(array.begin(), array.end());
        }
      });
      if (!_warnedSharedGeometry && !pv.elements.empty() &&
          HdCyclesObjectSettings::IsSharedGeometrySetting(name))
      {
        if (!ignored.empty()) {
          ignored += ", ";
        }
        ignored += name.GetString();
      }
    }
  }

  /* Native instances have scene paths. Report once for the group, even when the asset
   * contains many meshes or the instancer is synced again on every frame. */
  if (!ignored.empty()) {
    const auto topology = HdInstancerTopologySchema::GetFromParent(prim.dataSource);
    if (const auto locations = topology ? topology.GetInstanceLocations() : nullptr) {
      const auto paths = locations->GetTypedValue(0.0f);
      if (!paths.empty()) {
        const std::string message = TfStringPrintf(
            "Cycles ignores per-instance geometry settings (%s) on instanceable prims "
            "such as %s. Set them on the shared geometry inside the asset.",
            ignored.c_str(),
            paths.front().GetText());
        TF_WARN("%s", message.c_str());
        /* husk can suppress USD diagnostics. Also use the Cycles log as for mesh warnings. */
        LOG_WARNING << message;
        _warnedSharedGeometry = true;
      }
    }
  }

  /* Light linking categories: HdsiLightLinkingSceneIndex puts those of the instanced prims on
   * their instancer, per native instance or for all instances of a point instancer. */
  _categories = {};
  if (HdCategoriesSchema categories = HdCategoriesSchema::GetFromParent(prim.dataSource)) {
    _categories = categories.GetIncludedCategoryNames();
  }
  if (HdVectorDataSourceHandle instanceDs =
          HdInstanceCategoriesSchema::GetFromParent(prim.dataSource).GetCategoriesValues())
  {
    Primvar pv{CategoriesPrimvar(), 0, {}, std::vector<VtValue>(instanceDs->GetNumElements())};
    for (size_t i = 0; i < pv.elements.size(); ++i) {
      VtArray<TfToken> names;
      if (HdCategoriesSchema categories{HdContainerDataSource::Cast(instanceDs->GetElement(i))}) {
        names = categories.GetIncludedCategoryNames();
      }
      /* Instances also belong to the categories of the instancer itself. */
      for (const TfToken &name : _categories) {
        names.push_back(name);
      }
      pv.elements[i] = VtValue(std::move(names));
    }
    if (!pv.elements.empty()) {
      _primvars.push_back(std::move(pv));
      _categories = {}; /* Now in the elements. */
    }
  }

  if (sceneDelegate) {
    sceneDelegate->GetRenderIndex().GetChangeTracker().MarkInstancerClean(id);
  }
}

const VtValue &HdCyclesInstancer::Primvar::Element(const size_t i) const
{
  static const VtValue empty;
  const size_t index = constant ? 0 : i;
  return index < elements.size() ? elements[index] : empty;
}

/* Primvars of nested instances, at index `outer * numInner + inner` like the transforms. The inner
 * instancer's primvar wins over an outer one of the same name, like Karma. */
static std::vector<HdCyclesInstancer::Primvar> ComposeNested(
    std::vector<HdCyclesInstancer::Primvar> inner,
    const std::vector<HdCyclesInstancer::Primvar> &outer,
    const size_t numOuter,
    const size_t numInner)
{
  const size_t numOwn = inner.size();
  for (HdCyclesInstancer::Primvar &pv : inner) {
    const auto repeat = [&](auto &own) {
      std::remove_reference_t<decltype(own)> values;
      values.reserve(numOuter * own.size());
      for (size_t p = 0; p < numOuter; ++p) {
        values.insert(values.end(), own.begin(), own.end());
      }
      own = std::move(values);
    };
    repeat(pv.values);
    if (!pv.constant) {
      repeat(pv.elements);
    }
  }
  for (const HdCyclesInstancer::Primvar &pv : outer) {
    const auto match = std::find_if(inner.begin(), inner.begin() + numOwn, [&](const auto &own) {
      return own.name == pv.name;
    });
    if (match != inner.begin() + numOwn) {
      /* Instances belong to the light linking categories of all their instancers. */
      if (pv.name == HdCyclesInstancer::CategoriesPrimvar()) {
        static const VtArray<TfToken> none;
        const auto tokens = [](const VtValue &value) -> const VtArray<TfToken> & {
          return value.IsHolding<VtArray<TfToken>>() ? value.UncheckedGet<VtArray<TfToken>>() :
                                                       none;
        };
        /* Merged once per outer instance and inner list, which all instances of an inner point
         * instancer share, so they keep sharing one buffer. The keys are buffers of inner
         * elements not replaced yet, all alive since the loop started. */
        VtValue merged;
        size_t mergedOuter = pv.elements.size(); /* None yet. */
        const TfToken *mergedData = nullptr;
        size_t mergedSize = 0;
        for (size_t i = 0; i < match->elements.size() && i / numInner < pv.elements.size(); ++i) {
          const VtArray<TfToken> &more = tokens(pv.elements[i / numInner]);
          if (more.empty()) {
            continue;
          }
          const VtArray<TfToken> &own = tokens(match->elements[i]);
          if (i / numInner != mergedOuter || own.cdata() != mergedData || own.size() != mergedSize)
          {
            mergedOuter = i / numInner;
            mergedData = own.cdata();
            mergedSize = own.size();
            VtArray<TfToken> categories = own;
            for (const TfToken &category : more) {
              categories.push_back(category);
            }
            merged = VtValue(std::move(categories));
          }
          match->elements[i] = merged;
        }
      }
      else if (!match->constant) {
        /* An inner instance without a value (an array shorter than the points) has the one of its
         * outer instance. */
        for (size_t i = 0; i < match->elements.size(); ++i) {
          if (match->elements[i].IsEmpty()) {
            match->elements[i] = pv.Element(i / numInner);
          }
        }
      }
      continue;
    }
    if (pv.constant) {
      inner.push_back(pv);
      continue;
    }
    inner.push_back({pv.name, pv.width, {}, {}, false, pv.steps});
    HdCyclesInstancer::Primvar &composed = inner.back();
    const size_t size = pv.width * pv.steps;
    for (size_t p = 0; p < numOuter; ++p) {
      for (size_t l = 0; l < numInner; ++l) {
        composed.values.insert(composed.values.end(),
                               pv.values.begin() + p * size,
                               pv.values.begin() + (p + 1) * size);
        if (!pv.elements.empty()) {
          composed.elements.push_back(pv.elements[p]);
        }
      }
    }
  }
  return inner;
}

std::vector<VtMatrix4dArray> HdCyclesInstancer::ComputeInstanceTransforms(
    const SdfPath &prototypeId,
    const std::vector<float> &times,
    std::vector<Primvar> *primvars,
    const std::function<bool(const TfToken &)> &wanted,
    const bool evenInvisible,
    const std::vector<float> &primvarTimes)
{
  const SdfPath &id = GetId();
  const HdSceneIndexBase *const sceneIndex = GetSceneIndex();
  const HdSceneIndexPrim prim = sceneIndex ? sceneIndex->GetPrim(id) : HdSceneIndexPrim();

  /* An invisible instancer has no instances, like in Storm (HdStInstancer) and Karma: Hydra keeps
   * its visibility on the instancer, the prototypes do not inherit it. */
  if (!_visible && !evenInvisible) {
    return {VtMatrix4dArray()};
  }

  HdInstancerTopologySchema topology = HdInstancerTopologySchema::GetFromParent(prim.dataSource);
  const VtIntArray instanceIndices = topology ?
                                         topology.ComputeInstanceIndicesForProto(prototypeId) :
                                         VtIntArray();

  std::vector<VtMatrix4dArray> transforms;
  for (const Sample &sample : GetSamples(times)) {
    VtMatrix4dArray &stepTransforms = transforms.emplace_back();
    stepTransforms.reserve(instanceIndices.size());

    /* Hydra applies the instance transform, scale, rotation, translation and then the instancer
     * transform (see HdInstancer). Gf matrices multiply row vectors, so each one is prepended. */
    for (const int index : instanceIndices) {
      GfMatrix4d transform = sample.xform;

      if (index < sample.translate.size()) {
        GfMatrix4d translateMat(1);
        translateMat.SetTranslate(sample.translate[index]);
        transform = translateMat * transform;
      }

      if (index < sample.rotate.size()) {
        GfMatrix4d rotateMat(1);
        const GfVec4f &quat = sample.rotate[index];
        rotateMat.SetRotate(GfQuatd(quat[0], quat[1], quat[2], quat[3]));
        transform = rotateMat * transform;
      }

      if (index < sample.scale.size()) {
        GfMatrix4d scaleMat(1);
        scaleMat.SetScale(sample.scale[index]);
        transform = scaleMat * transform;
      }

      if (index < sample.instanceTransform.size()) {
        transform = sample.instanceTransform[index] * transform;
      }

      stepTransforms.push_back(transform);
    }
  }

  std::vector<Primvar> localPrimvars;
  if (primvars) {
    const HdPrimvarsSchema primvarsSchema = HdPrimvarsSchema::GetFromParent(prim.dataSource);
    /* The primvar as floats at the motion steps, the center first, else at the frame only. */
    const auto readSteps = [&](const TfToken &name) {
      std::vector<VtValue> steps;
      const HdSampledDataSourceHandle ds =
          primvarsSchema.GetPrimvar(name).GetFlattenedPrimvarValue();
      if (primvarTimes.size() > 1 && MovesOver(ds, primvarTimes)) {
        const size_t center = primvarTimes.size() / 2;
        steps.push_back(PrimvarAsFloats(ds->GetValue(primvarTimes[center])));
        for (size_t step = 0; step < primvarTimes.size(); ++step) {
          if (step != center) {
            steps.push_back(PrimvarAsFloats(ds->GetValue(primvarTimes[step])));
          }
        }
        if (!steps.front().IsEmpty() && std::ranges::all_of(steps, [&](const VtValue &value) {
              return HdGetValueTupleType(value) == HdGetValueTupleType(steps.front());
            }))
        {
          return steps;
        }
      }
      return std::vector<VtValue>{PrimvarAsFloats(ReadPrimvar(primvarsSchema, name))};
    };
    for (const Primvar &pv : _primvars) {
      /* shortcut: one value per instance (an elementSize above 1 reads the wrong values), upgrade
       * when per-instance array primvars are needed. */
      const std::vector<VtValue> steps = (!wanted || wanted(pv.name)) ? readSteps(pv.name) :
                                                                        std::vector<VtValue>(1);
      const VtValue &value = steps.front();
      const size_t width = value.IsEmpty() ? 0 :
                                             HdGetComponentCount(HdGetValueTupleType(value).type);
      const size_t size = width ? value.GetArraySize() * width : 0;
      std::vector<float> values(instanceIndices.size() * steps.size() * width, 0.0f);
      std::vector<VtValue> elements(pv.elements.empty() ? 0 : instanceIndices.size());
      for (size_t i = 0; i < instanceIndices.size(); ++i) {
        const size_t index = instanceIndices[i];
        if (width && (index + 1) * width <= size) {
          for (size_t step = 0; step < steps.size(); ++step) {
            std::copy_n(static_cast<const float *>(HdGetValueData(steps[step])) + index * width,
                        width,
                        &values[(i * steps.size() + step) * width]);
          }
        }
        if (index < pv.elements.size()) {
          elements[i] = pv.elements[index];
        }
      }
      if (width > 0 || !pv.elements.empty()) {
        localPrimvars.push_back(
            {pv.name, width, std::move(values), std::move(elements), false, steps.size()});
      }
    }
    const HdPrimvarsSchema prototypePrimvars = HdPrimvarsSchema::GetFromParent(
        sceneIndex ? sceneIndex->GetPrim(prototypeId).dataSource : nullptr);
    /* Constant object settings and shader primvars of a point instancer apply to all its
     * instances, as in Karma, also when the prototypes are elsewhere in the stage and do not
     * inherit them. */
    for (const TfToken &name :
         PrimvarNamesAtInterpolation(primvarsSchema, HdInterpolationConstant))
    {
      if (HdCyclesObjectSettings::IsInstanceSetting(name)) {
        if (VtValue value = ReadPrimvar(primvarsSchema, name); !value.IsEmpty()) {
          localPrimvars.push_back({name, 0, {}, {std::move(value)}, true});
        }
        continue;
      }
      /* Not those the prototype has (inherited or its own, which wins). Of Karma's own primvars
       * shaders read only the fake caustics. */
      if ((TfStringStartsWith(name.GetString(), "karma:") &&
           !TfStringStartsWith(name.GetString(), "karma:object:fakecaustics")) ||
          (wanted && !wanted(name)) ||
          prototypePrimvars.GetPrimvar(name))
      {
        continue;
      }
      const std::vector<VtValue> steps = readSteps(name);
      if (steps.front().GetArraySize() == 1) {
        const size_t width = HdGetComponentCount(HdGetValueTupleType(steps.front()).type);
        std::vector<float> values;
        values.reserve(instanceIndices.size() * steps.size() * width);
        for (size_t i = 0; i < instanceIndices.size(); ++i) {
          for (const VtValue &step : steps) {
            const float *const data = static_cast<const float *>(HdGetValueData(step));
            values.insert(values.end(), data, data + width);
          }
        }
        localPrimvars.push_back({name, width, std::move(values), {}, false, steps.size()});
      }
    }
    if (!_categories.empty()) {
      std::vector<VtValue> elements(instanceIndices.size(), VtValue(_categories));
      localPrimvars.push_back({CategoriesPrimvar(), 0, {}, std::move(elements)});
    }
  }

  /* Recurse into the parent instancer. */
  if (HdCyclesInstancer *const parentInstancer = FindParentInstancer(prim)) {
    std::vector<Primvar> parentPrimvars;
    const std::vector<VtMatrix4dArray> parentTransforms =
        parentInstancer->ComputeInstanceTransforms(
            id, times, primvars ? &parentPrimvars : nullptr, wanted, evenInvisible, primvarTimes);
    /* The inner (local) instance transform applies before the outer one. Either instancer can
     * have one step only, when it does not move. */
    std::vector<VtMatrix4dArray> resultTransforms(
        std::max(transforms.size(), parentTransforms.size()));
    for (size_t step = 0; step < resultTransforms.size(); ++step) {
      const VtMatrix4dArray &local = transforms[std::min(step, transforms.size() - 1)];
      for (const GfMatrix4d &parentTransform :
           parentTransforms[std::min(step, parentTransforms.size() - 1)])
      {
        for (const GfMatrix4d &localTransform : local) {
          resultTransforms[step].push_back(localTransform * parentTransform);
        }
      }
    }
    if (primvars) {
      *primvars = ComposeNested(std::move(localPrimvars),
                                parentPrimvars,
                                parentTransforms.front().size(),
                                instanceIndices.size());
    }
    return resultTransforms;
  }

  if (primvars) {
    *primvars = std::move(localPrimvars);
  }
  return transforms;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
