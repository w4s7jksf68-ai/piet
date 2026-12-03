// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Iv specification.
#include "piet/eval/tokenizer.h"
#include "piet/session_state.h"
#include "vendor/nlohmann/json.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_set>
#include "piet/cobra_runner.h"
#include "piet/cobra_session.h"
#include "piet/display_hardening.h"
#include "piet/eval/errors.h"
#include "piet/eval/exprfns.h"
#include "piet/eval/macros.h"
#include "piet/inrange_filter.h"
#include "piet/mutation_result.h"
#include "piet/settings.h"
#include "piet/strutil.h"
#include "io/win_compat.h"  // cecon::native_unlink (BUG-050 wide unlink)
#include "piet/translate.h"
#include "piet/scratch_seq.h"
#include "piet/stata_format.h"
#include "estimation_internal.h"
#include "estimators/posthest.h"  // cecon::margins_parse_at (header-inline)

#include "extended_estimation_internal.h"
#include "estimation_options.h"

namespace piet::handlers {
using ojson = nlohmann::ordered_json;
using namespace est_detail;
namespace extended_fit_detail {}
using namespace extended_fit_detail;
using namespace extended_estimation_vocab;

namespace est_detail {  // R2: reopened — splitTokensM4/parseAtNumlistM4 cross to TU c

// Splits a plain string on whitespace AND commas — the same token grammar
// the tokenizer's own splitWs already applied to ParsedCommand::varlist
// (each `(endog = instruments)`/reg3-equation substring below is a plain
// std::string this file reconstructs BY HAND from already-split varlist
// tokens, joined back with single spaces — see parseIvParenM4's doc comment
// — so it needs the identical space-or-comma splitter applied a second
// time, not a paren-aware re-tokenize).
std::vector<std::string> splitTokensM4(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == ' ' || c == '\t' || c == ',') {
      if (!cur.empty()) {
        out.push_back(cur);
        cur.clear();
      }
    } else {
      cur += c;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

std::string joinSpaceM4(const std::vector<std::string>& v) {
  std::string s;
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) s += " ";
    s += v[i];
  }
  return s;
}

// P7: Stata's `at()` value-list grammar, `at(v1=(a b c) v2=#)`. Returns ONE
// engine `--at` spec per point in the cartesian product, each spelled
// `v=val[,v2=val2]` with the value at %.17g. The grammar is the kernel's own
// (cecon::margins_parse_at, the parser the margins grid uses): this function
// used to carry a second one that closed a parenthesised list at its first
// `)`, so after logit/probit/poisson `at(c1=(1(1)3))` was the one point
// `c1=1(1` and `at(c1=(1/3))` the one point `c1=1/3`, both at rc 0 (Stata: three
// points, w2v_margins_siblings.log:2961-3012 F_range_numlist_lg, :3018-3069
// F_range_slash_lg). A list the kernel rejects gives no spec; the caller
// refuses it by name with the kernel's rc (runMargins, marginsAtRefusalM4).
std::vector<std::string> parseAtNumlistM4(const std::string& at) {
  const cecon::MarginsAtParse p = cecon::margins_parse_at(at);
  std::vector<std::string> out;
  if (p.rc != 0) return out;
  for (const auto& pt : p.points) {
    std::string spec;
    for (const auto& [var, val] : pt.fix) {
      char buf[40];
      std::snprintf(buf, sizeof(buf), "%.17g", val);
      spec += (spec.empty() ? "" : ",") + var + "=" + buf;
    }
    out.push_back(spec);
  }
  return out;
}

// BS-063: `ivregress 2sls|gmm|liml depvar [exog...] (endog = instruments)` /
// `ivreghdfe depvar [exog...] (endog = instruments), absorb(F)` / the
// `reghdfe depvar (endog=instruments), absorb(F)` paren form all share this
// ONE varlist shape: [depvar, exog...]  "(" endog "=" instruments ")"
// [exog...] (the trailing list only where exogAfterParen says so).
// splitWs() (eval/tokenizer.cpp) is whitespace-only, so it already broke
// "(beertax = spirits unemp)" into SEPARATE varlist tokens ("(beertax", "=",
// "spirits", "unemp)") — this rejoins them with single spaces (Stata's own
// whitespace inside the parens carries no meaning) and re-splits on the
// paren/equals structure instead.


namespace {
// A word's own parentheses are a time-series operator's numlist (`L(0/1).x`) or an
// operator's variable group (`L.(x z)`, `i.(a b)`); the block's '(' starts a word.
// Words split on blanks and commas outside any parentheses (without parentheses
// this is splitTokensM4's split).
std::vector<std::string> ivWordsM4(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  int depth = 0;
  for (char c : s) {
    if (c == '(') ++depth;
    if (c == ')') --depth;
    if (depth == 0 && (c == ' ' || c == '\t' || c == ',')) {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else {
      cur += c;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}
// A numlist of nonnegative integers (`0/2`, `1 3`, `1/2 4`); false otherwise.
bool ivLagListM4(const std::string& s, std::vector<int>& out) {
  std::istringstream is(s);
  for (std::string w; is >> w;) {
    const size_t sl = w.find('/');
    try {
      size_t p = 0;
      if (sl == std::string::npos) {
        const int a = std::stoi(w, &p);
        if (p != w.size() || a < 0) return false;
        out.push_back(a);
      } else {
        size_t q = 0;
        const std::string as = w.substr(0, sl), bs = w.substr(sl + 1);
        const int a = std::stoi(as, &p), b = std::stoi(bs, &q);
        if (p != as.size() || q != bs.size() || a < 0 || b < a) return false;
        for (int k = a; k <= b; ++k) out.push_back(k);
      }
    } catch (const std::exception&) {
      return false;
    }
  }
  return !out.empty();
}
// The words a parenthesised operator form stands for, as Stata's varlist expansion
// spells them: `L(0/1).x` -> `x L.x`, `L(1/2).x` -> `L.x L2.x`, `L.(x z)` -> `L.x
// L.z`, `L(0/1).(x z)` -> `x L.x z L.z`, `i.(a b)` -> `i.a i.b`. Any other word
// passes unchanged.
void ivSpellWordM4(const std::string& w, std::vector<std::string>& out) {
  static const std::regex grp(R"(^([^()#]+|[LlFfDdSs]\([0-9 /]+\))\.\(([^()]+)\)$)");
  // an interaction (`#`, not `##`) whose factors carry a group or a numlist: every
  // combination of the factors' spellings (`c.a#c.(b d)` -> `c.a#c.b c.a#c.d`)
  if (w.find('#') != std::string::npos && w.find("##") == std::string::npos &&
      w.find('(') != std::string::npos) {
    std::vector<std::string> atoms;
    std::string cur;
    int depth = 0;
    for (char c : w) {
      if (c == '(') ++depth;
      if (c == ')') --depth;
      if (c == '#' && depth == 0) {
        atoms.push_back(cur);
        cur.clear();
      } else {
        cur += c;
      }
    }
    atoms.push_back(cur);
    std::vector<std::string> combos = {""};
    for (const auto& a : atoms) {
      std::vector<std::string> sp;
      ivSpellWordM4(a, sp);
      std::vector<std::string> next;
      for (const auto& c : combos)
        for (const auto& s : sp) next.push_back(c.empty() ? s : c + "#" + s);
      combos = next;
    }
    out.insert(out.end(), combos.begin(), combos.end());
    return;
  }
  static const std::regex lag(R"(^([LlFfDdSs])\(([0-9 /]+)\)\.([^()#.]+)$)");
  std::smatch m;
  if (std::regex_match(w, m, grp)) {
    std::istringstream is(m[2].str());
    for (std::string v; is >> v;) ivSpellWordM4(m[1].str() + "." + v, out);
    return;
  }
  std::vector<int> ks;
  if (std::regex_match(w, m, lag) && ivLagListM4(m[2].str(), ks)) {
    const std::string op(1, static_cast<char>(std::toupper(m[1].str()[0])));
    for (int k : ks) out.push_back(k == 0 ? m[3].str() : op + (k == 1 ? "" : std::to_string(k)) + "." + m[3].str());
    return;
  }
  out.push_back(w);
}
std::vector<std::string> ivSpellM4(const std::string& s) {
  std::vector<std::string> out;
  for (const auto& w : ivWordsM4(s)) ivSpellWordM4(w, out);
  return out;
}
// `spell`: a word's own operator parentheses (`L(0/1).x`, `L.(x z)`, `i.(a b)`,
// `c.a#c.(b d)`) are spelled out as Stata's varlist expansion does (ivreg2,
// xtivreg2); without it any parenthesis besides the block's is refused, as the
// other IV commands' engines take plain words only.
IvParenResult parseIvParenImplM4(const std::vector<std::string>& tokens, bool exogAfterParen,
                                 bool spell) {
  IvParenResult r;
  std::string joined = joinSpaceM4(tokens);
  if (!spell) {
    const size_t l0 = joined.find('('), r0 = joined.rfind(')');
    if (l0 != std::string::npos && r0 != std::string::npos && r0 > l0) {
      const std::string b0 = joined.substr(0, l0), i0 = joined.substr(l0 + 1, r0 - l0 - 1),
                        a0 = joined.substr(r0 + 1);
      for (const std::string* s : {&b0, &i0, &a0})
        if (s->find('(') != std::string::npos || s->find(')') != std::string::npos) {
          r.errored = true;
          r.errorMsg = "malformed syntax: only one (endog = instruments) block is supported";
          return r;
        }
    }
  }
  // the block: the first '(' that starts a word outside any parentheses, closed by
  // its matching ')'
  size_t lp = std::string::npos, rpLast = std::string::npos;
  {
    int depth = 0;
    for (size_t i = 0; i < joined.size(); ++i) {
      const char c = joined[i];
      if (c == '(') {
        if (depth == 0 && lp == std::string::npos && (i == 0 || joined[i - 1] == ' ')) lp = i;
        ++depth;
      } else if (c == ')') {
        --depth;
        if (depth == 0 && lp != std::string::npos && rpLast == std::string::npos) rpLast = i;
      }
    }
  }
  if (lp == std::string::npos) {
    r.errored = true;
    r.errorMsg = "requires an endogenous-regressors block: (endog = instruments)";
    return r;
  }
  if (rpLast == std::string::npos) {
    r.errored = true;
    r.errorMsg = "malformed (endog = instruments) block: missing closing ')'";
    return r;
  }
  std::string beforeStr = joined.substr(0, lp);
  std::string insideStr = joined.substr(lp + 1, rpLast - lp - 1);
  std::string afterStr = joined.substr(rpLast + 1);
  // Only ONE parenthesised block is valid ivregress/ivreghdfe syntax — a second
  // block (a '(' starting a word), a block inside the block, or an unbalanced paren
  // anywhere is rejected rather than silently mis-slicing the wrong substring as
  // the endog/instrument list. A word's own operator parentheses are allowed.
  auto balancedNoBlock = [](const std::string& s) {
    int depth = 0;
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i] == '(') {
        if (depth == 0 && (i == 0 || s[i - 1] == ' ')) return false;
        ++depth;
      } else if (s[i] == ')') {
        if (--depth < 0) return false;
      }
    }
    return depth == 0;
  };
  if (!balancedNoBlock(beforeStr) || !balancedNoBlock(insideStr) || !balancedNoBlock(afterStr)) {
    r.errored = true;
    r.errorMsg = "malformed syntax: only one (endog = instruments) block is supported";
    return r;
  }
  std::vector<std::string> before = ivSpellM4(beforeStr);
  std::vector<std::string> after = ivSpellM4(afterStr);
  if (before.empty()) {
    r.errored = true;
    r.errorMsg = "requires a dependent variable before the (endog = instruments) block";
    return r;
  }
  if (!after.empty() && !exogAfterParen) {
    r.errored = true;
    r.errorMsg = "unexpected tokens after the (endog = instruments) block: " + joinSpaceM4(after);
    return r;
  }
  size_t eq = insideStr.find('=');
  if (eq == std::string::npos) {
    r.errored = true;
    r.errorMsg = "malformed (endog = instruments) block: missing '='";
    return r;
  }
  if (insideStr.find('=', eq + 1) != std::string::npos) {
    r.errored = true;
    r.errorMsg = "malformed (endog = instruments) block: only one '=' is allowed";
    return r;
  }
  std::vector<std::string> endog = ivSpellM4(insideStr.substr(0, eq));
  std::vector<std::string> instr = ivSpellM4(insideStr.substr(eq + 1));
  if (endog.empty() || instr.empty()) {
    r.errored = true;
    r.noInstruments = !endog.empty() && instr.empty();
    r.errorMsg = "malformed (endog = instruments) block: need at least one endogenous regressor "
                 "and at least one instrument";
    return r;
  }
  r.y = before[0];
  r.exog.assign(before.begin() + 1, before.end());
  // Exogenous regressors typed AFTER the block join the ones typed before it,
  // in typed order: w2b_estim.log:923-945 `ivregress 2sls y (x1 = z1) x2` fits
  // the `y x2 (x1 = z1)` model (b_x1 1.940390224456596 both ways, "Exogenous:
  // x2 z1"), and :1185/:1243 do the same for ivreghdfe.
  r.exog.insert(r.exog.end(), after.begin(), after.end());
  r.endog = endog;
  r.instruments = instr;
  // a form the spelling does not know (`a##c.(b)`, a stray parenthesis inside a
  // word) is refused as before rather than sent on as a column name
  for (const auto* l : {&r.exog, &r.endog, &r.instruments})
    for (const auto& w : *l)
      if (w.find('(') != std::string::npos || w.find(')') != std::string::npos) {
        IvParenResult bad;
        bad.errored = true;
        bad.errorMsg = "malformed syntax: only one (endog = instruments) block is supported";
        return bad;
      }
  return r;
}
}  // namespace

IvParenResult parseIvParenM4(const std::vector<std::string>& tokens, bool exogAfterParen) {
  return parseIvParenImplM4(tokens, exogAfterParen, /*spell=*/false);
}
IvParenResult parseIvParenSpelledM4(const std::vector<std::string>& tokens, bool exogAfterParen) {
  return parseIvParenImplM4(tokens, exogAfterParen, /*spell=*/true);
}

}  // namespace est_detail

}  // namespace piet::handlers
