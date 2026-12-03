// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Multiple imputation: the `mi` command -- the subcommand router and
// `mi impute`. The data model and the data-management subcommands live in
// mi_styles.cpp, `mi estimate` / `mi test` in mi_estimate.cpp.
#include "piet/handlers/estimation.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include "piet/cobra_runner.h"
#include "piet/cobra_session.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/strutil.h"
#include "piet/scratch_seq.h"
#include "piet/serset.h"
#include "estimation_internal.h"
#include "estimator_command_support.h"
#include "mi_internal.h"

namespace piet::handlers {
using ojson = nlohmann::ordered_json;
using namespace est_detail;

namespace {

using mi::Decl;
using mi::rcError;

ojson notImplemented(const std::string& what) {
  return ojson(eval::engineError(what + " is a valid Stata subcommand that this version of PIET does not "
                                        "implement.",
                                 "unsupported_command"));
}

// ---------------------------------------------------------------------------
// mi impute
// ---------------------------------------------------------------------------

struct ImputeSpec {
  std::string method;  // regress
  std::string title2;
  std::string ivar;
  std::vector<std::string> xvars;
  std::string ifExpr;
  int add = 0;
  bool replace = false;
  bool force = false;
  bool noisily = false;
  bool dbl = false;
  std::string rseed;
};

// One imputation's values for the m=0 rows (0-based, m=0 order); NaN = keep.
struct Draws {
  std::vector<long long> rows;
  std::vector<std::vector<double>> values;  // per imputation, aligned with rows
  long long nTotal = 0, nComplete = 0, nIncomplete = 0, nImputed = 0, nFit = 0;
  std::vector<ojson> shown;  // `noisily`: the model fit's output
};

// The imputation sample's counts and the draws for `count` imputations, by
// linear regression on the m=0 data (the engine's proper Bayesian draws:
// sigma*^2 = RSS / chi2(n-k), beta* ~ N(b, sigma*^2 (X'X)^-1), y* = x beta* + sigma* e).
bool drawRegress(SessionState& s, const Decl& d, const ImputeSpec& sp, int count, uint64_t seed, Draws* out,
                 ojson* err) {
  // The m=0 data alone, in _mi_id order, with rows outside `if` taken out of
  // both the fit and the imputation (a predictor set missing there).
  ++s.progCallDepth;
  struct Depth {
    SessionState& s;
    ~Depth() { --s.progCallDepth; }
  } depth{s};
  if (!mi::run(s, "preserve", err)) return false;
  struct Restore {
    SessionState& s;
    ~Restore() {
      ojson e;
      (void)mi::run(s, "restore", &e);
    }
  } restore{s};
  if (d.style != "wide") {
    if (!mi::run(s, "keep if _mi_m == 0", err) || !mi::run(s, "sort _mi_id", err)) return false;
  }
  if (!sp.ifExpr.empty() &&
      !mi::run(s, "replace " + sp.xvars[0] + " = . if !(" + sp.ifExpr + ")", err))
    return false;
  if (!s.currentHbin()) {
    *err = rcError("no data in memory", 2000);
    return false;
  }
  if (sp.noisily) {
    // the imputation model's fit on the observed data, as `noisily` shows it
    std::string xs;
    for (const auto& x : sp.xvars) xs += " " + x;
    const ojson fit = piet::dispatch("regress " + sp.ivar + xs, s);
    if (auto fe = e3::firstError(fit)) {
      *err = *fe;
      return false;
    }
    if (fit.is_array())
      for (const auto& b : fit)
        if (b.value("type", std::string()) != "echo") out->shown.push_back(b);
  }
  std::vector<std::string> argv = {"mi-impute-regress", "--data", *s.currentHbin(), "--y", sp.ivar,
                                   "--x", joinCommaM4(sp.xvars), "--add", std::to_string(count),
                                   "--seed", std::to_string(seed)};
  ojson raw;
  try {
    raw = runCobraJsonM4(argv);
  } catch (const CobraError& ce) {
    *err = engineErrorBlockM4("mi impute regress: " + cobraErrorStrM4(ce), ce.code);
    return false;
  }
  out->nTotal = raw.value("n_total", 0LL);
  out->nComplete = raw.value("n_complete", 0LL);
  out->nIncomplete = raw.value("n_incomplete", 0LL);
  out->nImputed = raw.value("n_imputed", 0LL);
  out->nFit = raw.value("n_obs", 0LL);
  for (const auto& r : raw["imputed_rows"]) out->rows.push_back(r.get<long long>());
  for (const auto& imp : raw["imputations_detail"]) {
    std::vector<double> v;
    for (const auto& x : imp["values"]) v.push_back(x.is_number() ? x.get<double>() : std::nan(""));
    out->values.push_back(std::move(v));
  }
  return true;
}

// Restrict the sample counts to `if` the way the imputation sample is defined:
// the observations satisfying `if` (all of them when there is none).
bool sampleCounts(SessionState& s, const Decl& d, const ImputeSpec& sp, Draws* dr, ojson* err) {
  std::string base = d.style == "wide" ? "" : "_mi_m == 0";
  auto join = [](const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return a + " & (" + b + ")";
  };
  const std::string inSample = join(base, sp.ifExpr);
  dr->nTotal = mi::countIf(s, inSample, err);
  dr->nIncomplete = mi::countIf(s, join(inSample, sp.ivar + " == ."), err);
  dr->nComplete = dr->nTotal - dr->nIncomplete;
  return dr->nTotal >= 0 && dr->nIncomplete >= 0;
}

void postMatrix(SessionState& s, const std::string& name, const std::string& col, double v) {
  eval::EvalMatrix m;
  m.data = {{v}};
  m.rownames = {"r1"};
  m.colnames = {col};
  s.eval.rMatrices.emplace_back(name, m);
}

ojson runImpute(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = mi::assertSet(s, &d)) return *e;
  const auto w = mi::words(raw);
  if (w.empty()) return rcError("imputation method must be specified", 198);
  const std::string method = mi::lower(w[0]);
  // the method names and their minimal abbreviations ([MI] mi impute)
  const size_t ml = method.size();
  auto isMethod = [&](const char* full, size_t minLen) {
    return method == std::string(full).substr(0, std::max(minLen, ml));
  };
  ImputeSpec sp;
  {
    const std::string after = raw.substr(raw.find(w[0]) + w[0].size());
    if (method == "pmm") return mi::runImputeUnivariate("pmm", after, s);
    if (isMethod("logit", 4)) return mi::runImputeUnivariate("logit", after, s);
    if (isMethod("ologit", 4)) return mi::runImputeUnivariate("ologit", after, s);
    if (isMethod("chained", 5)) return mi::runImputeChained(after, s);
    if (method == "mvn") return mi::runImputeMvn(after, s);
  }
  if (isMethod("regress", 3)) {
    sp.method = "regress";
    sp.title2 = "Linear regression";
  } else {
    if (isMethod("mlogit", 4) || isMethod("monotone", 3) || method == "poisson" || method == "nbreg" ||
        method == "intreg" || method == "truncreg")
      return ojson(eval::engineError("`mi impute " + method +
                                         "` is a valid Stata method that this version of PIET does not "
                                         "implement (regress, pmm, logit, ologit, chained and mvn are "
                                         "available).",
                                     "unsupported_command"));
    return rcError("mi impute: invalid method " + w[0], 198);
  }
  if (d.style == "flongsep")
    return ojson(eval::engineError("`mi impute` with flongsep data is not implemented in this version of PIET",
                                   "unsupported_command"));
  std::string rest = raw.substr(raw.find(w[0]) + w[0].size());
  const auto pc = mi::splitComma(rest);
  std::string body = mi::trim(pc.first);
  {
    const auto ifp = (" " + body).find(" if ");
    if (ifp != std::string::npos) {
      sp.ifExpr = mi::trim(body.substr(ifp + 3));
      body = mi::trim(body.substr(0, ifp));
    }
  }
  if (body.find('[') != std::string::npos)
    return ojson(eval::engineError("weights with `mi impute` are not implemented in this version of PIET",
                                   "unsupported_option"));
  if (body.find(" in ") != std::string::npos || body.rfind("in ", 0) == 0)
    return rcError("in not allowed", 101);
  const auto eq = body.find('=');
  const std::string lhs = mi::trim(eq == std::string::npos ? body : body.substr(0, eq));
  const std::string rhs = eq == std::string::npos ? std::string() : mi::trim(body.substr(eq + 1));
  ojson err;
  std::vector<std::string> lv, rv;
  if (lhs.empty()) return rcError("varlist required", 100);
  if (!e3::expandVars(lhs, s, &lv, &err)) return err;
  if (lv.size() != 1) return rcError("too many variables specified", 103);
  sp.ivar = lv[0];
  if (std::find(d.ivars.begin(), d.ivars.end(), sp.ivar) == d.ivars.end())
    return rcError(sp.ivar + ": must be registered as imputed;\nsee mi register", 198);
  if (!rhs.empty() && !e3::expandVars(rhs, s, &rv, &err)) return err;
  sp.xvars = rv;
  for (const auto& o : mi::words(pc.second)) (void)o;
  {
    // options
    std::string t = pc.second;
    size_t i = 0;
    while (i < t.size()) {
      while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i]))) ++i;
      if (i >= t.size()) break;
      size_t j = i;
      while (j < t.size() && !std::isspace(static_cast<unsigned char>(t[j])) && t[j] != '(') ++j;
      std::string name = mi::lower(t.substr(i, j - i)), arg;
      bool hasArg = false;
      if (j < t.size() && t[j] == '(') {
        const auto k = t.find(')', j);
        arg = t.substr(j + 1, k == std::string::npos ? std::string::npos : k - j - 1);
        hasArg = true;
        j = k == std::string::npos ? t.size() : k + 1;
      }
      i = j;
      if (name == "add" && hasArg) {
        char* endp = nullptr;
        const long v = std::strtol(mi::trim(arg).c_str(), &endp, 10);
        if (*endp != '\0' || v < 1) return rcError("add() must be a positive integer", 198);
        sp.add = static_cast<int>(v);
      } else if (mi::abbrev(name, "replace", 7)) {
        sp.replace = true;
      } else if (name == "rseed" && hasArg) {
        sp.rseed = mi::trim(arg);
      } else if (name == "force") {
        sp.force = true;
      } else if (mi::abbrev(name, "noisily", 3)) {
        sp.noisily = true;
      } else if (name == "noupdate") {
      } else if (name == "double") {
        sp.dbl = true;
      } else if (mi::abbrev(name, "nolegend", 5)) {
        // the only legends are the conditional() and by() ones, which are not built
      } else if (name == "dots" || name == "noconstant") {
        return ojson(eval::engineError("Option `" + name + "` of `mi impute regress` is not implemented in this "
                                       "version of PIET",
                                       "unsupported_option"));
      } else {
        return rcError("option " + name + " not allowed", 198);
      }
    }
  }
  if (sp.add == 0 && !sp.replace)
    return rcError("either add() or replace must be specified", 198);
  if (sp.replace && d.M == 0 && sp.add == 0) return rcError("no imputations to replace; M = 0", 198);
  if (sp.xvars.empty())
    return ojson(eval::engineError("`mi impute regress` without independent variables is not implemented in this "
                                   "version of PIET",
                                   "unsupported_command"));
  for (const auto& x : sp.xvars)
    if (x == sp.ivar) return rcError(sp.ivar + ": may not be used as an independent variable", 198);

  // r(rngstate): the generator state the draws start from (after rseed()).
  if (!sp.rseed.empty() && !mi::run(s, "set seed " + sp.rseed, &err)) return err;
  const std::string rngstate = s.seed.stream().state_string();

  if (!mi::certifyProper(s, d, &err)) return err;
  const int nUpdate = sp.replace ? d.M : 0;
  const int count = nUpdate + sp.add;
  Draws dr;
  // A variable without a soft missing value in the sample is not imputed:
  // the note, rc 0, no imputation added (mi_impute_commands.cpp imputeNothing).
  if (!sampleCounts(s, d, sp, &dr, &err)) return err;
  if (dr.nTotal > 0 && dr.nIncomplete == 0)
    return mi::imputeNothing(s, d, sp.method, {sp.ivar}, "", rngstate, sp.rseed, mi::nomissNote({sp.ivar}, false));
  const uint64_t seed = sp.rseed.empty() ? s.seed.stream().next() : std::stoull(sp.rseed);
  if (!drawRegress(s, d, sp, count, seed, &dr, &err)) return err;
  if (!sampleCounts(s, d, sp, &dr, &err)) return err;
  if (dr.nImputed < dr.nIncomplete && !sp.force)
    return rcError(sp.ivar + ": missing imputed values produced\n    This may occur when imputation variables "
                   "are used as independent variables or when independent variables contain missing values. "
                   "Specify option force if you wish to proceed anyway.",
                   498);

  // The m order the values go to: the replaced imputations 1..M, then the new ones.
  std::vector<int> targets;
  for (int m = 1; m <= nUpdate; ++m) targets.push_back(m);
  for (int k = 1; k <= sp.add; ++k) targets.push_back(d.M + k);
  {
    mi::ImputedVar iv;
    iv.name = sp.ivar;
    iv.rows = dr.rows;
    iv.values = dr.values;
    if (!mi::writeImputations(s, d, {iv}, targets, sp.add, sp.dbl, &err)) return err;
  }

  eval::replaceRClass(s.eval);
  s.eval.rClassCmd = "mi";
  s.eval.rValues.set("M", d.M);
  s.eval.rValues.set("M_add", sp.add);
  s.eval.rValues.set("M_update", nUpdate);
  s.eval.rValues.set("k_ivars", 1);
  s.eval.rValues.set("N_g", 1);
  s.eval.rValues.set("_fwnote", 0);
  s.eval.rStrings.set("method", sp.method);
  s.eval.rStrings.set("ivars", sp.ivar);
  s.eval.rStrings.set("rngstate", rngstate);
  if (!sp.rseed.empty()) s.eval.rStrings.set("rseed", sp.rseed);
  s.eval.rStrings.set("title", "Univariate imputation");
  s.eval.rStrings.set("title2", sp.title2);
  postMatrix(s, "N", sp.ivar, static_cast<double>(dr.nTotal));
  postMatrix(s, "N_complete", sp.ivar, static_cast<double>(dr.nComplete));
  postMatrix(s, "N_incomplete", sp.ivar, static_cast<double>(dr.nIncomplete));
  postMatrix(s, "N_imputed", sp.ivar, static_cast<double>(dr.nImputed));
  if (!sp.replace) postMatrix(s, "N_replaced", sp.ivar, 0.0);
  postMatrix(s, "_N_e", sp.ivar, static_cast<double>(dr.nFit));

  mi::ImputeTable t;
  t.title = "Univariate imputation";
  t.title2 = sp.title2;
  t.M = d.M;
  t.added = sp.add;
  t.updated = nUpdate;
  t.targets = targets;
  t.rows.push_back({sp.ivar, dr.nComplete, dr.nIncomplete, dr.nImputed, dr.nTotal});
  ojson b = mi::imputeTableBlock(t);
  if (dr.shown.empty()) return b;
  ojson all = ojson::array();
  for (auto& x : dr.shown) all.push_back(std::move(x));
  all.push_back(std::move(b));
  return all;
}

// The subcommand: the text after `mi` up to the first blank or one of
// :,=[]()+- (a leading one of those is a subcommand of its own, refused later).
std::pair<std::string, std::string> subcommandOf(const std::string& text) {
  const std::string t = mi::trim(text);
  size_t i = 0;
  const std::string delims = " :,=[]()+-";
  if (!t.empty() && delims.find(t[0]) != std::string::npos && t[0] != ' ') return {t.substr(0, 1), t.substr(1)};
  while (i < t.size() && delims.find(t[i]) == std::string::npos) ++i;
  return {t.substr(0, i), t.substr(i)};
}

}  // namespace

ojson runMi(const eval::ParsedCommand& parsed, SessionState& session) {
  // The text after the command word, as typed.
  std::string text = parsed.raw;
  {
    const std::string t = mi::trim(text);
    if (t.size() >= 2 && (t.compare(0, 2, "mi") == 0) &&
        (t.size() == 2 || std::string(" ,:").find(t[2]) != std::string::npos))
      text = t.substr(2);
    else
      text = t;
  }
  const auto [sub, rest] = subcommandOf(text);
  if (sub.empty())
    return rcError("syntax error\n    mi must be followed by a subcommand. You might type mi query, or mi set "
                   "wide, etc.",
                   198);
  const size_t l = sub.size();
  auto is = [&](const char* full, size_t minLen) { return mi::abbrev(sub, full, std::max(minLen, l)); };
  // Declaring and registering leave c(changed) as it was (StataBE 19.5: c(changed)
  // is 0 after `use` + `mi set wide|flong` + `mi register imputed`, bank fd713922,
  // 5cea0971, 963d36b9, and `mi convert` without clear then runs, 1c1aeaad).
  if (sub == "set" || is("register", 3) || is("unregister", 5) || is("query", 1) || is("describe", 1)) {
    const bool changed = session.datasetChanged;
    ojson r = sub == "set"              ? mi::miSet(rest, session)
              : is("query", 1)          ? mi::miQuery(rest, session)
              : is("describe", 1)       ? mi::miDescribe(rest, session)
              : is("register", 3)       ? mi::miRegister(rest, session)
                                        : mi::miUnregister(rest, session);
    session.datasetChanged = changed;
    return r;
  }
  if (sub == "unset") return mi::miUnset(rest, session);
  if (sub == "update") return mi::miUpdate(rest, session);
  if (sub == "reset") return mi::miReset(rest, session);
  if (sub == "convert") return mi::miConvert(rest, session);
  if (sub == "extract") return mi::miExtract(rest, session);
  if (is("misstable", 6)) return mi::miMisstable(rest, session);
  if (sub == "xeq") return mi::miXeq(rest, session);
  if (is("varying", 4)) return mi::miVarying(rest, session);
  if (is("passive", 3)) return mi::miPassive(rest, session);
  if (sub == "reshape") return mi::miReshape(rest, session);
  if (is("impute", 3)) return runImpute(rest, session);
  if (is("estimate", 3)) return mi::miEstimate(rest, session);
  if (sub == "test") return mi::miTest(rest, session);
  static const std::set<std::string> others = {
      "add",    "append", "copy",      "erase",   "expand",   "export", "fvset",  "import",
      "merge",  "post",   "predict",   "predictnl", "ptrace", "replace0", "select", "st",
      "stjoin", "streset", "stset",    "stsplit", "svyset",   "tset",   "tsset",  "xtset"};
  if (others.count(sub) || sub == "demote" || is("rename", 3) || is("testtransform", 6))
    return notImplemented("`mi " + sub + "`");
  return rcError("subcommand mi " + sub + " is unrecognized", 199);
}

// ===========================================================================
// P7 — dynamic panel: `xtabond depvar indepvars, lags(#) vce(robust)`
//
// Needs the xtset panel context, which the engine takes as `--xtset id,t` (the
// same channel xtreg uses). Only the one-step estimator exists; two-step and the
// conventional (non-robust) GMM VCE reject rather than quietly returning
// one-step numbers under another name.


}  // namespace piet::handlers
