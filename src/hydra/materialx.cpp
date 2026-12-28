/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/materialx.h"
#include "hydra/material.h"
#include "hydra/node_util.h"
#include "hydra/normal_map.h"
#include "hydra/util.h"
#include "scene/shader_graph.h"
#include "scene/shader_nodes.h"
#include "util/colorspace.h"
#include "util/ies.h"
#include "util/path.h"

#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/getenv.h>
#include <pxr/base/tf/stringUtils.h>
#include <pxr/base/vt/types.h>
#include <pxr/imaging/hd/dataSourceMaterialNetworkInterface.h>
#include <pxr/imaging/hd/materialConnectionSchema.h>
#include <pxr/imaging/hd/materialNodeSchema.h>
#include <pxr/imaging/hdMtlx/hdMtlx.h>
#include <pxr/usd/sdf/assetPath.h>

#include <MaterialXCore/Document.h>
#include <MaterialXCore/Unit.h>
#include <MaterialXFormat/XmlIo.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <tuple>

HDCYCLES_NAMESPACE_OPEN_SCOPE

namespace {

namespace mx = MaterialX;

// clang-format off
TF_DEFINE_PRIVATE_TOKENS(MaterialXTokens,
    (mtlx)
    (kma)
    (surface)
    (displacement)
    (volume)
);
// clang-format on

/* What a MaterialX value is in the Cycles graph. Vector2 values are 3D vectors with Z = 0, the
 * fourth component of color4 and vector4 values is a separate float. Matrices are rows of Vec3
 * (matrix33) or Vec4 (matrix44) values. */
enum class Kind { None, Float, Vec3, Vec4, Mat3, Mat4, Closure, String };

/* A value as the type of its input, null when it does not parse. Houdini authors booleans as
 * integers (thin_walled of its MaterialX VOPs), and its Bool toggles reach integer and float
 * inputs (a switch's `which`) as true/false, both of which MaterialX rejects. */
mx::ValuePtr ParseValue(const std::string &str, const std::string &type)
{
  if ((type == "integer" || type == "float") && (str == "true" || str == "false")) {
    return mx::Value::createValueFromStrings(str == "true" ? "1" : "0", type);
  }
  if (type == "boolean" && str != "true" && str != "false") {
    char *end = nullptr;
    const float number = strtof(str.c_str(), &end);
    if (end != str.c_str() && *end == '\0') {
      return mx::Value::createValue(number != 0.0f);
    }
  }
  return mx::Value::createValueFromStrings(str, type);
}

bool IsMatrix(const Kind kind)
{
  return kind == Kind::Mat3 || kind == Kind::Mat4;
}

Kind KindOf(const std::string &type)
{
  if (type == "float" || type == "integer" || type == "boolean") {
    return Kind::Float;
  }
  if (type == "color3" || type == "vector3" || type == "vector2") {
    return Kind::Vec3;
  }
  if (type == "color4" || type == "vector4") {
    return Kind::Vec4;
  }
  if (type == "matrix33") {
    return Kind::Mat3;
  }
  if (type == "matrix44") {
    return Kind::Mat4;
  }
  if (type == "string" || type == "filename") {
    return Kind::String;
  }
  if (type == "BSDF" || type == "EDF" || type == "VDF" || type == "surfaceshader" ||
      type == "displacementshader" || type == "volumeshader" || type == "material")
  {
    return Kind::Closure;
  }
  return Kind::None;
}

/* A translated MaterialX value: a Cycles node output or a constant. */
struct Val {
  Kind kind = Kind::None;
  /* Float, Vec3 or Closure output, or the color of a Vec4. */
  ShaderOutput *out = nullptr;
  /* Fourth component of a Vec4. */
  ShaderOutput *alpha = nullptr;
  /* Constant, for the parts without an output. */
  float4 c = zero_float4();
  std::string str;
  /* Color space of a file name. */
  std::string colorspace;
  /* Value of a MaterialX default geometric property (shading normal, tangent, ...). */
  bool geomDefault = false;
  /* X and Y are linked to the same output, as in a textured isotropic roughness. False does not
   * mean that they differ. */
  bool equalXY = false;
  /* Output of chiang_hair_roughness: the Cycles hair roughnesses (longitudinal, azimuthal), from
   * which Cycles computes the variance and logistic scale itself, instead of those. */
  bool hairRoughness = false;
  /* Throughput of a BSDF: the part of the light it lets through to a base it is layered over,
   * 1 - its directional albedo as in MaterialX's GLSL. The output, or else the constant; 1 by
   * default, a plain add. */
  ShaderOutput *throughput = nullptr;
  float throughputC = 1.0f;
  /* Reflection and transmission of a Fresnel interface (dielectric_bsdf, generalized_schlick_bsdf
   * R and T): the transmission already carries 1 - Fresnel, so the reflection over it adds. */
  bool fresnelR = false, fresnelT = false;
  /* That interface: its IOR (dielectric_bsdf) or color0 (generalized_schlick_bsdf), and normal. */
  std::vector<Val> fresnel;
  /* Rows of a matrix, in MaterialX's row-major order; none for the identity. */
  std::vector<Val> rows;

  bool isConstant() const
  {
    return out == nullptr && alpha == nullptr;
  }
};

Val Const(const float x)
{
  Val v;
  v.kind = Kind::Float;
  v.c = make_float4(x, x, x, x);
  return v;
}

Val Const(const float x, const float y, const float z)
{
  Val v;
  v.kind = Kind::Vec3;
  v.c = make_float4(x, y, z, 1.0f);
  return v;
}

Val Of(ShaderOutput *out, const Kind kind)
{
  Val v;
  v.kind = kind;
  v.out = out;
  return v;
}

float Get(const float4 &c, const int i)
{
  return i == 0 ? c.x : i == 1 ? c.y : i == 2 ? c.z : c.w;
}

/* Cycles hair roughness for a chiang_hair_bsdf longitudinal variance or azimuthal logistic scale:
 * inverts the polynomials of chiang_hair_roughness, which Cycles applies itself. */
float HairRoughness(float value, const bool azimuthal)
{
  value = std::clamp(value, 0.001f, 1.0f);
  float lo = 0.0f, hi = 1.0f;
  for (int i = 0; i < 32; i++) {
    const float b = 0.5f * (lo + hi);
    const float f = azimuthal ? 0.265f * b + 1.194f * b * b + 5.372f * powf(b, 22.0f) :
                                sqr(0.726f * b + 0.812f * b * b + 3.7f * powf(b, 20.0f));
    (f < value ? lo : hi) = b;
  }
  return 0.5f * (lo + hi);
}

std::string NormalizeName(const std::string &name)
{
  std::string result;
  for (const char c : name) {
    if (c != '_' && c != ' ') {
      result += std::tolower(static_cast<unsigned char>(c));
    }
  }
  return result;
}

/* Node definition of a node. Inputs of other types than the definition (as Houdini authors when
 * e.g. a vector is connected to a color) need a rough match. */
mx::NodeDefPtr NodeDef(const mx::NodePtr &node)
{
  mx::NodeDefPtr nodeDef = node->getNodeDef();
  /* A node definition string resolves in the node's document only, which has copies of the
   * definitions of its categories, not of other ones (as set by version upgrades). */
  if (!nodeDef && node->hasNodeDefString() && node->getDocument()->hasDataLibrary()) {
    nodeDef = node->getDocument()->getDataLibrary()->getNodeDef(node->getNodeDefString());
  }
  return nodeDef ? nodeDef : node->getNodeDef(mx::EMPTY_STRING, true);
}

bool IsSpace(const std::string &space, const char *name)
{
  return space == name || (std::string(name) == "object" && space == "model");
}

/* An IES profile with its largest value, by which MDL normalizes light profiles. */
struct PeakIES : IESFile {
  float peak() const
  {
    float result = 0.0f;
    for (const auto &values : intensity) {
      for (const float value : values) {
        result = std::max(result, value);
      }
    }
    return result;
  }
};

class Translator {
 public:
  Translator(ShaderGraph *graph,
             mx::DocumentPtr doc,
             const SdfPath &materialId,
             const float lightCone = 90.0f)
      : _graph(graph), _doc(std::move(doc)), _materialId(materialId), _lightCone(lightCone)
  {
  }

  ~Translator()
  {
    WarnUnread();
  }

  /* Value of an output of a node in the document. */
  Val Eval(const mx::NodePtr &node, const std::string &output)
  {
    return Eval(node, output, nullptr);
  }

  /* Connect an output of a node in the document to an input, or set it as constant. */
  bool LinkOutput(const mx::NodePtr &node, const std::string &output, ShaderInput *in)
  {
    const Val v = Eval(node, output, nullptr);
    Link(v, in);
    return v.kind != Kind::None;
  }

  /* Set for the translator of a material's surface terminal: OpenPBR transmission_depth and glTF
   * attenuation then build the interior volume of the surface, for the material's Volume. */
  bool interiorVolume = false;

  const Val &Interior() const
  {
    return _interior;
  }

  /* Karma's AOVs (kma_aov): the inputs "aov:<name>" of a surface shader node. */
  void OutputAovInputs(const mx::NodePtr &node)
  {
    for (const mx::InputPtr &input : node->getInputs()) {
      if (TfStringStartsWith(input->getName(), "aov:")) {
        OutputAov(input->getName().substr(4), Input(node, input->getName(), nullptr));
      }
    }
  }

 private:
  /* Expansion of a node defined by a node graph: interface inputs of the graph resolve to the
   * inputs of the node, in the scope of the node. */
  struct Scope {
    mx::NodePtr instance;
    const Scope *parent;
  };

  ShaderGraph *_graph;
  mx::DocumentPtr _doc;
  SdfPath _materialId;
  /* Cone angle of the light of a light filter network, 90 for none. */
  float _lightCone;
  std::deque<Scope> _scopes;
  /* Evaluations for a thin-walled surface (thin_surface, surface thin_walled) are their own. */
  std::map<std::tuple<const Scope *, const mx::Element *, std::string, bool>, Val> _evaluated;
  /* The evaluations in progress, one per level of the graph. */
  std::set<std::tuple<const Scope *, const mx::Element *, std::string, bool>> _evaluating;
  bool _thin = false;
  std::map<ShaderOutput *, ShaderNode *> _separated;
  std::optional<TangentFrame> _uvFrame;
  /* Height and scale of the heighttonormal nodes, by their output. */
  std::map<ShaderOutput *, std::pair<Val, Val>> _heights;
  /* kma_curvature amounts, see AtomicKarma. */
  std::map<std::tuple<const mx::Element *,
                      bool,
                      ShaderOutput *,
                      float,
                      float,
                      float,
                      ShaderOutput *,
                      float,
                      ShaderOutput *,
                      float,
                      ShaderOutput *,
                      float,
                      int>,
           Val>
      _curvature;
  /* Outputs of `surface` nodes without a BSDF or EDF (only their opacity, if any). */
  std::set<const ShaderOutput *> _emptySurfaces;
  /* Interior volume closure of the surface, see interiorVolume. */
  Val _interior;
  /* The authored inputs (connected, or not their default) of the nodes translated here, by their
   * warning, and the inputs the translations read: per node over all its outputs and scopes, as
   * outputs read different inputs. Authored inputs never read are warned in the end (WarnUnread),
   * except on nodes not checked: node graph expansions read them through the graph's interface,
   * unsupported nodes are warned as a whole. */
  std::map<std::string, std::pair<const mx::Element *, std::string>> _authored;
  std::set<std::pair<const mx::Element *, std::string>> _read;
  std::set<const mx::Element *> _unchecked;

  void Warn(const std::string &message)
  {
    MaterialWarning("MaterialX material " + _materialId.GetString() + ": " + message);
  }

  /* Inputs a translation does not read on purpose: no warning (WarnUnread). */
  static bool IsExemptInput(const std::string &category, const std::string &name)
  {
    static const std::set<std::pair<std::string, std::string>> exempt = {
        /* Karma ignores it too: opacity is presence, as on the USD path. */
        {"UsdPreviewSurface", "opacityMode"},
        /* No effect in a path tracer. */
        {"UsdPreviewSurface", "occlusion"},
        {"gltf_pbr", "occlusion"},
        /* MaterialX's graphs ignore them too; displacement is the displacement terminal's. */
        {"UsdPreviewSurface", "displacement"},
        {"gltf_pbr", "dispersion"},
        {"surfacematerial", "displacementshader"},
        /* Only for a missing file: library graphs set it (hmtlxpbrtextureset). */
        {"image", "default"},
        /* Only ggx exists. */
        {"dielectric_bsdf", "distribution"},
        {"conductor_bsdf", "distribution"},
        {"generalized_schlick_bsdf", "distribution"},
        /* Read by a layer over the base (EvalNode); alone the node is warned as a whole. */
        {"thin_film_bsdf", "thickness"},
        {"thin_film_bsdf", "ior"},
        /* Read as value strings (AtomicKarma). */
        {"kma_ramp", "keys"},
        {"kma_ramp", "values"},
        {"kma_ramp", "basis"},
        /* Read where they have an effect; elsewhere they have none, in MaterialX too, or the
         * case warns of its own. Reflection only: unread by scatter_mode T. */
        {"dielectric_bsdf", "retroreflective"},
        {"generalized_schlick_bsdf", "retroreflective"},
        {"dielectric_bsdf", "thinfilm_ior"},
        {"generalized_schlick_bsdf", "thinfilm_ior"},
        /* Metallic workflow only. */
        {"UsdPreviewSurface", "metallic"},
        {"UsdPreviewSurface", "ior"},
        /* Not thin only (pbrt-v3). */
        {"disney_bsdf_2015", "scatterDistance"},
        /* Only with a readable profile ("cannot read the IES file" otherwise). */
        {"measured_edf", "normal"},
        /* Only without a readable file, as image's. */
        {"hextiledimage", "default"},
        {"hextilednormalmap", "default"},
        /* Unused in MaterialX 1.39 too (stdlib_defs.mtlx: "to be removed"). */
        {"time", "fps"},
        /* Only for the interior volume of a closed surface (transmission_depth > 0). */
        {"standard_surface", "transmission_scatter_anisotropy"},
    };
    return exempt.count({category, name}) != 0;
  }

  /* Whether an input changes its node: connected, or a value other than its definition's
   * default. An interface input of a node graph expansion is authored when the instance's is. */
  bool Authored(const mx::InputPtr &in, const mx::InputPtr &def, const Scope *scope)
  {
    if (in->hasInterfaceName() && scope) {
      const mx::InputPtr outer = scope->instance->getInput(in->getInterfaceName());
      const mx::NodeDefPtr outerDef = outer ? NodeDef(scope->instance) : nullptr;
      return outer && Authored(outer,
                               outerDef ? outerDef->getActiveInput(outer->getName()) : nullptr,
                               scope->parent);
    }
    if (in->hasNodeName() || in->hasNodeGraphString()) {
      return true;
    }
    if (!in->hasValueString()) {
      return false;
    }
    if (!def || !def->hasValueString()) {
      return true;
    }
    /* Parsed values: "1,1,1" is "1, 1, 1", and inputs may be authored as strings. */
    const mx::ValuePtr v = ParseValue(in->getValueString(), def->getType());
    const mx::ValuePtr d = def->getValue();
    return !v || !d || v->getValueString() != d->getValueString();
  }

  /* Note the authored inputs of a node translated here (_authored). Not inlined: EvalNode's
   * stack frame is per level of a graph. */
  ccl_never_inline void NoteAuthored(const mx::NodePtr &node,
                                     const mx::NodeDefPtr &nodeDef,
                                     const Scope *scope)
  {
    const std::string &category = node->getCategory();
    for (const mx::InputPtr &in : node->getInputs()) {
      const std::string &name = in->getName();
      if (TfStringStartsWith(name, "aov:") || IsExemptInput(category, name) ||
          !Authored(in, nodeDef->getActiveInput(name), scope))
      {
        continue;
      }
      _authored.emplace("input " + name + " of " + category + " node " + node->getNamePath() +
                            " is not supported: ignored",
                        std::make_pair(node.get(), name));
    }
  }

  void WarnUnread()
  {
    for (const auto &[message, key] : _authored) {
      if (!_read.count(key) && !_unchecked.count(key.first)) {
        Warn(message);
      }
    }
  }

  /* Cycles graph helpers. */

  ShaderNode *Create(const char *type)
  {
    const NodeType *nodeType = NodeType::find(ustring(type));
    assert(nodeType);
    return _graph->create_node(nodeType);
  }

  static ShaderInput *In(ShaderNode *node, const char *name)
  {
    const std::string normName = NormalizeName(name);
    for (ShaderInput *in : node->inputs) {
      if (NormalizeName(in->name().string()) == normName) {
        return in;
      }
    }
    for (ShaderInput *in : node->inputs) {
      if (NormalizeName(in->socket_type.name.string()) == normName) {
        return in;
      }
    }
    TF_CODING_ERROR("No input %s on Cycles node %s", name, node->type->name.c_str());
    return nullptr;
  }

  static ShaderOutput *Out(ShaderNode *node, const char *name)
  {
    const std::string normName = NormalizeName(name);
    for (ShaderOutput *out : node->outputs) {
      if (NormalizeName(out->name().string()) == normName ||
          NormalizeName(out->socket_type.name.string()) == normName)
      {
        return out;
      }
    }
    TF_CODING_ERROR("No output %s on Cycles node %s", name, node->type->name.c_str());
    return nullptr;
  }

  static void SetEnum(ShaderNode *node, const char *socketName, const char *value)
  {
    const SocketType *socket = node->type->find_input(ustring(socketName));
    if (socket && socket->enum_values && socket->enum_values->exists(ustring(value))) {
      node->set(*socket, ustring(value));
    }
    else {
      TF_CODING_ERROR("No value %s for %s on %s", value, socketName, node->type->name.c_str());
    }
  }

  static void SetString(ShaderNode *node, const char *socketName, const std::string &value)
  {
    if (const SocketType *socket = node->type->find_input(ustring(socketName))) {
      node->set(*socket, ustring(value));
    }
  }

  static void SetBool(ShaderNode *node, const char *socketName, const bool value)
  {
    if (const SocketType *socket = node->type->find_input(ustring(socketName))) {
      node->set(*socket, value);
    }
  }

  static void SetInt(ShaderNode *node, const char *socketName, const int value)
  {
    if (const SocketType *socket = node->type->find_input(ustring(socketName))) {
      node->set(*socket, value);
    }
  }

  /* Connect a value to an input, or set it as constant. */
  void Link(const Val &v, ShaderInput *in)
  {
    if (!in || v.kind == Kind::None) {
      return;
    }
    if (IsMatrix(v.kind)) {
      Warn("matrix linked to the Cycles input " + in->name().string() + ": ignored");
      return;
    }
    if (v.out) {
      _graph->connect(v.out, in);
      return;
    }
    Node *node = in->parent;
    const SocketType &socket = in->socket_type;
    switch (socket.type) {
      case SocketType::FLOAT:
        node->set(socket, v.c.x);
        break;
      case SocketType::INT:
        node->set(socket, int(v.c.x));
        break;
      case SocketType::BOOLEAN:
        node->set(socket, v.c.x != 0.0f);
        break;
      case SocketType::COLOR:
      case SocketType::VECTOR:
      case SocketType::POINT:
      case SocketType::NORMAL:
        if (socket.flags & SocketType::DEFAULT_LINK_MASK) {
          /* Cycles links an unlinked LINK_* input to its default (the normal, UVs, ...) instead
           * of the constant: connect a node that constant folding removes after that. */
          _graph->connect(VMath("add", v).out, in);
          break;
        }
        node->set(socket, make_float3(v.c.x, v.c.y, v.c.z));
        break;
      case SocketType::STRING:
        node->set(socket, ustring(v.str));
        break;
      default:
        break;
    }
  }

  /* Write a value to a shader AOV, as a color and as a value for the pass type. */
  void OutputAov(const std::string &name, const Val &v)
  {
    /* Without a value the AOV output would claim the name and write nothing. */
    ShaderNode *aov = v.kind != Kind::None ? HdCyclesMaterial::AddKarmaAOV(_graph, name) : nullptr;
    if (!aov) {
      return;
    }
    Link(Cast(v, Kind::Vec3), In(aov, "Color"));
    Link(Cast(v, Kind::Float), In(aov, "Value"));
  }

  /* Skip geometric defaults that Cycles already supplies. */
  void LinkGeom(const Val &v, ShaderInput *in)
  {
    if (!v.geomDefault) {
      Link(v, in);
    }
  }

  /* MaterialX Tworld follows UVs, while Cycles supplies a radial tangent. Keep the
   * latter if the UV tangent vanishes, as for VEX Principled. */
  Val AnisotropyTangent(const Val &t, const bool anisotropic)
  {
    if (!t.geomDefault) {
      return t;
    }
    if (!anisotropic) {
      return Val();
    }
    const Val valid = Math("greater_than", Dot(t, t), Const(0.0f));
    return Mix(Kind::Vec3, valid, Geometry("Tangent"), t);
  }

  Val Component(const Val &v, const int i)
  {
    if (v.kind == Kind::Float || v.kind == Kind::None) {
      return v;
    }
    if (IsMatrix(v.kind)) {
      return Row(v, i);
    }
    if (i < 0 || i > 3) {
      return Const(0.0f);
    }
    if (i == 3) {
      if (v.kind == Kind::Vec4 && v.alpha) {
        return Of(v.alpha, Kind::Float);
      }
      return Const(v.kind == Kind::Vec4 ? v.c.w : 1.0f);
    }
    if (!v.out) {
      return Const(Get(v.c, i));
    }
    ShaderNode *&separate = _separated[v.out];
    if (!separate) {
      separate = Create("separate_xyz");
      _graph->connect(v.out, In(separate, "Vector"));
    }
    return Of(Out(separate, i == 0 ? "X" : i == 1 ? "Y" : "Z"), Kind::Float);
  }

  Val Combine(const Val &x, const Val &y, const Val &z)
  {
    if (x.isConstant() && y.isConstant() && z.isConstant()) {
      return Const(x.c.x, y.c.x, z.c.x);
    }
    ShaderNode *node = Create("combine_xyz");
    Link(Cast(x, Kind::Float), In(node, "X"));
    Link(Cast(y, Kind::Float), In(node, "Y"));
    Link(Cast(z, Kind::Float), In(node, "Z"));
    Val v = Of(Out(node, "Vector"), Kind::Vec3);
    v.equalXY = x.out && x.out == y.out;
    return v;
  }

  static Val WithAlpha(Val rgb, const Val &alpha)
  {
    rgb.kind = Kind::Vec4;
    rgb.alpha = alpha.out;
    rgb.c.w = alpha.c.x;
    return rgb;
  }

  Val Cast(Val v, const Kind kind)
  {
    if (kind == Kind::None || v.kind == kind || v.kind == Kind::None || v.kind == Kind::Closure ||
        v.kind == Kind::String || IsMatrix(v.kind) || IsMatrix(kind))
    {
      return v;
    }
    switch (kind) {
      case Kind::Float:
        return Component(v, 0);
      case Kind::Vec3:
        if (v.kind == Kind::Float) {
          /* Cycles broadcasts a float output linked to a vector input. */
          v.c = make_float4(v.c.x, v.c.x, v.c.x, 1.0f);
          v.equalXY = true;
        }
        v.kind = Kind::Vec3;
        v.alpha = nullptr;
        return v;
      case Kind::Vec4:
        if (v.kind == Kind::Float) {
          v.alpha = v.out;
          v.c = make_float4(v.c.x, v.c.x, v.c.x, v.c.x);
        }
        else {
          v.c.w = 1.0f;
          v.alpha = nullptr;
        }
        v.kind = Kind::Vec4;
        return v;
      default:
        return v;
    }
  }

  Val Math(const char *op, const Val &a, const Val &b = Const(0.0f), const Val &c = Const(0.0f))
  {
    ShaderNode *node = Create("math");
    SetEnum(node, "math_type", op);
    Link(Cast(a, Kind::Float), In(node, "Value1"));
    Link(Cast(b, Kind::Float), In(node, "Value2"));
    Link(Cast(c, Kind::Float), In(node, "Value3"));
    return Of(Out(node, "Value"), Kind::Float);
  }

  Val VMath(const char *op,
            const Val &a,
            const Val &b = Const(0.0f),
            const Val &c = Const(0.0f),
            const bool floatResult = false)
  {
    ShaderNode *node = Create("vector_math");
    SetEnum(node, "math_type", op);
    Link(Cast(a, Kind::Vec3), In(node, "Vector1"));
    Link(Cast(b, Kind::Vec3), In(node, "Vector2"));
    Link(Cast(c, Kind::Vec3), In(node, "Vector3"));
    return floatResult ? Of(Out(node, "Value"), Kind::Float) : Of(Out(node, "Vector"), Kind::Vec3);
  }

  Val Scale(const Val &v, const Val &scale)
  {
    ShaderNode *node = Create("vector_math");
    SetEnum(node, "math_type", "scale");
    Link(Cast(v, Kind::Vec3), In(node, "Vector1"));
    Link(Cast(scale, Kind::Float), In(node, "Scale"));
    return Of(Out(node, "Vector"), Kind::Vec3);
  }

  /* Component wise operation, with the vector math operation for 3D values if there is one. */
  Val Op(const Kind kind,
         const char *mathOp,
         const char *vectorOp,
         const Val &a,
         const Val &b = Const(0.0f),
         const Val &c = Const(0.0f))
  {
    switch (kind) {
      case Kind::Float:
        return Math(mathOp, a, b, c);
      case Kind::Vec3: {
        if (vectorOp) {
          return VMath(vectorOp, a, b, c);
        }
        const Val a3 = Cast(a, Kind::Vec3), b3 = Cast(b, Kind::Vec3), c3 = Cast(c, Kind::Vec3);
        Val result[3];
        for (int i = 0; i < 3; i++) {
          result[i] = Math(mathOp, Component(a3, i), Component(b3, i), Component(c3, i));
        }
        return Combine(result[0], result[1], result[2]);
      }
      case Kind::Vec4: {
        const Val a4 = Cast(a, Kind::Vec4), b4 = Cast(b, Kind::Vec4), c4 = Cast(c, Kind::Vec4);
        const Val rgb = Op(Kind::Vec3, mathOp, vectorOp, a4, b4, c4);
        return WithAlpha(rgb, Math(mathOp, Component(a4, 3), Component(b4, 3), Component(c4, 3)));
      }
      default:
        return Val();
    }
  }

  Val Mul(const Kind kind, const Val &a, const Val &b)
  {
    return Op(kind, "multiply", "multiply", a, b);
  }

  /* Matrices, as vector and float math on their rows: Cycles folds the constant ones. */

  static int Size(const Kind kind)
  {
    return kind == Kind::Mat4 ? 4 : 3;
  }

  static Kind RowKind(const Kind kind)
  {
    return kind == Kind::Mat4 ? Kind::Vec4 : Kind::Vec3;
  }

  static Val Matrix(const Kind kind, std::vector<Val> rows)
  {
    Val m;
    m.kind = kind;
    m.rows = std::move(rows);
    return m;
  }

  /* Row i of a matrix, of the identity without rows (the zero value of an unsupported node). */
  static Val Row(const Val &m, const int i)
  {
    if (i >= 0 && i < int(m.rows.size())) {
      return m.rows[i];
    }
    const Val row = Const(i == 0, i == 1, i == 2);
    return m.kind == Kind::Mat4 ? WithAlpha(row, Const(i == 3)) : row;
  }

  /* Row vector times matrix, MaterialX's convention: the sum of c[i] times row i. */
  Val RowTimes(const std::vector<Val> &c, const Val &m)
  {
    Val rgb = Scale(Row(m, 0), c[0]);
    for (size_t i = 1; i < c.size(); i++) {
      rgb = VMath("multiply_add", c[i], Row(m, int(i)), rgb);
    }
    if (m.kind != Kind::Mat4) {
      return rgb;
    }
    Val alpha = Math("multiply", c[0], Component(Row(m, 0), 3));
    for (size_t i = 1; i < c.size(); i++) {
      alpha = Math("multiply_add", c[i], Component(Row(m, int(i)), 3), alpha);
    }
    return WithAlpha(rgb, alpha);
  }

  /* Matrix product a b. */
  Val MatMul(const Val &a, const Val &b)
  {
    std::vector<Val> rows;
    for (int i = 0; i < Size(a.kind); i++) {
      std::vector<Val> c;
      for (int j = 0; j < Size(a.kind); j++) {
        c.push_back(Component(Row(a, i), j));
      }
      rows.push_back(RowTimes(c, b));
    }
    return Matrix(a.kind, rows);
  }

  Val Transpose(const Val &m)
  {
    std::vector<Val> rows;
    for (int j = 0; j < Size(m.kind); j++) {
      const Val row = Combine(
          Component(Row(m, 0), j), Component(Row(m, 1), j), Component(Row(m, 2), j));
      rows.push_back(m.kind == Kind::Mat4 ? WithAlpha(row, Component(Row(m, 3), j)) : row);
    }
    return Matrix(m.kind, rows);
  }

  /* Inverse, or only the determinant: from the cross products of the rows for a matrix33, and
   * Lengyel's formula (Foundations of Game Engine Development 1, 1.7.5) on the rows for a
   * matrix44, which gives the columns of the inverse. A singular matrix inverts to zero, as
   * Cycles' divide is safe. */
  Val Invert(const Val &m, Val *determinant = nullptr)
  {
    const auto row = [&](const int i) { return Row(m, i); };
    const auto cross = [&](const Val &a, const Val &b) { return VMath("cross_product", a, b); };
    const auto dot = [&](const Val &a, const Val &b) {
      return VMath("dot_product", a, b, Const(0.0f), true);
    };
    const auto neg = [&](const Val &a) { return Math("multiply", a, Const(-1.0f)); };
    std::vector<Val> columns;
    Val det;
    if (m.kind != Kind::Mat4) {
      columns = {cross(row(1), row(2)), cross(row(2), row(0)), cross(row(0), row(1))};
      det = dot(row(0), columns[0]);
    }
    else {
      const Val a = row(0), b = row(1), c = row(2), d = row(3);
      const Val x = Component(a, 3), y = Component(b, 3), z = Component(c, 3), w = Component(d, 3);
      const Val s = cross(a, b), t = cross(c, d);
      const Val u = VMath("multiply_add", b, neg(x), Scale(a, y));
      const Val v = VMath("multiply_add", d, neg(z), Scale(c, w));
      det = Math("add", dot(s, v), dot(t, u));
      if (!determinant) {
        columns = {WithAlpha(VMath("multiply_add", t, y, cross(b, v)), neg(dot(b, t))),
                   WithAlpha(VMath("multiply_add", t, neg(x), cross(v, a)), dot(a, t)),
                   WithAlpha(VMath("multiply_add", s, w, cross(d, u)), neg(dot(d, s))),
                   WithAlpha(VMath("multiply_add", s, neg(z), cross(u, c)), dot(c, s))};
      }
    }
    if (determinant) {
      *determinant = det;
      return Val();
    }
    const Val invDet = Math("divide", Const(1.0f), det);
    for (Val &column : columns) {
      column = Op(RowKind(m.kind), "multiply", "multiply", column, invDet);
    }
    return Transpose(Matrix(m.kind, columns));
  }

  /* Mix from bg (factor 0) to fg (factor 1). */
  Val Mix(const Kind kind, const Val &fac, const Val &bg, const Val &fg)
  {
    switch (kind) {
      case Kind::Float: {
        ShaderNode *node = Create("mix_float");
        Link(Cast(fac, Kind::Float), In(node, "Factor"));
        Link(Cast(bg, Kind::Float), In(node, "A"));
        Link(Cast(fg, Kind::Float), In(node, "B"));
        return Of(Out(node, "Result"), Kind::Float);
      }
      case Kind::Vec3: {
        const bool uniform = fac.kind == Kind::Float;
        ShaderNode *node = Create(uniform ? "mix_vector" : "mix_vector_non_uniform");
        Link(uniform ? fac : Cast(fac, Kind::Vec3), In(node, "Factor"));
        Link(Cast(bg, Kind::Vec3), In(node, "A"));
        Link(Cast(fg, Kind::Vec3), In(node, "B"));
        return Of(Out(node, "Result"), Kind::Vec3);
      }
      case Kind::Vec4: {
        const Val bg4 = Cast(bg, Kind::Vec4), fg4 = Cast(fg, Kind::Vec4);
        const Val rgb = Mix(
            Kind::Vec3, fac.kind == Kind::Vec4 ? Cast(fac, Kind::Vec3) : fac, bg4, fg4);
        return WithAlpha(
            rgb, Mix(Kind::Float, Component(fac, 3), Component(bg4, 3), Component(fg4, 3)));
      }
      case Kind::Mat3:
      case Kind::Mat4: {
        std::vector<Val> rows;
        for (int i = 0; i < Size(kind); i++) {
          rows.push_back(Mix(RowKind(kind), fac, Row(bg, i), Row(fg, i)));
        }
        return Matrix(kind, rows);
      }
      case Kind::Closure: {
        ShaderNode *node = Create("mix_closure");
        Link(Cast(fac, Kind::Float), In(node, "Fac"));
        Link(bg, In(node, "Closure1"));
        Link(fg, In(node, "Closure2"));
        return Of(Out(node, "Closure"), Kind::Closure);
      }
      default:
        return Val();
    }
  }

  Val AddClosures(const Val &a, const Val &b)
  {
    if (!a.out) {
      return b;
    }
    if (!b.out) {
      return a;
    }
    ShaderNode *node = Create("add_closure");
    Link(a, In(node, "Closure1"));
    Link(b, In(node, "Closure2"));
    return Of(Out(node, "Closure"), Kind::Closure);
  }

  /* Closure scaled by a weight, as Cycles closures only have weights through their colors. */
  Val Weighted(const Val &closure, const Val &weight)
  {
    if (weight.isConstant() && weight.c.x == 1.0f) {
      return closure;
    }
    ShaderNode *node = Create("mix_closure");
    Link(Cast(weight, Kind::Float), In(node, "Fac"));
    Link(closure, In(node, "Closure2"));
    return Of(Out(node, "Closure"), Kind::Closure);
  }

  /* The same value: the same output, or equal constants. Default geometric properties are new
   * nodes for every input, but the same value. */
  static bool SameValue(const Val &a, const Val &b)
  {
    if (a.geomDefault || b.geomDefault) {
      return a.geomDefault && b.geomDefault;
    }
    return a.kind == b.kind && a.out == b.out && a.alpha == b.alpha &&
           (a.out || (a.c.x == b.c.x && a.c.y == b.c.y && a.c.z == b.c.z && a.c.w == b.c.w));
  }

  /* Closures of the same Fresnel interface (category, IOR and normal). */
  static bool SameInterface(const Val &a, const Val &b)
  {
    return a.fresnel.size() == 2 && b.fresnel.size() == 2 &&
           SameValue(a.fresnel[0], b.fresnel[0]) && SameValue(a.fresnel[1], b.fresnel[1]);
  }

  static Val Throughput(const Val &closure)
  {
    return closure.throughput ? Of(closure.throughput, Kind::Float) : Const(closure.throughputC);
  }

  static Val WithThroughput(Val closure, const Val &throughput)
  {
    closure.throughput = throughput.out;
    closure.throughputC = throughput.c.x;
    return closure;
  }

  /* 1 - weight * albedo. */
  Val Transmitted(const Val &weight, const Val &albedo)
  {
    return Math("subtract", Const(1.0f), Math("multiply", Cast(weight, Kind::Float), albedo));
  }

  /* c[0] + x c[1] + x^2 c[2] + ... */
  Val Poly(const Val &x, const std::vector<Val> &c)
  {
    Val result = c.back();
    for (auto it = c.rbegin() + 1; it != c.rend(); ++it) {
      result = Math("multiply_add", result, x, *it);
    }
    return result;
  }

  Val Poly(const Val &x, const std::initializer_list<float> c)
  {
    std::vector<Val> v;
    for (const float f : c) {
      v.push_back(Const(f));
    }
    return Poly(x, v);
  }

  /* MaterialX's NdotV, |N.I|: Layer Weight's Facing with blend 0.5 is 1 - |N.I|. */
  Val NdotV(const Val &normal)
  {
    ShaderNode *node = Create("layer_weight");
    LinkGeom(normal, In(node, "Normal"));
    const Val facing = Of(Out(node, "Facing"), Kind::Float);
    return Math("maximum", Math("subtract", Const(1.0f), facing), Const(1e-4f));
  }

  /* MaterialX's directional albedo of a GGX lobe of Fresnel f0 to f90 and MaterialX roughness
   * (alpha): mx_ggx_dir_albedo_analytic times mx_ggx_energy_compensation. With constant
   * roughness Cycles folds the polynomials in alpha. shortcut: the compensation uses f0 instead
   * of the Fresnel at NdotV, a few % at grazing angles. */
  Val GgxAlbedo(const Val &normal, const Val &roughness, const Val &f0, const Val &f90)
  {
    /* Coefficients of r.x, r.y, r.z, r.w for 1, x, y, xy, x^2, y^2, x^2 y, x y^2, x^2 y^2. */
    static const float k[4][9] = {
        {0.1003f, -0.6303f, 9.748f, -2.038f, 29.34f, -8.245f, -26.44f, 19.99f, -5.448f},
        {0.9345f, -2.323f, 2.229f, -3.748f, 1.424f, -0.7684f, 1.436f, 0.2913f, 0.6286f},
        {1.0f, -1.765f, 8.263f, 11.53f, 28.96f, -7.507f, -36.11f, 15.86f, 33.37f},
        {1.0f, 0.2281f, 15.94f, -55.83f, 13.08f, 41.26f, 54.9f, 300.2f, -285.1f}};
    const Val x = NdotV(normal);
    const Val alpha = Math("sqrt",
                           Math("multiply", Component(roughness, 0), Component(roughness, 1)));
    const Val y = Math("minimum", Math("maximum", alpha, Const(1e-6f)), Const(1.0f));
    Val r[4];
    for (int i = 0; i < 4; i++) {
      const float *c = k[i];
      r[i] = Poly(x,
                  {Poly(y, {c[0], c[2], c[5]}), Poly(y, {c[1], c[3], c[7]}),
                   Poly(y, {c[4], c[6], c[8]})});
    }
    const auto saturatedRatio = [&](const Val &a, const Val &b) {
      const Val v = Math("divide", a, b);
      SetBool(v.out->parent, "use_clamp", true);
      return v;
    };
    const Val a = saturatedRatio(r[0], r[2]), b = saturatedRatio(r[1], r[3]);
    const Val ess = Math("add", a, b);
    const Val comp = Math(
        "multiply_add", f0, Math("divide", Math("subtract", Const(1.0f), ess), ess), Const(1.0f));
    return Math("multiply", Math("multiply_add", f0, a, Math("multiply", f90, b)), comp);
  }

  /* MaterialX's directional albedo of the Zeltner sheen (mx_zeltner_sheen_dir_albedo), the
   * microfiber sheen Cycles renders. */
  Val SheenAlbedo(const Val &normal, const Val &roughness)
  {
    const Val x = NdotV(normal);
    const Val y = Math("minimum", Math("maximum", roughness, Const(0.01f)), Const(1.0f));
    const auto ratio = [&](const std::initializer_list<float> n,
                           const std::initializer_list<float> d) {
      return Math("divide", Poly(y, n), Poly(y, d));
    };
    const Val s = ratio({0.0f, 0.0206607f, 1.58491f}, {0.0379424f, 1.32227f, 1.0f});
    const Val m = ratio({0.0f, -0.193854f, -1.14885f, 1.7932f, 0.0f, -0.95943f},
                        {0.046391f, 1.0f});
    const Val o = ratio({0.0f, 0.000654023f, -0.0207818f, 0.119681f},
                        {1.26264f, -1.92021f, 1.0f});
    const Val t = Math("divide", Math("subtract", x, m), s);
    const Val gauss = Math("exponent", Math("multiply", Math("multiply", t, t), Const(-0.5f)));
    const Val e = Math(
        "add", Math("divide", gauss, Math("multiply", s, Const(sqrtf(M_2PI_F)))), o);
    return Math("minimum", Math("maximum", e, Const(0.0f)), Const(1.0f));
  }

  /* MaterialX's directional albedo of the Imageworks (Conty-Kulla) sheen, the "more robust"
   * version of mx_imageworks_sheen_directional_albedo, as Karma's mxpbr.h. */
  Val ImageworksSheenAlbedo(const Val &normal, const Val &roughness)
  {
    const Val c = NdotV(normal);
    const Val a = Math("minimum", Math("maximum", roughness, Const(1e-6f)), Const(1.0f));
    const Val rx = Poly(c,
                        {Poly(a, {13.67300f, 799.08825f, 1086.96473f}),
                         Poly(a, {-68.78018f, -905.00061f}),
                         Const(60.28956f)});
    const Val ry = Poly(c,
                        {Poly(a, {1.0f, 442.78211f, 3045.55075f}),
                         Poly(a, {61.57746f, 2597.49308f}),
                         Const(121.81241f)});
    const Val fit = Math("maximum", Math("divide", rx, ry), Const(0.0f));
    const Val grazing = Math(
        "multiply", Math("power", Math("subtract", Const(1.0f), c), Const(16.0f)), Const(4.0f));
    const Val t = Math("minimum", Math("divide", a, Const(0.02f)), Const(1.0f));
    return Math("minimum", Math("maximum", Mix(Kind::Float, t, grazing, fit), Const(0.0f)),
                Const(1.0f));
  }

  Val Average(const Val &v)
  {
    if (v.kind != Kind::Vec3 && v.kind != Kind::Vec4) {
      return v;
    }
    if (v.isConstant()) {
      return Const((v.c.x + v.c.y + v.c.z) / 3.0f);
    }
    return VMath("dot_product", v, Const(1.0f / 3.0f), Const(0.0f), true);
  }

  /* An EDF tinted by a color. Closure weights are scalar, so the colors of its emission nodes are
   * multiplied, in new nodes as the EDF may be shared. Other closures are weighted by the average
   * color. */
  Val TintEmission(const Val &edf, const Val &color)
  {
    ShaderNode *node = edf.out ? edf.out->parent : nullptr;
    if (!node) {
      return edf;
    }
    const auto value = [&](const char *name, const Kind kind) {
      ShaderInput *in = In(node, name);
      if (in->link) {
        return Of(in->link, kind);
      }
      if (kind == Kind::Float) {
        return Const(node->get_float(in->socket_type));
      }
      const float3 c = node->get_float3(in->socket_type);
      return Const(c.x, c.y, c.z);
    };
    const auto tinted = [&](const char *name) {
      return TintEmission(Of(In(node, name)->link, Kind::Closure), color);
    };
    const std::string type = node->type->name.string();
    if (type == "emission") {
      ShaderNode *emission = Create("emission");
      Link(Mul(Kind::Vec3, value("Color", Kind::Vec3), color), In(emission, "Color"));
      Link(value("Strength", Kind::Float), In(emission, "Strength"));
      return Of(Out(emission, "Emission"), Kind::Closure);
    }
    if (type == "add_closure") {
      return AddClosures(tinted("Closure1"), tinted("Closure2"));
    }
    if (type == "mix_closure") {
      return Mix(
          Kind::Closure, value("Fac", Kind::Float), tinted("Closure1"), tinted("Closure2"));
    }
    return Weighted(edf, Average(color));
  }

  static bool IsIsotropic(const Val &alpha)
  {
    return alpha.kind == Kind::Float || (alpha.isConstant() && alpha.c.x == alpha.c.y);
  }

  /* MaterialX microfacet roughness is alpha (squared roughness), Cycles uses roughness. An
   * anisotropic alpha (x along the tangent, y) has the roughness of the same area,
   * (ax ay)^(1/4), stretched by AnisotropyFromAlpha where the BSDF has anisotropy. */
  Val RoughnessFromAlpha(const Val &alpha)
  {
    if (IsIsotropic(alpha)) {
      return Math("sqrt", Component(alpha, 0));
    }
    return Math(
        "power", Math("multiply", Component(alpha, 0), Component(alpha, 1)), Const(0.25f));
  }

  /* Link the anisotropy of an alpha to a Principled, Metallic or Glass BSDF of roughness
   * RoughnessFromAlpha, rotated by 90 degrees when ay > ax. The Principled and Metallic BSDFs
   * stretch by ay / ax = 1 - 0.9 anisotropy, the Glass BSDF by (1 + anisotropy)^2 at
   * anisotropy < 0 (svm/closure.h). shortcut: the Principled and Metallic BSDFs stop at
   * ay / ax = 0.1, MaterialX's roughness_anisotropy at 0.02 (anisotropy 0.9 and over render
   * as 0.9). The rotation (in turns) turns the tangent further. */
  void LinkAnisotropy(const Val &alpha, ShaderNode *bsdf, const Val &rotation = Const(0.0f))
  {
    if (IsIsotropic(alpha)) {
      return;
    }
    const bool principled = bsdf->type->name == "principled_bsdf";
    const bool glass = bsdf->type->name == "glass_bsdf";
    const Val x = Component(alpha, 0), y = Component(alpha, 1);
    const Val ratio = Math("divide", Math("minimum", x, y), Math("maximum", x, y));
    Link(glass ? Math("subtract", Math("sqrt", ratio), Const(1.0f)) :
                 Math("divide", Math("subtract", Const(1.0f), ratio), Const(0.9f)),
         In(bsdf, principled ? "Anisotropic" : "Anisotropy"));
    Link(Math("multiply_add", Math("greater_than", y, x), Const(0.25f), rotation),
         In(bsdf, principled ? "Anisotropic Rotation" : "Rotation"));
  }

  Val TexCoord()
  {
    ShaderNode *node = Create("texture_coordinate");
    return Of(Out(node, "UV"), Kind::Vec3);
  }

  Val Geometry(const char *output)
  {
    ShaderNode *node = Create("geometry");
    return Of(Out(node, output), Kind::Vec3);
  }

  Val Transform(const Val &v, const char *type, const char *from, const char *to)
  {
    ShaderNode *node = Create("vector_transform");
    SetEnum(node, "transform_type", type);
    SetEnum(node, "convert_from", from);
    SetEnum(node, "convert_to", to);
    Link(Cast(v, Kind::Vec3), In(node, "Vector"));
    return Of(Out(node, "Vector"), Kind::Vec3);
  }

  Val GeomProp(const mx::GeomPropDefPtr &geomProp, const Kind kind)
  {
    if (!geomProp) {
      return Val();
    }
    Val v = GeomProp(geomProp->getGeomProp(), geomProp->getSpace(), kind);
    v.geomDefault = true;
    return v;
  }

  Val GeomProp(const std::string &prop, const std::string &space, const Kind kind)
  {
    const bool object = IsSpace(space, "object");
    Val v;
    if (prop == "texcoord") {
      v = TexCoord();
    }
    else if (prop == "position") {
      v = object ? Of(Out(Create("texture_coordinate"), "Object"), Kind::Vec3) :
                   Geometry("Position");
    }
    else if (prop == "normal") {
      v = Geometry("Normal");
      if (object) {
        v = Transform(v, "normal", "world", "object");
      }
    }
    else if (prop == "viewdirection") {
      /* From the camera to the shading point (nprlib's Vworld, the viewdirection node). */
      v = Scale(Geometry("Incoming"), Const(-1.0f));
      if (object) {
        v = VMath("normalize", Transform(v, "vector", "world", "object"));
      }
    }
    else if (prop == "tangent" || prop == "bitangent") {
      /* MaterialX's tangent frame is the UV map's (as Karma), not the Geometry node's radial
       * tangent. */
      v = UvTangent();
      if (prop == "bitangent") {
        v = UvBitangent(Geometry("Normal"), v);
      }
      if (object) {
        v = Transform(v, "vector", "world", "object");
      }
    }
    else {
      ShaderNode *node = Create("attribute");
      SetString(node, "attribute", prop);
      v = Of(Out(node, "Vector"), Kind::Vec3);
    }
    return Cast(v, kind);
  }

  /* MaterialX graph helpers. */

  Val ValueOf(const mx::ValueElementPtr &element, const std::string &type)
  {
    Val v;
    v.kind = KindOf(type);
    if (v.kind == Kind::String) {
      v.str = type == "filename" ? element->getResolvedValueString() : element->getValueString();
      v.colorspace = element->getActiveColorSpace();
      return v;
    }
    const mx::ValuePtr value = ParseValue(element->getValueString(), type);
    if (!value) {
      if (IsMatrix(v.kind) && !element->getValueString().empty()) {
        Warn("invalid " + type + " value \"" + element->getValueString() + "\" of " +
             element->getNamePath() + ": identity");
      }
      return v;
    }
    if (value->isA<float>()) {
      const float f = value->asA<float>();
      v.c = make_float4(f, f, f, f);
    }
    else if (value->isA<int>()) {
      const float f = float(value->asA<int>());
      v.c = make_float4(f, f, f, f);
    }
    else if (value->isA<bool>()) {
      const float f = value->asA<bool>() ? 1.0f : 0.0f;
      v.c = make_float4(f, f, f, f);
    }
    else if (value->isA<mx::Color3>()) {
      const mx::Color3 c = value->asA<mx::Color3>();
      v.c = make_float4(c[0], c[1], c[2], 1.0f);
    }
    else if (value->isA<mx::Color4>()) {
      const mx::Color4 c = value->asA<mx::Color4>();
      v.c = make_float4(c[0], c[1], c[2], c[3]);
    }
    else if (value->isA<mx::Vector2>()) {
      const mx::Vector2 c = value->asA<mx::Vector2>();
      v.c = make_float4(c[0], c[1], 0.0f, 1.0f);
    }
    else if (value->isA<mx::Vector3>()) {
      const mx::Vector3 c = value->asA<mx::Vector3>();
      v.c = make_float4(c[0], c[1], c[2], 1.0f);
    }
    else if (value->isA<mx::Vector4>()) {
      const mx::Vector4 c = value->asA<mx::Vector4>();
      v.c = make_float4(c[0], c[1], c[2], c[3]);
    }
    else if (value->isA<mx::Matrix33>()) {
      const mx::Matrix33 m = value->asA<mx::Matrix33>();
      for (size_t i = 0; i < 3; i++) {
        v.rows.push_back(Const(m[i][0], m[i][1], m[i][2]));
      }
    }
    else if (value->isA<mx::Matrix44>()) {
      const mx::Matrix44 m = value->asA<mx::Matrix44>();
      for (size_t i = 0; i < 4; i++) {
        v.rows.push_back(WithAlpha(Const(m[i][0], m[i][1], m[i][2]), Const(m[i][3])));
      }
    }
    return v;
  }

  /* Value of a node input: its connection or value, or the default of the node definition. */
  Val Input(const mx::NodePtr &node, const std::string &name, const Scope *scope)
  {
    const mx::NodeDefPtr nodeDef = NodeDef(node);
    const mx::InputPtr input = node->getInput(name);
    const mx::InputPtr def = nodeDef ? nodeDef->getActiveInput(name) : nullptr;
    /* The type of the definition, inputs may be authored as another type (strings). */
    const std::string type = def ? def->getType() : input ? input->getType() : std::string();
    if (input) {
      const Val v = Resolve(input, scope, type);
      if (v.kind != Kind::None) {
        return Cast(ConvertUnit(v, input, def), KindOf(type));
      }
    }
    if (!def) {
      return Val();
    }
    if (def->hasDefaultGeomPropString()) {
      return GeomProp(def->getDefaultGeomProp(), KindOf(type));
    }
    return ValueOf(def, type);
  }

  /* An input authored in another unit than its definition's (thin film thickness in nanometers):
   * MaterialX's linear unit conversion. */
  Val ConvertUnit(const Val &v, const mx::InputPtr &input, const mx::InputPtr &def)
  {
    if (!def || !input->hasUnit() || input->getUnit() == def->getUnit()) {
      return v;
    }
    if (!def->hasUnit()) {
      Warn("unit " + input->getUnit() + " of " + input->getNamePath() +
           " without a unit in its definition: ignored");
      return v;
    }
    const std::string &typeName = def->hasUnitType() ? def->getUnitType() : input->getUnitType();
    mx::UnitTypeDefPtr unitType = _doc->getUnitTypeDef(typeName);
    if (!unitType && HdMtlxStdLibraries()) {
      unitType = HdMtlxStdLibraries()->getUnitTypeDef(typeName);
    }
    const mx::LinearUnitConverterPtr converter = unitType ?
                                                     mx::LinearUnitConverter::create(unitType) :
                                                     nullptr;
    const auto &scales = converter ? converter->getUnitScale() :
                                     std::unordered_map<std::string, float>();
    if (!scales.count(input->getUnit()) || !scales.count(def->getUnit())) {
      Warn("unknown unit " + input->getUnit() + " of " + input->getNamePath() + ": ignored");
      return v;
    }
    const float ratio = converter->conversionRatio(input->getUnit(), def->getUnit());
    return v.kind == Kind::Float || v.kind == Kind::Vec3 || v.kind == Kind::Vec4 ?
               Mul(v.kind, v, Const(ratio)) :
               v;
  }

  /* Value an input or output refers to: an interface input, an output of a node or node graph,
   * or its own value. */
  Val Resolve(const mx::PortElementPtr &port, const Scope *scope, const std::string &type)
  {
    const mx::InputPtr input = port->asA<mx::Input>();
    if (input && input->hasInterfaceName() && scope) {
      return Input(scope->instance, input->getInterfaceName(), scope->parent);
    }
    if (port->hasNodeGraphString()) {
      /* The document of the port: library graphs are in the data library. */
      const mx::NodeGraphPtr nodeGraph = port->getDocument()->getNodeGraph(
          port->getNodeGraphString());
      if (!nodeGraph) {
        Warn("missing node graph " + port->getNodeGraphString());
        return Val();
      }
      mx::OutputPtr output = port->hasOutputString() ?
                                 nodeGraph->getOutput(port->getOutputString()) :
                                 nullptr;
      if (!output && !nodeGraph->getOutputs().empty()) {
        output = nodeGraph->getOutputs().front();
      }
      return output ? Resolve(output, scope, type) : Val();
    }
    if (port->hasNodeName()) {
      const mx::ElementPtr parent = input ? port->getParent()->getParent() : port->getParent();
      const mx::GraphElementPtr graph = parent ? parent->asA<mx::GraphElement>() : nullptr;
      const mx::NodePtr upstream = graph ? graph->getNode(port->getNodeName()) : nullptr;
      if (!upstream) {
        Warn("missing node " + port->getNodeName());
        return Val();
      }
      return Eval(upstream, port->hasOutputString() ? port->getOutputString() : "out", scope);
    }
    if (input && (input->hasValueString() || KindOf(type) == Kind::String)) {
      return ValueOf(input, type);
    }
    return Val();
  }

  Val Eval(const mx::NodePtr &node, const std::string &output, const Scope *scope)
  {
    const auto key = std::make_tuple(scope, node.get(), output, _thin);
    const auto it = _evaluated.find(key);
    if (it != _evaluated.end()) {
      return it->second;
    }
    /* Every level recurses through the translation of a node: stop at a cycle, and at a depth
     * that would overflow the stack. A level takes ~8.2 KB of stack, so a 1 MB stack holds ~120
     * levels: 100 keeps a margin for the caller's frames. */
    const bool cyclic = _evaluating.count(key) != 0;
    if (cyclic || _evaluating.size() >= 100) {
      Warn(std::string(cyclic ? "cyclic node graph" : "node graph deeper than 100 nodes") +
           " at node " + node->getName() + ": not translated");
      return Val();
    }
    _evaluating.insert(key);
    const Val v = EvalNode(node, output, scope);
    _evaluating.erase(key);
    _evaluated[key] = v;
    return v;
  }

  Val EvalNode(const mx::NodePtr &node, const std::string &output, const Scope *scope)
  {
    const std::string &category = node->getCategory();
    const mx::NodeDefPtr nodeDef = NodeDef(node);
    if (!nodeDef) {
      Warn("no MaterialX node definition for node " + node->getName() + " (" + category + ")");
      return Val();
    }
    mx::OutputPtr defOutput = nodeDef->getOutput(output);
    if (!defOutput && !nodeDef->getOutputs().empty()) {
      defOutput = nodeDef->getOutputs().front();
    }
    const std::string outType = defOutput ? defOutput->getType() : node->getType();
    const Kind kind = KindOf(outType);

    /* Every read of an input goes through here: authored inputs never read warn (_authored). */
    const auto input = [&](const char *name) {
      _read.emplace(node.get(), name);
      return Input(node, name, scope);
    };
    NoteAuthored(node, nodeDef, scope);

    /* Surface shaders map to the Principled BSDF, even when MaterialX defines them as node
     * graphs of its own BSDFs: Cycles has no layering of BSDFs. OpenPBR has a node of its own,
     * the approximation by the Principled BSDF stays available for comparison. */
    if (category == "standard_surface") {
      return StandardSurface(input);
    }
    if (category == "open_pbr_surface") {
      static const bool principled = TfGetenvBool("HD_CYCLES_MTLX_OPENPBR_PRINCIPLED", false);
      return principled ? OpenPbrSurface(input) : OpenPbrBsdf(input);
    }
    if (category == "UsdPreviewSurface") {
      return UsdPreviewSurface(input);
    }
    if (category == "gltf_pbr") {
      return GltfPbr(input);
    }
    if (category == "disney_principled" || category == "disney_brdf_2012" ||
        category == "disney_bsdf_2015")
    {
      return Disney(category, input);
    }

    /* Nodes defined as node graphs are expanded. An implementation's node graph is in the
     * implementation's document, the data library, not in the node definition's. */
    mx::InterfaceElementPtr implementation = nodeDef->getImplementation();
    const mx::ImplementationPtr impl = implementation ? implementation->asA<mx::Implementation>() :
                                                        nullptr;
    if (impl && impl->hasNodeGraph()) {
      implementation = impl->getDocument()->getNodeGraph(impl->getNodeGraph());
    }
    if (implementation && implementation->isA<mx::NodeGraph>()) {
      _unchecked.insert(node.get());
      const mx::NodeGraphPtr nodeGraph = implementation->asA<mx::NodeGraph>();
      mx::OutputPtr graphOutput = defOutput ? nodeGraph->getOutput(defOutput->getName()) : nullptr;
      if (!graphOutput && !nodeGraph->getOutputs().empty()) {
        graphOutput = nodeGraph->getOutputs().front();
      }
      if (!graphOutput) {
        Warn("node graph of " + nodeDef->getName() + " has no output " + output);
        return Val();
      }
      _scopes.push_back({node, scope});
      return Cast(Resolve(graphOutput, &_scopes.back(), outType), kind);
    }

    /* MaterialX 1.38's thin film: a thin_film_bsdf layered over a microfacet BSDF is the base
     * with the film of the top. Not cached, as other uses of the base have no film. shortcut:
     * the layer's inputs are followed by node name only, not through node graph interfaces;
     * enough for Houdini's flat networks. */
    if (category == "layer") {
      const auto named = [&](const char *name) {
        _read.emplace(node.get(), name);
        const mx::InputPtr in = node->getInput(name);
        return in && in->hasNodeName() ? node->getConnectedNode(name) : nullptr;
      };
      const mx::NodePtr top = named("top");
      if (std::optional<Val> exact = LayerExact(top, named("base"), scope, input)) {
        return std::move(*exact);
      }
      const bool film = top && top->getCategory() == "thin_film_bsdf";
      const mx::NodePtr base = film ? named("base") : nullptr;
      if (film && !base) {
        Warn("thin_film_bsdf over a base not connected by node name is not supported: ignored");
        return input("base");
      }
      if (base) {
        const std::string &baseCategory = base->getCategory();
        if (baseCategory == "dielectric_bsdf" || baseCategory == "conductor_bsdf" ||
            baseCategory == "generalized_schlick_bsdf")
        {
          const auto baseInput = [&](const char *name) {
            const std::string n = name;
            return n == "thinfilm_thickness" ? Input(top, "thickness", scope) :
                   n == "thinfilm_ior"       ? Input(top, "ior", scope) :
                                               Input(base, n, scope);
          };
          bool supported = true;
          return Closure(baseCategory, outType, baseInput, supported);
        }
        Warn("thin_film_bsdf over " + baseCategory + " is not supported: ignored");
        return input("base");
      }
    }

    bool supported = true;
    Val v = Atomic(category, node, output, kind, outType, input, supported);
    if (!supported) {
      _unchecked.insert(node.get());
      Warn("unsupported MaterialX node " + category + " (" + nodeDef->getName() + ")");
      Val zero;
      zero.kind = kind;
      return zero;
    }
    return Cast(v, kind);
  }

  /* Atomic nodes, in sections that are never inlined: graphs recurse through here, as inputs
   * evaluate their nodes, and MSVC gives a function a stack slot for every temporary of its
   * body. As one function this took over 100 KB of stack per node. */
  template<typename InputFn>
  Val Atomic(const std::string &category,
             const mx::NodePtr &node,
             const std::string &output,
             const Kind kind,
             const std::string &outType,
             const InputFn &input,
             bool &supported)
  {
    for (const auto section : {&Translator::AtomicClosure<InputFn>,
                               &Translator::AtomicMatrix<InputFn>,
                               &Translator::AtomicMath<InputFn>,
                               &Translator::AtomicTexture<InputFn>,
                               &Translator::AtomicCompositing<InputFn>,
                               &Translator::AtomicPhysics<InputFn>,
                               &Translator::AtomicKarma<InputFn>,
                               &Translator::AtomicHextile<InputFn>,
                               &Translator::AtomicRoomMap<InputFn>})
    {
      if (std::optional<Val> v = (this->*section)(
              category, node, output, kind, outType, input, supported))
      {
        return std::move(*v);
      }
    }
    supported = false;
    return Val();
  }

  template<typename InputFn>
  ccl_never_inline std::optional<Val> AtomicClosure(const std::string &category,
                                                    const mx::NodePtr &node,
                                                    const std::string &output,
                                                    const Kind kind,
                                                    const std::string &outType,
                                                    const InputFn &input,
                                                    bool &supported)
  {
    /* Closures. */
    if (kind == Kind::Closure) {
      /* A dot (no-op) node of a closure type passes its input through. */
      if (category == "dot") {
        return input("in");
      }
      const mx::NodeDefPtr nodeDef = category == "layer" ? NodeDef(node) : nullptr;
      const mx::InputPtr base = nodeDef ? nodeDef->getActiveInput("base") : nullptr;
      if (base && base->getType() == "VDF") {
        /* A BSDF over a volume (a dielectric's interior): the volume is not weighted, the result
         * layers as the top. */
        Val top = input("top");
        top.out = AddClosures(top, input("base")).out;
        top.kind = Kind::Closure;
        return top;
      }
      return Closure(category, outType, input, supported);
    }

    return std::nullopt;
  }

  template<typename InputFn>
  ccl_never_inline std::optional<Val> AtomicMatrix(const std::string &category,
                                                   const mx::NodePtr &node,
                                                   const std::string &output,
                                                   const Kind kind,
                                                   const std::string &outType,
                                                   const InputFn &input,
                                                   bool &supported)
  {
    /* Matrices. */
    if (IsMatrix(kind) && (category == "add" || category == "subtract")) {
      /* The second matrix, or a float added to every element. */
      const Val in1 = input("in1"), in2 = input("in2");
      std::vector<Val> rows;
      for (int i = 0; i < Size(kind); i++) {
        rows.push_back(Op(RowKind(kind),
                          category.c_str(),
                          category.c_str(),
                          Row(in1, i),
                          IsMatrix(in2.kind) ? Row(in2, i) : in2));
      }
      return Matrix(kind, rows);
    }
    if (IsMatrix(kind) && category == "multiply") {
      return MatMul(input("in1"), input("in2"));
    }
    if (IsMatrix(kind) && category == "divide") {
      return MatMul(input("in1"), Invert(input("in2")));
    }
    if (category == "transformmatrix") {
      /* vector2 by matrix33 and vector3 by matrix44 with an implied 1, without a divide by w. */
      const Val in = input("in"), mat = input("mat");
      const bool vector2 = outType == "vector2";
      std::vector<Val> c = {Component(in, 0), Component(in, 1)};
      c.push_back(vector2 ? Const(1.0f) : Component(in, 2));
      if (mat.kind == Kind::Mat4) {
        c.push_back(Component(in, 3)); /* 1 for a vector3. */
      }
      const Val v = RowTimes(c, mat);
      return vector2 ? VMath("multiply", v, Const(1.0f, 1.0f, 0.0f)) : v;
    }
    if (category == "creatematrix") {
      static const char *names[] = {"in1", "in2", "in3", "in4"};
      std::vector<Val> rows;
      for (int i = 0; i < Size(kind); i++) {
        const Val row = input(names[i]);
        /* vector3_matrix44: the rows of an affine transform. */
        rows.push_back(kind == Kind::Mat4 && row.kind != Kind::Vec4 ?
                           WithAlpha(row, Const(i == 3 ? 1.0f : 0.0f)) :
                           row);
      }
      return Matrix(kind, rows);
    }
    if (category == "transpose") {
      return Transpose(input("in"));
    }
    if (category == "invertmatrix") {
      return Invert(input("in"));
    }
    if (category == "determinant") {
      Val det;
      Invert(input("in"), &det);
      return det;
    }

    return std::nullopt;
  }

  /* A vector2 is a Vec3 whose z is 0, but float operands and results broadcast into z
   * (subtract_vector2FA, cos, clamp, convert from vector3, ...), and dotproduct, magnitude or
   * convert would read it: clear it. Values with a meaning of their own are kept. */
  template<typename InputFn>
  ccl_never_inline std::optional<Val> AtomicMath(const std::string &category,
                                                 const mx::NodePtr &node,
                                                 const std::string &output,
                                                 const Kind kind,
                                                 const std::string &outType,
                                                 const InputFn &input,
                                                 bool &supported)
  {
    std::optional<Val> v = AtomicMathXYZ(
        category, node, output, kind, outType, input, supported);
    if (v && outType == "vector2" && v->kind == Kind::Vec3 && !v->hairRoughness &&
        !v->geomDefault)
    {
      if (v->isConstant()) {
        v->c.z = 0.0f;
      }
      else {
        const bool equalXY = v->equalXY;
        *v = VMath("multiply", *v, Const(1.0f, 1.0f, 0.0f));
        v->equalXY = equalXY;
      }
    }
    return v;
  }

  template<typename InputFn>
  ccl_never_inline std::optional<Val> AtomicMathXYZ(const std::string &category,
                                                    const mx::NodePtr &node,
                                                    const std::string &output,
                                                    const Kind kind,
                                                    const std::string &outType,
                                                    const InputFn &input,
                                                    bool &supported)
  {
    /* Math. */
    static const std::map<std::string, std::pair<const char *, const char *>> unary = {
        {"absval", {"absolute", "absolute"}},
        {"floor", {"floor", "floor"}},
        {"ceil", {"ceil", "ceil"}},
        {"round", {"round", "round"}},
        {"sign", {"sign", "sign"}},
        {"sin", {"sine", "sine"}},
        {"cos", {"cosine", "cosine"}},
        {"tan", {"tangent", "tangent"}},
        {"asin", {"arcsine", nullptr}},
        {"acos", {"arccosine", nullptr}},
        {"sqrt", {"sqrt", nullptr}},
        {"fract", {"fraction", "fraction"}},
        {"exp", {"exponent", nullptr}},
    };
    static const std::map<std::string, std::pair<const char *, const char *>> binary = {
        {"add", {"add", "add"}},
        {"subtract", {"subtract", "subtract"}},
        {"multiply", {"multiply", "multiply"}},
        {"divide", {"divide", "divide"}},
        {"modulo", {"floored_modulo", nullptr}},
        {"power", {"power", "power"}},
        {"min", {"minimum", "minimum"}},
        {"max", {"maximum", "maximum"}},
    };
    if (const auto it = unary.find(category); it != unary.end()) {
      return Op(kind, it->second.first, it->second.second, input("in"));
    }
    if (const auto it = binary.find(category); it != binary.end()) {
      return Op(kind, it->second.first, it->second.second, input("in1"), input("in2"));
    }
    if (category == "ln") {
      return Op(kind, "logarithm", nullptr, input("in"), Const(2.718281828f));
    }
    if (category == "atan2" || category == "atan2_1_38") {
      /* MaterialX 1.38 named iny and inx in1 and in2: a legacy node definition, or old inputs
       * that the document upgrade did not rename. An old input that is not authored on a 1.39
       * node definition takes the 1.39 input, as the MaterialX upgrade does. */
      const bool v139 = NodeDef(node)->getActiveInput("iny") != nullptr;
      const auto arg = [&](const char *oldName, const char *newName) {
        return input(v139 && !node->getInput(oldName) ? newName : oldName);
      };
      return Op(kind, "arctan2", nullptr, arg("in1", "iny"), arg("in2", "inx"));
    }
    if (category == "clamp") {
      return Op(kind,
                "maximum",
                "maximum",
                Op(kind, "minimum", "minimum", input("in"), input("high")),
                input("low"));
    }
    if (category == "invert") {
      return Op(kind, "subtract", "subtract", input("amount"), input("in"));
    }
    if (category == "mix") {
      return Mix(kind, input("mix"), input("bg"), input("fg"));
    }
    if (category == "remap" || category == "smoothstep") {
      const bool smooth = category == "smoothstep";
      const Val in = input("in");
      const Val low = input(smooth ? "low" : "inlow");
      const Val high = input(smooth ? "high" : "inhigh");
      const Val outLow = smooth ? Const(0.0f) : input("outlow");
      const Val outHigh = smooth ? Const(1.0f) : input("outhigh");
      if (kind == Kind::Float) {
        return MapRange(in, low, high, outLow, outHigh, smooth);
      }
      const Val rgb = VectorMapRange(in, low, high, outLow, outHigh, smooth);
      if (kind == Kind::Vec4) {
        return WithAlpha(rgb,
                         MapRange(Component(in, 3),
                                  Component(low, 3),
                                  Component(high, 3),
                                  Component(outLow, 3),
                                  Component(outHigh, 3),
                                  smooth));
      }
      return rgb;
    }
    if (category == "dotproduct") {
      return VMath("dot_product", input("in1"), input("in2"), Const(0.0f), true);
    }
    if (category == "crossproduct") {
      return VMath("cross_product", input("in1"), input("in2"));
    }
    if (category == "normalize" || category == "magnitude") {
      const Val in = input("in");
      if (in.kind == Kind::Vec4) { /* Cycles' vector math has 3 components: add w. */
        const Val w = Component(in, 3), xyz = Cast(in, Kind::Vec3);
        const Val length = Math("sqrt", Math("multiply_add", w, w, Dot(xyz, xyz)));
        if (category == "magnitude") {
          return length;
        }
        /* Safe divide: a zero vector stays zero, as Cycles' normalize. */
        return WithAlpha(Scale(xyz, Math("divide", Const(1.0f), length)),
                         Math("divide", w, length));
      }
      return category == "magnitude" ? VMath("length", in, Const(0.0f), Const(0.0f), true) :
                                       VMath("normalize", in);
    }
    if (category == "dot") {
      /* Notes of Karma: ray data, read by Houdini's kma_camerafalloff node graph, and AOVs. */
      const std::string note = input("note").str;
      if (note == "ray:direction") {
        return Scale(Geometry("Incoming"), Const(-1.0f));
      }
      if (note == "ray:hitN") {
        return Geometry("Normal");
      }
      /* Karma Ray Import 1.0 (pyro anisotropy roughness and shadow density). */
      if (note == "ray:level" || note == "ray:isshadowray") {
        return Of(Out(Create("light_path"), note == "ray:level" ? "Ray Depth" : "Is Shadow Ray"),
                  Kind::Float);
      }
      /* Karma's legacy AOV node (kma_aov 1.0) passes its input through. */
      if (TfStringStartsWith(note, "aov:")) {
        OutputAov(note.substr(4), input("in"));
      }
      return input("in");
    }
    if (category == "constant") {
      return input("value");
    }
    if (category == "convert") {
      return Cast(input("in"), kind);
    }
    if (category == "extract") {
      /* An index outside the channels of the input's type is 0. */
      const mx::NodeDefPtr nodeDef = NodeDef(node);
      const mx::InputPtr in = nodeDef ? nodeDef->getActiveInput("in") : nullptr;
      const std::string type = in ? in->getType() : std::string();
      const int channels = type.empty() ? 4 : std::isdigit(type.back()) ? type.back() - '0' : 1;
      const int index = int(input("index").c.x);
      return index < 0 || index >= channels ? Const(0.0f) : Component(input("in"), index);
    }
    if (category == "swizzle") {
      /* Removed in MaterialX 1.39, still defined by Houdini for old USD files: each character of
       * channels picks a channel of the input (rgba or xyzw), or is the constant 0 or 1. */
      const Val in = input("in");
      const std::string channels = input("channels").str;
      Val c[4];
      for (int i = 0; i < 4; i++) {
        const char ch = i < int(channels.size()) ? channels[i] : '0';
        const size_t index = std::string("rgbaxyzw").find(ch);
        c[i] = ch == '1'                  ? Const(1.0f) :
               index == std::string::npos ? Const(0.0f) :
                                            Component(in, int(index % 4));
      }
      if (kind == Kind::Float) {
        return c[0];
      }
      const Val rgb = Combine(c[0], c[1], c[2]);
      return kind == Kind::Vec4 ? WithAlpha(rgb, c[3]) : rgb;
    }
    if (category == "combine2" || category == "combine3" || category == "combine4") {
      const Val in1 = input("in1"), in2 = input("in2");
      if (category == "combine2") {
        if (kind == Kind::Vec4 && in1.kind == Kind::Vec3 && in2.kind == Kind::Vec3) {
          /* Vector4 from two vector2. */
          return WithAlpha(Combine(Component(in1, 0), Component(in1, 1), Component(in2, 0)),
                           Component(in2, 1));
        }
        if (kind == Kind::Vec4) {
          return WithAlpha(Cast(in1, Kind::Vec3), in2);
        }
        return Combine(in1, in2, Const(0.0f));
      }
      const Val rgb = Combine(in1, in2, input("in3"));
      return category == "combine4" ? WithAlpha(rgb, input("in4")) : rgb;
    }
    if (category == "luminance") {
      const Val in = input("in");
      const Val luminance = VMath("dot_product", in, input("lumacoeffs"), Const(0.0f), true);
      return kind == Kind::Vec4 ? WithAlpha(Cast(luminance, Kind::Vec3), Component(in, 3)) :
                                  luminance;
    }
    if (category == "rgbtohsv" || category == "hsvtorgb") {
      const Val in = input("in");
      Val rgb;
      if (category == "rgbtohsv") {
        ShaderNode *separate = Create("separate_color");
        SetEnum(separate, "color_type", "hsv");
        Link(Cast(in, Kind::Vec3), In(separate, "Color"));
        rgb = Combine(Of(Out(separate, "Red"), Kind::Float),
                      Of(Out(separate, "Green"), Kind::Float),
                      Of(Out(separate, "Blue"), Kind::Float));
      }
      else {
        ShaderNode *combine = Create("combine_color");
        SetEnum(combine, "color_type", "hsv");
        /* MaterialX wraps the hue, Cycles expects it in 0..1. */
        Link(Math("fraction", Component(in, 0)), In(combine, "Red"));
        Link(Component(in, 1), In(combine, "Green"));
        Link(Component(in, 2), In(combine, "Blue"));
        rgb = Of(Out(combine, "Color"), Kind::Vec3);
      }
      return kind == Kind::Vec4 ? WithAlpha(rgb, Component(in, 3)) : rgb;
    }
    if (category == "ifgreater" || category == "ifgreatereq" || category == "ifequal") {
      const Val value1 = input("value1"), value2 = input("value2");
      Val fac;
      if (category == "ifgreater") {
        fac = Math("greater_than", value1, value2);
      }
      else if (category == "ifgreatereq") {
        fac = Math("subtract", Const(1.0f), Math("less_than", value1, value2));
      }
      else {
        fac = Math("compare", value1, value2, Const(0.0f));
      }
      if (!NodeDef(node)->getActiveInput("in1")) {
        return fac; /* Boolean result. */
      }
      return Mix(kind, fac, input("in2"), input("in1"));
    }
    if (category == "and") {
      return Math("multiply", input("in1"), input("in2"));
    }
    if (category == "or") {
      return Math("maximum", input("in1"), input("in2"));
    }
    if (category == "not") {
      return Math("subtract", Const(1.0f), input("in"));
    }

    return std::nullopt;
  }

  template<typename InputFn>
  ccl_never_inline std::optional<Val> AtomicTexture(const std::string &category,
                                                    const mx::NodePtr &node,
                                                    const std::string &output,
                                                    const Kind kind,
                                                    const std::string &outType,
                                                    const InputFn &input,
                                                    bool &supported)
  {
    /* Geometry. */
    if (category == "texcoord") {
      return TexCoord();
    }
    if (category == "geomcolor" || category == "geompropvalue" ||
        category == "geompropvalueuniform")
    {
      ShaderNode *attribute = Create("attribute");
      SetString(attribute,
                "attribute",
                category == "geomcolor" ? std::string("displayColor") : input("geomprop").str);
      if (kind == Kind::Float) {
        return Of(Out(attribute, "Fac"), Kind::Float);
      }
      const Val rgb = Of(Out(attribute, outType.rfind("color", 0) == 0 ? "Color" : "Vector"),
                         Kind::Vec3);
      return kind == Kind::Vec4 ? WithAlpha(rgb, Of(Out(attribute, "Alpha"), Kind::Float)) : rgb;
    }
    if (category == "position" || category == "normal" || category == "tangent" ||
        category == "bitangent")
    {
      return GeomProp(category, input("space").str, kind);
    }
    if (category == "time" || category == "frame") {
      ShaderNode *time = Create("scene_time");
      return Of(Out(time, category == "time" ? "Seconds" : "Frame"), Kind::Float);
    }
    if (category == "viewdirection") {
      return GeomProp(category, input("space").str, kind);
    }

    /* Textures. */
    if (category == "image") {
      return Image(input, kind, outType);
    }
    if (category == "normalmap" || category == "normalmap_1_38") {
      /* Only MaterialX 1.38 has a space input; its object space maps ignore the scale. */
      const bool object = input("space").str == "object";
      const bool v138 = category == "normalmap_1_38";
      const Val n = input("normal"), t0 = input("tangent"), scale = input("scale");
      const Val b0 = v138 ? Val() : input("bitangent");
      const bool uniform = scale.kind == Kind::Float ||
                           (scale.isConstant() && scale.c.x == scale.c.y);
      const Val map = Cast(input("in"), Kind::Vec3);
      if (object) {
        ShaderNode *normalMap = Create("normal_map");
        SetEnum(normalMap, "space", "object");
        Link(map, In(normalMap, "Color"));
        return Of(Out(normalMap, "Normal"), Kind::Vec3);
      }
      const bool uvFrame = n.geomDefault && t0.geomDefault && (v138 || b0.geomDefault);
      const auto height = _heights.find(map.out);
      if (uvFrame && uniform && height != _heights.end()) {
        /* A bump map (heighttonormal and normalmap, or the bump node): no way through a tangent
         * space is needed, which curves do not have. */
        return Bump(height->second.first,
                    Math("multiply", height->second.second, Component(scale, 0)));
      }
      /* normalize(T x sx + B y sy + N z) of the decoded map, as MaterialX's GLSL and Karma. The
       * Strength of the Normal Map node is not this scale, below 1 it flattens Z too. */
      const Val t = t0.geomDefault ? Of(UvFrame().tangent, Kind::Vec3) : t0;
      const Val b = !v138 && !b0.geomDefault ? b0 :
                    uvFrame                  ? Of(UvFrame().bitangent, Kind::Vec3) :
                    t0.geomDefault           ? UvBitangent(n, t) :
                                               VMath("cross_product", n, t);
      return TangentNormal(map, scale, t, b, n);
    }
    if (category == "heighttonormal") {
      const Val height = input("in"), scale = Cast(input("scale"), Kind::Float);
      /* MaterialX's output is a tangent space normal encoded to 0..1 (flat = 0.5, 0.5, 1), made
       * for a normalmap node: express the bumped normal in the UV frame normalmap decodes with. */
      const Val nb = Bump(height, scale);
      const TangentFrame &frame = UvFrame();
      const Val encoded = VMath("multiply_add",
                                Combine(Dot(nb, Of(frame.tangent, Kind::Vec3)),
                                        Dot(nb, Of(frame.bitangent, Kind::Vec3)),
                                        Dot(nb, Of(frame.normal, Kind::Vec3))),
                                Const(0.5f, 0.5f, 0.5f),
                                Const(0.5f, 0.5f, 0.5f));
      _heights.emplace(encoded.out, std::make_pair(height, scale));
      return encoded;
    }
    if (category == "noise2d" || category == "noise3d" || category == "fractal3d" ||
        category == "fractal2d")
    {
      const bool is2d = category == "noise2d" || category == "fractal2d";
      const bool fractal = category.rfind("fractal", 0) == 0;
      const Val position = input(is2d ? "texcoord" : "position");
      /* The float noise of Cycles' Noise Texture is MaterialX's, with the same hash. */
      const auto floatNoise = [&](const Val &p) {
        ShaderNode *noise = Create("noise_texture");
        SetEnum(noise, "dimensions", is2d ? "2D" : "3D");
        SetEnum(noise, "type", "fBM");
        SetBool(noise, "use_normalize", false); /* Signed noise, like MaterialX. */
        Link(p, In(noise, "Vector"));
        Link(Const(1.0f), In(noise, "Scale"));
        if (fractal) {
          Link(Math("subtract", input("octaves"), Const(1.0f)), In(noise, "Detail"));
          Link(input("lacunarity"), In(noise, "Lacunarity"));
          Link(input("diminish"), In(noise, "Roughness"));
        }
        else {
          Link(Const(0.0f), In(noise, "Detail"));
        }
        return Of(Out(noise, "Fac"), Kind::Float);
      };
      /* The vector3 noise splits one hash into 3 gradients: the MaterialX noise node. Its value
       * is the float noise, with the same octaves as the vector in one output. */
      const auto mxNoise = [&](const Val &p, const char *output) {
        ShaderNode *noise = Create("mx_noise");
        SetEnum(noise, "noise_type", fractal ? "fractal" : "perlin");
        SetEnum(noise, "dimensions", is2d ? "2D" : "3D");
        Link(p, In(noise, "Position"));
        if (fractal) {
          Link(input("octaves"), In(noise, "Octaves"));
          Link(input("lacunarity"), In(noise, "Lacunarity"));
          Link(input("diminish"), In(noise, "Diminish"));
        }
        return std::string(output) == "Value" ? Of(Out(noise, output), Kind::Float) :
                                                Of(Out(noise, output), Kind::Vec3);
      };
      const auto vectorNoise = [&]() { return mxNoise(position, "Vector"); };
      /* The second float of vector2 fractal noise and the fourth of vector4 noise (mxstd.h). */
      const auto offsetNoise = [&]() {
        const Val offset = fractal ? Const(19.0f, 193.0f, is2d ? 0.0f : 17.0f) :
                                     Const(19.0f, 73.0f, is2d ? 0.0f : 29.0f);
        return mxNoise(VMath("add", position, offset), "Value");
      };
      Val v;
      if (kind == Kind::Float) {
        v = floatNoise(position);
      }
      else if (outType == "vector2") {
        v = fractal ? Combine(mxNoise(position, "Value"), offsetNoise(), Const(0.0f)) :
                      vectorNoise();
      }
      else {
        v = kind == Kind::Vec4 ? WithAlpha(vectorNoise(), offsetNoise()) : vectorNoise();
      }
      v = Mul(kind, v, input("amplitude"));
      if (NodeDef(node)->getActiveInput("pivot")) {
        v = Op(v.kind, "add", "add", v, input("pivot"));
      }
      return outType == "vector2" ? VMath("multiply", v, Const(1.0f, 1.0f, 0.0f)) : v;
    }
    if (category == "cellnoise2d" || category == "cellnoise3d" || category == "worleynoise2d" ||
        category == "worleynoise3d")
    {
      const bool is2d = category == "cellnoise2d" || category == "worleynoise2d";
      ShaderNode *noise = Create("mx_noise");
      SetEnum(noise, "dimensions", is2d ? "2D" : "3D");
      Link(input(is2d ? "texcoord" : "position"), In(noise, "Position"));
      if (category.rfind("worley", 0) == 0) {
        SetEnum(noise, "noise_type", "worley");
        SetEnum(noise, "style", int(input("style").c.x) == 1 ? "solid" : "distance");
        Link(input("jitter"), In(noise, "Jitter"));
      }
      else {
        SetEnum(noise, "noise_type", "cell");
      }
      if (kind == Kind::Float) {
        return Of(Out(noise, "Value"), Kind::Float);
      }
      /* F1, F2 (, F3) distances or the solid cell's noise. */
      const Val v = Of(Out(noise, "Vector"), Kind::Vec3);
      return outType == "vector2" ? VMath("multiply", v, Const(1.0f, 1.0f, 0.0f)) : v;
    }
    if (category == "flake2d" || category == "flake3d") {
      ShaderNode *flake = Create("mx_flake");
      Link(input("size"), In(flake, "Size"));
      Link(input("roughness"), In(flake, "Roughness"));
      Link(input("coverage"), In(flake, "Coverage"));
      /* flake2d: (u, v, 0). */
      Link(category == "flake2d" ?
               VMath("multiply", input("texcoord"), Const(1.0f, 1.0f, 0.0f)) :
               input("position"),
           In(flake, "Position"));
      Link(input("normal"), In(flake, "Normal"));
      Link(input("tangent"), In(flake, "Tangent"));
      Link(input("bitangent"), In(flake, "Bitangent"));
      if (output == "flakenormal") {
        return Of(Out(flake, "Flake Normal"), Kind::Vec3);
      }
      return Of(Out(flake, output == "id" ? "ID" : output == "rand" ? "Rand" : "Presence"),
                Kind::Float);
    }
    if (category == "ramplr" || category == "ramptb" || category == "splitlr" ||
        category == "splittb")
    {
      const bool vertical = category == "ramptb" || category == "splittb";
      const Val coord = Component(input("texcoord"), vertical ? 1 : 0);
      Val fac;
      if (category.rfind("ramp", 0) == 0) {
        fac = Op(
            Kind::Float, "maximum", nullptr, Math("minimum", coord, Const(1.0f)), Const(0.0f));
      }
      else {
        fac = Math("greater_than", coord, input("center"));
      }
      return vertical ? Mix(kind, fac, input("valueb"), input("valuet")) :
                        Mix(kind, fac, input("valuel"), input("valuer"));
    }

    return std::nullopt;
  }

  template<typename InputFn>
  ccl_never_inline std::optional<Val> AtomicCompositing(const std::string &category,
                                                        const mx::NodePtr &node,
                                                        const std::string &output,
                                                        const Kind kind,
                                                        const std::string &outType,
                                                        const InputFn &input,
                                                        bool &supported)
  {
    /* Compositing. */
    static const std::map<std::string, const char *> blends = {
        {"plus", "add"},
        {"minus", "subtract"},
        {"difference", "difference"},
        {"screen", "screen"},
    };
    /* Not Cycles' Burn and Dodge blends (Blender's formulas): MaterialX's per channel
     * mix * (1 - (1 - bg) / fg) and mix * bg / (1 - fg) over (1 - mix) * bg, 0 where the divisor
     * is below M_FLOAT_EPS. */
    if (category == "burn" || category == "dodge") {
      const bool burn = category == "burn";
      const Val fg = input("fg"), bg = input("bg"), mix = input("mix");
      const auto channel = [&](const Val &f, const Val &b) {
        const Val divisor = burn ? f : Math("subtract", Const(1.0f), f);
        const Val zero = Math("less_than", Math("absolute", divisor), Const(1e-8f));
        const Val q = Math("divide",
                           burn ? Math("subtract", Const(1.0f), b) : b,
                           Mix(Kind::Float, zero, divisor, Const(1.0f)));
        const Val blended = Mix(Kind::Float, mix, b, burn ? Math("subtract", Const(1.0f), q) : q);
        return Mix(Kind::Float, zero, blended, Const(0.0f));
      };
      if (kind == Kind::Float) {
        return channel(fg, bg);
      }
      const Val rgb = Combine(channel(Component(fg, 0), Component(bg, 0)),
                              channel(Component(fg, 1), Component(bg, 1)),
                              channel(Component(fg, 2), Component(bg, 2)));
      return kind == Kind::Vec4 ? WithAlpha(rgb, channel(Component(fg, 3), Component(bg, 3))) :
                                  rgb;
    }
    if (const auto it = blends.find(category); it != blends.end()) {
      const Val fg = input("fg"), bg = input("bg"), mix = input("mix");
      const Val rgb = Blend(it->second, mix, bg, fg);
      if (kind == Kind::Float) {
        return Component(rgb, 0);
      }
      if (kind == Kind::Vec4) {
        return WithAlpha(rgb,
                         Component(Blend(it->second, mix, Component(bg, 3), Component(fg, 3)), 0));
      }
      return rgb;
    }
    if (category == "over") {
      const Val fg = input("fg"), bg = input("bg");
      const Val fgAlpha = Component(fg, 3);
      const Val invAlpha = Math("subtract", Const(1.0f), fgAlpha);
      const Val rgb = VMath("add", fg, Scale(bg, invAlpha));
      const Val alpha = Math("multiply_add", Component(bg, 3), invAlpha, fgAlpha);
      return Mix(kind, input("mix"), bg, WithAlpha(rgb, alpha));
    }
    /* MaterialX's merge nodes on premultiplied color4, f and b the fg and bg alphas. */
    if (category == "in" || category == "out" || category == "mask" || category == "matte" ||
        category == "disjointover")
    {
      const Val fg = input("fg"), bg = input("bg");
      const Val f = Component(fg, 3), b = Component(bg, 3);
      Val result;
      if (category == "in" || category == "out") {
        /* fg * b, fg * (1 - b) */
        const Val k = category == "in" ? b : Math("subtract", Const(1.0f), b);
        result = WithAlpha(Scale(fg, k), Math("multiply", f, k));
      }
      else if (category == "mask") {
        /* bg * f */
        result = WithAlpha(Scale(bg, f), Math("multiply", b, f));
      }
      else if (category == "matte") {
        /* fg * f + bg * (1 - f), alpha f + b (1 - f) */
        const Val invF = Math("subtract", Const(1.0f), f);
        result = WithAlpha(VMath("add", Scale(fg, f), Scale(bg, invF)),
                           Math("multiply_add", b, invF, f));
      }
      else {
        /* fg + bg where f + b <= 1, else fg + bg (1 - f) / b; alpha min(f + b, 1) */
        const Val sum = Math("add", f, b);
        const Val over = Math("greater_than", sum, Const(1.0f));
        const Val k = Math("divide", Math("subtract", Const(1.0f), f), b);
        const Val bgScale = Math(
            "multiply_add", over, Math("subtract", k, Const(1.0f)), Const(1.0f));
        result = WithAlpha(VMath("add", fg, Scale(bg, bgScale)),
                           Math("minimum", sum, Const(1.0f)));
      }
      return Mix(kind, input("mix"), bg, result);
    }
    if (category == "premult" || category == "unpremult") {
      const Val in = input("in");
      const Val alpha = Component(in, 3);
      const Val rgb = category == "premult" ? Scale(in, alpha) :
                                              VMath("divide", in, Cast(alpha, Kind::Vec3));
      return WithAlpha(rgb, alpha);
    }
    if (category == "inside" || category == "outside") {
      const Val mask = category == "inside" ? input("mask") :
                                              Math("subtract", Const(1.0f), input("mask"));
      return Mul(kind, input("in"), mask);
    }

    return std::nullopt;
  }

  template<typename InputFn>
  ccl_never_inline std::optional<Val> AtomicPhysics(const std::string &category,
                                                    const mx::NodePtr &node,
                                                    const std::string &output,
                                                    const Kind kind,
                                                    const std::string &outType,
                                                    const InputFn &input,
                                                    bool &supported)
  {
    /* Transforms. */
    if (category == "rotate2d" || category == "rotate3d") {
      ShaderNode *rotate = Create("vector_rotate");
      SetEnum(rotate, "rotate_type", category == "rotate2d" ? "z_axis" : "axis");
      /* MaterialX rotates clockwise around the axis. */
      SetBool(rotate, "invert", true);
      Link(Cast(input("in"), Kind::Vec3), In(rotate, "Vector"));
      Link(Math("radians", input("amount")), In(rotate, "Angle"));
      if (category == "rotate3d") {
        Link(input("axis"), In(rotate, "Axis"));
      }
      return Of(Out(rotate, "Vector"), Kind::Vec3);
    }
    if (category == "transformpoint" || category == "transformvector" ||
        category == "transformnormal")
    {
      const char *type = category == "transformpoint"  ? "point" :
                         category == "transformvector" ? "vector" :
                                                         "normal";
      const char *from = IsSpace(input("fromspace").str, "object") ? "object" : "world";
      const char *to = IsSpace(input("tospace").str, "object") ? "object" : "world";
      if (std::string(from) == to) {
        return input("in");
      }
      if (category == "transformnormal") {
        /* MaterialX does not normalize (OSL transform of a normal), Cycles' normal transform does.
         * shortcut: keeps the input length, exact for rotations and translations; a scaled object
         * would also scale it by 1 / scale in MaterialX. */
        return Scale(Transform(input("in"), type, from, to),
                     VMath("length", input("in"), Const(0.0f), Const(0.0f), true));
      }
      return Transform(input("in"), type, from, to);
    }

    /* Hair. */
    if (category == "chiang_hair_roughness") {
      /* shortcut: Cycles' TT and TRT roughness scales are fixed at the defaults 0.5 and 2, so
       * scale_TT and scale_TRT are ignored; all three outputs are the R roughness. */
      Val roughness = Combine(input("longitudinal"), input("azimuthal"), Const(0.0f));
      roughness.hairRoughness = true;
      return roughness;
    }
    if (category == "chiang_hair_absorption_from_color") {
      /* (log(clamp(color, 0.001, 1)) / polynomial(azimuthal_roughness))^2 */
      const Val b = input("azimuthal_roughness");
      Val factor = Const(0.245f);
      for (const float k : {5.574f, -10.73f, 2.532f, -0.215f, 5.969f}) {
        factor = Math("multiply_add", factor, b, Const(k));
      }
      const Val color = input("color");
      Val sigma[3];
      for (int i = 0; i < 3; i++) {
        const Val c = Math(
            "minimum", Math("maximum", Component(color, i), Const(0.001f)), Const(1.0f));
        const Val s = Math("divide", Math("logarithm", c, Const(2.718281828f)), factor);
        sigma[i] = Math("multiply", s, s);
      }
      return Combine(sigma[0], sigma[1], sigma[2]);
    }
    if (category == "deon_hair_absorption_from_melanin") {
      /* max(eumelanin * -log(eumelanin_color) + pheomelanin * -log(pheomelanin_color), 0) */
      const Val melanin = Math(
          "multiply",
          Math("logarithm",
               Math("maximum",
                    Math("subtract", Const(1.0f), input("melanin_concentration")),
                    Const(0.0001f)),
               Const(2.718281828f)),
          Const(-1.0f));
      const Val redness = input("melanin_redness");
      const Val eumelanin = Math("multiply", melanin, Math("subtract", Const(1.0f), redness));
      const Val pheomelanin = Math("multiply", melanin, redness);
      const Val eumelaninColor = input("eumelanin_color");
      const Val pheomelaninColor = input("pheomelanin_color");
      Val sigma[3];
      for (int i = 0; i < 3; i++) {
        const Val eu = Math("logarithm", Component(eumelaninColor, i), Const(2.718281828f));
        const Val pheo = Math("logarithm", Component(pheomelaninColor, i), Const(2.718281828f));
        const Val sum = Math(
            "add", Math("multiply", eumelanin, eu), Math("multiply", pheomelanin, pheo));
        sigma[i] = Math("maximum", Math("multiply", sum, Const(-1.0f)), Const(0.0f));
      }
      return Combine(sigma[0], sigma[1], sigma[2]);
    }

    /* Physics. */
    if (category == "blackbody") {
      ShaderNode *blackbody = Create("blackbody");
      Link(input("temperature"), In(blackbody, "Temperature"));
      return Of(Out(blackbody, "Color"), Kind::Vec3);
    }
    if (category == "artistic_ior") {
      /* Complex IOR from reflectivity and edge color, as MaterialX's mx_artistic_ior (Gulbrandsen
       * 2014, "Artist Friendly Metallic Fresnel"). */
      const Val one = Const(1.0f);
      const Val r = VMath(
          "minimum", VMath("maximum", input("reflectivity"), Const(0.0f)), Const(0.99f));
      const Val rSqrt = VMath("power", r, Const(0.5f));
      const Val nMin = VMath("divide", VMath("subtract", one, r), VMath("add", one, r));
      const Val nMax = VMath("divide", VMath("add", one, rSqrt), VMath("subtract", one, rSqrt));
      /* mix(n_max, n_min, edge_color) without the clamp of Cycles' mix nodes. */
      const Val ior = VMath(
          "multiply_add", VMath("subtract", nMin, nMax), input("edge_color"), nMax);
      if (output != "extinction") {
        return ior;
      }
      const Val np1 = VMath("add", ior, one), nm1 = VMath("subtract", ior, one);
      const Val k2 = VMath("divide",
                           VMath("subtract",
                                 VMath("multiply", VMath("multiply", np1, np1), r),
                                 VMath("multiply", nm1, nm1)),
                           VMath("subtract", one, r));
      return VMath("power", VMath("maximum", k2, Const(0.0f)), Const(0.5f));
    }
    if (category == "roughness_anisotropy") {
      /* As mxpbr_roughness_anisotropy: aspect = sqrt(1 - clamp(anisotropy, 0, 0.98)), alpha
       * (min(r^2 / aspect, 1), r^2 aspect). */
      const Val roughness = input("roughness"), anisotropy = input("anisotropy");
      if (roughness.isConstant() && anisotropy.isConstant()) {
        const float alpha = sqr(roughness.c.x);
        const float aspect = sqrtf(1.0f - std::clamp(anisotropy.c.x, 0.0f, 0.98f));
        return Const(std::min(alpha / aspect, 1.0f), alpha * aspect, 0.0f);
      }
      const Val alpha = Math("multiply", roughness, roughness);
      if (IsZero(anisotropy)) {
        return Combine(alpha, alpha, Const(0.0f));
      }
      const Val aspect = Math(
          "sqrt",
          Math("subtract",
               Const(1.0f),
               Math("minimum", Math("maximum", anisotropy, Const(0.0f)), Const(0.98f))));
      return Combine(Math("minimum", Math("divide", alpha, aspect), Const(1.0f)),
                     Math("multiply", alpha, aspect),
                     Const(0.0f));
    }
    if (category == "roughness_dual") {
      const Val roughness = input("roughness");
      Val alpha = Op(Kind::Vec3, "multiply", "multiply", roughness, roughness);
      alpha.equalXY = roughness.equalXY;
      return alpha;
    }

    return std::nullopt;
  }

  /* Karma's trace scope (kma_ao and kma_distance "traceset", kma_roundededge "scope"): one exact
   * trace set name, and only its members are traced (the shading object too only if it is a
   * member). "", "*" and "scope:default" are all objects, "scope:self" the shading object: both
   * give mask 0, `self` tells them apart. */
  unsigned int KarmaScope(const std::string &scope, bool &self)
  {
    self = scope == "scope:self";
    if (self || scope.empty() || scope == "*" || scope == "scope:default") {
      return 0;
    }
    if (scope.find_first_of(" \t,*?[") != std::string::npos ||
        TfStringStartsWith(scope, "scope:"))
    {
      Warn("Karma trace set '" + scope +
           "' is not a set name (Karma takes one exact name, no lists, patterns or scope: "
           "prefix): nothing is traced");
      /* A set no object is in, as Karma finds none. KarmaTraceSetBits would split a list. */
      return KarmaTraceSetBits(VtValue(std::string("scope:none")));
    }
    return KarmaTraceSetBits(VtValue(scope));
  }

  template<typename InputFn>
  ccl_never_inline std::optional<Val> AtomicKarma(const std::string &category,
                                                  const mx::NodePtr &node,
                                                  const std::string &output,
                                                  const Kind kind,
                                                  const std::string &outType,
                                                  const InputFn &input,
                                                  bool &supported)
  {
    /* The SVM nodes keep 8 bits of the sample count: 256 would wrap around to no samples. */
    const auto raySamples = [&]() { return std::clamp(int(input("samples").c.x), 0, 255); };

    /* Karma (node definitions in kKarmaDefinitions). */
    if (category == "kma_ao" || category == "ambientocclusion") {
      const bool karma = category == "kma_ao";
      ShaderNode *ao = Create("ambient_occlusion");
      if (karma) {
        SetInt(ao, "samples", raySamples());
        LinkGeom(input("nN"), In(ao, "Normal"));
        /* Karma's trace set: only its members occlude ("*" = all objects). CPU and OptiX only;
         * other devices let all objects occlude. */
        bool self;
        static_cast<AmbientOcclusionNode *>(ao)->set_trace_set_mask(
            KarmaScope(input("traceset").str, self));
        if (self) {
          Warn("kma_ao trace set scope:self is not supported: all objects occlude");
        }
      }
      Link(input("maxdistance"), In(ao, "Distance"));
      const Val coneAngle = input("coneangle");
      if (!coneAngle.isConstant() || coneAngle.c.x != 90.0f) {
        Warn(category + " cone angle is not supported: the hemisphere is sampled");
      }
      return Of(Out(ao, "AO"), Kind::Float);
    }
    if (category == "kma_roundededge") {
      ShaderNode *bevel = Create("bevel");
      SetInt(bevel, "samples", raySamples());
      Link(input("radius"), In(bevel, "Radius"));
      const Val normal = input("nN");
      LinkGeom(normal, In(bevel, "Normal"));
      if (int(input("mode").c.x) != 0) {
        Warn("kma_roundededge concave or convex mode is not supported: both edges are rounded");
      }
      /* Karma's scope ("Trace Set"): "scope:self" rounds the object itself, a set name rounds its
       * members together (the object's own edges only if it is a member). CPU and OptiX only;
       * other devices round the object itself. */
      bool self;
      const unsigned int mask = KarmaScope(input("scope").str, self);
      if (!self && !mask) {
        /* shortcut: no Cycles mask means all objects; reserve a bit set on every object if
         * users need it. */
        Warn("kma_roundededge scope all objects is not supported: the object itself is rounded");
      }
      static_cast<BevelNode *>(bevel)->set_trace_set_mask(mask);
      const Val rounded = Of(Out(bevel, "Normal"), Kind::Vec3);
      if (output != "roundMask") {
        return rounded;
      }
      /* Karma's mask, as Houdini's Rounded Edge VOP: 1 where one of `samples` rays traced along
       * the surface (evenly spread, randomly rotated, just above and just below it) hits a face
       * within the radius whose normal is outside the cusp angle. Bevel's own rays find an edge
       * far less often, so "rounded normal != normal" fell off too fast (KNOWN_ISSUES #95). */
      const Val n = normal.geomDefault ? Geometry("Normal") : VMath("normalize", normal);
      const Val radius = input("radius");
      const Val eps = Math("multiply", radius, Const(0.01f));
      const Val flip = Math("greater_than", Math("absolute", Component(n, 0)), Const(0.9f));
      const Val tanV = VMath(
          "normalize",
          VMath("cross_product",
                n,
                Combine(Math("subtract", Const(1.0f), flip), flip, Const(0.0f))));
      const Val tanU = VMath("cross_product", tanV, n);
      /* Bent away from the true normal so smooth-shaded rays leave the surface (VOP "push"). */
      const Val cosNg = VMath("dot_product", Geometry("True Normal"), n, Const(0.0f), true);
      const Val push = Scale(
          n, Math("sqrt", Math("subtract", Const(1.0f), Math("multiply", cosNg, cosNg))));
      const Val epsN = Scale(n, eps);
      const Val cusp = Math("cosine", Math("radians", input("cuspangle")));
      const Val halfEps = Math("multiply", eps, Const(0.5f));
      const Val length = Math("add", radius, halfEps);
      ShaderNode *noise = Create("white_noise_texture");
      Link(Geometry("Position"), In(noise, "Vector"));
      const Val rotation = Of(Out(noise, "Value"), Kind::Float);
      const int samples = std::max(int(input("samples").c.x), 1);
      Val hit = Const(0.0f);
      for (int i = 0; i < samples; i++) {
        const Val angle = Math(
            "multiply", Math("add", rotation, Const(float(i))), Const(M_2PI_F / samples));
        const Val dir = VMath(
            "add", Scale(tanU, Math("sine", angle)), Scale(tanV, Math("cosine", angle)));
        const Val org = VMath("subtract", Geometry("Position"), Scale(dir, halfEps));
        for (const bool below : {false, true}) {
          ShaderNode *ray = Create("raycast");
          /* Local query: the object itself, or the scope's members. */
          SetBool(ray, "only_local", true);
          static_cast<RaycastNode *>(ray)->set_trace_set_mask(mask);
          Link(VMath(below ? "subtract" : "add", org, epsN), In(ray, "Position"));
          Link(VMath("normalize", VMath(below ? "subtract" : "add", dir, push)),
               In(ray, "Direction"));
          Link(length, In(ray, "Length"));
          /* The VOP's front/back face test is left out: Cycles turns the hit normal to the ray. */
          const Val hitN = Of(Out(ray, "Hit Normal"), Kind::Vec3);
          const Val sharp = Math(
              "less_than",
              Math("absolute", VMath("dot_product", hitN, n, Const(0.0f), true)),
              cusp);
          const Val away = Math("greater_than", Of(Out(ray, "Hit Distance"), Kind::Float), halfEps);
          hit = Math(
              "maximum",
              hit,
              Math("multiply", Of(Out(ray, "Is Hit"), Kind::Float), Math("multiply", sharp, away)));
        }
      }
      return hit;
    }
    if (category == "kma_voronoinoise2d" || category == "kma_voronoinoise3d") {
      const bool is2d = category == "kma_voronoinoise2d";
      /* Houdini's noise convention: position * frequency - offset. */
      const Val position = VMath(
          "subtract",
          VMath("multiply", input(is2d ? "texcoord" : "position"), input("freq")),
          input("offset"));
      const int metric = int(input("metric").c.x);
      const auto feature = [&](const char *name) {
        ShaderNode *voronoi = Create("voronoi_texture");
        SetEnum(voronoi, "dimensions", is2d ? "2D" : "3D");
        SetEnum(voronoi, "feature", name);
        SetEnum(voronoi,
                "metric",
                metric == 2 ? "manhattan" :
                metric == 3 ? "chebychev" :
                              "euclidean");
        Link(position, In(voronoi, "Vector"));
        Link(Const(1.0f), In(voronoi, "Scale"));
        Link(input("jitter"), In(voronoi, "Randomness"));
        return voronoi;
      };
      const auto distance = [&](ShaderNode *voronoi) {
        const Val d = Of(Out(voronoi, "Distance"), Kind::Float);
        return metric == 1 ? Math("multiply", d, d) : d; /* Squared Euclidean. */
      };
      if (output == "p3" || (output == "distance" && outType == "vector3")) {
        Warn(category + " third nearest point is not supported: the second is used");
      }
      if (output == "p1") {
        return Of(Out(feature("f1"), "Position"), Kind::Vec3);
      }
      if (output == "p2" || output == "p3") {
        return Of(Out(feature("f2"), "Position"), Kind::Vec3);
      }
      const Val f1 = distance(feature("f1"));
      if (kind == Kind::Float) {
        return f1;
      }
      const Val f2 = distance(feature("f2"));
      return Combine(f1, f2, outType == "vector3" ? f2 : Const(0.0f));
    }
    if (category == "kma_rayswitch") {
      ShaderNode *path = Create("light_path");
      const auto ray = [&](const char *a, const char *b = nullptr) {
        const Val flag = Of(Out(path, a), Kind::Float);
        return b ? Math("multiply", flag, Of(Out(path, b), Kind::Float)) : flag;
      };
      /* Karma's ray types and their codes, the shadow last as Cycles' shadow rays keep the flags
       * of the bounce they start from. Cycles counts singular rays as glossy. */
      const std::tuple<const char *, int, Val> rays[] = {
          {"diffuse", 2, ray("Is Diffuse Ray", "Is Reflection Ray")},
          {"sss", 3, ray("Is Diffuse Ray", "Is Transmission Ray")},
          {"glossy_reflection", 4, ray("Is Glossy Ray", "Is Reflection Ray")},
          {"glossy_transmission", 5, ray("Is Glossy Ray", "Is Transmission Ray")},
          {"volume", 6, ray("Is Volume Scatter Ray")},
          {"shadow", 1, ray("Is Shadow Ray")},
      };
      const bool rayType = output == "raytype";
      Val result = rayType ? Const(0.0f) : input("camera");
      for (const auto &[name, code, flag] : rays) {
        result = rayType ? Mix(Kind::Float, flag, result, Const(float(code))) :
                           Mix(kind, flag, result, input(name));
      }
      return result;
    }
    if (category == "kma_rayimport") {
      /* Karma Ray Import 2.0: the ray values Cycles has, mapped like the geometry AOVs
       * (material.cpp). */
      std::string name = input("name").str;
      if (TfStringStartsWith(name, "ray:")) {
        name = name.substr(4);
      }
      const auto lightPath = [&](const char *out) {
        return Of(Out(Create("light_path"), out), Kind::Float);
      };
      if (name == "level" || name == "isshadowray" || name == "hitdist") {
        return lightPath(name == "level" ? "Ray Depth" :
                         name == "hitdist" ? "Ray Length" :
                                             "Is Shadow Ray");
      }
      if (name == "direction") {
        return Scale(Geometry("Incoming"), Const(-1.0f));
      }
      /* The polygon index (curves and points -1, Karma's element 0 there) and face parameters. */
      if (name == "primid" || name == "element") {
        const Val index = Math("subtract",
                               Of(HdCyclesMaterial::AddKarmaFaceValue(_graph, "ray:primid"),
                                  Kind::Float),
                               Const(1.0f));
        return name == "element" ? Math("maximum", index, Const(0.0f)) : index;
      }
      if (name == "hituv") {
        return Of(HdCyclesMaterial::AddKarmaFaceValue(_graph, "ray:hituv"), Kind::Vec3);
      }
      ShaderNode *geometry = Create("geometry");
      const auto geom = [&](const char *out) { return Of(Out(geometry, out), Kind::Vec3); };
      if (name == "backface") {
        return Of(Out(geometry, "Backfacing"), Kind::Float);
      }
      const bool camera = TfStringEndsWith(name, "_camera");
      const std::string base = camera ? name.substr(0, name.size() - 7) : name;
      Val v;
      if (base == "hitP") {
        v = geom("Position");
      }
      else if (base == "hitN" || base == "hitNg" || base == "hitN_facing" ||
               base == "hitNg_facing" || base == "hitN_facingratio" ||
               base == "hitNg_facingratio")
      {
        const Val normal = geom(TfStringStartsWith(base, "hitNg") ? "True Normal" : "Normal");
        if (TfStringEndsWith(base, "_facingratio")) {
          return Math("absolute",
                      VMath("dot_product", normal, geom("Incoming"), Const(0.0f), true));
        }
        /* Cycles flips back face normals toward the ray like Karma's _facing ones, Karma's N and
         * Ng are not flipped. */
        v = TfStringEndsWith(base, "_facing") ?
                normal :
                Scale(normal,
                      Math("multiply_add",
                           Of(Out(geometry, "Backfacing"), Kind::Float),
                           Const(-2.0f),
                           Const(1.0f)));
      }
      else {
        Warn("kma_rayimport " + node->getName() + " ray value \"" + name +
             "\" has no Cycles equivalent: its default is used");
        return input("in");
      }
      if (!camera) {
        return v;
      }
      /* Cycles' camera looks down +Z, USD's (and Karma's camera space) down -Z. */
      return VMath("multiply",
                   Transform(v, base == "hitP" ? "point" : "normal", "world", "camera"),
                   Const(1.0f, 1.0f, -1.0f));
    }
    if (category == "kma_ramp") {
      /* Karma's ramps (Houdini's Ramp Parameter VOPs) as a Color Ramp table of t. Their arrays
       * are value strings, see CreateDocument(). */
      const mx::NodeDefPtr def = NodeDef(node);
      const auto items = [&](const char *name) {
        mx::InputPtr in = node->getInput(name);
        if ((!in || in->getValueString().empty()) && def) {
          in = def->getActiveInput(name);
        }
        return in ? TfStringTokenize(in->getValueString(), ", ") : std::vector<std::string>();
      };
      const auto floats = [&](const char *name) {
        std::vector<float> f;
        for (const std::string &item : items(name)) {
          f.push_back(std::strtof(item.c_str(), nullptr));
        }
        return f;
      };
      const int channels = outType == "color3" ? 3 : 1;
      const std::vector<float> table = SampleRamp(
          floats("keys"), floats("values"), channels, items("basis"));
      const size_t size = table.size() / channels;
      array<packed_float3> colors(size);
      array<float> alphas(size);
      for (size_t i = 0; i < size; ++i) {
        const float *c = &table[i * channels];
        colors[i] = channels == 3 ? make_float3(c[0], c[1], c[2]) : make_float3(c[0], c[0], c[0]);
        alphas[i] = 1.0f;
      }
      RGBRampNode *ramp = static_cast<RGBRampNode *>(Create("rgb_ramp"));
      ramp->set_ramp(colors);
      ramp->set_ramp_alpha(alphas);
      ramp->set_interpolate(true);
      Link(input("t"), In(ramp, "Fac"));
      return Of(Out(ramp, "Color"), Kind::Vec3);
    }
    if (category == "kma_distance") {
      const Val normal = input("nN");
      if (output == "dir") {
        return normal.geomDefault ? Geometry("Normal") : normal;
      }
      if (int(input("samples").c.x) > 1 || int(input("mode").c.x) != 0) {
        Warn("kma_distance traces one ray along the normal: samples, cone angle and mode are "
             "ignored");
      }
      if (int(input("objectspace").c.x) != 0) {
        Warn("kma_distance object space is not supported");
      }
      ShaderNode *raycast = Create("raycast");
      /* Karma's trace set: only its members are hit ("*" = all objects). CPU and OptiX only;
       * other devices hit all objects. */
      bool self;
      static_cast<RaycastNode *>(raycast)->set_trace_set_mask(
          KarmaScope(input("traceset").str, self));
      if (self) {
        Warn("kma_distance trace set scope:self is not supported: all objects are hit");
      }
      LinkGeom(normal, In(raycast, "Direction"));
      const Val maxDistance = input("maxdistance");
      Link(maxDistance, In(raycast, "Length"));
      /* The length when nothing is hit. */
      const Val distance = Of(Out(raycast, "Hit Distance"), Kind::Float);
      return input("normalize").c.x != 0.0f ? Math("divide", distance, maxDistance) : distance;
    }
    if (category == "kma_curvature") {
      /* shortcut: Karma's curvature is native code. Like its probe rays this is the occlusion by
       * the object itself within the max distance (Cycles' AO): outside the surface it is
       * occluded in concave areas, inside it in convex ones (the other side of an edge). Compare
       * with Karma renders. */
      const Val maxDistance = input("maxdistance");
      if (maxDistance.isConstant() && maxDistance.c.x <= 0.0f) {
        /* Nothing occludes within no distance: flat (an AO distance of 0 is Cycles' global). */
        return Const(output == "curvature" && int(input("space").c.x) != 1 ? 0.5f : 0.0f);
      }
      const auto amount = [&](const bool convex, const char *scale, const char *bias) {
        const Val normal = input("nN"), s = input(scale), b = input(bias);
        const int samples = raySamples();
        /* One AO node per side for all outputs of the node (curvature, convex, concave): the
         * inputs' outputs and constants identify it. */
        const float4 normalValue = normal.geomDefault || normal.out ? zero_float4() : normal.c;
        const auto key = std::make_tuple(node.get(),
                                         convex,
                                         normal.geomDefault ? nullptr : normal.out,
                                         normalValue.x,
                                         normalValue.y,
                                         normalValue.z,
                                         maxDistance.out,
                                         maxDistance.c.x,
                                         s.out,
                                         s.c.x,
                                         b.out,
                                         b.c.x,
                                         samples);
        const auto cached = _curvature.find(key);
        if (cached != _curvature.end()) {
          return cached->second;
        }
        ShaderNode *ao = Create("ambient_occlusion");
        SetInt(ao, "samples", samples);
        SetBool(ao, "inside", convex);
        SetBool(ao, "only_local", true);
        /* By default about the true normal, as Karma: about a smooth normal, the rays near a
         * convex edge go into the surface and the edge reads concave. */
        Link(normal.geomDefault ? Geometry("True Normal") : normal, In(ao, "Normal"));
        Link(maxDistance, In(ao, "Distance"));
        /* Scaled and clamped, then Houdini's bias() (vop_bias, Schlick's):
         * b / ((1/x - 2)(1 - b) + 1), as b x / ((1 - 2x)(1 - b) + x): 0 at x = 0, 1 at x = 1. The
         * bias is kept in (0, 1), where the denominator is positive. */
        const Val occlusion = Math("subtract", Const(1.0f), Of(Out(ao, "AO"), Kind::Float));
        Val result = Math("multiply", occlusion, s);
        SetBool(result.out->parent, "use_clamp", true);
        if (!b.isConstant() || b.c.x != 0.5f) {
          const Val clamped = Math(
              "minimum", Math("maximum", b, Const(1e-4f)), Const(1.0f - 1e-4f));
          const Val denominator = Math("multiply_add",
                                       Math("multiply_add", result, Const(-2.0f), Const(1.0f)),
                                       Math("subtract", Const(1.0f), clamped),
                                       result);
          result = Math("divide", Math("multiply", result, clamped), denominator);
        }
        return _curvature[key] = result;
      };
      if (output == "convex") {
        return amount(true, "convexscale", "convexbias");
      }
      if (output == "concave") {
        return amount(false, "concavescale", "concavebias");
      }
      const Val k = Math("subtract",
                         amount(true, "convexscale", "convexbias"),
                         amount(false, "concavescale", "concavebias"));
      /* Space 0 is "0 to 1" (flat is 0.5), 1 is "-1 to 1". */
      return int(input("space").c.x) == 1 ? k : Math("multiply_add", k, Const(0.5f), Const(0.5f));
    }
    if (category == "kma_melanin") {
      /* Karma's formula, read from Karma CPU renders of both outputs (s57,
       * test/kmafurvol_s48/probe_melanin_karma.py): 15 x the d'Eon eumelanin and pheomelanin
       * absorption, linear in the amount, at most 9.2103 (-log 1e-4), color exp(-absorp).
       * Artistic: eumelanin melanin (1 - redness), pheomelanin 2 melanin redness; physically
       * based: melanin, its pheomelanin part Pheomelanin.
       * shortcut: Scale is taken as a factor on the absorption (only its default 1 was read). */
      const Val melanin = input("melanin");
      const Val part = int(input("mode").c.x) == 0 ? input("redness") : input("pheomelanin");
      const Val eumelanin = Math("multiply", melanin, Math("subtract", Const(1.0f), part));
      Val pheomelanin = Math("multiply", melanin, part);
      if (int(input("mode").c.x) == 0) {
        pheomelanin = Math("multiply", pheomelanin, Const(2.0f));
      }
      const Val absorption = VMath(
          "minimum",
          Scale(VMath("add",
                      Scale(Const(6.285f, 10.455f, 20.55f), eumelanin),
                      Scale(Const(2.805f, 6.0f, 15.75f), pheomelanin)),
                input("scale")),
          Const(9.2103f, 9.2103f, 9.2103f));
      if (output == "absorp") {
        return absorption;
      }
      return VMath("power", Const(2.718281828f), Scale(absorption, Const(-1.0f)));
    }
    if (category == "kma_light_projection") {
      /* In a light filter of a light (LinkMaterialXNode): the projection from the light. */
      const Val usecone = input("usecone"), uscale = input("uscale"), vscale = input("vscale"),
                uoffset = input("uoffset"), voffset = input("voffset");
      for (const Val *v : {&usecone, &uscale, &vscale, &uoffset, &voffset}) {
        if (!v->isConstant()) {
          Warn("kma_light_projection connected inputs are not supported: they are 0");
          break;
        }
      }
      if (_lightCone < 0.0f) {
        /* A dome or distant light: no position to project from. */
        Warn("kma_light_projection of a dome or distant light is not supported: uv 0.5, z 1, "
             "valid 1");
        return output == "z" || output == "valid" ? Const(1.0f) : Const(0.5f, 0.5f, 0.0f);
      }
      if (input("ortho").c.x != 0.0f) {
        Warn("kma_light_projection orthographic projection is not supported: it is perspective");
      }
      const LightProjection projection = BuildLightProjectionNodes(
          _graph,
          usecone.c.x != 0.0f && _lightCone < 90.0f ? _lightCone : 45.0f,
          uscale.c.x,
          vscale.c.x,
          uoffset.c.x,
          voffset.c.x);
      return output == "z"     ? Of(projection.z, Kind::Float) :
             output == "valid" ? Of(projection.valid, Kind::Float) :
                                 Of(projection.uv, Kind::Vec3);
    }
    if (category == "kma_tangentrotate") {
      /* shortcut: counterclockwise around the axis, Karma's direction is not verified. */
      ShaderNode *rotate = Create("vector_rotate");
      SetEnum(rotate, "rotate_type", "axis");
      Link(input("tangent"), In(rotate, "Vector"));
      Link(input("axis"), In(rotate, "Axis"));
      Link(Math("multiply", input("amount"), Const(2.0f * M_PI_F)), In(rotate, "Angle"));
      return Of(Out(rotate, "Vector"), Kind::Vec3);
    }

    (void)output;
    return std::nullopt;
  }

  /* Karma Room Map (kma_roommap) as a node graph: HOUroommapUDIM of Houdini's GLSL port
   * ($HFS/houdini/glsl/houlib/GL32/roommap.func), with Karma's conventions where the port swaps
   * them (row vectors: the frame turns the wall normals, the tangents transform as vectors).
   * The window frame is position, tangent and bitangent (the roomP, tangentu and tangentv
   * primvars of Room Map Frame). The view ray enters a box behind the window, and the wall it
   * hits is looked up in the packed room map that Karma Room Lens renders (3 x 3 tiles: the back
   * wall in the centre, the side walls left and right of it, the floor below and the ceiling
   * above), then the enabled slices are laid over it front to back. Seen from behind it is black,
   * outside the window the fallback. */
  template<typename InputFn>
  ccl_never_inline std::optional<Val> AtomicRoomMap(const std::string &category,
                                                    const mx::NodePtr & /*node*/,
                                                    const std::string &output,
                                                    const Kind /*kind*/,
                                                    const std::string & /*outType*/,
                                                    const InputFn &input,
                                                    bool & /*supported*/)
  {
    if (category != "kma_roommap") {
      return std::nullopt;
    }
    const auto c = [](const float x) { return Const(x); };
    const auto v3 = [](const float x, const float y, const float z) { return Const(x, y, z); };
    const auto comp = [&](const Val &v, const int i) { return Component(v, i); };
    const auto add = [&](const Val &a, const Val &b) { return Math("add", a, b); };
    const auto mul = [&](const Val &a, const Val &b) { return Math("multiply", a, b); };
    const auto less = [&](const Val &a, const Val &b) { return Math("less_than", a, b); };
    const auto clampf = [&](const Val &x, const float lo, const float hi) {
      return Math("minimum", Math("maximum", x, c(lo)), c(hi));
    };
    /* 1 for x in center +- half. */
    const auto within = [&](const Val &x, const float center, const float half) {
      return less(Math("absolute", Math("subtract", x, c(center))), c(half));
    };
    /* x * scale / 3 + offset. */
    const auto third = [&](const Val &x, const float scale, const float offset) {
      return Math("multiply_add", x, c(scale / 3.0f), c(offset));
    };
    const auto sum = [&](const std::vector<std::pair<Val, Val>> &terms) {
      Val result = c(0.0f);
      for (const auto &[weight, value] : terms) {
        result = Math("multiply_add", weight, value, result);
      }
      return result;
    };

    std::string file = input("file").str;
    if (file.empty()) {
      return output == "texcoord" || output == "normal" ? v3(0.0f, 0.0f, 0.0f) :
                                                          input("fallback");
    }
    /* Karma finds its default (karma/roommap_debug.exr) in the texture path, $HFS/houdini/pic.
     * shortcut: only $HFS/houdini/pic; search HOUDINI_TEXTURE_PATH if other relative files are
     * used. */
    const std::string hfs = TfGetenv("HFS");
    if (!hfs.empty() && path_is_relative(file) && !path_exists(file) &&
        path_exists(path_join(path_join(hfs, "houdini/pic"), file)))
    {
      file = path_join(path_join(hfs, "houdini/pic"), file);
    }
    const std::string cs = input("sourceColorSpace").str;
    const ustring colorspace = cs.empty() || cs == "auto" ? u_colorspace_auto :
                                                            ustring(CyclesColorSpace(cs));
    const auto lookup = [&](const Val &uv) {
      ShaderNode *image = Create("image_texture");
      SetString(image, "filename", file);
      image->set(*image->type->find_input(ustring("colorspace")), colorspace);
      SetEnum(image, "extension", "clamp");
      Link(uv, In(image, "Vector"));
      return ImageColor(image);
    };

    /* The window frame. ulen and vlen, the room size in u and v, are those of the wired
     * tangents. */
    Val roomP = input("position");
    const Val tu = input("tangent"), tv = input("bitangent");
    const Val ulen = VMath("length", tu, c(0.0f), c(0.0f), true);
    const Val vlen = VMath("length", tv, c(0.0f), c(0.0f), true);
    /* The frame axes: the tangents normalized, then transformed (so scaled by a scaled object). */
    Val fu = VMath("normalize", tu), fv = VMath("normalize", tv);
    if (input("worldspace").c.x != 0.0f) {
      roomP = Transform(roomP, "point", "object", "world");
      fu = Transform(fu, "vector", "object", "world");
      fv = Transform(fv, "vector", "object", "world");
    }
    const Val uu = VMath("normalize", fu), vv = VMath("normalize", fv);
    const Val ww = VMath("normalize", VMath("cross_product", uu, vv));
    const Val toViewer = Geometry("Incoming");
    const Val facing = Math("greater_than", Dot(toViewer, ww), c(0.0f));
    /* Position and view direction in the window frame (z 0 on the window), with the inverse frame
     * like the port: x and y are divided by the object scale, the room stays in object units.
     * shortcut: projects on the frame, exact for orthogonal tangents (Room Map Frame's); invert
     * the frame matrix if skewed frames must match Karma. A tiny offset avoids dividing by 0. */
    const auto local = [&](const Val &p, const Val &axis) {
      return Math("divide", Dot(p, axis), Dot(axis, axis));
    };
    const Val rel = VMath("subtract", Geometry("Position"), roomP);
    const Val pos = Combine(local(rel, fu), local(rel, fv), c(0.0f));
    const Val dir = VMath(
        "add",
        Scale(Combine(local(toViewer, fu), local(toViewer, fv), Dot(toViewer, ww)), c(-1.0f)),
        v3(1e-7f, 1e-7f, 1e-7f));
    const Val dirPositive = Combine(Math("greater_than", comp(dir, 0), c(0.0f)),
                                    Math("greater_than", comp(dir, 1), c(0.0f)),
                                    c(0.0f));

    /* room_scale_offset: both of its branches are scale * len and shift * len * (scale - 1) / 2,
     * with the scale at least 1 in u and v. */
    const Val scale = Scale(input("room_scale"), input("room_uniform_scale"));
    const Val lens = Combine(ulen, vlen, mul(add(ulen, vlen), c(0.5f)));
    const Val s = Combine(Math("maximum", comp(scale, 0), c(1.0f)),
                          Math("maximum", comp(scale, 1), c(1.0f)),
                          comp(scale, 2));
    const Val roomScale = VMath("multiply", s, lens);
    const Val shift = input("window_shift");
    const Val roomOffset = Scale(
        VMath("multiply",
              VMath("multiply",
                    Combine(clampf(comp(shift, 0), -1.0f, 1.0f),
                            clampf(comp(shift, 1), -1.0f, 1.0f),
                            c(0.0f)),
                    lens),
              VMath("subtract", s, v3(1.0f, 1.0f, 1.0f))),
        c(0.5f));

    /* box_ray: the ray start (with the room offset) and the ray distances to the planes x, y and
     * z of the box it goes towards, the back plane at depth * scale.z (the window at scale.z).
     * shortcut: the box corner is (0, 0, 1), as everywhere inside the window. */
    const Val bias = Scale(dir, c(0.001f));
    const auto boxRay = [&](const Val &boxScale, const Val &offset, const Val &depth) {
      const Val origin = VMath(
          "add",
          VMath("subtract", pos, bias),
          VMath("add", VMath("multiply", boxScale, v3(0.5f, 0.5f, 1.0f)), offset));
      const Val boxP = VMath(
          "multiply", Combine(comp(dirPositive, 0), comp(dirPositive, 1), depth), boxScale);
      return std::make_pair(origin, VMath("divide", VMath("subtract", boxP, origin), dir));
    };
    const auto hit = [&](const Val &origin, const Val &t) {
      return VMath("multiply_add", dir, t, origin);
    };

    /* packedmap_box: the wall masks (one of them is 1) and the uv of the wall hit. */
    const auto [origin, ray] = boxRay(roomScale, roomOffset, c(0.0f));
    const Val corner = VMath("divide", origin, roomScale);
    const Val valid = mul(facing,
                          mul(within(comp(corner, 0), 0.5f, 0.5f + 1e-6f),
                              within(comp(corner, 1), 0.5f, 0.5f + 1e-6f)));
    const Val rx = comp(ray, 0), ry = comp(ray, 1), rz = comp(ray, 2);
    const Val maskFront = mul(less(rz, rx), less(rz, ry));
    const Val floors = mul(Math("subtract", c(1.0f), less(rz, ry)), less(ry, rx));
    const Val sides = mul(Math("subtract", c(1.0f), less(rz, rx)),
                          Math("subtract", c(1.0f), less(ry, rx)));
    const Val maskRight = mul(sides, comp(dirPositive, 0));
    const Val maskLeft = Math("subtract", sides, maskRight);
    const Val maskCeil = mul(floors, comp(dirPositive, 1));
    const Val maskFloor = Math("subtract", floors, maskCeil);
    const float cut = 0.001f; /* ROOM_BORDER_CUT */
    const auto normalized = [&](const Val &p) {
      return VMath("minimum",
                   VMath("maximum", VMath("divide", p, roomScale), v3(cut, cut, cut)),
                   v3(1.0f - cut, 1.0f - cut, 1.0f - cut));
    };
    const Val back = normalized(hit(origin, rz));
    const Val wall = normalized(hit(origin, rx));
    const Val flat = normalized(hit(origin, ry));
    /* The slice enables and the tile offsets are read as constants, like worldspace. The offsets
     * pick other UDIM tiles of a <UDIM> file, a single image clamps to its edge pixels. */
    const auto constant = [&](const std::string &name) {
      const Val v = input(name.c_str());
      if (!v.isConstant()) {
        Warn("kma_roommap " + name + " must not be connected: its value is used");
      }
      if (name.find("offset") != std::string::npos && v.c.x != 0.0f &&
          file.find("<UDIM>") == std::string::npos)
      {
        Warn("kma_roommap " + name + " needs a <UDIM> file: the image is clamped");
      }
      return v.c.x;
    };
    const int roomUdim = int(constant("room_offset"));
    const Val u = sum({{maskFront, third(comp(back, 0), 1.0f, 1.0f / 3.0f)},
                       {maskLeft, third(comp(wall, 2), -1.0f, 1.0f / 3.0f)},
                       {maskRight, third(comp(wall, 2), 1.0f, 2.0f / 3.0f)},
                       {floors, third(comp(flat, 0), 1.0f, 1.0f / 3.0f)}});
    const Val v = sum({{maskFront, third(comp(back, 1), 1.0f, 1.0f / 3.0f)},
                       {sides, third(comp(wall, 1), 1.0f, 1.0f / 3.0f)},
                       {maskCeil, third(comp(flat, 2), 1.0f, 2.0f / 3.0f)},
                       {maskFloor, third(comp(flat, 2), -1.0f, 1.0f / 3.0f)}});
    const Val color = lookup(Combine(add(u, c(float(roomUdim % 10))),
                                     add(v, c(float(roomUdim / 10))),
                                     c(0.0f)));
    Val result = Of(color.out, Kind::Vec3);
    /* Wall normals into the room, in the window frame. */
    Val normal = VMath(
        "multiply_add",
        vv,
        Math("subtract", maskFloor, maskCeil),
        VMath("multiply_add", uu, Math("subtract", maskLeft, maskRight), Scale(ww, maskFront)));

    /* Slices, back to front: sorted by depth (position z) at build time, like slices_sort.
     * shortcut: connected positions keep their order; sort them in the graph if one is animated. */
    std::vector<int> slices;
    bool sortable = true;
    for (int i = 1; i <= 4; ++i) {
      const std::string name = "slice" + std::to_string(i);
      if (constant(name) != 0.0f) {
        slices.push_back(i);
        sortable &= input((name + "_position").c_str()).isConstant();
      }
    }
    if (sortable) {
      std::stable_sort(slices.begin(), slices.end(), [&](const int a, const int b) {
        return input(("slice" + std::to_string(a) + "_position").c_str()).c.z >
               input(("slice" + std::to_string(b) + "_position").c_str()).c.z;
      });
    }
    /* packedmap_slice: the uv in the tile of a slice, 0..1 before the slice scale. */
    const auto sliceUV = [&](const Val &sliceScale, const Val &offset, const Val &depth) {
      const auto [origin0, ray0] = boxRay(roomScale, v3(0.0f, 0.0f, 0.0f), depth);
      const Val q = VMath("divide", VMath("add", hit(origin0, comp(ray0, 2)), offset), roomScale);
      return VMath("add",
                   VMath("divide", VMath("subtract", q, v3(0.5f, 0.5f, 0.5f)), sliceScale),
                   v3(0.5f, 0.5f, 0.0f));
    };
    const Val maskScale = VMath("multiply", roomScale, v3(0.997f, 0.997f, 1.0f));
    Val sliceColor = v3(0.0f, 0.0f, 0.0f), sliceAlpha = c(1.0f);
    for (const int i : slices) {
      const std::string name = "slice" + std::to_string(i);
      const Val position = input((name + "_position").c_str());
      const Val sliceScale = input((name + "_scale").c_str());
      const int udim = int(constant(name + "_offset"));
      const Val depth = Math("subtract", c(1.0f), comp(position, 2));
      const Val maskRay = boxRay(maskScale, roomOffset, depth).second;
      const Val mask = mul(less(comp(maskRay, 2), comp(maskRay, 0)),
                           less(comp(maskRay, 2), comp(maskRay, 1)));
      /* slice_shift of the slice position in the window, scaled by the slice and the room. */
      const Val half = VMath(
          "multiply_add", sliceScale, v3(0.5f, 0.5f, 0.0f), v3(0.5f, 0.5f, 0.0f));
      const Val offset = VMath(
          "multiply_add",
          VMath("multiply", half, VMath("multiply", lens, scale)),
          Combine(clampf(Math("multiply", comp(position, 0), c(-1.0f)), -1.0f, 1.0f),
                  clampf(Math("multiply", comp(position, 1), c(-1.0f)), -1.0f, 1.0f),
                  c(0.0f)),
          roomOffset);
      const Val t = Scale(sliceUV(sliceScale, offset, depth), c(1.0f / 3.0f));
      const Val inTile = mul(within(comp(t, 0), 1.0f / 6.0f, 1.0f / 6.0f - cut),
                             within(comp(t, 1), 1.0f / 6.0f, 1.0f / 6.0f - cut));
      /* The corner tiles from the bottom left, clockwise. */
      const float tileU = (i == 3 || i == 4) ? 2.0f / 3.0f : 0.0f;
      const float tileV = (i == 2 || i == 3) ? 2.0f / 3.0f : 0.0f;
      const Val slice = lookup(Combine(add(comp(t, 0), c(tileU + float(udim % 10))),
                                       add(comp(t, 1), c(tileV + float(udim / 10))),
                                       c(0.0f)));
      /* Associated alpha, over the slices behind it. */
      const Val weight = mul(inTile, mask);
      const Val keep = Math("multiply_add",
                            Math("minimum", Component(slice, 3), c(1.0f)),
                            Math("multiply", weight, c(-1.0f)),
                            c(1.0f));
      sliceColor = VMath(
          "multiply_add", sliceColor, keep, Scale(Of(slice.out, Kind::Vec3), weight));
      sliceAlpha = mul(sliceAlpha, keep);
      normal = VMath("multiply_add", normal, keep, Scale(ww, Math("subtract", c(1.0f), keep)));
    }
    if (!slices.empty()) {
      result = VMath("multiply_add", result, sliceAlpha, sliceColor);
    }

    if (output == "texcoord") {
      if (slices.empty()) {
        return v3(0.0f, 0.0f, 0.0f);
      }
      const Val t = sliceUV(roomScale, roomOffset, c(1.0f));
      return Scale(Combine(comp(t, 0), comp(t, 1), c(0.0f)), valid);
    }
    if (output == "normal") {
      return Scale(Mix(Kind::Vec3, input("mix_normal"), normal, input("surf_normal")), valid);
    }
    return Scale(Mix(Kind::Vec3, valid, input("fallback"), result), facing);
  }

  /* Hex tiling: MaterialX's hextiledimage and hextilednormalmap (as Karma runs them, VEX
   * mxstd.h) and Karma's own (kma_*_hextiling, Houdini's GLSL port hextiling.func, and the
   * triplanar node graphs of karmaNodeGraphs.json). An mx_hextile node gives the coordinates of
   * the 3 image lookups, a second one their blend weights from the looked up values. */
  template<typename InputFn>
  ccl_never_inline std::optional<Val> AtomicHextile(const std::string &category,
                                                    const mx::NodePtr &node,
                                                    const std::string &output,
                                                    const Kind kind,
                                                    const std::string &outType,
                                                    const InputFn &input,
                                                    bool &supported)
  {
    if (category == "hextiledimage" || category == "hextilednormalmap") {
      const Val file = input("file");
      if (file.str.empty()) {
        return input("default");
      }
      /* A missing file reads the default value at every lookup, as Karma's texture() calls
       * (mxstd.h): the image blends 3 equal values. */
      const bool missing = FileMissing(file.str);
      if (missing && category == "hextiledimage") {
        return input("default");
      }
      std::vector<std::pair<const char *, Val>> params = {
          {"Vector", VMath("multiply", input("texcoord"), input("tiling"))},
          {"Rotation", input("rotation")},
          {"Rotation Range", input("rotationrange")},
          {"Scale", input("scale")},
          {"Scale Range", input("scalerange")},
          {"Offset", input("offset")},
          {"Offset Range", input("offsetrange")},
          {"Falloff", input("falloff")}};
      if (category == "hextilednormalmap") {
        return MxHextiledNormal(params,
                                missing ? std::string() : file.str,
                                input("default"),
                                input("strength"),
                                input("flip_g").c.x != 0.0f,
                                input("normal"),
                                input("tangent"),
                                input("bitangent"));
      }
      params.push_back({"Falloff Contrast", input("falloffcontrast")});
      return MxHextiledImage(params, file, input("lumacoeffs"), kind);
    }

    const bool normalMap = category == "kma_normalmap_hextiling" ||
                           category == "kma_hextiled_triplanar_normal";
    const bool triplanar = TfStringStartsWith(category, "kma_hextiled_triplanar_");
    if (!normalMap && !triplanar && category != "kma_color_hextiling") {
      return std::nullopt;
    }
    KarmaHextileInputs in;
    in.file = input("file").str;
    if (in.file.empty()) {
      /* No texture: no color, the unchanged normal. */
      if (normalMap && output != "weights") {
        return Geometry("Normal");
      }
      Val zero;
      zero.kind = kind;
      zero.c.w = 1.0f; /* The default `out` is (0, 0, 0, 1). */
      return zero;
    }
    in.colorspace = input("sourceColorSpace").str;
    in.size = input("size");
    in.scale = input("scale");
    in.randScale = input("rand_scale");
    in.rot = input("rot");
    in.randRot = input("rand_rot");
    in.contrast = input("contrast");
    in.contrastFalloff = input("contrast_falloff");
    in.weightexp = input("weightexp");
    in.seed = input("seed");
    in.height = input("height");
    in.invert = input("invert");
    std::pair<Val, Val> result;
    if (triplanar) {
      result = KarmaTriplanar(in, input("position"), input("normal"), input("blend"), normalMap);
    }
    else {
      in.texcoord = input("texcoord");
      in.normal = input("normal");
      in.tangent = input("tangent");
      in.bitangent = input("bitangent");
      in.direction = input("direction");
      in.space = input("space").str;
      result = KarmaHextile(in, normalMap);
    }
    return output == "weights" ? result.second : result.first;
  }

  Val Dot(const Val &a, const Val &b)
  {
    return VMath("dot_product", a, b, Const(0.0f), true);
  }

  /* Rotation about an axis, counterclockwise (clockwise inverted). */
  Val Rotate(const Val &v, const Val &axis, const Val &angle, const bool invert)
  {
    ShaderNode *node = Create("vector_rotate");
    SetEnum(node, "rotate_type", "axis");
    SetBool(node, "invert", invert);
    Link(Cast(v, Kind::Vec3), In(node, "Vector"));
    Link(Cast(axis, Kind::Vec3), In(node, "Axis"));
    Link(Cast(angle, Kind::Float), In(node, "Angle"));
    return Of(Out(node, "Vector"), Kind::Vec3);
  }

  /* The normal bumped by a height in world units, as Karma's. */
  Val Bump(const Val &height, const Val &scale)
  {
    ShaderNode *bump = Create("bump");
    Link(Cast(height, Kind::Float), In(bump, "Height"));
    Link(Cast(scale, Kind::Float), In(bump, "Distance"));
    return Of(Out(bump, "Normal"), Kind::Vec3);
  }

  /* The frame in which Karma decodes tangent space normal maps. */
  const TangentFrame &UvFrame()
  {
    if (!_uvFrame) {
      _uvFrame = uv_tangent_frame(_graph);
    }
    return *_uvFrame;
  }

  Val TangentNormal(const Val &map, const Val &scale, const Val &t, const Val &b, const Val &n)
  {
    const auto value = [](const Val &v) {
      return v.out ? CCL_NS::Value(v.out) : CCL_NS::Value(make_float3(v.c.x, v.c.y, v.c.z));
    };
    return Of(
        tangent_normal_map(_graph,
                           value(map),
                           value(Combine(Component(scale, 0), Component(scale, 1), Const(1.0f))),
                           value(t),
                           value(b),
                           value(n)),
        Kind::Vec3);
  }

  /* The tangent of the UV map, along which normal maps are oriented. */
  Val UvTangent()
  {
    ShaderNode *node = Create("tangent");
    SetEnum(node, "direction_type", "uv_map");
    return Of(Out(node, "Tangent"), Kind::Vec3);
  }

  /* The bitangent of the UV map: cross(N, T) times the tangent sign (-1 on mirrored UVs), as
   * Cycles' Normal Map node builds it. Without the sign attribute (no UVs) the sign is 1. */
  Val UvBitangent(const Val &n, const Val &t)
  {
    ShaderNode *sign = Create("attribute");
    SetString(sign, "attribute", "tangent_sign");
    const Val negative = Math("less_than", Of(Out(sign, "Fac"), Kind::Float), Const(0.0f));
    return Scale(VMath("cross_product", n, t),
                 Math("multiply_add", negative, Const(-2.0f), Const(1.0f)));
  }

  /* Sum of 3 values weighted by the components of a vector. */
  Val WeightedSum(const Val &weights, const std::vector<Val> &v, const Kind kind)
  {
    return RowTimes({Component(weights, 0), Component(weights, 1), Component(weights, 2)},
                    Matrix(kind == Kind::Vec4 ? Kind::Mat4 : Kind::Mat3, v));
  }

  ShaderNode *Hextile(const bool karma, const std::vector<std::pair<const char *, Val>> &inputs)
  {
    ShaderNode *node = Create("mx_hextile");
    SetEnum(node, "mode", karma ? "karma" : "materialx");
    for (const auto &[name, v] : inputs) {
      Link(v, In(node, name));
    }
    return node;
  }

  /* The color and alpha of an image texture, as Karma reads them: the color with associated
   * alpha, straight files premultiplied per texel in linear space, also when the alpha is used
   * (which also changed the hex tile luminance weights). */
  Val ImageColor(ShaderNode *image)
  {
    SetEnum(image, "alpha_type", "auto_scene_linear");
    return WithAlpha(Of(Out(image, "Color"), Kind::Vec3), Of(Out(image, "Alpha"), Kind::Float));
  }

  /* The 3 lookups of a texture at the coordinates of an mx_hextile node, colors with alpha. */
  std::vector<Val> HextileLookups(ShaderNode *tiles,
                                  const std::string &file,
                                  const ustring colorspace)
  {
    std::vector<Val> c;
    for (const char *coord : {"Coord1", "Coord2", "Coord3"}) {
      ShaderNode *image = Create("image_texture");
      SetString(image, "filename", file);
      image->set(*image->type->find_input(ustring("colorspace")), colorspace);
      SetEnum(image, "extension", "periodic");
      _graph->connect(Out(tiles, coord), In(image, "Vector"));
      c.push_back(ImageColor(image));
    }
    return c;
  }

  /* MaterialX's hextiledimage: the colors blended by the luminance weights, the alpha (color4)
   * by the tile weights alone. */
  ccl_never_inline Val MxHextiledImage(std::vector<std::pair<const char *, Val>> params,
                                       const Val &file,
                                       const Val &lumacoeffs,
                                       const Kind kind)
  {
    ShaderNode *tiles = Hextile(false, params);
    const std::vector<Val> c = HextileLookups(
        tiles,
        file.str,
        file.colorspace.empty() ? u_colorspace_auto : ustring(CyclesColorSpace(file.colorspace)));
    params.push_back(
        {"Luminance",
         Combine(Dot(c[0], lumacoeffs), Dot(c[1], lumacoeffs), Dot(c[2], lumacoeffs))});
    const Val rgb = WeightedSum(
        Of(Out(Hextile(false, params), "Blend"), Kind::Vec3), c, Kind::Vec3);
    if (kind != Kind::Vec4) {
      return rgb;
    }
    /* Without Luminance, the first node's blend has the luminance weights 1. */
    const Val w = Of(Out(tiles, "Blend"), Kind::Vec3);
    Val alpha = Math("multiply", Component(w, 0), Component(c[0], 3));
    for (int i = 1; i < 3; i++) {
      alpha = Math("multiply_add", Component(w, i), Component(c[i], 3), alpha);
    }
    return WithAlpha(rgb, alpha);
  }

  /* MaterialX's hextilednormalmap: each lookup is a tangent space normal in the frame turned with
   * its coordinates, the normals are blended by their surface gradients (Mikkelsen 2020). Without
   * a file every lookup is the default texel. */
  ccl_never_inline Val MxHextiledNormal(const std::vector<std::pair<const char *, Val>> &params,
                                        const std::string &file,
                                        const Val &texel,
                                        const Val &strength,
                                        const bool flipG,
                                        const Val &normal,
                                        const Val &tangent,
                                        const Val &bitangent)
  {
    ShaderNode *tiles = Hextile(false, params);
    const std::vector<Val> c = file.empty() ? std::vector<Val>(3, texel) :
                                              HextileLookups(tiles, file, u_colorspace_data);
    const Val n = normal;
    const Val t = tangent.geomDefault ? UvTangent() : tangent;
    const Val b = !bitangent.geomDefault ? bitangent :
                  tangent.geomDefault    ? UvBitangent(n, t) :
                                           VMath("cross_product", n, t);
    const Val rotations = Of(Out(tiles, "Rotations"), Kind::Vec3);
    /* v - (v.a) a */
    const auto orthogonal = [&](const Val &v, const Val &a) {
      return VMath("multiply_add", a, Math("multiply", Dot(v, a), Const(-1.0f)), v);
    };
    /* VEX normalizes after the strength: only its sign matters. */
    const auto strengthen = [&](const Val &v) {
      return strength.isConstant() && strength.c.x > 0.0f ? v : Scale(v, strength);
    };
    std::vector<Val> gradients;
    for (int i = 0; i < 3; i++) {
      const Val m = VMath("multiply_add",
                          c[i],
                          Const(2.0f, flipG ? -2.0f : 2.0f, 2.0f),
                          Const(-1.0f, flipG ? 1.0f : -1.0f, -1.0f));
      /* vtransform by mx_axis_rotation_matrix(N, rotation) turns the frame clockwise. */
      const Val angle = Component(rotations, i);
      const Val ti = strengthen(Rotate(t, n, angle, true));
      const Val bi = strengthen(Rotate(b, n, angle, true));
      const Val tn = VMath("normalize", orthogonal(ti, n));
      const Val bn = VMath("normalize", orthogonal(orthogonal(bi, n), tn));
      const Val ni = VMath("normalize",
                           RowTimes({Component(m, 0), Component(m, 1), Component(m, 2)},
                                    Matrix(Kind::Mat3, {tn, bn, n})));
      /* (d n - ni) / max(|d|, 1e-8), d = n.ni */
      const Val d = Dot(n, ni);
      gradients.push_back(
          Scale(VMath("subtract", Scale(n, d), ni),
                Math("divide", Const(1.0f), Math("maximum", Math("absolute", d), Const(1e-8f)))));
    }
    /* The blend weights are normalized, MaterialX's clamp to 0..1 changes nothing. */
    const Val g = WeightedSum(Of(Out(tiles, "Blend"), Kind::Vec3), gradients, Kind::Vec3);
    return VMath("normalize", VMath("subtract", n, g));
  }

  /* Inputs of Karma's kma_color_hextiling and kma_normalmap_hextiling. */
  struct KarmaHextileInputs {
    std::string file, colorspace, space;
    Val texcoord, size, scale, randScale, rot, randRot, contrast, contrastFalloff, weightexp, seed;
    Val normal, tangent, bitangent, direction, height, invert;
  };

  /* Karma's hex tiling: its out and weights outputs. Its normal map blends linearly, without the
   * surface gradients of MaterialX's. */
  ccl_never_inline std::pair<Val, Val> KarmaHextile(const KarmaHextileInputs &in,
                                                    const bool normalMap)
  {
    const Val &dir = in.direction;
    const bool directed = !dir.isConstant() || dir.c.x != 0.0f || dir.c.y != 0.0f ||
                          dir.c.z != 0.0f;
    /* The shading frame of hextiling.func: the normal, and the tangent when one is connected (as
     * Karma renders it, Houdini's port negates it), else the UV tangent (screen derivatives of the
     * UVs there). */
    Val n, t;
    if (normalMap || directed) {
      n = in.normal.geomDefault ? in.normal : VMath("normalize", in.normal);
      t = in.tangent.geomDefault ? UvTangent() : VMath("normalize", in.tangent);
    }
    Val directionAngle = Const(0.0f);
    if (directed) {
      /* _mxstd_align_direction: the angle from the tangent to the direction in the frame,
       * negative towards minus the bitangent, whatever the handedness. shortcut: the frame
       * coordinates are dot products, exact for an orthonormal frame. */
      const Val b = !in.bitangent.geomDefault ? VMath("normalize", in.bitangent) :
                    in.tangent.geomDefault    ? UvBitangent(n, t) :
                                                VMath("cross_product", n, t);
      const Val angle = Math(
          "arccosine",
          Math("divide", Dot(dir, t), VMath("length", dir, Const(0.0f), Const(0.0f), true)));
      const Val below = Math("less_than", Dot(dir, b), Const(0.0f));
      directionAngle = Math(
          "multiply", angle, Math("multiply_add", below, Const(-2.0f), Const(1.0f)));
    }
    std::vector<std::pair<const char *, Val>> params = {
        {"Vector", VMath("divide", in.texcoord, Cast(in.size, Kind::Vec3))},
        {"Rotation", in.rot},
        {"Rand Rotation", in.randRot},
        {"Scale", in.scale},
        {"Rand Scale", in.randScale},
        {"Seed", in.seed},
        {"Direction Angle", directionAngle},
        {"Falloff", in.contrast},
        {"Falloff Contrast", in.contrastFalloff},
        {"Exponent", in.weightexp}};
    ShaderNode *tiles = Hextile(true, params);
    const std::string &cs = in.colorspace;
    const ustring colorspace = normalMap                  ? u_colorspace_data :
                               cs.empty() || cs == "auto" ? u_colorspace_auto :
                                                            ustring(CyclesColorSpace(cs));
    const std::vector<Val> c = HextileLookups(tiles, in.file, colorspace);
    std::vector<Val> values = c, luminance;
    if (!normalMap) {
      for (const Val &ci : c) {
        luminance.push_back(Dot(ci, Const(0.299f, 0.587f, 0.114f)));
      }
    }
    else {
      const bool object = in.space == "object";
      /* T = normalize(t - (t.n) n), B = normalize(n x t), both flipped by invert. */
      const Val sign = Math("multiply_add", in.invert, Const(-2.0f), Const(1.0f));
      const Val tx = Scale(
          VMath("normalize",
                VMath("multiply_add", n, Math("multiply", Dot(t, n), Const(-1.0f)), t)),
          sign);
      const Val bx = Scale(VMath("normalize", VMath("cross_product", n, t)), sign);
      const Val rotations = Of(Out(tiles, "Rotations"), Kind::Vec3);
      for (int i = 0; i < 3; i++) {
        const Val v = VMath("multiply_add", c[i], Const(2.0f), Const(-1.0f));
        Val d;
        if (object) {
          d = Transform(VMath("normalize", v), "normal", "object", "world");
        }
        else {
          /* The map turns with its coordinates (counterclockwise by minus the rotation). */
          const Val r = Rotate(v, Const(0.0f, 0.0f, 1.0f), Component(rotations, i), true);
          d = VMath("normalize",
                    RowTimes({Component(r, 0), Component(r, 1), Component(r, 2)},
                             Matrix(Kind::Mat3, {tx, bx, n})));
        }
        /* Not normalized: the height is a strength. */
        values[i] = Mix(Kind::Vec3, in.height, n, d);
        const Val dd = Dot(values[i], values[i]);
        luminance.push_back(Math("sqrt", Math("divide", dd, Math("add", dd, Const(1.0f)))));
      }
    }
    params.push_back({"Luminance", Combine(luminance[0], luminance[1], luminance[2])});
    ShaderNode *blend = Hextile(true, params);
    return {WeightedSum(
                Of(Out(blend, "Blend"), Kind::Vec3), values, normalMap ? Kind::Vec3 : Kind::Vec4),
            Of(Out(blend, "Hex Weights"), Kind::Vec3)};
  }

  /* Karma's triplanar hex tiling, as its node graphs NG_kma_hextiled_triplanar_color/normal in
   * karmaNodeGraphs.json: 3 planar hex tilings of the object position, blended by the object
   * normal. */
  ccl_never_inline std::pair<Val, Val> KarmaTriplanar(KarmaHextileInputs in,
                                                      const Val &position,
                                                      const Val &normal,
                                                      const Val &blend,
                                                      const bool normalMap)
  {
    const Val n = VMath("normalize", normal);
    const Val one = Const(1.0f, 1.0f, 1.0f);
    const Val a = VMath("absolute", n);
    Val bw = VMath("power",
                   VMath("divide", a, Dot(a, one)),
                   Math("divide",
                        Const(1.0f),
                        Math("minimum", Math("maximum", blend, Const(0.02f)), Const(1.0f))));
    bw = VMath("divide", bw, Dot(bw, one));
    const Val px = Component(position, 0), py = Component(position, 1),
              pz = Component(position, 2);
    const auto flip = [&](const Val &x) { return Math("subtract", Const(1.0f), x); };
    const Val planes[3] = {Combine(pz, flip(py), Const(0.0f)),
                           Combine(px, flip(pz), Const(0.0f)),
                           Combine(px, py, Const(0.0f))};
    /* kma_deriv_2d_vector(P, plane): dP along the first plane coordinate, which the graph signs
     * by the side the normal faces, so the sign cancels. In closed form: the tangent of the
     * surface (its true normal, not the shading one) at a constant second coordinate. shortcut:
     * the true normal in object space, like the position and normal inputs' defaults. */
    const Val ng = Transform(Geometry("True Normal"), "normal", "world", "object");
    const Val tangents[3] = {VMath("cross_product", ng, Const(0.0f, 1.0f, 0.0f)),
                             VMath("cross_product", ng, Const(0.0f, 0.0f, 1.0f)),
                             VMath("cross_product", Const(0.0f, 1.0f, 0.0f), ng)};
    in.direction = Const(0.0f, 0.0f, 0.0f);
    in.space = "tangent";
    std::vector<Val> outs, weights;
    for (int k = 0; k < 3; k++) {
      in.texcoord = planes[k];
      Val side;
      if (normalMap) {
        /* Each plane's normal faces its axis, its result is turned back. */
        side = Math("multiply_add",
                    Math("greater_than", Component(n, k), Const(0.0f)),
                    Const(2.0f),
                    Const(-1.0f));
        in.normal = Scale(n, side);
        in.tangent = VMath("normalize", tangents[k]);
      }
      const auto [out, w] = KarmaHextile(in, normalMap);
      outs.push_back(normalMap ? Scale(out, side) : out);
      weights.push_back(w);
    }
    Val out = WeightedSum(bw, outs, normalMap ? Kind::Vec3 : Kind::Vec4);
    if (normalMap) {
      out = Transform(out, "vector", "object", "world");
    }
    return {out, WeightedSum(bw, weights, Kind::Vec3)};
  }

  Val MapRange(const Val &in,
               const Val &low,
               const Val &high,
               const Val &outLow,
               const Val &outHigh,
               const bool smooth)
  {
    ShaderNode *node = Create("map_range");
    SetEnum(node, "range_type", smooth ? "smoothstep" : "linear");
    SetBool(node, "clamp", smooth);
    Link(Cast(in, Kind::Float), In(node, "Value"));
    Link(Cast(low, Kind::Float), In(node, "From Min"));
    Link(Cast(high, Kind::Float), In(node, "From Max"));
    Link(Cast(outLow, Kind::Float), In(node, "To Min"));
    Link(Cast(outHigh, Kind::Float), In(node, "To Max"));
    return Of(Out(node, "Result"), Kind::Float);
  }

  Val VectorMapRange(const Val &in,
                     const Val &low,
                     const Val &high,
                     const Val &outLow,
                     const Val &outHigh,
                     const bool smooth)
  {
    ShaderNode *node = Create("vector_map_range");
    SetEnum(node, "range_type", smooth ? "smoothstep" : "linear");
    SetBool(node, "use_clamp", smooth);
    Link(Cast(in, Kind::Vec3), In(node, "Vector"));
    Link(Cast(low, Kind::Vec3), In(node, "From_Min_FLOAT3"));
    Link(Cast(high, Kind::Vec3), In(node, "From_Max_FLOAT3"));
    Link(Cast(outLow, Kind::Vec3), In(node, "To_Min_FLOAT3"));
    Link(Cast(outHigh, Kind::Vec3), In(node, "To_Max_FLOAT3"));
    return Of(Out(node, "Vector"), Kind::Vec3);
  }

  Val Blend(const char *type, const Val &fac, const Val &bg, const Val &fg)
  {
    ShaderNode *node = Create("mix_color");
    SetEnum(node, "blend_type", type);
    Link(Cast(fac, Kind::Float), In(node, "Factor"));
    Link(Cast(bg, Kind::Vec3), In(node, "A"));
    Link(Cast(fg, Kind::Vec3), In(node, "B"));
    return Of(Out(node, "Result"), Kind::Vec3);
  }

  static std::string CyclesColorSpace(const std::string &colorspace)
  {
    if (colorspace == "srgb_texture") {
      return u_colorspace_srgb.string();
    }
    /* The interop IDs are aliases in Houdini's configurations, other configurations (ACES 1.x,
     * older OpenColorIO 2) may not have them. */
    if (colorspace == "srgb_displayp3") {
      /* By its interop ID: __builtin_srgb has the Rec.709 primaries, but the right curve. */
      const bool p3 = ColorSpaceManager::colorspace_exists("srgb_p3d65_scene");
      return p3 ? "srgb_p3d65_scene" : u_colorspace_srgb.string();
    }
    if (colorspace == "lin_rec709" || colorspace == "lin_srgb") {
      /* No-op in Rec.709 configs, a matrix in others. Not scene_linear_srgb, which is the sRGB
       * curve. */
      return u_colorspace_rec709.string();
    }
    if (colorspace == "raw") {
      return u_colorspace_data.string();
    }
    if (colorspace == "acescg" || colorspace == "lin_ap1") {
      return "ACEScg";
    }
    /* MaterialX's pure gamma curves on Rec.709, by their interop IDs (aliases in Houdini's
     * configurations); OpenColorIO knows no "gamma22". */
    if (colorspace == "gamma18" || colorspace == "gamma22" || colorspace == "gamma24") {
      return "g" + colorspace.substr(5) + "_rec709";
    }
    /* Other names are looked up in the OpenColorIO configuration. */
    return colorspace;
  }

  /* Whether a texture file is missing (warned when named). Not checked: Houdini's op: paths and
   * other schemes (not a drive letter). */
  bool FileMissing(const std::string &file)
  {
    const size_t colon = file.find(':');
    if ((colon != std::string::npos && colon != 1) || path_exists(ResolvePackagedFile(file))) {
      return false;
    }
    if (!file.empty()) {
      Warn("image file \"" + file + "\" not found: the default value of the image");
    }
    return true;
  }

  template<typename InputFn>
  Val Image(const InputFn &input, const Kind kind, const std::string &outType)
  {
    const Val file = input("file");
    /* UDIM tiles clamp to their edges whatever the address mode, like Karma: the other modes
     * blend the opposite edge of the tile, or black, into the tile borders. */
    const bool udim = file.str.find("<UDIM>") != std::string::npos ||
                      file.str.find("<UVTILE>") != std::string::npos;
    const std::string uaddress = udim ? "clamp" : input("uaddressmode").str;
    const std::string vaddress = udim ? "clamp" : input("vaddressmode").str;
    const std::string filter = input("filtertype").str;
    const Val texcoord = input("texcoord");
    /* A missing file reads the default value, as in Karma, instead of Cycles' magenta. Not
     * checked: UDIM patterns. */
    if (!udim && FileMissing(file.str)) {
      return input("default");
    }
    ShaderNode *image = Create("image_texture");
    SetString(image, "filename", file.str);
    /* MaterialX only color manages color images. Without a color space, detect it from the file
     * like Karma does (8 bit images are sRGB). */
    const bool isColor = outType.rfind("color", 0) == 0;
    const SocketType *colorspace = image->type->find_input(ustring("colorspace"));
    image->set(*colorspace,
               !isColor                ? u_colorspace_data :
               file.colorspace.empty() ? u_colorspace_auto :
                                         ustring(CyclesColorSpace(file.colorspace)));
    /* constant (black outside 0..1) clamps and masks below: Cycles' black extension also blends
     * black into the outer half texel inside 0..1, Karma does not. */
    const auto extension = [](const std::string &address) {
      return address == "clamp" || address == "constant" ? "clamp" :
             address == "mirror"                         ? "mirror" :
                                                           "periodic";
    };
    SetEnum(image, "extension", extension(uaddress));
    SetEnum(image, "extension_t", extension(vaddress));
    SetEnum(image,
            "interpolation",
            filter == "closest" ? "closest" :
            filter == "cubic"   ? "cubic" :
                                  "linear");
    Link(texcoord, In(image, "Vector"));
    Val color = ImageColor(image);
    if (uaddress == "constant" || vaddress == "constant") {
      /* 1 where |u - 0.5| <= 0.5 (and |v - 0.5| <= 0.5) for the constant axes, else 0. */
      const auto inside = [&](const int i, const std::string &address) {
        return address != "constant" ?
                   Const(1.0f) :
                   Math("compare", Component(texcoord, i), Const(0.5f), Const(0.5f));
      };
      color = Mul(Kind::Vec4,
                  color,
                  Math("multiply", inside(0, uaddress), inside(1, vaddress)));
    }
    switch (kind) {
      case Kind::Float:
        return Component(color, 0);
      case Kind::Vec4:
        return color;
      default:
        return Of(color.out, Kind::Vec3);
    }
  }

  template<typename InputFn>
  Val Closure(const std::string &category,
              const std::string &outType,
              const InputFn &input,
              bool &supported)
  {
    if (category == "oren_nayar_diffuse_bsdf" || category == "burley_diffuse_bsdf") {
      ShaderNode *bsdf = Create("diffuse_bsdf");
      Link(Mul(Kind::Vec3, input("color"), input("weight")), In(bsdf, "Color"));
      Link(input("roughness"), In(bsdf, "Roughness"));
      LinkGeom(input("normal"), In(bsdf, "Normal"));
      /* MaterialX's Oren-Nayar compensates only when asked (default off; Karma does the same). */
      if (category == "oren_nayar_diffuse_bsdf") {
        SetBool(bsdf, "energy_compensation", input("energy_compensation").c.x != 0.0f);
      }
      return WithThroughput(Of(Out(bsdf, "BSDF"), Kind::Closure), Const(0.0f));
    }
    if (category == "translucent_bsdf") {
      ShaderNode *bsdf = Create("translucent_bsdf");
      Link(Mul(Kind::Vec3, input("color"), input("weight")), In(bsdf, "Color"));
      LinkGeom(input("normal"), In(bsdf, "Normal"));
      return WithThroughput(Of(Out(bsdf, "BSDF"), Kind::Closure), Const(0.0f));
    }
    const auto linkAnisotropy = [&](ShaderNode *bsdf) {
      const Val alpha = input("roughness");
      LinkAnisotropy(alpha, bsdf);
      Link(AnisotropyTangent(input("tangent"), !IsIsotropic(alpha)), In(bsdf, "Tangent"));
    };
    /* Thin film, in nanometers in MaterialX and Cycles. */
    const auto linkThinFilm = [&](ShaderNode *bsdf) {
      Link(input("thinfilm_thickness"), In(bsdf, "Thin Film Thickness"));
      Link(input("thinfilm_ior"), In(bsdf, "Thin Film IOR"));
    };
    /* MaterialX 1.39 bool on the reflection lobe; Cycles' probability 1 always retroreflects.
     * The refraction never retroreflects, in both. */
    const auto linkRetroreflective = [&](ShaderNode *bsdf) {
      Link(input("retroreflective"), In(bsdf, "Retroreflectivity"));
    };
    const auto warnThinFilmT = [&](const std::string &mode) {
      if (!IsZero(input("thinfilm_thickness"))) {
        Warn(category + (mode == "T" ? " thin film on transmission only is not supported: ignored" :
                                       " thin film on the transmission is not supported: only the "
                                       "reflection has it"));
      }
    };
    if (category == "dielectric_bsdf") {
      const std::string mode = input("scatter_mode").str;
      /* R lets through 1 - its albedo, without the tint, as MaterialX. T and RT none: their
       * refraction is the light that would reach the base, and Karma ignores a base under them
       * (mxpbr_dielectric in $HFS/houdini/vex/include/mxpbr.h). */
      const auto layered = [&](Val closure) {
        closure = WithThroughput(
            closure,
            mode == "R" ? Transmitted(input("weight"),
                                      GgxAlbedo(input("normal"),
                                                input("roughness"),
                                                IorToF0(input("ior")),
                                                Const(1.0f))) :
                          Const(0.0f));
        closure.fresnelR = mode == "R";
        closure.fresnelT = mode == "T";
        closure.fresnel = {input("ior"), input("normal")};
        return closure;
      };
      if (mode == "R") {
        /* Fresnel weighted reflection: a Principled BSDF without diffuse. */
        ShaderNode *bsdf = Create("principled_bsdf");
        Link(Const(0.0f, 0.0f, 0.0f), In(bsdf, "Base Color"));
        Link(input("tint"), In(bsdf, "Specular Tint"));
        Link(input("ior"), In(bsdf, "IOR"));
        Link(RoughnessFromAlpha(input("roughness")), In(bsdf, "Roughness"));
        linkAnisotropy(bsdf);
        LinkGeom(input("normal"), In(bsdf, "Normal"));
        linkThinFilm(bsdf);
        linkRetroreflective(bsdf);
        return layered(Weighted(Of(Out(bsdf, "BSDF"), Kind::Closure), input("weight")));
      }
      if (mode == "T") {
        /* Not the Glass BSDF, which also reflects (double reflection under an R layer). */
        warnThinFilmT(mode);
        return layered(Refraction(Mul(Kind::Vec3, input("tint"), input("weight")),
                                  input("ior"),
                                  input("roughness"),
                                  input("normal"),
                                  _thin));
      }
      if (_thin) {
        /* Cycles' thin glass: the Principled BSDF's thin wall transmission. */
        ShaderNode *bsdf = Create("principled_bsdf");
        Link(input("tint"), In(bsdf, "Base Color"));
        Link(input("tint"), In(bsdf, "Specular Tint"));
        Link(input("ior"), In(bsdf, "IOR"));
        Link(RoughnessFromAlpha(input("roughness")), In(bsdf, "Roughness"));
        linkAnisotropy(bsdf);
        Link(Const(1.0f), In(bsdf, "Transmission Weight"));
        Link(Const(1.0f), In(bsdf, "Thin Wall"));
        LinkGeom(input("normal"), In(bsdf, "Normal"));
        linkThinFilm(bsdf);
        linkRetroreflective(bsdf);
        return layered(Weighted(Of(Out(bsdf, "BSDF"), Kind::Closure), input("weight")));
      }
      const Val ior = input("ior");
      ShaderNode *bsdf = Create("glass_bsdf");
      Link(Mul(Kind::Vec3, input("tint"), input("weight")), In(bsdf, "Color"));
      Link(ior, In(bsdf, "IOR"));
      Link(RefractionRoughness(ior, input("roughness")), In(bsdf, "Roughness"));
      linkAnisotropy(bsdf);
      LinkGeom(input("normal"), In(bsdf, "Normal"));
      linkThinFilm(bsdf);
      linkRetroreflective(bsdf);
      return layered(Of(Out(bsdf, "BSDF"), Kind::Closure));
    }
    if (category == "conductor_bsdf" || category == "generalized_schlick_bsdf") {
      const bool conductor = category == "conductor_bsdf";
      const std::string mode = conductor ? std::string("R") : input("scatter_mode").str;
      /* A conductor is opaque, generalized_schlick R lets through 1 - its average albedo, T and
       * RT none (as dielectric_bsdf). */
      const auto layered = [&](Val closure) {
        const bool r = !conductor && mode == "R";
        closure = WithThroughput(
            closure,
            r ? Transmitted(input("weight"),
                            GgxAlbedo(input("normal"),
                                      input("roughness"),
                                      Average(input("color0")),
                                      Average(input("color90")))) :
                Const(0.0f));
        closure.fresnelR = r;
        closure.fresnelT = mode == "T";
        closure.fresnel = {input("color0"), input("normal")};
        return closure;
      };
      Val reflection;
      if (mode != "T") {
        ShaderNode *bsdf = Create("metallic_bsdf");
        if (conductor) {
          SetEnum(bsdf, "fresnel_type", "physical_conductor");
          Link(input("ior"), In(bsdf, "IOR"));
          Link(input("extinction"), In(bsdf, "Extinction"));
        }
        else {
          SetEnum(bsdf, "fresnel_type", "f82");
          Link(input("color0"), In(bsdf, "Base Color"));
          /* F82 tint. color90 and exponent (Schlick F90) have no equivalent. */
          Link(input("color82"), In(bsdf, "Edge Tint"));
        }
        Link(RoughnessFromAlpha(input("roughness")), In(bsdf, "Roughness"));
        linkAnisotropy(bsdf);
        LinkGeom(input("normal"), In(bsdf, "Normal"));
        linkThinFilm(bsdf);
        linkRetroreflective(bsdf);
        reflection = Weighted(Of(Out(bsdf, "BSDF"), Kind::Closure), input("weight"));
      }
      if (mode != "T" && mode != "RT") {
        return layered(reflection);
      }
      warnThinFilmT(mode);
      /* MaterialX refracts untinted, with the IOR of the average color0 (mx_f0_to_ior). */
      const Val f0 = Math(
          "minimum", Math("maximum", Average(input("color0")), Const(0.01f)), Const(0.99f));
      const Val f0Sqrt = Math("sqrt", f0);
      const Val ior = Math(
          "divide", Math("add", Const(1.0f), f0Sqrt), Math("subtract", Const(1.0f), f0Sqrt));
      return layered(AddClosures(
          reflection, Refraction(input("weight"), ior, input("roughness"), input("normal"), _thin)));
    }
    if (category == "sheen_bsdf") {
      if (input("mode").str != "zeltner") {
        /* conty_kulla (the default) as Karma's mxpbr_sheen: a diffuse BSDF of the color weighted
         * by the Imageworks sheen albedo, over the base weighted by 1 - that albedo. mxpbr.h
         * writes clr * 2 * diffuse(), but Karma renders it at half of that against Cycles'
         * Diffuse BSDF (MaterialX TestSuite sheen tiles: 2.04x and 2.16x with the 2). */
        const Val albedo = Math("multiply",
                                Cast(input("weight"), Kind::Float),
                                ImageworksSheenAlbedo(input("normal"), input("roughness")));
        ShaderNode *bsdf = Create("diffuse_bsdf");
        Link(Scale(input("color"), albedo), In(bsdf, "Color"));
        LinkGeom(input("normal"), In(bsdf, "Normal"));
        return WithThroughput(Of(Out(bsdf, "BSDF"), Kind::Closure),
                              Math("subtract", Const(1.0f), albedo));
      }
      ShaderNode *bsdf = Create("sheen_bsdf");
      SetEnum(bsdf, "distribution", "microfiber");
      Link(Mul(Kind::Vec3, input("color"), input("weight")), In(bsdf, "Color"));
      Link(input("roughness"), In(bsdf, "Roughness"));
      LinkGeom(input("normal"), In(bsdf, "Normal"));
      /* Without the color, as MaterialX. */
      return WithThroughput(
          Of(Out(bsdf, "BSDF"), Kind::Closure),
          Transmitted(input("weight"), SheenAlbedo(input("normal"), input("roughness"))));
    }
    if (category == "subsurface_bsdf") {
      ShaderNode *bssrdf = Create("subsurface_scattering");
      SetEnum(bssrdf, "method", "random_walk");
      Link(Mul(Kind::Vec3, input("color"), input("weight")), In(bssrdf, "Color"));
      Link(input("radius"), In(bssrdf, "Radius"));
      Link(Const(1.0f), In(bssrdf, "Scale"));
      Link(input("anisotropy"), In(bssrdf, "Anisotropy"));
      LinkGeom(input("normal"), In(bssrdf, "Normal"));
      return WithThroughput(Of(Out(bssrdf, "BSSRDF"), Kind::Closure), Const(0.0f));
    }
    if (category == "chiang_hair_bsdf") {
      ShaderNode *bsdf = Create("principled_hair_bsdf");
      SetEnum(bsdf, "model", "Chiang");
      SetEnum(bsdf, "parametrization", "Absorption coefficient");
      Link(input("absorption_coefficient"), In(bsdf, "Absorption Coefficient"));
      Link(input("ior"), In(bsdf, "IOR"));
      /* Cuticle angle 0..1 is -90..90 degrees, Cycles' Offset in radians. */
      Link(Math("multiply_add", input("cuticle_angle"), Const(M_PI_F), Const(-M_PI_2_F)),
           In(bsdf, "Offset"));
      /* shortcut: Cycles derives the TT and TRT roughness from R with the default scales, so
       * roughness_TT and roughness_TRT are ignored. */
      const Val roughness = input("roughness_R");
      if (roughness.hairRoughness) {
        Link(Component(roughness, 0), In(bsdf, "Roughness"));
        Link(Component(roughness, 1), In(bsdf, "Radial Roughness"));
      }
      else if (roughness.isConstant()) {
        Link(Const(HairRoughness(roughness.c.x, false)), In(bsdf, "Roughness"));
        Link(Const(HairRoughness(roughness.c.y, true)), In(bsdf, "Radial Roughness"));
      }
      else {
        Warn("chiang_hair_bsdf roughness_R not from chiang_hair_roughness or constant: ignored");
      }
      /* shortcut: Cycles has no lobe tints, their average weights the whole BSDF. */
      const Val closure = Of(Out(bsdf, "BSDF"), Kind::Closure);
      Val tint = Const(0.0f);
      bool white = true;
      for (const char *name : {"tint_R", "tint_TT", "tint_TRT"}) {
        const Val t = input(name);
        white &= t.isConstant() && t.c.x == 1.0f && t.c.y == 1.0f && t.c.z == 1.0f;
        tint = Math("multiply_add", Average(t), Const(1.0f / 3.0f), tint);
      }
      return WithThroughput(white ? closure : Weighted(closure, tint), Const(0.0f));
    }
    if (category == "uniform_edf") {
      ShaderNode *emission = Create("emission");
      Link(input("color"), In(emission, "Color"));
      Link(Const(1.0f), In(emission, "Strength"));
      return Of(Out(emission, "Emission"), Kind::Closure);
    }
    if (category == "conical_edf") {
      /* Only MDL defines it, as a spot EDF whose spread is the full apex angle (pi is the
       * hemisphere): the angles are halved. shortcut: MDL's falloff is unfinished ("TODO: refine
       * exact math"), this one is a smoothstep from the inner to the outer cone as the MaterialX
       * specification describes; revisit when a renderer defines it. */
      const Val inner = input("inner_angle"), outer = input("outer_angle");
      const auto cosHalf = [&](const Val &degrees) {
        return Math("cosine", Math("multiply", degrees, Const(M_PI_F / 360.0f)));
      };
      const Val cosTheta = VMath(
          "dot_product", input("normal"), Geometry("Incoming"), Const(0.0f), true);
      /* Without falloff (outer_angle <= inner_angle), the inner cone emits fully. */
      Val strength = Math("greater_than", cosTheta, cosHalf(inner));
      if (!inner.isConstant() || !outer.isConstant() || outer.c.x > inner.c.x) {
        const Val falloff = MapRange(
            cosTheta, cosHalf(outer), cosHalf(inner), Const(0.0f), Const(1.0f), true);
        strength = inner.isConstant() && outer.isConstant() ?
                       falloff :
                       Mix(Kind::Float, Math("greater_than", outer, inner), strength, falloff);
      }
      ShaderNode *emission = Create("emission");
      Link(input("color"), In(emission, "Color"));
      Link(strength, In(emission, "Strength"));
      return Of(Out(emission, "Emission"), Kind::Closure);
    }
    if (category == "measured_edf") {
      /* The IES node reads the profile with its nadir along -Z: in the frame of the normal and
       * tangent, with the normal to -Z: the right-handed frame (T, T x N, -N) of a Cycles light,
       * with the tangent made orthogonal to the normal. */
      const auto dot = [&](const Val &a, const Val &b) {
        return VMath("dot_product", a, b, Const(0.0f), true);
      };
      const std::string file = ResolvePackagedFile(input("file").str);
      ShaderNode *emission = Create("emission");
      Link(input("color"), In(emission, "Color"));
      /* Cycles' profiles are in radiometric units, MDL's are normalized by their peak, so that
       * color is the radiance of the peak, as uniform_edf's color. */
      PeakIES profile;
      std::string content;
      if (!path_read_text(file, content) || !profile.load(content) || profile.peak() <= 0.0f) {
        /* An IES node without a profile reads 100 in the kernel: emit uniformly instead. */
        Warn("measured_edf cannot read the IES file \"" + file + "\", it emits uniformly");
        Link(Const(1.0f), In(emission, "Strength"));
        return Of(Out(emission, "Emission"), Kind::Closure);
      }
      const Val normal = input("normal"), incoming = Geometry("Incoming");
      const Val raw = Geometry("Tangent");
      const Val tangent = VMath("normalize",
                                VMath("subtract", raw, VMath("project", raw, normal)));
      ShaderNode *ies = Create("ies_light");
      SetString(ies, "filename", file);
      Link(Combine(dot(incoming, tangent),
                   dot(incoming, VMath("cross_product", tangent, normal)),
                   Math("multiply", dot(incoming, normal), Const(-1.0f))),
           In(ies, "Vector"));
      Link(Const(1.0f / profile.peak()), In(ies, "Strength"));
      Link(Of(Out(ies, "Fac"), Kind::Float), In(emission, "Strength"));
      return Of(Out(emission, "Emission"), Kind::Closure);
    }
    if (category == "generalized_schlick_edf") {
      /* Facing with blend 0.5 is 1 - |N.I|, MaterialX's Schlick factor before the exponent. */
      ShaderNode *facing = Create("layer_weight");
      const Val f = Math("power", Of(Out(facing, "Facing"), Kind::Float), input("exponent"));
      return TintEmission(input("base"), Mix(Kind::Vec3, f, input("color0"), input("color90")));
    }
    /* Volumes: MaterialX's VDFs are coefficients per unit length, like Cycles' Volume
     * Coefficients node; the volume's EDF is volume emission. */
    if (category == "anisotropic_vdf" || category == "absorption_vdf") {
      ShaderNode *volume = Create("volume_coefficients");
      Link(input("absorption"), In(volume, "Absorption Coefficients"));
      if (category == "anisotropic_vdf") {
        Link(input("scattering"), In(volume, "Scatter Coefficients"));
        Link(input("anisotropy"), In(volume, "Anisotropy"));
      }
      else {
        Link(Const(0.0f, 0.0f, 0.0f), In(volume, "Scatter Coefficients"));
      }
      Link(Const(0.0f, 0.0f, 0.0f), In(volume, "Emission Coefficients"));
      return Of(Out(volume, "Volume"), Kind::Closure);
    }
    if (category == "volume") {
      return AddClosures(input("vdf"), input("edf"));
    }
    if (category == "kma_volume" || category == "kma_whitewater") {
      /* Karma Volume: anisotropic_vdf and uniform_edf in one, coefficients per unit length as
       * Cycles' Volume Coefficients. Secondary Mix blends a second Henyey-Greenstein phase
       * linearly: two closures of the same coefficients, mixed. */
      const auto vdf = [&](const Val &anisotropy) {
        ShaderNode *volume = Create("volume_coefficients");
        Link(input("absorption"), In(volume, "Absorption Coefficients"));
        Link(input("scattering"), In(volume, "Scatter Coefficients"));
        Link(input("emission"), In(volume, "Emission Coefficients"));
        Link(anisotropy, In(volume, "Anisotropy"));
        return Of(Out(volume, "Volume"), Kind::Closure);
      };
      /* Karma Whitewater: the same volume, without emission, plus a microfacet reflection about
       * `gradient` that Cycles volumes have no closure for. */
      if (category == "kma_whitewater") {
        const Val reflect = input("reflectcolor");
        if (!reflect.isConstant() || reflect.c.x != 0.0f || reflect.c.y != 0.0f ||
            reflect.c.z != 0.0f)
        {
          Warn("kma_whitewater reflection is not supported: ignored");
        }
        return vdf(input("anisotropy"));
      }
      const Val extinction = input("extinctionmodifier"), contribution = input(
                                                               "contributionmodifier");
      if (!extinction.isConstant() || extinction.c.x != 0.0f || !contribution.isConstant() ||
          contribution.c.x != 1.0f)
      {
        Warn("kma_volume extinction and contribution modifiers are not supported: ignored");
      }
      const Val primary = vdf(input("anisotropy"));
      const Val secondary = input("secondarymix");
      if (secondary.isConstant() && secondary.c.x <= 0.0f) {
        return primary;
      }
      ShaderNode *mix = Create("mix_closure");
      Link(secondary, In(mix, "Fac"));
      Link(primary, In(mix, "Closure1"));
      Link(vdf(input("secondaryanisotropy")), In(mix, "Closure2"));
      return Of(Out(mix, "Closure"), Kind::Closure);
    }
    if (category == "volumematerial") {
      return input("volumeshader");
    }
    /* Inside material node graphs (LamaSurface): the back surface on back faces, like
     * thin_surface. Presence is in each side's surface opacity. A back surface without a BSDF
     * (materialBack not connected) uses the front on both sides, as Karma and RenderMan do, and
     * the back on both sides without a front surface (materialFront not connected). */
    if (category == "surfacematerial") {
      const Val front = input("surfaceshader"), back = input("backsurfaceshader");
      if (back.kind == Kind::None || !back.out || _emptySurfaces.count(back.out)) {
        return front;
      }
      if (front.kind == Kind::None || !front.out) {
        return back;
      }
      return Mix(Kind::Closure, Of(Out(Create("geometry"), "Backfacing"), Kind::Float), front,
                 back);
    }
    if (category == "layer") {
      /* MaterialX's GLSL layer: the base is weighted by the throughput of the top. A reflection
       * over the transmission of the same Fresnel interface adds, the transmission already
       * carries 1 - Fresnel. */
      const Val top = input("top"), base = input("base");
      const Val throughput = Throughput(top);
      return WithThroughput(
          AddClosures(top,
                      top.fresnelR && base.fresnelT && SameInterface(top, base) ?
                          base :
                          Weighted(base, throughput)),
          Math("multiply", throughput, Throughput(base)));
    }
    if (category == "add") {
      const Val a = input("in1"), b = input("in2");
      if (outType != "BSDF") {
        return AddClosures(a, b);
      }
      return WithThroughput(
          AddClosures(a, b),
          Math("maximum",
               Math("subtract", Math("add", Throughput(a), Throughput(b)), Const(1.0f)),
               Const(0.0f)));
    }
    if (category == "mix") {
      const Val bg = input("bg"), fg = input("fg");
      const Val mixed = Mix(Kind::Closure, input("mix"), bg, fg);
      return outType != "BSDF" ?
                 mixed :
                 WithThroughput(mixed,
                                Mix(Kind::Float, input("mix"), Throughput(bg), Throughput(fg)));
    }
    if (category == "multiply") {
      if (outType == "EDF") {
        return TintEmission(input("in1"), input("in2"));
      }
      /* Each channel clamped as MaterialX's GLSL, so the throughput stays in 0..1. */
      const Val in2 = input("in2");
      Val clamped = in2;
      if (in2.isConstant()) {
        clamped.c = clamp(in2.c, zero_float4(), one_float4());
      }
      else {
        clamped = Op(in2.kind,
                     "maximum",
                     "maximum",
                     Op(in2.kind, "minimum", "minimum", in2, Const(1.0f)),
                     Const(0.0f));
      }
      const Val weight = Average(clamped);
      const Val in1 = input("in1");
      Val result = Weighted(in1, weight);
      result.fresnelR = in1.fresnelR;
      result.fresnelT = in1.fresnelT;
      result.fresnel = in1.fresnel;
      /* Open choice: MaterialX's GLSL keeps the throughput of in1, its OSL (and Karma's mul_bsdf
       * in mxtypes.h) scale the albedo, so that LamaLayer's topMix 0 is the base alone. Karma
       * 22.0.429 renders that black: it passes the base into the top BSDF, then multiplies. */
      constexpr bool scaleAlbedo = true;
      return WithThroughput(
          result,
          scaleAlbedo ? Transmitted(weight, Math("subtract", Const(1.0f), Throughput(in1))) :
                        Throughput(in1));
    }
    if (category == "thin_film_bsdf") {
      /* Only a film over the base of a layer (EvalNode), alone it has no effect. */
      Warn("thin_film_bsdf not on top of a layer by node name: ignored");
      return Val();
    }
    if (category == "surface") {
      const bool thin = _thin;
      _thin |= !IsZero(input("thin_walled"));
      const Val bsdf = input("bsdf");
      _thin = thin;
      const Val closure = AddClosures(bsdf, input("edf"));
      const Val result = Opacity(closure, input("opacity"));
      if (!closure.out && result.out) {
        _emptySurfaces.insert(result.out);
      }
      return result;
    }
    if (category == "thin_surface") {
      const bool thin = _thin;
      _thin = true;
      const Val front = AddClosures(input("front_bsdf"), input("front_edf"));
      const Val back = AddClosures(input("back_bsdf"), input("back_edf"));
      _thin = thin;
      /* An empty side mixes in black, MaterialX shows nothing there. */
      const Val backfacing = Of(Out(Create("geometry"), "Backfacing"), Kind::Float);
      return Opacity(Mix(Kind::Closure, backfacing, front, back), input("opacity"));
    }
    if (category == "surface_unlit") {
      ShaderNode *emission = Create("emission");
      Link(input("emission_color"), In(emission, "Color"));
      Link(input("emission"), In(emission, "Strength"));
      const Val closure = Of(Out(emission, "Emission"), Kind::Closure);
      const Val opacity = input("opacity"), transmission = input("transmission");
      const Val transmissionColor = input("transmission_color");
      if (IsZero(transmission)) {
        return Opacity(closure, opacity);
      }
      /* As MaterialX's GLSL and Karma (mxpbr_unlit): the emission times the opacity, seen
       * through mix(1, transmission * transmission_color, opacity). */
      ShaderNode *transparent = Create("transparent_bsdf");
      Link(Mix(Kind::Vec3,
               opacity,
               Const(1.0f, 1.0f, 1.0f),
               Mul(Kind::Vec3, transmissionColor, transmission)),
           In(transparent, "Color"));
      return AddClosures(Weighted(closure, opacity),
                         Of(Out(transparent, "BSDF"), Kind::Closure));
    }
    if (category == "displacement") {
      const Val displacement = input("displacement");
      if (displacement.isConstant() && displacement.c.x == 0.0f && displacement.c.y == 0.0f &&
          displacement.c.z == 0.0f)
      {
        return Val();
      }
      if (displacement.kind == Kind::Float) {
        ShaderNode *node = Create("displacement");
        SetEnum(node, "space", "object");
        Link(displacement, In(node, "Height"));
        Link(Const(0.0f), In(node, "Midlevel"));
        Link(input("scale"), In(node, "Scale"));
        return Of(Out(node, "Displacement"), Kind::Closure);
      }
      ShaderNode *node = Create("vector_displacement");
      /* MaterialX uses (dPdu, dPdv, N). Cycles tangent space uses (T, N, B). */
      SetEnum(node, "space", "tangent");
      const Val vector = Combine(
          Component(displacement, 0), Component(displacement, 2), Component(displacement, 1));
      Link(vector, In(node, "Vector"));
      Link(Const(0.0f), In(node, "Midlevel"));
      Link(input("scale"), In(node, "Scale"));
      return Of(Out(node, "Displacement"), Kind::Closure);
    }
    supported = false;
    return Val();
  }

  /* Transmission of a dielectric: Cycles' Refraction BSDF has no Fresnel, so it is weighted by
   * the transmitted part, 1 - Fresnel. A thin wall is Cycles' thin glass without its reflection
   * (the Principled BSDF's thin wall transmission, with the roughness, which the Refraction BSDF
   * at IOR 1 ignores). */
  /* Cycles roughness of a refraction. Near IOR 1 (LamaIridescence) Cycles samples it straight
   * through but evaluates a rough lobe for light samples (bsdf_microfacet.h): smooth, where the
   * refraction does not spread anyway, and the reflection of a film stays sharp. */
  Val RefractionRoughness(const Val &ior, const Val &roughness)
  {
    if (!ior.isConstant() || fabsf(ior.c.x - 1.0f) >= 1e-3f) {
      return RoughnessFromAlpha(roughness);
    }
    /* shortcut: no warning for a connected roughness, as LamaIridescence's (nearly 0). */
    if (roughness.isConstant() && roughness.c.x * roughness.c.y > 1e-6f) {
      Warn("dielectric_bsdf refraction roughness at IOR 1 is not supported: smooth");
    }
    return Const(0.0f);
  }

  Val Refraction(const Val &color,
                 const Val &ior,
                 const Val &roughness,
                 const Val &normal,
                 const bool thin)
  {
    if (thin) {
      ShaderNode *bsdf = Create("principled_bsdf");
      Link(Cast(color, Kind::Vec3), In(bsdf, "Base Color"));
      Link(Const(0.0f, 0.0f, 0.0f), In(bsdf, "Specular Tint"));
      Link(ior, In(bsdf, "IOR"));
      Link(RoughnessFromAlpha(roughness), In(bsdf, "Roughness"));
      LinkAnisotropy(roughness, bsdf);
      Link(Const(1.0f), In(bsdf, "Transmission Weight"));
      Link(Const(1.0f), In(bsdf, "Thin Wall"));
      LinkGeom(normal, In(bsdf, "Normal"));
      return Of(Out(bsdf, "BSDF"), Kind::Closure);
    }
    ShaderNode *bsdf = Create("refraction_bsdf");
    Link(Cast(color, Kind::Vec3), In(bsdf, "Color"));
    Link(ior, In(bsdf, "IOR"));
    Link(RefractionRoughness(ior, roughness), In(bsdf, "Roughness"));
    LinkGeom(normal, In(bsdf, "Normal"));
    ShaderNode *fresnel = Create("fresnel");
    Link(ior, In(fresnel, "IOR"));
    LinkGeom(normal, In(fresnel, "Normal"));
    return Weighted(Of(Out(bsdf, "BSDF"), Kind::Closure),
                    Math("subtract", Const(1.0f), Of(Out(fresnel, "Fac"), Kind::Float)));
  }

  Val Opacity(const Val &closure, const Val &opacity)
  {
    const Val fac = Average(opacity);
    if (fac.isConstant() && fac.c.x >= 1.0f) {
      return closure;
    }
    ShaderNode *transparent = Create("transparent_bsdf");
    Link(Const(1.0f, 1.0f, 1.0f), In(transparent, "Color"));
    return Mix(Kind::Closure, fac, Of(Out(transparent, "BSDF"), Kind::Closure), closure);
  }

  static bool IsZero(const Val &v)
  {
    return v.isConstant() && v.c.x == 0.0f;
  }

  static bool IsWhite(const Val &v)
  {
    return v.isConstant() && v.c.x == 1.0f && v.c.y == 1.0f && v.c.z == 1.0f;
  }

  /* ROADMAP 36 L2, on unless HD_CYCLES_MTLX_LAYER_EXACT=0: layer(dielectric_bsdf R, a diffuse or
   * conductor base) as Cycles' exact layered BSDF, which simulates the light bouncing between coat
   * and base instead of weighting the base by the coat's throughput. Other stacks, and coats with
   * a tint (a reflection tint in MaterialX), thin film, retroreflection or a normal of their own,
   * keep the approximate layering. So do an anisotropic coat or metal base, as the closure has one
   * alpha per interface (unless known to be equal, a connected roughness counts as anisotropic),
   * and a retroreflective metal base. So does a base with a normal of its own: the closure has one
   * normal, which would give the bump of the base to the coat too. A rough diffuse base
   * (Oren-Nayar, Burley) is Oren-Nayar, as the Diffuse BSDF it maps to without layering.
   * shortcut: the base's own `energy_compensation` is not read (the node's switch, on, covers coat
   * and base); read it if an uncompensated base under a coat must match Karma closely. */
  template<typename InputFn>
  std::optional<Val> LayerExact(const mx::NodePtr &top,
                                const mx::NodePtr &base,
                                const Scope *scope,
                                const InputFn &input)
  {
    static const bool exact = TfGetenvBool("HD_CYCLES_MTLX_LAYER_EXACT", true);
    if (!exact || !top || !base || top->getCategory() != "dielectric_bsdf") {
      return std::nullopt;
    }
    const std::string &baseCategory = base->getCategory();
    const bool metal = baseCategory == "conductor_bsdf";
    if (!metal && baseCategory != "oren_nayar_diffuse_bsdf" &&
        baseCategory != "burley_diffuse_bsdf")
    {
      return std::nullopt;
    }
    const auto coat = [&](const char *name) { return Input(top, name, scope); };
    const auto under = [&](const char *name) { return Input(base, name, scope); };
    const auto isotropic = [](const Val &alpha) { return alpha.equalXY || IsIsotropic(alpha); };
    if (coat("scatter_mode").str != "R" || !IsWhite(coat("tint")) ||
        !IsZero(coat("thinfilm_thickness")) || !IsZero(coat("retroreflective")) ||
        !coat("normal").geomDefault || !under("normal").geomDefault ||
        !isotropic(coat("roughness")) ||
        (metal && (!IsZero(under("thinfilm_thickness")) || !IsZero(under("retroreflective")) ||
                   !isotropic(under("roughness")))))
    {
      return std::nullopt;
    }

    ShaderNode *bsdf = Create("layered_bsdf");
    Link(coat("ior"), In(bsdf, "Coat IOR"));
    Link(RoughnessFromAlpha(coat("roughness")), In(bsdf, "Coat Roughness"));
    if (metal) {
      /* Normal incidence reflectance of the complex IOR, for the closure's Schlick conductor.
       * shortcut: the base weight scales F0, not the whole base lobe; exact for weight 1. */
      const Val one = Const(1.0f), n = under("ior"), k = under("extinction");
      const Val k2 = VMath("multiply", k, k);
      const Val nm1 = VMath("subtract", n, one), np1 = VMath("add", n, one);
      const Val f0 = VMath("divide",
                           VMath("multiply_add", nm1, nm1, k2),
                           VMath("multiply_add", np1, np1, k2));
      SetEnum(bsdf, "base_type", "metal");
      Link(Mul(Kind::Vec3, f0, under("weight")), In(bsdf, "Base Color"));
      Link(RoughnessFromAlpha(under("roughness")), In(bsdf, "Base Roughness"));
    }
    else {
      Link(Mul(Kind::Vec3, under("color"), under("weight")), In(bsdf, "Base Color"));
      Link(under("roughness"), In(bsdf, "Diffuse Roughness"));
    }
    /* A coat of weight w covers that part of the base: the base alone shows under the rest. The
     * stack is opaque (throughput 0), as its base. */
    const Val layered = Of(Out(bsdf, "BSDF"), Kind::Closure);
    const Val weight = coat("weight");
    return WithThroughput(weight.isConstant() && weight.c.x == 1.0f ?
                              layered :
                              Mix(Kind::Closure, weight, input("base"), layered),
                          Const(0.0f));
  }

  /* Principled BSDF inputs set by the surface shader translations. */
  struct Principled {
    Val baseColor, metallic, roughness, ior, alpha, normal, diffuseRoughness;
    Val subsurfaceWeight, subsurfaceRadius, subsurfaceScale, subsurfaceAnisotropy;
    Val specularLevel, specularTint, anisotropic, anisotropicRotation, tangent;
    Val transmissionWeight, transmissionDispersionScale, transmissionDispersionAbbe;
    Val coatWeight, coatRoughness, coatIor, coatTint, coatNormal;
    Val sheenWeight, sheenRoughness, sheenTint;
    Val emissionColor, emissionStrength;
    Val thinFilmThickness, thinFilmIor, thinWall;
    /* Off: MaterialX's uncompensated Oren-Nayar diffuse (standard_surface). */
    bool diffuseEnergyCompensation = true;
    /* On: the metal is MaterialX's artistic_ior conductor (standard_surface), not F82 tint. */
    bool metallicArtisticIor = false;
    /* On: the coat color tints the layers below at every angle (standard_surface). */
    bool coatConstantTint = false;
  };

  Val CreatePrincipled(const Principled &p)
  {
    ShaderNode *bsdf = Create("principled_bsdf");
    SetEnum(bsdf, "subsurface_method", "random_walk");
    const auto set = [&](const Val &v, const char *name) { Link(v, In(bsdf, name)); };
    set(p.baseColor, "Base Color");
    set(p.metallic, "Metallic");
    set(p.roughness, "Roughness");
    set(p.ior, "IOR");
    set(p.alpha, "Alpha");
    LinkGeom(p.normal, In(bsdf, "Normal"));
    set(p.diffuseRoughness, "Diffuse Roughness");
    SetBool(bsdf, "diffuse_energy_compensation", p.diffuseEnergyCompensation);
    SetBool(bsdf, "metallic_artistic_ior", p.metallicArtisticIor);
    SetBool(bsdf, "coat_constant_tint", p.coatConstantTint);
    set(p.subsurfaceWeight, "Subsurface Weight");
    set(p.subsurfaceRadius, "Subsurface Radius");
    set(p.subsurfaceScale, "Subsurface Scale");
    set(p.subsurfaceAnisotropy, "Subsurface Anisotropy");
    set(p.specularLevel, "Specular IOR Level");
    set(p.specularTint, "Specular Tint");
    set(p.anisotropic, "Anisotropic");
    set(p.anisotropicRotation, "Anisotropic Rotation");
    set(AnisotropyTangent(p.tangent, !IsZero(p.anisotropic)), "Tangent");
    set(p.transmissionWeight, "Transmission Weight");
    set(p.transmissionDispersionScale, "Transmission Dispersion Scale");
    set(p.transmissionDispersionAbbe, "Transmission Dispersion Abbe Number");
    set(p.coatWeight, "Coat Weight");
    set(p.coatRoughness, "Coat Roughness");
    set(p.coatIor, "Coat IOR");
    set(p.coatTint, "Coat Tint");
    LinkGeom(p.coatNormal, In(bsdf, "Coat Normal"));
    set(p.sheenWeight, "Sheen Weight");
    set(p.sheenRoughness, "Sheen Roughness");
    set(p.sheenTint, "Sheen Tint");
    set(p.emissionColor, "Emission Color");
    set(p.emissionStrength, "Emission Strength");
    set(p.thinFilmThickness, "Thin Film Thickness");
    set(p.thinFilmIor, "Thin Film IOR");
    set(p.thinWall, "Thin Wall");
    return Of(Out(bsdf, "BSDF"), Kind::Closure);
  }

  /* The Principled BSDF uses the base color for subsurface scattering and transmission. */
  Val BaseColor(Val color,
                const Val &subsurfaceWeight,
                const Val &subsurfaceColor,
                const Val &transmissionWeight,
                const Val &transmissionColor,
                const Val &thinWall,
                const Val &transmissionDepth,
                const bool interior = false)
  {
    if (!IsZero(subsurfaceWeight)) {
      color = Mix(Kind::Vec3, subsurfaceWeight, color, subsurfaceColor);
    }
    if (!IsZero(transmissionWeight)) {
      color = Mix(Kind::Vec3,
                  transmissionWeight,
                  color,
                  TransmissionColor(transmissionColor, thinWall, transmissionDepth, interior));
    }
    return color;
  }

  /* Homogeneous interior medium of a transmissive surface (OpenPBR's dielectric_volume, glTF's
   * attenuation), in coefficients per unit length: the extinction -ln(T) / d transmits T after
   * the distance d. T is clamped to 1e-6, for which Cycles' logarithm of 0 gives 0 (clear, not
   * opaque). The absorption is the extinction less the scattering, shifted up to >= 0 as in the
   * OpenPBR graph. A distance <= 0 gives no medium. Only the first one of a material is kept. */
  bool InteriorVolume(const Val &color,
                      const Val &distance,
                      const Val &scatter,
                      const Val &anisotropy)
  {
    if (_interior.kind != Kind::None) {
      Warn("several interior volumes (transmission_depth, attenuation): only the first is used, "
           "the other surfaces are inside it untinted");
      return false;
    }
    const Val inv = Math("divide", Math("greater_than", distance, Const(0.0f)), distance);
    const Val ln = Op(Kind::Vec3,
                      "logarithm",
                      nullptr,
                      VMath("maximum", color, Const(1e-6f, 1e-6f, 1e-6f)),
                      Const(2.718281828f));
    const Val extinction = Scale(ln, Math("multiply", inv, Const(-1.0f)));
    const Val scattering = Scale(scatter, inv);
    const Val absorption = VMath("subtract", extinction, scattering);
    const Val lowest = Math("minimum",
                            Math("minimum", Component(absorption, 0), Component(absorption, 1)),
                            Math("minimum", Component(absorption, 2), Const(0.0f)));
    ShaderNode *volume = Create("volume_coefficients");
    Link(VMath("subtract", absorption, lowest), In(volume, "Absorption Coefficients"));
    Link(scattering, In(volume, "Scatter Coefficients"));
    Link(anisotropy, In(volume, "Anisotropy"));
    Link(Const(0.0f, 0.0f, 0.0f), In(volume, "Emission Coefficients"));
    _interior = Of(Out(volume, "Volume"), Kind::Closure);
    return true;
  }

  /* MaterialX graphs tint the transmission at every interface (dielectric_bsdf), so a closed
   * object transmits the color squared, as Karma renders it. The Principled BSDF tints each
   * interface by the square root of its base color: square the color, except for a thin wall,
   * which Cycles tints by the base color once, as the graph does. With a transmission depth > 0
   * (OpenPBR and standard_surface; a connected depth counts as > 0) the surface is untinted and
   * absorbs in the volume: with the interior volume the surface is untinted where the depth is
   * > 0 (also inside the medium of an earlier surface of the mix). Without it (a mixed Cycles
   * network) the color tints as the Principled BSDF does. A thin wall has no volume and ignores
   * the depth: tinted once per wall, as Karma renders it. */
  Val TransmissionColor(const Val &color,
                        const Val &thinWall,
                        const Val &depth,
                        const bool interior = false)
  {
    if (!depth.isConstant() || depth.c.x > 0.0f) {
      if (!interior) {
        if (!thinWall.isConstant() || thinWall.c.x != 1.0f) {
          Warn(
              "transmission_depth without an interior volume (a mixed Cycles network): the "
              "transmission color tints the surface, without absorption or scattering in the "
              "volume");
        }
        return color;
      }
      const Val white = Const(1.0f, 1.0f, 1.0f);
      const Val bulk = depth.isConstant() ? white :
                                            Mix(Kind::Vec3,
                                                Math("greater_than", depth, Const(0.0f)),
                                                TransmissionColor(color, Const(0.0f), Const(0.0f)),
                                                white);
      return IsZero(thinWall) ? bulk : Mix(Kind::Vec3, thinWall, bulk, color);
    }
    const Val squared = Mul(Kind::Vec3, color, color);
    return IsZero(thinWall) ? squared : Mix(Kind::Vec3, thinWall, squared, color);
  }

  template<typename InputFn> Val StandardSurface(const InputFn &input)
  {
    Principled p;
    const auto saturate = [&](const Val &v) {
      return Math("minimum", Math("maximum", v, Const(0.0f)), Const(1.0f));
    };
    const Val coat = input("coat"), metalness = input("metalness");
    Val diffuseColor = input("base_color"), subsurfaceColor = input("subsurface_color");
    const Val affectColor = input("coat_affect_color");
    if (!IsZero(coat) && !IsZero(affectColor)) {
      /* Coat gamma of the graph: the diffuse and subsurface colors to the power
       * 1 + saturate(coat) coat_affect_color. Not the metal F0, which shares the Principled base
       * color: fade the exponent by the metalness, exact at metalness 0 and 1. */
      const Val gamma = Math("multiply_add",
                             Math("multiply", saturate(coat), affectColor),
                             Math("subtract", Const(1.0f), saturate(metalness)),
                             Const(1.0f));
      diffuseColor = VMath("power", VMath("maximum", diffuseColor, Const(0.0f)), gamma);
      subsurfaceColor = VMath("power", VMath("maximum", subsurfaceColor, Const(0.0f)), gamma);
    }
    const Val opaqueColor = BaseColor(Mul(Kind::Vec3, diffuseColor, input("base")),
                                      input("subsurface"),
                                      subsurfaceColor,
                                      Const(0.0f),
                                      Val(),
                                      Val(),
                                      Val());
    /* The interior of a closed transmissive surface with a depth > 0 is a Beer's law medium
     * (Autodesk spec, Karma), with transmission_scatter as in Houdini's standard_surface to
     * open_pbr_surface translation (Karma ignores the scatter), as for OpenPBR. */
    const Val transmission = input("transmission"), thinWall = input("thin_walled");
    const Val depth = input("transmission_depth"), transmissionColor = input("transmission_color"),
              transmissionScatter = input("transmission_scatter");
    const bool wantsInterior = interiorVolume && !IsZero(transmission) &&
                               !(depth.isConstant() && depth.c.x <= 0.0f) &&
                               !(thinWall.isConstant() && thinWall.c.x == 1.0f);
    const bool clear = IsWhite(transmissionColor) && IsZero(transmissionScatter) &&
                       transmissionScatter.c.y == 0.0f && transmissionScatter.c.z == 0.0f;
    const bool interior = wantsInterior &&
                          (clear ||
                           InteriorVolume(transmissionColor,
                                          depth,
                                          transmissionScatter,
                                          input("transmission_scatter_anisotropy")) ||
                           _interior.kind != Kind::None);
    const Val transmissionTint = IsZero(transmission) ?
                                     Val() :
                                     TransmissionColor(
                                         transmissionColor, thinWall, depth, interior);
    p.baseColor = IsZero(transmission) ?
                      opaqueColor :
                      Mix(Kind::Vec3, transmission, opaqueColor, transmissionTint);
    if (!IsZero(coat) && !IsZero(input("coat_anisotropy"))) {
      Warn(
          "standard_surface coat_anisotropy is not supported: the coat is isotropic "
          "(coat_rotation is ignored)");
    }
    /* coat_affect_roughness roughens everything under the coat: specular, metal, transmission. */
    const Val affectRoughness = input("coat_affect_roughness");
    const bool roughened = !IsZero(coat) && !IsZero(affectRoughness);
    const Val roughening = roughened ? Math("multiply",
                                            Math("multiply", affectRoughness, coat),
                                            input("coat_roughness")) :
                                       Val();
    const auto underCoat = [&](const Val &roughness) {
      return roughened ? Mix(Kind::Float, roughening, roughness, Const(1.0f)) : roughness;
    };
    p.metallic = metalness;
    /* The graph's metal: conductor_bsdf of artistic_ior(base_color x base, specular_color x
     * specular), brighter towards grazing angles than the F82 tint model (KI #144).
     * HD_CYCLES_MTLX_METAL_F82=1 restores the F82 tint metal of earlier versions. */
    static const bool metalF82 = TfGetenvBool("HD_CYCLES_MTLX_METAL_F82", false);
    p.metallicArtisticIor = !metalF82;
    p.diffuseRoughness = input("diffuse_roughness");
    /* MaterialX's standard_surface graph: oren_nayar_diffuse_bsdf without energy compensation. */
    p.diffuseEnergyCompensation = false;
    p.roughness = underCoat(input("specular_roughness"));
    p.ior = input("specular_IOR");
    p.specularLevel = Math("multiply", input("specular"), Const(0.5f));
    p.specularTint = input("specular_color");
    p.anisotropic = input("specular_anisotropy");
    p.anisotropicRotation = input("specular_rotation");
    p.transmissionWeight = transmission;
    /* An Abbe number, 0 for none, as in Karma. A constant 0 sets the scale to 0, so that the
     * shader does not render with wavelengths. Thin walls have no dispersion in Cycles either. */
    const Val dispersion = input("transmission_dispersion");
    const bool noDispersion = dispersion.isConstant() && dispersion.c.x <= 0.0f;
    p.transmissionDispersionScale = Const(noDispersion ? 0.0f : 1.0f);
    p.transmissionDispersionAbbe = dispersion;
    p.subsurfaceWeight = input("subsurface");
    p.subsurfaceRadius = input("subsurface_radius");
    p.subsurfaceScale = input("subsurface_scale");
    p.subsurfaceAnisotropy = input("subsurface_anisotropy");
    p.sheenWeight = input("sheen");
    p.sheenTint = input("sheen_color");
    p.sheenRoughness = input("sheen_roughness");
    p.coatWeight = input("coat");
    p.coatTint = input("coat_color");
    /* The graph's coat_attenuation, mix(1, coat_color, coat), is the same at every angle. */
    p.coatConstantTint = true;
    p.coatRoughness = input("coat_roughness");
    p.coatIor = input("coat_IOR");
    p.coatNormal = input("coat_normal");
    p.emissionStrength = input("emission");
    p.emissionColor = input("emission_color");
    p.thinFilmThickness = input("thin_film_thickness");
    p.thinFilmIor = input("thin_film_IOR");
    /* The graph's luminance, with Houdini's default lumacoeffs. Grey stays exact (no
     * transparency from rounding at an opacity of 1). */
    const Val opacity = input("opacity");
    p.alpha = opacity.isConstant() && opacity.c.x == opacity.c.y && opacity.c.y == opacity.c.z ?
                  Const(opacity.c.x) :
                  VMath("dot_product",
                        opacity,
                        Const(0.2722287f, 0.6740818f, 0.0536895f),
                        Const(0.0f),
                        true);
    p.thinWall = thinWall;
    p.normal = input("normal");
    p.tangent = input("tangent");
    const Val bsdf = CreatePrincipled(p);
    const Val extraRoughness = input("transmission_extra_roughness");
    if (!IsZero(transmission) && !IsZero(extraRoughness)) {
      /* Only the refraction is rougher: the Principled Transmission Roughness (the default, < 0,
       * takes the Roughness). */
      Link(underCoat(saturate(Math("add", input("specular_roughness"), extraRoughness))),
           In(bsdf.out->parent, "Transmission Roughness"));
    }
    return bsdf;
  }

  template<typename InputFn> Val OpenPbrSurface(const InputFn &input)
  {
    Principled p;
    const Val baseColor = input("base_color");
    /* The interior of a closed transmissive surface with a depth > 0 (a connected depth counts)
     * is OpenPBR's volume. It is not weighted by transmission_weight, as in the graph. */
    const Val transmissionWeight = input("transmission_weight");
    const Val thinWall = input("geometry_thin_walled"), depth = input("transmission_depth");
    const bool wantsInterior = interiorVolume && !IsZero(transmissionWeight) &&
                               !(depth.isConstant() && depth.c.x <= 0.0f) &&
                               !(thinWall.isConstant() && thinWall.c.x == 1.0f);
    /* A white transmission color without scattering absorbs nothing: no volume, which would
     * only cost render time (untinted surface all the same). A later OpenPBR of a mix is inside
     * the first one's medium, untinted. */
    const Val transmissionColor = input("transmission_color"),
              transmissionScatter = input("transmission_scatter");
    const bool clear = IsWhite(transmissionColor) && IsZero(transmissionScatter) &&
                       transmissionScatter.c.y == 0.0f && transmissionScatter.c.z == 0.0f;
    const bool interior = wantsInterior &&
                          (clear ||
                           InteriorVolume(transmissionColor,
                                          depth,
                                          transmissionScatter,
                                          input("transmission_scatter_anisotropy")) ||
                           _interior.kind != Kind::None);
    p.baseColor = BaseColor(Mul(Kind::Vec3, baseColor, input("base_weight")),
                            input("subsurface_weight"),
                            input("subsurface_color"),
                            transmissionWeight,
                            input("transmission_color"),
                            thinWall,
                            depth,
                            interior);
    const Val coatWeight = input("coat_weight");
    if (!IsZero(coatWeight) && !IsZero(input("coat_roughness_anisotropy"))) {
      Warn(
          "coat_roughness_anisotropy is not supported: the coat is isotropic "
          "(geometry_coat_tangent is ignored)");
    }
    if (!IsZero(coatWeight)) {
      /* Darkening of the base under the coat by internal reflections, as in the OpenPBR node
       * graph: (1 - Kcoat) / (1 - Ebase * Kcoat), which the Principled BSDF does not have. */
      const Val coatIor = input("coat_ior");
      const Val f0Sqrt = Math(
          "divide", Math("subtract", coatIor, Const(1.0f)), Math("add", coatIor, Const(1.0f)));
      const Val f0 = Math("multiply", f0Sqrt, f0Sqrt);
      const Val kCoat = Math(
          "subtract",
          Const(1.0f),
          Math("divide", Math("subtract", Const(1.0f), f0), Math("multiply", coatIor, coatIor)));
      const Val eDielectric = Mix(
          Kind::Vec3, input("subsurface_weight"), baseColor, input("subsurface_color"));
      const Val eBase = Mix(Kind::Vec3,
                            input("base_metalness"),
                            eDielectric,
                            Mul(Kind::Vec3, baseColor, input("specular_weight")));
      const Val darkening = VMath("divide",
                                  Cast(Math("subtract", Const(1.0f), kCoat), Kind::Vec3),
                                  VMath("subtract", Const(1.0f), Scale(eBase, kCoat)));
      const Val fac = Math("multiply", coatWeight, input("coat_darkening"));
      p.baseColor = Mul(Kind::Vec3, p.baseColor, Mix(Kind::Vec3, fac, Const(1.0f), darkening));
    }
    /* specular_weight also weights the metal lobe. Scaling its F0 is exact at normal incidence
     * only, as the F82 Fresnel is not linear in F0. Principled has a single base color, so for
     * 0 < base_metalness < 1 this also darkens the dielectric diffuse, subsurface and
     * transmission, which OpenPBR does not weight: exact at metalness 0 and 1 only. */
    const Val specularWeight = input("specular_weight");
    if (!specularWeight.isConstant() || specularWeight.c.x != 1.0f) {
      p.baseColor = Mul(Kind::Vec3,
                        p.baseColor,
                        Mix(Kind::Float, input("base_metalness"), Const(1.0f), specularWeight));
    }
    p.metallic = input("base_metalness");
    p.diffuseRoughness = input("base_diffuse_roughness");
    p.roughness = input("specular_roughness");
    p.ior = input("specular_ior");
    p.specularLevel = Math("multiply", specularWeight, Const(0.5f));
    if (!IsZero(coatWeight)) {
      /* As in the OpenPBR graph, the coat roughens the base: min(1, 2 rc^4 + r^4)^(1/4). */
      const Val roughened = Math(
          "power",
          Math("minimum",
               Const(1.0f),
               Math("multiply_add",
                    Math("power", input("coat_roughness"), Const(4.0f)),
                    Const(2.0f),
                    Math("power", p.roughness, Const(4.0f)))),
          Const(0.25f));
      p.roughness = Mix(Kind::Float, coatWeight, p.roughness, roughened);
      /* The base reflects against the coat, with the IOR ratio (inverted below 1, the graph's
       * fix for total internal reflection). Cycles reflects against the outside: scale the F0
       * of specular_ior to that of the ratio. The refraction keeps specular_ior. */
      const Val coatIor = input("coat_ior");
      const Val ratio = Math("divide", p.ior, coatIor);
      const Val eta = Mix(Kind::Float,
                          coatWeight,
                          p.ior,
                          Mix(Kind::Float,
                              Math("greater_than", ratio, Const(1.0f)),
                              Math("divide", coatIor, p.ior),
                              ratio));
      p.specularLevel = Math(
          "multiply", p.specularLevel, Math("divide", IorToF0(eta), IorToF0(p.ior)));
    }
    p.specularTint = input("specular_color");
    const Val anisotropy = input("specular_roughness_anisotropy");
    if (!IsZero(anisotropy)) {
      /* OpenPBR: ay / ax = 1 - a and ax ay = r^4 2 (1 - a) / (1 + (1 - a)^2). Principled:
       * ay / ax = 1 - 0.9 A and ax ay = r^4. Exact up to a = 0.9. Above it 1 - a stops at 0.1,
       * as Anisotropic is 1 already: ax stays within 0.5% of OpenPBR's, ay is 0.1 ax, not 0. */
      const Val inv = Math("maximum", Math("subtract", Const(1.0f), anisotropy), Const(0.1f));
      p.anisotropic = Math("minimum", Math("divide", anisotropy, Const(0.9f)), Const(1.0f));
      p.roughness = Math("multiply",
                         p.roughness,
                         Math("power",
                              Math("divide",
                                   Math("multiply", inv, Const(2.0f)),
                                   Math("multiply_add", inv, inv, Const(1.0f))),
                              Const(0.25f)));
    }
    p.transmissionWeight = input("transmission_weight");
    p.transmissionDispersionScale = input("transmission_dispersion_scale");
    p.transmissionDispersionAbbe = input("transmission_dispersion_abbe_number");
    p.subsurfaceWeight = input("subsurface_weight");
    p.subsurfaceRadius = Mul(
        Kind::Vec3, input("subsurface_radius_scale"), input("subsurface_radius"));
    p.subsurfaceScale = Const(1.0f);
    p.subsurfaceAnisotropy = input("subsurface_scatter_anisotropy");
    p.sheenWeight = input("fuzz_weight");
    p.sheenTint = input("fuzz_color");
    p.sheenRoughness = input("fuzz_roughness");
    p.coatWeight = input("coat_weight");
    p.coatTint = input("coat_color");
    p.coatRoughness = input("coat_roughness");
    p.coatIor = input("coat_ior");
    p.coatNormal = input("geometry_coat_normal");
    p.emissionStrength = input("emission_luminance");
    p.emissionColor = input("emission_color");
    /* Micrometers in OpenPBR, nanometers in Cycles. */
    p.thinFilmThickness = Math("multiply",
                               Math("multiply", input("thin_film_thickness"), Const(1000.0f)),
                               input("thin_film_weight"));
    p.thinFilmIor = input("thin_film_ior");
    p.alpha = input("geometry_opacity");
    p.thinWall = input("geometry_thin_walled");
    p.normal = input("geometry_normal");
    p.tangent = input("geometry_tangent");
    return CreatePrincipled(p);
  }

  /* OpenPBR Surface as Cycles' OpenPBR BSDF, which has every input: its sockets are the
   * MaterialX inputs in words ("Specular IOR" is specular_ior). The BSDF builds the interior
   * volume of transmission_depth itself. */
  template<typename InputFn> Val OpenPbrBsdf(const InputFn &input)
  {
    /* OpenPBR 1.2 inputs (unreleased spec, Houdini 22 ships 1.1.1): mapped only with
     * HD_CYCLES_MTLX_OPENPBR_12=1, so a USD from a 1.2 exporter renders like Karma meanwhile.
     * Without the flag an authored one is not read, so it warns as ignored. */
    static const bool openpbr12 = TfGetenvBool("HD_CYCLES_MTLX_OPENPBR_12", false);
    static const std::set<std::string> v12 = {
        "specular_haze", "specular_haze_spread", "specular_retroreflectivity", "emission_weight"};
    ShaderNode *bsdf = Create("open_pbr_bsdf");
    for (ShaderInput *in : bsdf->inputs) {
      if (in->flags() & SocketType::SVM_INTERNAL) {
        continue;
      }
      std::string name = in->name().string();
      for (char &c : name) {
        c = (c == ' ') ? '_' : char(std::tolower(static_cast<unsigned char>(c)));
      }
      if (!openpbr12 && v12.count(name)) {
        continue;
      }
      const Val value = input(name.c_str());
      if (name == "geometry_tangent" || name == "geometry_coat_tangent") {
        const char *anisotropy = name == "geometry_tangent" ? "specular_roughness_anisotropy" :
                                                             "coat_roughness_anisotropy";
        Link(AnisotropyTangent(value, !IsZero(input(anisotropy))), in);
      }
      else {
        LinkGeom(value, in);
      }
    }
    return Of(Out(bsdf, "BSDF"), Kind::Closure);
  }

  /* Normal incidence reflectance of a dielectric, ((ior - 1) / (ior + 1))^2. */
  Val IorToF0(const Val &ior)
  {
    const Val f0Sqrt = Math(
        "divide", Math("subtract", ior, Const(1.0f)), Math("add", ior, Const(1.0f)));
    return Math("multiply", f0Sqrt, f0Sqrt);
  }

  /* Disney's BRDF (2012) and BSDF (2015), merged into disney_principled in MaterialX 1.39.2.
   * Tints mix from white to the base color and the coat roughness is 1 - gloss, as in
   * MaterialX's disney_principled node graph. */
  template<typename InputFn> Val Disney(const std::string &category, const InputFn &input)
  {
    const bool brdf2012 = category == "disney_brdf_2012";
    const bool bsdf2015 = category == "disney_bsdf_2015";
    const Val white = Const(1.0f, 1.0f, 1.0f);
    const Val baseColor = input("baseColor");
    Principled p;
    p.baseColor = baseColor;
    p.metallic = input("metallic");
    p.roughness = input("roughness");
    p.anisotropic = input("anisotropic");
    /* Inputs missing from the node definition (the only case where Input() gives None, an
     * unsupported upstream node gives a typed zero) stay None, the Principled defaults, not the
     * 0.5 default of an unlinked Mix factor or Math operand. */
    const Val specularTint = input("specularTint");
    if (specularTint.kind != Kind::None) {
      p.specularTint = Mix(Kind::Vec3, specularTint, white, baseColor);
      /* Cycles uses the specular tint as the metal edge tint, which Disney metals do not have. */
      if (p.metallic.kind != Kind::None) {
        p.specularTint = Mix(Kind::Vec3, p.metallic, p.specularTint, white);
      }
    }
    /* Disney's sheen is under the metal and the transmission, Cycles' covers the whole BSDF. */
    p.sheenWeight = input("sheen");
    /* An unresolved input stays None (the Principled default), not Math's default 0.5. */
    if (p.sheenWeight.kind != Kind::None && p.metallic.kind != Kind::None) {
      p.sheenWeight = Math(
          "multiply", p.sheenWeight, Math("subtract", Const(1.0f), p.metallic));
    }
    const Val sheenTint = input("sheenTint");
    if (sheenTint.kind != Kind::None) {
      p.sheenTint = Mix(Kind::Vec3, sheenTint, white, baseColor);
    }
    /* Coat IOR stays 1.5: reflectance 0.04 at normal incidence, as in the graph. */
    p.coatWeight = input("clearcoat");
    const Val clearcoatGloss = input("clearcoatGloss");
    if (clearcoatGloss.kind != Kind::None) {
      p.coatRoughness = Math("subtract", Const(1.0f), clearcoatGloss);
    }
    if (!brdf2012) {
      p.ior = input("ior");
      p.transmissionWeight = input("specTrans");
      if (p.sheenWeight.kind != Kind::None && p.transmissionWeight.kind != Kind::None) {
        p.sheenWeight = Math(
            "multiply", p.sheenWeight, Math("subtract", Const(1.0f), p.transmissionWeight));
      }
    }
    if (!bsdf2015) {
      /* Reflectance 0.08 * specular at normal incidence: scale the F0 of the IOR to it. */
      p.specularLevel = brdf2012 ? input("specular") :
                                   Math("divide",
                                        Math("multiply", input("specular"), Const(0.04f)),
                                        IorToF0(p.ior));
      p.subsurfaceWeight = input("subsurface");
      if (!brdf2012) {
        p.subsurfaceRadius = input("subsurfaceDistance");
        p.subsurfaceScale = Const(1.0f);
        /* The graph tints the transmission by baseColor at every interface (dielectric_bsdf),
         * Cycles by the square root of its base color (pbrt-v3, as disney_bsdf_2015): square it. */
        if (p.transmissionWeight.kind != Kind::None && baseColor.kind != Kind::None) {
          p.baseColor = BaseColor(baseColor,
                                  Const(0.0f),
                                  baseColor,
                                  p.transmissionWeight,
                                  baseColor,
                                  Const(0.0f),
                                  Const(0.0f));
        }
      }
      return CreatePrincipled(p);
    }
    p.thinWall = input("thin");
    if (p.thinWall.c.x != 0.0f) {
      /* Diffuse transmission of diffTrans / 2 (pbrt-v3), as the thin wall subsurface lobe
       * transmits 0.5 (1 + anisotropy). */
      const Val diffTrans = input("diffTrans");
      if (!IsZero(diffTrans)) {
        p.subsurfaceWeight = Const(1.0f);
        p.subsurfaceAnisotropy = Math("subtract", diffTrans, Const(1.0f));
      }
      if (!IsZero(input("flatness"))) {
        Warn(category + " flatness is not supported: ignored");
      }
    }
    else {
      /* Subsurface scattering replaces the diffuse when there is a scatter distance (pbrt-v3). */
      const Val scatter = input("scatterDistance");
      p.subsurfaceWeight = Math(
          "greater_than",
          Math("maximum",
               Component(scatter, 0),
               Math("maximum", Component(scatter, 1), Component(scatter, 2))),
          Const(0.0f));
      p.subsurfaceRadius = scatter;
      p.subsurfaceScale = Const(1.0f);
    }
    return CreatePrincipled(p);
  }

  template<typename InputFn> Val UsdPreviewSurface(const InputFn &input)
  {
    Principled p;
    p.baseColor = input("diffuseColor");
    const Val workflow = input("useSpecularWorkflow");
    if (workflow.isConstant() && workflow.c.x != 0.0f) {
      /* specularColor is the reflectance at normal incidence, Cycles reflects the Specular Tint
       * times the reflectance of the IOR: 0.04 for 1.5. Metallic and ior do not apply. */
      p.specularTint = Mul(Kind::Vec3, input("specularColor"), Const(25.0f));
      p.ior = Const(1.5f);
    }
    else {
      p.metallic = input("metallic");
      p.ior = input("ior");
    }
    p.roughness = input("roughness");
    p.coatWeight = input("clearcoat");
    p.coatRoughness = input("clearcoatRoughness");
    p.emissionColor = input("emissiveColor");
    p.emissionStrength = Const(1.0f);
    /* An opacityThreshold above 0 makes a cutout. opacityMode is not used: opacity is always
     * presence, like on the USD path.
     * shortcut: a linked threshold always cuts out, also where it is 0. */
    const Val opacity = input("opacity"), threshold = input("opacityThreshold");
    p.alpha = threshold.isConstant() && threshold.c.x <= 0.0f ?
                  opacity :
                  Math("subtract", Const(1.0f), Math("less_than", opacity, threshold));
    /* normal is in tangent space (MaterialX's graph: normalmap(normal * 0.5 + 0.5)), the
     * Principled Normal in world space. A constant keeps the shading normal, as on the USD path. */
    const Val normal = input("normal");
    if (!normal.isConstant()) {
      const TangentFrame &frame = UvFrame();
      p.normal = TangentNormal(VMath("multiply_add", normal, Const(0.5f), Const(0.5f)),
                               Const(1.0f),
                               Of(frame.tangent, Kind::Vec3),
                               Of(frame.bitangent, Kind::Vec3),
                               Of(frame.normal, Kind::Vec3));
    }
    return CreatePrincipled(p);
  }

  template<typename InputFn> Val GltfPbr(const InputFn &input)
  {
    Principled p;
    p.metallic = input("metallic");
    p.roughness = input("roughness");
    p.ior = input("ior");
    p.transmissionWeight = input("transmission");
    /* Houdini's graph tints the transmission by base_color at every interface (dielectric_bsdf),
     * Cycles by the square root of its base color: square it, as for OpenPBR. Weighted by the
     * dielectric part: the metal lobe shares the base color and the graph's metal uses it as is. */
    Val tintWeight = p.transmissionWeight;
    if (p.metallic.kind != Kind::None && !IsZero(p.metallic) && tintWeight.kind != Kind::None &&
        !IsZero(tintWeight))
    {
      tintWeight = Math("multiply", tintWeight, Math("subtract", Const(1.0f), p.metallic));
    }
    p.baseColor = BaseColor(input("base_color"),
                            Const(0.0f),
                            Val(),
                            tintWeight,
                            input("base_color"),
                            Const(0.0f),
                            Const(0.0f));
    /* KHR_materials_volume: Beer's attenuation inside a closed transmissive surface. A thickness
     * of 0 is thin walled and an attenuation distance of 0 (unset) is infinite: no volume.
     * Houdini's graph builds this volume but leaves it unconnected, so Karma renders none. */
    const Val thickness = input("thickness"), distance = input("attenuation_distance");
    const Val attenuation = input("attenuation_color");
    /* A white attenuation (the default) absorbs nothing: no volume. */
    if (interiorVolume && !IsZero(p.transmissionWeight) &&
        !(thickness.isConstant() && thickness.c.x <= 0.0f) &&
        !(distance.isConstant() && distance.c.x <= 0.0f) && !IsWhite(attenuation))
    {
      InteriorVolume(attenuation, distance, Const(0.0f, 0.0f, 0.0f), Const(0.0f));
    }
    p.specularLevel = Math("multiply", input("specular"), Const(0.5f));
    p.specularTint = input("specular_color");
    p.sheenWeight = Const(1.0f);
    p.sheenTint = input("sheen_color");
    p.sheenRoughness = input("sheen_roughness");
    p.coatWeight = input("clearcoat");
    p.coatRoughness = input("clearcoat_roughness");
    p.coatNormal = input("clearcoat_normal");
    p.emissionColor = input("emissive");
    p.emissionStrength = input("emissive_strength");
    /* Alpha mode 0 is opaque, 1 (MASK) cuts out below alpha_cutoff (the graph's ifgreatereq),
     * 2 (BLEND) is alpha. */
    const Val alphaMode = input("alpha_mode");
    const bool mask = alphaMode.isConstant() && alphaMode.c.x == 1.0f;
    p.alpha = IsZero(alphaMode) ? Const(1.0f) :
              mask              ? Math("subtract",
                                       Const(1.0f),
                                       Math("less_than", input("alpha"), input("alpha_cutoff"))) :
                                  input("alpha");
    p.normal = input("normal");
    p.tangent = input("tangent");
    /* KHR_materials_anisotropy as the graph: alpha (mix(r^2, 1, strength^2), r^2) along the
     * tangent turned counterclockwise by anisotropy_rotation (radians). */
    const Val strength = input("anisotropy_strength");
    Val alpha;
    if (!IsZero(strength)) {
      p.tangent = AnisotropyTangent(p.tangent, true);
      const Val r2 = Math("multiply", p.roughness, p.roughness);
      alpha = Combine(Mix(Kind::Float, Math("multiply", strength, strength), r2, Const(1.0f)),
                      r2,
                      Const(0.0f));
      p.roughness = RoughnessFromAlpha(alpha);
    }
    const Val rotation = Math("multiply", input("anisotropy_rotation"), Const(0.5f * M_1_PI_F));
    const auto create = [&](const Principled &principled) {
      const Val bsdf = CreatePrincipled(principled);
      if (alpha.kind != Kind::None) {
        LinkAnisotropy(alpha, bsdf.out->parent, rotation);
      }
      return bsdf;
    };
    /* KHR_materials_iridescence: a thin film of the iridescence weight on the dielectric and
     * metal reflections, as the graph's mixes. */
    const Val iridescence = input("iridescence");
    if (IsZero(iridescence)) {
      return create(p);
    }
    const Val plain = iridescence.isConstant() && iridescence.c.x >= 1.0f ? Val() : create(p);
    p.thinFilmThickness = input("iridescence_thickness");
    p.thinFilmIor = input("iridescence_ior");
    const Val film = create(p);
    return plain.kind == Kind::None ? film : Mix(Kind::Closure, iridescence, plain, film);
  }
};

/* Node definitions of Karma's pattern nodes and Karma Volume (Houdini's kma_* VOPs), named like
 * their Hydra node ids, so that HdMtlx keeps the nodes and the Translator maps them. Karma
 * implements them natively, so they have no implementation. Inputs are from their Sdr entries; unconnected
 * normals and tangents are the shading normal and tangent, as in Karma. */
const char *const kKarmaDefinitions = R"(<?xml version="1.0"?>
<materialx version="1.39">
  <nodedef name="kma_ao" node="kma_ao" nodegroup="karma">
    <input name="nN" type="vector3" defaultgeomprop="Nworld" />
    <input name="samples" type="integer" value="4" />
    <input name="coneangle" type="float" value="90" />
    <input name="maxdistance" type="float" value="1e38" />
    <input name="traceset" type="string" value="*" />
    <input name="frontface" type="integer" value="1" />
    <output name="visibility" type="float" />
  </nodedef>
  <nodedef name="kma_roundededge" node="kma_roundededge" nodegroup="karma">
    <input name="nN" type="vector3" defaultgeomprop="Nworld" />
    <input name="mode" type="integer" value="0" />
    <input name="samples" type="integer" value="4" />
    <input name="radius" type="float" value="0.01" />
    <input name="cuspangle" type="float" value="30" />
    <input name="scope" type="string" value="scope:self" />
    <output name="roundN" type="vector3" />
    <output name="roundMask" type="float" />
  </nodedef>
  <nodedef name="kma_distance" node="kma_distance" nodegroup="karma">
    <input name="mode" type="integer" value="0" />
    <input name="nN" type="vector3" defaultgeomprop="Nworld" />
    <input name="samples" type="integer" value="16" />
    <input name="coneangle" type="float" value="90" />
    <input name="maxdistance" type="float" value="1" />
    <input name="traceset" type="string" value="*" />
    <input name="frontface" type="integer" value="1" />
    <input name="objectspace" type="integer" value="0" />
    <input name="normalize" type="integer" value="1" />
    <output name="dist" type="float" />
    <output name="dir" type="vector3" />
  </nodedef>
  <nodedef name="kma_curvature" node="kma_curvature" nodegroup="karma">
    <input name="nN" type="vector3" defaultgeomprop="Nworld" />
    <input name="samples" type="integer" value="16" />
    <input name="maxdistance" type="float" value="0.1" />
    <input name="space" type="integer" value="0" />
    <input name="convexscale" type="float" value="1" />
    <input name="convexbias" type="float" value="0.5" />
    <input name="concavescale" type="float" value="1" />
    <input name="concavebias" type="float" value="0.5" />
    <output name="curvature" type="float" />
    <output name="convex" type="float" />
    <output name="concave" type="float" />
  </nodedef>
  <nodedef name="kma_melanin" node="kma_melanin" nodegroup="karma">
    <input name="melanin" type="float" value="0" />
    <input name="redness" type="float" value="0" />
    <input name="pheomelanin" type="float" value="0" />
    <input name="scale" type="float" value="1" />
    <input name="mode" type="integer" value="0" />
    <output name="color" type="color3" />
    <output name="absorp" type="vector3" />
  </nodedef>
  <nodedef name="kma_volume" node="kma_volume" nodegroup="karma">
    <input name="absorption" type="color3" value="0, 0, 0" />
    <input name="scattering" type="color3" value="0, 0, 0" />
    <input name="emission" type="color3" value="0, 0, 0" />
    <input name="anisotropy" type="float" value="0" />
    <input name="secondarymix" type="float" value="0" />
    <input name="secondaryanisotropy" type="float" value="0" />
    <input name="extinctionmodifier" type="float" value="0" />
    <input name="contributionmodifier" type="float" value="1" />
    <input name="modifierstartlevel" type="integer" value="1" />
    <output name="out" type="volumeshader" />
  </nodedef>
  <nodedef name="kma_ramp_float" node="kma_ramp" nodegroup="karma">
    <input name="t" type="float" value="0" />
    <input name="keys" type="floatarray" value="0, 1" />
    <input name="values" type="floatarray" value="0, 1" />
    <input name="basis" type="stringarray" value="linear, linear" />
    <output name="out" type="float" />
  </nodedef>
  <nodedef name="kma_ramp_color" node="kma_ramp" nodegroup="karma">
    <input name="t" type="float" value="0" />
    <input name="keys" type="floatarray" value="0, 1" />
    <input name="values" type="color3array" value="0, 0, 0, 1, 1, 1" />
    <input name="basis" type="stringarray" value="linear, linear" />
    <output name="out" type="color3" />
  </nodedef>
  <nodedef name="kma_whitewater" node="kma_whitewater" nodegroup="karma">
    <input name="absorption" type="color3" value="0, 0, 0" />
    <input name="scattering" type="color3" value="1, 1, 1" />
    <input name="anisotropy" type="float" value="0" />
    <input name="reflectcolor" type="color3" value="1, 1, 1" />
    <input name="reflectroughness" type="float" value="0" />
    <input name="gradient" type="vector3" value="0, 0, 0" />
    <output name="out" type="volumeshader" />
  </nodedef>
  <nodedef name="kma_tangentrotate" node="kma_tangentrotate" nodegroup="karma">
    <input name="amount" type="float" value="0" />
    <input name="tangent" type="vector3" defaultgeomprop="Tworld" />
    <input name="axis" type="vector3" defaultgeomprop="Nworld" />
    <output name="out" type="vector3" />
  </nodedef>
  <nodedef name="kma_rayswitch_float" node="kma_rayswitch" nodegroup="karma">
    <input name="camera" type="float" value="1" />
    <input name="diffuse" type="float" value="1" />
    <input name="glossy_reflection" type="float" value="1" />
    <input name="sss" type="float" value="1" />
    <input name="glossy_transmission" type="float" value="1" />
    <input name="volume" type="float" value="1" />
    <input name="shadow" type="float" value="1" />
    <output name="result" type="float" />
    <output name="raytype" type="integer" />
  </nodedef>
  <nodedef name="kma_rayswitch_color" node="kma_rayswitch" nodegroup="karma">
    <input name="camera" type="color3" value="1, 1, 1" />
    <input name="diffuse" type="color3" value="1, 1, 1" />
    <input name="glossy_reflection" type="color3" value="1, 1, 1" />
    <input name="sss" type="color3" value="1, 1, 1" />
    <input name="glossy_transmission" type="color3" value="1, 1, 1" />
    <input name="volume" type="color3" value="1, 1, 1" />
    <input name="shadow" type="color3" value="1, 1, 1" />
    <output name="result" type="color3" />
    <output name="raytype" type="integer" />
  </nodedef>
  <nodedef name="kma_rayimport_bool" node="kma_rayimport" nodegroup="karma">
    <input name="name" type="string" value="" />
    <input name="in" type="boolean" value="false" />
    <output name="out" type="boolean" />
  </nodedef>
  <nodedef name="kma_rayimport_float" node="kma_rayimport" nodegroup="karma">
    <input name="name" type="string" value="" />
    <input name="in" type="float" value="0" />
    <output name="out" type="float" />
  </nodedef>
  <nodedef name="kma_rayimport_int" node="kma_rayimport" nodegroup="karma">
    <input name="name" type="string" value="" />
    <input name="in" type="integer" value="0" />
    <output name="out" type="integer" />
  </nodedef>
  <nodedef name="kma_rayimport_vec2" node="kma_rayimport" nodegroup="karma">
    <input name="name" type="string" value="" />
    <input name="in" type="vector2" value="0, 0" />
    <output name="out" type="vector2" />
  </nodedef>
  <nodedef name="kma_rayimport_vec3" node="kma_rayimport" nodegroup="karma">
    <input name="name" type="string" value="" />
    <input name="in" type="vector3" value="0, 0, 0" />
    <output name="out" type="vector3" />
  </nodedef>
  <nodedef name="kma_rayimport_vec4" node="kma_rayimport" nodegroup="karma">
    <input name="name" type="string" value="" />
    <input name="in" type="vector4" value="0, 0, 0, 1" />
    <output name="out" type="vector4" />
  </nodedef>
  <nodedef name="kma_rayimport_mat3" node="kma_rayimport" nodegroup="karma">
    <input name="name" type="string" value="" />
    <input name="in" type="matrix33" value="1, 0, 0, 0, 1, 0, 0, 0, 1" />
    <output name="out" type="matrix33" />
  </nodedef>
  <nodedef name="kma_rayimport_mat4" node="kma_rayimport" nodegroup="karma">
    <input name="name" type="string" value="" />
    <input name="in" type="matrix44" value="1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1" />
    <output name="out" type="matrix44" />
  </nodedef>
  <nodedef name="kma_voronoinoise2d_float" node="kma_voronoinoise2d" nodegroup="karma">
    <input name="texcoord" type="vector2" value="0, 0" />
    <input name="jitter" type="float" value="1" />
    <input name="metric" type="integer" value="0" />
    <input name="freq" type="vector2" value="1, 1" />
    <input name="offset" type="vector2" value="0, 0" />
    <output name="distance" type="float" />
    <output name="p1" type="vector2" />
    <output name="p2" type="vector2" />
    <output name="p3" type="vector2" />
  </nodedef>
  )" /* MSVC C2026: split the raw string literal below 16 KB. */ R"(
  <nodedef name="kma_voronoinoise2d_vector2" node="kma_voronoinoise2d" nodegroup="karma">
    <input name="texcoord" type="vector2" value="0, 0" />
    <input name="jitter" type="float" value="1" />
    <input name="metric" type="integer" value="0" />
    <input name="freq" type="vector2" value="1, 1" />
    <input name="offset" type="vector2" value="0, 0" />
    <output name="distance" type="vector2" />
    <output name="p1" type="vector2" />
    <output name="p2" type="vector2" />
    <output name="p3" type="vector2" />
  </nodedef>
  <nodedef name="kma_voronoinoise2d_vector3" node="kma_voronoinoise2d" nodegroup="karma">
    <input name="texcoord" type="vector2" value="0, 0" />
    <input name="jitter" type="float" value="1" />
    <input name="metric" type="integer" value="0" />
    <input name="freq" type="vector2" value="1, 1" />
    <input name="offset" type="vector2" value="0, 0" />
    <output name="distance" type="vector3" />
    <output name="p1" type="vector2" />
    <output name="p2" type="vector2" />
    <output name="p3" type="vector2" />
  </nodedef>
  <nodedef name="kma_voronoinoise3d_float" node="kma_voronoinoise3d" nodegroup="karma">
    <input name="position" type="vector3" value="0, 0, 0" />
    <input name="jitter" type="float" value="1" />
    <input name="metric" type="integer" value="0" />
    <input name="freq" type="vector3" value="1, 1, 1" />
    <input name="offset" type="vector3" value="0, 0, 0" />
    <output name="distance" type="float" />
    <output name="p1" type="vector3" />
    <output name="p2" type="vector3" />
    <output name="p3" type="vector3" />
  </nodedef>
  <nodedef name="kma_voronoinoise3d_vector2" node="kma_voronoinoise3d" nodegroup="karma">
    <input name="position" type="vector3" value="0, 0, 0" />
    <input name="jitter" type="float" value="1" />
    <input name="metric" type="integer" value="0" />
    <input name="freq" type="vector3" value="1, 1, 1" />
    <input name="offset" type="vector3" value="0, 0, 0" />
    <output name="distance" type="vector2" />
    <output name="p1" type="vector3" />
    <output name="p2" type="vector3" />
    <output name="p3" type="vector3" />
  </nodedef>
  <nodedef name="kma_voronoinoise3d_vector3" node="kma_voronoinoise3d" nodegroup="karma">
    <input name="position" type="vector3" value="0, 0, 0" />
    <input name="jitter" type="float" value="1" />
    <input name="metric" type="integer" value="0" />
    <input name="freq" type="vector3" value="1, 1, 1" />
    <input name="offset" type="vector3" value="0, 0, 0" />
    <output name="distance" type="vector3" />
    <output name="p1" type="vector3" />
    <output name="p2" type="vector3" />
    <output name="p3" type="vector3" />
  </nodedef>
  <nodedef name="kma_color_hextiling" node="kma_color_hextiling" nodegroup="karma">
    <input name="file" type="filename" value="" />
    <input name="texcoord" type="vector2" defaultgeomprop="UV0" />
    <input name="size" type="float" value="1" />
    <input name="scale" type="float" value="1" />
    <input name="rand_scale" type="float" value="0" />
    <input name="rot" type="float" value="0" />
    <input name="rand_rot" type="float" value="0.5" />
    <input name="contrast" type="float" value="0.5" />
    <input name="contrast_falloff" type="float" value="0.6" />
    <input name="weightexp" type="float" value="7" />
    <input name="seed" type="integer" value="0" />
    <input name="sourceColorSpace" type="string" value="auto" />
    <input name="normal" type="vector3" defaultgeomprop="Nworld" />
    <input name="tangent" type="vector3" defaultgeomprop="Tworld" />
    <input name="bitangent" type="vector3" defaultgeomprop="Bworld" />
    <input name="direction" type="vector3" value="0, 0, 0" />
    <output name="out" type="vector4" />
    <output name="weights" type="vector3" />
  </nodedef>
  <nodedef name="kma_normalmap_hextiling" node="kma_normalmap_hextiling" nodegroup="karma">
    <input name="file" type="filename" value="" />
    <input name="texcoord" type="vector2" defaultgeomprop="UV0" />
    <input name="size" type="float" value="1" />
    <input name="scale" type="float" value="1" />
    <input name="rand_scale" type="float" value="0" />
    <input name="rot" type="float" value="0" />
    <input name="rand_rot" type="float" value="0.5" />
    <input name="contrast" type="float" value="0.5" />
    <input name="contrast_falloff" type="float" value="0.6" />
    <input name="weightexp" type="float" value="7" />
    <input name="seed" type="integer" value="0" />
    <input name="height" type="float" value="0.1" />
    <input name="invert" type="integer" value="0" />
    <input name="space" type="string" value="tangent" />
    <input name="normal" type="vector3" defaultgeomprop="Nworld" />
    <input name="tangent" type="vector3" defaultgeomprop="Tworld" />
    <input name="bitangent" type="vector3" defaultgeomprop="Bworld" />
    <input name="direction" type="vector3" value="0, 0, 0" />
    <output name="out" type="vector3" />
    <output name="weights" type="vector3" />
  </nodedef>
  <nodedef name="kma_hextiled_triplanar_color" node="kma_hextiled_triplanar_color" nodegroup="karma">
    <input name="file" type="filename" value="" />
    <input name="size" type="float" value="1" />
    <input name="scale" type="float" value="1" />
    <input name="rand_scale" type="float" value="0" />
    <input name="rot" type="float" value="0" />
    <input name="rand_rot" type="float" value="0.5" />
    <input name="seed" type="integer" value="0" />
    <input name="contrast" type="float" value="0.5" />
    <input name="contrast_falloff" type="float" value="0.6" />
    <input name="weightexp" type="float" value="7" />
    <input name="blend" type="float" value="0.02" />
    <input name="sourceColorSpace" type="string" value="auto" />
    <input name="position" type="vector3" defaultgeomprop="Pobject" />
    <input name="normal" type="vector3" defaultgeomprop="Nobject" />
    <input name="tangent" type="vector3" defaultgeomprop="Tobject" />
    <input name="bitangent" type="vector3" defaultgeomprop="Bobject" />
    <output name="out" type="vector4" />
    <output name="weights" type="vector3" />
  </nodedef>
  <nodedef name="kma_hextiled_triplanar_normal" node="kma_hextiled_triplanar_normal" nodegroup="karma">
    <input name="file" type="filename" value="" />
    <input name="size" type="float" value="1" />
    <input name="scale" type="float" value="1" />
    <input name="rand_scale" type="float" value="0" />
    <input name="rot" type="float" value="0" />
    <input name="rand_rot" type="float" value="0.5" />
    <input name="seed" type="integer" value="0" />
    <input name="contrast" type="float" value="0.5" />
    <input name="contrast_falloff" type="float" value="0.6" />
    <input name="weightexp" type="float" value="7" />
    <input name="blend" type="float" value="0.02" />
    <input name="height" type="float" value="0.1" />
    <input name="invert" type="integer" value="0" />
    <input name="normal" type="vector3" defaultgeomprop="Nobject" />
    <input name="position" type="vector3" defaultgeomprop="Pobject" />
    <output name="out" type="vector3" />
    <output name="weights" type="vector3" />
  </nodedef>
  <nodedef name="kma_roommap" node="kma_roommap" nodegroup="karma">
    <input name="sourceColorSpace" type="string" value="auto" />
    <input name="file" type="filename" value="karma/roommap_debug.exr" />
    <input name="room_offset" type="integer" value="0" />
    <input name="room_uniform_scale" type="float" value="1" />
    <input name="room_scale" type="vector3" value="1, 1, 1" />
    <input name="window_shift" type="vector2" value="0, 0" />
    <input name="slice_offset" type="integer" value="0" />
    <input name="slice1" type="integer" value="0" />
    <input name="slice1_position" type="vector3" value="0, 0, 0" />
    <input name="slice1_scale" type="vector2" value="1, 1" />
    <input name="slice1_offset" type="integer" value="0" />
    <input name="slice2" type="integer" value="0" />
    <input name="slice2_position" type="vector3" value="0, 0, 0.2" />
    <input name="slice2_scale" type="vector2" value="1, 1" />
    <input name="slice2_offset" type="integer" value="0" />
    <input name="slice3" type="integer" value="0" />
    <input name="slice3_position" type="vector3" value="0, 0, 0.4" />
    <input name="slice3_scale" type="vector2" value="1, 1" />
    <input name="slice3_offset" type="integer" value="0" />
    <input name="slice4" type="integer" value="0" />
    <input name="slice4_position" type="vector3" value="0, 0, 0.6" />
    <input name="slice4_scale" type="vector2" value="1, 1" />
    <input name="slice4_offset" type="integer" value="0" />
    <input name="fallback" type="color3" value="0, 0, 0" />
    <input name="position" type="vector3" value="0, 0, 0" />
    <input name="tangent" type="vector3" value="0, 0, 0" />
    <input name="bitangent" type="vector3" value="0, 0, 0" />
    <input name="mix_normal" type="float" value="0" />
    <input name="surf_normal" type="vector3" value="0, 0, 0" />
    <input name="worldspace" type="integer" value="1" />
    <output name="out" type="color3" />
    <output name="normal" type="vector3" />
    <output name="texcoord" type="vector2" />
  </nodedef>
  <nodedef name="kma_light_projection" node="kma_light_projection" nodegroup="karma">
    <input name="usecone" type="integer" value="1" />
    <input name="ortho" type="integer" value="0" />
    <input name="uscale" type="float" value="1" />
    <input name="vscale" type="float" value="1" />
    <input name="uoffset" type="float" value="0" />
    <input name="voffset" type="float" value="0" />
    <output name="uv" type="vector2" />
    <output name="z" type="float" />
    <output name="valid" type="integer" />
  </nodedef>
</materialx>
)";

/* Karma's node definitions (kKarmaDefinitions), nothing if they could not be read. */
const mx::DocumentPtr &KarmaDefinitions()
{
  static const mx::DocumentPtr karma = [] {
    mx::DocumentPtr doc = mx::createDocument();
    try {
      mx::readFromXmlString(doc, kKarmaDefinitions);
    }
    catch (const mx::Exception &e) {
      TF_CODING_ERROR("Could not read the Karma MaterialX node definitions: %s", e.what());
      return mx::DocumentPtr();
    }
    /* Not printed in the HD_CYCLES_MTLX_DEBUG documents, like the libraries from files. */
    doc->setSourceUri("hdCycles Karma definitions");
    return doc;
  }();
  return karma;
}

/* The standard MaterialX libraries with Karma's node definitions. */
const mx::DocumentPtr &Libraries()
{
  static const mx::DocumentPtr libraries = []() -> mx::DocumentPtr {
    const mx::DocumentPtr &stdLibraries = HdMtlxStdLibraries();
    if (!stdLibraries || !KarmaDefinitions()) {
      return stdLibraries;
    }
    mx::DocumentPtr doc = mx::createDocument();
    doc->importLibrary(stdLibraries);
    doc->importLibrary(KarmaDefinitions());
    /* Build the lookup cache now: the documents share it, read only. */
    doc->getMatchingNodeDefs("");
    return doc;
  }();
  return libraries;
}

/* The libraries without node definitions and implementations, except the material ones. */
const mx::DocumentPtr &LibraryBase()
{
  static const mx::DocumentPtr base = [] {
    mx::DocumentPtr doc = mx::createDocument();
    if (!Libraries()) {
      return doc;
    }
    for (const mx::ElementPtr &e : Libraries()->getChildren()) {
      const std::string &name = e->getName();
      if (!(e->isA<mx::NodeDef>() || e->isA<mx::NodeGraph>() || e->isA<mx::Implementation>()) ||
          name == "ND_surface" || name == "ND_surfacematerial" || name == "ND_volumematerial")
      {
        doc->addChildOfCategory(e->getCategory(), name)->copyContentFrom(e);
      }
    }
    return doc;
  }();
  return base;
}

/* What HdMtlx copies into the document and validates, instead of the whole libraries (~70 ms
 * per material): the base and all node definitions of the categories of the network's nodes,
 * with their inherited ones. The document then refers to the libraries as its data library,
 * where the definitions and implementations of library node graphs are found. */
mx::DocumentPtr NetworkLibrary(HdMaterialNetworkInterface &networkInterface,
                               const mx::DocumentPtr &libraries)
{
  mx::DocumentPtr lib = mx::createDocument();
  lib->importLibrary(LibraryBase());
  for (const TfToken &nodeName : networkInterface.GetNodeNames()) {
    const mx::NodeDefPtr nodeDef = libraries->getNodeDef(
        HdMtlxGetNodeDefName(networkInterface.GetNodeType(nodeName).GetString()));
    if (!nodeDef) {
      continue;
    }
    /* All of the category, as HdMtlx and the validation match nodes to them. */
    for (const mx::NodeDefPtr &def : libraries->getMatchingNodeDefs(nodeDef->getNodeString())) {
      for (mx::ElementPtr e = def; e && !lib->getChild(e->getName()); e = e->getInheritsFrom()) {
        lib->addChildOfCategory(e->getCategory(), e->getName())->copyContentFrom(e);
      }
    }
  }
  return lib;
}

/* The node of the document that the terminal connects to. */
mx::NodePtr FindTerminalNode(const mx::DocumentPtr &doc, const std::string &name)
{
  if (mx::NodePtr node = doc->getNode(name)) {
    return node;
  }
  for (const mx::NodePtr &material : doc->getMaterialNodes()) {
    /* A material-typed shader (LamaSurface) is what the wrapper connects, not the wrapper. */
    if (material->getCategory() != "surfacematerial" &&
        material->getCategory() != "volumematerial")
    {
      continue;
    }
    for (const mx::InputPtr &input : material->getInputs()) {
      if (mx::NodePtr node = input->getConnectedNode()) {
        return node;
      }
    }
  }
  return nullptr;
}

/* A float, color or string array as a MaterialX array value, empty for other values. */
std::string MtlxArrayString(const VtValue &value)
{
  std::vector<std::string> items;
  if (value.IsHolding<VtFloatArray>()) {
    for (const float f : value.UncheckedGet<VtFloatArray>()) {
      items.push_back(TfStringPrintf("%.9g", f));
    }
  }
  else if (value.IsHolding<VtVec3fArray>()) {
    for (const GfVec3f &c : value.UncheckedGet<VtVec3fArray>()) {
      for (int i = 0; i < 3; ++i) {
        items.push_back(TfStringPrintf("%.9g", c[i]));
      }
    }
  }
  else if (value.IsHolding<VtTokenArray>()) {
    for (const TfToken &token : value.UncheckedGet<VtTokenArray>()) {
      items.push_back(token.GetString());
    }
  }
  else if (value.IsHolding<VtStringArray>()) {
    items.assign(value.UncheckedGet<VtStringArray>().begin(),
                 value.UncheckedGet<VtStringArray>().end());
  }
  return TfStringJoin(items, ", ");
}

/* HdMtlx (USD 26.05) names a document node after the last element of its path, and adds a node
 * with the name of an earlier node to that node: nodes of nested NodeGraphs with one name (the
 * mtlxswitch1 of kma_pyrofirecolor and of kma_pyrosmokecolor) became one node with the inputs of
 * both. Rename those nodes after their whole path, as later USD does, except `keep`, which the
 * caller names. The parent path stays, which HdMtlx names the node graph after. */
HdContainerDataSourceHandle UniqueNodeNames(const SdfPath &materialId,
                                            const HdContainerDataSourceHandle &network,
                                            const HdContainerDataSourceHandle &primContainer,
                                            const TfToken &keep)
{
  HdDataSourceMaterialNetworkInterface networkInterface(materialId, network, primContainer);
  const TfTokenVector names = networkInterface.GetNodeNames();
  std::map<std::string, int> count;
  for (const TfToken &name : names) {
    ++count[SdfPath(name.GetString()).GetName()];
  }
  std::map<TfToken, TfToken> renamed;
  for (const TfToken &name : names) {
    const SdfPath path(name.GetString());
    /* UsdImaging names the nodes relative to the material (pyroshader/kma_pyrofirecolor1/ramp1)
     * or by absolute path, depending on the scene index path that built the network. */
    if (name != keep && path.IsPrimPath() && count[path.GetName()] > 1) {
      /* The new leaf must not be any node's leaf: HdMtlx merges by leaf. "/" and "_" both become
       * "_", and a top-level node's path is its leaf, so add a number when needed. */
      const std::string base = TfMakeValidIdentifier(TfStringTrimLeft(path.GetString(), "/"));
      std::string leaf = base;
      for (int i = 1; count.count(leaf); i++) {
        leaf = base + "_" + std::to_string(i);
      }
      count[leaf] = 1;
      renamed[name] = TfToken(path.GetParentPath().AppendChild(TfToken(leaf)).GetString());
    }
  }
  if (renamed.empty()) {
    return network;
  }

  for (const auto &[from, to] : renamed) {
    networkInterface.SetNodeType(to, networkInterface.GetNodeType(from));
    for (const TfToken &param : networkInterface.GetAuthoredNodeParameterNames(from)) {
      networkInterface.SetNodeParameterData(
          to, param, networkInterface.GetNodeParameterData(from, param));
    }
    for (const TfToken &input : networkInterface.GetNodeInputConnectionNames(from)) {
      networkInterface.SetNodeInputConnection(
          to, input, networkInterface.GetNodeInputConnection(from, input));
    }
    networkInterface.DeleteNode(from);
  }
  const auto renameNode = [&](TfToken &nodeName) {
    const auto it = renamed.find(nodeName);
    if (it == renamed.end()) {
      return false;
    }
    nodeName = it->second;
    return true;
  };
  for (const TfToken &name : names) {
    const auto it = renamed.find(name);
    const TfToken &node = it == renamed.end() ? name : it->second;
    for (const TfToken &input : networkInterface.GetNodeInputConnectionNames(node)) {
      HdMaterialNetworkInterface::InputConnectionVector connections =
          networkInterface.GetNodeInputConnection(node, input);
      bool changed = false;
      for (HdMaterialNetworkInterface::InputConnection &connection : connections) {
        changed |= renameNode(connection.upstreamNodeName);
      }
      if (changed) {
        networkInterface.SetNodeInputConnection(node, input, connections);
      }
    }
  }
  for (const TfToken &terminal : networkInterface.GetTerminalNames()) {
    auto [found, connection] = networkInterface.GetTerminalConnection(terminal);
    if (found && renameNode(connection.upstreamNodeName)) {
      networkInterface.SetTerminalConnection(terminal, connection);
    }
  }
  return networkInterface.Finish();
}

/* The MaterialX document of a terminal node and its upstream nodes, and the terminal's node in
 * it. */
mx::NodePtr CreateDocument(HdDataSourceMaterialNetworkInterface &networkInterface,
                           const mx::DocumentPtr &libraries,
                           const SdfPath &materialId,
                           const TfToken &terminalNode,
                           const TfToken &terminalName,
                           mx::DocumentPtr &doc)
{
  static const bool debug = TfGetenvBool("HD_CYCLES_MTLX_DEBUG", false);
  /* Karma Material Properties (karma:<property>, read from the network, see
   * GetKarmaMaterialSettings()) are no inputs of the node definitions: HdMtlx would add them to
   * the document, and its validation warns about the ones it declares otherwise. */
  for (const TfToken &nodeName : networkInterface.GetNodeNames()) {
    const bool ramp = networkInterface.GetNodeType(nodeName).GetString().starts_with("kma_ramp_");
    for (const TfToken &param : networkInterface.GetAuthoredNodeParameterNames(nodeName)) {
      if (param.GetString().starts_with("karma:")) {
        networkInterface.DeleteNodeParameter(nodeName, param);
        continue;
      }
      /* HdMtlx writes the authored asset path (HdMtlxConvertToString), so Cycles would open a
       * relative one from the working directory: write the resolved path, which UsdUVTexture
       * reads (node_util.cpp). Unresolved paths stay as is, and so do op: paths and tile tokens
       * the resolver dropped, which the image code keys on (houdini_image.cpp, material.cpp). */
      HdMaterialNetworkInterface::NodeParamData data = networkInterface.GetNodeParameterData(
          nodeName, param);
      if (data.value.IsHolding<SdfAssetPath>()) {
        const SdfAssetPath &asset = data.value.UncheckedGet<SdfAssetPath>();
        const std::string &authored = asset.GetAssetPath();
        const std::string resolved = asset.GetResolvedPath();
        const auto dropped = [&](const char *token) {
          return authored.find(token) != std::string::npos &&
                 resolved.find(token) == std::string::npos;
        };
        if (!resolved.empty() && !authored.starts_with("op:") && !dropped("<UDIM>") &&
            !dropped("<UVTILE>"))
        {
          data.value = VtValue(SdfAssetPath(resolved, resolved));
          networkInterface.SetNodeParameterData(nodeName, param, data);
        }
      }
      /* HdMtlx writes arrays as empty strings: write those of Karma's ramps as MaterialX does. */
      else if (const std::string arrayString = ramp ? MtlxArrayString(data.value) : "";
               !arrayString.empty())
      {
        data.value = VtValue(arrayString);
        networkInterface.SetNodeParameterData(nodeName, param, data);
      }
    }
  }
  try {
    doc = HdMtlxCreateMtlxDocumentFromHdMaterialNetworkInterface(
        &networkInterface,
        terminalNode,
        networkInterface.GetNodeInputConnectionNames(terminalNode),
        NetworkLibrary(networkInterface, libraries));
  }
  catch (const mx::Exception &e) {
    TF_WARN("Could not create a MaterialX document for %s: %s", materialId.GetText(), e.what());
    return nullptr;
  }
  if (!doc) {
    return nullptr;
  }
  doc->setDataLibrary(libraries);
  if (debug) {
    mx::XmlWriteOptions options;
    options.writeXIncludeEnable = false;
    options.elementPredicate = [](const mx::ConstElementPtr &element) {
      return !element->hasSourceUri();
    };
    fprintf(stderr,
            "[hdCycles] MaterialX document for %s %s:\n%s\n",
            materialId.GetText(),
            terminalName.GetText(),
            mx::writeToXmlString(doc, &options).c_str());
  }

  const mx::NodePtr node = FindTerminalNode(doc, HdMtlxCreateNameFromPath(SdfPath(terminalNode)));
  if (!node) {
    TF_WARN("No MaterialX terminal node for %s %s", materialId.GetText(), terminalName.GetText());
  }
  else if (terminalName == MaterialXTokens->displacement &&
           HdMtlxGetNodeDefName(networkInterface.GetNodeType(terminalNode).GetString()) ==
               "ND_displacement_vector3")
  {
    /* HdMtlx writes a literal vector as a string. Preserve the authored overload so a
     * rough match cannot select scalar displacement and read only the first component. */
    node->setNodeDefString("ND_displacement_vector3");
  }
  return node;
}

}  // namespace

const TfTokenVector &MaterialXRenderContexts()
{
  static const TfTokenVector contexts = {MaterialXTokens->mtlx, MaterialXTokens->kma};
  return contexts;
}

bool IsMaterialXNodeId(const std::string &id)
{
  return TfStringStartsWith(id, "ND_") ||
         (KarmaDefinitions() && KarmaDefinitions()->getNodeDef(id) != nullptr);
}

/* A Karma Material Builder's MaterialX displacement under a native Karma Hair surface is a native
 * network, which links the MaterialX terminal. */
bool IsMaterialXNetwork(const HdMaterialNetworkSchema &network)
{
  HdMaterialNodeContainerSchema nodes = network.GetNodes();
  HdMaterialConnectionContainerSchema terminals = network.GetTerminals();
  bool any = false;
  for (const TfToken &terminalName : terminals.GetNames()) {
    HdMaterialConnectionSchema terminal = terminals.Get(terminalName);
    if (!terminal.GetUpstreamNodePath()) {
      continue;
    }
    HdMaterialNodeSchema node = nodes.Get(terminal.GetUpstreamNodePath()->GetTypedValue(0.0f));
    if (!node || !node.GetNodeIdentifier()) {
      continue;
    }
    if (!IsMaterialXNodeId(node.GetNodeIdentifier()->GetTypedValue(0.0f).GetString())) {
      return false;
    }
    any = true;
  }
  return any;
}

unique_ptr<ShaderGraph> BuildMaterialXShaderGraph(const SdfPath &materialId,
                                                  const HdMaterialNetworkSchema &network,
                                                  const HdContainerDataSourceHandle &primContainer)
{
  const mx::DocumentPtr &libraries = Libraries();
  if (!libraries) {
    TF_WARN("MaterialX libraries not found, can not translate %s", materialId.GetText());
    return nullptr;
  }

  HdDataSourceMaterialNetworkInterface networkInterface(
      materialId,
      UniqueNodeNames(materialId, network.GetContainer(), primContainer, TfToken()),
      primContainer);

  unique_ptr<ShaderGraph> graph = make_unique<ShaderGraph>();
  bool anyLinked = false;
  Val interior;

  for (const TfToken &terminalName : networkInterface.GetTerminalNames()) {
    const char *graphInput = terminalName == MaterialXTokens->surface      ? "Surface" :
                             terminalName == MaterialXTokens->displacement ? "Displacement" :
                             terminalName == MaterialXTokens->volume       ? "Volume" :
                                                                             nullptr;
    if (!graphInput) {
      continue;
    }
    const HdMaterialNetworkInterface::InputConnectionResult connection =
        networkInterface.GetTerminalConnection(terminalName);
    if (!connection.first) {
      continue;
    }
    mx::DocumentPtr doc;
    const mx::NodePtr node = CreateDocument(networkInterface,
                                            libraries,
                                            materialId,
                                            connection.second.upstreamNodeName,
                                            terminalName,
                                            doc);
    if (!node) {
      continue;
    }

    Translator translator(graph.get(), doc, materialId);
    translator.interiorVolume = terminalName == MaterialXTokens->surface;
    const Val result = translator.Eval(node, "out");
    translator.OutputAovInputs(node);
    if (translator.Interior().out) {
      interior = translator.Interior();
    }
    if (result.out) {
      graph->connect(result.out, graph->output()->input(graphInput));
      if (terminalName == MaterialXTokens->displacement) {
        graph->world_space_displacement_bump = true;
      }
      anyLinked = true;
    }
  }

  /* The interior volume of the surface is the material's volume, unless one is authored. */
  if (interior.out) {
    ShaderInput *volume = graph->output()->input("Volume");
    if (volume->link) {
      MaterialWarning("MaterialX material " + materialId.GetString() +
                      ": the volume terminal replaces the interior volume of the surface "
                      "(transmission_depth, attenuation)");
    }
    else {
      graph->connect(interior.out, volume);
    }
  }

  if (!anyLinked) {
    return nullptr;
  }
  return graph;
}

struct MaterialXLinkCache {
  /* Document node and its translator (which caches the outputs) per network node, no
   * translator when the node has no document. */
  std::map<TfToken, std::pair<mx::NodePtr, std::unique_ptr<Translator>>> nodes;
};

bool LinkMaterialXNode(ShaderGraph *graph,
                       const SdfPath &materialId,
                       const HdMaterialNetworkSchema &network,
                       const HdContainerDataSourceHandle &primContainer,
                       const TfToken &nodeName,
                       const TfToken &outputName,
                       ShaderInput *input,
                       std::shared_ptr<MaterialXLinkCache> &cache,
                       const float lightConeAngleDeg)
{
  const mx::DocumentPtr &libraries = Libraries();
  if (!libraries) {
    return false;
  }
  if (!cache) {
    cache = std::make_shared<MaterialXLinkCache>();
  }
  auto [it, inserted] = cache->nodes.try_emplace(nodeName);
  auto &[node, translator] = it->second;
  if (inserted) {
    HdDataSourceMaterialNetworkInterface networkInterface(
        materialId,
        UniqueNodeNames(materialId, network.GetContainer(), primContainer, nodeName),
        primContainer);
    mx::DocumentPtr doc;
    node = CreateDocument(networkInterface, libraries, materialId, nodeName, nodeName, doc);
    if (node) {
      translator = make_unique<Translator>(graph, doc, materialId, lightConeAngleDeg);
    }
  }
  if (!translator) {
    return false;
  }
  const bool linked = translator->LinkOutput(
      node, outputName.IsEmpty() ? "out" : outputName.GetString(), input);
  if (input == graph->output()->input("Surface")) {
    /* The kma aov:<name> inputs of the surface, as on the MaterialX path. */
    translator->OutputAovInputs(node);
  }
  return linked;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
