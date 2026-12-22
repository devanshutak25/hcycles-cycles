/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "util/transform.h"
#include "util/types.h"

#include <pxr/base/tf/token.h>
#include <pxr/imaging/hd/dataSource.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/usd/sdf/path.h>

#include <string>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

struct HdCyclesLightFilter;

/* The Karma light filters of one light ("light:filters": gel, gobo, barndoor, blocker and
 * attenuation), for every kind of light. What a kind of light cannot do is left out with a
 * warning.
 *
 * Call Sync(), then ApplyColor(), then BuildNodes(): each uses what the one before it found. The
 * filters stay until the next Sync(), so the nodes can be built again. Scene locked. */
class HdCyclesLightFilters {
 public:
  HdCyclesLightFilters();
  ~HdCyclesLightFilters();

  /* Reads the filters of the light `id` and links them to their objects
   * (HdCyclesSession::SetFilterLinks). Call it for a prim that is no light anymore too, with a
   * null `light`: it frees the link bits. `lightType` is meshLight for a geometry light. */
  void Sync(HdCyclesSession *session,
            PXR_NS::HdSceneDelegate *sceneDelegate,
            const PXR_NS::SdfPath &id,
            const PXR_NS::TfToken &lightType,
            const PXR_NS::HdContainerDataSourceHandle &light);

  bool IsEmpty() const;

  /* The light's color (in USD units, with its color temperature) through the constant parts of
   * the filters. Before the normalization by the light's size, but after it on geometry lights,
   * as in Karma. */
  CCL_NS::float3 ApplyColor(CCL_NS::float3 light);

  /* The light's multiplier `name` (diffuse or specular) times that of each filter. */
  float ApplyMultiplier(const PXR_NS::TfToken &name, float value) const;

  /* The paths of the filters that are nodes, which a material bound to the light replaces. */
  std::vector<std::string> GetShaderFilters() const;

  /* Multiplies the Color of the light's emission or background node by the filters that vary over
   * space or are linked, and by the light's own barn doors. After the light's texture, before its
   * focus and cone. `rotation` is that of a dome light. True when the light varies over its
   * surface or direction (Shader::has_surface_spatial_varying). */
  bool BuildNodes(CCL_NS::ShaderGraph *graph,
                  CCL_NS::ShaderNode *outputNode,
                  const PXR_NS::HdContainerDataSourceHandle &light,
                  const CCL_NS::Transform &rotation = CCL_NS::transform_identity()) const;

 private:
  PXR_NS::TfToken _lightType;
  std::vector<HdCyclesLightFilter> _filters;
};

HDCYCLES_NAMESPACE_CLOSE_SCOPE
