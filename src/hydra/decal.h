/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "util/transform.h"

#include <pxr/base/gf/vec3f.h>
#include <pxr/imaging/hd/dataSourceTypeDefs.h>
#include <pxr/usd/sdf/path.h>

#include <map>
#include <optional>
#include <string>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Decals: images projected on the surfaces inside a box, over the material of each surface. The
 * projector is an orthographic camera with "primvars:cycles:decal:<setting>" primvars, which the
 * Cycles Decal LOP makes. Its window and clipping range are the box. */
struct HdCyclesDecal {
  /* The projection, changed in the finished graphs (SetDecalProjections). */
  struct Projection {
    CCL_NS::Transform tfm; /* World space at the center of the shutter to the box, 0 to 1. */
    float opacity = 1.0f;
    float depthFade = 0.1f;
    float angleLimit = 80.0f;
    float angleFade = 10.0f;
    bool bothSides = false;

    bool operator==(const Projection &other) const = default;
  };
  /* What the nodes and constants of the graphs are made from. */
  struct Look {
    std::string colorMap;
    GfVec3f color = GfVec3f(1.0f);
    std::string maskMap;
    float colorAmount = 1.0f;
    float metallic = 0.0f;
    std::string roughnessMap;
    float roughness = 0.5f;
    float roughnessAmount = 0.0f;
    std::string normalMap;
    float normalStrength = 1.0f;
    int order = 0;
    /* Primvar of the objects that take the decal, empty for all. */
    std::string link;

    bool operator==(const Look &other) const = default;
  };

  /* Whether a camera is a decal. */
  static bool IsDecal(const HdContainerDataSourceHandle &primDs);

  /* The decal of a camera, none for other cameras, hidden decals and those that change nothing. */
  static std::optional<HdCyclesDecal> Read(const SdfPath &id,
                                           const HdContainerDataSourceHandle &primDs);

  /* Read the transform at a time of the shutter. */
  void SetTime(float time);

  Projection projection;
  Look look;

 private:
  HdMatrixDataSourceHandle _matrix;
  CCL_NS::Transform _cameraToBox;
};

using HdCyclesDecals = std::map<SdfPath, HdCyclesDecal>;

/* Name of the BSDF nodes that translated materials have above their decals, such as coats. */
inline constexpr const char *kAboveDecals = "hdcycles:above_decals";

/* Put the decals over the surface of a translated graph. Hair takes none. */
void AddDecals(CCL_NS::ShaderGraph *graph, const HdCyclesDecals &decals);

/* Set the projection of the decals in a finished graph. Returns whether it changed. */
bool SetDecalProjections(CCL_NS::ShaderGraph *graph, const HdCyclesDecals &decals);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
