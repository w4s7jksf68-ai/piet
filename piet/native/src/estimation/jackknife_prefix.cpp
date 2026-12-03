// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// `jackknife [exp_list] [, options] : command` — the delete-one (or delete-one-
// cluster) jackknife prefix. The family's shared design note is the head of
// jackknife_permute_prefix.cpp; runResample forwards method "jackknife" here.
//
// What it does, as Stata's jackknife defines it (jackknife.ado, _loop_jknife.ado,
// _jk_sum.ado, [R] jackknife Methods and formulas):
//   * e() and r() are cleared, then the command runs once on the data as given
//     (the observed statistics). An e-class command's e(sample) is the set of
//     observations the replicates delete from; an r-class command uses the rows its
//     own if/in selects (every row when it has none).
//   * No exp_list (or `_b`): every column of the command's e(b), named as e(b)
//     names them, e(exp#) `_b[name]`; a command that posts no e(b) is r(100).
//   * Replicate j runs the command (its if/in removed) on the estimation sample
//     less observation j -- or less cluster j under cluster() -- through an `if`
//     on a row-marker column, the way Stata's loop runs `cmd if clid != j &
//     touse`, so time-series operators still see the deleted rows' values.
//   * A replicate posts missing when the command fails, when its e(b) does not
//     have the full sample's columns (`_check_omit`), when a statistic is missing,
//     or when its sample size -- the n() function: e(N) after an e-class command
//     (`eclass`), r(N) after an r-class one (`rclass`), or n(exp) -- is not the
//     full sample's less the deleted rows.
//   * Replicates are stored as float (postfile's default; `double` keeps them
//     double). Over the complete replicates (N_reps of them, n):
//       e(b_jk) = n*b - (n-1)*mean(theta_j)              (mse: mean(theta_j))
//       e(V)    = (n-1)/n * sum (theta_j - mean)(theta_j - mean)'
//                 (mse: deviations from the observed b)
//     with t(n-1) inference: e(df_r) = n - 1.
//   * e(): with the default _b the inner command's e() is copied first (less
//     F chi2 df_r df_m, cmd _estimates_name chi2type novariance clustvar, b V),
//     e(V_modelbased) is the inner e(V), e(cmd) the inner e(cmd), and the model
//     test (F with df_r) of the first equation's coefficients but _cons is posted;
//     with an exp_list e(cmd) is "jackknife". Then jackknife's own: N, N_reps,
//     N_misreps, df_r, rank, k_eq, k_exp, k_eexp, k_extra, singleton, b_jk,
//     N_clust/cluster/clustvar, vce, vcetype, prefix, cmdname, command, exp#,
//     nfunction, title, cmdline.
// Refused by name (not implemented): idcluster(), saving(), keep, strata/svy
// forms, reject(), nocount, an inner command with fweights, pweights or iweights
// (Stata's weighted jackknife loops).
#include "piet/handlers/resampling.h"
#include "piet/handlers/results.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "core/distributions.h"  // t_critical / t_twosided_pvalue
#include "core/ident.h"
#include "estimator_command_support.h"  // postBV / installEsampleMask / invsym / setE*OnFit
#include "io/win_compat.h"
#include "piet/cobra_runner.h"
#include "piet/datastore.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/eval/exprfns.h"  // applyStataFmt
#include "piet/eval/tokenizer.h"
#include "piet/session_state.h"
#include "piet/scratch_seq.h"
#include "piet/strutil.h"
#include "resampling_prefix_internal.h"

namespace piet {
namespace handlers {

using ojson = nlohmann::ordered_json;
using namespace resampling_detail;

namespace {

// The scratch column that marks an r-class command's if/in rows (dropped again by
// reloading the data the full-sample run left).
constexpr const char* kJkTouse = "__piet_jk_touse";

ojson jkRc(const std::string& message, int rc, const std::string& code = "engine_error") {
  return ojson(eval::errorBlock(code, message, std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}

const ojson* firstErr(const ojson& blocks) {
  if (blocks.is_object()) return blocks.value("type", std::string()) == "error" ? &blocks : nullptr;
  if (!blocks.is_array()) return nullptr;
  for (const auto& b : blocks)
    if (b.is_object() && b.value("type", std::string()) == "error") return &b;
  return nullptr;
}

// The words of `head` at bracket depth 0 outside quotes, as [begin, end) spans.
std::vector<std::pair<size_t, size_t>> topWords(const std::string& head) {
  const std::vector<bool> quoted = eval::quotedSpanMask(head);
  std::vector<std::pair<size_t, size_t>> words;
  int depth = 0;
  size_t i = 0;
  while (i < head.size()) {
    while (i < head.size() && depth == 0 && std::isspace(static_cast<unsigned char>(head[i]))) ++i;
    if (i >= head.size()) break;
    const size_t b = i;
    while (i < head.size()) {
      const char c = head[i];
      const bool q = i < quoted.size() && quoted[i];
      if (!q && (c == '(' || c == '[')) ++depth;
      else if (!q && (c == ')' || c == ']') && depth > 0) --depth;
      else if (!q && depth == 0 && std::isspace(static_cast<unsigned char>(c))) break;
      ++i;
    }
    words.emplace_back(b, i);
  }
  return words;
}

// The pieces of `cmd [varlist] [if] [in] [weight] [, options]` this prefix
// rebuilds the replicate command from: the words before the qualifiers, the
// weight word (`[aw=w]`, as typed), the options (after the comma), and whether
// an if or in was given.
struct CmdParts {
  std::string body;
  std::string weight;
  std::string options;
  std::string ifExp;    // the if expression, as typed
  std::string inRange;  // the in range, as typed
  bool hadIfIn = false;
};

CmdParts splitCommand(const std::string& cmd) {
  CmdParts p;
  std::string head = cmd;
  const long long comma = eval::findUnquotedComma(cmd);
  if (comma >= 0) {
    head = cmd.substr(0, static_cast<size_t>(comma));
    p.options = strutil::trim(cmd.substr(static_cast<size_t>(comma) + 1));
  }
  const auto words = topWords(head);
  for (size_t w = 0; w < words.size(); ++w) {
    const std::string word = head.substr(words[w].first, words[w].second - words[w].first);
    if (w > 0 && word.size() >= 2 && word.front() == '[' && word.back() == ']') {
      p.weight = word;
      continue;
    }
    if (w > 0 && word == "if") {
      p.hadIfIn = true;
      size_t k = w + 1;
      while (k < words.size()) {
        const std::string nw = head.substr(words[k].first, words[k].second - words[k].first);
        if (nw == "in" || nw[0] == '[') break;
        ++k;
      }
      if (k > w + 1) p.ifExp = head.substr(words[w + 1].first, words[k - 1].second - words[w + 1].first);
      w = k - 1;
      continue;
    }
    if (w > 0 && word == "in" && w + 1 < words.size()) {
      p.hadIfIn = true;
      p.inRange = head.substr(words[w + 1].first, words[w + 1].second - words[w + 1].first);
      ++w;
      continue;
    }
    if (!p.body.empty()) p.body += ' ';
    p.body += word;
  }
  return p;
}

// The weight type of a `[type=exp]` word, spelled out (fweight aweight pweight
// iweight), or "" when there is none.
std::string weightTypeOf(const std::string& weightWord) {
  if (weightWord.size() < 3) return std::string();
  const std::string in = weightWord.substr(1, weightWord.size() - 2);
  const size_t eq = in.find('=');
  const std::string t = strutil::lower(strutil::trim(in.substr(0, eq)));
  if (t == "fw" || t == "fweight" || t == "frequency") return "fweight";
  if (t == "aw" || t == "aweight" || t == "cellsize") return "aweight";
  if (t == "pw" || t == "pweight") return "pweight";
  if (t == "iw" || t == "iweight") return "iweight";
  return t;
}

std::string weightExpOf(const std::string& weightWord) {
  const size_t eq = weightWord.find('=');
  if (eq == std::string::npos) return std::string();
  return "= " + strutil::trim(weightWord.substr(eq + 1, weightWord.size() - eq - 2));
}

bool writeValues(const std::string& path, const std::vector<char>& use) {
  std::ofstream f(cecon::to_native_path(path));
  if (!f) return false;
  for (char v : use) f << (v ? "1\n" : "0\n");
  return static_cast<bool>(f);
}

// Stata's exp_list elements, named and unnamed in any order: `name=exp` takes one
// token (or a parenthesized group) as its expression, and an unnamed `(exp)` or bare
// token is named _jk_# by its position in the list.
std::vector<ExpItem> parseJkExpList(const std::string& s, std::string* err) {
  std::vector<ExpItem> out;
  size_t i = 0;
  auto ws = [&](size_t k) { return k < s.size() && std::isspace(static_cast<unsigned char>(s[k])); };
  auto tokenEnd = [&](size_t k) {
    int depth = 0;
    while (k < s.size()) {
      const char c = s[k];
      if (c == '(' || c == '[') ++depth;
      else if (c == ')' || c == ']') --depth;
      else if (depth <= 0 && std::isspace(static_cast<unsigned char>(c))) break;
      ++k;
    }
    return k;
  };
  while (true) {
    while (ws(i)) ++i;
    if (i >= s.size()) break;
    size_t m = i;
    while (m < s.size() && cecon::ident::isIdentByte(s[m])) ++m;
    size_t n = m;
    while (ws(n)) ++n;
    if (m > i && n < s.size() && s[n] == '=' && (n + 1 >= s.size() || s[n + 1] != '=')) {
      size_t j = n + 1;
      while (ws(j)) ++j;
      const size_t e = tokenEnd(j);
      std::string expr = s.substr(j, e - j);
      if (expr.size() >= 2 && expr.front() == '(' && expr.back() == ')') expr = expr.substr(1, expr.size() - 2);
      if (expr.empty()) {
        *err = "empty expression for `" + s.substr(i, m - i) + "`";
        return {};
      }
      out.push_back(ExpItem{s.substr(i, m - i), expr});
      i = e;
      continue;
    }
    const size_t e = tokenEnd(i);
    std::string expr = s.substr(i, e - i);
    if (std::string("+-*/^&|!<>=,").find(expr[0]) != std::string::npos) {
      *err = "expressions must be bound in parentheses";
      return {};
    }
    if (expr.size() >= 2 && expr.front() == '(' && expr.back() == ')') expr = expr.substr(1, expr.size() - 2);
    if (expr.empty() || expr == "_b" || expr == "_se") {
      *err = "`" + s.substr(i, e - i) +
             "` mixed with other elements is not implemented in this version of PIET (the "
             "default _b alone is)";
      return {};
    }
    out.push_back(ExpItem{"_jk_" + std::to_string(out.size() + 1), expr});
    i = e;
  }
  if (out.empty()) *err = "expression list required";
  return out;
}

}  // namespace

ojson runJackknife(const std::string& expListRaw, const std::string& optsRaw,
                   const std::string& innerCmd, SessionState& session) {
  if (!session.currentHbin().has_value()) return eval::noDataLoaded();
  if (innerCmd.empty()) return rsError("jackknife: no command found after the colon");

  // -- the exp_list ----------------------------------------------------------
  const std::string expTrim = strutil::trim(expListRaw);
  const bool bMode = expTrim.empty() || expTrim == "_b" || expTrim == "(_b)";
  std::vector<ExpItem> expList;
  if (!bMode) {
    std::string perr;
    expList = parseJkExpList(expTrim, &perr);
    if (expList.empty()) {
      if (perr == "expressions must be bound in parentheses") return jkRc(perr, 198, "syntax_error");
      return rsError("jackknife: " + perr);
    }
  }

  // -- options ---------------------------------------------------------------
  std::string clusterVar;
  std::string nExp;  // n(exp)
  bool optEclass = false, optRclass = false, mse = false, keepDouble = false, force = false;
  double level = static_cast<double>(session.level);
  {
    size_t i = 0;
    while (i < optsRaw.size()) {
      while (i < optsRaw.size() &&
             (std::isspace(static_cast<unsigned char>(optsRaw[i])) || optsRaw[i] == ',')) ++i;
      if (i >= optsRaw.size()) break;
      const size_t ns = i;
      while (i < optsRaw.size() &&
             (std::isalnum(static_cast<unsigned char>(optsRaw[i])) || optsRaw[i] == '_')) ++i;
      const std::string key = strutil::lower(optsRaw.substr(ns, i - ns));
      std::string val;
      bool hasVal = false;
      if (i < optsRaw.size() && optsRaw[i] == '(') {
        hasVal = true;
        int depth = 1;
        ++i;
        const size_t vs = i;
        while (i < optsRaw.size() && depth > 0) {
          if (optsRaw[i] == '(') ++depth;
          else if (optsRaw[i] == ')') --depth;
          if (depth > 0) ++i;
        }
        val = strutil::trim(optsRaw.substr(vs, i - vs));
        if (i < optsRaw.size()) ++i;
      }
      if (key.empty()) break;
      auto abbrev = [&key](const char* full, size_t minLen) {
        const std::string f(full);
        return key.size() >= minLen && key.size() <= f.size() && f.compare(0, key.size(), key) == 0;
      };
      if (abbrev("cluster", 2) && hasVal) {
        std::istringstream is(val);
        std::vector<std::string> names;
        for (std::string w; is >> w;) names.push_back(w);
        if (names.size() != 1)
          return rsError("jackknife: cluster() with " + std::to_string(names.size()) +
                             " variables is not implemented in this version of PIET (one cluster "
                             "variable is).",
                         "unsupported_option");
        clusterVar = names[0];
      } else if (abbrev("level", 1) && hasVal) {
        try {
          level = std::stod(val);
        } catch (const std::exception&) {
          return jkRc("option level() incorrectly specified", 198, "syntax_error");
        }
        if (!(level >= 10.0 && level <= 99.99))
          return jkRc("level() must be between 10 and 99.99 inclusive", 198, "syntax_error");
      } else if (key == "n" && hasVal) {
        nExp = val;
      } else if (!hasVal && key == "eclass") {
        optEclass = true;
      } else if (!hasVal && key == "rclass") {
        optRclass = true;
      } else if (!hasVal && key == "mse") {
        mse = true;
      } else if (!hasVal && key == "double") {
        keepDouble = true;
      } else if (!hasVal && key == "force") {
        force = true;
      } else if (key == "dots" || (!hasVal && (key == "nodots" || abbrev("noisily", 3) ||
                                               abbrev("verbose", 1) || key == "trace" ||
                                               key == "nowarn" || key == "notable" ||
                                               key == "noheader" || key == "nolegend"))) {
        // Presentation only: nothing stored depends on these.
      } else {
        return rsError("jackknife: option `" + key +
                           "` is not implemented in this version of PIET. Implemented: cluster(), "
                           "mse, double, eclass, rclass, n(), force, level(), and the presentation "
                           "switches (nodots/notable/...).",
                       "unsupported_option");
      }
    }
  }
  if (static_cast<int>(optEclass) + static_cast<int>(optRclass) + static_cast<int>(!nExp.empty()) > 1) {
    std::string which;
    if (optEclass) which += "eclass ";
    if (optRclass) which += "rclass ";
    if (!nExp.empty()) which += "n() ";
    return jkRc("options " + strutil::trim(which) + " may not be combined", 198, "syntax_error");
  }

  const CmdParts parts = splitCommand(innerCmd);
  const std::string wtype = weightTypeOf(parts.weight);
  if (!wtype.empty() && wtype != "aweight")
    return rsError("jackknife: an inner command with " + wtype +
                       "s is not implemented in this version of PIET (Stata's weighted jackknife "
                       "loops).",
                   "unsupported_option");

  std::string cmdname;
  {
    std::istringstream w(innerCmd);
    w >> cmdname;
    const size_t cut = cmdname.find(',');
    if (cut != std::string::npos) cmdname = cmdname.substr(0, cut);
  }
  try {
    (void)session.datastore();
  } catch (const std::exception& e) {
    return rsError(std::string("jackknife: could not materialize the working dataset: ") + e.what());
  }
  const std::string startHbin = *session.currentHbin();

  // -- 1. the full-sample run ------------------------------------------------
  (void)dispatch("ereturn clear", session);
  eval::replaceRClass(session.eval);
  {
    const ojson obs = dispatch(innerCmd, session);
    if (const ojson* err = firstErr(obs)) {
      session.load(startHbin);
      return *err;
    }
  }
  std::vector<std::string> names, exprs;
  std::vector<double> observed;
  if (bMode) {
    int ebRc = 0;
    std::string ebWhy;
    const std::optional<eval::EvalMatrix> eb = session.eval.resolveEMatrix("b", &ebRc, &ebWhy);
    if (!eb.has_value() || eb->data.size() != 1 || eb->data[0].empty() ||
        eb->data[0].size() != eb->colnames.size()) {
      if (!eb.has_value() && ebRc == 198 && !ebWhy.empty())
        return jkRc("jackknife: the default exp_list is _b, and " + ebWhy, 198, "unsupported_option");
      return jkRc("expression list required", 100);
    }
    names = eb->colnames;
    observed = eb->data[0];
    for (const auto& n : names) {
      const size_t colon = n.find(':');
      exprs.push_back(colon == std::string::npos
                          ? "_b[" + n + "]"
                          : "[" + n.substr(0, colon) + "]_b[" + n.substr(colon + 1) + "]");
    }
  } else {
    for (const auto& e : expList) {
      const std::optional<double> v = evalStat(e.expr, session);
      if (!v.has_value())
        return rsError("jackknife: could not evaluate `" + e.expr + "` after running `" + innerCmd +
                       "` — it does not resolve to a number.");
      names.push_back(e.name);
      exprs.push_back(e.expr);
      observed.push_back(*v);
    }
  }
  for (size_t k = 0; k < observed.size(); ++k)
    if (std::isnan(observed[k]))
      return jkRc("statistic " + exprs[k] + " evaluated to missing in full sample", 322);
  const size_t K = names.size();

  // The sample-size function: n(exp), or e(N) / r(N) by the class of the command
  // (implied from which one the full-sample run left).
  std::string nfunc;
  if (!nExp.empty()) nfunc = nExp;
  else if (optEclass) nfunc = "e(N)";
  else if (optRclass) nfunc = "r(N)";
  else {
    const std::optional<double> eN = evalStat("e(N)", session);
    if (eN.has_value() && !std::isnan(*eN)) nfunc = "e(N)";
    else {
      const std::optional<double> rN = evalStat("r(N)", session);
      if (rN.has_value() && !std::isnan(*rN)) nfunc = "r(N)";
    }
  }
  double n0 = std::nan("");
  if (!nfunc.empty()) {
    const std::optional<double> v = evalStat(nfunc, session);
    if (!v.has_value()) return jkRc("n(" + nfunc + ") invalid", 198);
    n0 = std::trunc(*v);
    if (std::isnan(n0) || n0 == 0)
      return jkRc("number of obs " + nfunc + " evaluated to " + (std::isnan(n0) ? "missing" : "zero") +
                      " in full sample",
                  322);
  }

  // What the copied e() carries (default _b only).
  std::optional<ojson> innerBlock;
  std::vector<std::pair<std::string, double>> innerScalars;
  std::vector<std::pair<std::string, std::string>> innerStrings;
  std::vector<std::pair<std::string, eval::EvalMatrix>> innerMatrices;
  std::optional<eval::EvalMatrix> obsV;
  const std::string innerECmd = session.eval.eStrings.get("cmd", std::string());
  const std::string innerDepvar = session.eval.eStrings.get("depvar", std::string());
  const std::string innerTitle = session.eval.eStrings.get("title", std::string());
  if (bMode) {
    if (session.lastEstBlock.has_value()) innerBlock = *session.lastEstBlock;
    for (const auto& [k, v] : session.eval.eScalars.items()) innerScalars.emplace_back(k, v);
    for (const auto& [k, v] : session.eval.eStrings.items()) innerStrings.emplace_back(k, v);
    for (const auto& [k, m] : session.eval.eMatrices)
      if (k != "b" && k != "V") innerMatrices.emplace_back(k, m);
    obsV = session.eval.resolveEMatrix("V");
  }
  // The inner fit's header numbers (ivregress's header under jackknife), read as
  // `e(name)` reads them: posted, or carried by the fit's reply.
  std::vector<std::pair<std::string, double>> innerHeadScalars;
  if (bMode && innerECmd == "ivregress")
    for (const char* key : {"r2", "r2_a", "rmse"}) {
      const std::optional<double> v = evalStat(std::string("e(") + key + ")", session);
      innerHeadScalars.emplace_back(key, v.has_value() ? *v : std::nan(""));
    }

  if (wtype == "aweight" && !force) return jkRc("aweights not allowed with jackknife estimation", 101);

  // -- 2. the observations to delete from -------------------------------------
  try {
    (void)session.datastore();
  } catch (const std::exception& e) {
    return rsError(std::string("jackknife: could not materialize the working dataset: ") + e.what());
  }
  const std::string obsHbin = *session.currentHbin();
  int64_t nHead = 0;
  std::vector<char> touse;
  bool haveEsample = false;
  {
    Datastore d(obsHbin);
    nHead = d.nRows();
    touse.assign(static_cast<size_t>(nHead), 1);
    const SessionState::EsampleReading er = session.esampleReading();
    if (er.kind == SessionState::EsampleReading::Kind::kRefused)
      return rsError("jackknife: the estimation sample of `" + innerCmd +
                         "` cannot be determined in this version of PIET, so the observations to "
                         "delete are unknown: " + er.refusal,
                     "unsupported_option");
    if (er.kind == SessionState::EsampleReading::Kind::kColumn && d.has(kEsampleColumn)) {
      const double* m = d.col(kEsampleColumn).f64();
      int64_t ones = 0;
      for (int64_t i = 0; i < nHead; ++i) {
        const bool in = m != nullptr && m[i] == static_cast<double>(er.serial);
        touse[static_cast<size_t>(i)] = in ? 1 : 0;
        ones += in ? 1 : 0;
      }
      if (ones == 0) std::fill(touse.begin(), touse.end(), 1);
      else haveEsample = true;
    }
  }
  // A command that leaves no e(sample) (an r-class one) deletes from the rows its own
  // if/in selects (Stata marks the sample from the command's if/in before the first
  // run); a row where the if expression is missing counts as selected, as `if` reads it.
  if (!haveEsample && parts.hadIfIn) {
    SessionState::ScratchPin markPin(session, {startHbin, obsHbin});  // reloaded below
    // a name no variable of the data holds (a user's own __piet_jk_touse stays theirs)
    std::string touseVar = kJkTouse;
    if (Datastore* cur = session.datastore())
      for (int k = 1; cur->has(touseVar); ++k) touseVar = std::string(kJkTouse) + std::to_string(k);
    std::string mark = "generate byte " + touseVar + " = 1";
    if (!parts.ifExp.empty()) mark += " if (" + parts.ifExp + ")";
    if (!parts.inRange.empty()) mark += " in " + parts.inRange;
    const ojson mr = dispatch(mark, session);
    if (const ojson* err = firstErr(mr)) {
      const ojson e = *err;
      session.load(obsHbin);
      return e;
    }
    std::vector<char> sel(static_cast<size_t>(nHead), 0);
    bool read = false;
    try {
      (void)session.datastore();
      Datastore d(*session.currentHbin());
      if (d.has(touseVar) && d.nRows() == nHead) {
        const double* m = d.col(touseVar).f64();
        if (m != nullptr) {
          for (int64_t i = 0; i < nHead; ++i) sel[static_cast<size_t>(i)] = m[i] == 1.0 ? 1 : 0;
          read = true;
        }
      }
    } catch (const std::exception&) {
      read = false;
    }
    session.load(obsHbin);
    if (!read) return rsError("jackknife: could not mark the rows of `" + innerCmd + "`'s if/in qualifier");
    touse = std::move(sel);
  }
  const int64_t nobs = static_cast<int64_t>(std::count(touse.begin(), touse.end(), char{1}));

  // Replicate groups: each observation, or each cluster of the sample.
  std::vector<int64_t> group(static_cast<size_t>(nHead), -1);  // 0-based group of a sample row
  int64_t nGroups = 0;
  if (!clusterVar.empty()) {
    Datastore d(obsHbin);
    if (!d.has(clusterVar) || isHiddenColumn(clusterVar)) return jkRc("variable " + clusterVar + " not found", 111);
    const cecon::Column& c = d.col(clusterVar);
    const bool isStr = c.dtype == cecon::DType::Factor;
    std::vector<std::pair<std::string, double>> key(static_cast<size_t>(nHead));
    std::vector<int64_t> rows;
    for (int64_t i = 0; i < nHead; ++i) {
      if (!touse[static_cast<size_t>(i)]) continue;
      bool missing = false;
      if (isStr) {
        const int32_t code = c.codes()[i];
        missing = code < 0 || static_cast<size_t>(code) >= c.levels.size() ||
                  c.levels[static_cast<size_t>(code)].empty();
        if (!missing) key[static_cast<size_t>(i)].first = c.levels[static_cast<size_t>(code)];
      } else {
        const double v = c.f64()[i];
        missing = std::isnan(v);
        key[static_cast<size_t>(i)].second = v;
      }
      if (missing) return jkRc("missing values not allowed in cluster variable " + clusterVar, 459);
      rows.push_back(i);
    }
    std::stable_sort(rows.begin(), rows.end(), [&](int64_t a, int64_t b) {
      return key[static_cast<size_t>(a)] < key[static_cast<size_t>(b)];
    });
    for (size_t q = 0; q < rows.size(); ++q) {
      if (q == 0 || key[static_cast<size_t>(rows[q])] != key[static_cast<size_t>(rows[q - 1])]) ++nGroups;
      group[static_cast<size_t>(rows[q])] = nGroups - 1;
    }
    if (nGroups <= 2) return jkRc("jackknife requires more than 2 clusters", 459);
  } else {
    for (int64_t i = 0; i < nHead; ++i)
      if (touse[static_cast<size_t>(i)]) group[static_cast<size_t>(i)] = nGroups++;
  }
  if (std::min<int64_t>(nGroups, nHead) <= 1) return jkRc("insufficient observations to perform jackknife", 459);
  std::vector<int64_t> groupSize(static_cast<size_t>(nGroups), 0);
  for (int64_t g : group)
    if (g >= 0) ++groupSize[static_cast<size_t>(g)];

  // The replicate command: the command less its if/in, run `if` the row marker
  // (Stata's `cmd if clid != j & touse == 1`), its weight and options kept.
  std::string repCmd = parts.body + " if " + kRowIdx + "==1";
  if (!parts.weight.empty()) repCmd += " " + parts.weight;
  if (!parts.options.empty()) repCmd += ", " + parts.options;
  // e(command): the command rebuilt as `cmd args [weight] if exp in range, options`
  // (_prefix_command's s(command)).
  std::string command = parts.body;
  if (!parts.weight.empty()) command += " " + parts.weight;
  if (!parts.ifExp.empty()) command += " if " + parts.ifExp;
  if (!parts.inRange.empty()) command += " in " + parts.inRange;
  if (!parts.options.empty()) command += ", " + parts.options;

  // -- 3. the replicates -------------------------------------------------------
  SessionState::ScratchPin pin(session, {startHbin, obsHbin});
  std::vector<std::vector<double>> repVals;
  repVals.reserve(static_cast<size_t>(nGroups));
  std::string failure;
  std::vector<char> use(static_cast<size_t>(nHead), 0);
  for (int64_t j = 0; j < nGroups && failure.empty(); ++j) {
    for (int64_t i = 0; i < nHead; ++i) {
      const int64_t g = group[static_cast<size_t>(i)];
      use[static_cast<size_t>(i)] = g >= 0 && g != j ? 1 : 0;
    }
    const std::string csv = session.workdir() + "/jk_use.csv";
    registerScratchMint(csv);  // BUG-389
    if (!writeValues(csv, use)) {
      failure = "could not write the replicate's row marker";
      break;
    }
    const std::string repPath = nextPath(session.workdir(), "jk_rep");
    const CobraRunResult cr = runCobra({"setcol", "--data", obsHbin, "--var", kRowIdx, "--values", csv,
                                        "--dtype", "f64", "--new", "--out", repPath});
    if (!cr.ok) {
      failure = cobraErrorStr(errorFromRaw(cr));
      break;
    }
    session.load(repPath);
    const ojson inner = dispatch(repCmd, session);
    std::vector<double> vals(K, std::nan(""));
    if (firstErr(inner) == nullptr) {
      bool ok = true;
      if (bMode) {
        const std::optional<eval::EvalMatrix> rb = session.eval.resolveEMatrix("b");
        if (rb.has_value() && rb->data.size() == 1 && rb->colnames == names && rb->data[0].size() == K)
          vals = rb->data[0];
        else ok = false;  // collinearity not the full sample's: missing
      } else {
        for (size_t k = 0; k < K; ++k) {
          const std::optional<double> v = evalStat(expList[k].expr, session);
          if (v.has_value()) vals[k] = *v;
        }
      }
      if (ok && !nfunc.empty()) {
        const std::optional<double> nn = evalStat(nfunc, session);
        const double want = n0 - static_cast<double>(groupSize[static_cast<size_t>(j)]);
        if (!nn.has_value() || std::isnan(*nn) || std::trunc(*nn) != want) ok = false;
      }
      if (!ok) std::fill(vals.begin(), vals.end(), std::nan(""));
    }
    if (!keepDouble)
      for (double& v : vals) v = e3::toFloat(v);
    repVals.push_back(std::move(vals));
  }
  session.load(obsHbin);
  auto failNoE = [&](const ojson& err) {
    (void)dispatch("ereturn clear", session);
    eval::replaceRClass(session.eval);
    return err;
  };
  if (!failure.empty()) return failNoE(rsError("jackknife: " + failure));

  // -- 4. _jk_sum ------------------------------------------------------------
  std::vector<const std::vector<double>*> good;
  for (const auto& rv : repVals) {
    bool ok = true;
    for (double v : rv) ok = ok && !std::isnan(v);
    if (ok) good.push_back(&rv);
  }
  const int64_t nReps = static_cast<int64_t>(good.size());
  const int64_t nMis = static_cast<int64_t>(repVals.size()) - nReps;
  if (nReps == 0)
    return failNoE(jkRc("insufficient observations to compute jackknife standard errors; no results "
                        "will be saved",
                        2000));
  const double n = static_cast<double>(nReps);
  std::vector<double> mean(K, 0.0);
  for (size_t k = 0; k < K; ++k) {
    long double s = 0;
    for (const auto* rv : good) s += (*rv)[k];
    mean[k] = static_cast<double>(s / static_cast<long double>(nReps));
  }
  const std::vector<double>& centre = mse ? observed : mean;
  std::vector<std::vector<double>> V(K, std::vector<double>(K, 0.0));
  for (size_t a = 0; a < K; ++a)
    for (size_t c = 0; c <= a; ++c) {
      long double s = 0;
      for (const auto* rv : good)
        s += (static_cast<long double>((*rv)[a]) - centre[a]) * (static_cast<long double>((*rv)[c]) - centre[c]);
      V[a][c] = V[c][a] = static_cast<double>(s * static_cast<long double>(n - 1.0) / static_cast<long double>(n));
    }
  std::vector<double> bjk(K);
  for (size_t k = 0; k < K; ++k) bjk[k] = mse ? mean[k] : n * observed[k] - (n - 1.0) * mean[k];
  const double dfR = n - 1.0;

  const std::vector<std::vector<double>> Vinv = e3::invsym(V);
  int rank = 0;
  for (size_t k = 0; k < K; ++k) rank += Vinv[k][k] != 0.0 ? 1 : 0;

  // The model test (default _b): the first equation's coefficients but _cons,
  // F with (df_m, df_r); a column the test drops that is not an omitted one
  // leaves F and p missing (_prefix_model_test).
  std::set<std::string> eqs;
  for (const auto& nm : names) {
    const size_t colon = nm.find(':');
    eqs.insert(colon == std::string::npos ? std::string() : nm.substr(0, colon));
  }
  double Fstat = std::nan(""), Fp = std::nan(""), dfM = std::nan("");
  if (bMode) {
    const std::string eq1 = names[0].find(':') == std::string::npos ? std::string()
                                                                    : names[0].substr(0, names[0].find(':'));
    std::vector<size_t> sel;
    for (size_t k = 0; k < K; ++k) {
      const size_t colon = names[k].find(':');
      const std::string eq = colon == std::string::npos ? std::string() : names[k].substr(0, colon);
      const std::string nm = colon == std::string::npos ? names[k] : names[k].substr(colon + 1);
      if (eq != eq1 || nm == "_cons") continue;
      if (V[k][k] == 0.0 && observed[k] == 0.0) continue;  // a base / omitted column
      sel.push_back(k);
    }
    std::vector<std::vector<double>> Vs(sel.size(), std::vector<double>(sel.size()));
    for (size_t a = 0; a < sel.size(); ++a)
      for (size_t c = 0; c < sel.size(); ++c) Vs[a][c] = V[sel[a]][sel[c]];
    const std::vector<std::vector<double>> Vsi = e3::invsym(Vs);
    int df = 0;
    long double q = 0;
    for (size_t a = 0; a < sel.size(); ++a) {
      if (Vsi[a][a] != 0.0) ++df;
      for (size_t c = 0; c < sel.size(); ++c)
        q += static_cast<long double>(observed[sel[a]]) * Vsi[a][c] * observed[sel[c]];
    }
    dfM = df;
    if (df > 0 && static_cast<size_t>(df) == sel.size()) {
      Fstat = static_cast<double>(q) / df;
      char expr[160];
      std::snprintf(expr, sizeof expr, "Ftail(%.17g,%.17g,%.17g)", static_cast<double>(df), dfR, Fstat);
      if (const std::optional<double> p = evalStat(expr, session)) Fp = *p;
    }
  }

  // -- 5. post e() -------------------------------------------------------------
  const double tcrit = cecon::t_critical(1.0 - level / 100.0, dfR);
  ojson rows = ojson::array();
  for (size_t k = 0; k < K; ++k) {
    ojson r;
    r["name"] = names[k];
    r["b"] = observed[k];
    const double se = V[k][k] >= 0 ? std::sqrt(V[k][k]) : std::nan("");
    if (std::isfinite(se) && se > 0) {
      const double t = observed[k] / se;
      r["se"] = se;
      r["t"] = t;
      r["p"] = cecon::t_twosided_pvalue(t, dfR);
      r["ci_lo"] = observed[k] - tcrit * se;
      r["ci_hi"] = observed[k] + tcrit * se;
    } else {
      r["se"] = std::isfinite(se) ? ojson(se) : ojson(nullptr);
      r["t"] = nullptr;
      r["p"] = nullptr;
      r["ci_lo"] = nullptr;
      r["ci_hi"] = nullptr;
    }
    r["df"] = dfR;
    rows.push_back(r);
  }
  ojson block = innerBlock.has_value() && innerBlock->is_object() ? *innerBlock : ojson::object();
  for (const char* key : {"df_m", "F", "p_F", "chi2", "p", "e_V", "eb_stripe", "k_vars", "n_clusters",
                          "vce", "vcetype", "cluster", "clustvar", "coef_metric"})
    block.erase(key);
  block["type"] = "estimation";
  block["estimator"] = "jackknife";
  block["n_obs"] = static_cast<long long>(nobs);
  block["df_r"] = dfR;
  block["coeftable"] = rows;
  if (bMode && !innerDepvar.empty()) block["depvar"] = innerDepvar;
  else block.erase("depvar");

  LastModel lm;
  lm.cobraCmd = "jackknife";
  lm.stataCmd = bMode && !innerECmd.empty() ? innerECmd : "jackknife";
  lm.depvar = bMode ? innerDepvar : std::string();
  lm.vcov = "jackknife";
  lm.eVce = "jackknife";
  lm.result = block;
  if (!e3::installEsampleMask(session, lm, touse))
    return rsError("jackknife: the results were computed, but e(sample) could not be installed");
  session.setLastModel(lm);
  session.lastEstBlock = block;
  e3::postBV(session, names, observed, V);
  if (bMode) {
    static const std::set<std::string> kXScalars = {"F", "chi2", "df_r", "df_m"};
    static const std::set<std::string> kXStrings = {"cmd", "_estimates_name", "chi2type", "novariance",
                                                    "clustvar", "_r_z__CL", "_r_z_abs__CL"};
    for (const auto& [k, v] : innerScalars)
      if (!kXScalars.count(k)) e3::setEScalarOnFit(session, k, v);
    for (const auto& [k, v] : innerStrings)
      if (!kXStrings.count(k)) e3::setEStringOnFit(session, k, v);
    for (auto& [k, m] : innerMatrices) setEMatrix(session, k, m);
    if (obsV.has_value() && obsV->data.size() == K) setEMatrix(session, "V_modelbased", *obsV);
  }
  {
    eval::EvalMatrix m;
    m.data.push_back(bjk);
    m.rownames = {"y1"};
    m.colnames = names;
    setEMatrix(session, "b_jk", std::move(m));
  }
  if (!wtype.empty()) {
    e3::setEStringOnFit(session, "wtype", wtype);
    e3::setEStringOnFit(session, "wexp", weightExpOf(parts.weight));
  }
  e3::setEScalarOnFit(session, "N_reps", n);
  e3::setEScalarOnFit(session, "N_misreps", static_cast<double>(nMis));
  e3::setEScalarOnFit(session, "df_r", dfR);
  e3::setEScalarOnFit(session, "rank", rank);
  e3::setEScalarOnFit(session, "k_eq", static_cast<double>(eqs.size()));
  e3::setEScalarOnFit(session, "k_exp", bMode ? 0.0 : static_cast<double>(K));
  e3::setEScalarOnFit(session, "k_eexp", bMode ? static_cast<double>(K) : 0.0);
  e3::setEScalarOnFit(session, "k_extra", 0);
  {
    const std::optional<double> s = evalStat("e(singleton)", session);
    if (!bMode || !s.has_value() || std::isnan(*s)) e3::setEScalarOnFit(session, "singleton", std::nan(""));
  }
  if (!clusterVar.empty()) {
    e3::setEScalarOnFit(session, "N_clust", static_cast<double>(nGroups));
    e3::setEStringOnFit(session, "cluster", clusterVar);
    e3::setEStringOnFit(session, "clustvar", clusterVar);
  }
  e3::setEScalarOnFit(session, "N", static_cast<double>(nobs));
  if (nMis > 0) e3::setEStringOnFit(session, "missing", "missing");
  if (mse) e3::setEStringOnFit(session, "mse", "mse");
  const std::string title = bootstrapTitle(bMode ? innerTitle : std::string(), cmdname) == "Bootstrap results"
                                ? "Jackknife results"
                                : bootstrapTitle(bMode ? innerTitle : std::string(), cmdname);
  e3::setEStringOnFit(session, "title", title);
  for (size_t k = 0; k < K; ++k) e3::setEStringOnFit(session, "exp" + std::to_string(k + 1), exprs[k]);
  e3::setEStringOnFit(session, "command", command);
  if (!nfunc.empty()) e3::setEStringOnFit(session, "nfunction", nfunc);
  e3::setEStringOnFit(session, "cmdname", cmdname);
  e3::setEStringOnFit(session, "prefix", "jackknife");
  e3::setEStringOnFit(session, "vcetype", mse ? "Jknife *" : "Jackknife");
  e3::setEStringOnFit(session, "vce", "jackknife");
  e3::setEStringOnFit(session, "properties", "b V");
  if (bMode) {
    e3::setEScalarOnFit(session, "df_m", dfM);
    e3::setEScalarOnFit(session, "F", Fstat);
    e3::setEScalarOnFit(session, "p", Fp);
    e3::setEStringOnFit(session, "cmd", innerECmd.empty() ? std::string("jackknife") : innerECmd);
  } else {
    e3::setEStringOnFit(session, "cmd", "jackknife");
  }
  e3::setEStringOnFit(session, "cmdline", "jackknife " + expTrim + (optsRaw.empty() ? "" : ", " + optsRaw) +
                                              ": " + innerCmd);

  // r(table): jackknife prints the posted e(b)/e(V) with _coef_table on t(e(df_r)),
  // the table `ereturn display` builds.
  eval::replaceRClass(session.eval);
  {
    ojson shown = ojson::object();
    shown["type"] = "estimation";
    shown["estimator"] = "ereturn_display";
    shown["var_small_df_r"] = dfR;
    (void)postRTableFromBlock(session, shown, level);
  }

  // -- 6. render -------------------------------------------------------------
  ojson lines = ojson::array();
  auto say = [&lines](const std::string& t) { lines.push_back(ojson{{"type", "display"}, {"text", t}}); };
  if (haveEsample) say("(running " + cmdname + " on estimation sample)");
  say("");
  say(padRight(title, 50) + "Number of obs   = " + padLeft(commaGroup(nobs), 10));
  say(padRight("", 50) + "Replications    = " + padLeft(commaGroup(nReps), 10));
  // ivregress draws its own header under jackknife (ivregress_display): F(%3.0f,%6.0f)
  // and its p-value, R-squared when the fit's is not missing (Adj R-squared under
  // small), and Root MSE as %7.0g (bank eff1ffafa3e22222 lines 54-58).
  const bool ivHeader = bMode && innerECmd == "ivregress";
  auto innerScalar = [&](const char* key) {
    for (const auto& [k, v] : innerHeadScalars)
      if (k == key) return v;
    return std::nan("");
  };
  auto innerString = [&](const char* key) {
    for (const auto& [k, v] : innerStrings)
      if (k == key) return v;
    return std::string();
  };
  if (bMode && std::isfinite(Fstat)) {
    char head[64];
    if (ivHeader) std::snprintf(head, sizeof head, "F(%3.0f,%6.0f)", dfM, dfR);
    else std::snprintf(head, sizeof head, "F(%3d,%8.0f)", static_cast<int>(dfM), dfR);
    say(padRight("", 50) + padRight(head, 16) + "= " + padLeft(fixed2(Fstat), 10));
    say(padRight("", 50) + "Prob > F        = " + padLeft(fixed4(Fp), 10));
  }
  if (ivHeader) {
    const double r2 = innerScalar("r2");
    if (std::isfinite(r2)) {
      say(padRight("", 50) + "R-squared       = " + padLeft(fixed4(r2), 10));
      if (innerString("small") == "small")
        say(padRight("", 50) + "Adj R-squared   = " + padLeft(fixed4(innerScalar("r2_a")), 10));
    }
    const double rmse = innerScalar("rmse");
    if (std::isfinite(rmse))
      say(padRight("", 50) + "Root MSE        =    " + padLeft(strutil::trim(eval::applyStataFmt(rmse, "%7.0g")), 7));
  }
  if (!bMode) {
    say("");
    say("      Command: " + command);
    for (size_t k = 0; k < K; ++k) say(padLeft(names[k], 13) + ": " + exprs[k]);
    if (!nfunc.empty()) say(padLeft("n()", 13) + ": " + nfunc);
  }
  say("");
  if (!clusterVar.empty())
    say(padLeft("(Replications based on " + std::to_string(nGroups) + " clusters in " + clusterVar + ")", 78));
  const std::string rule(78, '-');
  say(rule);
  say(std::string("             |              ") + (mse ? "Jknife *" : "Jackknife"));
  {
    // One equation: its name (or, unnamed, the depvar under _b) sits in the table's
    // corner and no equation row is drawn (bank a6964821 line 67, `foreign`).
    const std::string corner = eqs.size() != 1               ? std::string()
                               : !eqs.begin()->empty()        ? *eqs.begin()
                               : bMode                        ? innerDepvar
                                                              : std::string();
    char lev[32];
    std::snprintf(lev, sizeof lev, "%g", level);
    say(padLeft(corner, 12) + " | Coefficient  std. err.      t    P>|t|     [" + lev + "% conf. interval]");
  }
  say("-------------+" + std::string(64, '-'));
  std::string lastEq = "\x01";
  for (size_t k = 0; k < K; ++k) {
    const size_t colon = names[k].find(':');
    const std::string eq = colon == std::string::npos ? std::string() : names[k].substr(0, colon);
    const std::string nm = colon == std::string::npos ? names[k] : names[k].substr(colon + 1);
    if (!eq.empty() && eq != lastEq && eqs.size() > 1) {
      if (lastEq != "\x01") say("-------------+" + std::string(64, '-'));
      say(padRight(eq, 12) + " |");
    }
    lastEq = eq;
    const ojson& r = rows[k];
    std::string line = padLeft(nm, 12) + " |" + padLeft(g9cell(observed[k]), 11);
    if (r["t"].is_number()) {
      line += padLeft(g9cell(r["se"].get<double>()), 11) + padLeft(fixed2(r["t"].get<double>()), 9) +
              padLeft(fixed3(r["p"].get<double>()), 8) + padLeft(g9cell(r["ci_lo"].get<double>()), 13) +
              padLeft(g9cell(r["ci_hi"].get<double>()), 12);
    } else {
      line += padLeft("(omitted)", 13);
    }
    say(line);
  }
  say(rule);
  // ivregress's footnote (ivreg_footnote): the instrumented and the instrument lists
  // less omitted terms, each a paragraph with a 12-column hanging indent in 76
  // columns, and the absorbed variables (bank eff1ffafa3e22222 lines 68-69).
  if (ivHeader) {
    auto para = [&](const std::string& lead, const std::string& list) {
      std::istringstream ws(list);
      std::string line = lead, w;
      bool any = false;
      while (ws >> w) {
        const size_t dot = w.find('.');
        if (dot != std::string::npos && dot > 0 && w[dot - 1] == 'o') continue;  // o.x, 1o.x
        if (any && line.size() + 1 + w.size() > 76) {
          say(line);
          line = std::string(12, ' ') + w;
        } else {
          line += (any ? " " : "") + w;
        }
        any = true;
      }
      say(line);
    };
    para("Endogenous: ", innerString("instd"));
    para("Exogenous:  ", innerString("insts"));
    const std::string absvar = innerString("absvar");
    if (!absvar.empty()) para("Absorbed:   ", absvar);
  }
  if (nMis > 0)
    say("Note: One or more statistics could not be computed in " + std::to_string(nMis) +
        " jackknife replicate" + (nMis == 1 ? "" : "s") + ";\n      standard-error estimates "
        "include only complete replications.");

  ojson out;
  out["type"] = "resample";
  out["method"] = "jackknife";
  out["command"] = command;
  out["n_obs"] = nobs;
  out["n_reps"] = nReps;
  out["n_reps_requested"] = nGroups;
  out["level"] = level;
  out["rows"] = rows;
  out["est_sample"] = haveEsample;
  if (!clusterVar.empty()) {
    out["cluster"] = clusterVar;
    out["n_clust"] = nGroups;
  }
  lines.push_back(out);
  return lines;
}

}  // namespace handlers
}  // namespace piet
