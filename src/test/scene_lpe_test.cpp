/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "scene/film.h"

CCL_NAMESPACE_BEGIN

/* One event, the way the kernel takes it. */
static uint lpe_walk(const LpeTables &tables, const uint state, const int kind, const int tag = 0)
{
  if (state == LPE_STATE_DEAD) {
    return state;
  }
  const int cls = (kind * tables.num_tags() + tag) * tables.num_labels;
  return tables.transition[state * tables.num_classes() + cls];
}

/* The pass offsets written in a state. */
static vector<int> lpe_offsets(const LpeTables &tables, const uint state)
{
  vector<int> offsets;
  if (state != LPE_STATE_DEAD) {
    const uint2 range = tables.rule_range[state];
    for (uint i = range.x; i < range.x + range.y; i++) {
      offsets.push_back(tables.rule[i].x);
    }
    std::sort(offsets.begin(), offsets.end());
  }
  return offsets;
}

TEST(scene_lpe, fold)
{
  LpeTables tables;
  lpe_compile({{ustring("C<RD>L"), 10},
               {ustring("C<RD>.+L"), 20},
               {ustring("C.*<L.'key'>"), 30},
               {ustring("CDL"), 40},
               {ustring("C.*O"), 50}},
              tables);
  ASSERT_NE(tables.start, LPE_STATE_DEAD);
  EXPECT_EQ(tables.num_rules, 5);
  ASSERT_EQ(tables.tags.size(), 1);
  EXPECT_EQ(tables.tags[0], ustring("key"));
  EXPECT_EQ(tables.num_classes(), LPE_EVENT_NUM * 2);
  const int key = 1;

  const uint rd = lpe_walk(tables, tables.start, LPE_EVENT_RD);
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, rd, LPE_EVENT_L, key)),
            vector<int>({10, 30, 40}));
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, rd, LPE_EVENT_L)), vector<int>({10, 40}));
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, rd, LPE_EVENT_O)), vector<int>({50}));

  /* D is RD or TD, not RG. */
  const uint td = lpe_walk(tables, tables.start, LPE_EVENT_TD);
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, td, LPE_EVENT_L)), vector<int>({40}));
  const uint rg = lpe_walk(tables, tables.start, LPE_EVENT_RG);
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, rg, LPE_EVENT_L)), vector<int>());

  /* Indirect. */
  const uint rd_rg = lpe_walk(tables, rd, LPE_EVENT_RG);
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, rd_rg, LPE_EVENT_L, key)), vector<int>({20, 30}));
  const uint rd_v = lpe_walk(tables, rd, LPE_EVENT_V);
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, rd_v, LPE_EVENT_L)), vector<int>({20}));

  /* A path no expression can match any more is dead, and stays dead. */
  LpeTables direct;
  lpe_compile({{ustring("C<RD>L"), 0}}, direct);
  const uint dead = lpe_walk(direct, direct.start, LPE_EVENT_RG);
  EXPECT_EQ(dead, LPE_STATE_DEAD);
  EXPECT_EQ(lpe_walk(direct, dead, LPE_EVENT_L), LPE_STATE_DEAD);
}

TEST(scene_lpe, prefix)
{
  LpeTables tables;
  lpe_compile({{ustring("unoccluded;C<RD>L"), 4}, {ustring("C<RD>L"), 8}}, tables);
  ASSERT_EQ(tables.num_rules, 2);
  const uint state = lpe_walk(tables, lpe_walk(tables, tables.start, LPE_EVENT_RD), LPE_EVENT_L);
  const uint2 range = tables.rule_range[state];
  ASSERT_EQ(range.y, 2);
  int flags = 0;
  for (uint i = range.x; i < range.x + range.y; i++) {
    flags |= (tables.rule[i].x == 4) ? tables.rule[i].y : 0;
  }
  EXPECT_EQ(flags, LPE_RULE_UNOCCLUDED);

  /* `holdout;` (or `holdouts;`) shifts the flags. */
  LpeTables holdout;
  lpe_compile({{ustring("holdout;C.*[LO]"), 4}, {ustring("holdouts;unoccluded;CDL"), 8}},
              holdout);
  ASSERT_EQ(holdout.num_rules, 2);
  const uint lit = lpe_walk(holdout, lpe_walk(holdout, holdout.start, LPE_EVENT_RD), LPE_EVENT_L);
  const uint2 lit_range = holdout.rule_range[lit];
  ASSERT_EQ(lit_range.y, 2);
  flags = 0;
  for (uint i = lit_range.x; i < lit_range.x + lit_range.y; i++) {
    flags |= holdout.rule[i].y << (holdout.rule[i].x == 8 ? 4 : 0);
  }
  EXPECT_EQ(flags, LPE_RULE_HOLDOUT | (LPE_RULE_HOLDOUT_UNOCCLUDED << 4));
  EXPECT_TRUE(lpe_is_unoccluded(ustring("holdout;unoccluded;CDL")));
  EXPECT_FALSE(lpe_is_unoccluded(ustring("holdout;CDL")));
  EXPECT_TRUE(lpe_is_holdout(ustring("holdouts;unoccluded;CDL")));
  EXPECT_FALSE(lpe_is_holdout(ustring("unoccluded;CDL")));

  /* The holdout coverage rule is in the state after the camera event. */
  LpeTables coverage;
  lpe_compile({{ustring("holdoutcoverage;C"), 4}, {ustring("holdout;C.*[LO]"), 8}}, coverage);
  ASSERT_EQ(coverage.num_rules, 2);
  const uint2 start_range = coverage.rule_range[coverage.start];
  ASSERT_EQ(start_range.y, 1);
  EXPECT_EQ(coverage.rule[start_range.x].x, 4);
  EXPECT_EQ(coverage.rule[start_range.x].y, LPE_RULE_HOLDOUT_COVERAGE);
}

/* Albedo and background events reach only the expressions that name A or B (s60: `C<RD>.*` took
 * the albedos and the background coverage too; Karma's does not). */
TEST(scene_lpe, named_a_b)
{
  LpeTables tables;
  lpe_compile({{ustring("C<RD>.*"), 4},
               {ustring("C<RD>A"), 8},
               {ustring("C<RD>'A'L"), 12},
               {ustring("C.*B"), 16}},
              tables);
  ASSERT_EQ(tables.num_rules, 4);
  /* The pass offsets an A or B write reaches after RD (the kernel's shifted rule mask). */
  const auto named = [&](const int kind) {
    const uint state = lpe_walk(tables, lpe_walk(tables, tables.start, LPE_EVENT_RD), kind);
    const uint2 range = tables.rule_range[state];
    int offsets = 0;
    for (uint i = range.x; i < range.x + range.y; i++) {
      if (tables.rule[i].y & (LPE_RULE_NORMAL << LPE_RULE_NAMED_SHIFT)) {
        offsets |= 1 << (tables.rule[i].x / 4);
      }
    }
    return offsets;
  };
  EXPECT_EQ(named(LPE_EVENT_A), 1 << 2);
  EXPECT_EQ(named(LPE_EVENT_B), 1 << 4);
  for (const int2 &rule : tables.rule) {
    EXPECT_TRUE(rule.y & LPE_RULE_NORMAL);
  }
}

TEST(scene_lpe, errors)
{
  LpeTables tables;
  vector<string> errors;
  lpe_compile({{ustring("C<RD"), 0},
               {ustring("shadow;C.*L"), 3},
               {ustring("!C<TG>*B"), 6},
               {ustring("CL"), 9}},
              tables,
              &errors);
  /* One entry per expression, empty when it compiled. */
  ASSERT_EQ(errors.size(), 4);
  EXPECT_FALSE(errors[0].empty());
  EXPECT_FALSE(errors[1].empty());
  EXPECT_TRUE(errors[2].empty());
  EXPECT_TRUE(errors[3].empty());
  EXPECT_EQ(tables.num_rules, 2);
  /* `!X` is accumulated as X. */
  const uint tg = lpe_walk(tables, tables.start, LPE_EVENT_TG);
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, lpe_walk(tables, tg, LPE_EVENT_TG), LPE_EVENT_B)),
            vector<int>({6}));
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, tables.start, LPE_EVENT_B)), vector<int>({6}));
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, tg, LPE_EVENT_L)), vector<int>());
  EXPECT_EQ(lpe_offsets(tables, lpe_walk(tables, tables.start, LPE_EVENT_L)), vector<int>({9}));

  /* Nothing valid: no tables, the path starts dead. */
  lpe_compile({{ustring("C<RD"), 0}}, tables);
  EXPECT_EQ(tables.start, LPE_STATE_DEAD);
  EXPECT_TRUE(tables.transition.empty());
}

/* Expressions with nothing in them, which OSL's compiler crashes on: each has its error. */
TEST(scene_lpe, unusable)
{
  vector<string> lpes = {"C()L",
                         "(())",
                         "()",
                         "C(<RD>|())L",
                         "C.{0}L",
                         "C.{0,0}L",
                         "C.{00}[LO]",
                         "C.{9999}L",
                         "C.{0,99999999999}L",
                         "C.{99999999999,}L",
                         "C(",
                         "C[",
                         "C<",
                         "C'",
                         "C{",
                         "C|",
                         "C.{",
                         "C.{}",
                         "C.{,}",
                         "|",
                         "*",
                         "foo;CDL",
                         ";",
                         ";CDL",
                         "shadow;CDL",
                         "!!CDL",
                         "C" + string(20000, '(') + "L" + string(20000, ')'),
                         string(20000, '['),
                         "C<" + string(20000, ')') + string(20000, '('),
                         "C" + string(20000, '[')};
  /* Closing brackets inside `<...>` close nothing. */
  string hidden = "C";
  for (int i = 0; i < 100; i++) {
    hidden += string(200, '(') + "<" + string(200, ')') + ">";
  }
  lpes.push_back(hidden);
  /* Prefixes with nothing after them. */
  for (const char *a : {"", "unoccluded;", "holdout;", "holdouts;", "shadow;", "foo;"}) {
    for (const char *b : {"", "unoccluded;", "holdout;", "shadow;", "!"}) {
      lpes.push_back(string(a) + b);
      lpes.push_back(string(a) + b + "()");
    }
  }
  vector<std::pair<ustring, int>> all;
  for (const string &lpe : lpes) {
    SCOPED_TRACE(lpe);
    LpeTables tables;
    vector<string> errors;
    lpe_compile({{ustring(lpe), 0}, {ustring("CDL"), 3}}, tables, &errors);
    EXPECT_FALSE(errors[0].empty());
    EXPECT_TRUE(errors[1].empty());
    EXPECT_EQ(tables.num_rules, 1);
    EXPECT_FALSE(lpe_is_valid(ustring(lpe)));
    all.emplace_back(ustring(lpe), int(all.size()));
  }
  /* All in one compile, as Film does it. */
  LpeTables tables;
  lpe_compile(all, tables);
  EXPECT_EQ(tables.num_rules, 0);

  /* Every short string of these characters: no crash. */
  const string chars = "CD<>[]()|*+{}!';.^0,";
  size_t num = 1;
  for (size_t length = 1; length <= 3; length++) {
    num *= chars.size();
    for (size_t n = 0; n < num; n++) {
      string lpe;
      for (size_t i = 0, digits = n; i < length; i++, digits /= chars.size()) {
        lpe += chars[digits % chars.size()];
      }
      for (const string &expr : {lpe, "C" + lpe + "L"}) {
        lpe_compile({{ustring(expr), 0}}, tables);
      }
    }
  }
}

/* What looks like them but is fine. */
TEST(scene_lpe, repetitions)
{
  LpeTables tables;
  lpe_compile({{ustring("C.{0,1}L"), 0},
               {ustring("C.{0,}L"), 3},
               {ustring("CD{10}L"), 6},
               {ustring("C.*<L.'()'>"), 9},
               {ustring("C.*<L.'{0}'>"), 12}},
              tables);
  EXPECT_EQ(tables.num_rules, 5);
}

/* Karma's prefixes and the passes that render them. */
TEST(scene_lpe, read)
{
  struct Case {
    const char *authored;
    PassType type;
    const char *lpe;
    const char *unoccluded;
    bool holdout;
    bool negated;
  };
  const Case cases[] = {
      {"C.*[LO]", PASS_COMBINED, "", "", false, false},
      {" C . * [LO] ", PASS_COMBINED, "", "", false, false},
      {"C<L>", PASS_VISIBLE_LIGHTS, "", "", false, false},
      {"CO", PASS_EMISSION, "", "", false, false},
      {"C <RD> L", PASS_LPE, "C<RD>L", "", false, false},
      {"C.*<L. 'key light'>", PASS_LPE, "C.*<L.'key light'>", "", false, false},
      {"!C.*[LO]", PASS_LPE, "!C.*[LO]", "", false, true},
      {"holdout;!CDL", PASS_LPE, "holdout;!CDL", "", true, true},
      {"unoccluded;CDL", PASS_LPE, "unoccluded;CDL", "", false, false},
      {"holdouts;CDL", PASS_LPE, "holdouts;CDL", "", true, false},
      {"holdout;C.*[LO]", PASS_LPE, "holdout;C.*[LO]", "", true, false},
      {"shadow;C.*[LO]", PASS_LPE, "C.*[LO]", "unoccluded;C.*[LO]", false, false},
      {"shadow; !CDL", PASS_LPE, "!CDL", "unoccluded;!CDL", false, true},
      {"holdouts;shadow;CDL", PASS_LPE, "holdouts;CDL", "holdouts;unoccluded;CDL", true, false},
      {"shadow;holdout;CDL", PASS_LPE, "holdout;CDL", "unoccluded;holdout;CDL", true, false},
      /* Bad ones stay as they are. */
      {"foo;shadow;CDL", PASS_LPE, "foo;shadow;CDL", "", false, false},
      {"shadow;", PASS_LPE, "", "unoccluded;", false, false},
      {"", PASS_LPE, "", "", false, false},
      {"  ", PASS_LPE, "", "", false, false},
  };
  for (const Case &c : cases) {
    SCOPED_TRACE(c.authored);
    const LpeReading reading = lpe_read(c.authored);
    EXPECT_EQ(reading.type, c.type);
    EXPECT_EQ(reading.lpe, c.lpe);
    EXPECT_EQ(reading.unoccluded, c.unoccluded);
    EXPECT_EQ(reading.holdout, c.holdout);
    EXPECT_EQ(reading.negated, c.negated);
  }
}

TEST(scene_lpe, never_matches)
{
  const vector<string> errors = lpe_errors({"C(", "CDL", "L", "unoccluded;"});
  ASSERT_EQ(errors.size(), 4);
  EXPECT_FALSE(errors[0].empty());
  EXPECT_TRUE(errors[1].empty());
  EXPECT_FALSE(errors[2].empty());
  EXPECT_FALSE(errors[3].empty());
}

/* What OSL reads differently from how it is written, next to the spelling that works. */
TEST(scene_lpe, pitfall)
{
  for (const char *lpe : {"C[LO]|C.[LO]", "(C<RD>L)|(C<RG>L)", "C(<RD>L|<RG>L)", "!C[LO]|C.[LO]"})
  {
    EXPECT_FALSE(lpe_pitfall(lpe).empty()) << lpe;
  }
  for (const char *lpe : {"C.{0,1}[LO]", "C(<RD>|<RG>)L", "C[<L.'a'><L.'b'>]", "C<RD>'wall'.*L"}) {
    EXPECT_TRUE(lpe_pitfall(lpe).empty()) << lpe;
  }
}

/* Above the cap: left out, one error each. */
TEST(scene_lpe, cap)
{
  vector<std::pair<ustring, int>> lpes;
  for (int i = 0; i <= LPE_MAX_RULES; i++) {
    lpes.emplace_back(ustring("C<RD>L"), 3 * i);
  }
  LpeTables tables;
  vector<string> errors;
  lpe_compile(lpes, tables, &errors);
  EXPECT_EQ(tables.num_rules, LPE_MAX_RULES);
  ASSERT_EQ(errors.size(), LPE_MAX_RULES + 1);
  EXPECT_TRUE(errors[LPE_MAX_RULES - 1].empty());
  EXPECT_FALSE(errors[LPE_MAX_RULES].empty());
}

TEST(scene_lpe, quoted_tags)
{
  EXPECT_EQ(lpe_quoted_tags(ustring("C<RD>'wall'.*<L.'key light'>")),
            vector<ustring>({ustring("wall"), ustring("key light")}));
  EXPECT_EQ(lpe_quoted_tags(ustring("C.*L")), vector<ustring>());
  EXPECT_EQ(lpe_quoted_tags(ustring("C.*<L.'open")), vector<ustring>());
}

CCL_NAMESPACE_END
