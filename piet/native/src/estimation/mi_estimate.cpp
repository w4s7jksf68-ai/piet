// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// `mi estimate: <estimation command>` and `mi test`: fit the command on every
// imputation and combine the fits by Rubin's rules ([MI] mi estimate, Methods
// and formulas; Rubin 1987; Barnard and Rubin 1999; Li et al. 1991; Reiter 2007;
// Marchenko and Reiter 2009).
//
// With q_m, U_m the m-th estimates and VCE (m = 1..M):
//   q = mean q_m                            (e(b_mi))
//   W = mean U_m                            (within, e(W_mi))
//   B = sum (q_m - q)(q_m - q)' / (M - 1)   (between, e(B_mi))
//   T = W + (1 + 1/M) B                     (total, e(V_mi))
// The mean is taken as q_1 + sum (q_m - q_1)/M, so estimates that agree in
// every imputation give that value exactly and a between variance of exactly 0.
// Per coefficient: r = (1 + 1/M) B / W (RVI), the large-sample df
// (M - 1)(1 + 1/r)^2, and -- when the command posts e(df_r), the smallest one
// being the complete-data df nu_c -- the small-sample df
// 1 / (1/nu_large + 1/nu_obs), nu_obs = nu_c (nu_c + 1)(1 - g)/(nu_c + 3),
// g = (1 + 1/M) B / T. A coefficient with r = 0 has no finite large-sample df:
// its df is missing (help mi_missingdf) and its inference uses the normal.
// FMI: small sample 1 - [l(nu) W]/[l(nu_c) T], l(u) = (u+1)/(u+3); large sample
// (r + 2/(nu+3))/(r+1). RE = 1/(1 + fmi/M).
// Model test, equal FMI (the default): F = q' W^-1 q / (k (1 + r_ave)),
// r_ave = (1 + 1/M) tr(B W^-1)/k, k = rank(W), with the denominator df of
// Li et al. (1991), small-sample adjusted per Reiter (2007) or, when
// k(M-1) <= 4, (k+1) nu_1 / 2 with nu_1 the Barnard-Rubin df.
// Model test, unrestricted FMI (`ufmitest`): F = q' T^-1 q / k, k = rank(T),
// df (M - 1)(1 + 1/r_ave)^2, small-sample adjusted as Barnard-Rubin
// (Marchenko and Reiter 2009, sec. 3) with g = (1 + 1/M) tr(B T^-1)/k.
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <sstream>

#include "core/distributions.h"
#include "estimator_command_support.h"
#include "mi_internal.h"
#include "piet/datastore.h"
#include "piet/display_hardening.h"
#include "piet/dispatcher.h"
#include "piet/eval/errors.h"
#include "piet/loops.h"

namespace piet::handlers {
double chi2UpperTailIntegerDf(double df, double x);  // postestimation/likelihood_ratio_test.cpp
}  // namespace piet::handlers

namespace piet::handlers::mi {

namespace {

const double kNaN = std::numeric_limits<double>::quiet_NaN();
using Mat = std::vector<std::vector<double>>;

struct Fit {
  std::vector<std::string> names;  // e(b) column names (eq:name when there are equations)
  std::vector<double> b;
  Mat V;
  double dfr = kNaN;
  double N = kNaN;
  std::vector<std::pair<std::string, double>> scalars;
  std::vector<std::pair<std::string, std::string>> macros;
  std::vector<std::pair<std::string, eval::EvalMatrix>> mats;  // other than b, V
  std::vector<double> esample;  // e(sample) per observation, in the observations' id order
  std::vector<ojson> shown;     // the command's own output (noisily)
};

// Symmetric inverse that drops non-positive pivots (generalized inverse); rank out.
Mat ginv(const Mat& A, int* rank) {
  Mat X = e3::invsym(A);
  int r = 0;
  for (size_t i = 0; i < X.size(); ++i)
    if (X[i][i] != 0.0) ++r;
  if (rank != nullptr) *rank = r;
  return X;
}

double trace(const Mat& A) {
  double t = 0;
  for (size_t i = 0; i < A.size(); ++i) t += A[i][i];
  return t;
}

Mat mul(const Mat& A, const Mat& B) {
  const size_t n = A.size(), k = B.size(), m = B.empty() ? 0 : B[0].size();
  Mat C(n, std::vector<double>(m, 0.0));
  for (size_t i = 0; i < n; ++i)
    for (size_t p = 0; p < k; ++p)
      for (size_t j = 0; j < m; ++j) C[i][j] += A[i][p] * B[p][j];
  return C;
}

double quadForm(const std::vector<double>& q, const Mat& A) {
  double s = 0;
  for (size_t i = 0; i < q.size(); ++i)
    for (size_t j = 0; j < q.size(); ++j) s += q[i] * A[i][j] * q[j];
  return s;
}

std::vector<std::string> namesFor(SessionState& s, const std::string& kind) {
  if (auto v = s.eNameOrderFor(kind)) return *v;
  if (auto v = s.eNameMembersFor(kind)) return *v;
  std::vector<std::string> out;
  if (kind == "scalars")
    for (const auto& kv : s.eval.eScalars.items()) out.push_back(kv.first);
  else if (kind == "macros")
    for (const auto& kv : s.eval.eStrings.items()) out.push_back(kv.first);
  else
    for (const auto& kv : s.eval.eMatrices) out.push_back(kv.first);
  return out;
}

bool captureFit(SessionState& s, Fit* f, ojson* err) {
  int rc = 0;
  std::string why;
  auto b = s.eval.resolveEMatrix("b", &rc, &why);
  auto V = s.eval.resolveEMatrix("V", &rc, &why);
  if (!b || !V || b->data.empty()) {
    *err = rcError("last estimates not found", 301);
    return false;
  }
  f->names.clear();
  for (const auto& c : b->colnames) f->names.push_back(c);
  f->b = b->data[0];
  f->V = V->data;
  for (const auto& n : namesFor(s, "scalars")) {
    auto v = evalScalarExpr("e(" + n + ")", s);
    f->scalars.emplace_back(n, v ? *v : kNaN);
    if (n == "df_r" && v) f->dfr = *v;
  }
  // e(N) is read by name: a command may keep it outside its listed scalars
  if (auto v = evalScalarExpr("e(N)", s)) f->N = *v;
  for (const auto& n : namesFor(s, "macros")) {
    const std::string* v = s.eval.eStrings.find(n);
    if (v != nullptr) f->macros.emplace_back(n, *v);
  }
  for (const auto& n : namesFor(s, "matrices")) {
    if (n == "b" || n == "V") continue;
    if (auto m = s.eval.resolveEMatrix(n)) f->mats.emplace_back(n, *m);
  }
  return true;
}

// The fit's e(sample), one value per observation of the imputation in the
// observations' id order (_mi_id for the long styles, the row order for wide).
bool captureEsample(SessionState& s, bool longStyle, Fit* f, ojson* err) {
  if (!run(s, "generate byte __mi_es = e(sample)", err)) return false;
  if (longStyle && !run(s, "sort _mi_id", err)) return false;
  Datastore* ds = s.datastore();
  if (ds == nullptr || !ds->has("__mi_es") || ds->dtype("__mi_es") != "f64") {
    *err = rcError("mi estimate: e(sample) could not be read", 498);
    return false;
  }
  const double* v = ds->col("__mi_es").f64();
  f->esample.assign(v, v + ds->nRows());
  return run(s, "drop __mi_es", err);
}

struct Combined {
  int M = 0;
  std::vector<std::string> names;
  std::vector<double> q;
  Mat W, B, T;
  std::vector<double> df, rvi, fmi, re, pise;  // NaN = missing
  double dfc = kNaN;  // complete-data df (min e(df_r)); NaN = large sample
  double rviAvg = kNaN;
};

// nu for one quantity with RVI r. gamma is (1+1/M)B/T -- r/(1+r) for a scalar;
// for k components (1+1/M) tr(B T^-1)/k, which is NOT r_ave/(1+r_ave) (StataBE
// 19.5 bank dc9e76ea: e(df_r_mi) 76.77345006953051 = 3/2 nu1 with this gamma and
// nu_large from r_ave, 76.366 with r_ave/(1+r_ave), 78.82 with Marchenko and
// Reiter's nu* = (M-1)/gamma^2). r = 0 gives no finite large-sample df: missing.
double dfOf(int M, double r, double dfc, double gammaIn = std::nan("")) {
  if (!(r > 0)) return kNaN;
  const double large = (M - 1) * (1 + 1 / r) * (1 + 1 / r);
  if (!std::isfinite(large)) return kNaN;
  if (!std::isfinite(dfc)) return large;
  const double gamma = std::isfinite(gammaIn) ? gammaIn : r / (1 + r);
  const double obs = dfc * (dfc + 1) * (1 - gamma) / (dfc + 3);
  return 1.0 / (1.0 / large + 1.0 / obs);
}

Combined combine(const std::vector<Fit>& fits, bool small) {
  Combined c;
  c.M = static_cast<int>(fits.size());
  const size_t k = fits[0].b.size();
  const double M = c.M;
  c.names = fits[0].names;
  c.q = fits[0].b;
  c.W.assign(k, std::vector<double>(k, 0.0));
  c.B.assign(k, std::vector<double>(k, 0.0));
  for (const auto& f : fits)
    for (size_t i = 0; i < k; ++i) {
      c.q[i] += (f.b[i] - fits[0].b[i]) / M;
      for (size_t j = 0; j < k; ++j) c.W[i][j] += f.V[i][j] / M;
    }
  for (const auto& f : fits)
    for (size_t i = 0; i < k; ++i)
      for (size_t j = 0; j < k; ++j) c.B[i][j] += (f.b[i] - c.q[i]) * (f.b[j] - c.q[j]) / (M - 1);
  c.T = c.W;
  for (size_t i = 0; i < k; ++i)
    for (size_t j = 0; j < k; ++j) c.T[i][j] += (1 + 1 / M) * c.B[i][j];
  if (small) {
    for (const auto& f : fits)
      if (std::isfinite(f.dfr)) c.dfc = std::isfinite(c.dfc) ? std::min(c.dfc, f.dfr) : f.dfr;
  }
  auto lam = [](double u) { return (u + 1) / (u + 3); };
  for (size_t i = 0; i < k; ++i) {
    const double w = c.W[i][i], t = c.T[i][i];
    const double r = w > 0 ? (1 + 1 / M) * c.B[i][i] / w : kNaN;
    const double nu = dfOf(c.M, r, c.dfc);
    double f = kNaN;
    if (std::isfinite(nu)) {
      if (std::isfinite(c.dfc)) f = t > 0 ? 1 - lam(nu) * w / (lam(c.dfc) * t) : kNaN;
      else f = (r + 2 / (nu + 3)) / (r + 1);
    }
    c.rvi.push_back(r);
    c.df.push_back(nu);
    c.fmi.push_back(f);
    c.re.push_back(std::isfinite(f) ? 1 / (1 + f / M) : kNaN);
    c.pise.push_back(w > 0 ? (std::sqrt(t / w) - 1) * 100 : kNaN);
  }
  int rank = 0;
  const Mat Wi = ginv(c.W, &rank);
  c.rviAvg = rank > 0 ? (1 + 1 / M) * trace(mul(c.B, Wi)) / rank : kNaN;
  return c;
}

struct Wald {
  double F = kNaN, df1 = 0, df2 = kNaN, p = kNaN, rAvg = kNaN;
};

// p of F(df1, df2): the F tail, or chi2(df1) of df1*F when df2 is missing or
// past 2e17 (help mi_missingdf).
double fPvalue(SessionState& s, double F, double df1, double df2) {
  (void)s;
  if (!std::isfinite(F) || !(df1 > 0)) return kNaN;
  if (F <= 0) return 1.0;
  if (std::isfinite(df2) && df2 <= 2e17) return cecon::betai(df2 / 2.0, df1 / 2.0, df2 / (df2 + df1 * F));
  return chi2UpperTailIntegerDf(df1, df1 * F);  // df1 is a rank: an integer
}

struct Sub {
  Mat W, B, T;
  std::vector<double> q;
};

Sub subset(const Combined& c, const std::vector<size_t>& idx) {
  const size_t k = idx.size();
  Sub o;
  o.W.assign(k, std::vector<double>(k));
  o.B.assign(k, std::vector<double>(k));
  o.T.assign(k, std::vector<double>(k));
  o.q.assign(k, 0);
  const double M = c.M;
  for (size_t i = 0; i < k; ++i) {
    o.q[i] = c.q[idx[i]];
    for (size_t j = 0; j < k; ++j) {
      o.W[i][j] = c.W[idx[i]][idx[j]];
      o.B[i][j] = c.B[idx[i]][idx[j]];
      o.T[i][j] = o.W[i][j] + (1 + 1 / M) * o.B[i][j];
    }
  }
  return o;
}

// Equal-FMI test of q[idx] = 0 (Li et al. 1991; Reiter 2007 small-sample df).
Wald equalFmiTest(SessionState& s, const Combined& c, const std::vector<size_t>& idx) {
  Wald w;
  if (idx.empty()) return w;
  const Sub u = subset(c, idx);
  int rank = 0;
  const Mat Wi = ginv(u.W, &rank);
  if (rank == 0) return w;
  const double M = c.M;
  const double r = (1 + 1 / M) * trace(mul(u.B, Wi)) / rank;
  w.rAvg = r;
  w.df1 = rank;
  w.F = quadForm(u.q, Wi) / (rank * (1 + r));
  const double t = rank * (M - 1);
  double nu = kNaN;
  if (std::isfinite(c.dfc)) {
    if (t > 4) {
      // Reiter (2007), eq. 1-2 (as transcribed by mitml's .D1): a = r t/(t-2),
      // v* = nu_c (nu_c+1)/(nu_c+3), nu = 4 + 1/z. No bank cell has k(M-1) > 4:
      // this branch is not yet checked against StataBE (lane m15_S12a report).
      const double a = r * t / (t - 2);
      const double vstar = (c.dfc + 1) / (c.dfc + 3) * c.dfc;
      const double c0 = 1 / (t - 4), c1 = vstar - 2 * (1 + a), c2 = vstar - 4 * (1 + a);
      const double a2 = a * a;
      const double z = 1 / c2 + c0 * (a2 * c1 / ((1 + a) * (1 + a) * c2)) +
                       c0 * (8 * a2 * c1 / ((1 + a) * c2 * c2) + 4 * a2 / ((1 + a) * c2)) +
                       c0 * (4 * a2 / (c2 * c1) + 16 * a2 * c1 / (c2 * c2 * c2)) + c0 * (8 * a2 / (c2 * c2));
      nu = 4 + 1 / z;
    } else {
      int rt = 0;
      const double gamma = (1 + 1 / M) * trace(mul(u.B, ginv(u.T, &rt))) / rank;
      nu = (rank + 1) * dfOf(c.M, r, c.dfc, gamma) / 2;
    }
  } else if (r > 0) {
    if (t > 4) nu = 4 + (t - 4) * std::pow(1 + (1 - 2 / t) / r, 2);
    else nu = t * (1 + 1.0 / rank) * std::pow(1 + 1 / r, 2) / 2;
  }
  w.df2 = std::isfinite(nu) ? nu : kNaN;
  w.p = fPvalue(s, w.F, w.df1, w.df2);
  return w;
}

// Unrestricted-FMI test of q[idx] = 0 ([MI] mi estimate, Methods and formulas
// (5); Marchenko and Reiter 2009 for the small-sample df).
Wald unrestrictedFmiTest(SessionState& s, const Combined& c, const std::vector<size_t>& idx) {
  Wald w;
  if (idx.empty()) return w;
  const Sub u = subset(c, idx);
  int rankT = 0, rankW = 0;
  const Mat Ti = ginv(u.T, &rankT);
  const Mat Wi = ginv(u.W, &rankW);
  if (rankT == 0) return w;
  const double M = c.M;
  const double k = rankT;
  const double r = (1 + 1 / M) * trace(mul(u.B, Wi)) / k;
  const double gamma = (1 + 1 / M) * trace(mul(u.B, Ti)) / k;
  w.rAvg = r;
  w.df1 = k;
  w.F = quadForm(u.q, Ti) / k;
  w.df2 = dfOf(c.M, r, c.dfc, gamma);
  w.p = fPvalue(s, w.F, w.df1, w.df2);
  return w;
}

std::string eqOf(const std::string& n) {
  const auto p = n.find(':');
  return p == std::string::npos ? std::string() : n.substr(0, p);
}
std::string baseOf(const std::string& n) {
  const auto p = n.find(':');
  return p == std::string::npos ? n : n.substr(p + 1);
}

// The column equations of e(b) in order of first appearance.
std::vector<std::string> equations(const std::vector<std::string>& names) {
  std::vector<std::string> eqs;
  for (const auto& n : names)
    if (std::find(eqs.begin(), eqs.end(), eqOf(n)) == eqs.end()) eqs.push_back(eqOf(n));
  return eqs;
}

// The model test's coefficients: those of the command's first e(k_eq_model)
// equations (every equation of e.g. mlogit; the first when the command posts no
// e(k_eq_model)), without the constants, free parameters (/name) and omitted or
// base terms (no within variance).
std::vector<size_t> modelTerms(const Combined& c, int kEqModel) {
  const auto eqs = equations(c.names);
  const size_t use = std::min<size_t>(eqs.size(), static_cast<size_t>(std::max(kEqModel, 1)));
  std::vector<size_t> idx;
  for (size_t i = 0; i < c.names.size(); ++i) {
    const std::string eq = eqOf(c.names[i]), base = baseOf(c.names[i]);
    const auto at = std::find(eqs.begin(), eqs.end(), eq) - eqs.begin();
    if (static_cast<size_t>(at) >= use) continue;
    if (base == "_cons" || eq == "/" || (!base.empty() && base[0] == '/')) continue;
    if (!(c.W[i][i] > 0)) continue;
    idx.push_back(i);
  }
  return idx;
}

eval::EvalMatrix rowMatrix(const std::vector<std::string>& names, const std::vector<double>& v) {
  eval::EvalMatrix m;
  m.data = {v};
  m.rownames = {"r1"};
  m.colnames = names;
  return m;
}

eval::EvalMatrix squareMatrix(const std::vector<std::string>& names, const Mat& v) {
  eval::EvalMatrix m;
  m.data = v;
  m.rownames = names;
  m.colnames = names;
  return m;
}

bool postMatrix(SessionState& s, const std::string& name, eval::EvalMatrix m, ojson* err) {
  const std::string tmp = "__mi_post_" + name;
  auto& user = s.eval.matrices;
  user.erase(std::remove_if(user.begin(), user.end(), [&](const auto& p) { return p.first == tmp; }), user.end());
  m.gen = eval::nextStoreGeneration();
  user.emplace_back(tmp, std::move(m));
  return run(s, "ereturn matrix " + name + " = " + tmp, err);
}

// `ereturn scalar` stages its value for the eclass program's return; this
// command IS the eclass command, so its scalars go to the live e() directly.
bool postScalar(SessionState& s, const std::string& name, double v, ojson* err) {
  (void)err;
  s.eval.setEScalar(name, std::isfinite(v) ? v : kNaN);
  return true;
}

bool postLocal(SessionState& s, const std::string& name, const std::string& v, ojson* err) {
  if (v.empty()) return true;
  return run(s, "ereturn local " + name + " `\"" + v + "\"'", err);
}

ojson num(double v) { return std::isfinite(v) ? ojson(v) : ojson(nullptr); }

struct EstOpts {
  bool post = false, dots = false, noisily = false, small = true, ufmi = false, esampvaryok = false;
  double level = kNaN;
  std::vector<int> imputations;
};

// level(#): 10 to 99.99, else r(198) (the cilevel rule every estimation command keeps).
bool parseLevel(const std::string& arg, double* out, ojson* err) {
  const std::string a = trim(arg);
  double lv = kNaN;
  size_t pos = 0;
  try {
    lv = std::stod(a, &pos);
  } catch (...) {
    pos = 0;
  }
  if (a.empty() || pos != a.size() || std::isnan(lv)) {
    *err = rcError("option level() incorrectly specified", 198);
    return false;
  }
  if (!(lv >= 10.0 && lv <= 99.99)) {
    *err = rcError("level() must be between 10 and 99.99 inclusive", 198);
    return false;
  }
  *out = lv;
  return true;
}

// imputations(numlist): unique elements, a numlist of 2..M integers in 1..M.
bool parseImputations(const std::string& arg, int M, std::vector<int>* out, ojson* err) {
  const auto w = words(arg);
  std::set<std::string> seen;
  for (const auto& t : w)
    if (!seen.insert(t).second) {
      *err = rcError("imputations() must contain unique elements", 198);
      return false;
    }
  std::vector<std::string> el;
  if (!loops::expandNumlist(arg, &el)) {
    *err = rcError("imputations():  invalid numlist", 121);
    return false;
  }
  const std::string msg = std::string("imputations() must contain ") +
                          (M == 2 ? std::string("2") : "at least 2 and at most M=" + std::to_string(M)) +
                          " integer numbers between 1 and " + std::to_string(M);
  out->clear();
  for (const auto& e : el) {
    const double v = std::atof(e.c_str());
    if (v != std::floor(v)) {
      *err = rcError(msg, 126);
      return false;
    }
    if (v < 1 || v > M) {
      *err = rcError(msg, 125);
      return false;
    }
    out->push_back(static_cast<int>(v));
  }
  if (out->size() < 2) {
    *err = rcError(msg, 122);
    return false;
  }
  if (static_cast<int>(out->size()) > M) {
    *err = rcError(msg, 123);
    return false;
  }
  return true;
}

bool parseEstOpts(const std::string& text, int M, EstOpts* o, ojson* err) {
  // options of the `mi estimate [, options]` part
  std::string t = text;
  std::string nimp, imp;
  bool hasImp = false;
  size_t i = 0;
  while (i < t.size()) {
    while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i]))) ++i;
    if (i >= t.size()) break;
    size_t j = i;
    while (j < t.size() && !std::isspace(static_cast<unsigned char>(t[j])) && t[j] != '(') ++j;
    std::string name = lower(t.substr(i, j - i)), arg;
    bool hasArg = false;
    if (j < t.size() && t[j] == '(') {
      // the matching parenthesis: a numlist may hold its own, 1(1)3
      size_t k = j;
      int depth = 0;
      for (; k < t.size(); ++k) {
        if (t[k] == '(') ++depth;
        else if (t[k] == ')' && --depth == 0) break;
      }
      arg = t.substr(j + 1, k >= t.size() ? std::string::npos : k - j - 1);
      hasArg = true;
      j = k >= t.size() ? t.size() : k + 1;
    }
    i = j;
    if (name == "post") o->post = true;
    else if (name == "dots") o->dots = true;
    else if (abbrev(name, "noisily", 3)) o->noisily = true;
    else if (name == "nosmall") o->small = false;
    else if (abbrev(name, "ufmitest", 5)) o->ufmi = true;
    else if (name == "esampvaryok") o->esampvaryok = true;
    else if (abbrev(name, "level", 1) && hasArg) {
      if (!parseLevel(arg, &o->level, err)) return false;
    } else if (abbrev(name, "nimputations", 2) && hasArg) {
      nimp = trim(arg);
    } else if (abbrev(name, "imputations", 1) && hasArg) {
      imp = arg;
      hasImp = true;
    } else if (name == "vartable" || abbrev(name, "vartable", 4) || abbrev(name, "dftable", 3) ||
               abbrev(name, "citable", 3) || abbrev(name, "mcerror", 5) || name == "esample" ||
               name == "saving" || name == "errorok" || name == "cmdok" || name == "eform" ||
               abbrev(name, "nocitable", 5) || abbrev(name, "noheader", 6) || abbrev(name, "notable", 5) ||
               name == "nocoef" || name == "notrcoef" || abbrev(name, "nocmdlegend", 8) ||
               abbrev(name, "nolegend", 5) || name == "trace" || abbrev(name, "nowarning", 6) ||
               abbrev(name, "nomcerror", 7) || name == "nocmdnote" || name == "or" || name == "irr" ||
               name == "rrr" || name == "hr" || name == "shr" || name == "tratio") {
      *err = ojson(eval::engineError("Option `" + name + "` of `mi estimate` is not implemented in this version "
                                     "of PIET",
                                     "unsupported_option"));
      return false;
    } else {
      *err = rcError("option " + name + " not allowed", 198);
      return false;
    }
  }
  if (!nimp.empty()) {
    char* endp = nullptr;
    const long n = std::strtol(nimp.c_str(), &endp, 10);
    const std::string msg = "nimputations() must be integer number between 2 and M=" + std::to_string(M);
    if (endp == nullptr || *endp != '\0') {
      *err = rcError(msg, 7);
      return false;
    }
    if (n < 2 || n > M) {
      *err = rcError(msg, 198);
      return false;
    }
    if (hasImp) {
      *err = rcError("nimputations() and imputations() cannot be combined", 198);
      return false;
    }
    for (int m = 1; m <= n; ++m) o->imputations.push_back(m);
  } else if (hasImp) {
    if (!parseImputations(imp, M, &o->imputations, err)) return false;
  }
  if (o->noisily && o->dots) {
    *err = rcError("only one of noisily or dots is allowed", 198);
    return false;
  }
  return true;
}

// Fit `command` on imputation m of the data (a copy put in memory and taken back).
bool fitOn(SessionState& s, const Decl& d, int m, const std::string& command, bool noisily, Fit* f,
           ojson* err) {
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
  Decl w = d;
  if (d.style == "mlong" && !convertStyle(s, w, "flong", err)) return false;
  if (w.style == "wide") {
    std::vector<std::string> vars = w.ivars;
    vars.insert(vars.end(), w.pvars.begin(), w.pvars.end());
    for (const auto& v : vars)
      if (!run(s, "replace " + v + " = _" + std::to_string(m) + "_" + v, err)) return false;
    for (int i = 1; i <= w.M; ++i)
      for (const auto& v : vars)
        if (!run(s, "drop _" + std::to_string(i) + "_" + v, err)) return false;
  } else {
    if (!run(s, "keep if _mi_m == " + std::to_string(m), err) || !run(s, "sort _mi_id", err)) return false;
  }
  if (!zapChars(s, err)) return false;
  ojson out = piet::dispatch(command, s);
  if (auto fe = e3::firstError(out)) {
    *err = *fe;
    return false;
  }
  if (noisily) {
    if (out.is_array()) {
      for (const auto& b : out)
        if (b.value("type", std::string()) != "echo") f->shown.push_back(b);
    } else if (out.is_object()) {
      f->shown.push_back(out);
    }
  }
  return captureFit(s, f, err) && captureEsample(s, w.style != "wide", f, err);
}

}  // namespace

ojson miEstimate(const std::string& raw, SessionState& s) {
  Decl d;
  if (auto e = assertSet(s, &d)) return *e;
  // `[, options] : command`
  std::string before, command;
  {
    bool q = false;
    size_t at = std::string::npos;
    for (size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] == '"') q = !q;
      if (!q && raw[i] == ':') {
        at = i;
        break;
      }
    }
    if (at == std::string::npos) {
      if (trim(raw).find("using") == 0)
        return ojson(eval::engineError("`mi estimate using` is not implemented in this version of PIET",
                                       "unsupported_command"));
      return rcError("':' expected", 198);
    }
    before = trim(raw.substr(0, at));
    command = trim(raw.substr(at + 1));
  }
  if (command.empty()) return rcError("command expected after ':'", 198);
  const auto pc = splitComma(before);
  if (!trim(pc.first).empty())
    return ojson(eval::engineError("expressions with `mi estimate` are not implemented in this version of PIET",
                                   "unsupported_command"));
  EstOpts o;
  ojson err;
  if (!parseEstOpts(pc.second, d.M, &o, &err)) return err;
  if (d.M < 2) return rcError("insufficient imputations (M = " + std::to_string(d.M) + "); M >= 2 required", 2001);
  if (d.style == "flongsep")
    return ojson(eval::engineError("`mi estimate` with flongsep data is not implemented in this version of PIET",
                                   "unsupported_command"));
  std::vector<int> ms = o.imputations;
  if (ms.empty())
    for (int m = 1; m <= d.M; ++m) ms.push_back(m);
  if (ms.size() < 2) return rcError("insufficient imputations; at least 2 required", 2001);
  const std::string cmdWord = lower(words(command)[0]);
  if (!certifyProper(s, d, &err)) return err;
  std::vector<Fit> fits;
  bool esampVaries = false;
  for (int m : ms) {
    Fit f;
    if (!fitOn(s, d, m, command, o.noisily, &f, &err)) return err;
    // the estimation sample is compared with the first imputation's
    if (!fits.empty() && f.esample != fits[0].esample) {
      if (!o.esampvaryok)
        return rcError("estimation sample varies between m=" + std::to_string(ms[0]) + " and m=" +
                           std::to_string(m) + "; click here for details",
                       459);
      esampVaries = true;
    }
    fits.push_back(std::move(f));
  }
  for (const auto& f : fits)
    if (f.names != fits[0].names) return rcError("mi estimate: omitted terms vary", 498);
  const Combined c = combine(fits, o.small);
  const Fit& last = fits.back();
  std::map<std::string, double> lastScal(last.scalars.begin(), last.scalars.end());
  // the command's model test covers its first e(k_eq_model) equations
  int kEqCmd = 1;
  if (lastScal.count("k_eq_model") && std::isfinite(lastScal["k_eq_model"]))
    kEqCmd = static_cast<int>(lastScal["k_eq_model"]);
  const auto model = modelTerms(c, kEqCmd);
  const Wald w = o.ufmi ? unrestrictedFmiTest(s, c, model) : equalFmiTest(s, c, model);
  const double level = std::isfinite(o.level) ? o.level : static_cast<double>(s.level);

  // e(): the last fit's e() with its varying results withdrawn, plus the MI results
  std::vector<std::string> vvs, vvm;
  std::vector<std::pair<std::string, double>> scal;
  for (size_t i = 0; i < last.scalars.size(); ++i) {
    const auto& [n, v] = last.scalars[i];
    bool varies = false;
    for (const auto& f : fits) {
      double fv = kNaN;
      for (const auto& kv : f.scalars)
        if (kv.first == n) fv = kv.second;
      if (!(fv == v || (std::isnan(fv) && std::isnan(v)))) varies = true;
    }
    if (varies) vvs.push_back(n);
    const bool withdraw = varies || n == "df_m" || n == "rank";
    scal.emplace_back(n, withdraw ? kNaN : v);
  }
  for (const auto& [n, m] : last.mats) {
    bool varies = false;
    for (const auto& f : fits)
      for (const auto& kv : f.mats)
        if (kv.first == n && kv.second.data != m.data) varies = true;
    if (varies) vvm.push_back(n);
  }
  double nMin = kNaN, nMax = kNaN;
  for (const auto& f : fits) {
    if (!std::isfinite(f.N)) continue;
    nMin = std::isfinite(nMin) ? std::min(nMin, f.N) : f.N;
    nMax = std::isfinite(nMax) ? std::max(nMax, f.N) : f.N;
  }
  std::map<std::string, std::string> mac(last.macros.begin(), last.macros.end());
  const std::string ecmd = mac.count("cmd") ? mac["cmd"] : cmdWord;
  // df summaries over the coefficients whose df is not missing
  double dfMin = kNaN, dfMax = kNaN, dfSum = 0, fmiMax = kNaN;
  int dfN = 0;
  bool dfMissing = false;
  for (size_t i = 0; i < c.df.size(); ++i) {
    if (!(c.W[i][i] > 0)) continue;  // omitted terms carry no df
    const double v = c.df[i];
    if (!std::isfinite(v)) {
      dfMissing = true;
      continue;
    }
    dfMin = std::isfinite(dfMin) ? std::min(dfMin, v) : v;
    dfMax = std::isfinite(dfMax) ? std::max(dfMax, v) : v;
    dfSum += v;
    ++dfN;
  }
  for (double v : c.fmi)
    if (std::isfinite(v)) fmiMax = std::isfinite(fmiMax) ? std::max(fmiMax, v) : v;
  const double dfAvg = dfN > 0 ? dfSum / dfN : kNaN;
  // the version in force when mi estimate ran
  const double caller = evalScalarExpr("c(version)", s).value_or(s.callerVersion);
  // e(k_eq_model_mi): the number of column equations of e(b)
  const double kEqMi = static_cast<double>(equations(c.names).size());

  // mi estimate is an eclass command: its postings run as one.
  struct EclassScope {
    SessionState& s;
    std::optional<std::string> prev;
    explicit EclassScope(SessionState& ss) : s(ss) {
      const std::string* p = s.eval.locals.find(kClassKey);
      if (p != nullptr) prev = *p;
      s.eval.locals.set(kClassKey, "eclass");
    }
    ~EclassScope() {
      if (prev) s.eval.locals.set(kClassKey, *prev);
      else s.eval.locals.erase(kClassKey);
    }
    const char* kClassKey = " __piet_progclass";
  } eclassScope(s);
  if (!run(s, "ereturn clear", &err)) return err;
  if (o.post) {
    eval::EvalMatrix mb = rowMatrix(c.names, c.q);
    mb.rownames = {"y1"};
    eval::EvalMatrix mv = squareMatrix(c.names, c.T);
    auto& user = s.eval.matrices;
    for (const char* t : {"__mi_post_b", "__mi_post_V"})
      user.erase(std::remove_if(user.begin(), user.end(), [&](const auto& p) { return p.first == t; }), user.end());
    user.emplace_back("__mi_post_b", mb);
    user.emplace_back("__mi_post_V", mv);
    if (!run(s, "ereturn post __mi_post_b __mi_post_V", &err)) return err;
  } else {
    if (!run(s, "ereturn post", &err)) return err;
  }
  for (const auto& [n, v] : scal)
    if (!postScalar(s, n, v, &err)) return err;
  const std::vector<std::pair<std::string, double>> miScalars = {
      {"_dfnote_mi", dfMissing ? 1 : 0},
      {"mcerror_mi", 0},
      {"N_min_mi", nMin},
      {"N_max_mi", nMax},
      {"cilevel_mi", level},
      {"k_exp_mi", 0},
      {"esampvary_mi", esampVaries ? 1 : 0},
      {"M_mi", c.M},
      {"N_mi", nMin},
      {"df_c_mi", c.dfc},
      {"df_r_mi", w.df2},
      {"df_m_mi", w.df1},
      {"F_mi", w.F},
      {"rvi_avg_F_mi", w.rAvg},
      {"ufmi_mi", o.ufmi ? 1 : 0},
      {"p_mi", w.p},
      {"rvi_avg_mi", c.rviAvg},
      {"fmi_max_mi", fmiMax},
      {"df_max_mi", dfMax},
      {"df_avg_mi", dfAvg},
      {"df_min_mi", dfMin},
      {"caller_mi", caller},
      {"k_eq_model_mi", kEqMi},
      {"reparm_rc_mi", kNaN}};
  for (const auto& [n, v] : miScalars) {
    if (n == "df_c_mi" && !std::isfinite(v)) continue;
    if (!postScalar(s, n, v, &err)) return err;
  }
  std::string mlist;
  for (int m : ms) mlist += (mlist.empty() ? "" : " ") + std::to_string(m);
  std::string rcs;
  for (size_t i = 0; i < ms.size(); ++i) rcs += (rcs.empty() ? "" : " ") + std::string("0");
  std::set<std::string> dropMacros = {"cmd", "properties", "estat_cmd", "predict", "marginsok", "_estimates_name"};
  for (const auto& [n, v] : last.macros)
    if (!dropMacros.count(n) && !postLocal(s, n, v, &err)) return err;
  if (o.post) {
    if (!postLocal(s, "cmd", ecmd, &err) || !postLocal(s, "prefix", "mi estimate", &err) ||
        !postLocal(s, "properties", "b V", &err))
      return err;
  } else {
    if (!postLocal(s, "cmd", "mi estimate", &err) ||
        (mac.count("estat_cmd") && !postLocal(s, "_estat_cmd_mi", mac["estat_cmd"], &err)) ||
        (mac.count("predict") && !postLocal(s, "_predict_mi", mac["predict"], &err)) ||
        (mac.count("marginsok") && !postLocal(s, "_marginsok_mi", mac["marginsok"], &err)))
      return err;
  }
  std::string vvsText, vvmText;
  for (const auto& n : vvs) vvsText += (vvsText.empty() ? "" : " ") + n;
  for (const auto& n : vvm) vvmText += (vvmText.empty() ? "" : " ") + n;
  const std::string cmdline_mi = "mi estimate " + before + ": " + command;
  if (!postLocal(s, "cmd_mi", cmdWord, &err) || !postLocal(s, "ecmd_mi", ecmd, &err) ||
      !postLocal(s, "cmdline_mi", cmdline_mi, &err) ||
      !postLocal(s, "dfadjust_mi", std::isfinite(c.dfc) ? "Small sample" : "Large sample", &err) ||
      !postLocal(s, "m_est_mi", mlist, &err) || !postLocal(s, "m_mi", mlist, &err) ||
      !postLocal(s, "mi", "mi", &err) || !postLocal(s, "modeltest_mi", o.ufmi ? "Unrestricted FMI" : "Equal FMI", &err) ||
      !postLocal(s, "names_vvm_mi", vvmText, &err) || !postLocal(s, "names_vvs_mi", vvsText, &err) ||
      !postLocal(s, "prefix_mi", "mi estimate", &err) || !postLocal(s, "rc_mi", rcs, &err) ||
      !postLocal(s, "title_mi", "Multiple-imputation estimates", &err) ||
      !postLocal(s, "wvce_mi", mac.count("vce") ? mac["vce"] : std::string(), &err))
    return err;
  if (!postMatrix(s, "b_mi", rowMatrix(c.names, c.q), &err) ||
      !postMatrix(s, "V_mi", squareMatrix(c.names, c.T), &err) ||
      !postMatrix(s, "B_mi", squareMatrix(c.names, c.B), &err) ||
      !postMatrix(s, "W_mi", squareMatrix(c.names, c.W), &err) ||
      !postMatrix(s, "df_mi", rowMatrix(c.names, c.df), &err) ||
      !postMatrix(s, "rvi_mi", rowMatrix(c.names, c.rvi), &err) ||
      !postMatrix(s, "pise_mi", rowMatrix(c.names, c.pise), &err) ||
      !postMatrix(s, "fmi_mi", rowMatrix(c.names, c.fmi), &err) ||
      !postMatrix(s, "re_mi", rowMatrix(c.names, c.re), &err))
    return err;
  for (const auto& n : vvm) {
    eval::EvalMatrix m;
    m.data = {{kNaN}};
    m.rownames = {"r1"};
    m.colnames = {"c1"};
    if (!postMatrix(s, n, m, &err)) return err;
  }
  // each coefficient at its own df; a missing df is the normal
  const double alpha = 1 - level / 100;
  auto useT = [](double nu) { return std::isfinite(nu) && cecon::stata_t_df_ok(nu); };
  eval::replaceRClass(s.eval);
  s.eval.rStrings.set("citype", "normal");
  s.eval.rValues.set("k_eform", 1);
  {
    // r(table): b se t pvalue ll ul df crit eform
    eval::EvalMatrix t;
    t.rownames = {"b", "se", "t", "pvalue", "ll", "ul", "df", "crit", "eform"};
    t.colnames = c.names;
    t.data.assign(9, std::vector<double>(c.names.size(), kNaN));
    for (size_t i = 0; i < c.names.size(); ++i) {
      const double b = c.q[i], v = c.T[i][i], nu = c.df[i];
      const double crit = useT(nu) ? cecon::stata_invttail(nu, alpha / 2) : cecon::z_critical(alpha);
      t.data[0][i] = b;
      t.data[6][i] = nu;
      t.data[7][i] = crit;
      t.data[8][i] = 0;
      if (v > 0) {
        const double se = std::sqrt(v), z = b / se;
        t.data[1][i] = se;
        t.data[2][i] = z;
        t.data[3][i] = useT(nu) ? cecon::t_twosided_pvalue(z, nu) : std::erfc(std::fabs(z) / std::sqrt(2.0));
        t.data[4][i] = b - crit * se;
        t.data[5][i] = b + crit * se;
      }
    }
    s.eval.rMatrices.emplace_back("table", std::move(t));
  }

  // output: (dots | each imputation's own output), then the estimation block,
  // whose header the frontend draws from these fields
  std::vector<ojson> out;
  if (o.dots) {
    std::string dots(ms.size(), '.');
    out.push_back(ojson{{"type", "display"},
                        {"text", "\nImputations (" + std::to_string(ms.size()) + "):\n  " + dots + " done"}});
  }
  if (o.noisily) {
    for (size_t i = 0; i < fits.size(); ++i) {
      out.push_back(ojson{{"type", "display"},
                          {"text", "\nRunning " + ecmd + " on imputation " + std::to_string(ms[i]) + "...\n"}});
      for (const auto& b : fits[i].shown) out.push_back(b);
    }
  }
  ojson block;
  block["type"] = "estimation";
  block["estimator"] = "mi_estimate";
  block["depvar"] = mac.count("depvar") ? mac["depvar"] : std::string();
  block["level"] = level;
  {
    ojson h;
    h["title"] = "Multiple-imputation estimates";
    h["title2"] = mac.count("title") ? mac["title"] : std::string();
    h["M"] = c.M;
    h["N"] = num(nMin);
    h["rvi_avg"] = num(c.rviAvg);
    h["fmi_max"] = num(fmiMax);
    h["df_c"] = num(c.dfc);
    h["df_min"] = num(dfMin);
    h["df_avg"] = num(dfAvg);
    h["df_max"] = num(dfMax);
    h["dfnote"] = dfMissing;
    h["dfadjust"] = std::isfinite(c.dfc) ? "Small sample" : "Large sample";
    // a command that posts e(k_eq_model) 0 has no model test to show
    const bool noModel = lastScal.count("k_eq_model") && lastScal["k_eq_model"] == 0;
    h["modeltest"] = noModel ? ojson(nullptr) : ojson(o.ufmi ? "Unrestricted FMI" : "Equal FMI");
    h["F"] = num(w.F);
    h["df_m"] = w.df1;
    h["df_r"] = num(w.df2);
    h["p"] = num(w.p);
    h["vcetype"] = mac.count("vcetype") ? mac["vcetype"] : std::string();
    h["vce"] = mac.count("vce") ? mac["vce"] : std::string();
    block["mi"] = h;
  }
  ojson rows = ojson::array();
  for (size_t i = 0; i < c.names.size(); ++i) {
    ojson r;
    r["name"] = c.names[i];
    const double b = c.q[i], v = c.T[i][i];
    r["b"] = b;
    if (v > 0) {
      const double se = std::sqrt(v), t = b / se, nu = c.df[i];
      const double crit = useT(nu) ? cecon::stata_invttail(nu, alpha / 2) : cecon::z_critical(alpha);
      r["se"] = se;
      r["t"] = t;
      r["p"] = useT(nu) ? cecon::t_twosided_pvalue(t, nu) : std::erfc(std::fabs(t) / std::sqrt(2.0));
      r["ci_lo"] = b - crit * se;
      r["ci_hi"] = b + crit * se;
      r["df"] = num(nu);
    } else {
      r["se"] = nullptr;
      r["t"] = nullptr;
      r["p"] = nullptr;
      r["ci_lo"] = nullptr;
      r["ci_hi"] = nullptr;
      r["df"] = nullptr;
    }
    rows.push_back(r);
  }
  block["coeftable"] = rows;
  out.push_back(block);
  ojson a = ojson::array();
  for (auto& b : out) a.push_back(std::move(b));
  return a;
}

ojson miTest(const std::string& raw, SessionState& s) {
  const std::string* cmd = s.eval.eStrings.find("mi");
  if (cmd == nullptr || *cmd != "mi") return rcError("last mi estimates not found", 301);
  auto bmi = s.eval.resolveEMatrix("b_mi");
  auto wmi = s.eval.resolveEMatrix("W_mi");
  auto bbm = s.eval.resolveEMatrix("B_mi");
  if (!bmi || !wmi || !bbm) return rcError("last mi estimates not found", 301);
  const auto pc = splitComma(raw);
  bool nosmall = false, ufmi = false;
  {
    // `mi test coeflist [, nosmall ufmitest constant]`
    std::string t = pc.second;
    size_t i = 0;
    while (i < t.size()) {
      while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i]))) ++i;
      if (i >= t.size()) break;
      size_t j = i;
      while (j < t.size() && !std::isspace(static_cast<unsigned char>(t[j]))) ++j;
      const std::string name = lower(t.substr(i, j - i));
      i = j;
      if (name == "nosmall") nosmall = true;
      else if (abbrev(name, "ufmitest", 5)) ufmi = true;
      else if (abbrev(name, "constant", 4))
        return ojson(eval::engineError("Option `constant` of `mi test` is not implemented in this version of PIET",
                                       "unsupported_option"));
      else return rcError("option " + name + " not allowed", 198);
    }
  }
  if (trim(pc.first).empty()) return rcError("specification list required", 100);
  if (pc.first.find('=') != std::string::npos) return rcError("=exp not allowed", 101);
  std::vector<std::string> terms = words(pc.first);
  Combined c;
  c.names = bmi->colnames;
  c.q = bmi->data[0];
  c.W = wmi->data;
  c.B = bbm->data;
  c.M = static_cast<int>(evalScalarExpr("e(M_mi)", s).value_or(0));
  c.dfc = nosmall ? kNaN : evalScalarExpr("e(df_c_mi)", s).value_or(kNaN);
  std::vector<size_t> idx;
  std::vector<std::string> shown;
  for (const auto& t : terms) {
    bool found = false;
    for (size_t i = 0; i < c.names.size(); ++i)
      if (c.names[i] == t || baseOf(c.names[i]) == t) {
        idx.push_back(i);
        shown.push_back(c.names[i]);
        found = true;
        break;
      }
    if (!found) return rcError(t + " not found", 111);
  }
  const Wald w = ufmi ? unrestrictedFmiTest(s, c, idx) : equalFmiTest(s, c, idx);
  eval::replaceRClass(s.eval);
  s.eval.rValues.set("df", w.df1);
  s.eval.rValues.set("df_r", w.df2);
  s.eval.rValues.set("F", w.F);
  s.eval.rValues.set("p", w.p);
  s.eval.rValues.set("drop", 0);
  ojson block;
  block["type"] = "estimation";
  block["estimator"] = "mi_test";
  block["ufmi"] = ufmi;
  block["restrictions"] = shown;
  block["df1"] = w.df1;
  block["df2"] = num(w.df2);
  block["F"] = num(w.F);
  block["p_F"] = num(w.p);
  return block;
}

}  // namespace piet::handlers::mi
