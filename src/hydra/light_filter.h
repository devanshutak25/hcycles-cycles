/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "util/transform.h"
#include "util/types.h"

#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/value.h>
#include <pxr/imaging/hd/dataSource.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/usd/sdf/path.h>

#include <map>
#include <string>
#include <utility>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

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
/* The paths of the filters that are nodes in the light's shader. */
std::vector<std::string> ShaderLightFilters(const std::vector<HdCyclesLightFilter> &filters);
/* `value` times a filter input (diffuse or specular) of each filter, for the light's multiplier
 * of that name. */
float LightFilterMultiplier(const std::vector<HdCyclesLightFilter> &filters,
                            const PXR_NS::TfToken &name,
                            float value);
/* The light filters of a light other than a cylinder or geometry light as nodes that multiply the
 * color of `outputNode`, and the light's own barn doors. `rotation` is a dome light's. True when the
 * light then varies over its surface or direction (Shader::has_surface_spatial_varying). */
bool BuildLightFilterNodes(CCL_NS::ShaderGraph *graph,
                           const std::vector<HdCyclesLightFilter> &filters,
                           const PXR_NS::TfToken &lightType,
                           const PXR_NS::HdContainerDataSourceHandle &lightContainer,
                           const CCL_NS::Transform &rotation,
                           CCL_NS::ShaderNode *outputNode);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
