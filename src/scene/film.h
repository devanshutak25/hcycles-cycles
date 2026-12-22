/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "scene/pass.h"

#include "kernel/types.h"

#include "graph/node.h"

#include "util/string.h"
#include "util/vector.h"

CCL_NAMESPACE_BEGIN

class Device;
class DeviceScene;
class Integrator;
class Scene;

enum FilterType {
  FILTER_BOX,
  FILTER_GAUSSIAN,
  FILTER_BLACKMAN_HARRIS,

  FILTER_NUM_TYPES,
};

/* hdCycles: the light path expressions of the PASS_LPE passes compiled into the kernel tables
 * (film_lpe.cpp), see LpeEventKind in kernel/types.h. */
struct LpeTables {
  /* lpe_transition: LPE_STATE_DEAD or the next state, num_classes() per state. */
  vector<uint> transition;
  /* lpe_rule_range: the first rule and the number of rules, per state. */
  vector<uint2> rule_range;
  /* lpe_rule: the pass offset and LpeRuleFlag. */
  vector<int2> rule;
  /* The tag of tag class i + 1. Class 0 is no tag, or one that no expression names. */
  vector<ustring> tags;
  /* The state after the camera event. */
  uint start = LPE_STATE_DEAD;
  /* LPE_LABEL_NUM while an expression names a label (coat, sss), else 1. */
  int num_labels = 1;
  int num_rules = 0;

  int num_tags() const
  {
    return int(tags.size()) + 1;
  }
  int num_classes() const
  {
    return LPE_EVENT_NUM * num_tags() * num_labels;
  }
};

/* An expression as authored (Karma's syntax) and the passes that render it. */
struct LpeReading {
  /* PASS_LPE, or the pass that holds the light of the expression exactly. NONE: not read. */
  PassType type = PASS_NONE;
  /* PASS_LPE: the expression of its pass. A bad one stays here, lpe_errors() says what is wrong.
   */
  string lpe;
  /* `shadow;X`, made of X (in `lpe`) and this `unoccluded;X`, else empty. */
  string unoccluded;
  /* `holdout;X`: the alpha is the coverage of the holdouts. */
  bool holdout = false;
  /* `!X`: the pass accumulates X, the reader writes 1 - X. */
  bool negated = false;
};
LpeReading lpe_read(const string &authored);
/* For each expression (as LpeReading holds them) why it renders black, else empty. */
vector<string> lpe_errors(const vector<string> &lpes);
/* Why an expression that OSL compiles does not render as written, else empty: `|` joins only the
 * two elements next to it (lpeparse.cpp parseCat), so `C[LO]|C.[LO]` is C([LO]|C).[LO] (black),
 * and an expression that starts with a group ends with it, so `(C<RD>L)|(C<RG>L)` is C<RD>L. */
string lpe_pitfall(const string &lpe);

/* Compile the expressions (Karma syntax) written at the pass offsets. An invalid one is left out
 * with a warning. `errors` gets one entry per expression: empty when it compiled, else why not. */
void lpe_compile(const vector<std::pair<ustring, int>> &lpes,
                 LpeTables &tables,
                 vector<string> *errors = nullptr);
/* The quoted tags ('key') of an expression. */
vector<ustring> lpe_quoted_tags(const ustring &lpe);
/* Whether a valid prefix of the expression is `unoccluded;` (KERNEL_FEATURE_LPE_UNOCCLUDED). */
bool lpe_is_unoccluded(const ustring &lpe);
/* Whether the expression parses, i.e. turns on the LPE kernel features. */
bool lpe_is_valid(const ustring &lpe);
/* Whether a valid prefix of the expression is `holdout;` (KERNEL_FEATURE_LPE_HOLDOUT). */
bool lpe_is_holdout(const ustring &lpe);

class Film : public Node {
 public:
  NODE_DECLARE

  NODE_SOCKET_API(float, exposure)
  NODE_SOCKET_API(float, pass_alpha_threshold)

  NODE_SOCKET_API(PassType, display_pass)
  NODE_SOCKET_API(bool, show_active_pixels)

  NODE_SOCKET_API(FilterType, filter_type)
  NODE_SOCKET_API(float, filter_width)

  NODE_SOCKET_API(float, mist_start)
  NODE_SOCKET_API(float, mist_depth)
  NODE_SOCKET_API(float, mist_falloff)

  NODE_SOCKET_API(CryptomatteType, cryptomatte_passes)
  NODE_SOCKET_API(int, cryptomatte_depth)

  /* Refracted Cryptomatte (PASS_CRYPTOMATTE_REFRACT): types and passes (two ranks each) like the
   * ones above, whether external reflections of pass-through surfaces pass too, and whether
   * samples weigh the luminance of their throughput (else 1). */
  NODE_SOCKET_API(CryptomatteType, cryptomatte_refract_passes)
  NODE_SOCKET_API(int, cryptomatte_refract_depth)
  NODE_SOCKET_API(bool, use_cryptomatte_refract_reflect)
  NODE_SOCKET_API(bool, use_cryptomatte_refract_weight)

  /* Deep output (PASS_DEEP): relative depth within which hits of an object share a deep sample,
   * or an absolute depth when deep_z_bias > 0 (Karma's DCM Z-Bias), holdouts left out of the
   * deep samples, and the depth range of world volumes (volumes with nothing behind) in mean free
   * paths. */
  NODE_SOCKET_API(float, deep_z_tolerance)
  NODE_SOCKET_API(float, deep_z_bias)
  NODE_SOCKET_API(bool, deep_exclude_holdouts)
  NODE_SOCKET_API(float, deep_world_depth)

  /* Approximate shadow catcher pass into its matte pass, so that both artificial objects and
   * shadows can be alpha-overed onto a backdrop. */
  NODE_SOCKET_API(bool, use_approximate_shadow_catcher)

  NODE_SOCKET_API(bool, use_sample_count)

  NODE_SOCKET_API(bool, denoising_pass_follow_reflections);
  NODE_SOCKET_API(bool, denoising_pass_use_albedo_roughness_weighting);

 private:
  size_t filter_table_offset_;
  bool prev_have_uv_pass = false;
  bool prev_have_motion_pass = false;
  bool prev_have_ao_pass = false;
  /* hdCycles: light groups with a pass, numbered before the tags of light path expressions. */
  int num_lightgroup_passes_ = 0;

 public:
  Film();
  ~Film() override;

  /* add default passes to scene */
  static void add_default(Scene *scene);

  void device_update(Device *device, DeviceScene *dscene, Scene *scene);
  void device_free(Device *device, DeviceScene *dscene, Scene *scene);

  int get_aov_offset(Scene *scene, string name, bool &is_color);

  bool update_lightgroups(Scene *scene);

  /* hdCycles: whether light group and light passes with the denoised mode are denoised
   * (Pass::is_denoised_on_request). DLSS and the denoiser upscale only denoise the combined
   * pass: these stay noisy with them. */
  static bool use_lightgroup_denoise(const Integrator *integrator);

  /* Update passes so that they contain all passes required for the configured functionality. */
  void update_passes(Scene *scene);

  uint64_t get_kernel_features(const Scene *scene) const;

 private:
  void add_auto_pass(Scene *scene, PassType type, const char *name = nullptr);
  void add_auto_pass(Scene *scene, PassType type, PassMode mode, const char *name = nullptr);
  void remove_auto_passes(Scene *scene);
  void finalize_passes(Scene *scene, const bool use_denoise);
  /* hdCycles: upload the light path expressions of the noisy PASS_LPE passes (film_lpe.cpp). */
  void device_update_lpe(DeviceScene *dscene,
                         const Scene *scene,
                         const vector<std::pair<ustring, int>> &lpes);
};

CCL_NAMESPACE_END
