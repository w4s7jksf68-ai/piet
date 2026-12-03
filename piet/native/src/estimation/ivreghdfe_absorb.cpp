// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// ivreghdfe's absorb() (see ivreghdfe_absorb.h).
//
// reghdfe reads each absorbed term as one grouping: a plain variable is i.var; an
// interaction a#b (a##b alike) groups on every observed combination of its parts; a
// string variable groups on its values. `name=term` saves that term's estimates, the
// savefe suboption saves every term's under __hdfe<g>__.
//
// Degrees of freedom (reghdfe's estimate_dof): each term has K categories over the
// estimation sample and M of them redundant. With clustering and the `clusters`
// adjustment, a term that is a cluster variable or is nested in one has M = K. Of the
// other terms, every one but the first has M >= 1 -- the first too when some term is
// nested. With `pairwise` (or `firstpair`, the first pair only), each pair of such
// terms (g, h) raises h's M to the number of connected components of the bipartite
// graph their levels form; the first term and the second term of the first pair are
// exact, any other term's count is a lower bound ("?"). `none` keeps only the rule
// "every term but the first".
#include "ivreghdfe_absorb.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <regex>

#include "estimation_internal.h"
#include "ivreghdfe_residuals.h"  // ivreghdfeLevels
#include "statistics_command_support.h"
#include "piet/display_hardening.h"  // resolveVarName
#include "piet/eval/errors.h"
#include "piet/handlers/observations.h"  // runDrop
#include "piet/strutil.h"

namespace piet::handlers {
using ojson = nlohmann::ordered_json;

namespace {

ojson refusal(const std::string& msg, int rc) {
  return ojson(eval::errorBlock(rc == 198 ? "syntax_error" : "engine_error", msg, std::nullopt,
                                std::nullopt, std::nullopt, "r(" + std::to_string(rc) + ")"));
}

ojson notComputed(const std::string& what) {
  return ojson(eval::errorBlock("unsupported_option",
                                "ivreghdfe: " + what +
                                    " is valid in Stata but is not computed in this version of PIET; "
                                    "nothing is estimated",
                                std::nullopt, std::nullopt, std::nullopt, std::nullopt));
}

bool plainName(const std::string& s) {
  if (s.empty() || s.size() > 32 || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_'))
    return false;
  for (char c : s)
    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
  return true;
}

// a prefix of `name` at least `minLen` long (Stata's option abbreviation rule)
bool abbrevOf(const std::string& typed, const std::string& name, size_t minLen) {
  return typed.size() >= minLen && typed.size() <= name.size() && name.compare(0, typed.size(), typed) == 0;
}

std::vector<std::string> wordsTopLevel(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  int depth = 0;
  for (char ch : s) {
    if (ch == '(') ++depth;
    if (ch == ')') --depth;
    if ((ch == ' ' || ch == '\t') && depth == 0) {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else {
      cur += ch;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

std::string joinWith(const std::vector<std::string>& v, const std::string& sep) {
  std::string s;
  for (const auto& x : v) s += (s.empty() ? "" : sep) + x;
  return s;
}

}  // namespace

bool ivreghdfeOwnSyntaxOption(const std::string& typed) {
  return !ivreghdfeOwnOptionName(typed).empty();
}

std::string ivreghdfeOwnOptionName(const std::string& typed) {
  // ivreghdfe's estimation syntax (ivreg211's, plus absorb() and residuals()): each
  // name with the shortest spelling its capitals allow
  static const std::vector<std::pair<std::string, size_t>> kSyntax = {
      {"noid", 4},        {"nocollin", 8},       {"first", 5},         {"ffirst", 6},
      {"savefirst", 9},   {"savefprefix", 6},    {"rf", 2},            {"saverf", 6},
      {"saverfprefix", 7}, {"sfirst", 6},        {"savesfirst", 10},   {"savesfprefix", 7},
      {"small", 2},       {"noconstant", 3},     {"robust", 1},        {"cluster", 2},
      {"kiefer", 6},      {"dkraay", 6},         {"vce", 3},           {"bw", 2},
      {"kernel", 6},      {"center", 6},         {"gmm", 3},           {"gmm2s", 5},
      {"cue", 3},         {"liml", 4},           {"coviv", 5},         {"fuller", 6},
      {"kclass", 1},      {"orthog", 6},         {"endogtest", 5},     {"redundant", 3},
      {"partial", 7},     {"fwl", 3},            {"absorb", 1},        {"residuals", 3},
      {"residuals2", 10}, {"level", 1},          {"noheader", 4},      {"nofooter", 4},
      {"nooutput", 5},    {"bvclean", 7},        {"noomitted", 9},     {"omitted", 7},
      {"vsquish", 7},     {"noemptycells", 12},  {"baselevels", 10},   {"allbaselevels", 13},
      {"title", 5},       {"subtitle", 8},       {"depname", 3},       {"eform", 2},
      {"plus", 4},        {"tvar", 1},           {"ivar", 1},          {"b0", 2},
      {"smatrix", 7},     {"wmatrix", 7},        {"sw", 2},            {"psd0", 4},
      {"psda", 4},        {"useqr", 5},          {"dofminus", 8},      {"sdofminus", 9},
      {"nopartialsmall", 14}, {"fvall", 5},      {"fvsep", 5},         {"caller", 6}};
  const std::string t = strutil::lower(typed);
  // a name typed in full first (residuals2 is not an abbreviation of residuals)
  for (const auto& [name, minLen] : kSyntax)
    if (t == name) return name;
  for (const auto& [name, minLen] : kSyntax)
    if (abbrevOf(t, name, minLen)) return name;
  return std::string();
}

namespace {
// reghdfe's syntax (Estimate), the options ivreghdfe's own syntax leaves to it, with the
// shortest spelling of each. keepsingletons is read by the IV fit itself.
enum class RhKind { Flag, Real, Integer, Text, Name, Team };
struct RhOpt {
  const char* name;
  size_t minLen;
  RhKind kind;
};
const std::vector<RhOpt>& reghdfeOptions() {
  static const std::vector<RhOpt> k = {
      {"group_id", 1, RhKind::Team},        {"individual_id", 1, RhKind::Team},
      {"aggregation", 2, RhKind::Text},     {"dofadjustments", 3, RhKind::Text},
      {"groupvar", 6, RhKind::Name},        {"technique", 3, RhKind::Text},
      {"tolerance", 3, RhKind::Real},       {"iterate", 7, RhKind::Real},
      {"transform", 3, RhKind::Text},       {"acceleration", 5, RhKind::Text},
      {"preconditioner", 4, RhKind::Text},  {"prune", 5, RhKind::Flag},
      {"nosample", 6, RhKind::Flag},        {"compact", 7, RhKind::Flag},
      {"poolsize", 4, RhKind::Integer},     {"parallel", 3, RhKind::Text},
      {"notable", 5, RhKind::Flag},         {"nofootnote", 6, RhKind::Flag},
      {"verbose", 1, RhKind::Integer},      {"nowarn", 6, RhKind::Flag},
      {"timeit", 4, RhKind::Flag},          {"nopartialout", 9, RhKind::Flag},
      {"varlist_is_touse", 16, RhKind::Flag}, {"noregress", 5, RhKind::Flag},
      {"keepmata", 8, RhKind::Flag},        {"fastregress", 7, RhKind::Flag},
      {"noabsorb2", 3, RhKind::Flag}};
  return k;
}
const RhOpt* findReghdfeOption(const std::string& typed) {
  const std::string t = strutil::lower(typed);
  for (const auto& o : reghdfeOptions())
    if (abbrevOf(t, o.name, o.minLen)) return &o;
  return nullptr;
}

bool parseReal(const std::string& s, double& out) {
  char* end = nullptr;
  out = std::strtod(s.c_str(), &end);
  return !s.empty() && end != nullptr && *end == '\0';
}

// reghdfe's ParseDOF: the adjustment words, their exclusions, and the list it keeps
std::optional<ojson> parseDofAdjustments(const std::string& arg, std::vector<std::string>& out) {
  bool all = false, none = false, firstpair = false, pairwise = false, clusters = false, continuous = false;
  for (const auto& w : wordsTopLevel(arg)) {
    const std::string t = strutil::lower(w);
    if (t == "all") all = true;
    else if (t == "none") none = true;
    else if (abbrevOf(t, "firstpair", 5)) firstpair = true;
    else if (abbrevOf(t, "pairwise", 4)) pairwise = true;
    else if (abbrevOf(t, "clusters", 2)) clusters = true;
    else if (abbrevOf(t, "continuous", 4)) continuous = true;
    else return refusal("option " + w + " not allowed", 198);
  }
  if (!none && !firstpair && !pairwise && !clusters && !continuous) all = true;
  auto exclusive = [](const std::vector<std::pair<bool, const char*>>& items) -> std::optional<ojson> {
    std::vector<std::string> on;
    for (const auto& [b, nm] : items)
      if (b) on.push_back(nm);
    if (on.size() < 2) return std::nullopt;
    std::string list;
    if (on.size() == 2) {
      list = on[0] + " or " + on[1];
    } else {
      for (size_t i = 0; i + 1 < on.size(); ++i) list += on[i] + ", ";
      list += "or " + on.back();
    }
    return refusal("option dofadjustments() invalid: only one of suboptions " + list + " is allowed", 198);
  };
  if (auto e = exclusive({{all, "all"}, {none, "none"}, {firstpair, "firstpair"}, {pairwise, "pairwise"}}))
    return e;
  if (auto e = exclusive({{all, "all"}, {none, "none"}, {clusters, "clusters"}})) return e;
  if (auto e = exclusive({{all, "all"}, {none, "none"}, {continuous, "continuous"}})) return e;
  out.clear();
  if (all) {
    out = {"pairwise", "clusters", "continuous"};
    return std::nullopt;
  }
  if (pairwise) out.push_back("pairwise");
  if (firstpair) out.push_back("firstpair");
  if (clusters) out.push_back("clusters");
  if (continuous) out.push_back("continuous");
  return std::nullopt;
}

// reghdfe's choice among valid names: lower-cased, a name of which the typed text is a
// leading part
std::string pickPrefixed(std::string t, const std::vector<std::string>& valid) {
  t = strutil::lower(t);
  for (const auto& x : valid)
    if (x.rfind(t, 0) == 0) t = x;
  return t;
}
}  // namespace

bool isIvreghdfeReghdfeOption(const std::string& typed) {
  return !ivreghdfeOwnSyntaxOption(typed) && findReghdfeOption(typed) != nullptr;
}

std::optional<ojson> readIvreghdfeReghdfeOption(const std::string& typed, const eval::OptValue& v,
                                                IvreghdfeReghdfeOpts& out) {
  const RhOpt* o = findReghdfeOption(typed);
  if (o == nullptr) return refusal("option " + typed + " not allowed", 198);
  const std::string name = o->name;
  const std::string arg = v.isBool ? std::string() : strutil::trim(v.strValue);
  switch (o->kind) {
    case RhKind::Flag:
      if (!v.isBool) return refusal("option " + name + "() not allowed", 198);
      if (name == "nowarn") out.nowarn = true;
      break;
    case RhKind::Real: {
      double x = 0;
      if (v.isBool || !parseReal(arg, x)) return refusal("option " + name + "() incorrectly specified", 198);
      break;
    }
    case RhKind::Integer: {
      double x = 0;
      if (v.isBool || !parseReal(arg, x) || x != std::floor(x))
        return refusal("option " + name + "() incorrectly specified", 198);
      // verbose(#) > 0 prints reghdfe's parse and timing trace, which is not drawn here
      if (name == "verbose" && x > 0) return notComputed("verbose(" + arg + ")'s diagnostic trace");
      if (name == "verbose") out.verbose = x;
      break;
    }
    case RhKind::Name:
      if (v.isBool || !plainName(arg)) return refusal("option " + name + "() incorrectly specified", 198);
      out.groupvar = arg;
      break;
    case RhKind::Team:
      return notComputed("the group-level model of " + name + "()");
    case RhKind::Text:
      if (v.isBool) return refusal("option " + name + "() incorrectly specified", 198);
      if (name == "technique") {
        const std::string t = arg.empty() ? "map" : arg;
        if (t != "map" && t != "cg" && t != "lsmr" && t != "lsqr") return refusal("invalid technique: " + t, 9);
      } else if (name == "transform") {
        const std::string t =
            arg.empty() ? std::string("symmetric_kaczmarz")
                        : pickPrefixed(arg, {"cimmino", "kaczmarz", "symmetric_kaczmarz", "rand_kaczmarz"});
        if (t != "cimmino" && t != "kaczmarz" && t != "symmetric_kaczmarz" && t != "rand_kaczmarz")
          return refusal("invalid transform: " + t, 9);
      } else if (name == "acceleration") {
        std::string t = strutil::lower(arg);
        if (t.empty()) t = "conjugate_gradient";
        if (t == "cg") t = "conjugate_gradient";
        if (t == "sd") t = "steepest_descent";
        if (t == "off") t = "none";
        t = pickPrefixed(t, {"conjugate_gradient", "steepest_descent", "aitken", "none"});
        if (t != "conjugate_gradient" && t != "steepest_descent" && t != "aitken" && t != "none")
          return refusal("invalid acceleration: " + t, 9);
      } else if (name == "preconditioner") {
        std::string t = strutil::lower(arg);
        if (t.empty()) t = "block_diagonal";
        if (t == "off") t = "none";
        t = pickPrefixed(t, {"none", "diagonal", "block_diagonal"});
        if (t != "none" && t != "diagonal" && t != "block_diagonal")
          return refusal("invalid preconditioner: " + t, 9);
      } else if (name == "aggregation") {
        std::string t = arg.empty() ? std::string("mean") : arg;
        if (t == "average" || t == "avg") t = "mean";
        if (t != "mean" && t != "sum")
          return refusal("assert failed: inlist(\"" + t + "\", \"mean\", \"sum\")", 9);
      } else if (name == "dofadjustments") {
        if (auto e = parseDofAdjustments(arg, out.dof)) return e;
      } else if (name == "parallel") {
        return notComputed("parallel()'s worker processes");
      }
      break;
  }
  return std::nullopt;
}

std::optional<ojson> parseIvreghdfeAbsorb(SessionState& session, const std::string& rawIn,
                                          IvreghdfeAbsorb& out) {
  out = IvreghdfeAbsorb();
  std::string raw = rawIn, sub;
  {
    int depth = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] == '(') ++depth;
      if (raw[i] == ')') --depth;
      if (raw[i] == ',' && depth == 0) {
        sub = raw.substr(i + 1);
        raw = raw.substr(0, i);
        break;
      }
    }
  }
  bool saveAll = false;
  std::string leftover;
  for (const auto& w : wordsTopLevel(sub)) {
    const std::string t = strutil::lower(w);
    if (abbrevOf(t, "savefe", 4) || abbrevOf(t, "generate", 1)) saveAll = true;
    else if (t == "replace") out.replace = true;
    else if (abbrevOf(t, "noisily", 3)) return notComputed("absorb()'s noisily parse trace");
    else leftover += (leftover.empty() ? "" : " ") + w;
  }
  if (!leftover.empty()) return refusal("invalid suboptions in absorb(): " + leftover, 198);
  // spaces around `=` are not part of a term
  raw = std::regex_replace(raw, std::regex(R"(\s*=\s*)"), "=");
  Datastore* ds = session.datastore();
  if (ds == nullptr) return notComputed("absorb() without data in memory");
  auto isString = [&](const std::string& v) {
    try {
      return ds->has(v) && ds->col(v).dtype == cecon::DType::Factor;
    } catch (const std::exception&) {
      return false;
    }
  };
  // a variable as reghdfe's varlist reads it: the exact name, else the one variable the
  // name abbreviates (r(111) when it names none or several)
  std::string unabErr;
  auto unab = [&](const std::string& nm) -> std::string {
    bool ambiguous = false;
    const std::optional<std::string> hit = resolveVarName(nm, session, &ambiguous);
    ds = session.datastore();  // the lookup may have reopened the frame
    if (hit.has_value() && ds != nullptr && ds->has(*hit)) return *hit;
    unabErr = ambiguous ? nm + " ambiguous abbreviation" : "variable " + nm + " not found";
    return std::string();
  };
  // reghdfe drops a `replace` target as it reads it (`novarabbrev cap drop`), before the
  // rest of absorb() or the fit is checked: a refusal of Stata's that comes later still
  // finds it dropped. The drops wait for the forms computed here to be known (a form this
  // version refuses as not computed drops nothing).
  std::vector<std::string> pendingDrops;
  auto dropPending = [&]() -> std::optional<ojson> {
    for (const auto& t : pendingDrops) {
      if (ds == nullptr || !ds->has(t)) continue;
      const ojson d = runDrop({t}, session);
      if (d.is_object() && d.value("type", std::string()) == "error") return d;
      ds = session.datastore();
    }
    pendingDrops.clear();
    return std::nullopt;
  };
  auto stataRefusal = [&](const std::string& msg, int rc) -> ojson {
    if (auto err = dropPending()) return *err;
    return refusal(msg, rc);
  };
  std::vector<std::string> targets;
  const std::vector<std::string> words = wordsTopLevel(raw);
  for (size_t g = 0; g < words.size(); ++g) {
    IvreghdfeAbsTerm term;
    std::string w = words[g];
    const size_t eq = w.find('=');
    if (eq != std::string::npos) {
      term.target = w.substr(0, eq);
      w = w.substr(eq + 1);
      if (!plainName(term.target)) return stataRefusal(term.target + " invalid name", 198);
      if (out.replace) pendingDrops.push_back(term.target);
    } else if (saveAll) {
      term.target = "__hdfe" + std::to_string(g + 1) + "__";
    }
    // a lone variable name, abbreviated or not (a string variable is allowed alone)
    if (w.find('#') == std::string::npos && w.find('.') == std::string::npos && plainName(w)) {
      const std::string full = unab(w);
      if (full.empty()) return stataRefusal(unabErr, 111);
      w = full;
    }
    term.absvar = w;
    if (isString(w)) {
      term.ivars = {w};
    } else {
      // a plain name is i.name; `##` spans what `#` does; each part is a factor. The
      // term is listed (e(absvars)) with every variable name unabbreviated.
      static const std::regex factorOp(R"(^(i|ib[0-9]+|ibn|ib\((first|last|freq)\))\.)", std::regex::icase);
      std::string rebuilt;
      size_t start = 0;
      while (true) {
        const size_t h = w.find('#', start);
        std::string part = w.substr(start, h == std::string::npos ? std::string::npos : h - start);
        if (part.empty() && h != std::string::npos && h > 0 && w[h - 1] == '#') {
          rebuilt += '#';  // the second `#` of `##`
          start = h + 1;
          continue;
        }
        std::string prefix;
        std::smatch m;
        if (std::regex_search(part, m, factorOp)) {
          prefix = m.str(0);
          part = part.substr(m.length(0));
        } else if (part.find('.') != std::string::npos) {
          // c.x (slopes) and time-series operators
          return notComputed("the absorbed term `" + w + "` (slopes and operators in absorb())");
        }
        if (!plainName(part)) return stataRefusal("invalid absorb() term " + w, 198);
        part = unab(part);
        if (part.empty()) return stataRefusal(unabErr, 111);
        if (isString(part))
          return stataRefusal("string variables not allowed in varlist;\n" + part + " is a string variable", 109);
        if (std::find(term.ivars.begin(), term.ivars.end(), part) == term.ivars.end()) term.ivars.push_back(part);
        rebuilt += prefix + part;
        if (h == std::string::npos) break;
        rebuilt += '#';
        start = h + 1;
      }
      term.absvar = rebuilt;
    }
    term.column = joinWith(term.ivars, "#");
    term.extended = "1." + joinWith(term.ivars, "#1.");
    if (!term.target.empty()) targets.push_back(term.target);
    out.terms.push_back(term);
  }
  if (out.terms.empty()) return refusal("absorb() requires a variable", 198);
  // saved estimates: the levels' means of one absorbed term (several terms' estimates
  // are determined only up to reghdfe's own iteration path)
  if (!targets.empty() && out.terms.size() > 1)
    return notComputed("saving the estimates of several absorbed terms");
  if (auto err = dropPending()) return err;
  for (const auto& t : targets) {
    if (ds->has(t) && !out.replace) return refusal("variable " + t + " already defined", 110);
  }
  return std::nullopt;
}

std::string ivreghdfeAbsorbColumns(const IvreghdfeAbsorb& ab) {
  std::vector<std::string> c;
  for (const auto& t : ab.terms) c.push_back(t.column);
  return joinWith(c, " ");
}

bool ivreghdfeDofBook(SessionState& session, const std::vector<int64_t>& rows, const IvreghdfeAbsorb& ab,
                      const std::vector<std::string>& clusters, const std::vector<std::string>& dof,
                      std::vector<std::vector<double>>& table, std::vector<double>* group,
                      std::string* groupLabel, std::string* bad) {
  table.clear();
  if (group != nullptr) group->clear();
  const size_t G = ab.terms.size();
  std::vector<std::string> cols;
  for (const auto& t : ab.terms) cols.push_back(t.column);
  IvreghdfeLevels lv;
  if (!ivreghdfeLevels(session, rows, cols, {}, lv, bad)) return false;
  auto has = [&dof](const char* a) { return std::find(dof.begin(), dof.end(), a) != dof.end(); };
  std::vector<double> K(G), M(G, 0.0), exact(G, 0.0), nested(G, 0.0);
  std::vector<char> intercept(G, 1);
  for (size_t g = 0; g < G; ++g) K[g] = static_cast<double>(lv.mass[g].size());
  double dfNested = 0;
  if (!clusters.empty() && has("clusters")) {
    auto markNested = [&](size_t g) {
      M[g] = K[g];
      exact[g] = nested[g] = 1.0;
      dfNested += K[g];
      intercept[g] = 0;
    };
    for (size_t g = 0; g < G; ++g)
      if (std::find(clusters.begin(), clusters.end(), ab.terms[g].column) != clusters.end()) markNested(g);
    for (const auto& c : clusters) {
      IvreghdfeLevels cl;
      if (!ivreghdfeLevels(session, rows, {c}, {}, cl, bad)) return false;
      for (size_t g = 0; g < G; ++g) {
        if (!intercept[g] || exact[g] != 0) continue;
        std::vector<int32_t> owner(lv.mass[g].size(), -1);
        bool inside = true;
        for (size_t i = 0; i < rows.size() && inside; ++i) {
          int32_t& o = owner[static_cast<size_t>(lv.codes[g][i])];
          if (o < 0) o = cl.codes[0][i];
          else if (o != cl.codes[0][i]) inside = false;
        }
        if (inside) markNested(g);
      }
    }
  }
  size_t n = 0;
  for (size_t g = 0; g < G; ++g) n += intercept[g] ? 1 : 0;
  if (n > 1 || (n > 0 && dfNested > 0)) {
    bool skip = dfNested == 0;
    for (size_t g = 0; g < G; ++g) {
      if (!intercept[g]) continue;
      if (skip) {
        skip = false;
        continue;
      }
      M[g] = 1.0;
    }
  }
  for (size_t g = 0; g < G; ++g)
    if (intercept[g]) {
      exact[g] = 1.0;
      break;
    }
  if (has("firstpair") || has("pairwise")) {
    size_t pairs = 0;
    bool stop = false;
    for (size_t g = 0; g < G && !stop; ++g) {
      if (!intercept[g]) continue;
      for (size_t h = g + 1; h < G; ++h) {
        if (!intercept[h]) continue;
        // the levels of g and of h as the nodes of one graph, joined by each row
        const size_t Ng = lv.mass[g].size(), Nh = lv.mass[h].size();
        std::vector<size_t> parent(Ng + Nh);
        std::iota(parent.begin(), parent.end(), size_t{0});
        auto root = [&parent](size_t x) {
          while (parent[x] != x) x = parent[x] = parent[parent[x]];
          return x;
        };
        for (size_t i = 0; i < rows.size(); ++i) {
          const size_t a = root(static_cast<size_t>(lv.codes[g][i]));
          const size_t b = root(Ng + static_cast<size_t>(lv.codes[h][i]));
          if (a != b) parent[std::max(a, b)] = std::min(a, b);
        }
        // components numbered in the order of their first level of g (reghdfe's)
        std::vector<double> number(Ng + Nh, 0.0);
        double m = 0;
        for (size_t j = 0; j < Ng; ++j) {
          const size_t r = root(j);
          if (number[r] == 0.0) number[r] = ++m;
        }
        ++pairs;
        if (pairs == 1 && group != nullptr) {
          group->resize(rows.size());
          for (size_t i = 0; i < rows.size(); ++i)
            (*group)[i] = number[root(Ng + static_cast<size_t>(lv.codes[h][i]))];
          if (groupLabel != nullptr)
            *groupLabel = "Mobility group between " + ab.terms[g].column + " and " + ab.terms[h].column;
        }
        M[h] = std::max(M[h], m);
        if (pairs == 1) exact[h] = 1.0;
        if (has("firstpair")) {
          stop = true;
          break;
        }
      }
    }
  }
  for (size_t g = 0; g < G; ++g) table.push_back({K[g], M[g], K[g] - M[g], exact[g] != 0 ? 0.0 : 1.0, nested[g]});
  return true;
}

std::optional<ojson> saveIvreghdfeGroupvar(SessionState& session, const std::string& name,
                                           const std::vector<int64_t>& rows, const std::vector<double>& group,
                                           const std::string& label) {
  Datastore* ds = session.datastore();
  if (ds == nullptr) return notComputed("groupvar() without data in memory");
  if (ds->has(name)) return refusal("variable " + name + " already defined", 110);
  std::vector<double> vals(static_cast<size_t>(ds->nRows()), std::numeric_limits<double>::quiet_NaN());
  for (size_t i = 0; i < rows.size() && i < group.size(); ++i) vals[static_cast<size_t>(rows[i])] = group[i];
  ojson err;
  if (!statcmd_detail::estimWriteColumn(session, name, vals, &err, "long")) return err;
  session.invalidateDatastore();
  session.varMeta[name].stataType = "long";
  session.varMeta[name].label = label;
  session.syncEvalVarLabels();
  return std::nullopt;
}

void dropIvreghdfeSavedEstimates(SessionState& session) {
  Datastore* ds = session.datastore();
  if (ds == nullptr) return;
  std::vector<std::string> gone;
  for (const auto& v : ds->names())
    if (v.rfind("__hdfe", 0) == 0) gone.push_back(v);
  if (!gone.empty()) (void)runDrop(gone, session);
}

std::optional<ojson> saveIvreghdfeEstimates(SessionState& session, const IvreghdfeAbsorb& ab,
                                            const std::string& depvar, const std::string& weightVar) {
  const IvreghdfeAbsTerm* term = nullptr;
  for (const auto& t : ab.terms)
    if (!t.target.empty()) term = &t;
  if (term == nullptr) return std::nullopt;
  if (!session.lastModel().has_value()) return notComputed("the absorbed estimates without the fit's e()");
  const auto rows = est_detail::esampleRowsM4(session, *session.lastModel());
  const auto ebA = session.eval.resolveEMatrixFor("b", eval::EvalSession::EReader::kCopy);
  if (!rows.has_value() || rows->empty() || !ebA.matrix.has_value() || ebA.matrix->data.size() != 1)
    return notComputed("the absorbed estimates without the fit's e(sample) and e(b)");
  const eval::EvalMatrix& eb = *ebA.matrix;
  const double* yc = est_detail::f64ColumnM4(session, depvar);
  if (yc == nullptr) return notComputed("the absorbed estimates for the dependent variable `" + depvar + "`");
  // each coefficient's regressor as the product of its `#`-separated parts: a plain or
  // `c.` variable is its value, a factor level `k.v` (`kb.v`, `kbn.v`, `ko.v` alike) is
  // the indicator v == k. A column with a zero coefficient -- a base or omitted one
  // (`0b.v`, `o.v`) among them -- adds nothing to y - X b, from which reghdfe computes
  // the absorbed estimates. Time-series operators are not computed here.
  struct Part {
    const double* col;
    double level;  // NaN: the value itself
  };
  struct Term {
    std::vector<Part> parts;
    double b;
  };
  auto baseOrOmitted = [](const std::string& op) {
    std::string s = op;
    while (!s.empty() && std::isdigit(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    if (!s.empty() && s.front() == 'c') s.erase(s.begin());
    if (s.empty()) return false;
    for (char ch : s)
      if (ch != 'b' && ch != 'o') return false;
    return true;
  };
  std::vector<Term> xb;
  for (size_t j = 0; j < eb.colnames.size(); ++j) {
    const std::string& c = eb.colnames[j];
    const double bj = eb.data[0][j];
    // a zero coefficient (a base or omitted column among them) adds nothing
    if (bj == 0.0) continue;
    Term t{{}, bj};
    size_t pos = 0;
    while (true) {
      const size_t hash = c.find('#', pos);
      const std::string seg = c.substr(pos, hash == std::string::npos ? std::string::npos : hash - pos);
      const size_t dot = seg.find('.');
      const std::string op = dot == std::string::npos ? std::string() : seg.substr(0, dot);
      const std::string var = dot == std::string::npos ? seg : seg.substr(dot + 1);
      double level = std::numeric_limits<double>::quiet_NaN();
      if (!op.empty() && std::isdigit(static_cast<unsigned char>(op.front()))) {
        size_t k = 0;
        while (k < op.size() && std::isdigit(static_cast<unsigned char>(op[k]))) ++k;
        const std::string rest = op.substr(k);
        if (!rest.empty() && rest != "bn" && !baseOrOmitted(rest))
          return notComputed("the absorbed estimates with the coefficient `" + c + "`");
        level = std::stod(op.substr(0, k));
      } else if (!op.empty() && op != "c" && !baseOrOmitted(op)) {
        // time-series operators
        return notComputed("the absorbed estimates with the coefficient `" + c + "`");
      }
      if (var == "_cons" && op.empty()) {
        t.parts.push_back({nullptr, level});
      } else {
        const double* xc = est_detail::f64ColumnM4(session, var);
        if (xc == nullptr) return notComputed("the absorbed estimates with the coefficient `" + c + "`");
        t.parts.push_back({xc, level});
      }
      if (hash == std::string::npos) break;
      pos = hash + 1;
    }
    xb.push_back(std::move(t));
  }
  auto regressor = [](const Term& t, int64_t r) {
    double v = 1.0;
    for (const auto& p : t.parts) {
      if (p.col == nullptr) continue;  // _cons
      const double x = p.col[r];
      v *= std::isnan(p.level) ? x : (x == p.level ? 1.0 : 0.0);
    }
    return v;
  };
  const double* wc = weightVar.empty() ? nullptr : est_detail::f64ColumnM4(session, weightVar);
  const size_t N = rows->size();
  std::vector<double> w(N, 1.0);
  if (wc != nullptr)
    for (size_t i = 0; i < N; ++i) w[i] = wc[(*rows)[i]];
  IvreghdfeLevels lv;
  std::string bad;
  if (!ivreghdfeLevels(session, *rows, {term->column}, w, lv, &bad))
    return notComputed("the absorbed estimates of `" + bad + "`");
  std::vector<double> sum(lv.mass[0].size(), 0.0);
  for (size_t i = 0; i < N; ++i) {
    const int64_t r = (*rows)[i];
    double d = yc[r];
    for (const auto& t : xb) d -= t.b * regressor(t, r);
    sum[static_cast<size_t>(lv.codes[0][i])] += w[i] * d;
  }
  Datastore* ds = session.datastore();
  if (ds == nullptr) return notComputed("the absorbed estimates without data in memory");
  std::vector<double> vals(static_cast<size_t>(ds->nRows()), std::numeric_limits<double>::quiet_NaN());
  for (size_t i = 0; i < N; ++i) {
    const size_t c = static_cast<size_t>(lv.codes[0][i]);
    vals[static_cast<size_t>((*rows)[i])] = sum[c] / lv.mass[0][c];
  }
  if (ab.replace && ds->has(term->target)) {
    const ojson d = runDrop({term->target}, session);
    if (d.is_object() && d.value("type", std::string()) == "error") return d;
  }
  ojson err;
  if (!statcmd_detail::estimWriteColumn(session, term->target, vals, &err, "double")) return err;
  session.invalidateDatastore();
  session.varMeta[term->target].stataType = "double";
  session.varMeta[term->target].label = "[FE] " + term->extended;
  session.syncEvalVarLabels();
  return std::nullopt;
}

}  // namespace piet::handlers
