/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/instancer.h"

#include <pxr/base/tf/token.h>
#include <pxr/base/vt/value.h>
#include <pxr/imaging/hd/primvarsSchema.h>
#include <pxr/usd/sdf/path.h>

#include <functional>
#include <optional>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* What the cycles:shadow_caustics render setting gives the objects of a geometry that author no
 * shadow caustics settings. */
struct HdCyclesShadowCaustics {
  bool enable = false;
  bool caster = false;
  bool receiver = false;
  bool operator==(const HdCyclesShadowCaustics &other) const = default;
};

/* Casters are what manifold next event estimation can solve: smooth meshes with a refractive
 * material that has no interior volume, whose absorption it does not see. Elsewhere it finds
 * little or nothing and only takes the path traced caustic away. A refractive surface is no
 * receiver: that hides lights seen through it. With the scene locked, after the shaders and faces are set. */
HdCyclesShadowCaustics GetShadowCaustics(const HdCyclesSession *session,
                                         const CCL_NS::Geometry *geom);

/* The object settings ("cycles:object:*" and "karma:object:*" primvars) of a geometry prim and of
 * its instances, and the one rule between them: a Cycles setting beats a Karma one, wherever each
 * is authored. Between two of the same kind the one closer to the geometry wins: the prim, then
 * its instancer, then the outer instancers. Without any of them, the default.
 *
 * A setting without a value (blocked, or not for this instance) is not authored. One with a value
 * that means "off" is, and hides those after it.
 *
 * The values are read once, in the constructor. Everything here runs with the scene locked. */
class HdCyclesObjectSettings {
 public:
  /* Whether instancers keep the values of this primvar for their instances
   * (HdCyclesInstancer::Primvar::elements). */
  static bool IsInstanceSetting(const PXR_NS::TfToken &primvar);

  /* Nothing authored. */
  HdCyclesObjectSettings() = default;

  /* From the primvars of the prim `id` and those of its instances, whose elements it takes. Warns
   * about unknown Cycles settings and about Karma settings without a counterpart. */
  HdCyclesObjectSettings(const PXR_NS::SdfPath &id,
                         const PXR_NS::HdPrimvarsSchema &own,
                         std::vector<HdCyclesInstancer::Primvar> &instances);

  /* The value of a setting for an instance, empty for the default. `setting` is the name of the
   * Cycles primvar, whose Karma counterparts are converted, or karma:object:causticsenable, which
   * has no Cycles name. Settings that the geometry reads itself (subdivision, volume, curve shape,
   * motion blur) are not known here. */
  PXR_NS::VtValue Get(const PXR_NS::TfToken &setting, size_t instance = 0) const;

  /* The value of KarmaFakeCaustics::objectAttribute for an instance: 0 fake caustics, 1 none, -1
   * as the material, empty when nothing about them is authored. Karma's Caustics Enable decides,
   * and a Cycles caustics caster has none, because its light would be added twice. When both are
   * authored, Caustics Enable wins on the same prim, but by the rule above the caster wins when
   * one is on the geometry and the other on its instances. */
  std::optional<float> FakeCaustics(size_t instance) const;

  /* False when all instances have the same value. */
  bool Varies(const PXR_NS::TfToken &setting) const;

  /* The same without Karma's settings: empty where no Cycles one is authored. */
  PXR_NS::VtValue GetCycles(const PXR_NS::TfToken &setting, size_t instance = 0) const;

 private:
  friend void ApplyObjectSettings(HdCyclesSession *session,
                                  const PXR_NS::SdfPath &id,
                                  bool visible,
                                  const HdCyclesObjectSettings &settings,
                                  const HdCyclesShadowCaustics &shadowCaustics,
                                  const std::vector<CCL_NS::Object *> &objects);
  friend void ApplyObjectVisibility(HdCyclesSession *session,
                                    const PXR_NS::SdfPath &id,
                                    bool visible,
                                    const HdCyclesObjectSettings &settings,
                                    const std::vector<CCL_NS::Object *> &objects);

  struct Row;
  /* Where a setting is authored. Karma's values of the prim are converted already. */
  struct Source {
    const Row *row;
    PXR_NS::VtValue own;
    PXR_NS::VtValue ownKarma;
    /* Indices into _instances, -1 for none. */
    int instance = -1;
    int instanceKarma = -1;
    bool varies = false;
  };

  /* Sets the ray visibility and culling of object i. */
  std::function<void(CCL_NS::Object *object, size_t i)> VisibilitySetter(HdCyclesSession *session,
                                                                         const PXR_NS::SdfPath &id,
                                                                         bool visible) const;

  static const std::vector<Row> &Rows();
  const Source *Find(const Row &row) const;
  const Source *Find(const PXR_NS::TfToken &setting) const;
  PXR_NS::VtValue At(const Source &source, size_t instance) const;
  PXR_NS::VtValue CyclesAt(const Source &source, size_t instance) const;

  /* Only the settings that are authored. */
  std::vector<Source> _sources;
  /* Settings of the instances. One value that all have is `constant`. */
  std::vector<HdCyclesInstancer::Primvar> _instances;

  /* Karma's Dielectric Priority is authored, also where a Cycles one wins. */
  bool _karmaPriority = false;
  /* Any of Karma's fake caustics settings is. */
  bool _fakeCaustics = false;
  /* Karma's trace sets of the prim: its instances have the same, as in Karma. */
  unsigned int _traceSets = 0;
  unsigned int _sssTraceSet = 0;
};

/* Writes the settings to the Cycles objects of the prim `id`, object i being instance i or the
 * only object an instance array of all of them, and tells the session which of Karma's settings
 * the prim uses. With `shadowCaustics` enabled no caster has fake caustics, and Karma's Caustics
 * Enable off on an object keeps it from becoming one. `visible` is false when the prim is not
 * drawn. Call after a change of the settings, the objects, the visibility or the bake. The light
 * group of a geometry light is written after this (HdCyclesGeometryLight::Sync). */
void ApplyObjectSettings(HdCyclesSession *session,
                         const PXR_NS::SdfPath &id,
                         bool visible,
                         const HdCyclesObjectSettings &settings,
                         const HdCyclesShadowCaustics &shadowCaustics,
                         const std::vector<CCL_NS::Object *> &objects);

/* The same, only for the ray visibility and culling. The caller calls tag_update() of the objects
 * after either. */
void ApplyObjectVisibility(HdCyclesSession *session,
                           const PXR_NS::SdfPath &id,
                           bool visible,
                           const HdCyclesObjectSettings &settings,
                           const std::vector<CCL_NS::Object *> &objects);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
