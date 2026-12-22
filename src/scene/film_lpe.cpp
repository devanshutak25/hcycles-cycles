/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

/* hdCycles: light path expressions (PASS_LPE).
 *
 * All expressions are compiled by OSL into one DFA. The kernel does not feed it symbols: every
 * event is folded into one transition per DFA state and event class, see LpeEventKind. Only the
 * states between events are kept, numbered from the start state by a breadth-first walk. */

#include "scene/devicescene.h"
#include "scene/film.h"
#include "scene/scene.h"

#include "util/log.h"
#include "util/map.h"

#ifdef WITH_OSL
#  include <OSL/accum.h>
#  include <OSL/oslclosure.h>
#endif

#include <algorithm>

CCL_NAMESPACE_BEGIN

/* Karma's BSDF labels, by LpeLabel. */
static const char *const lpe_label_names[LPE_LABEL_NUM] = {"", "coat", "sss"};

static int lpe_label_index(const string &name)
{
  for (int i = 1; i < LPE_LABEL_NUM; i++) {
    if (name == lpe_label_names[i]) {
      return i;
    }
  }
  return LPE_LABEL_NONE;
}

vector<ustring> lpe_quoted_tags(const ustring &lpe)
{
  vector<ustring> tags;
  const string &s = lpe.string();
  for (size_t begin = s.find('\''); begin != string::npos; begin = s.find('\'', begin + 1)) {
    const size_t end = s.find('\'', begin + 1);
    if (end == string::npos) {
      break;
    }
    /* shortcut: a quoted label name is never a tag, so `<..'coat'>` cannot match an object tagged
     * coat. Find the slot of each name if a scene needs such a tag. */
    const string name = s.substr(begin + 1, end - begin - 1);
    if (lpe_label_index(name) == LPE_LABEL_NONE) {
      tags.push_back(ustring(name));
    }
    begin = end;
  }
  return tags;
}

/* What OSL's parser accepts but its compiler crashes on (nothing at all, an empty group, an event
 * repeated 0 times, groups nested so deep that the stack overflows) or needs minutes and gigabytes
 * for. Empty when neither.
 * shortcut: only single repetitions are limited. Nested ones and `C.*D.{14}L`, which needs a state
 * per combination, still take minutes in OSL. Limit its states if a scene needs such a one. */
static string lpe_osl_unsafe(const string &expr)
{
  /* No path has more bounces (Blender's limit). */
  const int max_repeat = 1024;
  const int max_nested = 256;
  if (expr.empty()) {
    return "empty expression";
  }
  bool quoted = false;
  int nested = 0;
  for (size_t i = 0; i < expr.size(); i++) {
    quoted ^= expr[i] == '\'';
    if (quoted) {
      continue;
    }
    if (expr[i] == '(' || expr[i] == '[') {
      if (++nested > max_nested) {
        return "more than " + std::to_string(max_nested) + " nested groups";
      }
    }
    else if (expr[i] == ')' || expr[i] == ']') {
      /* A stray one inside `<...>` is a symbol. */
      nested = max(nested - 1, 0);
    }
    if (expr.compare(i, 2, "()") == 0) {
      return "the group () is empty";
    }
    if (expr[i] == '{') {
      /* {n}, {n,} or {n,m}, the last number is the most repetitions. */
      int count = -1;
      for (i++; i < expr.size() && (isdigit(uchar(expr[i])) || expr[i] == ','); i++) {
        if (expr[i] == ',') {
          count = -1;
          continue;
        }
        count = max(count, 0) * 10 + (expr[i] - '0');
        if (count > max_repeat) {
          return "more than " + std::to_string(max_repeat) + " repetitions";
        }
      }
      if (count == 0) {
        return "an event is repeated 0 times";
      }
      i--;
    }
  }
  return string();
}

/* Split the prefixes off. Only `unoccluded;` and `holdout;` (Karma's alias `holdouts;`) are known
 * to the kernel. `shadow;` is bound by the caller as an X and unoccluded;X pass pair. */
static bool lpe_split_prefix(const string &lpe, string &expr, int &flags, string &error)
{
  bool unoccluded = false;
  bool holdout = false;
  /* Internal, Hydra's alpha of `holdout;` render vars: `holdoutcoverage;C`. */
  bool coverage = false;
  size_t begin = 0;
  for (size_t end = lpe.find(';'); end != string::npos; end = lpe.find(';', begin)) {
    const string prefix = lpe.substr(begin, end - begin);
    if (prefix == "unoccluded") {
      unoccluded = true;
    }
    else if (prefix == "holdout" || prefix == "holdouts") {
      holdout = true;
    }
    else if (prefix == "holdoutcoverage") {
      coverage = true;
    }
    else {
      error = "the prefix " + prefix + "; is not supported";
      return false;
    }
    begin = end + 1;
  }
  /* `!X` (Karma's alpha form) accumulates X, the caller writes 1 - X (hydra/output_driver.cpp). */
  expr = lpe.substr((begin < lpe.size() && lpe[begin] == '!') ? begin + 1 : begin);
  error = lpe_osl_unsafe(expr);
  if (!error.empty()) {
    return false;
  }
  flags = coverage ? LPE_RULE_HOLDOUT_COVERAGE :
                     (unoccluded ? LPE_RULE_UNOCCLUDED : LPE_RULE_NORMAL) << (holdout ? 2 : 0);
  return true;
}

/* The expression names the albedo or background event, A or B (outside quoted tags and labels). */
static bool lpe_names_a_or_b(const string &expr)
{
  bool quoted = false;
  for (const char c : expr) {
    if (c == '\'' || c == '"') {
      quoted = !quoted;
    }
    else if ((c == 'A' || c == 'B') && !quoted) {
      return true;
    }
  }
  return false;
}

bool lpe_is_unoccluded(const ustring &lpe)
{
  string expr;
  string error;
  int flags;
  return lpe_split_prefix(lpe.string(), expr, flags, error) &&
         (flags & (LPE_RULE_UNOCCLUDED | LPE_RULE_HOLDOUT_UNOCCLUDED));
}

bool lpe_is_valid(const ustring &lpe)
{
  string expr;
  string error;
  int flags;
  if (!lpe_split_prefix(lpe.string(), expr, flags, error)) {
    return false;
  }
#ifdef WITH_OSL
  /* shortcut: a parse check, an expression that only fails the state limit at compile time still
   * counts. */
  OSL::AccumAutomata dfa;
  dfa.addEventType(ustring("A"));
  return dfa.addRule(expr.c_str(), 0) != nullptr;
#else
  return false;
#endif
}

bool lpe_is_holdout(const ustring &lpe)
{
  string expr;
  string error;
  int flags;
  return lpe_split_prefix(lpe.string(), expr, flags, error) &&
         (flags & (LPE_RULE_HOLDOUT | LPE_RULE_HOLDOUT_UNOCCLUDED));
}

LpeReading lpe_read(const string &authored)
{
  /* Without spaces, but in quoted tags, which keep them (tag "key light"): one pass per distinct
   * expression. */
  string lpe;
  bool quoted = false;
  for (const char c : authored) {
    quoted ^= c == '\'';
    if (c != ' ' || quoted) {
      lpe += c;
    }
  }

  LpeReading reading;
  /* The expressions of Karma's AOVs that a Cycles pass holds exactly. Seen directly are lights,
   * geometry lights and the dome (visible lights pass), and the other emissive objects (emission
   * pass, without the lights then). */
  static const map<string, PassType> passes = {
      {"C.*[LO]", PASS_COMBINED},
      {"CL", PASS_VISIBLE_LIGHTS},
      {"C<L>", PASS_VISIBLE_LIGHTS},
      {"CO", PASS_EMISSION},
      {"C<O>", PASS_EMISSION},
  };
  const auto pass = passes.find(lpe);
  if (pass != passes.end()) {
    reading.type = pass->second;
    return reading;
  }

  reading.lpe = lpe;
  /* `shadow;X`, `holdout;shadow;X` or `holdouts;shadow;X`. */
  const string shadow = "shadow;";
  const size_t at = lpe.find(shadow);
  if (at != string::npos) {
    const string prefix = lpe.substr(0, at);
    const string expr = lpe.substr(at + shadow.size());
    if (prefix.empty() || prefix == "holdout;" || prefix == "holdouts;") {
      reading.lpe = prefix + expr;
      reading.unoccluded = prefix + "unoccluded;" + expr;
    }
  }
  size_t begin = 0;
  for (size_t end; (end = reading.lpe.find(';', begin)) != string::npos; begin = end + 1) {
    const string prefix = reading.lpe.substr(begin, end - begin);
    reading.holdout |= prefix == "holdout" || prefix == "holdouts";
  }
  reading.negated = reading.lpe.compare(begin, 1, "!") == 0;
  return reading;
}

vector<string> lpe_errors(const vector<string> &lpes)
{
  /* One compile: the engine logs each dropped expression once (KNOWN_ISSUES #131). */
  vector<std::pair<ustring, int>> all;
  for (const string &lpe : lpes) {
    all.emplace_back(ustring(lpe), int(all.size()));
  }
  LpeTables tables;
  vector<string> errors;
  lpe_compile(all, tables, &errors);
  vector<bool> written(lpes.size(), false);
  for (const int2 &rule : tables.rule) {
    written[rule.x] = true;
  }
  /* Parse errors, prefixes, the rule and state limits come from the compile; an expression that
   * compiled but is in no state's rules can never match. */
  for (size_t i = 0; i < lpes.size(); i++) {
    if (!written[i] && errors[i].empty()) {
      errors[i] = "it can never match a light path";
    }
  }
  return errors;
}

string lpe_pitfall(const string &lpe)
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
  /* End of the leading group when the expression starts with one. */
  size_t leading_end = string::npos;
  for (size_t i = 0; i < expr.size(); i++) {
    const char c = expr[i];
    if (c == '(') {
      groups.emplace_back();
      continue;
    }
    if (c == ')') {
      if (groups.size() < 2) {
        /* Unbalanced: the parser reports it. */
        return string();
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
      /* Modifiers of the element before. */
      continue;
    }
    /* An element: an event <...>, a list [...] (holding events), a quoted label or a symbol. */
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

void lpe_compile(const vector<std::pair<ustring, int>> &lpes,
                 LpeTables &tables,
                 vector<string> *errors)
{
  tables = LpeTables();

  if (errors) {
    errors->assign(lpes.size(), string());
  }
  auto fail = [&](const size_t i, const string &error) {
    LOG_WARNING << "Light path expression " << lpes[i].first << " ignored: " << error;
    if (errors) {
      (*errors)[i] = error;
    }
  };

#ifdef WITH_OSL
  /* shortcut: OSL parses the expressions, all our builds have it. Write a parser if a build
   * without OSL ships. */
  OSL::AccumAutomata dfa;
  const ustring event_a("A");
  dfa.addEventType(event_a);

  vector<int2> rules;
  /* The expression of each rule. */
  vector<size_t> rule_lpe;
  /* The expressions above the cap, in one warning. */
  string over_cap;
  for (size_t i = 0; i < lpes.size(); i++) {
    const auto &[lpe, offset] = lpes[i];
    string expr;
    string error;
    int flags;
    if (!lpe_split_prefix(lpe.string(), expr, flags, error)) {
      fail(i, error);
      continue;
    }
    if (rules.size() >= LPE_MAX_RULES) {
      if (errors) {
        (*errors)[i] = "more than " + std::to_string(LPE_MAX_RULES) + " expressions";
      }
      over_cap += (over_cap.empty() ? "" : ", ") + lpe.string();
      continue;
    }
    if (dfa.addRule(expr.c_str(), int(rules.size())) == nullptr) {
      fail(i, "parse error");
      continue;
    }
    rules.push_back(make_int2(
        offset, lpe_names_a_or_b(expr) ? flags | (flags << LPE_RULE_NAMED_SHIFT) : flags));
    rule_lpe.push_back(i);

    for (const ustring &tag : lpe_quoted_tags(lpe)) {
      if (std::find(tables.tags.begin(), tables.tags.end(), tag) == tables.tags.end()) {
        tables.tags.push_back(tag);
      }
    }
    for (int label = 1; label < LPE_LABEL_NUM; label++) {
      if (lpe.string().find(string("'") + lpe_label_names[label] + "'") != string::npos) {
        tables.num_labels = LPE_LABEL_NUM;
      }
    }
  }
  if (!over_cap.empty()) {
    LOG_WARNING << "Light path expressions above the limit of " << LPE_MAX_RULES
                << " ignored: " << over_cap;
  }
  if (rules.empty()) {
    return;
  }
  dfa.compile();

  /* Event type and scattering of each LpeEventKind. */
  using OSL::Labels;
  const ustring kind_symbols[LPE_EVENT_NUM][2] = {
      {Labels::CAMERA, Labels::NONE},
      {Labels::REFLECT, Labels::DIFFUSE},
      {Labels::REFLECT, Labels::GLOSSY},
      {Labels::TRANSMIT, Labels::DIFFUSE},
      {Labels::TRANSMIT, Labels::GLOSSY},
      {Labels::VOLUME, Labels::NONE},
      {Labels::LIGHT, Labels::NONE},
      {Labels::OBJECT, Labels::NONE},
      {Labels::BACKGROUND, Labels::NONE},
      {event_a, Labels::NONE},
  };
  /* The tag slot is always fed, so a label (`<...'coat'>`, `<RG.'coat'>`) is found in the slot
   * after it, as in Karma. The label slot only while an expression names a label. */
  const ustring no_tag("__");
  ustring label_symbols[LPE_LABEL_NUM];
  for (int label = 0; label < LPE_LABEL_NUM; label++) {
    label_symbols[label] = label ? ustring(lpe_label_names[label]) : no_tag;
  }
  const int num_tags = tables.num_tags();
  const int num_labels = tables.num_labels;
  const int num_classes = tables.num_classes();

  /* One event: type, scattering, tag, label, stop. Returns -1 when no expression can match. */
  auto feed = [&](int state, const int cls) {
    const int label = cls % num_labels;
    const int tag = (cls / num_labels) % num_tags;
    const int kind = cls / (num_labels * num_tags);
    const ustring symbols[5] = {kind_symbols[kind][0],
                                kind_symbols[kind][1],
                                tag ? tables.tags[tag - 1] : no_tag,
                                label_symbols[label],
                                Labels::STOP};
    for (int i = 0; i < 5 && state >= 0; i++) {
      if (i == 3 && num_labels == 1) {
        continue;
      }
      state = dfa.getTransition(state, symbols[i]);
    }
    return state;
  };

  /* Number the states reachable after the camera event. */
  map<int, uint> state_index;
  vector<int> states;
  auto index_of = [&](const int state) -> uint {
    if (state < 0) {
      return LPE_STATE_DEAD;
    }
    auto [it, inserted] = state_index.emplace(state, uint(states.size()));
    if (inserted) {
      states.push_back(state);
    }
    return it->second;
  };

  const uint start = index_of(feed(0, LPE_EVENT_C * num_tags * num_labels));
  if (start == LPE_STATE_DEAD) {
    return;
  }
  for (size_t i = 0; i < states.size(); i++) {
    for (int cls = 0; cls < num_classes; cls++) {
      tables.transition.push_back(index_of(feed(states[i], cls)));
      /* Index LPE_STATE_DEAD and above do not fit: stop before the table grows any further. */
      if (states.size() > LPE_MAX_STATES) {
        for (const size_t lpe : rule_lpe) {
          fail(lpe, "more than " + std::to_string(LPE_MAX_STATES) + " states");
        }
        tables = LpeTables();
        return;
      }
    }
  }

  for (const int state : states) {
    int count = 0;
    void *const *state_rules = dfa.getRulesInState(state, count);
    tables.rule_range.push_back(make_uint2(uint(tables.rule.size()), uint(count)));
    for (int i = 0; i < count; i++) {
      const int index = static_cast<const OSL::AccumRule *>(state_rules[i])->getOutputIndex();
      tables.rule.push_back(rules[index]);
    }
    /* By pass offset: the kernel merges the lists of several lobes per pass
     * (film_write_lpe_direct_light). */
    std::sort(tables.rule.end() - count, tables.rule.end(), [](const int2 &a, const int2 &b) {
      return a.x < b.x;
    });
  }

  tables.start = start;
  tables.num_rules = int(rules.size());
#else
  for (size_t i = 0; i < lpes.size(); i++) {
    fail(i, "Cycles was built without OSL");
  }
#endif
}

void Film::device_update_lpe(DeviceScene *dscene,
                             const Scene *scene,
                             const vector<std::pair<ustring, int>> &lpes)
{
  KernelFilm *kfilm = &dscene->data.film;

  LpeTables tables;
  if (!lpes.empty()) {
    lpe_compile(lpes, tables);
    LOG_INFO << "Light path expressions: " << tables.num_rules << " of " << lpes.size()
             << " compiled, " << tables.rule_range.size() << " states, " << tables.num_tags()
             << " tag classes";
  }

  kfilm->num_lightgroup_passes = num_lightgroup_passes_;
  kfilm->lpe_start = int(tables.start);
  kfilm->lpe_num_tags = tables.num_tags();
  kfilm->lpe_num_labels = tables.num_labels;
  kfilm->lpe_num_classes = tables.num_classes();

  if (tables.start == LPE_STATE_DEAD) {
    return;
  }

  auto upload = [](auto &device_vector, const auto &values) {
    auto *data = device_vector.alloc(values.size());
    std::copy(values.begin(), values.end(), data);
    device_vector.copy_to_device();
  };
  upload(dscene->lpe_transition, tables.transition);
  upload(dscene->lpe_rule_range, tables.rule_range);
  upload(dscene->lpe_rule, tables.rule);

  /* The tag class of each light group id. */
  vector<uint> tag_class(1, 0);
  for (const auto &[lightgroup, id] : scene->lightgroups) {
    if (size_t(id) >= tag_class.size()) {
      tag_class.resize(id + 1, 0);
    }
    const auto it = std::find(tables.tags.begin(), tables.tags.end(), lightgroup);
    tag_class[id] = (it == tables.tags.end()) ? 0 : uint(it - tables.tags.begin()) + 1;
  }
  upload(dscene->lpe_tag_class, tag_class);
}

CCL_NAMESPACE_END
