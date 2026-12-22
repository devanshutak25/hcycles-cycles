/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/render_pass_scene_index.h"

#include <algorithm>

#include <pxr/base/tf/stringUtils.h>
#include <pxr/imaging/hd/collectionSchema.h>
#include <pxr/imaging/hd/collectionsSchema.h>
#include <pxr/imaging/hd/overlayContainerDataSource.h>
#include <pxr/imaging/hd/primvarSchema.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneGlobalsSchema.h>
#include <pxr/imaging/hd/sceneIndexPrimView.h>
#include <pxr/imaging/hd/tokens.h>
#include <pxr/imaging/hd/visibilitySchema.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

const TfToken renderVisibilityToken("renderVisibility");
const TfToken cameraVisibilityToken("cameraVisibility");
const TfToken matteToken("matte");
const TfToken visibleCameraPrimvar("cycles:object:visible_camera");
const TfToken holdoutPrimvar("cycles:object:use_holdout");

/* Membership bits of a prim, cached per path. */
enum : uint8_t {
  RenderVisible = 1 << 0,
  CameraVisible = 1 << 1,
  Matte = 1 << 2,
};

bool IsGeometry(const TfToken &primType)
{
  return HdPrimTypeIsGprim(primType) || primType == HdPrimTypeTokens->particleField;
}

HdDataSourceBaseHandle ConstantBoolPrimvar(const bool value)
{
  return HdPrimvarSchema::Builder()
      .SetPrimvarValue(HdRetainedTypedSampledDataSource<bool>::New(value))
      .SetInterpolation(
          HdPrimvarSchema::BuildInterpolationDataSource(HdPrimvarSchemaTokens->constant))
      .Build();
}

}  // namespace

HdCyclesRenderPassSceneIndexRefPtr HdCyclesRenderPassSceneIndex::New(
    const HdSceneIndexBaseRefPtr &inputSceneIndex)
{
  return TfCreateRefPtr(new HdCyclesRenderPassSceneIndex(inputSceneIndex));
}

HdCyclesRenderPassSceneIndex::HdCyclesRenderPassSceneIndex(
    const HdSceneIndexBaseRefPtr &inputSceneIndex)
    : HdSingleInputFilteringSceneIndexBase(inputSceneIndex)
{
  UpdatePass();
}

HdSceneIndexPrim HdCyclesRenderPassSceneIndex::GetPrim(const SdfPath &primPath) const
{
  HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(primPath);
  if (!_evaluate || !prim.dataSource) {
    return prim;
  }
  const bool geometry = IsGeometry(prim.primType);
  if (!geometry && !HdPrimTypeIsLight(prim.primType)) {
    return prim;
  }
  /* Native instancing prototypes (UsdImagingNiPrototypePropagatingSceneIndex) are not at the
   * paths of their instances, which collections name: keep them as they are.
   * shortcut: instances inside instanceable prims ignore the pass, match their instance locations
   * (HdInstancerTopologySchema) per instance if passes need them. */
  static const SdfPath prototypesRoot("/UsdNiPropagatedPrototypes");
  if (primPath.HasPrefix(prototypesRoot)) {
    return prim;
  }
  const uint8_t membership = GetMembership(primPath);
  /* Immutable, so shared by all prims. */
  static const HdDataSourceBaseHandle hidden =
      HdVisibilitySchema::Builder()
          .SetVisibility(HdRetainedTypedSampledDataSource<bool>::New(false))
          .Build();
  static const HdDataSourceBaseHandle primvarFalse = ConstantBoolPrimvar(false);
  static const HdDataSourceBaseHandle primvarTrue = ConstantBoolPrimvar(true);

  TfToken names[2];
  HdDataSourceBaseHandle values[2];
  size_t count = 0;
  if (!(membership & RenderVisible)) {
    names[count] = HdVisibilitySchema::GetSchemaToken();
    values[count++] = hidden;
  }
  if (geometry) {
    TfToken primvarNames[2];
    HdDataSourceBaseHandle primvarValues[2];
    size_t primvarCount = 0;
    if (!(membership & CameraVisible)) {
      primvarNames[primvarCount] = visibleCameraPrimvar;
      primvarValues[primvarCount++] = primvarFalse;
    }
    if (membership & Matte) {
      primvarNames[primvarCount] = holdoutPrimvar;
      primvarValues[primvarCount++] = primvarTrue;
    }
    if (primvarCount) {
      names[count] = HdPrimvarsSchema::GetSchemaToken();
      values[count++] = HdRetainedContainerDataSource::New(
          primvarCount, primvarNames, primvarValues);
    }
  }
  if (count) {
    /* The pass wins over the prim's own settings. */
    prim.dataSource = HdOverlayContainerDataSource::New(
        HdRetainedContainerDataSource::New(count, names, values), prim.dataSource);
  }
  return prim;
}

uint8_t HdCyclesRenderPassSceneIndex::GetMembership(const SdfPath &primPath) const
{
  std::shared_ptr<const Collections> collections;
  unsigned int version;
  {
    const std::shared_lock<std::shared_mutex> lock(_membershipMutex);
    const auto it = _membership.find(primPath);
    if (it != _membership.end()) {
      return it->second;
    }
    collections = _collections;
    version = _membershipVersion;
  }
  const auto matches = [&](const Collection &collection) {
    return collection.evaluator->Match(primPath).GetValue();
  };
  uint8_t membership = 0;
  if (!collections->renderVisibility.evaluator || matches(collections->renderVisibility)) {
    membership |= RenderVisible;
  }
  if (!collections->cameraVisibility.evaluator || matches(collections->cameraVisibility)) {
    membership |= CameraVisible;
  }
  if (collections->matte.evaluator && matches(collections->matte)) {
    membership |= Matte;
  }
  const std::unique_lock<std::shared_mutex> lock(_membershipMutex);
  if (version == _membershipVersion) {
    _membership.emplace(primPath, membership);
  }
  return membership;
}

void HdCyclesRenderPassSceneIndex::ClearMembership()
{
  const std::unique_lock<std::shared_mutex> lock(_membershipMutex);
  _membership.clear();
  ++_membershipVersion;
}

SdfPathVector HdCyclesRenderPassSceneIndex::GetChildPrimPaths(const SdfPath &primPath) const
{
  return _GetInputSceneIndex()->GetChildPrimPaths(primPath);
}

void HdCyclesRenderPassSceneIndex::UpdatePass()
{
  const HdSceneIndexBaseRefPtr &input = _GetInputSceneIndex();
  SdfPath passPath;
  if (HdPathDataSourceHandle ds =
          HdSceneGlobalsSchema::GetFromSceneIndex(input).GetActiveRenderPassPrim())
  {
    passPath = ds->GetTypedValue(0.0f);
  }
  const HdCollectionsSchema collections = HdCollectionsSchema::GetFromParent(
      passPath.IsEmpty() ? nullptr : input->GetPrim(passPath).dataSource);
  const auto expression = [&](const TfToken &name) -> std::optional<SdfPathExpression> {
    if (HdPathExpressionDataSourceHandle ds =
            collections.GetCollection(name).GetMembershipExpression())
    {
      return ds->GetTypedValue(0.0f);
    }
    return std::nullopt;
  };
  const std::optional<SdfPathExpression> renderVisibility = expression(renderVisibilityToken);
  const std::optional<SdfPathExpression> cameraVisibility = expression(cameraVisibilityToken);
  const std::optional<SdfPathExpression> matte = expression(matteToken);

  if (passPath == _passPath && renderVisibility == _collections->renderVisibility.expression &&
      cameraVisibility == _collections->cameraVisibility.expression &&
      matte == _collections->matte.expression)
  {
    return;
  }
  const bool hadPass = !_passPath.IsEmpty();
  _passPath = passPath;

  /* Visibility collections hide what they leave out, an empty one everything; a missing or
   * everything collection needs no evaluation, nor a missing or empty matte collection. */
  const auto next = std::make_shared<Collections>();
  const auto update = [&](Collection &collection,
                          const std::optional<SdfPathExpression> &expr,
                          const bool needed) {
    collection.expression = expr;
    if (needed) {
      collection.evaluator.emplace(input, *expr);
    }
  };
  update(next->renderVisibility,
         renderVisibility,
         renderVisibility && *renderVisibility != SdfPathExpression::Everything());
  update(next->cameraVisibility,
         cameraVisibility,
         cameraVisibility && *cameraVisibility != SdfPathExpression::Everything());
  update(next->matte, matte, matte && !matte->IsEmpty());
  {
    const std::unique_lock<std::shared_mutex> lock(_membershipMutex);
    _collections = next;
    _evaluate = next->Evaluate();
    _membership.clear();
    ++_membershipVersion;
  }

  if (!hadPass && _passPath.IsEmpty()) {
    return;
  }
  /* shortcut: dirties all geometry and lights on a pass change, not only those whose membership
   * changed; fine for husk, where the pass is set once. */
  static const HdDataSourceLocatorSet locators = {
      HdVisibilitySchema::GetDefaultLocator(),
      HdPrimvarsSchema::GetDefaultLocator().Append(visibleCameraPrimvar),
      HdPrimvarsSchema::GetDefaultLocator().Append(holdoutPrimvar)};
  HdSceneIndexObserver::DirtiedPrimEntries dirtied;
  for (const SdfPath &path : HdSceneIndexPrimView(input)) {
    const TfToken primType = input->GetPrim(path).primType;
    if (IsGeometry(primType) || HdPrimTypeIsLight(primType)) {
      dirtied.emplace_back(path, locators);
    }
  }
  if (!dirtied.empty()) {
    _SendPrimsDirtied(dirtied);
  }
}

void HdCyclesRenderPassSceneIndex::_PrimsAdded(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::AddedPrimEntries &entries)
{
  /* Expressions can match prim data (predicates), and paths change meaning. */
  ClearMembership();
  _SendPrimsAdded(entries);
  for (const HdSceneIndexObserver::AddedPrimEntry &entry : entries) {
    if (entry.primPath.IsAbsoluteRootPath() || entry.primPath == _passPath) {
      UpdatePass();
      break;
    }
  }
}

void HdCyclesRenderPassSceneIndex::_PrimsRemoved(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::RemovedPrimEntries &entries)
{
  ClearMembership();
  _SendPrimsRemoved(entries);
  for (const HdSceneIndexObserver::RemovedPrimEntry &entry : entries) {
    if (!_passPath.IsEmpty() && _passPath.HasPrefix(entry.primPath)) {
      UpdatePass();
      break;
    }
  }
}

void HdCyclesRenderPassSceneIndex::_PrimsDirtied(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::DirtiedPrimEntries &entries)
{
  ClearMembership();
  _SendPrimsDirtied(entries);
  for (const HdSceneIndexObserver::DirtiedPrimEntry &entry : entries) {
    if ((entry.primPath.IsAbsoluteRootPath() &&
         entry.dirtyLocators.Intersects(HdSceneGlobalsSchema::GetActiveRenderPassPrimLocator())) ||
        (entry.primPath == _passPath &&
         entry.dirtyLocators.Intersects(HdCollectionsSchema::GetDefaultLocator())))
    {
      UpdatePass();
      break;
    }
  }
}

namespace {

const TfToken customTraceSetsPrimvar("karma:object:custom_tracesets");
const std::string traceSetPrefix = "karma:traceset:";

}  // namespace

HdCyclesTraceSetSceneIndexRefPtr HdCyclesTraceSetSceneIndex::New(
    const HdSceneIndexBaseRefPtr &inputSceneIndex)
{
  return TfCreateRefPtr(new HdCyclesTraceSetSceneIndex(inputSceneIndex));
}

HdCyclesTraceSetSceneIndex::HdCyclesTraceSetSceneIndex(
    const HdSceneIndexBaseRefPtr &inputSceneIndex)
    : HdSingleInputFilteringSceneIndexBase(inputSceneIndex)
{
  for (const SdfPath &path : HdSceneIndexPrimView(inputSceneIndex)) {
    UpdateCollections(path);
  }
  ClearSets(true);
}

HdSceneIndexPrim HdCyclesTraceSetSceneIndex::GetPrim(const SdfPath &primPath) const
{
  HdSceneIndexPrim prim = _GetInputSceneIndex()->GetPrim(primPath);
  if (!_evaluate || !prim.dataSource || !IsGeometry(prim.primType)) {
    return prim;
  }
  const VtStringArray sets = GetSets(primPath);
  if (sets.empty()) {
    return prim;
  }
  /* They replace the prim's own sets, as in Karma. */
  const HdDataSourceBaseHandle primvar =
      HdPrimvarSchema::Builder()
          .SetPrimvarValue(HdRetainedTypedSampledDataSource<VtStringArray>::New(sets))
          .SetInterpolation(
              HdPrimvarSchema::BuildInterpolationDataSource(HdPrimvarSchemaTokens->constant))
          .Build();
  prim.dataSource = HdOverlayContainerDataSource::New(
      HdRetainedContainerDataSource::New(
          HdPrimvarsSchema::GetSchemaToken(),
          HdRetainedContainerDataSource::New(customTraceSetsPrimvar, primvar)),
      prim.dataSource);
  return prim;
}

VtStringArray HdCyclesTraceSetSceneIndex::GetSets(const SdfPath &primPath) const
{
  std::shared_ptr<const std::vector<Collection>> collections;
  unsigned int version;
  {
    const std::shared_lock<std::shared_mutex> lock(_setsMutex);
    const auto it = _sets.find(primPath);
    if (it != _sets.end()) {
      return it->second;
    }
    collections = _evaluated;
    version = _setsVersion;
  }
  VtStringArray sets;
  for (const Collection &collection : *collections) {
    if (collection.evaluator.Match(primPath).GetValue()) {
      sets.push_back(collection.set);
    }
  }
  const std::unique_lock<std::shared_mutex> lock(_setsMutex);
  if (version == _setsVersion) {
    _sets.emplace(primPath, sets);
  }
  return sets;
}

void HdCyclesTraceSetSceneIndex::ClearSets(const bool changed)
{
  if (!changed && _collections.empty()) {
    return;
  }
  const std::unique_lock<std::shared_mutex> lock(_setsMutex);
  if (changed) {
    _evaluated = std::make_shared<const std::vector<Collection>>(_collections);
    _evaluate = !_collections.empty();
  }
  _sets.clear();
  ++_setsVersion;
}

SdfPathVector HdCyclesTraceSetSceneIndex::GetChildPrimPaths(const SdfPath &primPath) const
{
  return _GetInputSceneIndex()->GetChildPrimPaths(primPath);
}

bool HdCyclesTraceSetSceneIndex::UpdateCollections(const SdfPath &primPath)
{
  const size_t count = _collections.size();
  _collections.erase(std::remove_if(_collections.begin(),
                                    _collections.end(),
                                    [&](const Collection &c) { return c.primPath == primPath; }),
                     _collections.end());
  bool changed = _collections.size() != count;

  const HdSceneIndexBaseRefPtr &input = _GetInputSceneIndex();
  HdCollectionsSchema collections = HdCollectionsSchema::GetFromParent(
      input->GetPrim(primPath).dataSource);
  if (!collections) {
    return changed;
  }
  for (const TfToken &name : collections.GetCollectionNames()) {
    if (!TfStringStartsWith(name.GetString(), traceSetPrefix) ||
        name.GetString().size() == traceSetPrefix.size())
    {
      continue;
    }
    if (HdPathExpressionDataSourceHandle ds =
            collections.GetCollection(name).GetMembershipExpression())
    {
      _collections.push_back({primPath,
                              name.GetString().substr(traceSetPrefix.size()),
                              HdCollectionExpressionEvaluator(input, ds->GetTypedValue(0.0f))});
      changed = true;
    }
  }
  return changed;
}

void HdCyclesTraceSetSceneIndex::DirtyGeometry()
{
  /* shortcut: dirties all geometry when a trace set collection changes, not only its members;
   * fine while such collections are rarely edited. */
  static const HdDataSourceLocatorSet locators = {
      HdPrimvarsSchema::GetDefaultLocator().Append(customTraceSetsPrimvar)};
  const HdSceneIndexBaseRefPtr &input = _GetInputSceneIndex();
  HdSceneIndexObserver::DirtiedPrimEntries dirtied;
  for (const SdfPath &path : HdSceneIndexPrimView(input)) {
    if (IsGeometry(input->GetPrim(path).primType)) {
      dirtied.emplace_back(path, locators);
    }
  }
  if (!dirtied.empty()) {
    _SendPrimsDirtied(dirtied);
  }
}

void HdCyclesTraceSetSceneIndex::_PrimsAdded(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::AddedPrimEntries &entries)
{
  bool changed = false;
  for (const HdSceneIndexObserver::AddedPrimEntry &entry : entries) {
    changed |= UpdateCollections(entry.primPath);
  }
  /* Expressions can match prim data (predicates), and paths change meaning. */
  ClearSets(changed);
  _SendPrimsAdded(entries);
  if (changed) {
    DirtyGeometry();
  }
}

void HdCyclesTraceSetSceneIndex::_PrimsRemoved(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::RemovedPrimEntries &entries)
{
  const size_t count = _collections.size();
  for (const HdSceneIndexObserver::RemovedPrimEntry &entry : entries) {
    _collections.erase(
        std::remove_if(_collections.begin(),
                       _collections.end(),
                       [&](const Collection &c) { return c.primPath.HasPrefix(entry.primPath); }),
        _collections.end());
  }
  const bool changed = _collections.size() != count;
  ClearSets(changed);
  _SendPrimsRemoved(entries);
  if (changed) {
    DirtyGeometry();
  }
}

void HdCyclesTraceSetSceneIndex::_PrimsDirtied(
    const HdSceneIndexBase & /*sender*/, const HdSceneIndexObserver::DirtiedPrimEntries &entries)
{
  bool changed = false;
  for (const HdSceneIndexObserver::DirtiedPrimEntry &entry : entries) {
    if (entry.dirtyLocators.Intersects(HdCollectionsSchema::GetDefaultLocator())) {
      changed |= UpdateCollections(entry.primPath);
    }
  }
  ClearSets(changed);
  _SendPrimsDirtied(entries);
  if (changed) {
    DirtyGeometry();
  }
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
