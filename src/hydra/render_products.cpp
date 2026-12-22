/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/render_products.h"
#include "hydra/render_delegate.h"
#include "util/log.h"

#include <pxr/base/tf/staticTokens.h>
#include <pxr/base/tf/stringUtils.h>

#include <algorithm>
#include <mutex>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
    (productName)
    (productType)
    (orderedVars)
    ((aovSettings, "aovDescriptor.aovSettings"))
    ((sourceColorspace, "source_colorspace"))
    ((outputColorspace, "output_colorspace"))
    (saveFrequency)
    (resume)
    ((deepSlots, "deep_slots"))
    ((deepZTolerance, "deep_z_tolerance"))
    ((deepExcludeHoldouts, "deep_exclude_holdouts"))
    ((deepWorldDepth, "deep_world_depth"))
    (dcmzbias)
    (dcmofsize)
);
// clang-format on

namespace {

/* husk's delegateRenderProducts setting: the products it does not write itself, each a map of
 * the product's properties (productName with $F expanded, productType, orderedVars, then the
 * others). Logged at the Cycles debug log level.
 * shortcut: the layout is from Arnold's fixture (rm45 M0), not a husk dump; an array of
 * dictionaries is taken too. Drop that once a dump confirms the type. */
std::vector<HdAovSettingsMap> GetDelegateRenderProducts(const VtValue &value)
{
  std::vector<HdAovSettingsMap> products;
  if (value.IsHolding<VtArray<HdAovSettingsMap>>()) {
    const auto &array = value.UncheckedGet<VtArray<HdAovSettingsMap>>();
    products.assign(array.begin(), array.end());
  }
  else if (value.IsHolding<VtArray<VtDictionary>>()) {
    for (const VtDictionary &dict : value.UncheckedGet<VtArray<VtDictionary>>()) {
      HdAovSettingsMap &product = products.emplace_back();
      for (const auto &[key, item] : dict) {
        product[TfToken(key)] = item;
      }
    }
  }
  else if (!value.IsEmpty()) {
    LOG_WARNING << "delegateRenderProducts of unknown type " << value.GetTypeName();
  }
  for (size_t i = 0; i < products.size(); ++i) {
    for (const auto &[key, item] : products[i]) {
      LOG_DEBUG << "delegateRenderProducts[" << i << "] " << key << " (" << item.GetTypeName()
                << ") = " << TfStringify(item);
      if (item.IsHolding<VtArray<HdAovSettingsMap>>()) {
        const auto &vars = item.UncheckedGet<VtArray<HdAovSettingsMap>>();
        for (size_t v = 0; v < vars.size(); ++v) {
          for (const auto &[varKey, varItem] : vars[v]) {
            LOG_DEBUG << "delegateRenderProducts[" << i << "] " << key << "[" << v << "] "
                      << varKey << " (" << varItem.GetTypeName() << ") = " << TfStringify(varItem);
          }
        }
      }
    }
  }
  return products;
}

/* A product property as authored, else by its name without namespaces in any case. */
VtValue GetProductValue(const HdAovSettingsMap &product, const TfToken &key)
{
  const auto it = product.find(key);
  if (it != product.end()) {
    return it->second;
  }
  for (const auto &[name, value] : product) {
    const std::string &text = name.GetString();
    if (TfStringToLower(text.substr(text.rfind(':') + 1)) == TfStringToLower(key.GetString())) {
      return value;
    }
  }
  return VtValue();
}

/* husk's colour space setting `key` (source_colorspace, output_colorspace, any namespace) of the
 * product's first render var (its driver:parameters:aov:* settings are in the var's
 * aovDescriptor.aovSettings), else of the product, else empty (husk's default). */
std::string GetProductColorSpace(const HdAovSettingsMap &product, const TfToken &key)
{
  const VtValue vars = GetProductValue(product, _tokens->orderedVars);
  if (vars.IsHolding<VtArray<HdAovSettingsMap>>() &&
      !vars.UncheckedGet<VtArray<HdAovSettingsMap>>().empty())
  {
    const HdAovSettingsMap &var = vars.UncheckedGet<VtArray<HdAovSettingsMap>>()[0];
    std::string space = GetStringSetting(GetProductValue(var, key), "");
    const auto settings = var.find(_tokens->aovSettings);
    if (space.empty() && settings != var.end()) {
      if (settings->second.IsHolding<HdAovSettingsMap>()) {
        space = GetStringSetting(
            GetProductValue(settings->second.UncheckedGet<HdAovSettingsMap>(), key), "");
      }
      else if (settings->second.IsHolding<VtDictionary>()) {
        HdAovSettingsMap map;
        for (const auto &[name, value] : settings->second.UncheckedGet<VtDictionary>()) {
          map[TfToken(name)] = value;
        }
        space = GetStringSetting(GetProductValue(map, key), "");
      }
    }
    if (!space.empty()) {
      return space;
    }
  }
  return GetStringSetting(GetProductValue(product, key), "");
}

}  // namespace

DelegateRenderProducts ParseDelegateRenderProducts(const VtValue &value,
                                                   const bool karmaExcludeHoldouts)
{
  DelegateRenderProducts result;
  /* Karma's checkpoint product, or ours (rm38d). Off unless one is authored. Karma's defaults
   * for missing properties; a save frequency <= 0 writes none but still resumes. */
  HdCyclesSession::Checkpoint &checkpoint = result.checkpoint;
  const std::vector<HdAovSettingsMap> products = GetDelegateRenderProducts(value);
  for (const HdAovSettingsMap &product : products) {
    const std::string type = GetStringSetting(GetProductValue(product, _tokens->productType), "");
    if (type != "cycles:checkpoint" && type != "karma:checkpoint") {
      continue;
    }
    if (!checkpoint.path.empty()) {
      static std::once_flag warned;
      std::call_once(warned, [] {
        LOG_WARNING << "Several checkpoint render products, using the first one";
      });
      break;
    }
    checkpoint.path = GetStringSetting(GetProductValue(product, _tokens->productName), "");
    checkpoint.interval = std::max(
        0.0,
        VtValue::Cast<double>(GetProductValue(product, _tokens->saveFrequency))
            .GetWithDefault(60.0));
    checkpoint.resume =
        VtValue::Cast<bool>(GetProductValue(product, _tokens->resume)).GetWithDefault(true);
  }

  /* A deep product: ours, Karma's Deep Camera Map or USD's deep raster. Off unless one is
   * authored. Its deep_* properties in any namespace, else 8 slots, a relative depth tolerance
   * of 1e-3, world volumes binned down to 3 mean free paths and holdouts in the deep samples
   * unless Karma's render setting leaves them out. */
  HdCyclesSession::DeepOutput &deep = result.deep;
  for (const HdAovSettingsMap &product : products) {
    const std::string type = GetStringSetting(GetProductValue(product, _tokens->productType), "");
    if (type != "cycles:deep" && type != "karma:deep" && type != "deepRaster") {
      continue;
    }
    if (deep.slots > 0) {
      static std::once_flag warned;
      std::call_once(warned,
                     [] { LOG_WARNING << "Several deep render products, using the first one"; });
      break;
    }
    deep.path = GetStringSetting(GetProductValue(product, _tokens->productName), "");
    deep.slots = std::clamp(
        VtValue::Cast<int>(GetProductValue(product, _tokens->deepSlots)).GetWithDefault(8), 1, 64);
    const VtValue tolerance = GetProductValue(product, _tokens->deepZTolerance);
    deep.zTolerance = std::max(1e-6f, VtValue::Cast<float>(tolerance).GetWithDefault(1e-3f));
    /* Karma's DCM Z-Bias merges samples within an absolute depth, unless a tolerance is set. */
    if (tolerance.IsEmpty()) {
      deep.zBias = std::max(
          0.0f,
          VtValue::Cast<float>(GetProductValue(product, _tokens->dcmzbias)).GetWithDefault(0.0f));
    }
    deep.colorOpacity =
        VtValue::Cast<int>(GetProductValue(product, _tokens->dcmofsize)).GetWithDefault(1) == 3;
    deep.worldDepth = VtValue::Cast<float>(GetProductValue(product, _tokens->deepWorldDepth))
                          .GetWithDefault(3.0f);
    deep.sourceColorSpace = GetProductColorSpace(product, _tokens->sourceColorspace);
    deep.outputColorSpace = GetProductColorSpace(product, _tokens->outputColorspace);
    deep.excludeHoldouts = VtValue::Cast<bool>(
                               GetProductValue(product, _tokens->deepExcludeHoldouts))
                               .GetWithDefault(karmaExcludeHoldouts);
  }
  return result;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
