/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/array.h>
#include <pxr/base/vt/value.h>
#include <pxr/imaging/hd/instancer.h>
#include <pxr/imaging/hd/sceneIndex.h>

#include <functional>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesSceneIndexObserver;

class HdCyclesInstancer final : public PXR_NS::HdInstancer {
 public:
  /* Per-instance primvar, `width` (1 to 4) floats per instance (0 when not numeric). Object
   * settings ("cycles:object:*") also keep their value of each instance, of any type, in
   * `elements` (empty where an instance has none). A `constant` setting keeps one element for
   * all instances, so it costs no memory per instance. */
  struct Primvar {
    PXR_NS::TfToken name;
    size_t width;
    std::vector<float> values;
    std::vector<PXR_NS::VtValue> elements;
    bool constant = false;
    /* Each instance has `width` numbers at every one of these motion steps, the center first. */
    size_t steps = 1;

    /* Element of instance `i`, empty when it has none. */
    const PXR_NS::VtValue &Element(size_t i) const;
  };

  /* Pseudo primvar with the light linking categories (HdsiLightLinkingSceneIndex) of each
   * instance, as VtArray<TfToken> elements: those of the native instance, or those of the point
   * instancer for all of its instances. */
  static const PXR_NS::TfToken &CategoriesPrimvar();

  HdCyclesInstancer(PXR_NS::HdSceneDelegate *delegate, const PXR_NS::SdfPath &instancerId);
  /* An instancer of the scene index observer (`instancers`): no scene delegate, it reads the
   * observer's scene index and finds its parent instancers there. */
  HdCyclesInstancer(const HdCyclesSceneIndexObserver *observer,
                    const PXR_NS::SdfPath &instancerId);
  ~HdCyclesInstancer() override;

  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            PXR_NS::HdRenderParam *renderParam,
            PXR_NS::HdDirtyBits *dirtyBits) override;

  /* Whether this and all parent instancers are visible. */
  bool IsVisible() const;

  /* Whether the visibility in the scene index is no longer the one of the last Sync(). */
  bool IsVisibilityModified() const;

  /* Transforms of the instances of a prototype, through all parent instancers: at each of the
   * motion `times` when the instances move over the shutter, else only at the current frame.
   * No instances when one of these instancers is invisible, unless `evenInvisible`.
   * With `primvars`, also the per-instance primvars of all these instancers, in the same instance
   * order: values only of the names `wanted` accepts (all without it), read from the scene index
   * now, so unused primvars cost no memory. Those that move over `primvarTimes` (all with the
   * same number of values) have a value at each of these times. */
  std::vector<PXR_NS::VtMatrix4dArray> ComputeInstanceTransforms(
      const PXR_NS::SdfPath &prototypeId,
      const std::vector<float> &times,
      std::vector<Primvar> *primvars = nullptr,
      const std::function<bool(const PXR_NS::TfToken &)> &wanted = nullptr,
      bool evenInvisible = false,
      const std::vector<float> &primvarTimes = {});

  /* Values of an object setting for the instances of a prototype, from the nearest instancer that
   * has it: one value of a constant setting, else one per instance. Empty without any. */
  std::vector<PXR_NS::VtValue> ReadInstanceSetting(const PXR_NS::SdfPath &prototypeId,
                                                   const PXR_NS::TfToken &name) const;

 private:
  /* Instancer transform and instance transform primvars at one time. */
  struct Sample {
    PXR_NS::GfMatrix4d xform = PXR_NS::GfMatrix4d(1.0);
    PXR_NS::VtVec3fArray translate;
    PXR_NS::VtVec4fArray rotate;
    PXR_NS::VtVec3fArray scale;
    PXR_NS::VtMatrix4dArray instanceTransform;
  };

  void SyncPrimvars();
  bool ReadVisibility() const;

  /* The scene index the instancer reads: the render index's, else the observer's. */
  const PXR_NS::HdSceneIndexBase *GetSceneIndex() const;
  /* The instancer `id` of the same owner (render index or observer). */
  HdCyclesInstancer *FindInstancer(const PXR_NS::SdfPath &id) const;
  /* The instancer that instances this one. */
  HdCyclesInstancer *FindParentInstancer(const PXR_NS::HdSceneIndexPrim &prim) const;

  /* Samples at the motion times when anything moves over the shutter, else at the current
   * frame. Sampled when first needed after a sync, or for other motion times or frame rate. */
  const std::vector<Sample> &GetSamples(const std::vector<float> &times);

  const HdCyclesSceneIndexObserver *_observer = nullptr;
  bool _visible = true;
  bool _warnedSharedGeometry = false;
  std::vector<float> _sampleTimes;
  double _sampleFps = 0.0;
  std::vector<Sample> _samples;
  /* Names of the instance primvars, object settings with their `elements`; no values. */
  std::vector<Primvar> _primvars;
  /* Light linking categories of all instances (point instancers). */
  PXR_NS::VtArray<PXR_NS::TfToken> _categories;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
