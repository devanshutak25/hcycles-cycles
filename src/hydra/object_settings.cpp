/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/object_settings.h"
#include "hydra/bake.h"
#include "hydra/node_util.h"
#include "hydra/session.h"
#include "hydra/util.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "session/session.h"

#include <pxr/base/tf/diagnostic.h>
#include <pxr/base/tf/staticTokens.h>
#include <pxr/base/tf/stringUtils.h>

#include <algorithm>
#include <optional>

HDCYCLES_NAMESPACE_OPEN_SCOPE

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_tokens,
    ((cyclesMotionBlur, "cycles:object:use_motion_blur"))
    ((motionPrimvars, "cycles:object:motion_primvars"))
    ((motionDisplacement, "cycles:object:motion_displacement"))
    ((karmaMotionBlur, "karma:object:mblur"))
    ((karmaVisibility, "karma:object:rendervisibility"))
    ((karmaHoldout, "karma:object:holdoutmode"))
    ((karmaCaustics, "karma:object:causticsenable"))
    ((karmaPriority, "karma:object:dielectricpriority"))
    ((cyclesCaster, "cycles:object:is_caustics_caster"))
    ((cyclesCameraCull, "cycles:object:use_camera_cull"))
    ((cyclesDistanceCull, "cycles:object:use_distance_cull"))
    ((cyclesOverrideHide, "cycles:object:hide_on_material_override"))
);
// clang-format on

/* One object setting. */
struct HdCyclesObjectSettings::Row {
  /* The primvars, one of them can be empty. */
  TfToken cycles;
  TfToken karma;
  /* Karma's value as the one of the Cycles setting, empty when it has the wrong type. A value that
   * means "off" gives that, not empty: it hides those of the instances. */
  VtValue (*convert)(const VtValue &value) = nullptr;
  /* What it sets: ray types (visible when true) or an object socket. Else see
   * ApplyObjectSettings() and ApplyObjectVisibility(). */
  uint ray = 0;
  const SocketType *socket = nullptr;
};

namespace {

bool IsCyclesSetting(const TfToken &name)
{
  return TfStringStartsWith(name.GetString(), "cycles:object:");
}

/* Settings of the geometry, read where it is synced. */
bool IsGeometrySetting(const TfToken &name)
{
  static const TfToken settings[] = {
      _tokens->cyclesMotionBlur,
      TfToken("cycles:object:motion_steps"),
      TfToken("cycles:object:transform_samples"),
      TfToken("cycles:object:deform_samples"),
      TfToken("cycles:object:samples_from_stage"),
      _tokens->motionPrimvars,
      _tokens->motionDisplacement,
      TfToken("cycles:object:use_adaptive_subdivision"),
      TfToken("cycles:object:dicing_rate"),
      TfToken("cycles:object:adaptive_space"),
      TfToken("cycles:object:adaptive_object_edge_length"),
      TfToken("cycles:object:use_generated_bounds"),
      TfToken("cycles:object:subdivision_uniform"),
      TfToken("cycles:object:volume_step_size"),
      TfToken("cycles:object:volume_space"),
      TfToken("cycles:object:volume_clipping"),
      TfToken("cycles:object:volume_precision"),
      TfToken("cycles:object:volume_velocity_scale"),
      TfToken("cycles:object:volume_velocity_unit"),
      TfToken("cycles:object:curve_shape"),
      TfToken("cycles:object:decals"), /* Read by the shaders, see AddDecals(). */
  };
  return std::ranges::find(settings, name) != std::end(settings);
}

/* The ray types of Karma's Render Visibility, parsed once for the rows of all ray types. */
VtValue KarmaRays(const VtValue &value)
{
  return VtValue(value.IsHolding<TfToken>() ?
                     KarmaRenderVisibility(value.UncheckedGet<TfToken>().GetString()) :
                 value.IsHolding<std::string>() ?
                     KarmaRenderVisibility(value.UncheckedGet<std::string>()) :
                     uint(PATH_RAY_VISIBILITY_OBJECT_ALL));
}

template<uint ray> VtValue KarmaRayVisible(const VtValue &rays)
{
  return VtValue((rays.UncheckedGet<uint>() & ray) != 0);
}

/* Holdout Mode: Matte (1) is a Cycles holdout, Background (2) a shadow catcher. */
template<int mode> VtValue KarmaHoldout(const VtValue &value)
{
  return VtValue(VtValue::Cast<int>(value).GetWithDefault(0) == mode);
}

/* Fix Shadow Terminator off: no geometry offset. On is Cycles' default offset. */
VtValue KarmaShadowTerminator(const VtValue &value)
{
  static const VtValue defaultOffset = [] {
    const SocketType *const socket = Object::get_node_type()->find_input(
        ustring("shadow_terminator_geometry_offset"));
    return VtValue(*static_cast<const float *>(socket->default_value));
  }();
  return VtValue::Cast<bool>(value).GetWithDefault(true) ? defaultOffset : VtValue(0.0f);
}

/* Dielectric Priority (nested dielectrics). It beats the one of Karma Material Properties, as in
 * Karma. */
VtValue KarmaPriority(const VtValue &value)
{
  const VtValue priority = VtValue::Cast<int>(value);
  return VtValue(priority.IsEmpty() ? 0 : KarmaDielectricPriority(priority.UncheckedGet<int>()));
}

/* LPE Tag: light path expressions name tags as light groups (Film::update_lightgroups). */
VtValue KarmaLpeTag(const VtValue &value)
{
  return value.IsHolding<std::string>() || value.IsHolding<TfToken>() ? value : VtValue();
}

VtValue KarmaCausticsEnable(const VtValue &value)
{
  const VtValue enable = VtValue::Cast<int>(value);
  return enable.IsEmpty() ? enable : VtValue(enable.UncheckedGet<int>() != 0);
}

bool IsOn(const VtValue &value, const bool fallback)
{
  return value.IsHolding<bool>() ? value.UncheckedGet<bool>() :
                                   VtValue::Cast<bool>(value).GetWithDefault(fallback);
}

}  // namespace

/* Per-object settings like in Blender's object properties. Karma's are for scenes set up for Karma
 * (and Houdini's SOP Import, which makes Gaussian splats invisible to shadows). */
const std::vector<HdCyclesObjectSettings::Row> &HdCyclesObjectSettings::Rows()
{
  static const std::vector<Row> rows = [] {
    std::vector<Row> rows;
    const auto addRay = [&](const char *name, uint ray, VtValue (*convert)(const VtValue &)) {
      rows.push_back(
          {TfToken(name), convert ? _tokens->karmaVisibility : TfToken(), convert, ray});
    };
    const auto addSocket = [&](const char *name,
                               const TfToken &karma = TfToken(),
                               VtValue(*convert)(const VtValue &) = nullptr) {
      rows.push_back({TfToken(std::string("cycles:object:") + name),
                      karma,
                      convert,
                      0,
                      Object::get_node_type()->find_input(ustring(name))});
      assert(rows.back().socket);
    };

    addRay("cycles:object:visible_camera",
           PATH_RAY_VISIBILITY_CAMERA,
           KarmaRayVisible<PATH_RAY_VISIBILITY_CAMERA>);
    addRay("cycles:object:visible_diffuse",
           PATH_RAY_VISIBILITY_DIFFUSE,
           KarmaRayVisible<PATH_RAY_VISIBILITY_DIFFUSE>);
    addRay("cycles:object:visible_glossy",
           PATH_RAY_VISIBILITY_GLOSSY,
           KarmaRayVisible<PATH_RAY_VISIBILITY_GLOSSY>);
    addRay("cycles:object:visible_transmission",
           PATH_RAY_VISIBILITY_TRANSMIT,
           KarmaRayVisible<PATH_RAY_VISIBILITY_TRANSMIT>);
    addRay("cycles:object:visible_volume_scatter",
           PATH_RAY_VISIBILITY_VOLUME_SCATTER,
           KarmaRayVisible<PATH_RAY_VISIBILITY_VOLUME_SCATTER>);
    addRay("cycles:object:visible_shadow",
           PATH_RAY_VISIBILITY_SHADOW,
           KarmaRayVisible<PATH_RAY_VISIBILITY_SHADOW>);
    addRay("cycles:object:visible_raycast", PATH_RAY_VISIBILITY_RAYCAST, nullptr);

    addSocket("is_shadow_catcher", _tokens->karmaHoldout, KarmaHoldout<2>);
    addSocket("use_holdout", _tokens->karmaHoldout, KarmaHoldout<1>);
    addSocket("is_caustics_caster");
    addSocket("is_caustics_receiver");
    addSocket("shadow_terminator_geometry_offset",
              TfToken("karma:object:smoothp"),
              KarmaShadowTerminator);
    addSocket("shadow_terminator_shading_offset");
    addSocket("ao_distance");
    addSocket("lightgroup", TfToken("karma:object:lpetag"), KarmaLpeTag);
    addSocket("pass_id");
    addSocket("dielectric_priority", _tokens->karmaPriority, KarmaPriority);
    addSocket("face_culling", TfToken("karma:object:cull_backface"), KarmaFaceCulling);
    addSocket("cryptomatte_name");
    addSocket("cryptomatte_asset");

    rows.push_back({_tokens->cyclesCameraCull});
    rows.push_back({_tokens->cyclesDistanceCull});
    rows.push_back({_tokens->cyclesOverrideHide});
    rows.push_back({TfToken(), _tokens->karmaCaustics, KarmaCausticsEnable});
    return rows;
  }();
  return rows;
}

bool HdCyclesObjectSettings::IsSharedGeometrySetting(const TfToken &primvar)
{
  return IsGeometrySetting(primvar) && primvar != _tokens->cyclesMotionBlur &&
         primvar != _tokens->motionPrimvars && primvar != _tokens->motionDisplacement &&
         IsInstanceSetting(primvar);
}

bool HdCyclesObjectSettings::IsInstanceSetting(const TfToken &primvar)
{
  /* Shaders read this one as an attribute of the instances. */
  static const TfToken decals("cycles:object:decals");
  return (IsCyclesSetting(primvar) && primvar != decals) || IsUnsupportedKarmaSetting(primvar) ||
         std::ranges::any_of(Rows(), [&](const Row &row) { return row.karma == primvar; });
}

HdCyclesObjectSettings::HdCyclesObjectSettings(const SdfPath &id,
                                               const HdPrimvarsSchema &own,
                                               std::vector<HdCyclesInstancer::Primvar> &instances)
{
  const std::vector<Row> &rows = Rows();
  const auto hasRow = [&](const TfToken &name) {
    return std::ranges::any_of(
        rows, [&](const Row &row) { return row.cycles == name || row.karma == name; });
  };
  const auto warnUnknown = [&](const TfToken &name) {
    if (IsCyclesSetting(name) && !hasRow(name) && !IsGeometrySetting(name)) {
      TF_WARN("Unknown Cycles object setting %s on %s", name.GetText(), id.GetText());
    }
  };

  /* The prim. */
  std::vector<std::pair<TfToken, VtValue>> values;
  for (const TfToken &name : PrimvarNamesAtInterpolation(own, HdInterpolationConstant)) {
    warnUnknown(name);
    if (hasRow(name) || IsUnsupportedKarmaSetting(name)) {
      values.emplace_back(name, ReadPrimvar(own, name));
      WarnUnsupportedKarmaSetting(name, values.back().second, id);
    }
  }
  const auto findOwn = [&](const TfToken &name) -> const VtValue * {
    const auto it = std::ranges::find(values, name, &std::pair<TfToken, VtValue>::first);
    return it == values.end() ? nullptr : &it->second;
  };

  static const TfToken karmaTraceSets[] = {TfToken("karma:object:custom_tracesets"),
                                           TfToken("karma:object:tracesets")};
  static const TfToken karmaSssTraceSet("karma:object:sss_traceset");
  /* The object is a member of its custom sets and of its SSS set, which random walk subsurface
   * traces against. */
  _sssTraceSet = KarmaTraceSetBits(ReadPrimvar(own, karmaSssTraceSet));
  _traceSets = _sssTraceSet;
  for (const TfToken &name : karmaTraceSets) {
    _traceSets |= KarmaTraceSetBits(ReadPrimvar(own, name));
  }

  /* Shaders read these as attributes of the geometry or the instances, of any interpolation. */
  static const TfToken karmaFakeCaustics[] = {TfToken("karma:object:fakecausticsbsdfenable"),
                                              TfToken("karma:object:fakecausticscolor"),
                                              TfToken("karma:object:fakecausticsopacity"),
                                              TfToken("karma:object:fakecausticsfresneldarken")};
  for (const TfToken &name : karmaFakeCaustics) {
    _fakeCaustics |= !ReadPrimvar(own, name).IsEmpty();
  }

  /* The instances. */
  for (HdCyclesInstancer::Primvar &pv : instances) {
    _fakeCaustics |= pv.width > 0 &&
                     TfStringStartsWith(pv.name.GetString(), "karma:object:fakecaustics");
    if (pv.elements.empty()) {
      continue;
    }
    if (IsUnsupportedKarmaSetting(pv.name)) {
      /* Once, for the first instance that has it on. */
      if (!findOwn(pv.name)) {
        std::ranges::any_of(pv.elements, [&](const VtValue &value) {
          return WarnUnsupportedKarmaSetting(pv.name, value, id);
        });
      }
      continue;
    }
    if (!findOwn(pv.name)) {
      warnUnknown(pv.name);
    }
    if (!hasRow(pv.name)) {
      continue;
    }
    InstanceSetting setting{{pv.name, 0, {}, std::move(pv.elements), true}, pv.constant};
    pv.elements.clear();
    if (std::ranges::all_of(setting.elements, [&](const VtValue &value) {
          return value == setting.elements.front();
        }))
    {
      if (setting.elements.front().IsEmpty()) {
        continue;
      }
      setting.elements.resize(1);
      setting.elements.shrink_to_fit();
    }
    else {
      setting.constant = false;
    }
    if (setting.name == _tokens->karmaVisibility) {
      for (VtValue &value : setting.elements) {
        if (!value.IsEmpty()) {
          value = KarmaRays(value);
        }
      }
    }
    _instances.push_back(std::move(setting));
  }
  const auto findInstance = [&](const TfToken &name) {
    const auto it = std::ranges::find(_instances, name, &HdCyclesInstancer::Primvar::name);
    return it == _instances.end() ? -1 : int(it - _instances.begin());
  };

  for (const Row &row : rows) {
    Source source{&row};
    if (const VtValue *const value = findOwn(row.cycles)) {
      source.own = *value;
    }
    if (const VtValue *const value = findOwn(row.karma); value && !value->IsEmpty()) {
      source.ownKarma = row.convert(row.karma == _tokens->karmaVisibility ? KarmaRays(*value) :
                                                                            *value);
    }
    source.instance = findInstance(row.cycles);
    source.instanceKarma = findInstance(row.karma);
    const auto varies = [&](const int index) { return index >= 0 && !_instances[index].constant; };
    source.varies = source.own.IsEmpty() && (varies(source.instance) ||
                                             (source.instance < 0 && source.ownKarma.IsEmpty() &&
                                              varies(source.instanceKarma)));
    if (!source.own.IsEmpty() || !source.ownKarma.IsEmpty() || source.instance >= 0 ||
        source.instanceKarma >= 0)
    {
      _sources.push_back(std::move(source));
    }
  }
  _fakeCaustics |= Find(_tokens->karmaCaustics) != nullptr;
  const VtValue *const ownPriority = findOwn(_tokens->karmaPriority);
  _karmaPriority = ownPriority && !ownPriority->IsEmpty() ?
                       !VtValue::Cast<int>(*ownPriority).IsEmpty() :
                       findInstance(_tokens->karmaPriority) >= 0;
}

const HdCyclesObjectSettings::Source *HdCyclesObjectSettings::Find(const Row &row) const
{
  const auto it = std::ranges::find(_sources, &row, &Source::row);
  return it == _sources.end() ? nullptr : &*it;
}

const HdCyclesObjectSettings::Source *HdCyclesObjectSettings::Find(const TfToken &setting) const
{
  const auto it = std::ranges::find_if(_sources, [&](const Source &source) {
    return (source.row->cycles.IsEmpty() ? source.row->karma : source.row->cycles) == setting;
  });
  return it == _sources.end() ? nullptr : &*it;
}

namespace {

/* Read lazily: for shared motion blur a fallback can mean walking the whole instancer chain. */
template<typename ReadPrim, typename ReadInstances>
VtValue ResolveSetting(ReadPrim readPrim, ReadInstances readInstances, const bool cyclesOnly = false)
{
  for (const bool karma : {false, true}) {
    if (const VtValue value = readPrim(karma); !value.IsEmpty()) {
      return value;
    }
    if (const VtValue value = readInstances(karma); !value.IsEmpty()) {
      return value;
    }
    if (cyclesOnly) {
      break;
    }
  }
  return {};
}

}  // namespace

HdCyclesObjectSettings::MotionSwitches HdCyclesObjectSettings::ReadMotionSwitches(
    const SdfPath &id, const HdPrimvarsSchema &own, const HdCyclesInstancer *instancer)
{
  const auto readSwitch = [&](const TfToken &cycles, const TfToken &karma, const bool fallback) {
    const auto readPrim = [&](const bool useKarma) {
      return ReadPrimvar(own, useKarma ? karma : cycles);
    };
    const auto readInstances = [&](const bool useKarma) -> VtValue {
      if (!instancer) {
        return {};
      }
      const std::vector<VtValue> values = instancer->ReadInstanceSetting(id,
                                                                        useKarma ? karma : cycles);
      if (values.empty()) {
        return {};
      }
      return VtValue(std::ranges::any_of(values, [](const VtValue &value) {
        return IsOn(value, true);
      }));
    };
    const VtValue value = ResolveSetting(readPrim, readInstances, karma.IsEmpty());
    return value.IsEmpty() ? fallback : IsOn(value, true);
  };
  return {readSwitch(_tokens->cyclesMotionBlur, _tokens->karmaMotionBlur, true),
          readSwitch(_tokens->motionPrimvars, TfToken(), false),
          readSwitch(_tokens->motionDisplacement, TfToken(), false)};
}

VtValue HdCyclesObjectSettings::At(const Source &source,
                                   const size_t instance,
                                   const bool cyclesOnly) const
{
  const auto readPrim = [&](const bool karma) { return karma ? source.ownKarma : source.own; };
  const auto readInstances = [&](const bool karma) -> VtValue {
    const int index = karma ? source.instanceKarma : source.instance;
    if (index < 0) {
      return {};
    }
    const VtValue &value = _instances[index].Element(instance);
    return karma && !value.IsEmpty() ? source.row->convert(value) : value;
  };
  return ResolveSetting(readPrim, readInstances, cyclesOnly);
}

VtValue HdCyclesObjectSettings::Get(const TfToken &setting, const size_t instance) const
{
  const Source *const source = Find(setting);
  return source ? At(*source, instance) : VtValue();
}

std::optional<float> HdCyclesObjectSettings::FakeCaustics(const size_t instance) const
{
  const Source *const enable = Find(_tokens->karmaCaustics);
  const VtValue enabled = enable ? At(*enable, instance) : VtValue();
  const Source *const caster = Find(_tokens->cyclesCaster);
  if (caster && IsOn(At(*caster, instance), false)) {
    /* Prototypes below a point instancer inherit its constant primvars: a value of the prim that
     * the instancer has too is the instancer's. */
    const auto fromInstancer = [&](const VtValue &own, const VtValue &shared) {
      return own.IsEmpty() || own == shared;
    };
    const auto shared = [&](const int index) {
      return index >= 0 && _instances[index].constantInterpolation ?
                 _instances[index].Element(0) :
                 VtValue();
    };
    const VtValue sharedEnable = enable ? shared(enable->instanceKarma) : VtValue();
    const bool samePrim = !enabled.IsEmpty() &&
                          fromInstancer(caster->own, shared(caster->instance)) ==
                              fromInstancer(enable->ownKarma,
                                            sharedEnable.IsEmpty() ?
                                                VtValue() :
                                                enable->row->convert(sharedEnable));
    if (!samePrim) {
      return 1.0f;
    }
  }
  if (!enabled.IsEmpty()) {
    return IsOn(enabled, false) ? 1.0f : 0.0f;
  }
  return _fakeCaustics ? std::optional(-1.0f) : std::nullopt;
}

bool HdCyclesObjectSettings::Varies(const TfToken &setting) const
{
  const Source *const source = Find(setting);
  return source && source->varies;
}

VtValue HdCyclesObjectSettings::GetCycles(const TfToken &setting, const size_t instance) const
{
  const Source *const source = Find(setting);
  return source ? At(*source, instance, true) : VtValue();
}

/* The object attribute KarmaFakeCaustics::objectAttribute, removed when unset. */
static void SetFakeCausticsAttribute(Scene *scene,
                                     Object *instance,
                                     const std::optional<float> value)
{
  static const ustring name(KarmaFakeCaustics::objectAttribute);
  const auto it = std::find_if(
      instance->attributes.begin() + 2,
      instance->attributes.end(),
      [&](const ParamValue &attribute) { return attribute.name() == name; });
  const std::optional<float> old = it != instance->attributes.end() ?
                                       std::optional(*static_cast<const float *>(it->data())) :
                                       std::nullopt;
  if (value == old) {
    return;
  }
  if (value) {
    SetObjectAttribute(instance, name, 1, &*value);
  }
  else {
    instance->attributes.erase(it);
  }
  /* Object attributes are no sockets: upload them again. */
  scene->object_manager->tag_update(scene, ObjectManager::OBJECT_MODIFIED);
}

/* Whether a bake object is this prim. A point instancer prototype matches by its USD path, as
 * FindBakeObject does. */
static bool IsBakePrim(const std::string &object, const SdfPath &id)
{
  return !object.empty() && (id.GetString() == object || UsdPrimPath(id.GetString()) == object);
}

std::function<void(Object *, size_t)> HdCyclesObjectSettings::VisibilitySetter(
    HdCyclesSession *session, const SdfPath &id, const bool visible) const
{
  /* Selected to Active, like Blender: the bake target (the baked instance) and the cage are
   * hidden from all rays, so they do not shadow or occlude the sources. The kernel shades the
   * source surfaces the bake object pass names and traces no ray to the target. SetBake()
   * resyncs the rprims, which restores them when the bake changes.
   * shortcut: hides every copy of the prototype (other instancers, its own path), not only the
   * one baked; track the baked object if scenes bake one of several. */
  const BakeSettings bake = session->GetBake();
  int bakeHidden = -1;
  if (bake.useSources()) {
    bakeHidden = IsBakePrim(bake.object, id) ? bake.instance : IsBakePrim(bake.cage, id) ? 0 : -1;
  }

  uint visibility = visible ? PATH_RAY_VISIBILITY_OBJECT_ALL : 0;
  std::vector<const Source *> perInstance;
  for (const Source &source : _sources) {
    if (source.row->ray == 0) {
      continue;
    }
    if (source.varies) {
      perInstance.push_back(&source);
    }
    else if (!IsOn(At(source, 0), true)) {
      visibility &= ~source.row->ray;
    }
  }
  /* Blender's object Culling settings (HdCyclesSession::CullObjects). */
  const Source *const cameraCull = Find(_tokens->cyclesCameraCull);
  const Source *const distanceCull = Find(_tokens->cyclesDistanceCull);
  /* Glass in front of the camera would cover the image with the override material. */
  const Source *const overrideHide = session->GetMaterialOverride().empty() ?
                                         nullptr :
                                         Find(_tokens->cyclesOverrideHide);

  return [=, this](Object *object, const size_t i) {
    const bool hidden = int(i) == bakeHidden ||
                        (overrideHide && IsOn(At(*overrideHide, i), false));
    uint rays = hidden ? 0 : visibility;
    for (const Source *source : perInstance) {
      if ((rays & source->row->ray) && !IsOn(At(*source, i), true)) {
        rays &= ~source->row->ray;
      }
    }
    session->SetObjectVisibility(object,
                                 rays,
                                 cameraCull && IsOn(At(*cameraCull, i), false),
                                 distanceCull && IsOn(At(*distanceCull, i), false));
  };
}

void ApplyObjectVisibility(HdCyclesSession *session,
                           const SdfPath &id,
                           const bool visible,
                           const HdCyclesObjectSettings &settings,
                           const std::vector<Object *> &objects)
{
  const auto setVisibility = settings.VisibilitySetter(session, id, visible);
  for (size_t i = 0; i < objects.size(); ++i) {
    setVisibility(objects[i], i);
  }
}

void ApplyObjectSettings(HdCyclesSession *session,
                         const SdfPath &id,
                         const bool visible,
                         const HdCyclesObjectSettings &settings,
                         const std::vector<Object *> &objects)
{
  /* While Karma priorities are used, dielectrics without one take Karma's default 0, the highest
   * priority, as in Karma. */
  session->SetKarmaDielectricPriority(id, settings._karmaPriority);
  session->SetKarmaFakeCaustics(id, settings._fakeCaustics);
  session->SetHideOnMaterialOverride(id, settings.Find(_tokens->cyclesOverrideHide) != nullptr);
  if (settings._traceSets) {
    session->WarnIfTraceSetsIgnored();
  }

  /* Looked up once, not for each of maybe millions of instances. */
  struct SocketValue {
    const SocketType *socket;
    const HdCyclesObjectSettings::Source *perInstance;
    VtValue value;
  };
  std::vector<SocketValue> sockets;
  for (const HdCyclesObjectSettings::Row &row : HdCyclesObjectSettings::Rows()) {
    if (row.socket) {
      const HdCyclesObjectSettings::Source *const source = settings.Find(row);
      const bool varies = source && source->varies;
      sockets.push_back({row.socket,
                         varies ? source : nullptr,
                         source && !varies ? settings.At(*source, 0) : VtValue()});
    }
  }

  /* Karma's fake caustics of the object (rm41 M3): shaders read its values as attributes of the
   * karma:object:* primvars, and whether it has them from KarmaFakeCaustics::objectAttribute. A
   * Cycles MNEE caustics caster has none unless causticsenable is authored (rm41 Q5): MNEE
   * already casts its shadow caustics, fake caustics would add the light again. */
  const bool fakeCausticsVary = settings.Varies(_tokens->cyclesCaster) ||
                                settings.Varies(_tokens->karmaCaustics);
  const std::optional<float> fakeCaustics = settings.FakeCaustics(0);

  /* Like Blender, the Shadow bake makes the baked instance a shadow catcher. */
  const BakeSettings bake = session->GetBake();
  const int bakeCatcher = session->BakesShadowCatcher() && IsBakePrim(bake.object, id) ?
                              bake.instance :
                              -1;

  /* All in one loop: with many instances each pass over the objects costs cache misses. */
  const auto setVisibility = settings.VisibilitySetter(session, id, visible);
  Scene *const scene = session->session->scene.get();
  const Object defaults;
  for (size_t i = 0; i < objects.size(); ++i) {
    Object *const object = objects[i];
    for (const SocketValue &socket : sockets) {
      const VtValue own = socket.perInstance ? settings.At(*socket.perInstance, i) : VtValue();
      const VtValue &value = socket.perInstance ? own : socket.value;
      if (value.IsEmpty()) {
        /* Not set_default_value(), which does not mark a change. */
        object->set_value(*socket.socket, defaults, *socket.socket);
      }
      else {
        SetNodeValue(object, *socket.socket, value);
      }
    }
    /* Always, so that a removed primvar clears them. */
    object->set_trace_set_membership(settings._traceSets);
    object->set_sss_trace_set(settings._sssTraceSet);

    SetFakeCausticsAttribute(
        scene, object, fakeCausticsVary ? settings.FakeCaustics(i) : fakeCaustics);
    if (int(i) == bakeCatcher) {
      object->set_is_shadow_catcher(true);
    }
    setVisibility(object, i);
  }
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
