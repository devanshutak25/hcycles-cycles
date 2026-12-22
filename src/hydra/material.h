/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include "util/unique_ptr.h"

#include <string>

#include <pxr/imaging/hd/material.h>
#include <pxr/imaging/hd/materialNetworkSchema.h>
#include <pxr/imaging/hd/materialNodeParameterSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>

#include <functional>
#include <string>
#include <utility>

HDCYCLES_NAMESPACE_OPEN_SCOPE

class HdCyclesSession;
struct KarmaFakeCaustics;
struct OutlineSettings;

/* A material translation warning (MaterialX, Karma, UsdPreviewSurface, light filters, value
 * conversions): TF_WARN and the Cycles log (which husk prints), once per key (the message by
 * default). In a MaterialWarningScope (a material or light sync) prefixed with the prim's path
 * (unless the message has it), kept per prim and also listed in the session's render stats
 * (HdCyclesSession::AddMaterialWarning) until the prim is synced again or deleted. */
void MaterialWarning(const std::string &message, const std::string &key = std::string());

/* While it lives, MaterialWarning() on this thread lists its warnings under the prim `id`. Made
 * with the scene locked; the prim clears its old warnings first (ClearMaterialWarnings). */
class MaterialWarningScope {
 public:
  MaterialWarningScope(HdCyclesSession *session, const PXR_NS::SdfPath &id);
  ~MaterialWarningScope();
  MaterialWarningScope(const MaterialWarningScope &) = delete;
  MaterialWarningScope &operator=(const MaterialWarningScope &) = delete;

 private:
  std::pair<HdCyclesSession *, const PXR_NS::SdfPath *> _previous;
};

class HdCyclesMaterial final : public PXR_NS::HdMaterial {
 public:
  HdCyclesMaterial(const PXR_NS::SdfPath &sprimId);
  ~HdCyclesMaterial() override;

  PXR_NS::HdDirtyBits GetInitialDirtyBitsMask() const override;

  void Sync(PXR_NS::HdSceneDelegate *sceneDelegate,
            PXR_NS::HdRenderParam *renderParam,
            PXR_NS::HdDirtyBits *dirtyBits) override;

  void Finalize(PXR_NS::HdRenderParam *renderParam) override;

  CCL_NS::Shader *GetCyclesShader() const
  {
    return _shader;
  }

  /* What a finished graph is used for, which decides its steps. */
  enum class GraphRole {
    SURFACE,
    /* Shaders of lights and relit splats. */
    SURFACE_WITHOUT_OUTLINE,
    /* The world: only its files and AOVs, without geometry values. */
    WORLD,
  };

  /* Everything a translated graph still needs before Shader::set_graph(): the files of its
   * textures, the ID and primvar AOVs, fake caustics (`fakeCaustics`: the material's properties)
   * and outlines of the render settings. Once per graph, which was not compiled yet, with the
   * scene locked. A shader that is not rebuilt in every sync must be built again when
   * HdCyclesSession::GetPrimvarAovs() or GetAovPassLayout() change. */
  static void FinishGraph(CCL_NS::ShaderGraph *graph,
                          const HdCyclesSession &session,
                          GraphRole role,
                          const KarmaFakeCaustics &fakeCaustics);

  /* AOV outputs of the instanceId and primId object attributes, which every shader writes. */
  static void AddIdAOVs(CCL_NS::ShaderGraph *graph);

  /* AOV output of Karma's AOV `name` (kma_aov), or nothing when the graph writes it already. */
  static CCL_NS::ShaderNode *AddKarmaAOV(CCL_NS::ShaderGraph *graph, const std::string &name);

  /* The Cycles pass of a primvar AOV: not the AOV name, which a shader AOV can have too. */
  static std::string GetPrimvarPassName(const std::string &aovName);

  /* Write primvars to AOVs, given as (AOV name, primvar name).
   * The primvar can also be a Karma geometry value (IsGeometryAOV), computed by shader nodes.
   * World graphs get none of those: background pixels would get the camera ray's values, Karma
   * writes 0 there. */
  static void AddPrimvarAOVs(CCL_NS::ShaderGraph *graph,
                             const std::vector<std::pair<std::string, std::string>> &aovs,
                             bool world = false);

  /* Outlines on every surface (rm40 M2): an Outline node expanded into the graph, its line in
   * the outline AOVs and, unless only for the AOVs, over the surface as an emission of the line
   * color. Not for world and light materials. */
  static void AddOutline(CCL_NS::ShaderGraph *graph,
                         const OutlineSettings &settings,
                         const CCL_NS::Scene *scene);

  /* Karma's ray:hitNg, ray:hitP_camera, ... render var sources, which shaders can compute. */
  static bool IsGeometryAOV(const std::string &sourceName);
  /* Karma's ray:hituv (a vector), or for ray:primid and ray:element the polygon index plus one
   * (kFaceIndexAttribute, 0 on curves and points), for AOVs and Karma Ray Import. */
  static CCL_NS::ShaderOutput *AddKarmaFaceValue(CCL_NS::ShaderGraph *graph,
                                                 const std::string &name);
  /* Face attribute of meshes with the polygon index plus one, for Karma's ray:primid and
   * ray:element. */
  static constexpr const char *kFaceIndexAttribute = "hdcycles:face_index";
  /* Corner attribute of meshes with Karma's ray:hituv face parameters. */
  static constexpr const char *kHitUvAttribute = "hdcycles:hituv";

  /* Files of the image and IES nodes as Cycles can open them (files inside USDZ packages,
   * Houdini's .rat and op: images), and the tiles of <UDIM> and <UVTILE> names, found on disk. Can
   * run again on the same graph, which reads changed files again (Reload Textures). */
  static void ResolveTextures(CCL_NS::ShaderGraph *graph);

 private:
  struct NodeDesc {
    CCL_NS::ShaderNode *node;
    const class UsdToCyclesMapping *mapping;
    /* UsdUVTexture: the node its connected scale and bias link to. */
    CCL_NS::ShaderNode *scaleBias = nullptr;
  };

  void UpdateParameters(NodeDesc &nodeDesc,
                        PXR_NS::HdMaterialNodeParameterContainerSchema params,
                        const PXR_NS::SdfPath &nodePath);

  /* linkOther links an output of a node that has no Cycles node (MaterialX nodes). */
  void UpdateConnections(
      NodeDesc &nodeDesc,
      PXR_NS::HdMaterialNodeSchema nodeSchema,
      const PXR_NS::SdfPath &nodePath,
      CCL_NS::ShaderGraph *shaderGraph,
      const std::function<bool(
          const PXR_NS::TfToken &, const PXR_NS::TfToken &, CCL_NS::ShaderInput *)> &linkOther);

  unique_ptr<CCL_NS::ShaderGraph> BuildShaderGraph(
      const PXR_NS::SdfPath &materialId,
      PXR_NS::HdMaterialNetworkSchema network,
      const PXR_NS::HdContainerDataSourceHandle &primContainer,
      CCL_NS::Scene *scene);

  CCL_NS::Shader *_shader = nullptr;
  /* Hash of this material's data when it was last synced as the material override. */
  size_t _overrideHash = 0;
  /* time_dt() of the first sync deferred while the scene was locked, 0 when none is. */
  double _deferredSince = 0.0;
  std::unordered_map<PXR_NS::SdfPath, NodeDesc, PXR_NS::SdfPath::Hash> _nodes;
};

/* USD property names cannot contain '.', so replace '.' with '_'. */
std::string SanitizeName(const std::string &name);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
