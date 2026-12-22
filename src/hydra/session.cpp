/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/session.h"
#include "hydra/bake.h"
#include "hydra/light.h"
#include "hydra/material.h"
#include "hydra/render_buffer.h"
#include "hydra/util.h"
#include "bvh/params.h"
#include "scene/camera.h"
#include "scene/object.h"
#include "scene/scene.h"
#include "scene/shader.h"
// Have to include shader.h before background.h so that 'set_shader' uses the correct 'set'
// overload taking a 'Node *', rather than the one taking a 'bool'
#include "scene/background.h"
#include "scene/film.h"
#include "scene/integrator.h"
#include "scene/light.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"

#include "hydra/deep_output.h"
#include "hydra/dome_texture.h"
#include "session/buffers.h"
#include "session/session.h"
#include "session/tile.h"
#include "util/log.h"
#include "util/path.h"
#include "util/string.h"
#include "util/time.h"
#ifdef _WIN32
#  include "util/windows.h"
#elif defined(__linux__)
#  include <sys/syscall.h>
#  include <unistd.h>
#endif

#include <pxr/base/arch/export.h>
#include <pxr/base/tf/getenv.h>
#include <pxr/base/tf/hash.h>
#include <pxr/imaging/hd/renderBuffer.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cfloat>
#include <cstring>
#include <iostream>
#include <numeric>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

const std::unordered_map<TfToken, PassType, TfToken::HashFunctor> kAovToPass = {
    {HdAovTokens->color, PASS_COMBINED},
    {HdAovTokens->depth, PASS_DEPTH},
    {HdAovTokens->normal, PASS_NORMAL},
    // Written by every shader from object attributes (HdCyclesMaterial::FinishGraph)
    {HdAovTokens->primId, PASS_AOV_VALUE},
    {HdAovTokens->instanceId, PASS_AOV_VALUE},
    // Source names of Karma's render vars (Karma Render Settings LOP)
    {TfToken("ray:hitP"), PASS_POSITION},
    {TfToken("ray:hitPz"), PASS_DEPTH},
    {TfToken("ray:hitN"), PASS_NORMAL},
    // Karma's per-gprim ID: the primId AOV. Its ray:primid (per polygon) is a geometry value.
    {TfToken("ray:objectid"), PASS_AOV_VALUE},
    // Converted to Karma's open to close shutter displacement by the output driver
    {TfToken("ray:motionvector"), PASS_MOTION},
    {TfToken("st"), PASS_UV},
    {TfToken("ray:pixelsamples"), PASS_SAMPLE_COUNT},
    // Karma's CPU Time (Cycles: milliseconds) and Indirect Ray Count, sums over the samples
    {TfToken("stat:cputime"), PASS_RENDER_TIME},
    {TfToken("stat:indirectraycount"), PASS_INDIRECT_RAY_COUNT},
    {TfToken("AO"), PASS_AO},
    // Karma Texture Baker's normals (world, tangent space) and position
    {TfToken("N"), PASS_NORMAL},
    {TfToken("Nt"), PASS_NORMAL},
    {TfToken("__bake_P"), PASS_POSITION},
    // Blender's view layer pass names where they differ from Cycles' (USD Nodes' render vars for
    // Cycles). Only names no shader AOV is likely to have: these are looked up before shader AOVs,
    // so Blender's z, vector, emit, environment and ambient_occlusion are not mapped.
    {TfToken("object_index"), PASS_OBJECT_ID},
    {TfToken("material_index"), PASS_MATERIAL_ID},
};

// Light path expressions of Karma's AOVs that a Cycles pass holds exactly. Every other expression
// is a PASS_LPE pass, written by the LPE engine (scene/film_lpe.cpp, kernel/film/lpe.h).
const std::unordered_map<string, PassType> kLpeToPass = {
    {"C.*[LO]", PASS_COMBINED},
    // Seen directly: lights, geometry lights and the dome (visible lights pass), and the other
    // emissive objects (emission pass, without the lights then)
    {"CL", PASS_VISIBLE_LIGHTS},
    {"C<L>", PASS_VISIBLE_LIGHTS},
    {"CO", PASS_EMISSION},
    {"C<O>", PASS_EMISSION},
};

// A light path expression without spaces, but in quoted tags, which keep them (tag "key light"):
// one pass per distinct expression.
string NormalizeLpe(const string &authored)
{
  string lpe;
  bool quoted = false;
  for (const char c : authored) {
    quoted ^= c == '\'';
    if (c != ' ' || quoted) {
      lpe += c;
    }
  }
  return lpe;
}

// Karma's shadow of an expression X, made of the passes of X and `unoccluded;X`
const char *const kLpeShadowPrefix = "shadow;";

// Splits Karma's `shadow;X` and `holdout;shadow;X` (`holdouts;` is Karma's alias) into the
// prefix before `shadow;` and X. False for other expressions.
bool SplitLpeShadow(const string &lpe, string &prefix, string &expr)
{
  const size_t at = lpe.find(kLpeShadowPrefix);
  if (at == string::npos) {
    return false;
  }
  prefix = lpe.substr(0, at);
  expr = lpe.substr(at + strlen(kLpeShadowPrefix));
  return prefix.empty() || prefix == "holdout;" || prefix == "holdouts;";
}

// Karma's `holdout;` (or `holdouts;`) among the prefixes
bool IsHoldoutLpe(const string &lpe)
{
  for (size_t begin = 0, end; (end = lpe.find(';', begin)) != string::npos; begin = end + 1) {
    const string prefix = lpe.substr(begin, end - begin);
    if (prefix == "holdout" || prefix == "holdouts") {
      return true;
    }
  }
  return false;
}

// The coverage of holdouts, the alpha of Karma's `holdout;` render vars (film_lpe.cpp)
const char *const kLpeHoldoutCoverage = "holdoutcoverage;C";

// Karma's `!X` (after the prefixes), which the output driver writes as 1 - X
bool IsNegatedLpe(const string &lpe)
{
  const size_t at = lpe.rfind(';');
  return lpe.compare(at == string::npos ? 0 : at + 1, 1, "!") == 0;
}

PassType LpeToPassType(const string &lpe)
{
  const auto it = kLpeToPass.find(NormalizeLpe(lpe));
  return it != kLpeToPass.end() ? it->second : PASS_LPE;
}

// Why the LPE engine writes nothing for each of the expressions (sorted, as Film compiles them),
// or an empty string. One compile: the engine logs each dropped expression once (KNOWN_ISSUES #131).
std::vector<string> LpeErrors(const std::vector<string> &lpes)
{
  vector<std::pair<ustring, int>> all;
  for (const string &lpe : lpes) {
    all.emplace_back(ustring(lpe), int(all.size()));
  }
  LpeTables tables;
  vector<string> failed;
  lpe_compile(all, tables, &failed);
  std::vector<bool> written(lpes.size(), false);
  for (const int2 &rule : tables.rule) {
    written[rule.x] = true;
  }

  // Parse errors, prefixes, the rule and state limits come from the compile; an expression
  // that compiled but is in no state's rules can never match.
  std::vector<string> errors(lpes.size());
  for (size_t i = 0; i < lpes.size(); i++) {
    if (!written[i]) {
      errors[i] = failed[i].empty() ? string("it can never match a light path") : failed[i];
    }
  }
  return errors;
}

// Expressions OSL compiles, but not as they read (its lpeparse.cpp parseCat): `|` joins only the
// two elements next to it, so `C[LO]|C.[LO]` is C([LO]|C).[LO] (black), and an expression that
// starts with a group ends with it, so `(C<RD>L)|(C<RG>L)` is C<RD>L. Empty when neither.
string LpeOslPitfall(const string &lpe)
{
  string expr = lpe.substr(lpe.rfind(';') == string::npos ? 0 : lpe.rfind(';') + 1);
  if (!expr.empty() && expr[0] == '!') {
    expr.erase(0, 1);
  }
  const string joins =
      "'|' joins only the two events next to it, not the sequences around it; write a choice "
      "of single events in a group, C(<RD>|<RG>)L, or a repetition, C.{0,1}[LO] for "
      "C[LO]|C.[LO]";
  struct Group {
    int elements = 0;
    int ors = 0;
  };
  vector<Group> groups(1);
  // End of the leading group when the expression starts with one
  size_t leading_end = string::npos;
  for (size_t i = 0; i < expr.size(); i++) {
    const char c = expr[i];
    if (c == '(') {
      groups.emplace_back();
      continue;
    }
    if (c == ')') {
      if (groups.size() < 2) {
        return string();  // unbalanced: the parser reports it
      }
      const Group group = groups.back();
      groups.pop_back();
      if (group.ors && group.elements > group.ors + 1) {
        return joins;
      }
      groups.back().elements++;
      if (groups.size() == 1 && expr[0] == '(' && leading_end == string::npos) {
        leading_end = i;
      }
      continue;
    }
    if (c == '|') {
      groups.back().ors++;
      continue;
    }
    if (leading_end != string::npos) {
      return "only the leading group " + expr.substr(0, leading_end + 1) +
             " is read, the rest is ignored";
    }
    if (c == '*' || c == '+' || c == '?' || c == '{') {
      if (c == '{') {
        i = std::min(expr.find('}', i), expr.size());
      }
      continue;  // modifiers of the element before
    }
    // An element: an event <...>, a list [...] (holding events), a quoted label or a symbol
    if (c == '<' || c == '[' || c == '\'') {
      const char close = c == '<' ? '>' : c == '[' ? ']' : '\'';
      bool quoted = false;
      int events = 0;
      for (i++; i < expr.size(); i++) {
        if (expr[i] == '\'') {
          if (close == '\'') {
            break;
          }
          quoted = !quoted;
        }
        else if (quoted) {
        }
        else if (close == ']' && expr[i] == '<') {
          events++;
        }
        else if (close == ']' && expr[i] == '>') {
          events--;
        }
        else if (expr[i] == close && (close != ']' || events == 0)) {
          break;
        }
      }
    }
    groups.back().elements++;
  }
  const Group &top = groups[0];
  return groups.size() == 1 && top.ors && top.elements > top.ors + 1 ? joins : string();
}

string GetAovSetting(const HdRenderPassAovBinding &aovBinding, const TfToken &key)
{
  const auto it = aovBinding.aovSettings.find(key);
  if (it == aovBinding.aovSettings.end()) {
    return string();
  }
  if (it->second.IsHolding<TfToken>()) {
    return it->second.UncheckedGet<TfToken>().GetString();
  }
  return it->second.IsHolding<string>() ? it->second.UncheckedGet<string>() : string();
}

// Light path expression of a render var: husk passes it in the AOV settings, others as an
// "lpe:" AOV or source name. An empty one is a mistake, not another kind of render var.
std::optional<string> GetLpe(const HdRenderPassAovBinding &aovBinding)
{
  const string sourceName = GetAovSetting(aovBinding, TfToken("sourceName"));
  if (GetAovSetting(aovBinding, TfToken("sourceType")) == "lpe") {
    return sourceName;
  }
  for (const string &name : {aovBinding.aovName.GetString(), sourceName}) {
    if (TfStringStartsWith(name, "lpe:")) {
      return name.substr(4);
    }
  }
  return std::nullopt;
}

// Source name of a render var: husk names AOVs after the render var prim and passes the source
// name in the AOV settings.
TfToken GetSourceName(const HdRenderPassAovBinding &aovBinding)
{
  const string sourceName = GetAovSetting(aovBinding, TfToken("sourceName"));
  return sourceName.empty() ? aovBinding.aovName : TfToken(sourceName);
}

// Cryptomatte render vars have Blender's layer names, "CryptoObject00", "CryptoMaterial01", ...
// with two ranks per layer. The refracted Cryptomatte (seen through glass) has "Refract" after
// the type: "CryptoObjectRefract00", ...
struct CryptomatteLayer {
  const char *prefix;
  CryptomatteType type;
  bool refract;
};
const CryptomatteLayer kCryptomatteTypes[] = {
    {"CryptoObject", CRYPT_OBJECT, false},
    {"CryptoMaterial", CRYPT_MATERIAL, false},
    {"CryptoAsset", CRYPT_ASSET, false},
    {"CryptoObjectRefract", CRYPT_OBJECT, true},
    {"CryptoMaterialRefract", CRYPT_MATERIAL, true},
    {"CryptoAssetRefract", CRYPT_ASSET, true},
};

bool ParseCryptomatte(const string &name, CryptomatteType &type, int &index, bool &refract)
{
  for (const CryptomatteLayer &layer : kCryptomatteTypes) {
    const size_t length = strlen(layer.prefix);
    if (name.size() == length + 2 && TfStringStartsWith(name, layer.prefix) &&
        isdigit(name[length]) && isdigit(name[length + 1]))
    {
      type = layer.type;
      refract = layer.refract;
      index = std::stoi(name.substr(length));
      return true;
    }
  }
  return false;
}

// Render vars with the source name "lightgroup:<name>" are the combined pass of a light group:
// the lights and objects whose "lightgroup" setting is <name>.
const char *const kLightgroupPrefix = "lightgroup:";
// USD Nodes (Blender add-on) writes "lightgroup_<name>": a light group only when the scene has
// one of that name, else a shader AOV as before.
const char *const kUsdNodesLightgroupPrefix = "lightgroup_";

// The viewport light mix keeps 3-4 floats per pixel per group in host memory (200 MB at 1080p)
const size_t kMaxLightMixGroups = 16;

// The light groups of the objects, lights and the world
std::set<std::string> SceneLightgroups(const Scene *scene)
{
  std::set<std::string> groups;
  for (const Object *object : scene->objects) {
    if (!object->get_lightgroup().empty()) {
      groups.insert(object->get_lightgroup().string());
    }
  }
  if (!scene->background->get_lightgroup().empty()) {
    groups.insert(scene->background->get_lightgroup().string());
  }
  return groups;
}

// Whether a render var's source name selects a light group, and which one in `lightgroup` (empty
// for "lightgroup:", the combined pass).
bool LightgroupOf(const string &sourceName,
                  const std::unordered_set<string> &sceneLightgroups,
                  string &lightgroup)
{
  if (TfStringStartsWith(sourceName, kLightgroupPrefix)) {
    lightgroup = sourceName.substr(strlen(kLightgroupPrefix));
    return true;
  }
  if (TfStringStartsWith(sourceName, kUsdNodesLightgroupPrefix)) {
    const string name = sourceName.substr(strlen(kUsdNodesLightgroupPrefix));
    if (sceneLightgroups.count(name)) {
      lightgroup = name;
      return true;
    }
  }
  return false;
}

// Light path expressions, light groups, Hydra AOVs, then Cycles pass names ("diffuse_direct",
// "mist", ...), then shader AOVs written by the AOV Output node, matched by name.
PassType AovToPassType(const HdRenderPassAovBinding &aovBinding,
                       const std::unordered_set<string> &sceneLightgroups)
{
  if (const std::optional<string> lpe = GetLpe(aovBinding)) {
    return LpeToPassType(*lpe);
  }

  const TfToken sourceName = GetSourceName(aovBinding);
  const string &name = sourceName.GetString();
  string lightgroup;
  if (LightgroupOf(name, sceneLightgroups, lightgroup)) {
    return PASS_COMBINED;
  }

  const PassType type = HdCyclesSession::GetPassType(sourceName);
  if (type != PASS_NONE) {
    return type;
  }

  // Other Karma ray values are not supported, but for the geometry values every shader writes
  if (TfStringStartsWith(name, "ray:") && !HdCyclesMaterial::IsGeometryAOV(name)) {
    return PASS_NONE;
  }

  // Shader AOVs, and primvars (or geometry values) written to an AOV by every shader
  const HdFormat format = aovBinding.renderBuffer ? aovBinding.renderBuffer->GetFormat() :
                                                    HdFormatInvalid;
  return HdGetComponentCount(format) == 1 ? PASS_AOV_VALUE : PASS_AOV_COLOR;
}

// The primvar (or geometry value) that every shader writes to the AOV, empty for others
string GetAovPrimvar(const HdRenderPassAovBinding &aovBinding)
{
  return HdCyclesSession::GetPrimvar(GetSourceName(aovBinding).GetString(),
                                     TfToken(GetAovSetting(aovBinding, TfToken("sourceType"))));
}

// Shader AOV passes are matched to AOV Output nodes by name, primvar AOVs get their own
string GetShaderAovPassName(const HdRenderPassAovBinding &aovBinding)
{
  if (!GetAovPrimvar(aovBinding).empty()) {
    return HdCyclesMaterial::GetPrimvarPassName(aovBinding.aovName.GetString());
  }
  // Karma's object ID is the primId AOV every shader writes
  const TfToken sourceName = GetSourceName(aovBinding);
  return sourceName == "ray:objectid" ? HdAovTokens->primId.GetString() : sourceName.GetString();
}

// Whether a render var asks to be denoised: its driver:parameters:aov:cycles:denoise setting, or
// else Karma's denoise image filter names it (by render var or husk AOV name).
bool AovWantsDenoise(const HdRenderPassAovBinding &aovBinding,
                     const std::vector<string> &denoiseAovs)
{
  const auto it = aovBinding.aovSettings.find(TfToken("driver:parameters:aov:cycles:denoise"));
  if (it != aovBinding.aovSettings.end()) {
    return VtValue::Cast<bool>(it->second).GetWithDefault(false);
  }
  const string names[] = {aovBinding.aovName.GetString(),
                          GetAovSetting(aovBinding, TfToken("driver:parameters:aov:husk:name")),
                          GetAovSetting(aovBinding, TfToken("driver:parameters:aov:name"))};
  for (const string &name : names) {
    if (!name.empty() &&
        std::find(denoiseAovs.begin(), denoiseAovs.end(), name) != denoiseAovs.end())
    {
      return true;
    }
  }
  return false;
}

// Karma's "Create Separate Denoised AOVs": the denoise image filter names the `<name>_denoise`
// copy of a render var, and the render var itself stays noisy.
bool AovHasDenoisedCopy(const HdRenderPassAovBinding &aovBinding,
                        const std::vector<string> &denoiseAovs)
{
  const string names[] = {aovBinding.aovName.GetString(),
                          GetAovSetting(aovBinding, TfToken("driver:parameters:aov:husk:name")),
                          GetAovSetting(aovBinding, TfToken("driver:parameters:aov:name"))};
  for (const string &name : names) {
    if (!name.empty() && std::find(denoiseAovs.begin(), denoiseAovs.end(), name + "_denoise") !=
                             denoiseAovs.end())
    {
      return true;
    }
  }
  return false;
}

}  // namespace

bool HdCyclesSession::IsPerSampleAov(const TfToken &sourceName)
{
  return sourceName == "stat:cputime" || sourceName == "stat:indirectraycount";
}

string HdCyclesSession::GetPrimvar(const string &sourceName, const TfToken &sourceType)
{
  if (GetPassType(TfToken(sourceName)) != PASS_NONE) {
    return string();
  }
  if (HdCyclesMaterial::IsGeometryAOV(sourceName)) {
    return sourceName;
  }
  if (TfStringStartsWith(sourceName, "primvars:")) {
    return sourceName.substr(strlen("primvars:"));
  }
  return sourceType == "primvar" ? sourceName : string();
}

TfToken HdCyclesSession::GetAovSourceName(const HdRenderPassAovBinding &aovBinding)
{
  return GetSourceName(aovBinding);
}

bool HdCyclesSession::IsHoldoutShadow(const HdRenderPassAovBinding &aovBinding)
{
  string prefix;
  string expr;
  return SplitLpeShadow(NormalizeLpe(GetLpe(aovBinding).value_or(string())), prefix, expr) &&
         !prefix.empty();
}

PassType HdCyclesSession::GetPassType(const TfToken &aovName)
{
  const auto hydraAov = kAovToPass.find(aovName);
  if (hydraAov != kAovToPass.end()) {
    return hydraAov->second;
  }
  if (TfStringStartsWith(aovName.GetString(), "lpe:")) {
    return LpeToPassType(aovName.GetString().substr(4));
  }
  const NodeEnum *passTypes = Pass::get_type_enum();
  if (passTypes->exists(ustring(aovName.GetString()))) {
    const PassType type = PassType((*passTypes)[aovName.GetText()]);
    // Shader AOV passes need a name of their own, LPE passes an expression, and cryptomatte needs
    // film settings
    if (type != PASS_AOV_COLOR && type != PASS_AOV_VALUE && type != PASS_LPE &&
        type != PASS_CRYPTOMATTE && type != PASS_CRYPTOMATTE_REFRACT &&
        type != PASS_CRYPTOMATTE_REFRACT_WEIGHT)
    {
      return type;
    }
  }
  return PASS_NONE;
}

unsigned long NativeThreadId()
{
#ifdef _WIN32
  return GetCurrentThreadId();
#elif defined(__linux__)
  return static_cast<unsigned long>(syscall(SYS_gettid));
#else
  return 0;
#endif
}

SceneLock::SceneLock(const HdRenderParam *renderParam, const bool tryLock)
    : scene(static_cast<const HdCyclesSession *>(renderParam)->session->scene.get()),
      session(const_cast<HdCyclesSession *>(static_cast<const HdCyclesSession *>(renderParam))),
      sceneLock(scene->mutex, std::defer_lock)
{
  /* HD_CYCLES_TIMING_LOCK: how long Hydra's thread waits for the session thread's scene update,
   * summed per sync and printed by CommitResources. */
  static const bool timeLock = TfGetenvBool("HD_CYCLES_TIMING_LOCK", false);
  const double start = timeLock ? time_dt() : 0.0;
  if (tryLock) {
    if (!sceneLock.try_lock()) {
      if (timeLock) {
        ++session->deferredSyncs;
      }
      return;
    }
  }
  else {
    sceneLock.lock();
  }
  if (timeLock) {
    waitedMs = (time_dt() - start) * 1000.0;
    const int64_t us = int64_t(waitedMs * 1000.0);
    ++session->lockWaits;
    session->lockWaitUs += us;
    /* Unsynchronized maximum: a timing aid, a concurrent wait may be missed. */
    if (us > session->lockWaitMaxUs) {
      session->lockWaitMaxUs = us;
      session->lockWaitMaxThread = NativeThreadId();
    }
  }

  /* The session thread unlocks the scene while it loads kernels (Scene::device_update), then
   * uploads the shaders it compiled before and clears their update tags: changes made meanwhile
   * are lost (black surfaces, unwritten shader AOVs) unless it redoes the update. */
  scene->scene_updated_while_loading_kernels = true;
  session->lockedSinceCommit = true;
}

SceneLock::~SceneLock()
{
  if (!sceneLock.owns_lock()) {
    return;
  }
  /* Still locked: the session thread can clear the update tags as soon as the lock is released,
   * before the render pass checks them to reset the render. */
  if (!scene->need_reset()) {
    return;
  }
  static const bool timeLock = TfGetenvBool("HD_CYCLES_TIMING_LOCK", false);
  /* Viewport: restart the render now, not at the next redraw, so the session thread does not go
   * on with the old samples. Not while it loads kernels with the scene unlocked: the render pass
   * limits those resets. A reset that is still pending costs nothing more. */
  static const bool resetAtSync = TfGetenvBool("HD_CYCLES_RESET_AT_SYNC", false);
  if (resetAtSync && session->syncResetBuffer && !scene->loading_kernels) {
    const double start = timeLock ? time_dt() : 0.0;
    Session *const cyclesSession = session->session;
    cyclesSession->reset(cyclesSession->params, *session->syncResetBuffer);
    /* After the cancel: a last write of the old render must not mark the new one converged. The
     * new render cannot write before the scene is unlocked. */
    session->ResetConverged();
    session->syncReset = true;
    if (timeLock) {
      printf("hdCycles timing: reset at the sync, waited %.3f ms for the render (thread %lu)\n",
             (time_dt() - start) * 1000.0,
             NativeThreadId());
    }
    return;
  }
  session->sceneChanged = true;
  if (timeLock && session->sceneChangedTime == 0.0) {
    session->sceneChangedTime = time_dt();
  }
}

HdCyclesSession::HdCyclesSession(Session *session_, const bool keep_nodes)
    : session(session_), keep_nodes(keep_nodes), _ownCyclesSession(false)
{
}

HdCyclesSession::HdCyclesSession(const SessionParams &params, const SceneParams &scene_params)
    : keep_nodes(false), _ownCyclesSession(true)
{
  CreateSession(params, scene_params);
}

HdCyclesSession::~HdCyclesSession()
{
  if (_ownCyclesSession) {
    /* Scene destruction releases all remaining nodes in dependency order. */
    delete session;
  }
  else {
    const SceneLock lock(this);
    FlushDeletedNodes();
  }
}

/* The default world. Every color needs a new graph: compiling a black one removes its Background
 * node, and a graph compiles only once. */
static unique_ptr<ShaderGraph> ConstantWorldGraph(const float3 color)
{
  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();

  BackgroundNode *bgNode = graph->create_node<BackgroundNode>();
  bgNode->set_color(color);

  graph->connect(bgNode->output("Background"), graph->output()->input("Surface"));

  return graph;
}

void HdCyclesSession::CreateSession(const SessionParams &params, const SceneParams &scene_params)
{
  session = new Session(params, scene_params);
  lockedSinceCommit = true;

  /* A render in several tiles writes them to a file, then the full image goes to the output driver
   * from it (like Blender after the render). Called by the session thread when the last tile is
   * done. */
  session->full_buffer_written_cb = [this](string_view filename) {
    const string path(filename);
    session->process_full_buffer_from_disk(path);
    path_remove(path);
  };
  /* Checkpoints of final renders (SetCheckpoint), from the session thread between works. */
  session->checkpoint_cb = [this](const RenderBuffers &buffers) {
    const std::lock_guard<std::mutex> lock(_checkpointMutex);
    if (_checkpoint.path.empty()) {
      return;
    }
    path_create_directories(_checkpoint.path);
    if (TileManager::write_full_buffer_to_disk(
            _checkpoint.path, buffers, _checkpointDenoise, _checkpointSettings))
    {
      _checkpointWritten = true;
      LOG_INFO << "Wrote checkpoint " << _checkpoint.path << " at sample "
               << buffers.params.samples;
    }
    else {
      LOG_WARNING << "Could not write checkpoint " << _checkpoint.path;
    }
  };

  Scene *const scene = session->scene.get();
  /* Cycles prints the time of each manager for every scene update. */
  if (TfGetenvBool("HD_CYCLES_TIMING_MATERIALS", false)) {
    scene->enable_update_stats();
  }

  // Create background with ambient light
  scene->default_background->set_graph(ConstantWorldGraph(one_float3()));
  scene->default_background->tag_update(scene);

  /* Karma's defaults where Cycles' differ: volumes without a material scatter white (Cycles' 0.5
   * grey), and Volume Limit 0 (Blender's Volume Bounces too, Cycles' 7) while the Cycles setting
   * is not authored (SetRenderSetting resets it to 0 when unset). */
  {
    unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();

    PrincipledVolumeNode *principled = graph->create_node<PrincipledVolumeNode>();
    principled->set_color(one_float3());

    graph->connect(principled->output("Volume"), graph->output()->input("Volume"));

    scene->default_volume->set_graph(std::move(graph));
    scene->default_volume->tag_update(scene);
  }
  scene->integrator->set_max_volume_bounce(0);

  UpdateDefaultSurface();

  _numDefaultShaders = scene->shaders.size();
}

bool HdCyclesSession::IsSessionUnused() const
{
  const Scene *const scene = session->scene.get();
  /* Nodes waiting in FlushDeletedNodes() count as deleted. */
  return _ownCyclesSession && scene->geometry.size() == _deletedGeometry.size() &&
         scene->objects.size() == _deletedObjects.size() &&
         scene->shaders.size() == _numDefaultShaders + _deletedShaders.size();
}

void HdCyclesSession::RecreateSession(const SessionParams &params, const SceneParams &scene_params)
{
  /* Scene destruction releases all nodes, also those waiting for deletion. */
  _deletedObjects.clear();
  _deletedGeometry.clear();
  _deletedShaders.clear();
  _cullObjects.clear();
  _cullBounds.clear();
  _instanceCategories.clear();
  _headlight = nullptr; /* UpdateScene() makes it again in the new scene. */
  _lastObjectCount = 0;
  _lastGeometryCount = 0;
  _studioWorld = nullptr;
  _studioObject = nullptr;
  /* The new session renders after the render pass resets it. */
  syncResetBuffer.reset();
  syncReset = false;
  {
    /* The new scene prints its warnings again. Its materials are all deleted (IsSessionUnused),
     * which removed their warnings already. */
    const std::lock_guard<std::mutex> lock(_materialWarningsMutex);
    _materialWarnings.clear();
    _storedMaterialWarnings = 0;
    _printedMaterialWarnings.clear();
  }
  /* Houdini reads the render stats on its UI thread while the first sync runs this. */
  _retiredSessions.emplace_back(session);
  CreateSession(params, scene_params);
  session->set_pause(_paused);
}

void HdCyclesSession::SetPause(const bool pause)
{
  _paused = pause;
  session->set_pause(pause);
}

void HdCyclesSession::DeleteNode(Object *node)
{
  _cullObjects.erase(node);
  _deletedObjects.insert(node);
}

void HdCyclesSession::SetObjectVisibility(Object *object,
                                          const uint visibility,
                                          const bool cameraCull,
                                          const bool distanceCull)
{
  /* shortcut: instance arrays are never culled (CullObjects tests the object transform, rows
   * have their own); cull per row or the bounds of all rows if scenes need it. */
  if ((!cameraCull && !distanceCull) || object->is_instance_array()) {
    _cullObjects.erase(object);
    object->set_visibility(visibility);
    return;
  }
  CullState &state = _cullObjects[object];
  state.visibility = visibility;
  state.camera = cameraCull;
  state.distance = distanceCull;
  object->set_visibility(state.culled ? 0 : visibility);
}

namespace {

/* Blender's BlenderObjectCulling::test_camera (blender/object_cull.cpp): the world bounding box
 * corners in NDC (0..1), corners behind the camera mirrored. */
bool CameraCulled(const Camera *camera, const float3 bb[8], const float margin)
{
  const ProjectionTransform &worldtondc = camera->worldtondc;
  float3 bb_min = make_float3(FLT_MAX);
  float3 bb_max = make_float3(-FLT_MAX);
  bool all_behind = true;
  for (int i = 0; i < 8; i++) {
    const float4 p = make_float4(bb[i].x, bb[i].y, bb[i].z, 1.0f);
    const float4 c = make_float4(
        dot(worldtondc.x, p), dot(worldtondc.y, p), dot(worldtondc.z, p), dot(worldtondc.w, p));
    float3 ndc = make_float3(c.x, c.y, c.z) / c.w;
    if (c.z < 0.0f) {
      ndc.x = 1.0f - ndc.x;
      ndc.y = 1.0f - ndc.y;
    }
    if (c.z >= -margin) {
      all_behind = false;
    }
    bb_min = min(bb_min, ndc);
    bb_max = max(bb_max, ndc);
  }
  if (all_behind) {
    return true;
  }
  return bb_min.x >= 1.0f + margin || bb_min.y >= 1.0f + margin || bb_max.x <= -margin ||
         bb_max.y <= -margin;
}

/* Blender's test_distance: the box point closest to the camera is further than the margin. */
bool DistanceCulled(const Camera *camera, const float3 bb[8], const float margin)
{
  const float3 camera_position = transform_get_column(&camera->get_matrix(), 3);
  float3 bb_min = make_float3(FLT_MAX);
  float3 bb_max = make_float3(-FLT_MAX);
  for (int i = 0; i < 8; i++) {
    bb_min = min(bb_min, bb[i]);
    bb_max = max(bb_max, bb[i]);
  }
  const float3 closest_point = max(min(bb_max, camera_position), bb_min);
  return len_squared(camera_position - closest_point) > margin * margin;
}

/* Stable sort of scene nodes, only when they are out of order. Returns whether it sorted. */
template<typename T, typename Less> bool SortNodes(unique_ptr_vector<T> &nodes, const Less &less)
{
  const size_t num = nodes.size();
  size_t i = 1;
  while (i < num && !less(nodes[i], nodes[i - 1])) {
    ++i;
  }
  if (i >= num) {
    return false;
  }
  /* Sort indices and allocate first: if either throws, no node has moved. The nodes before i are
   * in order (after an addition all but the new ones): sort the others and merge, which gives the
   * order of a stable sort of all of them. */
  std::vector<size_t> order(num);
  std::iota(order.begin(), order.end(), size_t(0));
  const auto lessIndex = [&](const size_t a, const size_t b) { return less(nodes[a], nodes[b]); };
  std::stable_sort(order.begin() + i, order.end(), lessIndex);
  std::inplace_merge(order.begin(), order.begin() + i, order.end(), lessIndex);
  std::vector<unique_ptr<T>> sorted(num);
  for (size_t j = 0; j < num; ++j) {
    sorted[j] = nodes.steal(order[j]);
  }
  for (size_t j = 0; j < num; ++j) {
    nodes.replace(j, std::move(sorted[j]));
  }
  return true;
}

bool IsLightGeometry(const Geometry *geom)
{
  return geom && geom->is_light();
}

/* Lights first, in their order, then by name (the prim path). The render index and the scene
 * index observer sync the light prims one after the other, by type and path, and that order
 * decides the samples and the first dome light of UpdateScene(): keep it. */
bool LightsFirstThenName(const Geometry *a,
                         const Geometry *b,
                         const ustring nameA,
                         const ustring nameB)
{
  const bool lightA = IsLightGeometry(a);
  const bool lightB = IsLightGeometry(b);
  if (lightA || lightB) {
    return lightA && !lightB;
  }
  return nameA != nameB && nameA.string() < nameB.string();
}

}  // namespace

void HdCyclesSession::SortSceneNodes()
{
  /* Hydra syncs the rprims in parallel, so their geometry and objects are created in a different
   * order in each run. The order gives the object and primitive indices, the BVH and the light
   * tree (the emitters of a leaf are sampled in this order), so renders with emissive meshes
   * were not reproducible. Sort them by prim path and instance (random_id) instead. Objects of
   * one prim with the same random_id (a hash collision) keep the order of their prim's sync,
   * which is sequential. Additions already tag a full object and geometry update. */
  Scene *const scene = session->scene.get();
  const double start = time_dt();
  const bool geometrySorted = SortNodes(scene->geometry, [](const Geometry *a, const Geometry *b) {
    return LightsFirstThenName(a, b, a->name, b->name);
  });
  if (geometrySorted) {
    scene->geometry_manager->tag_update(scene, GeometryManager::GEOMETRY_ADDED);
  }
  const bool objectsSorted = SortNodes(scene->objects, [](const Object *a, const Object *b) {
    if (a->name == b->name && !IsLightGeometry(a->get_geometry()) &&
        !IsLightGeometry(b->get_geometry()))
    {
      return a->get_random_id() < b->get_random_id();
    }
    return LightsFirstThenName(a->get_geometry(), b->get_geometry(), a->name, b->name);
  });
  if (objectsSorted) {
    scene->object_manager->tag_update(scene, ObjectManager::OBJECT_ADDED);
  }
  LOG_INFO << "hdCycles: scene order checked" << (geometrySorted ? ", geometry sorted" : "")
           << (objectsSorted ? ", objects sorted" : "") << " (" << scene->geometry.size()
           << " geometry, " << scene->objects.size() << " objects) in " << time_dt() - start
           << " s";
}

void HdCyclesSession::CullObjects(Scene *scene)
{
  if (_cullObjects.empty()) {
    return;
  }
  /* Like Blender: with Simplify, for perspective and orthographic cameras; final (husk) renders
   * only, the viewport would rebuild the BVH at every camera move. Distance 0 is off. */
  const CameraType type = scene->camera->get_camera_type();
  const bool supported = session->params.background && _culling.simplify &&
                         (type == CAMERA_PERSPECTIVE || type == CAMERA_ORTHOGRAPHIC);
  const bool sceneCamera = supported && _culling.useCameraCull;
  const bool sceneDistance = supported && _culling.useDistanceCull &&
                             _culling.distanceCullMargin != 0.0f;
  if (sceneCamera) {
    /* worldtondc of this camera (Blender's init_object). The update clears the camera's modified
     * flags, which Scene::update needs to upload the camera: tag it again. */
    const bool cameraModified = scene->camera->is_modified();
    scene->camera->update(scene);
    if (cameraModified) {
      scene->camera->tag_modified();
    }
  }

  /* Once per geometry in this call, also for instances of geometry that is not settled. */
  ++_cullPass;
  for (auto &[object, state] : _cullObjects) {
    const bool useCamera = sceneCamera && state.camera;
    const bool useDistance = sceneDistance && state.distance;
    bool culled = false;
    Geometry *const geom = object->get_geometry();
    if ((useCamera || useDistance) && geom) {
      /* Bounds are computed at the device update, after this: compute them here, again until
       * they come from device updated points (volume meshes, displacement and static transforms
       * change them there), then while the geometry is unchanged. */
      auto [it, inserted] = _cullBounds.try_emplace(geom);
      CullBounds &cached = it->second;
      if (cached.pass != _cullPass &&
          (inserted || !cached.settled || geom->is_modified() ||
           cached.transformApplied != geom->transform_applied))
      {
        cached.pass = _cullPass;
        geom->compute_bounds();
        cached.box = geom->bounds;
        cached.transformApplied = geom->transform_applied;
        cached.settled = !geom->is_modified() && cached.box.valid();
      }
      const BoundBox &box = cached.box;
      /* Geometry without bounds yet (volumes build their mesh at the device update) is kept. */
      if (box.valid()) {
        float3 bb[8];
        for (int i = 0; i < 8; i++) {
          const float3 corner = make_float3(i & 1 ? box.max.x : box.min.x,
                                            i & 2 ? box.max.y : box.min.y,
                                            i & 4 ? box.max.z : box.min.z);
          /* A static BVH moved the points of single user geometry to world space. */
          bb[i] = geom->transform_applied ? corner : transform_point(&object->get_tfm(), corner);
        }
        const bool cameraCulled = useCamera &&
                                  CameraCulled(scene->camera, bb, _culling.cameraCullMargin);
        const bool distanceCulled = useDistance &&
                                    DistanceCulled(scene->camera, bb, _culling.distanceCullMargin);
        /* Both on: culled only outside the view and far away. */
        culled = (cameraCulled && distanceCulled) || (cameraCulled && !useDistance) ||
                 (distanceCulled && !useCamera);
      }
    }
    if (culled != state.culled) {
      state.culled = culled;
      object->set_visibility(culled ? 0 : state.visibility);
      object->tag_update(scene);
    }
  }
}

bool HdCyclesSession::UseInstanceArray(const size_t count) const
{
  static const int env = TfGetenvInt("HD_CYCLES_INSTANCE_ARRAYS", -1);
  if (env == 0 || (env < 0 && (!_instanceArrays || count < size_t(_instanceArrayMin)))) {
    return false;
  }
  /* The layouts ObjectManager::device_update accepts arrays for. */
  const Scene *const scene = session->scene.get();
  const BVHLayout layout = BVHParams::best_bvh_layout(
      scene->params.bvh_layout,
      session->device->get_bvh_layout_mask(scene->dscene.data.kernel_features));
  return bvh_layout_supports_instance_arrays(layout);
}

void HdCyclesSession::DeleteNode(Geometry *node)
{
  _cullBounds.erase(node);
  _deletedGeometry.insert(node);
}

void HdCyclesSession::DeleteNode(Shader *node)
{
  _deletedShaders.emplace(node, node->name.string());
}

void HdCyclesSession::FlushDeletedNodes()
{
  Scene *const scene = session->scene.get();

  /* Batch deletion to avoid quadratic cost, in dependency order: objects reference
   * geometry, geometry references shaders. */
  if (!_deletedObjects.empty()) {
    scene->delete_nodes(_deletedObjects);
    _deletedObjects.clear();
  }
  if (!_deletedGeometry.empty()) {
    scene->delete_nodes(_deletedGeometry);
    _deletedGeometry.clear();
  }
  if (!_deletedShaders.empty()) {
    /* Cycles keeps deleted shaders, but no longer compiles them: geometry still using one would
     * render black. Hydra does not sync the binding of all geometry when its material goes
     * (geometry subsets, point instancer prototypes): the default shader instead, like a missing
     * material in HdCyclesGeometry::Sync. */
    set<Shader *> shaders;
    for (const auto &[shader, path] : _deletedShaders) {
      shaders.insert(shader);
    }
    for (Geometry *geom : scene->geometry) {
      const array<Node *> &used = geom->get_used_shaders();
      if (std::none_of(used.begin(), used.end(), [&](Node *node) {
            return _deletedShaders.count(static_cast<Shader *>(node)) != 0;
          }))
      {
        continue;
      }
      Shader *const fallback = geom->is_light()  ? scene->default_light :
                               geom->is_volume() ? scene->default_volume :
                                                   scene->default_surface;
      array<Node *> usedShaders = used;
      for (Node *&node : usedShaders) {
        const auto it = _deletedShaders.find(static_cast<Shader *>(node));
        if (it != _deletedShaders.end()) {
          node = fallback;
          AddUnboundGeometry(it->second, geom->name.string());
        }
      }
      fallback->tag_used(scene);
      geom->set_used_shaders(usedShaders);
      geom->tag_update(scene, false);
    }
    /* The world of a deleted light: UpdateScene() sets the next one. Before the counts are
     * cleared: a later change would take the count below zero, which Cycles takes for a used
     * shader. */
    if (shaders.count(scene->background->get_shader())) {
      scene->background->set_shader(scene->default_background);
    }
    scene->delete_nodes(shaders);
    /* Cycles keeps deleted shaders: release the images of their graphs. */
    for (Shader *shader : shaders) {
      shader->set_graph(make_unique<ShaderGraph>());
      shader->tag_update(scene);
    }
    _deletedShaders.clear();
    /* A material back at its path before this flush (an undo while the commit was deferred) found
     * no geometry to bind again in its first sync. */
    for (const Shader *shader : scene->shaders) {
      RequestRebind(shader->name.string());
    }
  }
}

/* Whether a closure output can emit light: a node with surface emission, or one that mixes or adds
 * closures that can (Shader::estimate_emission, which runs only when the shader compiles). */
static bool ClosureEmits(const ShaderOutput *output)
{
  if (!output) {
    return false;
  }
  ShaderNode *node = output->parent;
  if (node->type == EmissionNode::get_node_type()) {
    /* Not a constant zero emission, which compiling folds away. */
    const EmissionNode *emission = static_cast<const EmissionNode *>(node);
    return (node->input("Strength")->link || emission->get_strength() != 0.0f) &&
           (node->input("Color")->link || !is_zero(emission->get_color()));
  }
  if (node->has_surface_emission()) {
    return true;
  }
  return std::any_of(node->inputs.begin(), node->inputs.end(), [](const ShaderInput *input) {
    return input->type() == SocketType::CLOSURE && ClosureEmits(input->link);
  });
}

/* Whether an object that is not a light and not hidden from all rays has an emissive surface
 * shader. Read from the shader graphs (also before they compile), so emission edits count. */
static bool HasEmissiveObjects(const Scene *scene)
{
  std::set<const Node *> emissive;
  for (const Shader *shader : scene->shaders) {
    if (shader->graph && ClosureEmits(shader->graph->output()->input("Surface")->link)) {
      emissive.insert(shader);
    }
  }
  if (emissive.empty()) {
    return false;
  }
  return std::any_of(scene->objects.begin(), scene->objects.end(), [&](const Object *object) {
    const Geometry *geom = object->get_geometry();
    if (geom->is_light() || !(object->get_visibility() & PATH_RAY_VISIBILITY_ALL)) {
      return false;
    }
    const array<Node *> &shaders = geom->get_used_shaders();
    return std::any_of(shaders.begin(), shaders.end(), [&](const Node *shader) {
      return emissive.count(shader) != 0;
    });
  });
}

void HdCyclesSession::UpdateScene()
{
  Scene *const scene = session->scene.get();

  /* Nodes created since the last update: the scene only shrinks in FlushDeletedNodes() (and the
   * headlight / studio light below). Deletions alone keep a reproducible order (erase by swap). */
  const bool added = scene->objects.size() > _lastObjectCount ||
                     scene->geometry.size() > _lastGeometryCount;
  FlushDeletedNodes();
  if (added) {
    SortSceneNodes();
  }

  /* Without lights, emissive objects count as lights for the default world (no grey world). Their
   * shaders and objects change without a light update: decide again after every sync. */
  bool emissiveChanged = false;
  if (!_haveLights) {
    const bool emissive = HasEmissiveObjects(scene);
    emissiveChanged = emissive != _emissiveObjects;
    _emissiveObjects = emissive;
  }

  // Update background depending on presence of a background light. The session thread may have
  // cleared the light manager's tags since a light was added or removed.
  if (std::exchange(lightsChanged, false) || scene->light_manager->need_update() ||
      emissiveChanged)
  {
    const int overrideLighting = GetOverrideLighting();
    UpdateHeadlightNode(scene, overrideLighting == 2);
    /* The viewport's Dome Light Only (not an authored Override Lighting) uses the studio HDRI. Its
     * background is transparent (but for the studio light's World Opacity), also when Film >
     * Transparent is authored off: a lighting preview, like Karma's. */
    const bool viewportDome = overrideLighting == 3 && _overrideLighting == 0;
    const bool studio = viewportDome && !_studioLight.file.empty();
    UpdateStudioLight(scene, studio);

    /* Cycles has one world: several dome lights are added into it, like Karma adds them. The
     * first dome light in scene order samples it and gives its light settings (ray visibility,
     * Multiple Importance, light group) to the whole world. */
    std::vector<Object *> domeObjects;
    bool have_lights = meshLights > 0;
    for (Object *object : scene->objects) {
      if (!object->get_geometry()->is_light() || object == _studioObject) {
        continue;
      }

      have_lights = true;

      if (static_cast<Light *>(object->get_geometry())->is_background_light()) {
        domeObjects.push_back(object);
      }
    }
    if (!have_lights && _haveLights) {
      _emissiveObjects = HasEmissiveObjects(scene);
    }
    _haveLights = have_lights;
    /* Hidden dome lights have zero strength: they add nothing and do not sample the world,
     * unless all of them are hidden (a black world, as before). */
    const auto isVisible = [](const Object *object) {
      return static_cast<Light *>(object->get_geometry())->get_strength() != zero_float3();
    };
    const bool anyVisible = std::any_of(domeObjects.begin(), domeObjects.end(), isVisible);
    std::vector<Light *> domes;
    const Object *firstDome = nullptr;
    uint domeCamera = 0; /* The camera sees the world when it sees any of the domes. */
    for (const Object *object : domeObjects) {
      if (!anyVisible || isVisible(object)) {
        firstDome = firstDome ? firstDome : object;
        domeCamera |= object->get_visibility() & PATH_RAY_VISIBILITY_CAMERA;
        domes.push_back(static_cast<Light *>(object->get_geometry()));
      }
    }
    /* Override Lighting: no dome lights, the default world (which the domes' MIS stops using). */
    Light *background_light = domes.empty() || overrideLighting != 0 ? nullptr : domes.front();
    /* Like Blender (session.cpp bake), always bake with a transparent background: with an opaque
     * one the approximate shadow catcher adds a Background pass, which init_from_bake takes for
     * an Environment bake, so every pixel baked the world (no surface, no Shadow pass) as soon
     * as the scene had a shadow catcher. */
    const bool baking = !GetBakeObject().empty();

    for (const Object *object : domeObjects) {
      Light *light = static_cast<Light *>(object->get_geometry());
      const auto mis = _domeUseMis.find(light);
      /* Shadow Color only tints light sampling: a shadow-colored world samples even when
       * Multiple Importance is off. */
      const bool useMis = light == background_light &&
                          (mis == _domeUseMis.end() || mis->second ||
                           reduce_max(object->get_shadow_color()) > 0.0f);
      if (light->get_use_mis() != useMis) {
        light->set_use_mis(useMis);
        light->tag_update(scene);
      }
    }
    if (domes.size() < 2 && !_combinedWorldKey.empty()) {
      /* Release the images of the combined world. */
      _combinedWorldKey.clear();
      _combinedWorld->set_graph(make_unique<ShaderGraph>());
      _combinedWorld->tag_update(scene);
    }

    if (!background_light) {
      scene->background->set_shader(scene->default_background);
      /* Override Lighting Dome Light is a white dome, but camera rays see a transparent
       * background as in Karma (not opaque like a scene with a dome light). */
      const bool domeOverride = overrideLighting == 3;
      scene->background->set_transparent(_transparentBackground.value_or(true) || viewportDome ||
                                         baking);
      scene->background->set_visibility(PATH_RAY_VISIBILITY_ALL);
      scene->background->set_lightgroup(ustring());

      /* Set background color depending to non-zero value if there are no
       * lights in the scene, to match behavior of other renderers. Override Lighting: black but
       * for its Dome Light (white, strength 1). */
      const float3 color = domeOverride ? one_float3() :
                           (have_lights || _emissiveObjects || overrideLighting) ?
                                          zero_float3() :
                                          make_float3(0.5f);
      scene->default_background->set_graph(ConstantWorldGraph(color));
      /* Recompile: the shader kept its color from before (white world light after removing a
       * dome light while other lights stay). */
      scene->default_background->tag_update(scene);
    }
    else {
      // The light manager enables the background light (MIS) by the background shader: decide
      // again, the session thread may have updated the lights before the shader was set here.
      Shader *shader = domes.size() > 1 ? UpdateCombinedWorld(domes) :
                                          GetWorldShader(background_light);
      for (const Object *object : domeObjects) {
        Light *light = static_cast<Light *>(object->get_geometry());
        SetLightShader(light, light == background_light ? shader : GetWorldShader(light));
      }
      if (scene->background->get_shader() != shader) {
        scene->light_manager->tag_update(scene, LightManager::SHADER_MODIFIED);
      }
      scene->background->set_shader(shader);
      scene->background->set_transparent(_transparentBackground.value_or(false) || baking);
      /* Cycles takes the world's ray visibility from the background, not the light object. Camera
       * visibility too, like Blender's World: a dome's camera visibility defaults to visible. */
      scene->background->set_visibility(
          (firstDome->get_visibility() & ~PATH_RAY_VISIBILITY_CAMERA) | domeCamera);
      scene->background->set_lightgroup(firstDome->get_lightgroup());
    }
    /* After the default world above (the light manager follows its new light). */
    if (studio) {
      scene->background->set_shader(_studioWorld);
      scene->background->set_transparent(_studioLight.opacity == 0.0f || baking);
    }

    scene->background->tag_update(scene);
  }

  UpdateLightLinking();

  _lastObjectCount = scene->objects.size();
  _lastGeometryCount = scene->geometry.size();
}

void HdCyclesSession::UpdateHeadlightNode(Scene *scene, const bool enable)
{
  if (enable == (_headlight != nullptr)) {
    return;
  }
  if (!enable) {
    Light *light = static_cast<Light *>(_headlight->get_geometry());
    Shader *shader = static_cast<Shader *>(light->get_used_shaders()[0]);
    scene->delete_node(_headlight);
    scene->delete_node(light);
    scene->delete_node(shader);
    _headlight = nullptr;
    return;
  }

  /* A UsdLux distant light's default angle, 0.53 degrees; the strength is calibrated below. */
  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
  EmissionNode *emission = graph->create_node<EmissionNode>();
  emission->set_color(one_float3());
  emission->set_strength(1.0f);
  graph->connect(emission->output("Emission"), graph->output()->input("Surface"));
  Shader *shader = scene->create_node<Shader>();
  shader->name = "Override Lighting Headlight";
  shader->set_graph(std::move(graph));
  shader->tag_update(scene);

  SunLight *light = scene->create_node<SunLight>();
  light->name = shader->name;
  light->set_angle(0.53f * M_PI_F / 180.0f);
  /* shortcut: Karma's headlight is 1.91-1.98x a distant light of intensity 1 (T1 B4, no
   * documented value), measured factor; replace if Karma's headlight intensity is found. */
  light->set_strength(make_float3(1.95f));
  light->set_use_mis(true);
  array<Node *> usedShaders;
  usedShaders.push_back_slow(shader);
  light->set_used_shaders(usedShaders);
  light->tag_update(scene);

  _headlight = scene->create_node<Object>();
  _headlight->name = shader->name;
  _headlight->set_geometry(light);
  /* Like the lights (HdCyclesLight::Initialize). */
  _headlight->set_visibility(PATH_RAY_VISIBILITY_ALL & ~PATH_RAY_VISIBILITY_CAMERA);
  _headlight->set_is_shadow_catcher(true);
  UpdateHeadlight(scene);
  _headlight->tag_update(scene);
}

void HdCyclesSession::UpdateStudioLight(Scene *scene, const bool enable)
{
  if (!enable) {
    if (_studioObject) {
      Light *light = static_cast<Light *>(_studioObject->get_geometry());
      scene->delete_node(_studioObject);
      scene->delete_node(light);
      _studioObject = nullptr;
      /* Release its image, the shader is used again the next time. */
      _studioWorld->set_graph(make_unique<ShaderGraph>());
      _studioWorld->tag_update(scene);
    }
    return;
  }
  if (_studioObject && _studioLight == _studioBuilt) {
    return;
  }
  _studioBuilt = _studioLight;

  /* Blender's viewport studio light (BlenderSync::sync_world without the scene world): the image
   * lights the scene at its strength, camera rays see it times the opacity. Oriented like a dome
   * light of the stage (HdCyclesLight), turned around its pole. */
  Transform tfm = GetStageUpAxis() == TfToken("Z") ?
                      transform_identity() :
                      transform_rotate(-M_PI_2_F, make_float3(1.0f, 0.0f, 0.0f));
  tfm = tfm * transform_rotate(-M_PI_2_F, make_float3(0.0f, 0.0f, 1.0f));
  tfm = tfm * transform_rotate(_studioLight.rotation, make_float3(0.0f, 0.0f, 1.0f));

  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
  TextureCoordinateNode *coords = graph->create_node<TextureCoordinateNode>();
  coords->set_ob_tfm(tfm);
  coords->set_use_transform(true);
  EnvironmentTextureNode *texture = graph->create_node<EnvironmentTextureNode>();
  texture->set_filename(ustring(_studioLight.file));
  graph->connect(coords->output("Object"), texture->input("Vector"));
  /* strength + is_camera * strength * (opacity - 1) */
  LightPathNode *lightPath = graph->create_node<LightPathNode>();
  MathNode *strength = graph->create_node<MathNode>();
  strength->set_math_type(NODE_MATH_MULTIPLY_ADD);
  strength->set_value2(_studioLight.strength * (_studioLight.opacity - 1.0f));
  strength->set_value3(_studioLight.strength);
  graph->connect(lightPath->output("Is Camera Ray"), strength->input("Value1"));
  BackgroundNode *background = graph->create_node<BackgroundNode>();
  graph->connect(texture->output("Color"), background->input("Color"));
  graph->connect(strength->output("Value"), background->input("Strength"));
  graph->connect(background->output("Background"), graph->output()->input("Surface"));

  if (!_studioWorld) {
    _studioWorld = scene->create_node<Shader>();
    _studioWorld->name = "Viewport Studio Light";
  }
  _studioWorld->set_graph(std::move(graph));
  _studioWorld->tag_update(scene);

  /* A world light, so the image is importance sampled (Multiple Importance) like a dome. */
  if (!_studioObject) {
    BackgroundLight *light = scene->create_node<BackgroundLight>();
    light->name = _studioWorld->name;
    light->set_use_mis(true);
    array<Node *> usedShaders;
    usedShaders.push_back_slow(_studioWorld);
    light->set_used_shaders(usedShaders);
    light->tag_update(scene);

    _studioObject = scene->create_node<Object>();
    _studioObject->name = _studioWorld->name;
    _studioObject->set_geometry(light);
    _studioObject->tag_update(scene);
  }
}

void HdCyclesSession::UpdateHeadlight(Scene *scene)
{
  if (!_headlight) {
    return;
  }
  /* A distant light shines along its -Z, a Cycles camera looks along its +Z.
   * shortcut: panoramic cameras get the same flip, not their view centre; fix if lookdev needs
   * them. */
  _headlight->set_tfm(scene->camera->get_matrix() * transform_scale(1.0f, 1.0f, -1.0f));
  if (_headlight->is_modified()) {
    _headlight->tag_update(scene);
  }
}

void HdCyclesSession::SetWorldMaterial(Light *light, const WorldMaterial &world)
{
  const std::string &material = world.material;
  const auto it = _worldMaterials.find(light);
  if (it != _worldMaterials.end() && it->second.material == material &&
      (material.empty() ||
       (it->second.rotation == world.rotation && it->second.strength == world.strength &&
        it->second.saturation == world.saturation &&
        (it->second.visible == world.visible || GetWorldsOf(material).size() < 2))))
  {
    it->second.visible = world.visible;
    return;
  }
  const std::string oldMaterial = it != _worldMaterials.end() ? it->second.material : "";
  if (material != oldMaterial) {
    RemoveWorldSource(light);
  }
  _worldMaterials[light] = world;
  lightsChanged = true;
  /* Materials orient their sky and environment textures by the light they are the world of:
   * only the old and the new world material change. */
  RequestMaterialResync(oldMaterial);
  RequestMaterialResync(material);
}

void HdCyclesSession::RemoveWorldMaterial(Light *light)
{
  const auto it = _worldMaterials.find(light);
  if (it == _worldMaterials.end()) {
    return;
  }
  RequestMaterialResync(it->second.material);
  RemoveWorldSource(it->second.lightShader);
  RemoveWorldSource(light);
  _domeUseMis.erase(light);
  _worldMaterials.erase(it);
  lightsChanged = true;
}

void HdCyclesSession::ResyncWorldMaterials()
{
  for (const auto &[light, world] : _worldMaterials) {
    if (world.world) {
      RequestMaterialResync(world.material);
    }
  }
}

void HdCyclesSession::ReleaseWorldShader(Shader *shader)
{
  Scene *const scene = session->scene.get();
  RemoveWorldSource(shader);
  if (keep_nodes) {
    return;
  }
  if (scene->background->get_shader() == shader) {
    scene->background->set_shader(scene->default_background);
    scene->background->tag_update(scene);
    lightsChanged = true;
  }
  std::map<std::string, Shader *> lightShaders;
  for (const auto &[light, world] : _worldMaterials) {
    if (light->get_shader() == shader) {
      SetLightShader(light, world.lightShader);
      lightShaders[light->name.string()] = world.lightShader;
      lightsChanged = true;
      if (!world.world) {
        /* Its strength holds the color temperature of the material's lights (HdCyclesLight). */
        DeferSync(SdfPath(light->name.string()), world.sprimType);
      }
    }
  }
  /* Scaled instances of a light have their own Light (HdCyclesLightInstances) with a copy of its
   * shaders, by the light's name: they must not keep the deleted shader until the light syncs. */
  if (!lightShaders.empty()) {
    for (Geometry *geom : scene->geometry) {
      if (geom->is_light() && static_cast<Light *>(geom)->get_shader() == shader) {
        const auto it = lightShaders.find(geom->name.string());
        SetLightShader(static_cast<Light *>(geom),
                       it != lightShaders.end() ? it->second : scene->default_light);
      }
    }
  }
}

void HdCyclesSession::SetLightShader(Light *light, Shader *shader)
{
  if (light->get_shader() == shader) {
    return;
  }
  array<Node *> usedShaders(1);
  usedShaders[0] = shader;
  shader->tag_used(session->scene.get());
  light->set_used_shaders(usedShaders);
  light->tag_update(session->scene.get());
}

std::vector<std::pair<Light *, HdCyclesSession::WorldMaterial>> HdCyclesSession::GetWorldsOf(
    const std::string &material) const
{
  std::vector<std::pair<Light *, WorldMaterial>> worlds;
  for (const auto &[light, world] : _worldMaterials) {
    if (world.world && world.material == material) {
      worlds.emplace_back(light, world);
    }
  }
  std::sort(worlds.begin(), worlds.end(), [](const auto &a, const auto &b) {
    return a.second.visible != b.second.visible ? a.second.visible :
                                                  a.first->name.string() < b.first->name.string();
  });
  return worlds;
}

bool HdCyclesSession::IsLightMaterial(const std::string &material) const
{
  for (const auto &[light, world] : _worldMaterials) {
    if (!world.world && world.material == material) {
      return true;
    }
  }
  return false;
}

void HdCyclesSession::DeferSyncLightsOf(const std::string &material, const bool domes)
{
  for (const auto &[light, world] : _worldMaterials) {
    if ((domes || !world.world) && world.material == material) {
      DeferSync(SdfPath(light->name.string()), world.sprimType);
    }
  }
}

void HdCyclesSession::SetIgnoredMaterials(Light *light,
                                          const std::vector<std::string> &materials,
                                          const TfToken &sprimType)
{
  std::set<std::string> paths(materials.begin(), materials.end());
  paths.erase("");
  if (paths.empty()) {
    _ignoredMaterials.erase(light);
  }
  else {
    _ignoredMaterials[light] = {std::move(paths), sprimType};
  }
}

void HdCyclesSession::DeferSyncLightsIgnoring(const std::string &material)
{
  for (const auto &[light, ignored] : _ignoredMaterials) {
    if (ignored.first.count(material)) {
      DeferSync(SdfPath(light->name.string()), ignored.second);
    }
  }
}

Shader *HdCyclesSession::FindMaterialShader(const std::string &material) const
{
  for (Shader *shader : session->scene->shaders) {
    if (shader->name == material) {
      return shader;
    }
  }
  return nullptr;
}

void HdCyclesSession::AdjustWorld(ShaderGraph *graph, const float strength, const float saturation)
{
  if (strength == 1.0f && saturation == 1.0f) {
    return;
  }
  const auto adjust = [&](auto *closure) {
    if (saturation != 1.0f) {
      ShaderInput *color = closure->input("Color");
      HSVNode *hsv = graph->create_node<HSVNode>();
      hsv->set_saturation(saturation);
      if (ShaderOutput *source = color->link) {
        graph->disconnect(color);
        graph->connect(source, hsv->input("Color"));
      }
      else {
        hsv->set_color(closure->get_color());
      }
      graph->connect(hsv->output("Color"), color);
    }
    ShaderInput *strengthIn = closure->input("Strength");
    if (ShaderOutput *source = strengthIn->link) {
      MathNode *multiply = graph->create_node<MathNode>();
      multiply->set_math_type(NODE_MATH_MULTIPLY);
      multiply->set_value2(strength);
      graph->disconnect(strengthIn);
      graph->connect(source, multiply->input("Value1"));
      graph->connect(multiply->output("Value"), strengthIn);
    }
    else {
      closure->set_strength(closure->get_strength() * strength);
    }
  };
  /* The closures of the world surface: an Emission shader is a background too, but in the Volume
   * output it is the light of the world volume, which stays. */
  std::set<ShaderNode *> visited;
  std::vector<ShaderNode *> pending;
  const auto visit = [&](const ShaderInput *input) {
    if (input->link && visited.insert(input->link->parent).second) {
      pending.push_back(input->link->parent);
    }
  };
  visit(graph->output()->input("Surface"));
  while (!pending.empty()) {
    ShaderNode *const node = pending.back();
    pending.pop_back();
    for (const ShaderInput *input : node->inputs) {
      visit(input);
    }
    if (node->type == BackgroundNode::get_node_type()) {
      adjust(static_cast<BackgroundNode *>(node));
    }
    else if (node->type == EmissionNode::get_node_type()) {
      adjust(static_cast<EmissionNode *>(node));
    }
  }
}

namespace {

/* Clones the nodes of src, except its output node, into dst. Returns the outputs in dst that
 * fed src's Surface and Volume, and in `displacement` the one that fed its Displacement. */
std::pair<ShaderOutput *, ShaderOutput *> CopyGraphNodes(ShaderGraph &src,
                                                         ShaderGraph *dst,
                                                         ShaderOutput **displacement = nullptr)
{
  ShaderNode *const srcOutput = src.output();
  std::unordered_map<const ShaderNode *, ShaderNode *> nodes;
  for (ShaderNode *node : src.nodes) {
    if (node != srcOutput) {
      nodes[node] = node->clone(dst);
    }
  }
  /* shortcut: sockets that nodes add at runtime (OSL scripts, Raycast attribute outputs) are not
   * cloned and lose their links; build such worlds from the Hydra network if it matters. */
  for (ShaderNode *node : src.nodes) {
    if (node == srcOutput) {
      continue;
    }
    for (ShaderInput *input : node->inputs) {
      if (input->link) {
        ShaderOutput *from = nodes[input->link->parent]->output(input->link->name());
        ShaderInput *to = nodes[node]->input(input->name());
        if (from && to) {
          dst->connect(from, to);
        }
      }
    }
  }
  const auto mapped = [&](const char *name) -> ShaderOutput * {
    ShaderInput *input = srcOutput->input(name);
    return input && input->link ? nodes[input->link->parent]->output(input->link->name()) :
                                  nullptr;
  };
  if (displacement) {
    *displacement = mapped("Displacement");
  }
  return {mapped("Surface"), mapped("Volume")};
}

/* Karma's stencil map over a copy of a shader's graph: the surface where the map at the UV map
 * is above the threshold, else a Transparent BSDF (camera, shadow and all other rays pass). Like
 * Karma: decal (nothing outside 0-1), closest texel (aliased edges), data values. */
void BuildStencilGraph(ShaderGraph &src,
                       ShaderGraph *dst,
                       const std::string &map,
                       const float threshold)
{
  ShaderOutput *displacement = nullptr;
  const auto [surface, volume] = CopyGraphNodes(src, dst, &displacement);
  ShaderNode *const output = dst->output();
  if (volume) {
    dst->connect(volume, output->input("Volume"));
  }
  if (displacement) {
    dst->connect(displacement, output->input("Displacement"));
  }
  ImageTextureNode *image = dst->create_node<ImageTextureNode>();
  image->set_filename(ustring(map));
  image->set_colorspace(u_colorspace_data);
  image->set_interpolation(INTERPOLATION_CLOSEST);
  image->set_extension(EXTENSION_CLIP);
  RGBToBWNode *value = dst->create_node<RGBToBWNode>();
  dst->connect(image->output("Color"), value->input("Color"));
  MathNode *above = dst->create_node<MathNode>();
  above->set_math_type(NODE_MATH_GREATER_THAN);
  above->set_value2(threshold);
  dst->connect(value->output("Val"), above->input("Value1"));
  MixClosureNode *mix = dst->create_node<MixClosureNode>();
  dst->connect(above->output("Value"), mix->input("Fac"));
  dst->connect(dst->create_node<TransparentBsdfNode>()->output("BSDF"), mix->input("Closure1"));
  if (surface) {
    dst->connect(surface, mix->input("Closure2"));
  }
  dst->connect(mix->output("Closure"), output->input("Surface"));
  HdCyclesMaterial::ResolveTextures(dst);
}

void AddClosure(ShaderGraph *graph, ShaderOutput *&sum, ShaderOutput *closure)
{
  if (!closure) {
    return;
  }
  if (!sum) {
    sum = closure;
    return;
  }
  AddClosureNode *add = graph->create_node<AddClosureNode>();
  graph->connect(sum, add->input("Closure1"));
  graph->connect(closure, add->input("Closure2"));
  sum = add->output("Closure");
}

}  // namespace

Shader *HdCyclesSession::StencilShader(Shader *shader,
                                       const std::string &map,
                                       const float threshold)
{
  if (const auto it = _stencilOriginals.find(shader); it != _stencilOriginals.end()) {
    shader = it->second;
  }
  if (!shader || map.empty()) {
    return shader;
  }
  /* shortcut: copies of a map no geometry uses anymore stay until their material is removed. */
  Shader *&copy = _stencils[shader][{map, threshold}];
  if (copy) {
    return copy;
  }
  Scene *const scene = session->scene.get();
  copy = scene->create_node<Shader>();
  /* The material's name: Cryptomatte, and FindMaterialShader() finds the original first. */
  copy->name = shader->name;
  _stencilOriginals[copy] = shader;
  /* A compiled graph was changed by the compilation: build the copy in the material's next sync
   * (UpdateStencilShaders). */
  if (shader->graph && (shader->graph->finalized || shader->graph->simplified)) {
    if (shader == scene->default_surface && _ownCyclesSession) {
      /* No material sync builds this one, except that of an override material. */
      UpdateDefaultSurface();
      const std::string materialOverride = GetMaterialOverride();
      if (!materialOverride.empty() && materialOverride != "clay") {
        RequestResync(true, false);
      }
      return copy;
    }
    RequestMaterialResync(shader->name.string());
    unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
    graph->connect(graph->create_node<TransparentBsdfNode>()->output("BSDF"),
                   graph->output()->input("Surface"));
    copy->set_graph(std::move(graph));
    copy->tag_update(scene);
    return copy;
  }
  UpdateStencilShaders(shader);
  return copy;
}

void HdCyclesSession::UpdateStencilShaders(Shader *shader)
{
  const auto it = _stencils.find(shader);
  if (it == _stencils.end() || !shader->graph) {
    return;
  }
  Scene *const scene = session->scene.get();
  for (const auto &[key, copy] : it->second) {
    /* The material settings (displacement method, emission sampling, ...), then the graph. */
    for (const SocketType &socket : shader->type->inputs) {
      copy->copy_value(socket, *shader, socket);
    }
    unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
    BuildStencilGraph(*shader->graph, graph.get(), key.first, key.second);
    copy->set_graph(std::move(graph));
    copy->tag_update(scene);
  }
}

void HdCyclesSession::RemoveStencilShaders(Shader *shader, const bool keepNodes)
{
  const auto it = _stencils.find(shader);
  if (it == _stencils.end()) {
    return;
  }
  for (const auto &[key, copy] : it->second) {
    _stencilOriginals.erase(copy);
    if (!keepNodes) {
      DeleteNode(copy);
      copy->name = ustring();
    }
  }
  _stencils.erase(it);
}

void HdCyclesSession::SetWorldSource(const Node *shader, ShaderGraph &graph)
{
  auto copy = std::make_shared<ShaderGraph>();
  const auto [surface, volume] = CopyGraphNodes(graph, copy.get());
  if (surface) {
    copy->connect(surface, copy->output()->input("Surface"));
  }
  if (volume) {
    copy->connect(volume, copy->output()->input("Volume"));
  }
  _worldSources[shader] = {std::move(copy), ++_worldSourceVersion};
  if (!_combinedWorldKey.empty()) {
    lightsChanged = true;
  }
  for (const auto &[light, world] : _worldMaterials) {
    if (world.lightShader == shader && _domeTextureMaterials.count(world.material)) {
      RequestMaterialResync(world.material);
    }
  }
}

void HdCyclesSession::ExpandDomeTextures(ShaderGraph *graph, const WorldMaterial &world)
{
  std::vector<ShaderNode *> domeTextures;
  for (ShaderNode *node : graph->nodes) {
    if (node->type == DomeTextureNode::get_node_type()) {
      domeTextures.push_back(node);
    }
  }
  if (domeTextures.empty()) {
    _domeTextureMaterials.erase(world.material);
    return;
  }
  _domeTextureMaterials.insert(world.material);

  /* The Background color of the light's own graph, before the HSV node of AdjustWorld. */
  ShaderOutput *color = nullptr;
  float3 constant = zero_float3();
  const auto source = _worldSources.find(world.lightShader);
  if (source != _worldSources.end()) {
    ShaderOutput *surface = CopyGraphNodes(*source->second.graph, graph).first;
    if (surface && surface->parent->type == BackgroundNode::get_node_type()) {
      BackgroundNode *background = static_cast<BackgroundNode *>(surface->parent);
      color = background->input("Color")->link;
      constant = background->get_color();
      if (color && color->parent->type == HSVNode::get_node_type()) {
        constant = static_cast<HSVNode *>(color->parent)->get_color();
        color = color->parent->input("Color")->link;
      }
    }
  }
  if (!color) {
    ColorNode *node = graph->create_node<ColorNode>();
    node->set_value(constant);
    color = node->output("Color");
  }
  for (ShaderNode *node : domeTextures) {
    const vector<ShaderInput *> links = node->output("Color")->links;
    for (ShaderInput *to : links) {
      graph->disconnect(to);
      graph->connect(color, to);
    }
  }
}

void HdCyclesSession::RemoveWorldSource(const Node *shader)
{
  if (_worldSources.erase(shader)) {
    lightsChanged = true;
  }
}

void HdCyclesSession::SetDomeUseMis(Light *light, const bool useMis)
{
  const auto it = _domeUseMis.find(light);
  if (it == _domeUseMis.end() || it->second != useMis) {
    _domeUseMis[light] = useMis;
    lightsChanged = true;
  }
}

void HdCyclesSession::SetSun(const SdfPath &id, const float3 &direction, const float3 &strength)
{
  _suns[id] = {direction, strength};
  UpdateSun();
}

void HdCyclesSession::RemoveSun(const SdfPath &id)
{
  if (_suns.erase(id) && !keep_nodes) {
    UpdateSun();
  }
}

void HdCyclesSession::UpdateSun()
{
  float3 direction = zero_float3();
  float3 strength = zero_float3();
  float brightest = 0.0f;
  for (const auto &[id, sun] : _suns) {
    if (average(sun.strength) > brightest) {
      brightest = average(sun.strength);
      direction = sun.direction;
      strength = sun.strength;
    }
  }
  if (_sunDirection == direction && _sunStrength == strength) {
    return;
  }
  _sunDirection = direction;
  _sunStrength = strength;
  for (HdCyclesLight *light : atmospheres) {
    light->SetSun(this);
  }
}

bool HdCyclesSession::GetSun(float3 *direction, float3 *strength) const
{
  *direction = _sunDirection;
  *strength = _sunStrength;
  return _sunStrength != zero_float3();
}

Shader *HdCyclesSession::GetWorldShader(Light *light) const
{
  const auto world = _worldMaterials.find(light);
  if (world == _worldMaterials.end()) {
    return light->get_shader();
  }
  /* A hidden dome light is off. Its own shader is black and has no volume, unlike its material. */
  if (light->get_strength() == zero_float3()) {
    return world->second.lightShader;
  }
  Shader *const material = world->second.material.empty() ?
                               nullptr :
                               FindMaterialShader(world->second.material);
  return material && material != world->second.lightShader ? material :
                                                              world->second.lightShader;
}

Shader *HdCyclesSession::UpdateCombinedWorld(const std::vector<Light *> &domes)
{
  Scene *const scene = session->scene.get();

  std::vector<uint64_t> key;
  std::vector<ShaderGraph *> sources;
  for (Light *light : domes) {
    const Shader *const shader = GetWorldShader(light);
    /* Domes that share a world material have a source each (GetWorldsOf), but for the first. */
    const auto world = _worldMaterials.find(light);
    auto source = world != _worldMaterials.end() && shader != world->second.lightShader ?
                      _worldSources.find(light) :
                      _worldSources.end();
    if (source == _worldSources.end()) {
      source = _worldSources.find(shader);
    }
    key.push_back(uint64_t(uintptr_t(shader)));
    key.push_back(source != _worldSources.end() ? source->second.version : 0);
    if (source != _worldSources.end()) {
      sources.push_back(source->second.graph.get());
    }
    else {
      TF_WARN("Dome light %s: no shader graph to add to the world", light->name.c_str());
    }
  }
  if (_combinedWorld && key == _combinedWorldKey) {
    return _combinedWorld;
  }
  _combinedWorldKey = std::move(key);

  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
  ShaderOutput *surface = nullptr;
  ShaderOutput *volume = nullptr;
  for (ShaderGraph *source : sources) {
    const auto [domeSurface, domeVolume] = CopyGraphNodes(*source, graph.get());
    AddClosure(graph.get(), surface, domeSurface);
    AddClosure(graph.get(), volume, domeVolume);
  }
  if (surface) {
    graph->connect(surface, graph->output()->input("Surface"));
  }
  if (volume) {
    graph->connect(volume, graph->output()->input("Volume"));
  }

  if (!_combinedWorld) {
    _combinedWorld = scene->create_node<Shader>();
    _combinedWorld->name = "hdCycles combined world";
  }
  _combinedWorld->set_graph(std::move(graph));
  _combinedWorld->tag_update(scene);
  return _combinedWorld;
}

void HdCyclesSession::SetLightLinks(const std::string &light,
                                    const TfToken &lightLink,
                                    const TfToken &shadowLink)
{
  std::pair<TfToken, TfToken> links(lightLink, shadowLink);
  const auto it = _lightLinks.find(light);
  if (it == _lightLinks.end() ? !links.first.IsEmpty() || !links.second.IsEmpty() :
                                it->second != links)
  {
    _lightLinks[light] = std::move(links);
    _lightLinkingDirty = true;
  }
}

void HdCyclesSession::SetCategories(const std::string &object, const VtArray<TfToken> &categories)
{
  const auto it = _categories.find(object);
  if (it == _categories.end() ? !categories.empty() : it->second != categories) {
    _categories[object] = categories;
    _lightLinkingDirty = true;
  }
}

void HdCyclesSession::SetInstanceCategories(const std::string &prototype,
                                            const std::vector<Object *> &instances,
                                            const std::vector<VtValue> *categories)
{
  /* Each distinct list once: the instances of a point instancer share one buffer (no hashing),
   * native instances often have equal lists. */
  InstanceCategories linking;
  linking.instances = &instances;
  if (categories) {
    static const VtArray<TfToken> none;
    std::unordered_map<VtArray<TfToken>, uint32_t, TfHash> unique;
    bool linked = false;
    linking.count = std::min(categories->size(), instances.size());
    linking.index.resize(linking.count);
    for (size_t i = 0; i < linking.count; ++i) {
      const VtValue &value = (*categories)[i];
      const VtArray<TfToken> &list = value.IsHolding<VtArray<TfToken>>() ?
                                         value.UncheckedGet<VtArray<TfToken>>() :
                                         none;
      if (i > 0) {
        const VtArray<TfToken> &last = linking.categories[linking.index[i - 1]];
        if (list.cdata() == last.cdata() && list.size() == last.size()) {
          linking.index[i] = linking.index[i - 1];
          continue;
        }
      }
      const auto [it, added] = unique.try_emplace(list, uint32_t(linking.categories.size()));
      if (added) {
        linking.categories.push_back(list);
        linked |= !list.empty();
      }
      linking.index[i] = it->second;
    }
    if (!linked) {
      linking.categories.clear();
    }
    if (linking.categories.size() == 1) {
      linking.index.clear();
    }
  }

  if (linking.categories.empty()) {
    _lightLinkingDirty |= _instanceCategories.erase(prototype) != 0;
    return;
  }
  InstanceCategories &own = _instanceCategories[prototype];
  if (own.instances != linking.instances || own.count != linking.count ||
      own.categories != linking.categories || own.index != linking.index)
  {
    own = std::move(linking);
    _lightLinkingDirty = true;
  }
}

void HdCyclesSession::SetKarmaDielectricPriority(const SdfPath &id, const bool used)
{
  if (used ? _karmaPriorityPrims.insert(id).second :
             !keep_nodes && _karmaPriorityPrims.erase(id) != 0)
  {
    UpdateDielectricDefault();
  }
}

void HdCyclesSession::WarnIfTraceSetsIgnored() const
{
  /* The kernel's __TRACE_SETS__: CPU and OptiX. OSL's AO and Bevel pass no trace set. */
  const DeviceInfo &info = session->device->info;
  const auto supported = [](const DeviceInfo &device) {
    return device.type == DEVICE_CPU || device.type == DEVICE_OPTIX;
  };
  const bool deviceSupported = info.multi_devices.empty() ?
                                   supported(info) :
                                   std::all_of(info.multi_devices.begin(),
                                               info.multi_devices.end(),
                                               supported);
  if (!deviceSupported) {
    MaterialWarning("Karma trace sets are ignored on " + info.description +
                        ": only the CPU and OptiX support them (AO, Rounded Edge and Distance "
                        "see every object, SSS only its own object)",
                    "karma trace sets device");
  }
  else if (session->params.shadingsystem == SHADINGSYSTEM_OSL) {
    MaterialWarning(
        "Karma trace sets of AO and Rounded Edge are ignored with OSL shading (SSS trace sets "
        "work)",
        "karma trace sets osl");
  }
}

void HdCyclesSession::SetDielectricDefaultAuthored(const bool authored)
{
  /* From SetRenderSetting, which Houdini can call during a sync: the Karma prims change under the
   * scene lock (geometry and material Sync and Finalize). */
  const SceneLock lock(this);
  _dielectricDefaultAuthored = authored;
  UpdateDielectricDefault();
}

void HdCyclesSession::UpdateDielectricDefault()
{
  if (!_dielectricDefaultAuthored) {
    session->scene->integrator->set_dielectric_default_priority(
        _karmaPriorityPrims.empty() ? 0 : KarmaDielectricPriority(0));
  }
}

std::vector<int> HdCyclesSession::SetFilterLinks(const std::string &light,
                                                 const TfToken &sprimType,
                                                 const std::vector<TfToken> &categories)
{
  const bool linked = std::any_of(
      categories.begin(), categories.end(), [](const TfToken &c) { return !c.IsEmpty(); });
  const auto it = _filterLinks.find(light);
  if (linked ? it == _filterLinks.end() || it->second.second != categories :
               it != _filterLinks.end())
  {
    if (linked) {
      _filterLinks[light] = {sprimType, categories};
    }
    else {
      _filterLinks.erase(it);
    }
    _lightLinkingDirty = true;
    /* Free the bits of categories no light uses anymore, then give new categories the lowest
     * free bits: the bits of the other lights' categories stay, their shaders keep them. */
    std::set<TfToken> used;
    for (const auto &[name, links] : _filterLinks) {
      for (const TfToken &category : links.second) {
        if (!category.IsEmpty()) {
          used.insert(category);
        }
      }
    }
    for (auto bit = _filterLinkBits.begin(); bit != _filterLinkBits.end();) {
      bit = used.count(bit->first) ? std::next(bit) : _filterLinkBits.erase(bit);
    }
    uint32_t taken = 0;
    for (const auto &[category, bit] : _filterLinkBits) {
      taken |= 1u << bit;
    }
    for (const TfToken &category : used) {
      if (_filterLinkBits.count(category)) {
        continue;
      }
      if (taken == ~0u) {
        TF_WARN("Cycles supports 32 light filter link collections, filters linked to more apply "
                "to all objects");
        break;
      }
      const int bit = int(count_trailing_zeros(~taken));
      _filterLinkBits[category] = bit;
      taken |= 1u << bit;
      /* Other lights with this category waited for a bit. */
      for (const auto &[name, links] : _filterLinks) {
        if (name != light &&
            std::find(links.second.begin(), links.second.end(), category) != links.second.end())
        {
          DeferSync(SdfPath(name), links.first);
        }
      }
    }
  }

  std::vector<int> bits;
  for (const TfToken &category : categories) {
    const auto bit = category.IsEmpty() ? _filterLinkBits.end() : _filterLinkBits.find(category);
    bits.push_back(bit != _filterLinkBits.end() ? bit->second : -1);
  }
  return bits;
}

void HdCyclesSession::RemoveLinking(const std::string &name)
{
  const size_t erased = _lightLinks.erase(name) + _categories.erase(name) +
                        _instanceCategories.erase(name);
  _lightLinkingDirty |= erased != 0;
  if (_filterLinks.count(name)) {
    SetFilterLinks(name, TfToken(), {});
  }
}

void HdCyclesSession::UpdateLightLinking()
{
  if (!_lightLinkingDirty) {
    return;
  }
  _lightLinkingDirty = false;
  /* Without links every object keeps its socket defaults (set 0, member of all sets): skip the
   * pass over all objects, unless an earlier pass set other values. */
  const bool linked = !_lightLinks.empty() || !_categories.empty() ||
                      !_instanceCategories.empty() || !_filterLinkBits.empty();
  if (!linked && !_lightLinkingApplied) {
    return;
  }
  _lightLinkingApplied = linked;
  Scene *const scene = session->scene.get();

  /* Like Blender's light linking. The link category of a light is the set of objects it lights
   * (light link) or that cast its shadows (shadow link). Objects that belong to the same link
   * categories share a receiver (blocker) set, and a light is a member of the sets that hold its
   * category. Set 0 is the default of objects without linking, an empty category links all. */
  std::array<std::set<TfToken>, 2> linkCategories;
  for (const auto &[light, links] : _lightLinks) {
    for (const auto &[kind, category] : {std::pair(0, links.first), std::pair(1, links.second)}) {
      if (!category.IsEmpty()) {
        linkCategories[kind].insert(category);
      }
    }
  }

  /* Blocker set 0 must block every shadow-linked light: the dedicated light kernels stop looking
   * for those lights at its objects (shadow_linking_pick_mesh_intersection). These are the
   * objects in all shadow link categories. Objects in none, which block no linked light, get a
   * set of their own. */
  std::array<std::map<std::vector<TfToken>, uint>, 2> sets = {
      {{{{}, 0}}, {{{linkCategories[1].begin(), linkCategories[1].end()}, 0}}}};
  /* The receiver and blocker set of an object in these categories. */
  const auto setsOf = [&](const VtArray<TfToken> &categories, const VtArray<TfToken> &more) {
    std::array<uint, 2> result;
    for (int kind = 0; kind < 2; kind++) {
      std::vector<TfToken> linked;
      for (const VtArray<TfToken> *list : {&categories, &more}) {
        for (const TfToken &category : *list) {
          if (linkCategories[kind].count(category)) {
            linked.push_back(category);
          }
        }
      }
      std::sort(linked.begin(), linked.end());
      linked.erase(std::unique(linked.begin(), linked.end()), linked.end());
      result[kind] = sets[kind].emplace(std::move(linked), uint(sets[kind].size())).first->second;
    }
    return result;
  };
  const std::array<uint, 2> noSet = setsOf({}, {});
  /* The bits of Object::filter_link_bits of the light filter link categories of an object. */
  const auto filterBitsOf = [&](const VtArray<TfToken> &categories, const VtArray<TfToken> &more) {
    uint bits = 0;
    if (!_filterLinkBits.empty()) {
      for (const VtArray<TfToken> *list : {&categories, &more}) {
        for (const TfToken &category : *list) {
          if (const auto it = _filterLinkBits.find(category); it != _filterLinkBits.end()) {
            bits |= 1u << it->second;
          }
        }
      }
    }
    return bits;
  };
  std::unordered_map<std::string, std::array<uint, 3>> objectSets;
  for (const auto &[object, categories] : _categories) {
    const std::array<uint, 2> objectSet = setsOf(categories, {});
    objectSets[object] = {objectSet[0], objectSet[1], filterBitsOf(categories, {})};
  }
  /* Instances also belong to the categories of their instancers: one set lookup per distinct
   * list of a prototype, not per instance. The objects named like the prototype are its
   * instances, the pass over all objects below leaves their sets. */
  for (const auto &[prototype, linking] : _instanceCategories) {
    const auto it = _categories.find(prototype);
    const VtArray<TfToken> own = it != _categories.end() ? it->second : VtArray<TfToken>();
    const auto setsAndBitsOf = [&](const VtArray<TfToken> &categories) {
      const std::array<uint, 2> objectSet = setsOf(categories, own);
      return std::array<uint, 3>{objectSet[0], objectSet[1], filterBitsOf(categories, own)};
    };
    std::vector<std::array<uint, 3>> listSets;
    for (const VtArray<TfToken> &categories : linking.categories) {
      listSets.push_back(setsAndBitsOf(categories));
    }
    /* Instances the instancer gave no categories (yet) have the prototype's. */
    const std::array<uint, 3> ownSets = setsAndBitsOf({});
    for (size_t i = 0; i < linking.instances->size(); ++i) {
      Object *const instance = (*linking.instances)[i];
      if (instance->get_geometry()->is_light()) {
        continue;
      }
      const std::array<uint, 3> &objectSet = i >= linking.count ? ownSets :
                                             linking.index.empty() ? listSets[0] :
                                                                     listSets[linking.index[i]];
      instance->set_receiver_light_set(objectSet[0]);
      instance->set_blocker_shadow_set(objectSet[1]);
      instance->set_filter_link_bits(objectSet[2]);
    }
  }
  if (sets[0].size() > LIGHT_LINK_SET_MAX || sets[1].size() > LIGHT_LINK_SET_MAX) {
    TF_WARN("Cycles supports %d light and %d shadow linking sets, the scene needs %d and %d",
            LIGHT_LINK_SET_MAX,
            LIGHT_LINK_SET_MAX,
            int(sets[0].size()),
            int(sets[1].size()));
  }

  const auto membership = [&sets](const int kind, const TfToken &category) {
    if (category.IsEmpty()) {
      return uint64_t(LIGHT_LINK_MASK_ALL);
    }
    uint64_t bits = 0;
    for (const auto &[categories, set] : sets[kind]) {
      if (set < LIGHT_LINK_SET_MAX &&
          std::binary_search(categories.begin(), categories.end(), category))
      {
        bits |= uint64_t(1) << set;
      }
    }
    return bits;
  };

  for (Object *object : scene->objects) {
    std::array<uint, 3> objectSet = {noSet[0], noSet[1], 0};
    std::pair<TfToken, TfToken> links;
    /* Lights, and mesh lights (cylinder lights, geometry lights) by their name. Geometry lights
     * are linked to other lights too. */
    if (const auto it = _lightLinks.find(object->name.string()); it != _lightLinks.end()) {
      links = it->second;
    }
    const bool isLight = object->get_geometry()->is_light();
    if (!isLight) {
      if (const auto it = objectSets.find(object->name.string()); it != objectSets.end()) {
        objectSet = it->second;
      }
    }

    /* Instances with categories from their instancers got their sets above. */
    if (isLight || _instanceCategories.empty() ||
        _instanceCategories.find(object->name.string()) == _instanceCategories.end())
    {
      object->set_receiver_light_set(objectSet[0]);
      object->set_blocker_shadow_set(objectSet[1]);
      object->set_filter_link_bits(objectSet[2]);
    }
    object->set_light_set_membership(membership(0, links.first));
    object->set_shadow_set_membership(membership(1, links.second));
    if (object->is_modified()) {
      object->tag_update(scene);
    }
  }
}

void HdCyclesSession::SetTransparentBackground(const std::optional<bool> transparent)
{
  /* Locked: the light manager tag is read by the session thread, and the lock makes the next
   * CommitResources run UpdateScene, which applies it. */
  const SceneLock lock(this);
  if (transparent == _transparentBackground) {
    return;
  }
  _transparentBackground = transparent;

  // Re-evaluate the automatic transparency on the next scene update, also when the session thread
  // clears the tag of the light manager before
  lightsChanged = true;
  session->scene->light_manager->tag_update(session->scene.get(), LightManager::UPDATE_ALL);
}

bool HdCyclesSession::AovDenoiseChanged() const
{
  const Integrator *const integrator = session->scene->integrator;
  const bool useDenoise = integrator->get_use_denoise();
  /* DLSS and the denoiser upscale leave light groups noisy: matters only when one asks. */
  return useDenoise != _syncedUseDenoise ||
         (useDenoise && _syncedLightgroupWantsDenoise &&
          Film::use_lightgroup_denoise(integrator) != _syncedLightgroupDenoise) ||
         UseTemporalDenoise() != _syncedTemporalDenoise || UseDlssFinal() != _syncedDlssFinal;
}

bool HdCyclesSession::UseDlssFinal() const
{
  const Integrator *const integrator = session->scene->integrator;
  /* Also DLSS Super Resolution upscaling the image of another denoiser (a socket only with DLSS). */
#ifdef WITH_DLSS
  const bool superResolution = integrator->get_denoiser_super_resolution();
#else
  const bool superResolution = false;
#endif
  if (_viewport || !integrator->get_use_denoise() ||
      (integrator->get_denoiser_type() != DENOISER_DLSS && !superResolution))
  {
    return false;
  }
  const char *reason = temporalDenoiseFrame == INT_MIN ? "no houdini:frame render setting" :
                                                         nullptr;
  if (reason && !_dlssFinalWarned) {
    _dlssFinalWarned = true;
    const std::string message = std::string("DLSS denoises each frame on its own: ") + reason;
    TF_WARN("%s", message.c_str());
    /* husk hides TF warnings, the Cycles log reaches its output. */
    LOG_WARNING << message;
  }
  return true;
}

bool HdCyclesSession::UseTemporalDenoise() const
{
  if (!temporalDenoise || _viewport) {
    return false;
  }
  const Integrator *const integrator = session->scene->integrator;
  /* DLSS keeps its own history, see UseDlssFinal(). */
  if (integrator->get_denoiser_type() == DENOISER_DLSS) {
    return false;
  }
  const char *reason = !integrator->get_use_denoise() ? nullptr :
                       integrator->get_denoiser_type() != DENOISER_OPTIX ?
                                                        "needs the OptiX denoiser" :
                       temporalDenoiseFrame == INT_MIN ? "needs the houdini:frame render setting" :
                                                         "";
  if (reason && *reason && !_temporalDenoiseWarned) {
    _temporalDenoiseWarned = true;
    const std::string message = std::string("Temporal denoising ") + reason +
                                ", denoising each frame on its own";
    TF_WARN("%s", message.c_str());
    /* husk hides TF warnings, the Cycles log reaches its output. */
    LOG_WARNING << message;
  }
  return reason && !*reason;
}

namespace {
// Weight edits within this time are one edit: the lights take the weights after it (seconds)
const double kLightMixSettle = 0.5;
}  // namespace

void HdCyclesSession::SetLightMixWeights(std::map<std::string, float> weights)
{
  const std::lock_guard<std::mutex> lock(_lightMixMutex);
  if (weights != _lightMixWeights) {
    _lightMixWeights = std::move(weights);
    ++_lightMixVersion;
    _lightMixEditTime = time_dt();
  }
}

std::pair<std::map<std::string, float>, unsigned int> HdCyclesSession::GetLightMixWeights() const
{
  const std::lock_guard<std::mutex> lock(_lightMixMutex);
  std::map<std::string, float> relative = _lightMixWeights;
  for (auto &[group, weight] : relative) {
    const auto rendered = _lightMixRendered.find(group);
    if (rendered != _lightMixRendered.end()) {
      // A group rendered at 0 has no light to scale: it shows after the restart
      weight = rendered->second != 0.0f ? weight / rendered->second : 1.0f;
    }
  }
  /* Groups the lights render weighted but the weights no longer name (back to 1). */
  for (const auto &[group, rendered] : _lightMixRendered) {
    if (!_lightMixWeights.count(group)) {
      relative[group] = rendered != 0.0f ? 1.0f / rendered : 1.0f;
    }
  }
  return {relative, _lightMixVersion};
}

float HdCyclesSession::LightMixSceneWeight(const std::string &group) const
{
  const std::lock_guard<std::mutex> lock(_lightMixMutex);
  const auto weight = _lightMixScene.find(group);
  return weight != _lightMixScene.end() ? weight->second : 1.0f;
}

bool HdCyclesSession::LightMixRestartPending() const
{
  if (!lightMixActive || !GetLightMix()) {
    return false;
  }
  const std::lock_guard<std::mutex> lock(_lightMixMutex);
  return _lightMixWeights != _lightMixSceneSource;
}

bool HdCyclesSession::ApplyLightMixScene(const Scene *scene)
{
  if (!LightMixRestartPending()) {
    return false;
  }
  {
    const std::lock_guard<std::mutex> lock(_lightMixMutex);
    if (time_dt() - _lightMixEditTime < kLightMixSettle) {
      return false;
    }
  }
  /* Groups that hold objects other than lights stay remixed: their emission has no strength. */
  std::set<std::string> objectGroups;
  for (const Object *object : scene->objects) {
    const Geometry *geom = object->get_geometry();
    if (!object->get_lightgroup().empty() && !(geom && geom->is_light())) {
      objectGroups.insert(object->get_lightgroup().string());
    }
  }
  const std::lock_guard<std::mutex> lock(_lightMixMutex);
  std::map<std::string, float> sceneWeights;
  for (const auto &[group, weight] : _lightMixWeights) {
    if (weight != 1.0f && !objectGroups.count(group)) {
      sceneWeights[group] = weight;
    }
  }
  _lightMixSceneSource = _lightMixWeights;
  if (sceneWeights == _lightMixScene) {
    return false;
  }
  _lightMixScene = std::move(sceneWeights);
  _lightMixLightsPending = true;
  return true;
}

bool HdCyclesSession::ClearLightMixScene()
{
  const std::lock_guard<std::mutex> lock(_lightMixMutex);
  _lightMixSceneSource.clear();
  _lightMixRendered.clear();
  if (_lightMixScene.empty()) {
    return false;
  }
  _lightMixScene.clear();
  return true;
}

void HdCyclesSession::LightMixSceneRendered()
{
  const std::lock_guard<std::mutex> lock(_lightMixMutex);
  /* Lights that did not sync the applied weights yet render with the last ones: the reset after
   * their sync takes these. */
  if (!_lightMixLightsPending) {
    _lightMixRendered = _lightMixScene;
  }
}

bool HdCyclesSession::LightMixGroupsChanged() const
{
  /* shortcut: walks all objects on every scene change while the mix is on, cheap next to the
   * scene update; a dirty flag needs hooks at every lightgroup set and object removal. */
  return GetLightMix() && SceneLightgroups(session->scene.get()) != lightMixGroups;
}

bool HdCyclesSession::SyncAovBindings(const HdRenderPassAovBindingVector &aovBindings)
{
  const auto lock = LockAovBindings();
  Scene *const scene = session->scene.get();
  const bool neededUV = scene->need_global_attribute(ATTR_STD_UV);

  // Delete all existing passes
  const vector<Pass *> &scene_passes = scene->passes;
  scene->delete_nodes(set<Pass *>(scene_passes.begin(), scene_passes.end()));

  // Update passes with requested AOV bindings
  {
    const std::lock_guard<std::mutex> readLock(_aovBindingsReadMutex);
    _aovBindings = aovBindings;
  }
  _passNames.clear();
  _lpeShadowUnoccluded.clear();
  _lpeNegated.clear();
  _lpeHoldoutCoverage.clear();

  // Cryptomatte: the kernel writes every rank of the enabled types, in this order, so create all
  // those passes, also the ones no AOV reads. The same for the refracted Cryptomatte.
  int cryptomatteTypes[2] = {CRYPT_NONE, CRYPT_NONE};
  int cryptomattePasses[2] = {0, 0};
  for (const HdRenderPassAovBinding &aovBinding : aovBindings) {
    CryptomatteType cryptomatteType;
    int index;
    bool refract;
    if (ParseCryptomatte(GetSourceName(aovBinding).GetString(), cryptomatteType, index, refract)) {
      cryptomatteTypes[refract] |= cryptomatteType;
      cryptomattePasses[refract] = std::max(cryptomattePasses[refract], index + 1);
    }
  }
  scene->film->set_cryptomatte_passes(CryptomatteType(cryptomatteTypes[0]));
  scene->film->set_cryptomatte_depth(cryptomattePasses[0]);
  scene->film->set_cryptomatte_refract_passes(CryptomatteType(cryptomatteTypes[1]));
  scene->film->set_cryptomatte_refract_depth(cryptomattePasses[1]);
  for (const CryptomatteLayer &layer : kCryptomatteTypes) {
    /* HdCyclesOutputDriver::warn_cryptomatte_refract_full, for the old layers and levels. */
    ClearMaterialWarnings(layer.prefix);
    if (cryptomatteTypes[layer.refract] & layer.type) {
      for (int index = 0; index < cryptomattePasses[layer.refract]; index++) {
        Pass *pass = scene->create_node<Pass>();
        pass->set_type(layer.refract ? PASS_CRYPTOMATTE_REFRACT : PASS_CRYPTOMATTE);
        pass->set_mode(PassMode::NOISY);
        pass->set_name(ustring(string_printf("%s%02d", layer.prefix, index)));
      }
    }
  }

  /* Render vars asking for a denoising Cycles does not do: warned once, in the render stats. */
  static const std::string kAovWarnings = "AOV bindings";
  ClearMaterialWarnings(kAovWarnings);
  const auto aovWarning = [this](const string &message) {
    if (AddMaterialWarning(kAovWarnings, message, message)) {
      TF_WARN("%s", message.c_str());
      /* husk hides TF warnings, the Cycles log reaches its output. */
      LOG_WARNING << message;
    }
  };
  const bool useDenoise = scene->integrator->get_use_denoise();
  const bool lightgroupDenoise = useDenoise && Film::use_lightgroup_denoise(scene->integrator);
  const std::vector<string> denoiseAovs = GetDenoiseAovs();
  _syncedUseDenoise = useDenoise;
  _syncedLightgroupDenoise = Film::use_lightgroup_denoise(scene->integrator);
  _syncedLightgroupWantsDenoise = false;

  std::unordered_map<int, const Pass *> passOfType;
  std::unordered_map<int, const Pass *> denoisedPassOfType;
  /* The noisy beauty of Karma's separate denoised AOVs. */
  std::unordered_map<int, const Pass *> noisyPassOfType;
  /* Film gives each light group name one slot: AOVs of the same group read its first pass, a
   * noisy and a denoised one. */
  std::unordered_map<string, const Pass *> passOfLightgroup;
  /* One pass per distinct light path expression (noisy, denoised). */
  std::unordered_map<string, const Pass *> passOfLpe;
  std::vector<std::pair<string, string>> primvarAovs;
  bool motionPassBound = false;
  /* A Shadow Catcher AOV (the Shadow bake). */
  bool shadowCatcherBound = false;
  /* Karma's holdout shadow (`holdouts;shadow;CDL`), through the LPE engine. */
  bool holdoutShadowBound = false;
  /* Karma's CO (the emission pass), which has no lights. */
  bool lpeEmissionBound = false;
  /* The light groups of the objects and lights, for USD Nodes' "lightgroup_<name>" render vars,
   * read only when one is bound.
   * shortcut: a light group first set after the AOV bindings sync is not seen until they change;
   * resync the bindings on light group changes if USD Nodes viewport edits need it. */
  std::unordered_set<string> sceneLightgroups;
  for (const HdRenderPassAovBinding &aovBinding : aovBindings) {
    if (TfStringStartsWith(GetSourceName(aovBinding).GetString(), kUsdNodesLightgroupPrefix)) {
      for (const Object *object : scene->objects) {
        if (!object->get_lightgroup().empty()) {
          sceneLightgroups.insert(object->get_lightgroup().string());
        }
      }
      break;
    }
  }
  /* The pass names the kernel and shaders write to: the Cryptomatte passes made above, and the
   * AOV Output nodes. Passes are found by name, so the pass of another render var with one of
   * these names gets a name of its own. */
  std::unordered_set<string> fixedPassNames;
  for (const Pass *pass : scene->passes) {
    fixedPassNames.insert(pass->get_name().string());
  }
  for (const HdRenderPassAovBinding &aovBinding : aovBindings) {
    const PassType type = AovToPassType(aovBinding, sceneLightgroups);
    if (type == PASS_AOV_COLOR || type == PASS_AOV_VALUE) {
      fixedPassNames.insert(GetShaderAovPassName(aovBinding));
    }
  }
  for (const HdRenderPassAovBinding &aovBinding : aovBindings) {
    const string sourceName = GetSourceName(aovBinding).GetString();
    // Karma's checkpoint product names a dummy render var: no pass, no warning
    if (sourceName == "ignored_checkpoint") {
      _passNames[aovBinding.aovName] = string();
      continue;
    }
    CryptomatteType cryptomatteType;
    int index;
    bool refract;
    if (ParseCryptomatte(sourceName, cryptomatteType, index, refract)) {
      _passNames[aovBinding.aovName] = sourceName;
      continue;
    }

    const PassType type = AovToPassType(aovBinding, sceneLightgroups);
    if (type == PASS_NONE) {
      TF_WARN("Unknown pass %s", aovBinding.aovName.GetText());
      _passNames[aovBinding.aovName] = string();
      continue;
    }
    shadowCatcherBound |= type == PASS_SHADOW_CATCHER;
    holdoutShadowBound |= IsHoldoutShadow(aovBinding);
    lpeEmissionBound |= type == PASS_EMISSION && GetLpe(aovBinding);
    if (type == PASS_MOTION) {
      /* Cycles writes four floats per pixel, more than a smaller buffer holds. Karma's motion
       * vectors have three, which the output driver converts them to. */
      const size_t channels = aovBinding.renderBuffer ?
                                  HdGetComponentCount(aovBinding.renderBuffer->GetFormat()) :
                                  4;
      if (channels != 4 && !(channels == 3 && sourceName == "ray:motionvector")) {
        TF_WARN("Motion pass %s needs a 4 channel format", aovBinding.aovName.GetText());
        _passNames[aovBinding.aovName] = string();
        continue;
      }
      motionPassBound = true;
    }
    /* The denoising motion vectors need the motion samples too. */
    motionPassBound |= type == PASS_DENOISING_BACKWARD_MOTION ||
                       type == PASS_DENOISING_SPECULAR_MOTION;

    string lightgroup;
    LightgroupOf(sourceName, sceneLightgroups, lightgroup);
    const string lpe = type == PASS_LPE ? NormalizeLpe(*GetLpe(aovBinding)) : string();

    /* Per render var denoising: Cycles denoises the beauty (always), and the light groups and
     * light passes (diffuse, glossy, transmission and volume, emission, environment, visible
     * lights) that ask for it. Data passes stay noisy. */
    const bool denoise = useDenoise && AovWantsDenoise(aovBinding, denoiseAovs);
    const bool onRequest = Pass::is_denoised_on_request(type, !lightgroup.empty());
    if (denoise && !Pass::get_info(type).support_denoise) {
      aovWarning(string("AOV ") + aovBinding.aovName.GetText() +
                 " is written noisy: Cycles denoises only the beauty, light groups and light "
                 "passes");
    }
    else if (denoise && onRequest && !lightgroupDenoise) {
      aovWarning(string("AOV ") + aovBinding.aovName.GetText() +
                 " is written noisy: light groups and light passes are not denoised with DLSS "
                 "or the denoiser upscale");
    }
    /* Developers only: the pass is documented as CPU only, a console warning confuses users. */
    static const bool debugWarnings = TfGetenvBool("HD_CYCLES_DEBUG_WARNINGS", false);
    if (debugWarnings && type == PASS_RENDER_TIME && session->device->info.type != DEVICE_CPU) {
      aovWarning(string("AOV ") + aovBinding.aovName.GetText() +
                 " is 0 where the GPU renders: Cycles times CPU rendering only");
    }
    _syncedLightgroupWantsDenoise |= denoise && onRequest;
    const bool denoiseOnRequest = denoise && onRequest && lightgroupDenoise;
    /* The beauty is always denoised, except the original of a `_denoise` copy. */
    const bool noisyBeauty = useDenoise && !denoise && type == PASS_COMBINED &&
                             AovHasDenoisedCopy(aovBinding, denoiseAovs);
    /* A noisy and a denoised render var of one light pass type get a pass each. */
    std::unordered_map<int, const Pass *> &passesOfType = denoiseOnRequest ? denoisedPassOfType :
                                                          noisyBeauty      ? noisyPassOfType :
                                                                             passOfType;
    const string lightgroupKey = denoiseOnRequest ? lightgroup + "\n(denoised)" : lightgroup;
    const string lpeKey = denoiseOnRequest ? lpe + "\n(denoised)" : lpe;

    // The kernel writes one buffer per pass type, so AOVs of the same type (the beauty and a
    // "C.*[LO]" LPE, for example) read the first pass of that type. Shader AOVs, light groups
    // and light path expressions have a pass each.
    if (type != PASS_AOV_COLOR && type != PASS_AOV_VALUE && type != PASS_LPE && lightgroup.empty())
    {
      const auto existing = passesOfType.find(type);
      if (existing != passesOfType.end()) {
        _passNames[aovBinding.aovName] = existing->second->get_name().string();
        continue;
      }
    }

    if (!lightgroup.empty()) {
      const auto existing = passOfLightgroup.find(lightgroupKey);
      if (existing != passOfLightgroup.end()) {
        _passNames[aovBinding.aovName] = existing->second->get_name().string();
        continue;
      }
    }
    /* Karma's `!X`: a pass of `!X`, which the film accumulates as X. */
    if (type == PASS_LPE && IsNegatedLpe(lpe)) {
      _lpeNegated.insert(aovBinding.aovName);
    }
    /* Karma's `holdout;X` in 4 channels: the alpha is the holdout coverage, a pass of its own. */
    if (type == PASS_LPE && IsHoldoutLpe(lpe) &&
        (!aovBinding.renderBuffer ||
         HdGetComponentCount(aovBinding.renderBuffer->GetFormat()) == 4))
    {
      const Pass *&coverage = passOfLpe[kLpeHoldoutCoverage];
      if (!coverage) {
        Pass *pass = scene->create_node<Pass>();
        pass->set_type(PASS_LPE);
        pass->set_mode(PassMode::NOISY);
        pass->set_name(ustring(string("__lpe ") + kLpeHoldoutCoverage));
        pass->set_lpe(ustring(kLpeHoldoutCoverage));
        coverage = pass;
      }
      _lpeHoldoutCoverage[aovBinding.aovName] = coverage->get_name().string();
    }
    if (type == PASS_LPE) {
      const auto existing = passOfLpe.find(lpeKey);
      if (existing != passOfLpe.end()) {
        _passNames[aovBinding.aovName] = existing->second->get_name().string();
        continue;
      }
    }

    // Light group and light passes are not denoised (like in Blender), unless the render var
    // asks for it
    const PassMode mode = (!onRequest && !noisyBeauty) || denoiseOnRequest ? PassMode::DENOISED :
                                                                             PassMode::NOISY;

    /* Karma's `shadow;X`: the passes of X and of `unoccluded;X`, which the output driver turns
     * into the shadow (convert_lpe_shadow in output_driver.cpp). `holdout;shadow;X`: the passes
     * of `holdout;X` and `holdout;unoccluded;X`. */
    string shadowPrefix;
    string shadowExpr;
    if (type == PASS_LPE && SplitLpeShadow(lpe, shadowPrefix, shadowExpr)) {
      const auto lpePass = [&](const string &expr) {
        const Pass *&existing = passOfLpe[denoiseOnRequest ? expr + "\n(denoised)" : expr];
        if (!existing) {
          Pass *pass = scene->create_node<Pass>();
          pass->set_type(PASS_LPE);
          pass->set_mode(mode);
          pass->set_name(ustring("__lpe " + expr + (denoiseOnRequest ? " (denoised)" : "")));
          pass->set_lpe(ustring(expr));
          existing = pass;
        }
        return existing->get_name().string();
      };
      _passNames[aovBinding.aovName] = lpePass(shadowPrefix + shadowExpr);
      _lpeShadowUnoccluded[aovBinding.aovName] = lpePass(shadowPrefix + "unoccluded;" +
                                                         shadowExpr);
      continue;
    }

    Pass *pass = scene->create_node<Pass>();
    pass->set_type(type);
    pass->set_mode(mode);
    string passName = aovBinding.aovName.GetString();
    if (type == PASS_AOV_COLOR || type == PASS_AOV_VALUE) {
      passName = GetShaderAovPassName(aovBinding);
      /* Film merges two passes of one AOV after the shaders have counted both, which then write
       * the AOVs after them one place too far. */
      if (std::any_of(scene->passes.begin(), scene->passes.end(), [&](const Pass *pass) {
            return pass->get_type() == type && pass->get_name() == passName;
          }))
      {
        _passNames[aovBinding.aovName] = passName;
        continue;
      }
    }
    else if (fixedPassNames.count(passName)) {
      passName = "__aov " + passName;
    }
    pass->set_name(ustring(passName));
    _passNames[aovBinding.aovName] = passName;
    /* ustring("") is not the null ustring(): Film merges passes by light group pointer. */
    pass->set_lightgroup(lightgroup.empty() ? ustring() : ustring(lightgroup));
    if (type == PASS_LPE) {
      pass->set_lpe(ustring(lpe));
    }
    if (type == PASS_AOV_COLOR || type == PASS_AOV_VALUE) {
      const string primvar = GetAovPrimvar(aovBinding);
      if (!primvar.empty()) {
        primvarAovs.emplace_back(aovBinding.aovName.GetString(), primvar);
      }
    }
    if (type == PASS_LPE) {
      passOfLpe[lpeKey] = pass;
    }
    else if (lightgroup.empty()) {
      passesOfType[type] = pass;
    }
    else {
      passOfLightgroup[lightgroupKey] = pass;
    }
  }

  /* A render var whose light path expression the LPE engine cannot compile, or drops above its
   * caps, stays black: one warning naming it. Checked on the passes, as Film compiles them. Those
   * passes are removed (the AOV has none, the output driver leaves it black): they would still
   * take memory, readback and the LPE kernel features. */
  std::unordered_map<string, string> lpeOfPass;
  std::set<string> lpeSet;
  for (const Pass *pass : scene->passes) {
    if (pass->get_type() == PASS_LPE) {
      lpeOfPass[pass->get_name().string()] = pass->get_lpe().string();
      lpeSet.insert(pass->get_lpe().string());
    }
  }
  if (!lpeSet.empty()) {
    const std::vector<string> lpes(lpeSet.begin(), lpeSet.end());
    const std::vector<string> errors = LpeErrors(lpes);
    for (const HdRenderPassAovBinding &aovBinding : aovBindings) {
      const auto passName = _passNames.find(aovBinding.aovName);
      const auto unoccluded = _lpeShadowUnoccluded.find(aovBinding.aovName);
      for (const string &name :
           {passName != _passNames.end() ? passName->second : aovBinding.aovName.GetString(),
            unoccluded != _lpeShadowUnoccluded.end() ? unoccluded->second : string()})
      {
        const auto lpe = lpeOfPass.find(name);
        if (lpe == lpeOfPass.end()) {
          continue;
        }
        const string &error =
            errors[std::lower_bound(lpes.begin(), lpes.end(), lpe->second) - lpes.begin()];
        if (!error.empty()) {
          aovWarning(string("AOV ") + aovBinding.aovName.GetText() + " (light path expression " +
                     *GetLpe(aovBinding) + ") is black: " + error);
          _passNames[aovBinding.aovName] = string();
          _lpeShadowUnoccluded.erase(aovBinding.aovName);
          break;
        }
        // Rendered as OSL reads it, which is not as written: warned, the pass stays
        const string pitfall = LpeOslPitfall(lpe->second);
        if (!pitfall.empty()) {
          aovWarning(string("AOV ") + aovBinding.aovName.GetText() + " (light path expression " +
                     *GetLpe(aovBinding) + ") does not render as written: " + pitfall);
        }
      }
    }
    set<Pass *> blackPasses;
    for (Pass *pass : scene->passes) {
      if (pass->get_type() == PASS_LPE &&
          !errors[std::lower_bound(lpes.begin(), lpes.end(), pass->get_lpe().string()) -
                  lpes.begin()]
               .empty())
      {
        blackPasses.insert(pass);
      }
    }
    if (!blackPasses.empty()) {
      scene->delete_nodes(blackPasses);
    }
  }

  /* The viewport light mix: a noisy pass per light group of the scene, or the noisy pass a render
   * var already has (Film gives each group one slot). */
  lightMixPasses.clear();
  lightMixGroups = GetLightMix() ? SceneLightgroups(scene) : std::set<std::string>();
  for (const std::string &group : lightMixGroups) {
    if (lightMixPasses.size() == kMaxLightMixGroups) {
      aovWarning(string_printf("Light mix uses the first %d light groups only",
                               int(kMaxLightMixGroups)));
      break;
    }
    const auto existing = passOfLightgroup.find(group);
    if (existing != passOfLightgroup.end()) {
      lightMixPasses.emplace_back(group, existing->second->get_name().string());
      continue;
    }
    Pass *pass = scene->create_node<Pass>();
    pass->set_type(PASS_COMBINED);
    pass->set_mode(PassMode::NOISY);
    pass->set_name(ustring("__lightmix_" + group));
    pass->set_lightgroup(ustring(group));
    lightMixPasses.emplace_back(group, pass->get_name().string());
  }
  lightMixActive = !lightMixPasses.empty();
  lightMixCache = LightMixCache();

  /* Deep output: two passes per slot, which no AOV reads, and the sample count the host divides
   * them by (deep_output.cpp): the bound one, else one of its own. Final renders only. */
  const DeepOutput deep = GetDeepOutput();
  const int deepSlots = IsViewport() ? 0 : deep.slots;
  scene->film->set_deep_z_tolerance(deep.zTolerance);
  scene->film->set_deep_z_bias(deep.zBias);
  scene->film->set_deep_exclude_holdouts(deep.excludeHoldouts);
  scene->film->set_deep_world_depth(deep.worldDepth);
  _deepSlots = deepSlots;
  _deepSampleCountPass.clear();
  _deepBeautyPass.clear();
  if (deepSlots > 0) {
    for (int index = 0; index < 2 * deepSlots; index++) {
      Pass *pass = scene->create_node<Pass>();
      pass->set_type(PASS_DEEP);
      pass->set_mode(PassMode::NOISY);
      pass->set_name(ustring(string_printf("%s%02d", kDeepPassPrefix, index)));
    }
    const auto sampleCount = passOfType.find(PASS_SAMPLE_COUNT);
    if (sampleCount != passOfType.end()) {
      _deepSampleCountPass = sampleCount->second->get_name().string();
    }
    else {
      Pass *pass = scene->create_node<Pass>();
      pass->set_type(PASS_SAMPLE_COUNT);
      pass->set_mode(PassMode::NOISY);
      pass->set_name(ustring(kDeepSampleCountPass));
      _deepSampleCountPass = kDeepSampleCountPass;
    }
    /* The beauty's alpha (with the shadows of shadow catchers): the bound beauty, else a pass of
     * its own, which the film merges with its unnamed combined pass. */
    const auto beauty = passOfType.find(PASS_COMBINED);
    if (beauty != passOfType.end()) {
      _deepBeautyPass = beauty->second->get_name().string();
    }
    else {
      Pass *pass = scene->create_node<Pass>();
      pass->set_type(PASS_COMBINED);
      pass->set_mode(PassMode::NOISY);
      pass->set_name(ustring(kDeepBeautyPass));
      _deepBeautyPass = kDeepBeautyPass;
    }
  }

  /* The lights the camera sees go to the visible lights pass when there is one, else to the
   * emission pass (Blender's): Karma's CO alone gets an unread one. */
  if (lpeEmissionBound && !passOfType.count(PASS_VISIBLE_LIGHTS) &&
      !denoisedPassOfType.count(PASS_VISIBLE_LIGHTS))
  {
    Pass *pass = scene->create_node<Pass>();
    pass->set_type(PASS_VISIBLE_LIGHTS);
    pass->set_mode(PassMode::NOISY);
    pass->set_name(ustring("__visible_lights"));
  }

  /* Like Blender (sync.cpp sync_film): the viewport, and renders without a Shadow Catcher pass
   * or Karma's holdout shadow AOV, composite the shadows of shadow catchers into the beauty (into
   * its alpha with a transparent background) instead of leaving them to that pass. So does
   * Karma's Add Holdout Shadows To Beauty, which puts the holdout shadow into the beauty's
   * alpha. */
  scene->film->set_use_approximate_shadow_catcher(
      IsViewport() || (!passOfType.count(PASS_SHADOW_CATCHER) && !holdoutShadowBound) ||
      holdoutShadowAlpha);

  /* Texture baking reads the bake input passes the output driver writes, and the UV map of the
   * target, which the geometry exports for a UV pass. */
  const BakeSettings bake = GetBake();
  if (!bake.object.empty()) {
    const std::pair<PassType, const char *> bakePasses[] = {
        {PASS_BAKE_PRIMITIVE, kBakePrimitivePass},
        {PASS_BAKE_DIFFERENTIAL, kBakeDifferentialPass},
        {PASS_UV, "BakeUV"},
        {PASS_BAKE_OBJECT, kBakeObjectPass},
    };
    for (const auto &[type, name] : bakePasses) {
      if ((type == PASS_UV && passOfType.count(PASS_UV)) ||
          (type == PASS_BAKE_OBJECT && !bake.useSources()))
      {
        continue;
      }
      Pass *pass = scene->create_node<Pass>();
      pass->set_type(type);
      pass->set_mode(PassMode::NOISY);
      pass->set_name(ustring(name));
    }
  }

  /* The samples of each pixel for Karma's per sample AOVs: a bound or other sample count pass
   * (the kernel writes only one), else one of their own. */
  _perSampleCountPass.clear();
  if (std::any_of(aovBindings.begin(), aovBindings.end(), [](const auto &aovBinding) {
        return IsPerSampleAov(GetSourceName(aovBinding));
      }))
  {
    /* Any mode: bound data passes are made noisy only by Film::update_passes. */
    const Pass *sampleCount = nullptr;
    for (const Pass *pass : scene->passes) {
      if (pass->get_type() == PASS_SAMPLE_COUNT) {
        sampleCount = pass;
        break;
      }
    }
    if (!sampleCount) {
      Pass *pass = scene->create_node<Pass>();
      pass->set_type(PASS_SAMPLE_COUNT);
      pass->set_mode(PassMode::NOISY);
      pass->set_name(ustring("__per_sample_count"));
      sampleCount = pass;
    }
    _perSampleCountPass = sampleCount->get_name().string();
  }

  /* Like Blender (session.cpp bake), the Shadow bake (the Shadow Catcher pass) makes the bake
   * target a shadow catcher: the geometry sets it (UpdateObjectSettings) when synced again. */
  const bool bakeShadowCatcher = !bake.object.empty() && shadowCatcherBound;
  if (_bakeShadowCatcher.exchange(bakeShadowCatcher) != bakeShadowCatcher) {
    RequestResync(false, true);
  }

  /* The flow of the temporal denoiser: a motion pass, also when no render var binds one. */
  _syncedTemporalDenoise = UseTemporalDenoise();
  if (_syncedTemporalDenoise && !motionPassBound) {
    Pass *pass = scene->create_node<Pass>();
    pass->set_type(PASS_MOTION);
    pass->set_mode(PassMode::NOISY);
    pass->set_name(ustring("__temporal_denoise_motion"));
    motionPassBound = true;
  }
  /* DLSS in final renders: its motion guides (denoiser passes) need the motion samples. */
  _syncedDlssFinal = UseDlssFinal();
  motionPassBound |= _syncedDlssFinal;

  /* A motion pass added or removed while rendering, which the render settings did not have. */
  const std::vector<float> motionTimes = GetMotionTimes();
  _motionPassBound = motionPassBound;
  if (GetMotionTimes() != motionTimes) {
    RequestResync(false, true);
  }

  /* Geometry only exports the UV map for the UV pass when synced with the pass, which husk binds
   * after the first sync (Scene::need_global_attribute). */
  if (scene->need_global_attribute(ATTR_STD_UV) && !neededUV) {
    RequestResync(false, true);
  }

  const bool primvarAovsChanged = primvarAovs != _primvarAovs;
  _primvarAovs = std::move(primvarAovs);

  /* A shader resolves its AOV outputs (also the primId and instanceId every material writes for
   * picking) to offsets in the AOV passes when it is built: with other AOV passes it writes into
   * whatever passes are at those offsets now (the viewport's picking AOVs gone after switching
   * from the beauty to an LPE wrote the prim IDs into the LPE passes). Rebuild the shaders then.
   * Not on the first sync: no shader was built for passes yet. */
  std::vector<std::pair<int, std::string>> aovPassLayout;
  for (const Pass *pass : scene->passes) {
    if (pass->get_type() == PASS_AOV_COLOR || pass->get_type() == PASS_AOV_VALUE) {
      aovPassLayout.emplace_back(pass->get_type(), pass->get_name().string());
    }
  }
  const bool aovPassesChanged = _aovPassLayout && *_aovPassLayout != aovPassLayout;
  _aovPassLayout = std::move(aovPassLayout);
  return primvarAovsChanged || aovPassesChanged;
}

std::vector<float> HdCyclesSession::GetMotionTimes(const float shutterOpen,
                                                   const float shutterClose,
                                                   const int steps,
                                                   const int samples) const
{
  if (!session->scene->integrator->get_motion_blur()) {
    /* Motion pass: the previous and next frame, like Blender (Scene::motion_shutter_time() is 2
     * frames). With motion blur the motion pass comes from the shutter samples below. */
    const auto active = std::find_if(_motionPassSettings.begin(),
                                     _motionPassSettings.end(),
                                     [](const auto &settings) { return settings.second.first; });
    const bool settingsMotionPass = active != _motionPassSettings.end() ?
                                        active->second.second :
                                        std::any_of(_motionPassSettings.begin(),
                                                    _motionPassSettings.end(),
                                                    [](const auto &settings) {
                                                      return settings.second.second;
                                                    });
    if (!settingsMotionPass && !_motionPassBound) {
      return {};
    }
    return {-1.0f, 0.0f, 1.0f};
  }

  // Three steps for Blender's default of one motion step for objects
  const int numSteps = samples > 0 ? (std::min(samples, 129) | 1) :
                                     (1 << (steps > 0 ? std::min(steps, 7) : _motionSteps)) + 1;
  if (_motionBlurDisabled || !(shutterClose > shutterOpen) || numSteps < 3) {
    return {};
  }
  std::vector<float> times(numSteps);
  for (int i = 0; i < numSteps; i++) {
    times[i] = shutterOpen + (shutterClose - shutterOpen) * float(i) / float(numSteps - 1);
  }
  return times;
}

void HdCyclesSession::SetRenderSettingsPrimvarAovs(const SdfPath &id,
                                                   const bool active,
                                                   std::vector<std::pair<string, string>> &&aovs)
{
  if (aovs.empty() && !active) {
    _renderSettingsPrimvarAovs.erase(id);
  }
  else {
    _renderSettingsPrimvarAovs[id] = {active, std::move(aovs)};
  }

  std::vector<std::pair<string, string>> primvarAovs;
  for (const auto &[path, settings] : _renderSettingsPrimvarAovs) {
    if (settings.first) {
      primvarAovs = settings.second;
      break;
    }
    for (const auto &aov : settings.second) {
      if (std::find(primvarAovs.begin(), primvarAovs.end(), aov) == primvarAovs.end()) {
        primvarAovs.push_back(aov);
      }
    }
  }

  if (primvarAovs != _primvarAovs) {
    _primvarAovs = std::move(primvarAovs);
    UpdateDefaultSurface();
    /* Every shader writes the primvar AOVs, and geometry exports the primvars shaders read. */
    RequestResync(true, true);
  }
}

void HdCyclesSession::SetRenderSettingsMotionPass(const SdfPath &id,
                                                  const bool active,
                                                  const bool motionPass)
{
  const std::vector<float> motionTimes = GetMotionTimes();
  if (active || motionPass) {
    _motionPassSettings[id] = {active, motionPass};
  }
  else {
    _motionPassSettings.erase(id);
  }
  if (GetMotionTimes() != motionTimes) {
    RequestResync(false, true);
  }
}

void HdCyclesSession::UpdateDefaultSurface()
{
  UpdateDefaultSurface(nullptr, KarmaFakeCaustics());
}

void HdCyclesSession::UpdateDefaultSurface(unique_ptr<ShaderGraph> graph,
                                           const KarmaFakeCaustics &fakeCaustics)
{
  if (!_ownCyclesSession) {
    return;  // The application owns the scene and its default shaders
  }

  Scene *const scene = session->scene.get();
  if (!graph) {
    graph = make_unique<ShaderGraph>();
    DiffuseBsdfNode *diffuseNode = graph->create_node<DiffuseBsdfNode>();
    graph->connect(diffuseNode->output("BSDF"), graph->output()->input("Surface"));

    /* The clay material override is the gray Diffuse BSDF, like in HdCyclesMaterial::Sync. */
    if (GetMaterialOverride() != "clay") {
      // Wire up object color in default surface material
      ObjectInfoNode *objectNode = graph->create_node<ObjectInfoNode>();

      /* A displayColor (or Cd) primvar of any interpolation, like Karma and Storm; the object
       * color (constant or per-instance displayColor, else 0.8 gray) without one. */
      AttributeNode *colorNode = graph->create_node<AttributeNode>();
      colorNode->set_attribute(ustring(HdTokens->displayColor.GetString()));

      graph->connect(objectNode->output("Color"), colorNode->input("Missing"));
      graph->connect(colorNode->output("Color"), diffuseNode->input("Color"));
    }
  }

  HdCyclesMaterial::FinishGraph(
      graph.get(), *this, HdCyclesMaterial::GraphRole::SURFACE, fakeCaustics);
  const AttributeRequestSet attributes = scene->default_surface->attributes;
  scene->default_surface->set_graph(std::move(graph));
  scene->default_surface->tag_update(scene);
  UpdateStencilShaders(scene->default_surface);

  /* Geometry only exports the primvars that shaders read when it is synced. */
  if (scene->default_surface->attributes.modified(attributes)) {
    RequestResync(false, true);
  }
}

string HdCyclesSession::GetPassName(const TfToken &aovName) const
{
  const auto lock = LockAovBindings();
  const auto it = _passNames.find(aovName);
  return it != _passNames.end() ? it->second : aovName.GetString();
}

string HdCyclesSession::GetLpeShadowUnoccludedPass(const TfToken &aovName) const
{
  const auto lock = LockAovBindings();
  const auto it = _lpeShadowUnoccluded.find(aovName);
  return it != _lpeShadowUnoccluded.end() ? it->second : string();
}

string HdCyclesSession::GetLpeHoldoutCoveragePass(const TfToken &aovName) const
{
  const auto lock = LockAovBindings();
  const auto it = _lpeHoldoutCoverage.find(aovName);
  return it != _lpeHoldoutCoverage.end() ? it->second : string();
}

bool HdCyclesSession::IsLpeNegated(const TfToken &aovName) const
{
  const auto lock = LockAovBindings();
  return _lpeNegated.count(aovName) != 0;
}

/* The short lock is enough to use the bound buffers: RemoveAovBinding() takes it too before a
 * buffer is deleted. */
bool HdCyclesSession::AovBindingsConverged() const
{
  const std::lock_guard<std::mutex> lock(_aovBindingsReadMutex);
  for (const HdRenderPassAovBinding &aovBinding : _aovBindings) {
    if (aovBinding.renderBuffer && !aovBinding.renderBuffer->IsConverged()) {
      return false;
    }
  }
  return true;
}

/* Does not wait for an output driver write in progress (the viewport's UI thread resets on every
 * edit). Its pixels of the previous render may land after this, as they could land after the
 * reset before: the buffers show the previous image until the new render's first update
 * overwrites it either way. Only the converged flags must not follow them (MarkConverged). */
void HdCyclesSession::ResetConverged()
{
  const std::lock_guard<std::mutex> lock(_aovBindingsReadMutex);
  ++_convergedResets;
  _firstPixelTime = -1.0;
  for (const HdRenderPassAovBinding &aovBinding : _aovBindings) {
    if (auto *const renderBuffer = static_cast<HdCyclesRenderBuffer *>(aovBinding.renderBuffer)) {
      renderBuffer->SetConverged(false);
    }
  }
}

unsigned int HdCyclesSession::GetConvergedResets() const
{
  const std::lock_guard<std::mutex> lock(_aovBindingsReadMutex);
  return _convergedResets;
}

void HdCyclesSession::MarkConverged(const unsigned int resets)
{
  const std::lock_guard<std::mutex> lock(_aovBindingsReadMutex);
  if (resets != _convergedResets) {
    return;
  }
  for (const HdRenderPassAovBinding &aovBinding : _aovBindings) {
    if (auto *const renderBuffer = static_cast<HdCyclesRenderBuffer *>(aovBinding.renderBuffer)) {
      renderBuffer->SetConverged(true);
    }
  }
}

void HdCyclesSession::MarkFirstPixel(const unsigned int resets, const double totalTime)
{
  const std::lock_guard<std::mutex> lock(_aovBindingsReadMutex);
  if (resets == _convergedResets && _firstPixelTime < 0.0) {
    _firstPixelTime = totalTime;
  }
}

double HdCyclesSession::GetFirstPixelTime() const
{
  const std::lock_guard<std::mutex> lock(_aovBindingsReadMutex);
  return _firstPixelTime;
}

void HdCyclesSession::SetCheckpoint(const Checkpoint &checkpoint)
{
  const std::lock_guard<std::mutex> lock(_checkpointMutex);
  if (checkpoint.path != _checkpoint.path) {
    _checkpointWritten = false;
  }
  _checkpoint = checkpoint;
}

void HdCyclesSession::UpdateCheckpoint(const std::string &settings)
{
  const std::lock_guard<std::mutex> lock(_checkpointMutex);
  const bool use = session->params.background && !_checkpoint.path.empty();
  session->params.checkpoint_interval = use ? _checkpoint.interval : 0.0;
  if (!use) {
    return;
  }
  _checkpointSettings = settings;
  _checkpointDenoise = session->scene->integrator->get_denoise_params();
  /* At each reset until this render wrote a checkpoint: a husk frame can reset more than once
   * before its first one. Session::resume() still checks the size, passes and samples. */
  if (!_checkpoint.resume || _checkpointWritten || !path_exists(_checkpoint.path)) {
    return;
  }
  unique_ptr<RenderBuffers> buffers = make_unique<RenderBuffers>(session->device.get());
  DenoiseParams denoise;
  string fileSettings;
  if (!TileManager::read_full_buffer_from_disk(
          _checkpoint.path, buffers.get(), &denoise, &fileSettings) ||
      fileSettings != settings)
  {
    LOG_WARNING << "Checkpoint rejected, not read or other render settings: " << _checkpoint.path;
    LOG_DEBUG << "Checkpoint settings:\n" << fileSettings << "\nRender settings:\n" << settings;
    return;
  }
  LOG_INFO << "Resuming from checkpoint " << _checkpoint.path << " at sample "
           << buffers->params.samples;
  session->resume(std::move(buffers));
}

void HdCyclesSession::RemoveCheckpoint()
{
  const std::lock_guard<std::mutex> lock(_checkpointMutex);
  if (session->params.background && !_checkpoint.path.empty()) {
    path_remove(_checkpoint.path);
    _checkpointWritten = false;
  }
}

void HdCyclesSession::RequestResync(const bool materials, const bool rprims)
{
  if (!_resyncEnabled) {
    return;
  }
  if (materials) {
    resyncMaterials = true;
  }
  if (rprims && !rprimsResyncing) {
    resyncRprims = true;
  }
  /* husk and the viewport only sync again while the render is not converged. */
  ResetConverged();
}

void HdCyclesSession::RequestMaterialResync(const std::string &material)
{
  if (!_resyncEnabled || material.empty()) {
    return;
  }
  {
    const std::lock_guard<thread_mutex> lock(_resyncMaterialIdsMutex);
    _resyncMaterialIds.insert(material);
  }
  ResetConverged();
}

std::set<std::string> HdCyclesSession::TakeMaterialResyncs()
{
  const std::lock_guard<thread_mutex> lock(_resyncMaterialIdsMutex);
  return std::exchange(_resyncMaterialIds, {});
}

void HdCyclesSession::AddUnboundGeometry(const std::string &material, const std::string &geometry)
{
  const std::lock_guard<thread_mutex> lock(_resyncMaterialIdsMutex);
  _unboundGeometry[material].insert(geometry);
}

void HdCyclesSession::RequestRebind(const std::string &material)
{
  {
    const std::lock_guard<thread_mutex> lock(_resyncMaterialIdsMutex);
    const auto it = _unboundGeometry.find(material);
    if (it == _unboundGeometry.end()) {
      return;
    }
    _rebinds.merge(it->second);
    _unboundGeometry.erase(it);
  }
  ResetConverged();
}

std::set<std::string> HdCyclesSession::TakeRebinds()
{
  const std::lock_guard<thread_mutex> lock(_resyncMaterialIdsMutex);
  return std::exchange(_rebinds, {});
}

bool HdCyclesSession::CanDeferSync(const double deferredSince) const
{
  /* Opt-in with HD_CYCLES_DEFER_SYNC=1: otherwise viewport syncs wait for the scene lock, like
   * batch renders (the deferral added about 240 ms to the edit window stall, KNOWN_ISSUES #85). */
  static const bool deferSync = TfGetenvBool("HD_CYCLES_DEFER_SYNC", false);
  /* HD_CYCLES_TIMING_LOCK: count the syncs of deferred prims, which SendResync() asked for. */
  static const bool timeLock = TfGetenvBool("HD_CYCLES_TIMING_LOCK", false);
  if (timeLock && deferredSince != 0.0) {
    ++deferredRetries;
  }
  /* 2 s: longer than a heavy scene update (a light tree of 1M emitters takes 0.6 s), which a
   * shorter cap would wait out on the UI thread. No starvation: the session thread only locks
   * for updates that syncs started, and deferred prims start none. Without the resync scene
   * index a deferred prim would not sync again before its next edit: wait instead. */
  return deferSync && !session->params.background && _resyncEnabled && resyncSceneIndexFound &&
         (deferredSince == 0.0 || time_dt() - deferredSince < 2.0);
}

void HdCyclesSession::DeferSync(const SdfPath &id, const TfToken &sprimType)
{
  bool first;
  {
    const std::lock_guard<thread_mutex> lock(_resyncMaterialIdsMutex);
    first = _deferredSyncs.empty();
    _deferredSyncs.emplace_back(id, sprimType);
  }
  /* Once per SendResync() round: IsResyncing() keeps the render unconverged until it is synced. */
  if (first) {
    ResetConverged();
  }
}

std::vector<std::pair<SdfPath, TfToken>> HdCyclesSession::TakeDeferredSyncs()
{
  const std::lock_guard<thread_mutex> lock(_resyncMaterialIdsMutex);
  return std::exchange(_deferredSyncs, {});
}

void HdCyclesSession::RemoveAovBinding(HdRenderBuffer *renderBuffer)
{
  // Waits for the output driver to stop writing to the buffer, which is deleted after this
  const auto lock = LockAovBindings();
  const std::lock_guard<std::mutex> readLock(_aovBindingsReadMutex);
  for (HdRenderPassAovBinding &aovBinding : _aovBindings) {
    if (renderBuffer == aovBinding.renderBuffer) {
      aovBinding.renderBuffer = nullptr;
      break;
    }
  }

  if (renderBuffer == _displayAovBinding.renderBuffer) {
    _displayAovBinding.renderBuffer = nullptr;
  }
}

// The light path expression check of the Cycles Render Settings LOP (houdini/python3.13libs/
// cycles_lpe.py calls it through ctypes): 1 when a render var with the expression renders, else 0
// and why in `error` (`size` bytes with the terminating null).
extern "C" ARCH_EXPORT int HdCyclesCheckLpe(const char *authored, char *error, const int size)
{
  const string lpe = NormalizeLpe(authored ? authored : "");
  string prefix;
  string expr;
  // Hydra renders `shadow;X` from X and `unoccluded;X` with the same prefixes.
  const string checked = SplitLpeShadow(lpe, prefix, expr) ? prefix + expr : lpe;
  string message;
  if (checked.empty()) {
    message = "empty expression";
  }
  else if (LpeToPassType(checked) == PASS_LPE) {
    // shortcut: OSL prints why it cannot parse to std::cerr only, so cerr is redirected for the
    // check; another thread's cerr output in that moment lands in the message. A UI check only.
    std::ostringstream parser;
    std::streambuf *const cerr = std::cerr.rdbuf(parser.rdbuf());
    message = LpeErrors({checked})[0];
    std::cerr.rdbuf(cerr);
    if (message.empty()) {
      message = LpeOslPitfall(checked);
    }
    const string said = parser.str();
    // "[pathexp] Parse error<why> at char <n>", once per compile of the expression
    const size_t at = said.find("Parse error");
    if (!message.empty() && at != string::npos) {
      const size_t begin = at + strlen("Parse error");
      message = "parse error: " +
                string_strip(said.substr(begin, said.find('\n', begin) - begin));
    }
  }
  if (error && size > 0) {
    const size_t n = std::min(message.size(), size_t(size - 1));
    memcpy(error, message.data(), n);
    error[n] = '\0';
  }
  return message.empty() ? 1 : 0;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
