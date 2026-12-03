// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// nl — Stata's nonlinear least squares ([R] nl, nl.ado): the command line, its
// options and Stata's e(). The arithmetic is the engine's `cobra nl`
// (src/estimators/nlgmm.h nl_fit_stata: Gauss-Newton on Stata's relative
// derivative step, the iteration count and convergence flag as Stata's rule
// counts them, the gnr / robust / cluster / hc2 / hc3 VCEs).
//
// Forms served:
//   nl (depvar = <sexp>) [if] [in] [weight] [, options]   substitutable expression
//   nl NAME: depvar x [if] [in] [weight] [, options]       Stata's shipped programs
//       exp3 exp2 exp2a log4 log3 gom4 gom3 (their initial values are computed by
//       the engine, `cobra nl --sexpprog`)
// A user-written substitutable-expression program (`nl myprog: ...`) and the
// function-evaluator form (`nl myfunc @ ...`) need the user's ado program run,
// which this build does not do: refused by name.
//
// Parameters: {name} / {name=init} free parameters (stripe /name); a linear
// combination {eq: varlist [, noconstant xb]} creates eq:var for each variable
// and eq:_cons (unless noconstant); {eq:} refers to a combination already
// written, {eq:var} to one of its parameters.
#include "piet/handlers/estimation.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>

#include "piet/cobra_runner.h"
#include "piet/dispatcher.h"           // dispatch: vce(bootstrap)'s full-sample fit
#include "piet/display_hardening.h"  // resolveVarName, evalScalarExpr, formatNumberAsDisplayed
#include "piet/eval/errors.h"
#include "piet/handlers/resampling.h"  // runResample: vce(bootstrap) / vce(jackknife)
#include "piet/handlers/results.h"     // postRTableFromBlock: the resampled table
#include "piet/serset.h"               // storageType: variables() is a numeric varlist
#include "estimation_families_internal.h"
#include "estimation_internal.h"
#include "estimator_command_support.h"

namespace piet::handlers {
using ojson = nlohmann::ordered_json;
using namespace est_detail;

namespace {

// THE polish switch (stage 2 of the engine's nl_fit_stata, src/estimators/nlgmm.h).
// User ruling R2 (2026-11-25): nl keeps the stricter fit -- after Stata's own
// stopping rule fires, the fit is carried on to the least-squares minimum, and
// e(ic) / e(converged) are posted as Stata's rule counts them. `false` stops
// where Stata's rule stops: the estimate Stata itself posts. Passed to the
// engine on every fit (`--polish on|off`); nothing else reads it.
constexpr bool kNlPolishToMinimum = true;

ojson nlRc(const std::string& msg, int rc, const std::string& code = "syntax_error") {
  return ojson(eval::errorBlock(code, msg, std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

ojson nlNotImplemented(const std::string& what) {
  return engineErrorBlockM4(what + " is a valid Stata option that this version of PIET does not "
                                   "implement for `nl`.",
                            "unsupported_option");
}

std::string nlTrim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return s.substr(a, b - a);
}

std::vector<std::string> nlWords(const std::string& s) {
  std::istringstream iss(s);
  std::vector<std::string> w;
  std::string t;
  while (iss >> t) w.push_back(t);
  return w;
}

bool nlIsName(const std::string& s) {
  if (s.empty() || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
  for (char c : s)
    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
  return true;
}

// `word` is `full` abbreviated to at least `minLen` characters.
bool nlAbbrev(const std::string& word, const std::string& full, size_t minLen) {
  const std::string w = lowerM4(word);
  return w.size() >= minLen && w.size() <= full.size() && full.compare(0, w.size(), w) == 0;
}

// A substitutable expression in Stata's terms.
struct NlSexp {
  std::string engineExpr;  // the right-hand side as the engine reads it
  std::string sexp;        // e(sexp): blanks and initial values dropped, {lc:} for a combination
  std::vector<std::string> combos;               // linear combinations, in order
  std::map<std::string, std::string> comboVars;  // e(expr_<lc>): its variables as written
  std::map<std::string, std::vector<std::string>> comboParams;
};

std::string nlMacroNum(double v);
std::optional<double> nlNumber(const std::string& text);

// The expression's {…} terms rewritten for the engine (see the file header).
std::optional<ojson> nlCanon(const std::string& body, SessionState& session, NlSexp& out) {
  std::string sexp, eng;
  for (size_t i = 0; i < body.size(); ++i) {
    const char c = body[i];
    if (std::isspace(static_cast<unsigned char>(c))) {
      eng += c;
      continue;
    }
    if (c != '{') {
      sexp += c;
      eng += c;
      continue;
    }
    const size_t close = body.find('}', i);
    if (close == std::string::npos) return nlRc("unmatched braces in the expression", 198);
    std::string in = nlTrim(body.substr(i + 1, close - i - 1));
    i = close;
    const size_t colon = in.find(':');
    if (colon == std::string::npos) {
      // {name} / {name=init}
      std::string init;
      const size_t eq = in.find('=');
      if (eq != std::string::npos) {
        init = nlTrim(in.substr(eq + 1));
        in = nlTrim(in.substr(0, eq));
      }
      if (!nlIsName(in)) return nlRc("invalid name {" + in + "}", 198);
      // A missing initial value makes the expression missing on every row at
      // the start: the optimizer's refusal of an infeasible start, r(1400) (no
      // bank cell; the case nl.ado itself does not decide).
      if (init.size() <= 2 && !init.empty() && init[0] == '.' &&
          (init.size() == 1 || (init[1] >= 'a' && init[1] <= 'z')))
        return nlRc("initial values not feasible", 1400, "engine_error");
      // a number initial value is kept as its %9.0g text (nlMacroNum)
      if (const auto v = nlNumber(init)) init = nlMacroNum(*v);
      sexp += "{" + in + "}";
      eng += "{" + in + (init.empty() ? "" : "=" + init) + "}";
      continue;
    }
    const std::string lc = nlTrim(in.substr(0, colon));
    std::string spec = in.substr(colon + 1), opts;
    const size_t comma = spec.find(',');
    if (comma != std::string::npos) {
      opts = spec.substr(comma + 1);
      spec = spec.substr(0, comma);
    }
    if (!nlIsName(lc)) return nlRc("invalid name {" + in + "}", 198);
    bool nocons = false, xb = false;
    for (const std::string& o : nlWords(opts)) {
      if (nlAbbrev(o, "noconstant", 6)) nocons = true;
      else if (lowerM4(o) == "xb") xb = true;
      else return nlRc("option " + o + " not allowed", 198);
    }
    std::vector<std::string> vars = nlWords(spec);
    const bool known = out.comboParams.count(lc) > 0;
    if (vars.empty()) {
      // {lc:} — the whole combination written earlier
      if (!known) return nlRc("linear combination {" + lc + ":} is not defined", 198);
      std::string term;
      for (const std::string& p : out.comboParams[lc]) {
        const std::string v = p.substr(p.find(':') + 1);
        term += std::string(term.empty() ? "" : "+") + "{" + p + "}" + (v == "_cons" ? "" : "*" + v);
      }
      sexp += "{" + lc + ":}";
      eng += "(" + term + ")";
      continue;
    }
    if (known && vars.size() == 1 && !xb) {
      // {lc:var} — one parameter of a combination written earlier
      const std::string p = lc + ":" + vars[0];
      const auto& ps = out.comboParams[lc];
      if (std::find(ps.begin(), ps.end(), p) == ps.end())
        return nlRc("parameter {" + p + "} is not part of the linear combination " + lc, 198);
      sexp += "{" + p + "}";
      eng += "{" + p + "}";
      continue;
    }
    if (known) return nlRc("linear combination " + lc + " is already defined", 198);
    std::vector<std::string> params;
    std::string term, written;
    for (const std::string& v : vars) {
      bool ambiguous = false;
      const auto full = resolveVarName(v, session, &ambiguous);
      if (!full.has_value())
        return nlRc("variable " + v + (ambiguous ? " ambiguous abbreviation" : " not found"), 111);
      params.push_back(lc + ":" + *full);
      term += std::string(term.empty() ? "" : "+") + "{" + lc + ":" + *full + "}*" + *full;
      written += std::string(written.empty() ? "" : " ") + *full;
    }
    if (!nocons) {
      params.push_back(lc + ":_cons");
      term += "+{" + lc + ":_cons}";
    }
    out.combos.push_back(lc);
    out.comboVars[lc] = written;
    out.comboParams[lc] = params;
    sexp += "{" + lc + ":}";
    eng += "(" + term + ")";
  }
  out.sexp = sexp;
  out.engineExpr = eng;
  return std::nullopt;
}

// A number as nl's expression parser keeps a {name=value} initial value: the
// value's `%9.0g` text read back (display_hardening.h formatNumberAsDisplayed,
// the formatter `display` uses), so at most 8 characters for a positive number
// and 9 with a minus sign (bank 553f2b7b e(init): 10.90909 34.19091 -.0009891
// 2048.637; 59dd692f 48.34188 .9997173; 3d0e9bfc 10.90909 .9993024).
std::string nlMacroNum(double v) {
  char b[64];
  std::snprintf(b, sizeof b, "%.17g", v);
  return nlTrim(formatNumberAsDisplayed("%9.0g", b));
}

// `text` is a number literal as `confirm number` takes it.
std::optional<double> nlNumber(const std::string& text) {
  const std::string t = nlTrim(text);
  if (t.empty()) return std::nullopt;
  for (char c : t)
    if (!(std::isdigit(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '+' || c == 'e' || c == 'E'))
      return std::nullopt;
  char* end = nullptr;
  const double v = std::strtod(t.c_str(), &end);
  if (end == t.c_str() || *end != '\0' || !std::isfinite(v)) return std::nullopt;
  return v;
}

// An expression nl evaluates (`scalar v = <text>`) that does not evaluate: a
// name that is nothing is r(111) "<name> not found"; anything else invalid
// syntax, r(198). `tail` is nl's own line after the evaluator's, when it has one.
ojson nlEvalFailure(const std::string& text, const std::string& tail) {
  const std::string t = nlTrim(text);
  const std::string more = tail.empty() ? std::string() : "\n" + tail;
  if (nlIsName(t)) return nlRc(t + " not found" + more, 111);
  return nlRc("invalid syntax" + more, 198);
}

// The parameters of an engine expression in the order they first appear
// ({name}, {name=init}, {eq:var}): nl's e(b) order.
std::vector<std::string> nlParamOrder(const std::string& eng) {
  std::vector<std::string> out;
  for (size_t i = eng.find('{'); i != std::string::npos; i = eng.find('{', i + 1)) {
    const size_t close = eng.find('}', i);
    if (close == std::string::npos) break;
    std::string in = eng.substr(i + 1, close - i - 1);
    in = nlTrim(in.substr(0, in.find('=')));
    if (std::find(out.begin(), out.end(), in) == out.end()) out.push_back(in);
  }
  return out;
}

// The engine expression with parameter `name`'s initial value set to `v` (at
// full precision: initial() writes the value into the parameter vector, not
// through the expression parser): the value on its first occurrence, none on
// the others.
std::string nlSetInit(const std::string& eng, const std::string& name, double v) {
  std::string out;
  bool first = true;
  size_t at = 0;
  for (size_t i = eng.find('{'); i != std::string::npos; i = eng.find('{', at)) {
    const size_t close = eng.find('}', i);
    if (close == std::string::npos) break;
    out += eng.substr(at, i - at);
    const std::string in = eng.substr(i + 1, close - i - 1);
    const std::string nm = nlTrim(in.substr(0, in.find('=')));
    if (nm != name) {
      out += eng.substr(i, close - i + 1);
    } else {
      char b[64];
      std::snprintf(b, sizeof b, "%.17g", v);
      out += "{" + nm + (first ? std::string("=") + b : std::string()) + "}";
      first = false;
    }
    at = close + 1;
  }
  return out + eng.substr(at);
}

// initial(): `matname [, copy]` or `name # [name # ...]` (nl.ado ParseInitial:
// a matrix's columns by name, or with copy by position; else pairs of a
// parameter and its value). `params` are the parameters in e(b) order, as the
// engine names them (name, or eq:var); their stripe is /name or eq:var.
std::optional<ojson> nlApplyInitial(const std::string& raw, const std::vector<std::string>& params,
                                    SessionState& session, std::string& eng) {
  auto stripeOf = [](const std::string& p) { return p.find(':') == std::string::npos ? "/" + p : p; };
  auto find = [&](const std::string& nm) -> int {
    for (size_t j = 0; j < params.size(); ++j)
      if (params[j] == nm || stripeOf(params[j]) == nm) return static_cast<int>(j);
    return -1;
  };
  std::string spec = raw, sub;
  const size_t comma = raw.find(',');
  if (comma != std::string::npos) {
    spec = raw.substr(0, comma);
    sub = nlTrim(raw.substr(comma + 1));
  }
  const std::vector<std::string> w = nlWords(spec);
  // the matrix form: one name, an optional `copy`
  if (w.size() == 1 && nlIsName(w[0]) && (sub.empty() || sub == "copy")) {
    const eval::EvalMatrix* m = session.eval.findMatrix(w[0]);
    if (m == nullptr) return nlRc("matrix " + w[0] + " not found", 480);
    if (m->data.empty()) return nlRc("matrix " + w[0] + " not found", 480);
    const std::vector<double>& row = m->data[0];
    if (sub == "copy") {
      if (row.size() != params.size())
        return nlRc("initial matrix must have as many columns as parameters in model", 480);
      for (size_t j = 0; j < params.size(); ++j) eng = nlSetInit(eng, params[j], row[j]);
      return std::nullopt;
    }
    for (size_t c = 0; c < row.size() && c < m->colnames.size(); ++c)
      if (const int j = find(m->colnames[c]); j >= 0) eng = nlSetInit(eng, params[static_cast<size_t>(j)], row[c]);
    return std::nullopt;
  }
  if (!sub.empty() || w.size() % 2 != 0) return nlRc("invalid initial() option", 480);
  std::string cnames;
  for (const auto& p : params) cnames += (cnames.empty() ? "" : " ") + stripeOf(p);
  for (size_t t = 0; t + 1 < w.size(); t += 2) {
    const int j = find(w[t]);
    if (j < 0)
      return nlRc("invalid parameter " + w[t] + " in initial()\n    Expected one of " + cnames, 480);
    const std::optional<double> v = evalScalarExpr(w[t + 1], session);
    if (!v.has_value()) return nlEvalFailure(w[t + 1], "");
    eng = nlSetInit(eng, params[static_cast<size_t>(j)], *v);
  }
  return std::nullopt;
}

// `word` is `full` cut to at least `minLen` characters, as typed (the vce()
// type words of a resampling prefix are lower case only).
bool nlCut(const std::string& word, const std::string& full, size_t minLen) {
  return word.size() >= minLen && word.size() <= full.size() && full.compare(0, word.size(), word) == 0;
}

// The vce() words that hand an estimation command to a resampling prefix:
// bootstrap is `boot`...`bootstrap` or `bs`...`bstrap`; jackknife is
// `jack`...`jackknife`, `jackn`...`jacknife` or `jk`...`jknife`.
bool nlBootstrapWord(const std::string& w) { return nlCut(w, "bootstrap", 4) || nlCut(w, "bstrap", 2); }
bool nlJackknifeWord(const std::string& w) {
  return nlCut(w, "jackknife", 4) || nlCut(w, "jacknife", 5) || nlCut(w, "jknife", 2);
}

// The command line with option `name` taken out (`name(...)` when `withArgs`,
// else the bare word), everything else as typed. Only the option list (after
// the first comma at depth 0) is searched.
std::string nlDropOption(const std::string& line, const std::string& name, bool withArgs) {
  int depth = 0;
  bool inOpts = false;
  for (size_t i = 0; i < line.size(); ++i) {
    const char c = line[i];
    if (c == '(' || c == '{' || c == '[') {
      ++depth;
      continue;
    }
    if (c == ')' || c == '}' || c == ']') {
      --depth;
      continue;
    }
    if (depth != 0) continue;
    if (c == ',') {
      inOpts = true;
      continue;
    }
    if (!inOpts || !(std::isalpha(static_cast<unsigned char>(c)) || c == '_')) continue;
    if (i > 0 && (std::isalnum(static_cast<unsigned char>(line[i - 1])) || line[i - 1] == '_')) continue;
    size_t e = i;
    while (e < line.size() && (std::isalnum(static_cast<unsigned char>(line[e])) || line[e] == '_')) ++e;
    size_t p = e;
    while (p < line.size() && std::isspace(static_cast<unsigned char>(line[p]))) ++p;
    const bool named = lowerM4(line.substr(i, e - i)) == name;
    const bool paren = p < line.size() && line[p] == '(';
    if (named && withArgs && paren) {
      int d = 0;
      size_t r = p;
      for (; r < line.size(); ++r) {
        if (line[r] == '(') ++d;
        else if (line[r] == ')' && --d == 0) break;
      }
      size_t end = r < line.size() ? r + 1 : r;
      if (end < line.size() && std::isspace(static_cast<unsigned char>(line[end]))) ++end;
      else if (i > 0 && std::isspace(static_cast<unsigned char>(line[i - 1]))) --i;
      return line.substr(0, i) + line.substr(end);
    }
    if (named && !withArgs && !paren) {
      if (e < line.size() && std::isspace(static_cast<unsigned char>(line[e]))) ++e;
      else if (i > 0 && std::isspace(static_cast<unsigned char>(line[i - 1]))) --i;
      return line.substr(0, i) + line.substr(e);
    }
    i = e - 1;
  }
  return line;
}

// A prefix option list's options as (lower-cased name, argument or nullopt).
std::vector<std::pair<std::string, std::optional<std::string>>> nlPrefixOptions(const std::string& opts) {
  std::vector<std::pair<std::string, std::optional<std::string>>> out;
  size_t i = 0;
  while (i < opts.size()) {
    while (i < opts.size() && (std::isspace(static_cast<unsigned char>(opts[i])) || opts[i] == ',')) ++i;
    const size_t ns = i;
    while (i < opts.size() && (std::isalnum(static_cast<unsigned char>(opts[i])) || opts[i] == '_')) ++i;
    if (i == ns) {
      if (i < opts.size()) ++i;
      continue;
    }
    std::string key = lowerM4(opts.substr(ns, i - ns));
    std::optional<std::string> val;
    if (i < opts.size() && opts[i] == '(') {
      int depth = 1;
      const size_t vs = ++i;
      while (i < opts.size() && depth > 0) {
        if (opts[i] == '(') ++depth;
        else if (opts[i] == ')') --depth;
        if (depth > 0) ++i;
      }
      val = nlTrim(opts.substr(vs, i - vs));
      if (i < opts.size()) ++i;
    }
    out.emplace_back(std::move(key), std::move(val));
  }
  return out;
}

// vce(bootstrap[, options]) / vce(jackknife[, options]): nl hands itself to the
// prefix (Stata's `_vce_parserun nl`): `<method> _b, <options>: nl <the line
// without vce()>`. nl's own level() becomes the prefix's level (a different
// level() suboption is r(198)), nl's `nodots` goes to the prefix, and weights
// are r(101) under bootstrap (nl.ado; vce(jackknife) is refused by name, see
// below). Afterwards the model in memory is nl's
// full-sample fit with the prefix's e(V), table and e() (bank 287ec3c8
// `vce(bootstrap, reps(20))`: e(cmd) nl, e(prefix) bootstrap, e(vce)
// bootstrap), so that nl's postestimation reads it.
ojson nlResampled(const std::string& method, const std::string& subopts, bool nodots, const std::string& wtype,
                  const std::string& rawLine, const eval::ParsedCommand& parsed, SessionState& session) {
  if (method == "bootstrap" && !wtype.empty()) return nlRc("weights not allowed with bootstrap estimation", 101);
  // This build's jackknife prefix takes only `name=expression` lists, not the
  // `_b` list vce(jackknife) hands it.
  if (method == "jackknife") return nlNotImplemented("Option `vce(jackknife)`");
  std::string opts = subopts;
  std::optional<std::string> cmdLevel;
  for (const auto& [k, v] : parsed.opts)
    if (k == "level" && !v.isBool) cmdLevel = nlTrim(v.strValue);
  std::optional<std::string> subLevel;
  for (const auto& [ok, ov] : nlPrefixOptions(opts))
    if (nlCut(ok, "level", 1) && ov.has_value()) subLevel = *ov;
  auto levelValue = [&session](const std::optional<std::string>& t) -> std::optional<double> {
    if (!t.has_value()) return std::nullopt;
    const std::optional<double> x = nlNumber(*t);
    if (!x.has_value() || *x == static_cast<double>(session.level)) return std::nullopt;  // as not given
    return x;
  };
  const std::optional<double> cmdL = levelValue(cmdLevel), subL = levelValue(subLevel);
  if (cmdL.has_value() && subL.has_value() && *cmdL != *subL)
    return nlRc("option level() of " + method + " conflicts with option level() of nl", 198);
  if (cmdLevel.has_value() && (cmdL.has_value() || !subLevel.has_value()))
    opts += (opts.empty() ? "" : " ") + std::string("level(") + *cmdLevel + ")";
  if (nodots) opts += (opts.empty() ? "" : " ") + std::string("nodots");

  // the line after its command word, as typed
  std::string rest = trimM4(rawLine);
  {
    const std::string& leaf = session.leafCmdExpanded;
    size_t a = leaf.find_first_not_of(" \t");
    a = a == std::string::npos ? a : leaf.find_first_of(" \t,(", a);
    a = a == std::string::npos ? a : leaf.find_first_not_of(" \t", a);
    if (a != std::string::npos) rest = leaf.substr(a);
  }
  auto errorOf = [](const ojson& r) -> const ojson* {
    if (r.is_object()) return r.value("type", std::string()) == "error" ? &r : nullptr;
    if (r.is_array())
      for (const auto& b : r)
        if (b.is_object() && b.value("type", std::string()) == "error") return &b;
    return nullptr;
  };
  std::string inner = nlDropOption(rest, "vce", true);
  if (nodots) inner = nlDropOption(inner, "nodots", false);
  if (cmdLevel.has_value()) inner = nlDropOption(inner, "level", true);
  inner = trimM4(inner);
  if (!inner.empty() && inner.back() == ',') inner = trimM4(inner.substr(0, inner.size() - 1));
  inner = "nl " + inner;
  // The full-sample fit on its own first, for the matrices the prefix keeps
  // (nl draws no random numbers, so the replicate draws are unchanged).
  std::vector<std::pair<std::string, eval::EvalMatrix>> kept;
  std::optional<LastModel> fullFit;
  double kEq = 0;
  {
    const ojson full = dispatch(inner, session);
    if (const ojson* err = errorOf(full)) return *err;
    for (const auto& kv : session.eval.eMatrices)
      if (kv.first != "b" && kv.first != "V" && kv.first != "V_modelbased") kept.push_back(kv);
    fullFit = session.lastModel();
    if (const double* v = session.eval.eScalars.find("k_eq")) kEq = *v;
  }
  ojson out = runResample(method, "", "_b", opts, inner, session);
  if (const ojson* err = errorOf(out)) return *err;
  // The model record is nl's full-sample fit under the prefix's e().
  if (fullFit.has_value() && session.lastModel().has_value()) {
    LastModel updated = *session.lastModel();
    updated.cobraCmd = fullFit->cobraCmd;
    updated.stataCmd = fullFit->stataCmd;
    updated.y = fullFit->y;
    updated.x = fullFit->x;
    auto strings = session.eval.eStrings;
    auto scalars = session.eval.eScalars;
    auto matrices = session.eval.eMatrices;
    auto onFit = session.eOnFitNames;
    session.setLastModel(std::move(updated));
    session.eval.eStrings = std::move(strings);
    session.eval.eScalars = std::move(scalars);
    session.eval.eMatrices = std::move(matrices);
    session.eOnFitNames = std::move(onFit);
  }
  for (auto& [nm, mtx] : kept) {
    session.noteEOnFit(nm);
    bool done = false;
    for (auto& kv : session.eval.eMatrices)
      if (kv.first == nm) {
        kv.second = mtx;
        done = true;
      }
    if (!done) session.eval.eMatrices.emplace_back(nm, mtx);
  }
  e3::setEStringOnFit(session, "cmdline", "nl " + rest);
  // nl's equations: every free parameter /name is one (e(k_eq) of the fit), and
  // its expression is `[/]_b[name]` (bank 287ec3c8 e(exp1) `[/]_b[b0]`, k_eq 2).
  e3::setEScalarOnFit(session, "k_eq", kEq);
  for (int j = 1;; ++j) {
    const std::string key = "exp" + std::to_string(j);
    if (!session.eval.eStrings.contains(key)) break;
    const std::string x = session.eval.eStrings.get(key);
    if (x.rfind("_b[/", 0) == 0) e3::setEStringOnFit(session, key, "[/]_b[" + x.substr(4));
  }
  // e(seed), hidden, repeats e(rngstate); s(exit) says the prefix ran the
  // command (Stata's _vce_parserun).
  e3::setEStringOnFit(session, "seed", session.eval.eStrings.get("rngstate", std::string()));
  session.eval.markEHidden("seed", session.eval.eStrings.generationOf("seed"));
  session.eval.rStrings.set(std::string("\x01s:") + "exit", "exit");
  if (session.lastEstBlock.has_value() && session.lastEstBlock->is_object()) {
    double level = static_cast<double>(session.level);
    if (out.is_array())
      for (const auto& b : out)
        if (b.is_object() && b.value("type", std::string()) == "resample") level = b.value("level", level);
    (void)postRTableFromBlock(session, *session.lastEstBlock, level);
  }
  return out;
}

// nl's options with the shortest spelling Stata takes for each, from the
// capitalised stems of nl.ado's syntax lines (Estimate1, ParseOptimizationOptions,
// ParseDefines), the resampling-vce parser's (nodots) and _get_diopts'
// (coeflegend): `ITERate` takes iter..iterate, `epsilon` only in full.
struct NlOptSpelling {
  const char* name;
  size_t minLen;
};
constexpr NlOptSpelling kNlOptSpellings[] = {
    {"vce", 3},         {"robust", 1},       {"cluster", 2},      {"level", 1},       {"variables", 2},
    {"lnlsq", 2},       {"hc2", 3},          {"hc3", 3},          {"iterate", 4},     {"noconstant", 3},
    {"hasconstant", 1}, {"nolog", 4},        {"log", 3},          {"tolerance", 3},   {"ltolerance", 4},
    {"nrtolerance", 5}, {"nonrtolerance", 7}, {"eps", 3},         {"delta", 3},       {"epsilon", 7},
    {"initial", 2},     {"nodots", 6},       {"from", 4},         {"leave", 3},       {"title", 5},
    {"title2", 6},      {"mse1", 4},         {"constraints", 6},  {"parameters", 5},  {"nparameters", 6},
    {"define", 3},      {"search", 3},       {"minderiv", 4},     {"trace", 2},       {"showstep", 8},
    {"showtolerance", 7}, {"gradient", 4},   {"hessian", 4},      {"difficult", 3},   {"coeflegend", 5},
};

// The option words as typed (the dispatcher hands the handler canonical names,
// which a prefix rule with a 2-character floor produced): a word that is no
// option's spelling in kNlOptSpellings is not one of nl's options -- `to(1)`,
// `it(1)`, `epsi()`, `nol` (shorter than the stem). Stata lets such a word fall
// through to nl's catch-all and refuses it there, after its other checks,
// "option ... not allowed" r(198); until then it acts on nothing. `bad[i]` marks
// parsed.opts[i]; `refusal` is the refusal for the first one.
struct NlSpellings {
  std::vector<char> bad;
  std::optional<ojson> refusal;
};
NlSpellings nlCheckSpellings(const std::string& rawLine, const eval::ParsedCommand& parsed) {
  NlSpellings out;
  out.bad.assign(parsed.opts.size(), 0);
  eval::ParsedCommand p;
  try {
    p = eval::tokenize(rawLine);
  } catch (const eval::TokenizerError&) {
    return out;
  }
  if (p.opts.size() != parsed.opts.size()) return out;
  for (size_t i = 0; i < p.opts.size(); ++i) {
    const std::string w = lowerM4(p.opts[i].first);
    bool ok = false;
    for (const NlOptSpelling& s : kNlOptSpellings)
      if (nlCut(w, s.name, s.minLen)) {
        ok = true;
        break;
      }
    if (ok) continue;
    out.bad[i] = 1;
    if (!out.refusal)
      out.refusal = nlRc("option " + p.opts[i].first + (p.opts[i].second.isBool ? std::string() : "()") +
                             " not allowed",
                         198);
  }
  return out;
}

// Index of the comma that opens the option list: the first at depth 0 of () {} [].
size_t nlOptionComma(const std::string& s) {
  int depth = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (c == '(' || c == '{' || c == '[') ++depth;
    else if (c == ')' || c == '}' || c == ']') --depth;
    else if (c == ',' && depth == 0) return i;
  }
  return std::string::npos;
}

}  // namespace

ojson runNlM4(const std::string& rawLine, const eval::ParsedCommand& parsed, SessionState& session) {
  // ---- the form --------------------------------------------------------------
  std::string s = trimM4(rawLine);
  {
    const auto w = nlWords(s);
    if (!w.empty() && lowerM4(w[0]) == "nl") s = nlTrim(s.substr(s.find(w[0]) + w[0].size()));
  }
  const size_t optComma = nlOptionComma(s);
  const std::string head = nlTrim(s.substr(0, optComma));
  std::string type, depvar, rhs, title, sexpprogName;
  std::vector<std::string> progVars;
  if (!head.empty() && head[0] == '(') {
    type = "sexpress";
    int depth = 0;
    size_t rp = std::string::npos;
    for (size_t i = 0; i < head.size(); ++i) {
      if (head[i] == '(') ++depth;
      else if (head[i] == ')' && --depth == 0) { rp = i; break; }
    }
    if (rp == std::string::npos)
      return engineErrorBlockM4("syntax_error: nl expression has no closing ')'", "syntax_error");
    const std::string eq = head.substr(1, rp - 1);
    int d = 0;
    size_t at = std::string::npos;
    for (size_t i = 0; i < eq.size(); ++i) {
      const char c = eq[i];
      if (c == '(' || c == '{' || c == '[') ++d;
      else if (c == ')' || c == '}' || c == ']') --d;
      else if (c == '=' && d == 0) { at = i; break; }
    }
    if (at == std::string::npos) return nlRc("equal sign expected in the expression", 198);
    depvar = nlTrim(eq.substr(0, at));
    rhs = eq.substr(at + 1);
  } else {
    // NAME: varlist  /  NAME @ varlist
    size_t sep = std::string::npos;
    for (size_t i = 0; i < head.size(); ++i)
      if (head[i] == ':' || head[i] == '@') { sep = i; break; }
    if (sep == std::string::npos)
      return engineErrorBlockM4("The old (Stata 9) `nl fcn depvar ...` syntax is a valid Stata form "
                                "that this version of PIET does not implement.",
                                "unsupported_command");
    sexpprogName = nlTrim(head.substr(0, sep));
    static const std::set<std::string> kBuiltin = {"exp3", "exp2", "exp2a", "log4", "log3", "gom4", "gom3"};
    if (head[sep] == '@')
      return engineErrorBlockM4("`nl " + sexpprogName + " @ ...` (a function evaluator program) is a "
                                "valid Stata form that this version of PIET does not implement.",
                                "unsupported_command");
    if (!kBuiltin.count(sexpprogName))
      return engineErrorBlockM4("`nl " + sexpprogName + ": ...` (a user-written substitutable "
                                "expression program) is a valid Stata form that this version of PIET "
                                "does not implement.",
                                "unsupported_command");
    type = "sexpprog";
    // the varlist: up to the qualifiers
    std::string vl = head.substr(sep + 1);
    const size_t br = vl.find('[');
    if (br != std::string::npos) vl = vl.substr(0, br);
    std::vector<std::string> toks;
    for (const std::string& t : nlWords(vl)) {
      if (t == "if" || t == "in") break;
      toks.push_back(t);
    }
    for (const std::string& t : toks) {
      bool ambiguous = false;
      const auto full = resolveVarName(t, session, &ambiguous);
      if (!full.has_value())
        return nlRc("variable " + t + (ambiguous ? " ambiguous abbreviation" : " not found"), 111);
      progVars.push_back(*full);
    }
    if (progVars.size() > 2) return nlRc("too many variables specified", 103);
    if (progVars.size() < 2) return nlRc("too few variables specified", 102);
    depvar = progVars[0];
  }

  // ---- options (keys arrive canonical: dispatch/options_support.cpp) ---------
  std::string vceRaw, clusterOpt, lnlsq, iterate, hascons, initial;
  std::optional<std::string> tolerance, ltolerance, nrtolerance, epsOpt, epsilon, delta;
  bool robustOpt = false, hc2 = false, hc3 = false, nocons = false, nonrtol = false, nodots = false;
  bool initialGiven = false;
  std::vector<std::string> variables;
  const NlSpellings spellings = nlCheckSpellings(rawLine, parsed);
  for (size_t oi = 0; oi < parsed.opts.size(); ++oi) {
    if (spellings.bad[oi]) continue;  // refused below, where Stata refuses it
    const auto& [k, v] = parsed.opts[oi];
    const std::string val = v.isBool ? std::string() : v.strValue;
    if (k == "vce") vceRaw = nlTrim(val);
    else if (k == "robust") robustOpt = true;
    else if (k == "cluster") clusterOpt = nlTrim(val);
    else if (k == "hc2") hc2 = true;
    else if (k == "hc3") hc3 = true;
    else if (k == "lnlsq") lnlsq = nlTrim(val);
    else if (k == "iterate") iterate = nlTrim(val);
    else if (k == "noconstant") nocons = true;
    else if (k == "hasconstant") hascons = nlTrim(val);
    else if (k == "tolerance") tolerance = nlTrim(val);
    else if (k == "ltolerance") ltolerance = nlTrim(val);
    else if (k == "nrtolerance") nrtolerance = nlTrim(val);
    else if (k == "nonrtolerance") nonrtol = true;
    else if (k == "eps") epsOpt = nlTrim(val);
    else if (k == "epsilon") epsilon = nlTrim(val);
    else if (k == "delta") delta = nlTrim(val);
    else if (k == "nodots") nodots = true;
    else if (k == "initial") {
      initial = nlTrim(val);
      initialGiven = true;
    } else if (k == "variables") {
      for (const std::string& t : nlWords(val)) {
        bool ambiguous = false;
        const auto full = resolveVarName(t, session, &ambiguous);
        if (!full.has_value())
          return nlRc("variable " + t + (ambiguous ? " ambiguous abbreviation" : " not found"), 111);
        // variables() is a numeric varlist (nl.ado's syntax)
        if (session.datastore() != nullptr &&
            serset::storageType(session, *session.datastore(), *full).rfind("str", 0) == 0)
          return nlRc("string variables not allowed in varlist;\n" + *full + " is a string variable", 109);
        variables.push_back(*full);
      }
    }
  }
  const std::string wt = parsed.weightVar.has_value() && !parsed.weightVar->empty()
                             ? lowerM4(parsed.weightType.value_or("aw"))
                             : std::string();
  std::string wtype;  // e(wtype)
  if (wt == "aw" || wt == "aweight") wtype = "aweight";
  else if (wt == "pw" || wt == "pweight") wtype = "pweight";
  else if (wt == "fw" || wt == "fweight") wtype = "fweight";
  else if (wt == "iw" || wt == "iweight") wtype = "iweight";
  else if (!wt.empty()) return nlRc(wt + " not allowed", 101);

  // The order of nl's checks (nl.ado, then the parsers it calls):
  //  1. its own weight checks on the vce() text (`jack`, `hac`, `boot`, `clust`
  //     as its first letters), r(101);
  //  2. the resampling-vce parser, for any non-empty vce(): `robust` beside a
  //     vce() is r(198) (nl does not allow it there), then bootstrap /
  //     jackknife hand nl to the prefix;
  //  3. the optimizer's options (below);
  //  4. Stata's vce parser on gnr, robust, cluster VAR, hc2, hc3, hac;
  //  5. nl's own combinations (hc2 / hc3 / cluster, hasconstant / noconstant).
  std::string vce = "gnr", clusterVar;
  const size_t vceComma = vceRaw.find(',');
  const std::vector<std::string> vceWords = nlWords(vceRaw.substr(0, vceComma));
  const std::string vceW0 = vceWords.empty() ? std::string() : vceWords[0];
  if (!vceRaw.empty()) {
    if (vceW0.rfind("jack", 0) == 0 && wtype == "aweight")
      return nlRc("weight aweight not allowed with vce(jackknife)", 101);
    if (vceW0.rfind("hac", 0) == 0 && !wtype.empty()) return nlRc("weights not allowed with vce(hac)", 101);
    if (vceW0.rfind("boot", 0) == 0 && !wtype.empty())
      return nlRc("weights not allowed with vce(bootstrap)", 101);
    if (vceW0.rfind("clust", 0) == 0 && wtype == "aweight")
      return nlRc("weight aweight not allowed with vce(cluster)", 101);
    if (robustOpt) return nlRc("options vce() and robust may not be combined", 198);
    if (vceWords.size() == 1 && (nlBootstrapWord(vceW0) || nlJackknifeWord(vceW0)))
      return nlResampled(nlBootstrapWord(vceW0) ? "bootstrap" : "jackknife",
                         vceComma == std::string::npos ? std::string() : nlTrim(vceRaw.substr(vceComma + 1)),
                         nodots, wtype, rawLine, parsed, session);
  }
  // 3. The optimizer's options, checked as nl.ado checks them, in its order.
  // eps() is the old name of tolerance() and delta() of epsilon(); each takes
  // a number (else confirm's r(7)) within its range (else r(198)).
  std::vector<ojson> notes;
  auto noteText = [&notes](const std::string& t) {
    ojson n;
    n["type"] = "display";
    n["text"] = t;
    notes.push_back(std::move(n));
  };
  if (tolerance && epsOpt) return nlRc("options tolerance(#) and eps(#) cannot both be specified", 184);
  if (delta && epsilon) return nlRc("options epsilon(#) and delta(#) cannot both be specified", 184);
  auto numberIn = [](const std::optional<std::string>& t, const char* name, bool positive,
                     double& out) -> std::optional<ojson> {
    const std::optional<double> v = nlNumber(*t);
    if (!v.has_value()) return nlRc(std::string("option ") + name + "(#) must be a number", 7);
    if (positive ? (*v <= 0 || *v > 1) : (*v < 0 || *v > 1))
      return nlRc(std::string("option ") + name + "(#) must be a " + (positive ? "positive" : "nonnegative") +
                      " number and cannot exceed 1",
                  198);
    out = *v;
    return std::nullopt;
  };
  std::vector<std::string> optimArgs;
  auto passNum = [&optimArgs](const char* flag, double v) {
    char b[64];
    std::snprintf(b, sizeof b, "%.17g", v);
    optimArgs.push_back(flag);
    optimArgs.push_back(b);
  };
  {
    double v = 0;
    if (tolerance) {
      if (auto err = numberIn(tolerance, "tolerance", false, v)) return *err;
      passNum("--tolerance", v);
    } else if (epsOpt) {
      if (auto err = numberIn(epsOpt, "eps", false, v)) return *err;
      noteText("note: option eps(#) has been deprecated, use option tolerance(#) instead.");
      passNum("--tolerance", v);
    }
    if (nrtolerance && nonrtol)
      return nlRc("options nrtolerance(#) and nonrtolerance cannot both be specified", 184);
    if (nrtolerance) {
      if (auto err = numberIn(nrtolerance, "nrtolerance", false, v)) return *err;
      passNum("--nrtolerance", v);
    }
    if (nonrtol) optimArgs.push_back("--nonrtolerance");
    if (ltolerance) {
      if (auto err = numberIn(ltolerance, "ltolerance", false, v)) return *err;
      passNum("--ltolerance", v);
    }
    if (epsilon) {
      if (auto err = numberIn(epsilon, "epsilon", true, v)) return *err;
      passNum("--epsilon", v);
    }
    if (delta) {
      if (auto err = numberIn(delta, "delta", true, v)) return *err;
      noteText("note: option delta(#) has been deprecated, use option epsilon(#) instead.");
      passNum("--epsilon", v);
    }
    if (!iterate.empty()) {
      const std::optional<double> it = nlNumber(iterate);
      if (!it.has_value() || *it != std::floor(*it) || *it < 0 || *it > 2147483647.0)
        return nlRc("iterate(#) must be a nonnegative integer", 198);
      passNum("--iterate", *it);
    }
  }
  // 4. Stata's vce parser: the type word (vcetype <word> not allowed); a
  // pweight takes only robust, cluster, gnr and hc2 (nl's pwallowed list); a
  // cluster() option with vce(cluster) must name the same variable, and with
  // any other vce() is refused.
  if (!vceRaw.empty()) {
    const std::vector<std::string>& w = vceWords;
    const std::string& w0 = vceW0;
    if (vceComma != std::string::npos) return nlRc("option vce() incorrectly specified", 198);
    if (w0 == "gnr") vce = "gnr";
    else if (nlAbbrev(w0, "robust", 1)) vce = "robust";
    else if (nlAbbrev(w0, "cluster", 2)) {
      if (w.size() != 2) return nlRc("option vce() incorrectly specified", 198);
      vce = "cluster";
      clusterVar = w[1];
    } else if (w0 == "hc2" || w0 == "hc3") vce = w0;
    else if (w0 == "hac") vce = "hac";
    else return nlRc("vcetype " + (w.empty() ? std::string() : w[0]) + " not allowed", 198);
    if (wtype == "pweight" && vce == "hc3") return nlRc("pweights not allowed with option vce(hc3)", 198);
    if (vce == "hac") return nlNotImplemented("Option `vce(hac)`");
    if (w.size() > 1 && vce != "cluster") return nlRc("option vce() incorrectly specified", 198);
    if (!clusterOpt.empty()) {
      if (vce != "cluster") return nlRc("only one of options cluster() or vce(" + vce + ") is allowed", 198);
      bool amb1 = false, amb2 = false;
      const auto a1 = resolveVarName(clusterVar, session, &amb1);
      const auto a2 = resolveVarName(clusterOpt, session, &amb2);
      if (a1.has_value() && a2.has_value() && *a1 != *a2)
        return nlRc("options cluster(clustvar) and vce(cluster clustvar) are in conflict", 100);
    }
  } else if (!clusterOpt.empty()) {
    vce = "cluster";
    clusterVar = clusterOpt;
  }
  if (robustOpt && vce == "gnr") vce = "robust";
  // 5. nl's own combinations.
  if (hc2 || hc3) {
    if (hc2 && hc3) return nlRc("options hc2 and hc3 cannot be combined", 184);
    if (vce == "cluster") return nlRc(std::string("options ") + (hc2 ? "hc2" : "hc3") + " with cluster() cannot be combined", 184);
    if (!vceRaw.empty()) return nlRc(std::string("options vce() and ") + (hc2 ? "hc2" : "hc3") + " cannot be combined", 184);
    vce = hc2 ? "hc2" : "hc3";
  }
  if (!clusterVar.empty()) {
    bool ambiguous = false;
    const auto full = resolveVarName(clusterVar, session, &ambiguous);
    if (!full.has_value())
      return nlRc("variable " + clusterVar + (ambiguous ? " ambiguous abbreviation" : " not found"), 111);
    clusterVar = *full;
  }
  // A word that is none of nl's option spellings, and `nodots` (it belongs to a
  // resampling prefix, handed to it above): nl's catch-all refuses them.
  if (spellings.refusal) return *spellings.refusal;
  if (nodots) return nlRc("option nodots not allowed", 198);
  // lnlsq(k): k is an expression, evaluated once (nl.ado ParseLnLsq).
  if (!lnlsq.empty()) {
    const std::optional<double> k = evalScalarExpr(lnlsq, session);
    if (!k.has_value())
      return nlEvalFailure(lnlsq, "invalid option lnlsq(" + lnlsq + "): failed to evaluate " + lnlsq);
    char b[64];
    std::snprintf(b, sizeof b, "%.17g", *k);
    lnlsq = b;
  }

  // A pweight takes the robust VCE (vce(gnr) and hc2 stay as asked).
  if (wtype == "pweight" && vce == "gnr" && vceRaw.empty()) vce = "robust";
  if (!hascons.empty() && nocons) return nlRc("options hasconstant() and noconstant cannot be combined", 184);
  if (!wtype.empty() && (vce == "hc2" || vce == "hc3"))
    return nlNotImplemented("Option `vce(" + vce + ")` with weights");
  if (wtype == "iweight" && (vce == "robust" || vce == "cluster"))
    return nlNotImplemented("Option `vce(" + vce + ")` with iweights");

  // ---- the engine ------------------------------------------------------------
  std::vector<std::string> common;
  if (parsed.ifExpr.has_value()) {
    common.push_back("--keepif");
    common.push_back(*parsed.ifExpr);
  }
  if (auto err = pushInRangeKeepifM4(session, parsed, common, "nl")) return *err;
  if (!wtype.empty()) {
    common.push_back("--weight");
    common.push_back(*parsed.weightVar);
    common.push_back("--wtype");
    common.push_back(wtype.substr(0, 1) + "w");
  }
  common.push_back("--vce");
  common.push_back(vce);
  if (vce == "cluster") {
    common.push_back("--cluster");
    common.push_back(clusterVar);
  }
  if (!variables.empty()) {
    common.push_back("--markout");
    common.push_back(joinCommaM4(variables));
  }
  NlSexp sx;
  if (type == "sexpprog") {
    if (wtype == "pweight") return nlRc("pweight not allowed", 101);
    std::vector<std::string> argv = {"nl", "--sexpprog", sexpprogName, "--vars",
                                     progVars[0] + "," + progVars[1], "--data", *session.currentHbin()};
    argv.insert(argv.end(), common.begin(), common.end());
    ojson raw;
    try {
      raw = runCobraJsonM4(argv);
    } catch (const CobraError& ce) {
      return engineErrorBlockM4(cobraErrorStrM4(ce), ce.code);
    }
    // the program's equation, its initial values written at 16 digits (nlCanon
    // then keeps each as the expression parser does)
    const std::string eq = raw["sexpprog"]["eq"].get<std::string>();
    title = raw["sexpprog"]["title"].get<std::string>();
    rhs = eq.substr(eq.find('=') + 1);
  }
  if (auto err = nlCanon(rhs, session, sx)) return *err;
  if (initialGiven)
    if (auto err = nlApplyInitial(initial, nlParamOrder(sx.engineExpr), session, sx.engineExpr)) return *err;

  std::vector<std::string> argv = {"nl", "--expr", "(" + depvar + " = " + sx.engineExpr + ")"};
  argv.insert(argv.end(), common.begin(), common.end());
  argv.insert(argv.end(), optimArgs.begin(), optimArgs.end());
  argv.push_back("--polish");
  argv.push_back(kNlPolishToMinimum ? "on" : "off");
  if (!lnlsq.empty()) {
    argv.push_back("--lnlsq");
    argv.push_back(lnlsq);
  }
  if (nocons) argv.push_back("--noconstant");
  if (!hascons.empty()) {
    argv.push_back("--hasconstant");
    argv.push_back(hascons);
  }
  pushLevelIfGivenM4(parsed, argv);
  ojson raw;
  ojson block = runP7Mle("nl", argv, session, &raw, /*recordSample=*/true);
  if (block.value("type", std::string()) == "error") {
    // A model with no {parameters} fails inside nl's Gauss-Newton (Mata) with
    // r(3301) "subscript invalid" (vs-stata bank 3c5fc5ed `nl (mpg = 40*exp(-0.0003*weight))`).
    const std::string msg = block.value("message", std::string());
    if (msg.find("has no {parameters}") != std::string::npos)
      return nlRc("subscript invalid", 3301, "engine_error");
    // A string variable: the dependent one is not a numeric variable (r(7)); in
    // the expression it is a type mismatch (r(109)).
    static const std::string kStr = "[factor_misuse] nl: column '";
    if (msg.rfind(kStr, 0) == 0) {
      const std::string var = msg.substr(kStr.size(), msg.find('\'', kStr.size()) - kStr.size());
      if (var == depvar) return nlRc("'" + var + "' found where numeric variable expected", 7);
      return nlRc("type mismatch", 109);
    }
    return block;
  }
  if (!raw.contains("nl") || !raw["nl"].is_object()) return block;
  const ojson& g = raw["nl"];

  // ---- e() -----------------------------------------------------------------
  const std::vector<std::string> pnames = g["params"].get<std::vector<std::string>>();
  const size_t k = pnames.size();
  std::vector<std::string> stripe, bare;
  size_t kAux = 0;
  std::vector<std::string> eqs;
  for (const auto& p : pnames) {
    const size_t c = p.find(':');
    stripe.push_back(c == std::string::npos ? "/" + p : p);
    bare.push_back(c == std::string::npos ? p : p.substr(c + 1));
    if (c == std::string::npos) {
      ++kAux;
      eqs.push_back("/" + p);
    } else if (std::find(eqs.begin(), eqs.end(), p.substr(0, c)) == eqs.end()) {
      eqs.push_back(p.substr(0, c));
    }
  }
  auto setS = [&session](const std::string& nm, double v) { e3::setEScalarOnFit(session, nm, v); };
  auto setM = [&session](const std::string& nm, const std::string& v) { e3::setEStringOnFit(session, nm, v); };
  auto num = [&g](const char* key) {
    return g.contains(key) && g[key].is_number() ? g[key].get<double>() : std::nan("");
  };
  auto postM = [&session](const std::string& nm, eval::EvalMatrix mtx) {
    session.noteEOnFit(nm);
    for (auto& kv : session.eval.eMatrices)
      if (kv.first == nm) {
        kv.second = std::move(mtx);
        return;
      }
    session.eval.eMatrices.emplace_back(nm, std::move(mtx));
  };
  auto sqm = [&stripe](const ojson& rows) {
    eval::EvalMatrix mtx;
    for (const auto& row : rows) {
      std::vector<double> vals;
      for (const auto& x : row) vals.push_back(x.is_number() ? x.get<double>() : std::nan(""));
      mtx.data.push_back(std::move(vals));
    }
    mtx.rownames = stripe;
    mtx.colnames = stripe;
    return mtx;
  };
  {
    eval::EvalMatrix bm;
    bm.data.push_back(g["b"].get<std::vector<double>>());
    bm.rownames = {"y1"};
    bm.colnames = stripe;
    postM("b", bm);
    eval::EvalMatrix im;
    im.data.push_back(g["init"].get<std::vector<double>>());
    im.rownames = {depvar};
    im.colnames = stripe;
    postM("init", im);
    postM("from", im);
  }
  postM("V", sqm(g["V"]));
  if (g.contains("V_modelbased")) postM("V_modelbased", sqm(g["V_modelbased"]));
  else
    for (size_t i = 0; i < session.eval.eMatrices.size(); ++i)
      if (session.eval.eMatrices[i].first == "V_modelbased") {
        session.eval.eMatrices.erase(session.eval.eMatrices.begin() + static_cast<long>(i));
        break;
      }

  const bool converged = g.value("converged", true);
  const double consj = num("cons_j");
  setS("N", num("N"));
  setS("sum_w", num("sum_w"));
  setS("rss", num("rss"));
  setS("tss", num("tss"));
  setS("mss", num("mss"));
  setS("mms", num("mms"));
  setS("msr", num("msr"));
  setS("rmse", num("rmse"));
  setS("df_m", num("df_m"));
  setS("df_r", num("df_r"));
  setS("df_t", num("df_t"));
  setS("r2", num("r2"));
  setS("r2_a", num("r2_a"));
  setS("ll", num("ll"));
  setS("dev", num("dev"));
  setS("cj", consj);
  setS("cons_j", consj);
  setS("gm_2", num("gm_2"));
  setS("log_t", num("log_t"));
  if (g.contains("lnlsq")) setS("lnlsq", num("lnlsq"));
  setS("delta", num("epsilon"));
  setS("epsilon", num("epsilon"));
  setS("ic", num("ic"));
  setS("converge", converged ? 1.0 : 0.0);
  setS("converged", converged ? 1.0 : 0.0);
  setS("rank", num("rank"));
  setS("k", static_cast<double>(k));
  setS("k_aux", static_cast<double>(kAux));
  setS("k_eq", static_cast<double>(eqs.size()));
  setS("k_eq_model", 0);
  setS("k_expr", static_cast<double>(sx.combos.size()));
  setS("version", 19);
  if (vce == "cluster") setS("N_clust", num("N_clust"));

  // the variables: e(varlist) / e(rhs) every variable nl used besides the
  // dependent one (variables() included), e(covariates) the expression's own
  std::vector<std::string> covariates;
  if (raw.contains("variables") && raw["variables"].is_array())
    for (const auto& v : raw["variables"])
      if (v.get<std::string>() != depvar) covariates.push_back(v.get<std::string>());
  std::vector<std::string> varlist = covariates;
  for (const auto& v : variables)
    if (v != depvar && std::find(varlist.begin(), varlist.end(), v) == varlist.end()) varlist.push_back(v);
  std::sort(covariates.begin(), covariates.end());
  std::sort(varlist.begin(), varlist.end());
  auto joinSp = [](const std::vector<std::string>& v) {
    std::string o;
    for (const auto& x : v) o += (o.empty() ? "" : " ") + x;
    return o;
  };
  setM("depvar", depvar);
  setM("params", joinSp(bare));
  setM("sexp", sx.sexp);
  setM("type", type);
  setM("title", title);
  if (!varlist.empty()) {
    setM("varlist", joinSp(varlist));
    setM("rhs", joinSp(varlist));
    setM("covariates", joinSp(covariates));
  } else {
    setM("varlist", "");
    setM("rhs", "");
    setM("covariates", "_NONE");
  }
  setM("expressions", joinSp(sx.combos));
  for (const auto& lc : sx.combos) setM("expr_" + lc, "{" + lc + ":" + sx.comboVars[lc] + "}");
  setM("vce", vce);
  setM("vcetype", vce == "robust" || vce == "cluster" ? "Robust"
                  : vce == "hc2"                      ? "Robust HC2"
                  : vce == "hc3"                      ? "Robust HC3"
                                                      : "");
  setM("clustvar", vce == "cluster" ? clusterVar : std::string());
  setM("wtype", wtype);
  setM("wexp", wtype.empty() ? std::string() : "= " + parsed.weightExp.value_or(*parsed.weightVar));
  setM("marginsok", "default Yhat");
  setM("marginsnotok", "SCores Residuals");
  setM("marginsprop", "noeb minus allcons");
  setM("margins_prolog", "nl_margins_prolog");
  setM("margins_epilog", "nl_margins_epilog");
  setM("predict", "nl_p");
  setM("properties", "b V");
  // Under by:, the group's rows reach this line as an `in a/b` the user did not
  // type; e(cmdline) is the line as typed (bank 5525646b `bysort foreign: nl (...)`).
  if (session.byGroupRange) {
    const std::string line = trimM4(rawLine);
    const size_t at = line.find_first_of(" \t");
    static const std::regex reIn(R"(\s+in\s+[0-9]+/[0-9]+)");
    const std::string rest = at == std::string::npos ? std::string()
                                                     : std::regex_replace(line.substr(at), reIn, "",
                                                                          std::regex_constants::format_first_only);
    setM("cmdline", "nl" + rest);
  }
  setM("cmd", "nl");

  // ---- the block -----------------------------------------------------------
  if (block.contains("coeftable") && block["coeftable"].is_array())
    for (size_t j = 0; j < k && j < block["coeftable"].size(); ++j) block["coeftable"][j]["name"] = stripe[j];
  block["vcetype"] = vce == "gnr" ? "" : vce == "hc2" ? "Robust HC2" : vce == "hc3" ? "Robust HC3" : "Robust";
  if (vce == "cluster") {  // the table's "(Std. err. adjusted for G clusters in VAR)"
    block["vcov_type"] = "cluster(" + clusterVar + ")";
    block["n_clusters"] = num("N_clust");
  }
  if (!title.empty()) block["title"] = title;
  // r(table) is e(b)/e(V)'s on t(e(df_r)), as `var`'s small-sample table is laid
  // out (postestimation/rtable_rclass_lifecycle.cpp buildRTableFromEbV).
  block["var_small_df_r"] = num("df_r");
  session.lastEstBlock = block;
  ojson out = ojson::array();
  for (auto& n : notes) out.push_back(std::move(n));
  if (!wtype.empty() && wtype != "fweight") {
    char buf[64];
    std::snprintf(buf, sizeof buf, "(sum of wgt is %.16g)", num("sum_w"));
    ojson note;
    note["type"] = "display";
    note["text"] = buf;
    out.push_back(std::move(note));
  }
  out.push_back(block);
  // Not converged: everything is posted and the table drawn, then r(430) when
  // the fit took a step (bank 553f2b7b `nl log4: mpg weight`, 1dd4d1d0 `nl
  // (price = {xb: mpg weight} + {b0})`: 300 iterations, rc 430); iterate(0)
  // ends rc 0 with a note (nl.ado's Display).
  if (!converged) {
    if (num("ic") > 0) {
      out.push_back(ojson(eval::errorBlock("engine_error", "convergence not achieved", std::nullopt, std::nullopt,
                                           std::nullopt, std::string("r(430)"))));
    } else {
      ojson note;
      note["type"] = "display";
      note["text"] = "Note: convergence not achieved";
      out.push_back(std::move(note));
    }
  }
  if (out.size() == 1) return block;
  return out;
}

// Stata's vce parser refuses a by prefix with a resampling vce(), naming the
// type word as typed, before any group runs (r(190)).
std::optional<ojson> nlByVceRefusal(const std::string& subRaw) {
  eval::ParsedCommand p;
  try {
    p = eval::tokenize(subRaw);
  } catch (const eval::TokenizerError&) {
    return std::nullopt;
  }
  // the resampling-vce parser: `robust` beside a vce() first, then by: with a
  // bootstrap / jackknife vce()
  bool robust = false;
  for (const auto& [k, v] : p.opts)
    if (v.isBool && nlCut(lowerM4(k), "robust", 1)) robust = true;
  for (const auto& [k, v] : p.opts) {
    if (lowerM4(k) != "vce" || v.isBool || nlTrim(v.strValue).empty()) continue;
    if (robust) return nlRc("options vce() and robust may not be combined", 198);
    const std::vector<std::string> w = nlWords(v.strValue.substr(0, v.strValue.find(',')));
    if (!w.empty() && (nlBootstrapWord(w[0]) || nlJackknifeWord(w[0])))
      return nlRc("prefix by may not be combined with option vce(" + w[0] + ")", 190);
  }
  return std::nullopt;
}

}  // namespace piet::handlers
