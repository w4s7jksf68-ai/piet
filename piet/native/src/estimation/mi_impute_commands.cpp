// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Multiple imputation: `mi impute pmm`, `logit`, `ologit`, `chained` and `mvn`
// -- parsing, the imputation sample, writing the imputed values in every style,
// the r() results and the output blocks. The numbers come from
// mi_impute_methods.cpp (mi_impute_internal.h); `mi impute regress` is in
// multiple_imputation.cpp and shares the writer and the table block here.
//
// What Stata does, from [MI] mi impute and its method entries and the shipped
// u_mi_impute*.ado (read for the order of checks, the messages and the stored
// results; the code is our own):
//   * the imputation sample is the observations satisfying `if` whose
//     imputation variables are not hard missing (.a-.z); among them an
//     observation is incomplete when the variable is system missing; the
//     model is fitted to the complete ones (every predictor nonmissing), and an
//     incomplete one whose predictors are missing cannot be imputed (r(498)
//     "missing imputed values produced" unless `force`);
//   * imputed values are stored as float (double with `double`, or when the
//     variable is double or long);
//   * r(rngstate) is the generator state after rseed();
//   * pmm requires knn(#), a positive integer;
//   * chained imputes from the most to the least observed variable (orderasis:
//     as given); with a monotone pattern it notes so and imputes in one pass
//     (r(init) and r(pattern) "monotone", r(burnin) 0); otherwise burnin(10)
//     cycles after a monotone initialization; a logit or ologit variable enters
//     the other equations as indicators of its categories (i.var) unless
//     ascontinuous;
//   * mvn: EM (iterate(100), tolerance(1e-5), init(ac)) gives the starting
//     values of data augmentation (burnin(100), burnbetween(100)); the EM note
//     and log likelihood line precede "Performing MCMC data augmentation ...".
// Options of these methods that are not built here are refused by name.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <set>
#include <sstream>

#include "data/missing.h"  // cecon::missing_kind: `.` versus `.a`-`.z`
#include "estimator_command_support.h"
#include "mi_impute_internal.h"
#include "mi_internal.h"
#include "piet/dispatcher.h"
#include "piet/display_hardening.h"  // formatNumberAsDisplayed
#include "piet/eval/errors.h"
#include "piet/serset.h"
#include "piet/session_state.h"

namespace piet::handlers::mi {

namespace {

using impute::Columns;
using impute::Mat;
using impute::Vec;

const double kNaN = std::numeric_limits<double>::quiet_NaN();

ojson notBuilt(const std::string& what) {
  return ojson(eval::engineError(what + " is not implemented in this version of PIET", "unsupported_option"));
}

ojson textBlock(const std::string& text) {
  ojson b;
  b["type"] = "display";
  b["text"] = text;
  return b;
}

// Options with nested parentheses: name(arg) where arg may hold commas and
// parentheses of its own.
struct Opt {
  std::string name, arg;
  bool hasArg = false;
};

std::vector<Opt> parseOptions(const std::string& t) {
  std::vector<Opt> out;
  size_t i = 0;
  while (i < t.size()) {
    while (i < t.size() && (std::isspace(static_cast<unsigned char>(t[i])) || t[i] == ',')) ++i;
    if (i >= t.size()) break;
    size_t j = i;
    while (j < t.size() && !std::isspace(static_cast<unsigned char>(t[j])) && t[j] != '(') ++j;
    Opt o;
    o.name = lower(t.substr(i, j - i));
    if (j < t.size() && t[j] == '(') {
      int depth = 0;
      size_t k = j;
      for (; k < t.size(); ++k) {
        if (t[k] == '(') ++depth;
        if (t[k] == ')' && --depth == 0) break;
      }
      o.arg = t.substr(j + 1, (k < t.size() ? k : t.size()) - j - 1);
      o.hasArg = true;
      j = k < t.size() ? k + 1 : t.size();
    }
    out.push_back(o);
    i = j;
  }
  return out;
}

bool positiveInt(const std::string& s, int* v) {
  const std::string t = trim(s);
  if (t.empty()) return false;
  char* end = nullptr;
  const long x = std::strtol(t.c_str(), &end, 10);
  if (*end != '\0' || x < 0) return false;
  *v = static_cast<int>(x);
  return true;
}

// The options every method takes.
struct Common {
  int add = 0;
  bool replace = false, dbl = false, force = false, noisily = false, nolegend = false;
  std::string rseed;
};

// One common option; returns 1 when taken, 0 when not common, -1 with *err.
int commonOption(const Opt& o, Common* c, const std::string& method, ojson* err) {
  if (o.name == "add") {
    int v = 0;
    if (!o.hasArg || !positiveInt(o.arg, &v) || v < 1) {
      *err = rcError("add() must be a positive integer", 198);
      return -1;
    }
    c->add = v;
    return 1;
  }
  if (abbrev(o.name, "replace", 7) && !o.hasArg) return c->replace = true, 1;
  if (o.name == "rseed" && o.hasArg) return c->rseed = trim(o.arg), 1;
  if (o.name == "double" && !o.hasArg) return c->dbl = true, 1;
  if (o.name == "force" && !o.hasArg) return c->force = true, 1;
  if (abbrev(o.name, "noisily", 3) && !o.hasArg) return c->noisily = true, 1;
  if (abbrev(o.name, "nolegend", 5) && !o.hasArg) return c->nolegend = true, 1;
  if (abbrev(o.name, "noupdate", 5) && !o.hasArg) return 1;  // the data are made proper either way
  if (o.name == "by" || o.name == "dots") {
    *err = notBuilt("Option `" + o.name + "` of `mi impute " + method + "`");
    return -1;
  }
  return 0;
}

std::string checkCommon(const Common& c, const Decl& d) {
  if (c.add == 0 && !c.replace) return "either add() or replace must be specified";
  if (c.replace && d.M == 0 && c.add == 0) return "no imputations to replace; M = 0";
  return "";
}

// `lhs [= rhs] [if exp]` of a univariate or mvn specification.
struct Spec {
  std::vector<std::string> lhs, rhs;
  std::string ifExpr;
};

bool parseSpec(SessionState& s, std::string body, Spec* sp, ojson* err) {
  {
    const auto ifp = (" " + body + " ").find(" if ");
    if (ifp != std::string::npos) {
      sp->ifExpr = trim(body.substr(std::min(ifp + 3, body.size())));
      body = trim(body.substr(0, ifp));
    }
  }
  if (body.find('[') != std::string::npos) {
    *err = notBuilt("weights with `mi impute`");
    return false;
  }
  if (body.find(" in ") != std::string::npos || body.rfind("in ", 0) == 0) {
    *err = rcError("in not allowed", 101);
    return false;
  }
  if (body.find('.') != std::string::npos || body.find('#') != std::string::npos) {
    *err = notBuilt("factor variables and time-series operators in `mi impute`");
    return false;
  }
  const auto eq = body.find('=');
  const std::string lhs = trim(eq == std::string::npos ? body : body.substr(0, eq));
  const std::string rhs = eq == std::string::npos ? std::string() : trim(body.substr(eq + 1));
  if (lhs.empty()) {
    *err = rcError("varlist required", 100);
    return false;
  }
  if (!e3::expandVars(lhs, s, &sp->lhs, err)) return false;
  if (!rhs.empty() && !e3::expandVars(rhs, s, &sp->rhs, err)) return false;
  return true;
}

// The m=0 data: one value per m=0 observation (in _mi_id order) of every
// variable asked for, and whether the observation satisfies `if`.
// With `noisilyCmd`, that command (the model fit) runs on the m=0 data first
// and its output goes to *shown.
bool readM0(SessionState& s, const Decl& d, const std::vector<std::string>& vars, const std::string& ifExpr,
            std::vector<Vec>* cols, std::vector<char>* inIf, ojson* err, const std::string& noisilyCmd = "",
            const std::string& noisilyOpts = "", std::vector<ojson>* shown = nullptr) {
  ++s.progCallDepth;
  struct Depth {
    SessionState& s;
    ~Depth() { --s.progCallDepth; }
  } depth{s};
  if (!run(s, "preserve", err)) return false;
  struct Restore {
    SessionState& s;
    ~Restore() {
      ojson e;
      (void)run(s, "restore", &e);
    }
  } restore{s};
  if (d.style != "wide") {
    if (!run(s, "keep if _mi_m == 0", err) || !run(s, "sort _mi_id", err)) return false;
  }
  if (!ifExpr.empty() && !run(s, "generate byte __mi_if = ((" + ifExpr + ") != 0)", err)) return false;
  Datastore* ds = s.datastore();
  if (ds == nullptr) {
    *err = rcError("no data in memory", 2000);
    return false;
  }
  const size_t n = static_cast<size_t>(ds->nRows());
  cols->clear();
  for (const auto& v : vars) {
    if (ds->dtype(v) == "factor") {
      *err = rcError(v + ": string variables not allowed", 109);
      return false;
    }
    const double* p = ds->col(v).f64();
    cols->emplace_back(p, p + n);
  }
  inIf->assign(n, 1);
  if (!ifExpr.empty()) {
    const double* p = ds->col("__mi_if").f64();
    for (size_t i = 0; i < n; ++i) (*inIf)[i] = p[i] != 0 && !std::isnan(p[i]) ? 1 : 0;
  }
  if (!noisilyCmd.empty() && shown != nullptr) {
    const ojson fit = piet::dispatch(noisilyCmd + (ifExpr.empty() ? "" : " if __mi_if") +
                                         (noisilyOpts.empty() ? "" : ", " + noisilyOpts),
                                     s);
    if (auto fe = e3::firstError(fit)) {
      *err = *fe;
      return false;
    }
    if (fit.is_array())
      for (const auto& b : fit)
        if (b.value("type", std::string()) != "echo") shown->push_back(b);
  }
  return true;
}

bool softMissing(double v) { return std::isnan(v) && cecon::missing_kind(v) == 0; }

void postRow(SessionState& s, const std::string& name, const std::vector<std::string>& cols, const Vec& v) {
  eval::EvalMatrix m;
  m.data = {v};
  m.rownames = {"r1"};
  m.colnames = cols;
  s.eval.rMatrices.emplace_back(name, m);
}

void postMat(SessionState& s, const std::string& name, const std::vector<std::string>& rows,
             const std::vector<std::string>& cols, const Mat& v) {
  eval::EvalMatrix m;
  m.data = v;
  m.rownames = rows;
  m.colnames = cols;
  s.eval.rMatrices.emplace_back(name, m);
}

std::string gfmt(double v, const char* fmt) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.17g", v);
  return formatNumberAsDisplayed(fmt, buf);
}

std::string methodTitle(const std::string& m) {
  if (m == "regress") return "linear regression";
  if (m == "pmm") return "predictive mean matching";
  if (m == "logit") return "logistic regression";
  if (m == "ologit") return "ordered logistic regression";
  return m;
}

// The targets: the replaced imputations 1..M, then the added ones.
std::vector<int> targetsOf(const Decl& d, const Common& c) {
  std::vector<int> t;
  if (c.replace)
    for (int m = 1; m <= d.M; ++m) t.push_back(m);
  for (int k = 1; k <= c.add; ++k) t.push_back(d.M + k);
  return t;
}

// Per variable accounting of the imputation sample.
struct Counts {
  long long total = 0, complete = 0, incomplete = 0, imputed = 0, fit = 0;
};

// A SMCL {p 0 6 2} paragraph at line size 80: lines of at most 78 columns,
// the continuation lines indented 6.
std::string paragraph(const std::string& text) {
  std::string out, line;
  for (const auto& w : words(text)) {
    const size_t indent = out.empty() ? 0 : 6;
    if (!line.empty() && indent + line.size() + 1 + w.size() > 78) {
      out += (out.empty() ? "" : "\n" + std::string(6, ' ')) + line;
      line.clear();
    }
    line += (line.empty() ? "" : " ") + w;
  }
  if (!line.empty()) out += (out.empty() ? "" : "\n" + std::string(6, ' ')) + line;
  return out;
}

}  // namespace

// The note for imputation variables without a soft missing value in the
// imputation sample: they are not imputed. When no variable is left to impute
// the note closes the paragraph and says so, and mi impute stops there with
// rc 0: no imputation is added (the data are left as they were, M unchanged),
// and r() holds what the stop posts -- M, M_add 0, M_update 0, the method, the
// imputation variables, r(rngstate) and r(rseed).
std::string nomissNote(const std::vector<std::string>& complete, bool othersLeft) {
  const bool one = complete.size() == 1;
  std::string t = std::string("note: ") + (one ? "variable" : "variables");
  for (const auto& v : complete) t += " " + v;
  t += std::string(one ? " contains" : " contain") + " no soft missing (.) values" + (othersLeft ? ";" : "");
  if (othersLeft) return paragraph(t + " imputing nothing");
  return paragraph(t) + "\n(imputation " + (one ? "variable is" : "variables are") + " complete; imputing nothing)";
}

ojson imputeNothing(SessionState& s, const Decl& d, const std::string& method, const std::vector<std::string>& ivars,
                    const std::string& uvmethods, const std::string& rngstate, const std::string& rseed,
                    const std::string& note) {
  eval::replaceRClass(s.eval);
  s.eval.rClassCmd = "mi";
  s.eval.rValues.set("M", d.M);
  s.eval.rValues.set("M_add", 0);
  s.eval.rValues.set("M_update", 0);
  s.eval.rStrings.set("method", method);
  std::string iv;
  for (const auto& v : ivars) iv += (iv.empty() ? "" : " ") + v;
  s.eval.rStrings.set("ivars", iv);
  if (!uvmethods.empty()) s.eval.rStrings.set("uvmethods", uvmethods);
  s.eval.rStrings.set("rngstate", rngstate);
  if (!rseed.empty()) s.eval.rStrings.set("rseed", rseed);
  return textBlock(note);
}

// ---------------------------------------------------------------------------
// Writing and the table block (shared with mi impute regress)
// ---------------------------------------------------------------------------

bool writeImputations(SessionState& s, Decl& d, const std::vector<ImputedVar>& vars, const std::vector<int>& targets,
                      int add, bool asDouble, ojson* err) {
  if (!certifyProper(s, d, err)) return false;
  const long long N0 = d.style == "wide" ? static_cast<long long>(s.datastore()->nRows())
                                         : countIf(s, "_mi_m == 0", err);
  if (N0 < 0) return false;
  std::map<std::string, std::string> vtype;
  for (const auto& v : vars) {
    const std::string t = serset::storageType(s, *s.datastore(), v.name);
    vtype[v.name] = asDouble || t == "double" || t == "long" ? std::string("double") : std::string("float");
  }
  const std::string style = d.style;
  if (style == "wide") {
    // An added imputation m holds a copy _m_v of every registered imputed
    // and passive variable, as `mi set M += #` makes it; the ones this
    // command does not impute keep their m=0 values.
    for (int m = d.M + 1; m <= d.M + add; ++m)
      for (const auto* reg : {&d.ivars, &d.pvars})
        for (const auto& v : *reg) {
          if (vtype.count(v) || s.datastore()->has("_" + std::to_string(m) + "_" + v)) continue;
          const std::string t = serset::storageType(s, *s.datastore(), v);
          if (!run(s, "generate " + (t.empty() ? std::string("double") : t) + " _" + std::to_string(m) + "_" + v +
                          " = " + v,
                   err))
            return false;
        }
    for (size_t k = 0; k < targets.size(); ++k) {
      const int m = targets[k];
      for (const auto& v : vars) {
        const std::string wv = "_" + std::to_string(m) + "_" + v.name;
        std::vector<double> col(static_cast<size_t>(N0), kNaN);
        for (size_t j = 0; j < v.rows.size(); ++j) col[static_cast<size_t>(v.rows[j])] = v.values[k][j];
        if (m > d.M) {
          if (!run(s, "generate " + vtype[v.name] + " " + wv + " = " + v.name, err)) return false;
        } else {
          if (!run(s, "recast " + vtype[v.name] + " " + wv + ", force", err)) return false;
        }
        if (!e3::writeColumn(s, "__mi_v", col, err) ||
            !run(s, "replace " + wv + " = __mi_v if __mi_v < .", err) || !run(s, "drop __mi_v", err))
          return false;
      }
    }
    // keep _1_v, _2_v, ... in m order after _mi_miss
    std::string order;
    for (int m = 1; m <= d.M + add; ++m)
      for (const auto& v : d.ivars)
        if (s.datastore()->has("_" + std::to_string(m) + "_" + v)) order += " _" + std::to_string(m) + "_" + v;
    for (int m = 1; m <= d.M + add; ++m)
      for (const auto& v : d.pvars)
        if (s.datastore()->has("_" + std::to_string(m) + "_" + v)) order += " _" + std::to_string(m) + "_" + v;
    if (!order.empty() && !run(s, "order _mi_miss" + order + ", last", err)) return false;
    d.M += add;
  } else {
    if (!convertStyle(s, d, "flong", err)) return false;
    if (add > 0) {
      if (!run(s, "expand " + std::to_string(add + 1) + " if _mi_m == 0", err) ||
          !run(s, "sort _mi_m _mi_id, stable", err) ||
          !run(s, "by _mi_m _mi_id: replace _mi_m = " + std::to_string(d.M) + " + _n - 1 if _n > 1", err) ||
          !run(s, "replace _mi_miss = . if _mi_m > 0", err) || !run(s, "sort _mi_m _mi_id", err))
        return false;
    }
    d.M += add;
    for (const auto& v : vars) {
      if (vtype[v.name] == "float" && !run(s, "recast float " + v.name + ", force", err)) return false;
      if (vtype[v.name] == "double" && !run(s, "recast double " + v.name, err)) return false;
      std::vector<double> col(static_cast<size_t>(N0 * (d.M + 1)), kNaN);
      for (size_t k = 0; k < targets.size(); ++k)
        for (size_t j = 0; j < v.rows.size(); ++j)
          col[static_cast<size_t>(static_cast<long long>(targets[k]) * N0 + v.rows[j])] = v.values[k][j];
      if (!e3::writeColumn(s, "__mi_v", col, err) ||
          !run(s, "replace " + v.name + " = __mi_v if __mi_v < .", err) || !run(s, "drop __mi_v", err))
        return false;
    }
  }
  if (!writeDecl(s, d, err)) return false;
  if (style != "wide" && style != "flong" && !convertStyle(s, d, style, err)) return false;
  return stampUpdate(s, err);
}

ojson imputeTableBlock(const ImputeTable& t) {
  ojson b;
  b["type"] = "mi";
  b["subcommand"] = "impute";
  b["title"] = t.title;
  b["title2"] = t.title2;
  b["imputations"] = t.M;
  b["added"] = t.added;
  b["updated"] = t.updated;
  b["first_m"] = t.targets.empty() ? 0 : *std::min_element(t.targets.begin(), t.targets.end());
  b["last_m"] = t.targets.empty() ? 0 : *std::max_element(t.targets.begin(), t.targets.end());
  if (!t.header2.empty()) {
    ojson h = ojson::array();
    for (const auto& [left, label, value] : t.header2) h.push_back({{"left", left}, {"label", label}, {"value", value}});
    b["header2"] = h;
  }
  if (!t.legend.empty()) b["legend"] = t.legend;
  ojson rows = ojson::array();
  for (const auto& r : t.rows) {
    ojson row;
    row["variable"] = r.variable;
    row["complete"] = r.complete;
    row["incomplete"] = r.incomplete;
    row["imputed"] = r.imputed;
    row["total"] = r.total;
    rows.push_back(row);
  }
  b["rows"] = rows;
  return b;
}

// ---------------------------------------------------------------------------
// pmm / logit / ologit
// ---------------------------------------------------------------------------

namespace {

// Sample, fit and miss rows of one variable.
struct Rows {
  std::vector<long long> sample, fit, miss;
  Counts n;
};

// in: the imputation sample (if & no hard-missing imputation variable)
Rows rowsOf(const Vec& y, const Columns& X, const std::vector<char>& in) {
  Rows r;
  for (size_t i = 0; i < y.size(); ++i) {
    if (!in[i]) continue;
    r.sample.push_back(static_cast<long long>(i));
    bool xok = true;
    for (const auto* c : X) xok = xok && !std::isnan((*c)[i]);
    if (softMissing(y[i])) {
      ++r.n.incomplete;
      if (xok) r.miss.push_back(static_cast<long long>(i));
    } else if (xok && !std::isnan(y[i])) {
      r.fit.push_back(static_cast<long long>(i));
    }
  }
  r.n.total = static_cast<long long>(r.sample.size());
  r.n.complete = r.n.total - r.n.incomplete;
  r.n.fit = static_cast<long long>(r.fit.size());
  return r;
}

ojson fitError(int rc, const std::string& msg, const std::string& method) {
  if (rc == 498 && msg.find("perfect") != std::string::npos)
    return rcError("mi impute " + method +
                       ": perfect predictor(s) detected\n    Variables that perfectly predict an outcome were "
                       "detected when " +
                       method +
                       " executed on the observed data.  First, specify mi impute's option noisily to identify "
                       "the problem covariates.  Then either remove perfect predictors from the model or "
                       "specify mi impute " +
                       method + "'s option augment to perform augmented regression.",
                   498);
  return rcError(msg, rc);
}

ojson missingProduced(const std::string& v) {
  return rcError(v + ": missing imputed values produced\n    This may occur when imputation variables are used as "
                     "independent variables or when independent variables contain missing values. Specify option "
                     "force if you wish to proceed anyway.",
                 498);
}

}  // namespace

ojson runImputeUnivariate(const std::string& method, const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  if (d.style == "flongsep")
    return ojson(eval::engineError("`mi impute` with flongsep data is not implemented in this version of PIET",
                                   "unsupported_command"));
  const auto pc = splitComma(raw);
  ojson err;
  Spec sp;
  if (!parseSpec(s, trim(pc.first), &sp, &err)) return err;
  if (sp.lhs.size() != 1) return rcError("too many variables specified", 103);
  const std::string ivar = sp.lhs[0];
  if (std::find(d.ivars.begin(), d.ivars.end(), ivar) == d.ivars.end())
    return rcError(ivar + ": must be registered as imputed;\nsee mi register", 198);
  for (const auto& x : sp.rhs)
    if (x == ivar) return rcError(ivar + ": may not be used as an independent variable", 198);
  Common c;
  impute::UvModel model;
  model.method = method;
  bool haveKnn = false;
  for (const auto& o : parseOptions(pc.second)) {
    const int t = commonOption(o, &c, method, &err);
    if (t < 0) return err;
    if (t > 0) continue;
    if (abbrev(o.name, "noconstant", 6) && !o.hasArg) {
      if (method == "ologit") return rcError("option noconstant not allowed", 198);
      model.noconstant = true;
    } else if (method == "pmm" && o.name == "knn") {
      int k = 0;
      if (!o.hasArg || !positiveInt(o.arg, &k) || k <= 0) return rcError("knn() must be a positive integer", 198);
      model.knn = k;
      haveKnn = true;
    } else if (o.name == "conditional" || o.name == "bootstrap" || (method != "pmm" && abbrev(o.name, "augment", 3)) ||
               (method != "pmm" && abbrev(o.name, "offset", 3)) || (method == "pmm" && abbrev(o.name, "pmtolerance", 5))) {
      return notBuilt("Option `" + o.name + "` of `mi impute " + method + "`");
    } else if (method != "pmm" && (abbrev(o.name, "iterate", 4) || abbrev(o.name, "tolerance", 3) ||
                                   abbrev(o.name, "ltolerance", 4) || abbrev(o.name, "difficult", 4) ||
                                   abbrev(o.name, "technique", 4) || o.name == "nrtolerance" ||
                                   o.name == "nonrtolerance" || o.name == "from" || o.name == "log" ||
                                   o.name == "nolog" || abbrev(o.name, "trace", 5) || o.name == "gradient" ||
                                   o.name == "showstep" || o.name == "hessian" || o.name == "showtolerance")) {
      return notBuilt("Maximization option `" + o.name + "` of `mi impute " + method + "`");
    } else {
      return rcError("option " + o.name + " not allowed", 198);
    }
  }
  if (method == "pmm" && !haveKnn) return rcError("option knn() must be specified", 198);
  if (const auto m = checkCommon(c, d); !m.empty()) return rcError(m, 198);

  if (!c.rseed.empty() && !run(s, "set seed " + c.rseed, &err)) return err;
  const std::string rngstate = s.seed.stream().state_string();
  if (!certifyProper(s, d, &err)) return err;

  std::vector<std::string> vars = {ivar};
  vars.insert(vars.end(), sp.rhs.begin(), sp.rhs.end());
  std::vector<Vec> cols;
  std::vector<char> inIf;
  std::vector<ojson> shown;
  if (!readM0(s, d, vars, sp.ifExpr, &cols, &inIf, &err)) return err;
  const Vec& y = cols[0];
  Columns X;
  for (size_t i = 1; i < cols.size(); ++i) X.push_back(&cols[i]);
  std::vector<char> in = inIf;
  for (size_t i = 0; i < y.size(); ++i)
    if (std::isnan(y[i]) && cecon::missing_kind(y[i]) != 0) in[i] = 0;
  Rows r = rowsOf(y, X, in);
  // The checks of the imputation sample, in Stata's order: it must not be
  // empty; a variable without a soft missing value is not imputed (the note,
  // rc 0, no imputation added); one observation is too few; a logit outcome
  // must take the value 0 and vary over its observed values.
  if (r.n.total == 0) return rcError("no observations", 2000);
  if (r.n.incomplete == 0)
    return imputeNothing(s, d, method, {ivar}, "", rngstate, c.rseed, nomissNote({ivar}, false));
  if (r.n.total == 1) return rcError("insufficient observations", 2001);
  if (method == "logit") {
    double lo = std::numeric_limits<double>::infinity(), hi = -lo;
    for (long long i : r.sample)
      if (!std::isnan(y[static_cast<size_t>(i)])) {
        lo = std::min(lo, y[static_cast<size_t>(i)]);
        hi = std::max(hi, y[static_cast<size_t>(i)]);
      }
    if (lo != 0 || lo == hi)
      return rcError("outcome does not vary; remember:\n                                  0 = negative outcome,\n"
                     "        all other nonmissing values = positive outcome",
                     2000);
  }
  if (c.noisily) {
    std::string fitCmd = std::string(method == "pmm" ? "regress" : method) + " " + ivar;
    for (const auto& x : sp.rhs) fitCmd += " " + x;
    shown.push_back(textBlock("\nRunning " + std::string(method == "pmm" ? "regress" : method) +
                              " on observed data:"));
    std::vector<Vec> again;
    std::vector<char> inAgain;
    if (!readM0(s, d, vars, sp.ifExpr, &again, &inAgain, &err, fitCmd, model.noconstant ? "noconstant" : "",
                &shown))
      return err;
  }
  if (r.n.incomplete > static_cast<long long>(r.miss.size()) && !c.force) return missingProduced(ivar);

  impute::UvFit fit;
  int rc = 0;
  std::string msg;
  impute::ScreenInfo screen;
  screen.names = sp.rhs;
  if (!impute::fitModel(model, y, X, r.fit, &fit, &rc, &msg, &screen)) return fitError(rc, msg, method);
  impute::Draws dr(s.seed.stream());
  const std::vector<int> targets = targetsOf(d, c);
  ImputedVar iv;
  iv.name = ivar;
  iv.rows = r.miss;
  for (size_t k = 0; k < targets.size(); ++k) {
    Vec v;
    if (!impute::imputeRows(model, fit, y, X, r.fit, r.miss, dr, &v, &msg))
      return rcError(msg + "\nerror occurred during imputation of " + ivar + " on m = " + std::to_string(targets[k]),
                     498);
    iv.values.push_back(v);
  }
  const int nUpdate = c.replace ? d.M : 0;
  if (!writeImputations(s, d, {iv}, targets, c.add, c.dbl, &err)) return err;

  const std::string title2 = method == "pmm"     ? "Predictive mean matching"
                             : method == "logit" ? "Logistic regression"
                                                 : "Ordered logistic regression";
  eval::replaceRClass(s.eval);
  s.eval.rClassCmd = "mi";
  s.eval.rValues.set("M", d.M);
  s.eval.rValues.set("M_add", c.add);
  s.eval.rValues.set("M_update", nUpdate);
  s.eval.rValues.set("k_ivars", 1);
  s.eval.rValues.set("N_g", 1);
  s.eval.rValues.set("_fwnote", 0);
  if (method == "pmm") s.eval.rValues.set("knn", model.knn);
  if (method != "pmm") {
    s.eval.rValues.set("augment", 0);
    s.eval.rValues.set("pp", 0);
  }
  s.eval.rStrings.set("method", method);
  s.eval.rStrings.set("ivars", ivar);
  s.eval.rStrings.set("rngstate", rngstate);
  if (!c.rseed.empty()) s.eval.rStrings.set("rseed", c.rseed);
  s.eval.rStrings.set("title", "Univariate imputation");
  s.eval.rStrings.set("title2", title2);
  const long long nImputed = static_cast<long long>(r.miss.size());
  postRow(s, "N", {ivar}, {static_cast<double>(r.n.total)});
  postRow(s, "N_complete", {ivar}, {static_cast<double>(r.n.complete)});
  postRow(s, "N_incomplete", {ivar}, {static_cast<double>(r.n.incomplete)});
  postRow(s, "N_imputed", {ivar}, {static_cast<double>(nImputed)});
  if (!c.replace) postRow(s, "N_replaced", {ivar}, {0.0});
  postRow(s, "_N_e", {ivar}, {static_cast<double>(r.n.fit)});

  ImputeTable t;
  t.title = "Univariate imputation";
  t.title2 = title2;
  t.M = d.M;
  t.added = c.add;
  t.updated = nUpdate;
  t.targets = targets;
  if (method == "pmm") t.header2.push_back({"", "Nearest neighbors", static_cast<double>(model.knn)});
  t.rows.push_back({ivar, r.n.complete, r.n.incomplete, nImputed, r.n.total});
  shown.push_back(imputeTableBlock(t));
  if (shown.size() == 1) return shown.front();
  ojson all = ojson::array();
  for (auto& b : shown) all.push_back(std::move(b));
  return all;
}

// ---------------------------------------------------------------------------
// chained
// ---------------------------------------------------------------------------

ojson runImputeChained(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  if (d.style == "flongsep")
    return ojson(eval::engineError("`mi impute` with flongsep data is not implemented in this version of PIET",
                                   "unsupported_command"));
  const auto pc = splitComma(raw);
  ojson err;
  // lhs: (uvmethod [if] [, uvopts]) ivars ... [= indepvars] [if]
  struct Eq {
    impute::UvModel model;
    std::string var;
    bool categorical = false, ascontinuous = false;
  };
  std::vector<Eq> eqs;
  std::string body = trim(pc.first), rest;
  {
    size_t i = 0;
    while (i < body.size()) {
      while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
      if (i >= body.size() || body[i] != '(') break;
      int depth = 0;
      size_t k = i;
      for (; k < body.size(); ++k) {
        if (body[k] == '(') ++depth;
        if (body[k] == ')' && --depth == 0) break;
      }
      if (k >= body.size()) return rcError("unmatched parentheses", 198);
      const std::string spec = body.substr(i + 1, k - i - 1);
      i = k + 1;
      size_t j = i;
      while (j < body.size() && body[j] != '(' && body[j] != '=') ++j;
      std::string vlist = body.substr(i, j - i);
      {
        const auto ifp = (" " + vlist + " ").find(" if ");
        if (ifp != std::string::npos) {
          rest = body.substr(i + std::min(ifp, vlist.size()));
          vlist = vlist.substr(0, std::min(ifp, vlist.size()));
          j = body.size();
        }
      }
      i = j;
      // the method and its options
      auto sc = splitComma(spec);
      auto mw = words(sc.first);
      if (mw.empty()) return rcError("mi impute chained: imputation method must be specified", 198);
      const std::string mword = lower(mw[0]);
      const size_t l = mword.size();
      std::string method;
      if (mword == std::string("regress").substr(0, std::max<size_t>(3, l))) method = "regress";
      else if (mword == "pmm") method = "pmm";
      else if (mword == std::string("logit").substr(0, std::max<size_t>(4, l))) method = "logit";
      else if (mword == std::string("ologit").substr(0, std::max<size_t>(4, l))) method = "ologit";
      else if (mword == std::string("mlogit").substr(0, std::max<size_t>(4, l)) || mword == "poisson" ||
               mword == "nbreg" || mword == "intreg" || mword == "truncreg")
        return ojson(eval::engineError("`mi impute chained` with method " + mword +
                                           " is not implemented in this version of PIET (regress, pmm, logit "
                                           "and ologit are available).",
                                       "unsupported_command"));
      else
        return rcError("mi impute chained: invalid imputation method " + mword, 198);
      if (mw.size() > 1) return notBuilt("Conditional imputation (an if within the specification) of `mi impute chained`");
      Eq proto;
      proto.model.method = method;
      proto.categorical = method == "logit" || method == "ologit";
      bool haveKnn = false;
      for (const auto& o : parseOptions(sc.second)) {
        if (abbrev(o.name, "noconstant", 6) && !o.hasArg && method != "ologit") proto.model.noconstant = true;
        else if (method == "pmm" && o.name == "knn") {
          int kk = 0;
          if (!o.hasArg || !positiveInt(o.arg, &kk) || kk <= 0)
            return rcError("knn() must be a positive integer", 198);
          proto.model.knn = kk;
          haveKnn = true;
        } else if (proto.categorical && abbrev(o.name, "ascontinuous", 3) && !o.hasArg) {
          proto.ascontinuous = true;
        } else if (o.name == "include" || o.name == "omit" || o.name == "noimputed" || abbrev(o.name, "augment", 3) ||
                   o.name == "bootstrap" || abbrev(o.name, "noisily", 3) || o.name == "conditional" ||
                   abbrev(o.name, "offset", 3)) {
          return notBuilt("Option `" + o.name + "` of `mi impute chained (" + method + ")`");
        } else {
          return rcError("option " + o.name + " not allowed", 198);
        }
      }
      if (method == "pmm" && !haveKnn) return rcError("option knn() must be specified", 198);
      std::vector<std::string> vs;
      if (trim(vlist).empty()) return rcError("varlist required", 100);
      if (!e3::expandVars(trim(vlist), s, &vs, &err)) return err;
      for (const auto& v : vs) {
        Eq e = proto;
        e.var = v;
        for (const auto& q : eqs)
          if (q.var == v) return rcError(v + ": variable listed more than once", 198);
        eqs.push_back(e);
      }
    }
    if (eqs.empty()) return rcError("mi impute chained: imputation method must be specified", 198);
    rest += body.substr(std::min(i, body.size()));
  }
  Spec sp;
  {
    std::string r = trim(rest);
    if (!r.empty() && r[0] == '=') r = trim(r.substr(1));
    // r: indepvars [if exp]
    const auto ifp = (" " + r + " ").find(" if ");
    std::string rhs = r;
    if (ifp != std::string::npos) {
      sp.ifExpr = trim(r.substr(std::min(ifp + 3, r.size())));
      rhs = trim(r.substr(0, ifp));
    }
    if (rhs.find('[') != std::string::npos) return notBuilt("weights with `mi impute`");
    if (rhs.find('.') != std::string::npos || rhs.find('#') != std::string::npos)
      return notBuilt("factor variables and time-series operators in `mi impute`");
    if (!trim(rhs).empty() && !e3::expandVars(trim(rhs), s, &sp.rhs, &err)) return err;
  }
  for (const auto& e : eqs) {
    if (std::find(d.ivars.begin(), d.ivars.end(), e.var) == d.ivars.end())
      return rcError(e.var + ": must be registered as imputed;\nsee mi register", 198);
    if (std::find(sp.rhs.begin(), sp.rhs.end(), e.var) != sp.rhs.end())
      return rcError(e.var + ": may not be used as an independent variable", 198);
  }
  Common c;
  int burnin = 10;
  bool orderasis = false, nomonotone = false, nomonotonechk = false;
  std::string init = "monotone";
  for (const auto& o : parseOptions(pc.second)) {
    const int t = commonOption(o, &c, "chained", &err);
    if (t < 0) return err;
    if (t > 0) {
      if (abbrev(o.name, "noisily", 3)) return notBuilt("Option `noisily` of `mi impute chained`");
      continue;
    }
    if (o.name == "burnin") {
      if (!o.hasArg || !positiveInt(o.arg, &burnin)) return rcError("burnin() must be a nonnegative integer", 198);
    } else if (o.name == "init" && o.hasArg) {
      // init(monotone) is the default; init(random) is checked once the
      // pattern is known (a monotone pattern ignores it)
      init = trim(o.arg).empty() ? std::string("monotone") : trim(o.arg);
      if (init != "monotone" && init != "random")
        return rcError("only init(monotone) or init(random) is allowed", 198);
    } else if (o.name == "orderasis" && !o.hasArg) {
      orderasis = true;
    } else if (o.name == "nomonotone" && !o.hasArg) {
      nomonotone = true;
    } else if (o.name == "nomonotonechk" && !o.hasArg) {
      nomonotonechk = true;
    } else if (o.name == "chainonly" || abbrev(o.name, "augment", 3) || o.name == "noimputed" ||
               o.name == "bootstrap" || o.name == "savetrace" || o.name == "dryrun" || o.name == "report" ||
               o.name == "noreport" || o.name == "chaindots" || o.name == "showevery" || o.name == "showiter" ||
               o.name == "include" || o.name == "omit") {
      return notBuilt("Option `" + o.name + "` of `mi impute chained`");
    } else {
      return rcError("option " + o.name + " not allowed", 198);
    }
  }
  if (orderasis) nomonotonechk = true;
  if (const auto m = checkCommon(c, d); !m.empty()) return rcError(m, 198);

  if (!c.rseed.empty() && !run(s, "set seed " + c.rseed, &err)) return err;
  const std::string rngstate = s.seed.stream().state_string();
  if (!certifyProper(s, d, &err)) return err;

  const size_t p = eqs.size();
  std::vector<std::string> vars;
  for (const auto& e : eqs) vars.push_back(e.var);
  vars.insert(vars.end(), sp.rhs.begin(), sp.rhs.end());
  std::vector<Vec> cols;
  std::vector<char> in;
  if (!readM0(s, d, vars, sp.ifExpr, &cols, &in, &err)) return err;
  const size_t n = in.size();
  for (size_t j = 0; j < p; ++j)
    for (size_t i = 0; i < n; ++i)
      if (std::isnan(cols[j][i]) && cecon::missing_kind(cols[j][i]) != 0) in[i] = 0;
  Columns Z;
  for (size_t j = p; j < cols.size(); ++j) Z.push_back(&cols[j]);
  // counts and missing sets
  std::vector<Counts> cnt(p);
  std::vector<std::vector<char>> miss(p, std::vector<char>(n, 0));
  for (size_t j = 0; j < p; ++j)
    for (size_t i = 0; i < n; ++i) {
      if (!in[i]) continue;
      ++cnt[j].total;
      if (softMissing(cols[j][i])) {
        ++cnt[j].incomplete;
        miss[j][i] = 1;
      }
    }
  for (auto& k : cnt) k.complete = k.total - k.incomplete;
  // A variable without a soft missing value is not imputed: its equation is
  // dropped from the chain, it stays a predictor of the others (at its place
  // in the imputation order), and the note says so; with none left nothing is
  // imputed (rc 0, no imputation added).
  std::vector<std::string> complete;
  std::vector<char> isComplete(p, 0);
  for (size_t j = 0; j < p; ++j)
    if (cnt[j].incomplete == 0) {
      isComplete[j] = 1;
      complete.push_back(eqs[j].var);
    }
  std::string pre;
  if (!complete.empty()) {
    std::vector<std::string> all;
    std::string uv;
    for (const auto& e : eqs) {
      all.push_back(e.var);
      uv += (uv.empty() ? "" : " ") + e.model.method;
    }
    if (complete.size() == p)
      return imputeNothing(s, d, "chained", all, uv, rngstate, c.rseed, nomissNote(complete, false));
    pre += nomissNote(complete, true) + "\n";
  }
  // A logit outcome must take the value 0 and vary over its observed values.
  for (size_t j = 0; j < p; ++j) {
    if (isComplete[j] || eqs[j].model.method != "logit") continue;
    double lo = std::numeric_limits<double>::infinity(), hi = -lo;
    for (size_t i = 0; i < n; ++i)
      if (in[i] && !std::isnan(cols[j][i])) {
        lo = std::min(lo, cols[j][i]);
        hi = std::max(hi, cols[j][i]);
      }
    if (lo != 0 || lo == hi)
      return rcError("outcome does not vary; remember:\n                                  0 = negative outcome,\n"
                     "        all other nonmissing values = positive outcome",
                     2000);
  }
  // imputation order: most observed first (orderasis: as given)
  std::vector<size_t> ord(p);
  for (size_t j = 0; j < p; ++j) ord[j] = j;
  if (!orderasis)
    std::stable_sort(ord.begin(), ord.end(), [&](size_t a, size_t b) { return cnt[a].incomplete < cnt[b].incomplete; });
  bool monotone = true;
  {
    std::vector<size_t> byCount(ord);
    if (orderasis)
      std::stable_sort(byCount.begin(), byCount.end(),
                       [&](size_t a, size_t b) { return cnt[a].incomplete < cnt[b].incomplete; });
    for (size_t a = 0; a + 1 < p && monotone; ++a)
      for (size_t i = 0; i < n; ++i)
        if (miss[byCount[a]][i] && !miss[byCount[a + 1]][i]) {
          monotone = false;
          break;
        }
    if (nomonotonechk) monotone = false;
  }
  const bool doMonotone = monotone && !nomonotone;
  const int iterBurn = doMonotone ? 0 : burnin;
  if (init == "random" && !doMonotone)
    return notBuilt("Random initialization (init(random)) of `mi impute chained`");

  // categorical levels (observed values in the sample)
  std::vector<Vec> levels(p);
  for (size_t j = 0; j < p; ++j) {
    if (!eqs[j].categorical || eqs[j].ascontinuous) continue;
    std::set<double> lv;
    for (size_t i = 0; i < n; ++i)
      if (in[i] && !std::isnan(cols[j][i])) lv.insert(cols[j][i]);
    levels[j].assign(lv.begin(), lv.end());
  }
  // the predictors of equation j given the other imputation variables `others`
  auto predictorNames = [&](size_t j, const std::vector<size_t>& others) {
    std::string t;
    for (size_t o : others) t += " " + std::string(levels[o].empty() ? "" : "i.") + eqs[o].var;
    for (const auto& z : sp.rhs) t += " " + z;
    (void)j;
    return t;
  };
  // The other imputation variables in equation j, which is also the order of
  // its fit's columns ([MI] mi impute chained, Methods and formulas (2)-(3);
  // [MI] mi impute monotone, Methods and formulas step 1):
  //   * a full-conditional iteration: every other variable, in imputation
  //     order (the variables before j at their current iteration, the ones
  //     after it at the previous one);
  //   * the initial monotone pass of an arbitrary pattern: the variables
  //     already imputed, in imputation order;
  //   * a monotone pattern (imputed in one pass): the variables already
  //     imputed, each one added to the BEGINNING of the previous equation, so
  //     the most recently imputed comes first.
  // Complete imputation variables take their place in the imputation order
  // (they come first: no missing value).
  auto othersOf = [&](size_t j, bool initial) {
    std::vector<size_t> o;
    if (initial || doMonotone) {
      for (size_t a : ord) {
        if (a == j) break;
        o.push_back(a);
      }
      if (doMonotone) std::reverse(o.begin(), o.end());
    } else {
      for (size_t a : ord)
        if (a != j) o.push_back(a);
    }
    return o;
  };
  // display: the conditional models in imputation order
  if (doMonotone && init == "random") pre += "note: option init(random) ignored.\n";
  if (monotone) pre += std::string("note: missing-value pattern is monotone") + (doMonotone ? "; no iteration performed" : "") + ".\n";
  pre += "\n";
  pre += doMonotone ? "Conditional models (monotone):\n" : "Conditional models:\n";
  for (size_t j : ord) {
    if (isComplete[j]) continue;
    std::string name = eqs[j].var;
    if (name.size() > 14) name = name.substr(0, 12) + "~" + name.substr(name.size() - 1);
    std::string line(static_cast<size_t>(std::max<int>(0, 18 - static_cast<int>(name.size()))), ' ');
    line += name + ": " + eqs[j].model.method + " " + eqs[j].var + predictorNames(j, othersOf(j, false));
    std::string opts;
    if (eqs[j].model.method == "pmm") opts += " knn(" + std::to_string(eqs[j].model.knn) + ")";
    if (eqs[j].model.noconstant) opts += " noconstant";
    if (eqs[j].ascontinuous) opts += " ascontinuous";
    if (!opts.empty()) line += "," + opts;
    pre += line + "\n";
  }
  pre += "\nPerforming chained iterations ...";

  impute::Draws dr(s.seed.stream());
  const std::vector<int> targets = targetsOf(d, c);
  std::vector<ImputedVar> outVars(p);
  std::vector<long long> fitN(p, -1);
  for (size_t j = 0; j < p; ++j) {
    outVars[j].name = eqs[j].var;
    for (size_t i = 0; i < n; ++i)
      if (miss[j][i]) outVars[j].rows.push_back(static_cast<long long>(i));
  }
  for (size_t k = 0; k < targets.size(); ++k) {
    std::vector<Vec> cur(cols.begin(), cols.begin() + static_cast<long>(p));
    std::vector<std::vector<Vec>> dummies(p);
    auto refreshDummies = [&](size_t j) {
      dummies[j].clear();
      for (size_t l = 1; l < levels[j].size(); ++l) {
        Vec dv(n, kNaN);
        for (size_t i = 0; i < n; ++i)
          if (!std::isnan(cur[j][i])) dv[i] = cur[j][i] == levels[j][l] ? 1.0 : 0.0;
        dummies[j].push_back(std::move(dv));
      }
    };
    for (size_t j = 0; j < p; ++j)
      if (!levels[j].empty()) refreshDummies(j);
    auto step = [&](size_t j, bool initial) -> ojson {
      if (isComplete[j]) return ojson();
      Columns X;
      impute::ScreenInfo screen;
      for (size_t o : othersOf(j, initial)) {
        if (levels[o].empty()) {
          X.push_back(&cur[o]);
          screen.names.push_back(eqs[o].var);
        } else {
          // i.var: the base level is screened at its place, never fitted
          impute::ScreenBase base;
          base.before = X.size();
          base.name = gfmt(levels[o][0], "%9.0g") + "." + eqs[o].var;
          base.name = trim(base.name);
          base.col.assign(n, kNaN);
          for (size_t i = 0; i < n; ++i)
            if (!std::isnan(cur[o][i])) base.col[i] = cur[o][i] == levels[o][0] ? 1.0 : 0.0;
          screen.bases.push_back(std::move(base));
          for (size_t l = 0; l < dummies[o].size(); ++l) {
            X.push_back(&dummies[o][l]);
            screen.names.push_back(trim(gfmt(levels[o][l + 1], "%9.0g")) + "." + eqs[o].var);
          }
        }
      }
      for (size_t zi = 0; zi < Z.size(); ++zi) {
        X.push_back(Z[zi]);
        screen.names.push_back(sp.rhs[zi]);
      }
      // fit on the observed values of the variable; impute its missing ones
      std::vector<long long> fit, mrows;
      for (size_t i = 0; i < n; ++i) {
        if (!in[i]) continue;
        bool xok = true;
        for (const auto* c2 : X) xok = xok && !std::isnan((*c2)[i]);
        if (!xok) continue;
        if (miss[j][i]) mrows.push_back(static_cast<long long>(i));
        else if (!std::isnan(cols[j][i])) fit.push_back(static_cast<long long>(i));
      }
      impute::UvFit f;
      int rc = 0;
      std::string msg;
      if (!impute::fitModel(eqs[j].model, cols[j], X, fit, &f, &rc, &msg, &screen)) {
        ojson e = fitError(rc, msg, eqs[j].model.method);
        return e;
      }
      if (fitN[j] < 0) fitN[j] = static_cast<long long>(fit.size());
      Vec v;
      if (!impute::imputeRows(eqs[j].model, f, cols[j], X, fit, mrows, dr, &v, &msg))
        return rcError(msg + "\nerror occurred during imputation of " + eqs[j].var + " on m = " +
                           std::to_string(targets[k]),
                       498);
      for (size_t a = 0; a < mrows.size(); ++a) cur[j][static_cast<size_t>(mrows[a])] = v[a];
      if (!levels[j].empty()) refreshDummies(j);
      return ojson();
    };
    for (size_t j : ord)
      if (auto e = step(j, true); !e.is_null()) return e;
    for (int t = 1; t <= iterBurn; ++t)
      for (size_t j : ord)
        if (auto e = step(j, false); !e.is_null()) return e;
    for (size_t j = 0; j < p; ++j) {
      Vec v;
      for (long long r : outVars[j].rows) v.push_back(cur[j][static_cast<size_t>(r)]);
      outVars[j].values.push_back(std::move(v));
    }
  }
  // imputed: the minimum across m of the filled-in observations
  std::vector<long long> nImputed(p, 0);
  for (size_t j = 0; j < p; ++j) {
    long long mn = -1;
    for (const auto& v : outVars[j].values) {
      long long f = 0;
      for (double x : v) f += std::isnan(x) ? 0 : 1;
      mn = mn < 0 ? f : std::min(mn, f);
    }
    nImputed[j] = mn < 0 ? 0 : mn;
    if (nImputed[j] < cnt[j].incomplete && !c.force) return missingProduced(eqs[j].var);
  }
  const int nUpdate = c.replace ? d.M : 0;
  if (!writeImputations(s, d, outVars, targets, c.add, c.dbl, &err)) return err;

  std::vector<std::string> names;
  std::string ivarsText, uvText;
  for (size_t j = 0; j < p; ++j) {
    names.push_back(eqs[j].var);
    ivarsText += (j ? " " : "") + eqs[j].var;
    uvText += (j ? " " : "") + eqs[j].model.method;
  }
  eval::replaceRClass(s.eval);
  s.eval.rClassCmd = "mi";
  s.eval.rValues.set("M", d.M);
  s.eval.rValues.set("M_add", c.add);
  s.eval.rValues.set("M_update", nUpdate);
  s.eval.rValues.set("k_ivars", static_cast<double>(p));
  s.eval.rValues.set("burnin", iterBurn);
  s.eval.rValues.set("N_g", 1);
  s.eval.rStrings.set("method", "chained");
  s.eval.rStrings.set("ivars", ivarsText);
  s.eval.rStrings.set("uvmethods", uvText);
  s.eval.rStrings.set("init", "monotone");
  if (monotone) s.eval.rStrings.set("pattern", "monotone");
  s.eval.rStrings.set("rngstate", rngstate);
  if (!c.rseed.empty()) s.eval.rStrings.set("rseed", c.rseed);
  s.eval.rStrings.set("title", "Multivariate imputation");
  s.eval.rStrings.set("title2", "Chained equations");
  Vec vN, vC, vI, vM, vR, vE;
  for (size_t j = 0; j < p; ++j) {
    vN.push_back(static_cast<double>(cnt[j].total));
    vC.push_back(static_cast<double>(cnt[j].complete));
    vI.push_back(static_cast<double>(cnt[j].incomplete));
    vM.push_back(static_cast<double>(nImputed[j]));
    vR.push_back(0.0);
    vE.push_back(static_cast<double>(std::max<long long>(fitN[j], 0)));
  }
  postRow(s, "N", names, vN);
  postRow(s, "N_complete", names, vC);
  postRow(s, "N_incomplete", names, vI);
  postRow(s, "N_imputed", names, vM);
  if (!c.replace) postRow(s, "N_replaced", names, vR);
  postRow(s, "_N_e", names, vE);

  ImputeTable t;
  t.title = "Multivariate imputation";
  t.title2 = "Chained equations";
  t.M = d.M;
  t.added = c.add;
  t.updated = nUpdate;
  t.targets = targets;
  t.header2.push_back({"Initialization: monotone", "Iterations",
                       static_cast<double>(iterBurn) * static_cast<double>(targets.size())});
  t.header2.push_back({"", "burn-in", static_cast<double>(iterBurn)});
  if (!c.nolegend)
    for (size_t j = 0; j < p; ++j) {
      std::string name = eqs[j].var;
      std::string line(static_cast<size_t>(std::max<int>(0, 18 - static_cast<int>(name.size()))), ' ');
      t.legend.push_back(line + name + ": " + methodTitle(eqs[j].model.method));
    }
  for (size_t j = 0; j < p; ++j)
    t.rows.push_back({eqs[j].var, cnt[j].complete, cnt[j].incomplete, nImputed[j], cnt[j].total});
  ojson all = ojson::array();
  all.push_back(textBlock(pre));
  all.push_back(imputeTableBlock(t));
  return all;
}

// ---------------------------------------------------------------------------
// mvn
// ---------------------------------------------------------------------------

ojson runImputeMvn(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  if (d.style == "flongsep")
    return ojson(eval::engineError("`mi impute` with flongsep data is not implemented in this version of PIET",
                                   "unsupported_command"));
  const auto pc = splitComma(raw);
  ojson err;
  Spec sp;
  if (!parseSpec(s, trim(pc.first), &sp, &err)) return err;
  for (const auto& v : sp.lhs) {
    if (std::find(d.ivars.begin(), d.ivars.end(), v) == d.ivars.end())
      return rcError(v + ": must be registered as imputed;\nsee mi register", 198);
    if (std::find(sp.rhs.begin(), sp.rhs.end(), v) != sp.rhs.end())
      return rcError(v + ": may not be used as an independent variable", 198);
  }
  Common c;
  impute::MvnSpec ms;
  bool nolog = false;
  for (const auto& o : parseOptions(pc.second)) {
    const int t = commonOption(o, &c, "mvn", &err);
    if (t < 0) return err;
    if (t > 0) {
      if (abbrev(o.name, "noisily", 3)) return notBuilt("Option `noisily` of `mi impute mvn`");
      continue;
    }
    if (abbrev(o.name, "noconstant", 6) && !o.hasArg) {
      ms.noconstant = true;
    } else if (o.name == "burnin") {
      if (!o.hasArg || !positiveInt(o.arg, &ms.burnin)) return rcError("burnin() must be a nonnegative integer", 198);
    } else if (o.name == "burnbetween") {
      if (!o.hasArg || !positiveInt(o.arg, &ms.burnbetween) || ms.burnbetween < 1)
        return rcError("burnbetween() must be a positive integer", 198);
    } else if (o.name == "prior" && o.hasArg) {
      const auto pp = splitComma(o.arg);
      const std::string pr = lower(trim(pp.first));
      if (pr == "uniform" || pr == "jeffreys") {
        ms.prior = pr;
      } else if (pr == "ridge") {
        ms.prior = "ridge";
        bool have = false;
        for (const auto& po : parseOptions(pp.second))
          if (po.name == "df" && po.hasArg) {
            char* end = nullptr;
            ms.priorDf = std::strtod(trim(po.arg).c_str(), &end);
            have = *end == '\0' && ms.priorDf >= 0;
          }
        if (!have) return rcError("prior(ridge): option df() required", 198);
      } else {
        return rcError("prior(): invalid prior " + pr, 198);
      }
    } else if (o.name == "initmcmc" && o.hasArg) {
      // initmcmc(em [, emopts]) or initmcmc(initmatlist): anything before the
      // comma other than `em` (or nothing) is the list of initial-value
      // matrices -- betas() sds() vars() cov() corr() -- and a word that is
      // none of those (`ac`, `cc`, which are init() options of EM) is refused
      // there as an option not allowed, after "Using supplied initial values".
      const auto ip = splitComma(o.arg);
      const std::string kind = trim(ip.first);
      if (!kind.empty() && kind != "em") {
        for (const auto& mo : parseOptions(kind)) {
          const bool matOpt = mo.hasArg && (abbrev(mo.name, "betas", 1) || abbrev(mo.name, "sds", 2) ||
                                            abbrev(mo.name, "vars", 3) || mo.name == "cov" || mo.name == "corr");
          if (!matOpt) {
            ojson e = rcError("option " + mo.name + (mo.hasArg ? "()" : "") + " not allowed", 198);
            ojson all = ojson::array();
            all.push_back(textBlock("\nUsing supplied initial values ..."));
            all.push_back(e);
            return all;
          }
        }
        return notBuilt("Initial values from matrices (initmcmc()) of `mi impute mvn`");
      }
      for (const auto& eo : parseOptions(ip.second)) {
        if (abbrev(eo.name, "iterate", 4) && eo.hasArg) {
          if (!positiveInt(eo.arg, &ms.emIterate)) return rcError("iterate() must be a nonnegative integer", 198);
        } else if (abbrev(eo.name, "tolerance", 3) && eo.hasArg) {
          char* end = nullptr;
          ms.emTol = std::strtod(trim(eo.arg).c_str(), &end);
          if (*end != '\0' || !(ms.emTol >= 0)) return rcError("tolerance() must be a nonnegative number", 198);
        } else if (eo.name == "init" && eo.hasArg) {
          if (lower(trim(eo.arg)) != "ac") return notBuilt("EM initial values init(" + trim(eo.arg) + ") of `mi impute mvn`");
        } else if (eo.name == "nolog" && !eo.hasArg) {
          nolog = true;
        } else if (eo.name == "saveptrace") {
          return notBuilt("Option `saveptrace()` of `mi impute mvn`");
        } else {
          return rcError("option " + eo.name + " not allowed", 198);
        }
      }
    } else if (o.name == "nolog" && !o.hasArg) {
      nolog = true;
    } else if (o.name == "mcmconly" || o.name == "wlfwgt" || o.name == "savewlf" || o.name == "saveptrace" ||
               o.name == "emlog" || o.name == "emoutput" || o.name == "mcmcdots" || o.name == "alldots" ||
               o.name == "emonly") {
      return notBuilt("Option `" + o.name + "` of `mi impute mvn`");
    } else {
      return rcError("option " + o.name + " not allowed", 198);
    }
  }
  if (const auto m = checkCommon(c, d); !m.empty()) return rcError(m, 198);
  if (!c.rseed.empty() && !run(s, "set seed " + c.rseed, &err)) return err;
  const std::string rngstate = s.seed.stream().state_string();
  if (!certifyProper(s, d, &err)) return err;

  const size_t p = sp.lhs.size();
  std::vector<std::string> vars = sp.lhs;
  vars.insert(vars.end(), sp.rhs.begin(), sp.rhs.end());
  std::vector<Vec> cols;
  std::vector<char> in;
  if (!readM0(s, d, vars, sp.ifExpr, &cols, &in, &err)) return err;
  const size_t n = in.size();
  for (size_t j = 0; j < p; ++j)
    for (size_t i = 0; i < n; ++i)
      if (std::isnan(cols[j][i]) && cecon::missing_kind(cols[j][i]) != 0) in[i] = 0;
  std::vector<Vec> X(cols.begin(), cols.begin() + static_cast<long>(p)), Zc(cols.begin() + static_cast<long>(p), cols.end());
  // counts; the sample of the model: predictors nonmissing
  std::vector<Counts> cnt(p);
  std::vector<long long> sample;
  long long unimputable = 0;
  for (size_t i = 0; i < n; ++i) {
    if (!in[i]) continue;
    bool zok = true;
    for (const auto& z : Zc) zok = zok && !std::isnan(z[i]);
    bool anyMiss = false;
    for (size_t j = 0; j < p; ++j) {
      ++cnt[j].total;
      if (softMissing(X[j][i])) {
        ++cnt[j].incomplete;
        anyMiss = true;
      }
    }
    if (zok) sample.push_back(static_cast<long long>(i));
    else if (anyMiss) ++unimputable;
  }
  for (auto& k : cnt) k.complete = k.total - k.incomplete;
  if (unimputable > 0 && !c.force) return missingProduced(sp.lhs[0]);
  const std::vector<int> targets = targetsOf(d, c);
  ms.nImpute = static_cast<int>(targets.size());

  impute::Draws dr(s.seed.stream());
  impute::MvnResult res;
  int rc = 0;
  std::string msg;
  if (!impute::runMvn(ms, X, Zc, sample, dr, &res, &rc, &msg)) {
    // A data-augmentation failure after the first imputation (whose burn-in
    // runs while the chain is set up) names the imputation in progress: the
    // iterations after imputation i-1's draw produce imputation i.
    const size_t inProgress = res.values.size() + 1;
    if (msg.rfind("Iteration", 0) == 0 && inProgress >= 2 && inProgress <= targets.size()) {
      std::string ivText;
      for (size_t j = 0; j < p; ++j) ivText += (j ? " " : "") + sp.lhs[j];
      msg += "\nerror occurred during imputation of " + ivText + " on m = " + std::to_string(targets[inProgress - 1]);
    }
    return rcError(msg, rc);
  }
  std::vector<ImputedVar> outVars(p);
  std::vector<long long> nImputed(p, 0);
  for (size_t j = 0; j < p; ++j) {
    outVars[j].name = sp.lhs[j];
    std::vector<size_t> keepIdx;
    for (size_t a = 0; a < res.rows.size(); ++a)
      if (softMissing(X[j][static_cast<size_t>(res.rows[a])])) {
        keepIdx.push_back(a);
        outVars[j].rows.push_back(res.rows[a]);
      }
    for (const auto& imp : res.values) {
      Vec v;
      for (size_t a : keepIdx) v.push_back(imp[j][a]);
      outVars[j].values.push_back(std::move(v));
    }
    nImputed[j] = static_cast<long long>(keepIdx.size());
  }
  const int nUpdate = c.replace ? d.M : 0;
  if (!writeImputations(s, d, outVars, targets, c.add, c.dbl, &err)) return err;

  std::vector<std::string> names = sp.lhs, rowsB = sp.rhs;
  if (!ms.noconstant) rowsB.push_back("_cons");
  std::string ivarsText, orderText;
  for (size_t j = 0; j < p; ++j) ivarsText += (j ? " " : "") + sp.lhs[j];
  for (size_t j = 0; j < p; ++j) orderText += (j ? " " : "") + sp.lhs[static_cast<size_t>(res.order[j])];
  eval::replaceRClass(s.eval);
  s.eval.rClassCmd = "mi";
  s.eval.rValues.set("M", d.M);
  s.eval.rValues.set("M_add", c.add);
  s.eval.rValues.set("M_update", nUpdate);
  s.eval.rValues.set("k_ivars", static_cast<double>(p));
  s.eval.rValues.set("burnin", ms.burnin);
  s.eval.rValues.set("burnbetween", ms.burnbetween);
  if (ms.prior == "ridge") s.eval.rValues.set("df_prior", ms.priorDf);
  s.eval.rValues.set("N_em", static_cast<double>(res.nEm));
  s.eval.rValues.set("N_e_em", static_cast<double>(res.nEEm));
  s.eval.rValues.set("N_mis_em", static_cast<double>(res.nMisEm));
  s.eval.rValues.set("N_S_em", static_cast<double>(res.nSEm));
  s.eval.rValues.set("niter_em", res.niter);
  if (ms.prior == "uniform") s.eval.rValues.set("llobs_em", res.llobs);
  else s.eval.rValues.set("lpobs_em", res.lpobs);
  s.eval.rValues.set("converged_em", res.converged ? 1 : 0);
  s.eval.rValues.set("emonly", 0);
  s.eval.rValues.set("mcmconly", 0);
  s.eval.rValues.set("N_g", 1);
  s.eval.rStrings.set("method", "mvn");
  s.eval.rStrings.set("ivars", ivarsText);
  s.eval.rStrings.set("title", "Multivariate imputation");
  s.eval.rStrings.set("title2", "Multivariate normal regression");
  s.eval.rStrings.set("rngstate", rngstate);
  if (!c.rseed.empty()) s.eval.rStrings.set("rseed", c.rseed);
  s.eval.rStrings.set("prior", ms.prior);
  s.eval.rStrings.set("ivarsorder", orderText);
  s.eval.rStrings.set("init_mcmc", "em");
  s.eval.rStrings.set("init_em", "ac");
  Vec vN, vC, vI, vM;
  for (size_t j = 0; j < p; ++j) {
    vN.push_back(static_cast<double>(cnt[j].total));
    vC.push_back(static_cast<double>(cnt[j].complete));
    vI.push_back(static_cast<double>(cnt[j].incomplete));
    vM.push_back(static_cast<double>(nImputed[j]));
  }
  postRow(s, "N", names, vN);
  postRow(s, "N_complete", names, vC);
  postRow(s, "N_incomplete", names, vI);
  postRow(s, "N_imputed", names, vM);
  postMat(s, "Beta0", rowsB, names, res.betaEm);
  postMat(s, "Sigma0", names, names, res.sigmaEm);
  {
    std::vector<std::string> wn;
    for (const auto& v : names)
      for (const auto& r : rowsB) wn.push_back(v + ":" + r);
    for (size_t j = 0; j < p; ++j)
      for (size_t l = 0; l <= j; ++l) wn.push_back(names[l] + ":" + names[j]);
    postRow(s, "wlf_wgt", wn, res.wlf);
  }
  postMat(s, "Beta_em", rowsB, names, res.betaEm);
  postMat(s, "Sigma_em", names, names, res.sigmaEm);
  postMat(s, "Beta0_em", rowsB, names, res.beta0Em);
  postMat(s, "Sigma0_em", names, names, res.sigma0Em);
  postRow(s, "N_pat", {"c1", "c2", "c3"}, res.nPat);
  postMat(s, "_Beta_l", rowsB, names, res.betaL);
  postMat(s, "_Sigma_l", names, names, res.sigmaL);
  {
    std::vector<std::string> cn;
    for (size_t a = 0; a < res.nE.size(); ++a) cn.push_back("c" + std::to_string(a + 1));
    postRow(s, "_N_e", cn, res.nE);
  }

  ojson all = ojson::array();
  if (!nolog) {
    std::string pre = "\nPerforming EM optimization:\n";
    if (res.omitted > 0)
      pre += "note: " + std::to_string(res.omitted) + " observation" + (res.omitted > 1 ? "s" : "") +
             " omitted from EM estimation because of all imputation\n      variables missing.\n";
    pre += std::string("  observed log ") + (ms.prior == "uniform" ? "likelihood" : "posterior") + " = " +
           gfmt(ms.prior == "uniform" ? res.llobs : res.lpobs, "%10.0g") + " at iteration " +
           std::to_string(res.niter) + "\n";
    if (!res.converged) pre += "  (EM did not converge)\n";
    pre += "\nPerforming MCMC data augmentation ... ";
    all.push_back(textBlock(pre));
  }
  ImputeTable t;
  t.title = "Multivariate imputation";
  t.title2 = "Multivariate normal regression";
  t.M = d.M;
  t.added = c.add;
  t.updated = nUpdate;
  t.targets = targets;
  std::string prior = "Prior: " + ms.prior;
  if (ms.prior == "jeffreys") prior = "Prior: Jeffreys";
  if (ms.prior == "ridge") {
    std::string g = trim(gfmt(ms.priorDf, "%9.0g"));
    prior = "Prior: ridge, df=" + g;
  }
  t.header2.push_back({prior, "Iterations",
                       static_cast<double>(ms.burnin) +
                           static_cast<double>(std::max<int>(0, ms.nImpute - 1)) * ms.burnbetween});
  t.header2.push_back({"", "burn-in", static_cast<double>(ms.burnin)});
  t.header2.push_back({"", "between", static_cast<double>(ms.burnbetween)});
  for (size_t j = 0; j < p; ++j)
    t.rows.push_back({sp.lhs[j], cnt[j].complete, cnt[j].incomplete, nImputed[j], cnt[j].total});
  all.push_back(imputeTableBlock(t));
  return all.size() == 1 ? all.front() : all;
}

}  // namespace piet::handlers::mi
