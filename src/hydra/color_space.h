/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include "util/param.h"

#include <pxr/base/gf/vec3f.h>
#include <pxr/imaging/hd/dataSource.h>
#include <pxr/imaging/hd/materialNetworkSchema.h>

#include <string>

CCL_NAMESPACE_BEGIN
class ShaderGraph;
class ShaderNode;
CCL_NAMESPACE_END

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Colors and images follow Houdini's OpenColorIO settings, in Karma's order: an authored color
 * space, else the file rules of the configuration, else sRGB or Linear Rec.709 by the file type.
 * Karma does not look at the color space a file names itself. */

/* Cycles color space of an image from its USD color space (colorSpace metadata, UsdUVTexture's
 * sourceColorSpace): empty and "auto" are automatic (ResolveAutoColorSpace), "sRGB" is Cycles'
 * builtin sRGB for float images and automatic detection for byte images, "raw" is data, other
 * names are OCIO color spaces. */
CCL_NS::ustring UsdImageColorSpace(const std::string &colorSpace);

/* Give an image node on automatic the color space of its file, when its color reaches a color
 * input. Images that only drive data (normals, displacement, roughness, masks) stay on Cycles'
 * automatic detection, so that data maps are read the same in every configuration.
 * `source` is the file the scene names, `file` the one Cycles opens. */
void ResolveAutoColorSpace(CCL_NS::ShaderNode *node,
                           const std::string &source,
                           const std::string &file);

/* A color in the color space of its colorSpace metadata, in scene linear. As it is for data and
 * unknown names, and without a scene linear role (no OCIO variable), like Karma. */
PXR_NS::GfVec3f SceneLinearColor(const PXR_NS::GfVec3f &color, const std::string &colorSpace);

/* The network with the constant colors that have colorSpace metadata in scene linear. The same
 * network when there are none. */
PXR_NS::HdMaterialNetworkSchema SceneLinearColors(const PXR_NS::HdMaterialNetworkSchema &network,
                                                  const PXR_NS::SdfPath &id);

/* The light container of a light prim with its colors in scene linear, by the colorSpace metadata
 * that UsdImaging passes with the light's shader network. `light` when none has any. */
PXR_NS::HdContainerDataSourceHandle SceneLinearLight(
    const PXR_NS::HdContainerDataSourceHandle &primDs,
    const PXR_NS::HdContainerDataSourceHandle &light);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
