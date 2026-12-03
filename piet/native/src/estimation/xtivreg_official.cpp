// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// xtivreg (Stata's official panel instrumental-variables command), computed in PIET.
//
// The command first hands its line to the vce prefix parser, which leaves in s()
// the prefix it was given and the line as typed after the command name; a line
// with no variable list is a replay, which needs xtivreg's own results in e()
// (r(301) "last estimates not found" otherwise; bank 57a8a183 `xtivreg ,
// zzabbrprobe`).
//
// The model y_it = Y_it g + X1_it b + mu_i + nu_it, with the endogenous Y
// instrumented by the included exogenous X1 and the excluded instruments X2, is
// estimated by one of five estimators, as Stata's xtivreg (1.9.9) and the [XT]
// xtivreg manual define them. Each is two-stage least squares on transformed data
// (`regress y X (Z)`: b = (X'Pz X)^-1 X'Pz y, the conventional variance
// rss/(N-K) (X'Pz X)^-1, the cluster-robust one (X^'X^)^-1 sum_g (X^_g'u_g)(..)'
// (X^'X^)^-1 (N-1)/(N-K) G/(G-1) on the projected regressors X^ = Pz X; vce(robust)
// clusters on the panel):
//  * fe  (within 2SLS): every variable w becomes w_it - w_i. + w.. (the panel mean
//    removed, the grand mean added back), regressed with a constant. The
//    conventional variance is rescaled by (N-K)/(N-n-K+1), the n panel means being
//    estimated; e(df_rz) is N-n-K+1 (cluster: N - k_w - n + 1, k_w counting the
//    regressors with within variation, plus one). sigma_u is the standard deviation
//    over panels of u_i = ybar_i - (Xb)bar_i, corr(u_i, Xb) their correlation with
//    the fit; R2 within is the transformed regression's, between and overall the
//    squared correlations of the fit with y (panel means; observations). The F test
//    that all u_i = 0 (Wooldridge 1990) compares the residual sums of squares of y on
//    the first-stage fits with and without the panel effects: F = (rss_r - rss_u)/rss
//    * df/(n-1), the first-stage fits being each endogenous variable's own
//    fixed-effects regression on the instruments with its panel effect included.
//    The Wald model test is taken over every coefficient, the constant included
//    (xtivreg's own test), and is labelled with the k slopes.
//  * be  (between 2SLS): one row per panel of panel means, 2SLS with a constant;
//    the variance is the regression's own times e(df_r)/(n-K) (cluster: (G-1)/(n-K)).
//  * re  (G2SLS, the default; EC2SLS with ec2sls): the variance components from
//    the within and between fits -- by default the Swamy-Arora estimators
//    sigma_e^2 = rss_w/(N-n-K+1) (unbalanced panels: N-n-k_x-1, k_x the included
//    exogenous terms, as xtivreg counts them) and sigma_u^2 = (sum_i T_i ub_i^2 -
//    (n-K) sigma_e^2)/(N - r), r = trace{(Z'PZ)^-1 Z' diag(J_Ti) Z} (balanced:
//    rmse_b^2 - sigma_e^2/T); under nosa the Baltagi-Chang ones rss_w/(N-n) and
//    (sum T_i ub_i^2 - n sigma_e^2)/N; sigma_u^2 is floored at 0. With theta_i = 1 -
//    sqrt(sigma_e^2/(T_i sigma_u^2 + sigma_e^2)) every variable becomes w - theta_i
//    w_i. and the constant 1 - theta_i; G2SLS instruments with the transformed
//    exogenous variables, EC2SLS with their within (w - w_i. + w..) and between
//    (w_i.) parts. The regression has no constant of its own: e(df_r) is its
//    e(df_r)+1, e(df_m) its e(df_m)-1.
//  * fd  (first-differenced 2SLS): D.y on D.(Y X1) with instruments D.(X1 X2), a
//    constant unless noconstant; the differences are taken within the estimation
//    sample. The coefficients are labelled D.x, but sigma_u, corr(u_i, Xb), the R2s,
//    sigma and rho use the LEVEL fit Xb = X b + _cons (the differenced coefficients
//    applied to the regressors in levels) against y in levels, on the rows of the
//    differenced sample: u_i = ybar_i - (Xb)bar_i over those rows, sigma_u their
//    standard deviation over panels, sigma_e = sqrt(rss/df_r) of the differenced fit.
//
// vce(conventional|robust|cluster clustvar), small (t and F instead of z and chi2),
// first (the first-stage regressions, drawn above the fit), level(), i(), nosa,
// ec2sls, regress (the endogenous variables instrument themselves), theta (the
// theta line), lm (fe's LM test that all u_i = 0), noconstant (fd only). vce(bootstrap)
// and vce(jackknife) are not computed here (refused as not implemented).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <numeric>
#include <regex>
#include <set>
#include <sstream>
#include <string>

#include "datamgmt/dataset_shape_support.h"  // ifInMask
#include "estimation_internal.h"
#include "estimator_command_support.h"  // e3::invsym, postBV, installEsampleMask
#include "ivreg2_native.h"              // the design machinery
#include "piet/display_hardening.h"     // evalScalarExpr
#include "piet/eval/errors.h"
#include "piet/handlers/estimation.h"
#include "piet/handlers/results.h"
#include "piet/loops.h"
#include "piet/session_state.h"
#include "piet/strutil.h"

namespace piet::handlers {

double chi2UpperTailIntegerDf(double df, double x);  // postestimation/likelihood_ratio_test.cpp

namespace {

using ojson = nlohmann::ordered_json;
using Col = std::vector<double>;
using Mat = std::vector<std::vector<double>>;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

ojson rcErr(const std::string& msg, int rc) {
  return ojson(eval::errorBlock("engine_error", msg, std::nullopt, std::nullopt, std::nullopt,
                                "r(" + std::to_string(rc) + ")"));
}
ojson notImpl(const std::string& what) {
  return est_detail::engineErrorBlockM4(
      "xtivreg: " + what + " is not implemented in this version of PIET; nothing is estimated",
      "unsupported_option");
}

// ── small dense algebra (columns are the data's variables) ──────────────────
// sum of a_i b_i in double-double (each product exact by fma)
double dotdd(const Col& a, const Col& b) {
  double hi = 0, lo = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    const double p = a[i] * b[i];
    const double e = std::fma(a[i], b[i], -p);
    const double s = hi + p;
    const double bp = s - hi;
    lo += (hi - (s - bp)) + (p - bp) + e;
    hi = s;
  }
  return hi + lo;
}
Mat crossC(const std::vector<Col>& A, const std::vector<Col>& B) {
  Mat C(A.size(), std::vector<double>(B.size(), 0.0));
  for (size_t p = 0; p < A.size(); ++p)
    for (size_t q = 0; q < B.size(); ++q) C[p][q] = dotdd(A[p], B[q]);
  return C;
}
Mat mmul(const Mat& A, const Mat& B) {
  const size_t r = A.size(), m = B.size(), c = B.empty() ? 0 : B[0].size();
  Mat C(r, std::vector<double>(c, 0.0));
  for (size_t i = 0; i < r; ++i)
    for (size_t k = 0; k < m; ++k) {
      const double a = A[i][k];
      if (a == 0) continue;
      for (size_t j = 0; j < c; ++j) C[i][j] += a * B[k][j];
    }
  return C;
}
Mat transp(const Mat& A) {
  const size_t r = A.size(), c = A.empty() ? 0 : A[0].size();
  Mat T(c, std::vector<double>(r, 0.0));
  for (size_t i = 0; i < r; ++i)
    for (size_t j = 0; j < c; ++j) T[j][i] = A[i][j];
  return T;
}
Mat scaled(Mat A, double s) {
  for (auto& r : A)
    for (auto& v : r) v *= s;
  return A;
}

// `regress y X (Z)` (two-stage least squares; Z = X is OLS), with a constant
// appended to both lists when `cons`. `cl`: the cluster of each row (nullptr:
// conventional variance only).
struct IvFit {
  bool ok = false;
  size_t k = 0;  // columns, the constant included
  std::vector<double> b;
  Mat V, Vconv;
  std::vector<char> dropped;
  double N = 0, K = 0, rss = 0, tss = 0, mss = 0, r2 = kNaN, r2a = kNaN, rmse = kNaN, F = kNaN;
  double dfm = 0, dfr = 0, G = 0;  // dfr: regress's e(df_r) (cluster: G-1)
  Col resid;
};
// The column common to the regressors and the instruments (the constant, or RE's
// 1 - theta_i) is the last of each list when `common`; it is partialled out of
// every other column first (Frisch-Waugh: P_Z = P_c + P_{Z~}), the fit is solved on
// the partialled columns, and b and the variances are mapped back
// (b_c = g_y - g'b, the inverse cross product through M^-1 = [[I,0],[-g',1]]). The
// result is the same estimator; the partialled cross products are far better
// conditioned than the raw ones (a column's mean no longer swamps its variation,
// as regress's mean-deviated cross products).
IvFit ivFitCore(const Col& y, std::vector<Col> X, std::vector<Col> Z, bool common, const Col* cl) {
  IvFit f;
  const size_t n = y.size();
  const size_t k = X.size();
  f.k = k;
  f.N = static_cast<double>(n);
  if (n == 0 || k == 0) return f;
  // partial the common column out
  Col c;
  std::vector<double> gX, gZ;
  double gy = 0, cc = 1;
  Col yt = y;
  if (common) {
    c = X.back();
    X.pop_back();
    Z.pop_back();
    cc = dotdd(c, c);
    auto part = [&](Col& v) {
      const double g = dotdd(c, v) / cc;
      for (size_t i = 0; i < n; ++i) v[i] -= g * c[i];
      return g;
    };
    gy = part(yt);
    for (auto& v : X) gX.push_back(part(v));
    for (auto& v : Z) gZ.push_back(part(v));
  }
  const size_t ks = X.size();
  const Mat ZZi = e3::invsym(crossC(Z, Z));
  const Mat ZX = crossC(Z, X);
  Mat Zy(Z.size(), std::vector<double>(1));
  for (size_t m = 0; m < Z.size(); ++m) Zy[m][0] = dotdd(Z[m], yt);
  const Mat Pi = mmul(ZZi, ZX);  // the first-stage coefficients
  Mat A = mmul(transp(ZX), Pi);
  for (size_t i = 0; i < ks; ++i)
    for (size_t j = 0; j < i; ++j) A[i][j] = A[j][i] = 0.5 * (A[i][j] + A[j][i]);
  const Mat As = ks > 0 ? e3::invsym(A) : Mat();
  const Mat bs = ks > 0 ? mmul(As, mmul(transp(Pi), Zy)) : Mat();
  f.b.assign(k, 0.0);
  f.dropped.assign(k, 0);
  size_t K = 0;
  for (size_t j = 0; j < ks; ++j) {
    f.dropped[j] = As[j][j] == 0 ? 1 : 0;
    f.b[j] = f.dropped[j] ? 0.0 : bs[j][0];
    if (!f.dropped[j]) ++K;
  }
  // the inverse cross product of the full regressor list
  Mat Ai(k, std::vector<double>(k, 0.0));
  for (size_t a = 0; a < ks; ++a)
    for (size_t b2 = 0; b2 < ks; ++b2) Ai[a][b2] = As[a][b2];
  if (common) {
    const bool cDrop = !(cc > 0);
    f.dropped[k - 1] = cDrop ? 1 : 0;
    if (!cDrop) {
      ++K;
      double bc = gy;
      for (size_t j = 0; j < ks; ++j) bc -= gX[j] * f.b[j];
      f.b[k - 1] = bc;
      std::vector<double> Ag(ks, 0.0);
      for (size_t a = 0; a < ks; ++a)
        for (size_t b2 = 0; b2 < ks; ++b2) Ag[a] += As[a][b2] * gX[b2];
      double gAg = 0;
      for (size_t a = 0; a < ks; ++a) gAg += gX[a] * Ag[a];
      for (size_t a = 0; a < ks; ++a) Ai[a][k - 1] = Ai[k - 1][a] = -Ag[a];
      Ai[k - 1][k - 1] = 1.0 / cc + gAg;
    }
  }
  f.K = static_cast<double>(K);
  f.resid.assign(n, 0.0);
  for (size_t i = 0; i < n; ++i) {
    double xb = 0;
    for (size_t j = 0; j < ks; ++j)
      if (!f.dropped[j]) xb += X[j][i] * f.b[j];
    f.resid[i] = yt[i] - xb;
  }
  f.rss = dotdd(f.resid, f.resid);
  f.Vconv = Ai;  // scaled below
  if (cl != nullptr) {
    // the scores of the projected (partialled) regressors and of the common column,
    // summed within each cluster; the sandwich mapped back through M^-1
    std::map<double, std::vector<double>> sums;
    const size_t kk = ks + (common ? 1 : 0);
    for (size_t i = 0; i < n; ++i) {
      auto& s = sums[(*cl)[i]];
      if (s.empty()) s.assign(kk, 0.0);
      for (size_t j = 0; j < ks; ++j) {
        double xh = 0;
        for (size_t m = 0; m < Z.size(); ++m) xh += Z[m][i] * Pi[m][j];
        s[j] += xh * f.resid[i];
      }
      if (common) s[ks] += c[i] * f.resid[i];
    }
    Mat Mt(kk, std::vector<double>(kk, 0.0));
    for (const auto& [g, s] : sums)
      for (size_t a = 0; a < kk; ++a)
        for (size_t b2 = 0; b2 < kk; ++b2) Mt[a][b2] += s[a] * s[b2];
    // the transformed coordinates' inverse cross product: blockdiag(As, 1/cc)
    Mat Ac(kk, std::vector<double>(kk, 0.0));
    for (size_t a = 0; a < ks; ++a)
      for (size_t b2 = 0; b2 < ks; ++b2) Ac[a][b2] = As[a][b2];
    if (common) Ac[ks][ks] = f.dropped[k - 1] ? 0.0 : 1.0 / cc;
    Mat Vc = mmul(mmul(Ac, Mt), Ac);
    if (common) {
      // M^-1 Vc M^-T, M^-1 = [[I, 0], [-g', 1]]
      Mat Mi(kk, std::vector<double>(kk, 0.0));
      for (size_t a = 0; a < kk; ++a) Mi[a][a] = 1.0;
      for (size_t a = 0; a < ks; ++a) Mi[ks][a] = -gX[a];
      Vc = mmul(mmul(Mi, Vc), transp(Mi));
    }
    f.G = static_cast<double>(sums.size());
    f.V = Vc;  // scaled by the caller of this core
  }
  return f;
}

IvFit ivFit(const Col& y, std::vector<Col> X, std::vector<Col> Z, bool cons, const Col* cl,
            bool lastCommon = false) {
  const size_t n = y.size();
  if (cons) {
    X.emplace_back(n, 1.0);
    Z.emplace_back(n, 1.0);
  }
  IvFit f = ivFitCore(y, X, Z, cons || lastCommon, cl);
  const size_t k = X.size();
  if (n == 0 || k == 0) return f;
  if (cons) {
    double my = 0;
    for (double v : y) my += v;
    my /= static_cast<double>(n);
    Col d(n);
    for (size_t i = 0; i < n; ++i) d[i] = y[i] - my;
    f.tss = dotdd(d, d);
  } else {
    f.tss = dotdd(y, y);
  }
  f.mss = f.tss - f.rss;
  const double dfrc = f.N - f.K;
  f.r2 = f.mss < 0 ? kNaN : f.mss / f.tss;
  f.r2a = std::isfinite(f.r2) ? 1 - (1 - f.r2) * (cons ? f.N - 1 : f.N) / dfrc : kNaN;
  f.rmse = std::sqrt(f.rss / dfrc);
  const Mat Vsand = f.V;  // the cluster core's sandwich (empty without clusters)
  f.Vconv = scaled(f.Vconv, f.rss / dfrc);
  f.dfm = f.K - (cons && !f.dropped[k - 1] ? 1 : 0);
  f.dfr = dfrc;
  f.V = f.Vconv;
  if (cl != nullptr) {
    const double q = (f.N - 1) / (f.N - f.K) * f.G / (f.G - 1);
    f.V = scaled(Vsand, q);
    for (size_t a = 0; a < k; ++a)
      for (size_t bb = 0; bb < a; ++bb) f.V[a][bb] = f.V[bb][a] = 0.5 * (f.V[a][bb] + f.V[bb][a]);
    f.dfr = f.G - 1;
  }
  // the model F: the Wald test of every coefficient but the constant, over df_m
  {
    std::vector<size_t> idx;
    for (size_t j = 0; j + (cons ? 1 : 0) < k; ++j)
      if (!f.dropped[j]) idx.push_back(j);
    if (!idx.empty()) {
      Mat Vs(idx.size(), std::vector<double>(idx.size()));
      for (size_t a = 0; a < idx.size(); ++a)
        for (size_t bb = 0; bb < idx.size(); ++bb) Vs[a][bb] = f.V[idx[a]][idx[bb]];
      const Mat Vi = e3::invsym(Vs);
      double W = 0, r = 0;
      for (size_t a = 0; a < idx.size(); ++a) {
        if (Vi[a][a] != 0) r += 1;
        for (size_t bb = 0; bb < idx.size(); ++bb) W += f.b[idx[a]] * Vi[a][bb] * f.b[idx[bb]];
      }
      f.F = r > 0 ? W / r : kNaN;
    }
  }
  f.ok = true;
  return f;
}

// `test`: the Wald statistic of the listed coefficients; a coefficient with no
// variance (omitted) is dropped from the test. df: the rank of the tested block.
struct WaldOut {
  double W = kNaN, df = 0;
};
WaldOut waldTest(const std::vector<double>& b, const Mat& V, const std::vector<size_t>& idxIn) {
  std::vector<size_t> idx;
  for (size_t j : idxIn)
    if (V[j][j] != 0) idx.push_back(j);
  WaldOut w;
  if (idx.empty()) return w;
  Mat Vs(idx.size(), std::vector<double>(idx.size()));
  for (size_t a = 0; a < idx.size(); ++a)
    for (size_t c = 0; c < idx.size(); ++c) Vs[a][c] = V[idx[a]][idx[c]];
  const Mat Vi = e3::invsym(Vs);
  double W = 0;
  for (size_t a = 0; a < idx.size(); ++a) {
    if (Vi[a][a] != 0) w.df += 1;
    for (size_t c = 0; c < idx.size(); ++c) W += b[idx[a]] * Vi[a][c] * b[idx[c]];
  }
  w.W = W;
  return w;
}

// Pearson correlation over the rows where both are present (`correlate`)
double corrOf(const Col& a, const Col& b) {
  double n = 0, sa = 0, sb = 0;
  for (size_t i = 0; i < a.size(); ++i)
    if (std::isfinite(a[i]) && std::isfinite(b[i])) {
      n += 1;
      sa += a[i];
      sb += b[i];
    }
  if (n < 2) return kNaN;
  const double ma = sa / n, mb = sb / n;
  double saa = 0, sbb = 0, sab = 0;
  for (size_t i = 0; i < a.size(); ++i)
    if (std::isfinite(a[i]) && std::isfinite(b[i])) {
      saa += (a[i] - ma) * (a[i] - ma);
      sbb += (b[i] - mb) * (b[i] - mb);
      sab += (a[i] - ma) * (b[i] - mb);
    }
  return sab / std::sqrt(saa * sbb);
}
// `summarize`'s r(Var) of the present values
double varOf(const Col& a) {
  double n = 0, s = 0;
  for (double v : a)
    if (std::isfinite(v)) {
      n += 1;
      s += v;
    }
  if (n < 2) return kNaN;
  const double m = s / n;
  double ss = 0;
  for (double v : a)
    if (std::isfinite(v)) ss += (v - m) * (v - m);
  return ss / (n - 1);
}
// `summarize, detail`'s percentile p of the sorted values (unweighted)
double pctile(const std::vector<double>& s, double p) {
  const size_t n = s.size();
  if (n == 0) return kNaN;
  const double P = static_cast<double>(n) * p / 100.0;
  const double i = std::floor(P);
  if (i <= 0) return s[0];
  if (i >= static_cast<double>(n)) return s[n - 1];
  const size_t ii = static_cast<size_t>(i);
  if (P == i) return (s[ii - 1] + s[ii]) / 2.0;
  return s[ii];
}

bool optIs(const std::string& key, const char* full, size_t minLen) {
  const std::string f(full);
  return key.size() >= minLen && key.size() <= f.size() && f.compare(0, key.size(), key) == 0;
}

// a typed token with a grouped operator list, `L(0/2).(k ys)` / `L.(a b)`, spelled
// one variable at a time
void spellGroups(const std::vector<std::string>& in, std::vector<std::string>& out) {
  static const std::regex grp(R"(^(.+)\.\(([^()]+)\)$)");
  for (const auto& t : in) {
    std::smatch m;
    if (std::regex_match(t, m, grp) && m[1].str().find('#') == std::string::npos) {
      std::istringstream is(m[2].str());
      for (std::string w; is >> w;) out.push_back(m[1].str() + "." + w);
    } else {
      out.push_back(t);
    }
  }
}

// a token that uses factor-variable syntax (Check4FVars' s(fvops))
bool fvToken(const std::string& t) {
  static const std::regex fv(R"((^|[#])(i|c|ib[0-9]*|ibn|ib\([a-z]+\)|i[0-9]+|i\([0-9 /]+\))\.)",
                             std::regex::icase);
  return t.find('#') != std::string::npos || std::regex_search(t, fv);
}

std::string fmtNum(double v) {
  char b[64];
  std::snprintf(b, sizeof(b), "%.17g", v);
  return b;
}

// ── the display options xtivreg's `*` hands to _get_diopts ──
// Drawn: cformat() / sformat() / pformat() (the estimates and limits, the test
// statistic, the p-value in that format), noci, nopvalues, noomitted / omitted,
// coeflegend, selegend, baselevels / allbaselevels (the factors' base levels, 0 and
// `(base)`) and their no- forms. vsquish is taken (PIET's table draws no blank line
// between term groups to squish), and the constraint-report options (xtivreg fits
// no constraint). The factor-label and table-layout options are refused as not
// implemented.
struct XtivDiopts {
  ojson flags = ojson::object();
  std::string cformat, sformat, pformat;
  std::vector<std::string> notes;
  std::set<std::string> seen;
};
// the option's name when `k` spells one of them (minimum abbreviations as
// _get_diopts declares them), "" otherwise
std::string dioptName(const std::string& k) {
  struct D {
    const char* name;
    size_t min;
  };
  static const D kD[] = {
      {"vsquish", 7},       {"noallbaselevels", 9}, {"allbaselevels", 7}, {"nobaselevels", 6},
      {"baselevels", 4},    {"nocnsreport", 6},     {"cnsreport", 4},     {"fullcnsreport", 8},
      {"noemptycells", 7},  {"emptycells", 5},      {"noomitted", 6},     {"omitted", 4},
      {"nolstretch", 10},   {"lstretch", 8},        {"coeflegend", 5},    {"selegend", 8},
      {"cformat", 7},       {"sformat", 7},         {"pformat", 7},       {"coding", 6},
      {"versus", 6},        {"compare", 7},         {"fvwrap", 6},        {"fvwrapon", 8},
      {"nofvlabel", 7},     {"fvlabel", 5},         {"noci", 4},          {"nopvalues", 4},
      {"markdown", 8},      {"citype", 6},          {"noabbrev", 8},      {"abbrev", 6}};
  for (const D& d : kD)
    if (optIs(k, d.name, d.min)) return d.name;
  return std::string();
}
// take one display option; an error block when it is refused
std::optional<ojson> takeDiopt(const std::string& name, const std::string& typed, const eval::OptValue& v,
                               XtivDiopts& d) {
  static const std::set<std::string> kArg = {"cformat", "sformat", "pformat", "fvwrap", "fvwrapon", "citype"};
  if ((kArg.count(name) != 0) == v.isBool) return rcErr("option " + typed + " not allowed", 198);
  if (!d.seen.insert(name).second) return rcErr("duplicate " + name + " option not allowed", 198);
  static const std::set<std::string> kNotDrawn = {"noemptycells", "emptycells", "nolstretch", "lstretch",
                                                  "coding",       "versus",     "compare",    "fvwrap",
                                                  "fvwrapon",     "nofvlabel",  "fvlabel",    "markdown",
                                                  "citype",       "noabbrev",   "abbrev"};
  if (kNotDrawn.count(name) != 0) return notImpl("the display option " + name + "()");
  if (name == "cformat" || name == "sformat" || name == "pformat") {
    const std::string f = est_detail::trimM4(v.strValue);
    static const std::regex reFmt(R"(^%-?0?([0-9]+)\.[0-9]+[fge]c?$)");
    std::smatch m;
    if (!std::regex_match(f, m, reFmt)) return rcErr(f + " found where numeric format expected", 7);
    const int w = std::stoi(m[1].str());
    const int maxW = name == "cformat" ? 9 : name == "sformat" ? 8 : 5;
    std::string use = f;
    if (w > maxW) {
      use = name == "cformat" ? "%9.0g" : name == "sformat" ? "%8.2f" : "%5.3f";
      d.notes.push_back("note: invalid " + name + "(), using default");
    }
    (name == "cformat" ? d.cformat : name == "sformat" ? d.sformat : d.pformat) = use;
    return std::nullopt;
  }
  d.flags[name] = true;
  return std::nullopt;
}
// _get_diopts' pairs that may not be combined
std::optional<ojson> dioptsExclusive(const XtivDiopts& d) {
  static const std::pair<const char*, const char*> kX[] = {
      {"allbaselevels", "noallbaselevels"}, {"allbaselevels", "nobaselevels"}, {"baselevels", "nobaselevels"},
      {"omitted", "noomitted"},             {"cnsreport", "fullcnsreport"},    {"coeflegend", "selegend"},
      {"noci", "nopvalues"}};
  for (const auto& [a, b] : kX)
    if (d.seen.count(a) && d.seen.count(b))
      return rcErr(std::string("options ") + a + " and " + b + " may not be combined", 198);
  return std::nullopt;
}
// the drawn block with the display options: the flags, and each row's numbers as
// text in the formats asked for
void applyDiopts(ojson& block, const XtivDiopts& d) {
  // a replay's block starts from the fit's: an earlier call's options go first
  {
    auto strip = [](ojson& ct) {
      if (!ct.is_array()) return;
      for (auto& r : ct)
        if (r.is_object())
          for (const char* k : {"b_txt", "se_txt", "ci_lo_txt", "ci_hi_txt", "t_txt", "p_txt"}) r.erase(k);
    };
    block.erase("diopts");
    if (block.contains("coeftable")) strip(block["coeftable"]);
    if (block.contains("coeftable_base")) strip(block["coeftable_base"]);
    if (block.contains("xtivreg") && block["xtivreg"].contains("first") && block["xtivreg"]["first"].is_array())
      for (auto& f : block["xtivreg"]["first"]) {
        if (f.contains("block") && f["block"].is_object()) {
          f["block"].erase("diopts");
          if (f["block"].contains("coeftable")) strip(f["block"]["coeftable"]);
        }
        if (f.contains("g2sls") && f["g2sls"].is_object() && f["g2sls"].contains("coeftable"))
          strip(f["g2sls"]["coeftable"]);
      }
  }
  if (d.flags.empty() && d.cformat.empty() && d.sformat.empty() && d.pformat.empty()) return;
  ojson fl = d.flags;
  if (!d.cformat.empty()) fl["cformat"] = d.cformat;
  if (!d.sformat.empty()) fl["sformat"] = d.sformat;
  if (!d.pformat.empty()) fl["pformat"] = d.pformat;
  auto txt = [](const std::string& fmt, const ojson& v) {
    return strutil::trim(formatNumberAsDisplayed(fmt, fmtNum(v.get<double>())));
  };
  auto rows = [&](ojson& ct) {
    if (!ct.is_array()) return;
    for (auto& r : ct) {
      if (!r.is_object()) continue;
      for (const char* k : {"b", "se", "ci_lo", "ci_hi"})
        if (!d.cformat.empty() && r.contains(k) && r[k].is_number()) r[std::string(k) + "_txt"] = txt(d.cformat, r[k]);
      if (!d.sformat.empty() && r.contains("t") && r["t"].is_number()) r["t_txt"] = txt(d.sformat, r["t"]);
      if (!d.pformat.empty() && r.contains("p") && r["p"].is_number()) r["p_txt"] = txt(d.pformat, r["p"]);
    }
  };
  block["diopts"] = fl;
  rows(block["coeftable"]);
  if (block.contains("coeftable_base")) rows(block["coeftable_base"]);
  if (block.contains("xtivreg") && block["xtivreg"].contains("first") && block["xtivreg"]["first"].is_array())
    for (auto& f : block["xtivreg"]["first"]) {
      if (f.contains("block") && f["block"].is_object()) {
        f["block"]["diopts"] = fl;
        rows(f["block"]["coeftable"]);
      }
      if (f.contains("g2sls") && f["g2sls"].is_object()) rows(f["g2sls"]["coeftable"]);
    }
  if (!d.notes.empty()) {
    ojson w = block["xtivreg"].contains("warnings") ? block["xtivreg"]["warnings"] : ojson::array();
    for (const auto& n : d.notes) w.push_back(n);
    block["xtivreg"]["warnings"] = w;
  }
}

}  // namespace

nlohmann::ordered_json runXtivreg(const eval::ParsedCommand& parsed, SessionState& session) {
  // the vce prefix parser's s(): the prefix's own options and the line after the name
  {
    static const std::string kS = "\x01s:";
    std::vector<std::string> old;
    for (const auto& kv : session.eval.rStrings.items())
      if (kv.first.compare(0, kS.size(), kS) == 0) old.push_back(kv.first);
    for (const auto& k : old) session.eval.rStrings.erase(k);
    std::string after;
    const std::string& raw = parsed.raw;
    const size_t a = raw.find_first_not_of(" \t");
    if (a != std::string::npos) {
      const size_t b = raw.find_first_of(" \t,", a);
      if (b != std::string::npos) after = raw.substr(b);
    }
    session.eval.rStrings.set(kS + "before",
                              "xtivreg, panel unparfirsteq equal unequalfirsteq noeqlist mark(I) "
                              "jkopts(eclass)");
    session.eval.rStrings.set(kS + "after", after);
  }
  std::string cmdRest;  // the line after the command word (e(cmdline))
  {
    const std::string& raw = session.leafCmdExpanded.empty() ? parsed.raw : session.leafCmdExpanded;
    size_t k = raw.find_first_not_of(" \t");
    k = k == std::string::npos ? k : raw.find_first_of(" \t,", k);
    k = k == std::string::npos ? k : raw.find_first_not_of(" \t", k);
    if (k != std::string::npos) cmdRest = raw.substr(k);
  }
  // options
  bool oFirst = false, oNosa = false, oRe = false, oFe = false, oFd = false, oBe = false, oRegress = false,
       oTheta = false, oNocons = false, oEc2 = false, oSmall = false, oLm = false;
  std::string oI, oVce, oLevel;
  bool vceGiven = false;
  XtivDiopts dio;
  for (const auto& [kIn, v] : parsed.opts) {
    const std::string k = strutil::lower(kIn);
    const bool flag = v.isBool;
    auto need = [&](bool isFlag) { return isFlag == flag; };
    if (k == "first" && need(true)) oFirst = true;
    else if (k == "nosa" && need(true)) oNosa = true;
    else if (k == "i" && need(false)) oI = est_detail::trimM4(v.strValue);
    else if (k == "re" && need(true)) oRe = true;
    else if (k == "fe" && need(true)) oFe = true;
    else if (k == "fd" && need(true)) oFd = true;
    else if (k == "be" && need(true)) oBe = true;
    else if (optIs(k, "regress", 3) && need(true)) oRegress = true;
    else if (optIs(k, "theta", 2) && need(true)) oTheta = true;
    else if (optIs(k, "noconstant", 3) && need(true)) oNocons = true;
    else if (optIs(k, "ec2sls", 3) && need(true)) oEc2 = true;
    else if (optIs(k, "small", 2) && need(true)) oSmall = true;
    else if (k == "lm" && need(true)) oLm = true;
    else if (optIs(k, "level", 1) && need(false)) oLevel = est_detail::trimM4(v.strValue);
    else if (k == "vce" && need(false)) {
      oVce = est_detail::trimM4(v.strValue);
      vceGiven = true;
    } else if (const std::string dn = dioptName(k); !dn.empty()) {
      if (auto er = takeDiopt(dn, kIn, v, dio)) return *er;
    } else if (parsed.varlist.empty()) {
      // a replay takes level() and the display options only; checked after the
      // replay rule below
    } else {
      return rcErr("option " + kIn + " not allowed", 198);
    }
  }
  // a replay: xtivreg's own results must be the active ones
  if (parsed.varlist.empty()) {
    if (session.eval.eStrings.get("cmd") != "xtivreg") return rcErr("last estimates not found", 301);
    for (const auto& [kIn, v] : parsed.opts) {
      const std::string k = strutil::lower(kIn);
      if (!(optIs(k, "level", 1) && !v.isBool) && dioptName(k).empty())
        return rcErr("option " + kIn + " not allowed", 198);
    }
    if (auto er = dioptsExclusive(dio)) return *er;
    if (!session.lastEstBlock.has_value()) return rcErr("last estimates not found", 301);
    ojson blk = *session.lastEstBlock;
    double lev = blk.value("level", static_cast<double>(session.level));
    if (!oLevel.empty()) {
      char* e = nullptr;
      const double L = std::strtod(oLevel.c_str(), &e);
      if (e == oLevel.c_str() || *e != '\0' || !(L >= 10 && L <= 99.99))
        return rcErr("level() must be between 10 and 99.99 inclusive", 198);
      lev = L;
    }
    blk["level"] = lev;
    const bool small = blk.contains("df_r") && blk["df_r"].is_number();
    const double dfr = small ? blk["df_r"].get<double>() : kNaN;
    est_detail::limitsAtLevelM4(blk["coeftable"], lev, small, dfr);
    // a replay draws the fit's header and table only (xtivreg's Disp programs): no
    // first-stage regressions, no notes of the fit
    if (blk.contains("xtivreg") && blk["xtivreg"].is_object()) {
      blk["xtivreg"].erase("first");
      blk["xtivreg"].erase("warnings");
    }
    applyDiopts(blk, dio);
    return blk;
  }
  if (auto er = dioptsExclusive(dio)) return *er;
  // vce(bootstrap) / vce(jackknife): the prefix's run of xtivreg
  {
    const std::string w = strutil::lower(oVce.substr(0, oVce.find_first_of(" \t,")));
    if (w.size() >= 4 && (std::string("bootstrap").rfind(w, 0) == 0 || std::string("jackknife").rfind(w, 0) == 0))
      return notImpl("vce(" + w + ")");
  }
  // weights: xtivreg's syntax takes none
  if (parsed.weightType.has_value()) return rcErr("weights not allowed", 101);

  // the variable list: depvar [varlist1] (varlist2 = varlist_iv) [varlist1]
  std::vector<std::string> lhsT, exogT, endT, exog1T;
  bool haveParen = false;
  {
    std::string joined;
    for (const auto& t : parsed.varlist) joined += (joined.empty() ? "" : " ") + t;
    // the blocks: a '(' that starts a word opens one
    int depth = 0, blocks = 0;
    std::string outside, inside;
    std::vector<std::string> outsideParts;
    for (size_t i = 0; i < joined.size(); ++i) {
      const char ch = joined[i];
      const bool wordStart = i == 0 || joined[i - 1] == ' ';
      if (depth == 0 && ch == '(' && wordStart) {
        ++blocks;
        if (blocks > 1) {
          return rcErr("syntax is \"(all instrumented variables = instrument variables)\"", 198);
        }
        depth = 1;
        outside += " ";
        continue;
      }
      if (depth > 0) {
        if (ch == '(') ++depth;
        if (ch == ')') {
          --depth;
          if (depth == 0) {
            outside += " ";
            continue;
          }
        }
        inside += ch;
        continue;
      }
      outside += ch;
    }
    if (depth != 0) return rcErr("syntax is \"(all instrumented variables = instrument variables)\"", 198);
    // a word-internal operator list, `L(0/1).x` / `L.(a b)`, is one token
    auto words = [](const std::string& s) {
      std::vector<std::string> out;
      std::string cur;
      int d = 0;
      for (char ch : s) {
        if (ch == '(') ++d;
        if (ch == ')') --d;
        if ((ch == ' ' || ch == '\t') && d == 0) {
          if (!cur.empty()) out.push_back(cur);
          cur.clear();
        } else {
          cur += ch;
        }
      }
      if (!cur.empty()) out.push_back(cur);
      return out;
    };
    std::vector<std::string> outW = words(outside);
    if (outW.empty()) return rcErr("varlist required", 100);
    lhsT.push_back(outW[0]);
    exogT.assign(outW.begin() + 1, outW.end());
    if (blocks == 1) {
      haveParen = true;
      const size_t eq = inside.find('=');
      if (eq == std::string::npos)
        return rcErr("syntax is \"(all instrumented variables = instrument variables)\"\n"
                     "the equal sign \"=\" is required",
                     198);
      endT = words(inside.substr(0, eq));
      exog1T = words(inside.substr(eq + 1));
    }
  }
  (void)haveParen;

  // the panel and time variables (_xt)
  const bool wantFd = oFd;
  std::string id = oI, tvar;
  if (!session.panelvar.has_value() && oI.empty()) {
    return rcErr(wantFd ? "must specify panelvar and timevar; use xtset" : "must specify panelvar; use xtset", 459);
  }
  if (id.empty()) id = *session.panelvar;
  if (session.timevar.has_value()) tvar = *session.timevar;
  if (wantFd && tvar.empty()) return rcErr("must specify timevar; use xtset", 459);
  std::vector<ojson> pre;  // blocks drawn ahead of the fit
  Datastore* ds = session.datastore();
  if (ds == nullptr) return rcErr("no variables defined", 111);
  if (!oI.empty()) {
    if (!ds->has(oI)) return rcErr("variable " + oI + " not found", 111);
    if (session.panelvar.has_value() && *session.panelvar != oI) {
      ojson d;
      d["type"] = "display";
      d["text"] = "warning: existing panel variable is not " + oI;
      pre.push_back(d);
    }
  }

  // vce(): conventional | robust | cluster clustvar (siclust 0 / 2 / 1)
  int siclust = 0;
  std::string clustvar, tvce = "conventional";
  {
    std::istringstream is(oVce);
    std::vector<std::string> w;
    for (std::string s; is >> s;) w.push_back(s);
    if (oVce == "conventional") w.clear();
    if (!w.empty()) {
      const std::string w1 = strutil::lower(w[0]);
      const bool isConv = optIs(w1, "conventional", 12), isRob = optIs(w1, "robust", 1),
                 isClu = optIs(w1, "cluster", 2);
      if (!isConv && !isRob && !isClu) return rcErr("vcetype " + w[0] + " not allowed", 198);
      if (w.size() == 1) {
        if (!isRob) return rcErr("invalid vce() option", 198);
        siclust = 2;
        tvce = "robust";
      } else if (w.size() == 2) {
        if (!isClu) return rcErr("option " + w[0] + " not allowed", 198);
        std::vector<std::string> cv;
        ojson err;
        if (!e3::expandVars(w[1], session, &cv, &err)) return err;
        if (cv.size() != 1) return rcErr("too many variables specified", 103);
        clustvar = cv[0];
        siclust = 1;
        tvce = "cluster";
      } else {
        return rcErr("invalid vce() option", 198);
      }
    }
  }
  (void)vceGiven;
  // the if/in rows (evaluated by a dispatched `generate`, which reloads the frame:
  // the column pointers are read after it)
  std::vector<char> mask;
  if (auto e = dataset_shape_detail::ifInMask(session, parsed, &mask)) return *e;
  ds = session.datastore();
  if (ds == nullptr) return rcErr("no variables defined", 111);
  const double* idCol = est_detail::f64ColumnM4(session, id);
  if (idCol == nullptr) return rcErr("variable " + id + " not found", 111);
  const double* tCol = tvar.empty() ? nullptr : est_detail::f64ColumnM4(session, tvar);
  const double* clCol = clustvar.empty() ? nullptr : est_detail::f64ColumnM4(session, clustvar);
  if (!clustvar.empty() && clCol == nullptr) return notImpl("a string cluster variable");
  const int64_t nData = ds->nRows();
  // panels nested within clusters, over the whole dataset (_xtreg_chk_cl2)
  if (siclust == 1 && clustvar != id) {
    std::map<double, double> seen;
    for (int64_t r = 0; r < nData; ++r) {
      const double c = clCol[r], p = idCol[r];
      auto it = seen.find(p);
      if (it == seen.end()) seen.emplace(p, c);
      else if (!((std::isnan(it->second) && std::isnan(c)) || it->second == c))
        return rcErr("panels are not nested within clusters", 498);
    }
  }

  // the estimation sample: if/in, every variable present, the panel and time present
  std::vector<int64_t> cand;
  for (int64_t r = 0; r < nData; ++r)
    if (mask[static_cast<size_t>(r)] && !std::isnan(idCol[r]) && (tCol == nullptr || !std::isnan(tCol[r])))
      cand.push_back(r);
  // expand the lists (wildcards and ranges by the varlist expander, operator groups
  // spelled out, then fvexpand)
  auto prepare = [&](const std::vector<std::string>& toks, std::vector<std::string>& out,
                     ojson* err) -> bool {
    std::vector<std::string> sp;
    spellGroups(toks, sp);
    for (const auto& t : sp) {
      if (t.find_first_of("*?~") != std::string::npos ||
          (t.find('-') != std::string::npos && t.find_first_of(".#()") == std::string::npos)) {
        loops::VarlistExpandResult ex = loops::expandVarlist(t, session);
        if (ex.isError) {
          *err = rcErr("variable " + t + " not found", 111);
          return false;
        }
        for (const auto& x : ex.tokens) out.push_back(x);
      } else {
        out.push_back(t);
      }
    }
    return true;
  };
  std::vector<std::string> lhsP, exogP, endP, exog1P;
  {
    ojson err;
    if (!prepare(lhsT, lhsP, &err) || !prepare(exogT, exogP, &err) || !prepare(endT, endP, &err) ||
        !prepare(exog1T, exog1P, &err))
      return err;
  }
  // a name that is not a variable
  for (const auto* l : {&lhsP, &exogP, &endP, &exog1P})
    for (const auto& t : *l) {
      static const std::regex plain(R"(^[A-Za-z_][A-Za-z0-9_]*$)");
      if (std::regex_match(t, plain) && !ds->has(t)) {
        std::vector<std::string> one;
        ojson err;
        if (!e3::expandVars(t, session, &one, &err)) return err;
      }
    }
  bool sfvops = false;
  for (const auto* l : {&exogP, &exog1P})
    for (const auto& t : *l)
      if (fvToken(t)) sfvops = true;
  for (const auto& t : lhsP)
    if (fvToken(t)) return rcErr("depvar may not be a factor variable", 198);
  for (const auto& t : endP)
    if (fvToken(t)) return rcErr("depvar may not be a factor variable", 198);
  if (wantFd && sfvops) return rcErr("factor variables not allowed with first-differenced model", 198);

  auto expandAll = [&](const std::vector<int64_t>& rows, std::vector<std::string>& lhs, std::vector<std::string>& ex,
                       std::vector<std::string>& en, std::vector<std::string>& ex1) -> std::optional<ojson> {
    lhs.clear();
    ex.clear();
    en.clear();
    ex1.clear();
    const std::pair<const std::vector<std::string>*, std::vector<std::string>*> lists[] = {
        {&lhsP, &lhs}, {&exogP, &ex}, {&endP, &en}, {&exog1P, &ex1}};
    for (const auto& [src, dst] : lists) {
      std::string msg;
      int rc = 0;
      const int code = ivDesignExpand(session, rows, *src, *dst, &msg, &rc);
      if (code == 2) return rcErr(msg, rc);
      if (code != 0) return notImpl(msg);
    }
    for (const auto* l : {&lhs, &ex, &en, &ex1})
      for (const auto& t : *l)
        if (ivDesignHasString(session, t)) return notImpl("a string variable in the variable list");
    return std::nullopt;
  };
  std::vector<std::string> lhsE, exogE, endE, exog1E;
  if (auto e = expandAll(cand, lhsE, exogE, endE, exog1E)) return *e;
  if (lhsE.size() != 1) return rcErr("too many variables specified", 103);
  // markout: a row with any of them missing leaves the sample
  std::vector<int64_t> rows;
  {
    std::vector<char> keep(cand.size(), 1);
    for (const auto* l : {&lhsE, &exogE, &exog1E, &endE})
      for (const auto& t : *l) {
        Col v;
        if (!ivDesignColumn(session, cand, t, v)) return notImpl("the term `" + t + "`");
        for (size_t i = 0; i < cand.size(); ++i)
          if (std::isnan(v[i])) keep[i] = 0;
      }
    for (size_t i = 0; i < cand.size(); ++i)
      if (keep[i] && (clCol == nullptr || !std::isnan(clCol[cand[i]]))) rows.push_back(cand[i]);
  }
  // the factor levels of the final sample
  if (sfvops && !rows.empty())
    if (auto e = expandAll(rows, lhsE, exogE, endE, exog1E)) return *e;
  // _rmcoll: the included exogenous terms (with a constant), the instruments
  {
    bool bad = false;
    for (auto* l : {&exogE, &exog1E}) {
      const std::vector<size_t> hit = ivDesignCollinear(session, rows, *l, true, &bad);
      if (bad) return notImpl("a regressor or instrument that cannot be read over the sample");
      for (size_t j : hit) (*l)[j] = ivDesignMarkOmitted((*l)[j]);
    }
  }
  const std::string lhs = lhsE[0];
  for (const auto& x : exog1E)
    if (x == lhs) return rcErr(lhs + " specified as both dependent variable and instrument", 198);
  if (rows.empty()) return rcErr("no observations", 2000);
  {
    std::set<double> ids;
    for (int64_t r : rows) ids.insert(idCol[r]);
    if (ids.size() == rows.size())
      return rcErr("the sample specifies cross-sectional data\n"
                   "xtivreg is not designed for cross-sectional data\n"
                   "use ivregress with cross-sectional data",
                   498);
  }
  // the excluded instruments: the instrument list less the included exogenous terms
  std::vector<std::string> inst;
  for (const auto& x : exog1E)
    if (std::find(exogE.begin(), exogE.end(), x) == exogE.end()) inst.push_back(x);
  if (endE.size() > inst.size())
    return rcErr("equation not identified; must have at least as many instruments not in\n"
                 "the regression as there are instrumented variables",
                 481);
  // the model
  std::string model = "re";
  {
    const int nm = (oRe ? 1 : 0) + (oFe ? 1 : 0) + (oBe ? 1 : 0) + (oFd ? 1 : 0);
    if (nm > 1) return rcErr("only one model may be specified ", 198);
    if (oFe) model = "fe";
    if (oBe) model = "be";
    if (oFd) model = "fd";
  }
  if (oFirst && oRegress) return rcErr("options first and regress may not be specified together", 198);
  if (model != "fd" && oNocons) return rcErr("option noconstant invalid in " + model + " model", 198);
  if (model != "re" && oEc2) return rcErr("option ec2sls may not be specified with " + model, 198);
  if (model != "re" && oNosa) return rcErr("option nosa may not be specified with " + model, 198);
  if (model != "re" && oTheta) return rcErr("option theta may not be specified with " + model, 198);
  if (endE.empty()) return rcErr("no endogenous variables specified", 198);
  if (oRegress) inst = endE;
  // level()
  double level = static_cast<double>(session.level);
  if (!oLevel.empty()) {
    char* e = nullptr;
    const double L = std::strtod(oLevel.c_str(), &e);
    if (e == oLevel.c_str() || *e != '\0' || !(L >= 10 && L <= 99.99))
      return rcErr("level() must be between 10 and 99.99 inclusive", 198);
    level = L;
  }
  // bootstrap/jackknife handled above; display options are not drawn here
  const size_t nExogWords = exogE.size();  // xtivreg's k: the included exogenous terms

  // ── the kept data, sorted by panel and time ──
  std::stable_sort(rows.begin(), rows.end(), [&](int64_t a, int64_t b) {
    if (idCol[a] != idCol[b]) return idCol[a] < idCol[b];
    if (tCol != nullptr && tCol[a] != tCol[b]) return tCol[a] < tCol[b];
    return false;
  });
  const size_t n = rows.size();
  auto colOf = [&](const std::string& t, Col& v) -> bool {
    if (ivDesignOmitted(t)) {
      v.assign(n, 0.0);
      return true;
    }
    return ivDesignColumn(session, rows, t, v);
  };
  Col y;
  if (!colOf(lhs, y)) return notImpl("the term `" + lhs + "`");
  std::vector<Col> En(endE.size()), Ex(exogE.size()), In(inst.size());
  for (size_t j = 0; j < endE.size(); ++j)
    if (!colOf(endE[j], En[j])) return notImpl("the term `" + endE[j] + "`");
  for (size_t j = 0; j < exogE.size(); ++j)
    if (!colOf(exogE[j], Ex[j])) return notImpl("the term `" + exogE[j] + "`");
  for (size_t j = 0; j < inst.size(); ++j)
    if (!colOf(inst[j], In[j])) return notImpl("the term `" + inst[j] + "`");
  Col pid(n), tt(n, kNaN), clv(n, kNaN);
  for (size_t i = 0; i < n; ++i) {
    pid[i] = idCol[rows[i]];
    if (tCol != nullptr) tt[i] = tCol[rows[i]];
    if (clCol != nullptr) clv[i] = clCol[rows[i]];
  }
  // panels: [start, end) of each, in order
  std::vector<std::pair<size_t, size_t>> pan;
  for (size_t i = 0; i < n;) {
    size_t j = i;
    while (j < n && pid[j] == pid[i]) ++j;
    pan.emplace_back(i, j);
    i = j;
  }
  std::vector<size_t> panOf(n);
  for (size_t g = 0; g < pan.size(); ++g)
    for (size_t i = pan[g].first; i < pan[g].second; ++i) panOf[i] = g;
  // group statistics (fd: each panel's observations after its first, panels with two or more)
  double ng = 0, tiMin = kNaN, tiMax = kNaN, tiSum = 0;
  for (const auto& [a, b] : pan) {
    const double T = static_cast<double>(b - a) - (model == "fd" ? 1 : 0);
    if (T < 1) continue;
    ng += 1;
    tiSum += T;
    tiMin = std::isnan(tiMin) ? T : std::min(tiMin, T);
    tiMax = std::isnan(tiMax) ? T : std::max(tiMax, T);
  }
  const double tiAvg = tiSum / ng;
  const bool Tcon = tiMin == tiMax;
  const double N0 = static_cast<double>(n);
  const double G0 = static_cast<double>(pan.size());

  auto tailF = [&session](double d1, double d2, double x) {
    if (!std::isfinite(x)) return kNaN;
    const auto v = evalScalarExpr("Ftail(" + fmtNum(d1) + "," + fmtNum(d2) + "," + fmtNum(x) + ")", session);
    return v.has_value() ? *v : kNaN;
  };
  auto tailChi2 = [](double df, double x) {
    if (!std::isfinite(x) || !(df > 0)) return kNaN;
    return chi2UpperTailIntegerDf(df, x);
  };
  // panel means of a column (over the kept rows), broadcast to every row
  auto pmean = [&](const Col& v) {
    Col m(n);
    for (const auto& [a, b] : pan) {
      double s = 0;
      for (size_t i = a; i < b; ++i) s += v[i];
      const double mu = s / static_cast<double>(b - a);
      for (size_t i = a; i < b; ++i) m[i] = mu;
    }
    return m;
  };
  auto gmean = [&](const Col& v) {
    double s = 0;
    for (double x : v) s += x;
    return s / static_cast<double>(v.size());
  };
  auto dmean = [&](const Col& v) {  // w - w_i. + w..
    const Col m = pmean(v);
    const double g = gmean(v);
    Col o(n);
    for (size_t i = 0; i < n; ++i) o[i] = v[i] - m[i] + g;
    return o;
  };
  auto clusterOf = [&](const std::vector<size_t>* sel) -> Col {
    // the clustering variable over the rows: clustvar, or the panel (vce(robust))
    Col c;
    const Col& src = siclust == 1 ? clv : pid;
    if (sel == nullptr) return src;
    for (size_t i : *sel) c.push_back(src[i]);
    return c;
  };
  // the names of the posted coefficients
  std::vector<std::string> names = endE;
  for (const auto& x : exogE) names.push_back(x);
  const size_t kAll = names.size();

  // ── first-stage regressions (drawn above the fit) ──
  ojson firstBlocks = ojson::array();
  std::string tmpVar;
  struct TmpGuard {
    SessionState& s;
    std::string v;
    ~TmpGuard() {
      if (v.empty()) return;
      try {
        SessionState::TempDropScope td(s);
        (void)piet::dispatch("capture drop " + v, s);
      } catch (...) {
      }
    }
  } tmpGuard{session, ""};
  auto liveList = [&](const std::vector<std::string>& v) {
    std::string s;
    for (const auto& x : v)
      if (!ivDesignOmitted(x)) s += " " + x;
    return s;
  };
  auto runFirst = [&](const std::string& title, const std::string& line) -> std::optional<ojson> {
    ojson out = piet::dispatch(line, session);
    ojson est;
    auto scan = [&](const ojson& b) {
      if (!b.is_object()) return;
      const std::string ty = b.value("type", std::string());
      if (ty == "error" && est.is_null()) est = b;
      if (ty == "estimation") est = b;
    };
    if (out.is_array())
      for (const auto& b : out) scan(b);
    else
      scan(out);
    if (est.is_object() && est.value("type", std::string()) == "error") return est;
    ojson f;
    f["title"] = title;
    f["block"] = est;
    firstBlocks.push_back(f);
    return std::nullopt;
  };
  const std::string levOpt = oLevel.empty() ? "" : " level(" + oLevel + ")";
  if (oFirst && model == "be" && siclust == 1)
    return rcErr("option first and model between may not be specified together with vce cluster", 198);
  if (oFirst && model == "be" && siclust == 2)
    return rcErr("option first and model between may not be specified together with vce robust", 198);
  // fe / be / fd: the first stages are the commands xtivreg runs (xtreg, fe; xtreg,
  // be; regress on the differences) over the kept rows, run after the fit below (they
  // write a temporary flag and replace e(); the frame they reload is read no more)
  auto runFirstStages = [&]() -> std::optional<ojson> {
    if (!(oFirst && (model == "fe" || model == "be" || model == "fd"))) return std::nullopt;
    // the kept rows (fd: those whose previous period is kept too) as a temporary flag
    Col flag(static_cast<size_t>(nData), 0.0);
    for (size_t i = 0; i < n; ++i) {
      bool ok = true;
      if (model == "fd") ok = i > 0 && pid[i - 1] == pid[i] && tt[i] - tt[i - 1] == (session.delta.value_or(1.0));
      if (ok) flag[static_cast<size_t>(rows[i])] = 1.0;
    }
    tmpVar = "__xtiv_s";
    for (int s = 0; session.datastore() != nullptr && session.datastore()->has(tmpVar); ++s)
      tmpVar = "__xtiv_s" + std::to_string(s);
    ojson err;
    if (!e3::writeColumn(session, tmpVar, flag, &err)) return err;
    tmpGuard.v = tmpVar;
    const std::string rhs = liveList(exogE) + liveList(inst);
    std::string vce2 = siclust == 0 ? "" : " vce(" + oVce + ")";
    for (const auto& e : endE) {
      if (model == "fe") {
        if (auto er = runFirst("First-stage within regression",
                               "xtreg " + e + rhs + " if " + tmpVar + ", fe" + vce2 + levOpt))
          return *er;
      } else if (model == "be") {
        if (auto er = runFirst("First-stage between regression", "xtreg " + e + rhs + " if " + tmpVar + ", be" + levOpt))
          return *er;
      } else {
        std::string drhs;
        for (const auto* l : {&exogE, &inst})
          for (const auto& x : *l)
            if (!ivDesignOmitted(x)) drhs += " D." + x;
        std::string vo = siclust == 1 ? " vce(cluster " + clustvar + ")" : siclust == 2 ? " vce(robust)" : "";
        if (auto er = runFirst("First-stage first-differenced regression",
                               "regress D." + e + drhs + " if " + tmpVar + "," + (oNocons ? " noconstant" : "") + vo +
                                   levOpt))
          return *er;
      }
    }
    // the flag leaves before e(sample) is installed
    {
      SessionState::TempDropScope td(session);
      (void)piet::dispatch("capture drop " + tmpVar, session);
      tmpGuard.v.clear();
    }
    return std::nullopt;
  };

  // ── the fit ──
  ojson xt;  // what the app draws
  std::vector<double> b;
  Mat V, Vmb;
  bool haveVmb = false;
  std::vector<std::string> cnames;  // e(b)'s columns
  std::string depvarE = lhs, tableDep = lhs;
  std::map<std::string, double> sc;            // e() scalars
  std::vector<std::string> scHidden;           // hidden e() scalars
  std::vector<std::pair<std::string, std::string>> mac;  // e() macros
  double dfrTable = kNaN;                      // the table's t df (small)
  std::vector<char> esample(static_cast<size_t>(nData), 0);
  for (int64_t r : rows) esample[static_cast<size_t>(r)] = 1;
  double nClustPosted = ng;
  // N_clust under cluster: the clusters among the rows used
  auto clustersAmong = [&](const std::vector<size_t>& sel) {
    std::set<double> s;
    for (size_t i : sel) s.insert(clv[i]);
    return static_cast<double>(s.size());
  };
  std::vector<size_t> allIdx(n);
  std::iota(allIdx.begin(), allIdx.end(), 0);
  const Col clAll = clusterOf(nullptr);
  const Col* clp = siclust > 0 ? &clAll : nullptr;

  // the within (fe) regression, also the first step of re
  struct WithinOut {
    IvFit f;
    double dfr = 0, F = kNaN, dfm = 0, kreg = 0;
  };
  auto within = [&]() {
    WithinOut w;
    Col yt = dmean(y);
    std::vector<Col> X, Z;
    double kuno = 0, kdos = 0;
    for (const auto& c : En) {
      X.push_back(dmean(c));
      if (varOf(X.back()) > 0) kdos += 1;
    }
    for (const auto& c : Ex) {
      X.push_back(dmean(c));
      Z.push_back(X.back());
      if (varOf(X.back()) > 0) kuno += 1;
    }
    for (const auto& c : In) Z.push_back(dmean(c));
    w.f = ivFit(yt, X, Z, true, clp);
    w.kreg = kuno + kdos + 1;
    if (siclust == 0) {
      const double s = w.f.dfr / (w.f.dfr - ng + 1);
      w.f.V = scaled(w.f.V, s);
      w.F = (w.f.dfr - ng + 1) / w.f.dfr * w.f.F;
      w.dfm = w.f.dfm;
      w.dfr = w.f.dfr - ng + 1;
    } else {
      w.F = w.f.F;
      w.dfm = w.f.dfm + 1;
      w.dfr = N0 - w.kreg - ng + 1;
    }
    return w;
  };
  // X b over the kept rows from the original (untransformed) variables, constant included
  auto fitXb = [&](const std::vector<double>& bb, bool cons) {
    Col xb(n, 0.0);
    for (size_t i = 0; i < n; ++i) {
      double s = 0;
      size_t j = 0;
      for (const auto& c : En) s += c[i] * bb[j++];
      for (const auto& c : Ex) s += c[i] * bb[j++];
      if (cons) s += bb[j];
      xb[i] = s;
    }
    return xb;
  };

  if (model == "fe") {
    // each endogenous variable's fixed-effects fit on the instruments, its panel
    // effect included (xb + u_i)
    std::vector<Col> endpb;
    std::vector<Col> Zw, Zdev;  // the instruments within-transformed; less their panel means
    for (const auto* l : {&Ex, &In})
      for (const auto& x : *l) {
        Zw.push_back(dmean(x));
        const Col m = pmean(x);
        Col d(n);
        for (size_t i = 0; i < n; ++i) d[i] = x[i] - m[i];
        Zdev.push_back(d);
      }
    for (const auto& c : En) {
      const IvFit fs = ivFit(dmean(c), Zw, Zw, true, nullptr);
      // xb + u_i = v_i. + (z - z_i.)'b
      const Col cm = pmean(c);
      Col e(n);
      for (size_t i = 0; i < n; ++i) {
        double s = 0;
        for (size_t j = 0; j < Zdev.size(); ++j) s += Zdev[j][i] * fs.b[j];
        e[i] = cm[i] + s;
      }
      endpb.push_back(e);
    }
    // the restricted and unrestricted sums of squares of the F test that all u_i = 0
    double rssR = 0, rssU = 0;
    {
      std::vector<Col> Xr = endpb;
      for (const auto& c : Ex) Xr.push_back(c);
      rssR = ivFit(y, Xr, Xr, true, nullptr).rss;
      std::vector<Col> Xu;
      for (const auto& c : Xr) Xu.push_back(dmean(c));
      rssU = ivFit(dmean(y), Xu, Xu, true, nullptr).rss;
    }
    double lmU = kNaN;
    if (oLm) {
      std::vector<Col> Xp, Zp;
      for (const auto& c : Ex) {
        Xp.push_back(c);
        Zp.push_back(c);
      }
      for (const auto& c : En) Xp.push_back(c);
      for (const auto& c : In) Zp.push_back(c);
      const IvFit pr = ivFit(y, Xp, Zp, true, nullptr);
      const double ssrR = pr.rss;
      std::vector<Col> Xu;
      for (const auto& c : endpb) Xu.push_back(dmean(c));
      for (const auto& c : Ex) Xu.push_back(dmean(c));
      const IvFit ur = ivFit(dmean(pr.resid), Xu, Xu, true, nullptr);
      lmU = N0 * (ssrR - ur.rss) / ssrR;
    }
    const WithinOut w = within();
    b = w.f.b;
    V = w.f.V;
    if (siclust > 0) {
      Vmb = w.f.Vconv;
      haveVmb = true;
    }
    cnames = names;
    cnames.push_back("_cons");
    const double dfr = w.dfr;
    sc["df_rz"] = dfr;
    sc["N"] = N0;
    sc["rss"] = w.f.rss;
    sc["N_g"] = ng;
    nClustPosted = siclust == 1 ? clustersAmong(allIdx) : ng;
    std::vector<size_t> slopes, all;
    for (size_t j = 0; j < kAll; ++j) slopes.push_back(j);
    for (size_t j = 0; j <= kAll; ++j) all.push_back(j);
    double testDf = 0;
    if (oSmall && siclust == 0) {
      sc["F"] = w.F;
      sc["F_p"] = tailF(w.dfm, dfr, w.F);
      sc["df_r"] = dfr;
    } else if (oSmall) {
      const WaldOut t = waldTest(b, V, slopes);
      sc["F"] = t.W / t.df;
      sc["F_p"] = tailF(t.df, dfr, t.W / t.df);
      sc["df_r"] = dfr;
    } else {
      const WaldOut t = waldTest(b, V, all);
      sc["chi2"] = t.W;
      sc["chi2_p"] = tailChi2(t.df, t.W);
      testDf = t.df;
    }
    (void)testDf;
    if (oSmall) dfrTable = dfr;
    // sigma_u, corr(u_i, Xb), the R2s
    const Col XB = fitXb(b, true);
    const Col ym = pmean(y), xbm = pmean(XB);
    Col U(n, kNaN), Ub(n), ymL, xbL;
    for (const auto& [a, e] : pan) {
      const double u = ym[a] - xbm[a];
      U[e - 1] = u;
      for (size_t i = a; i < e; ++i) Ub[i] = u;
      ymL.push_back(ym[a]);
      xbL.push_back(xbm[a]);
    }
    sc["sigma_u"] = std::sqrt(varOf(U));
    sc["corr"] = corrOf(XB, Ub);
    const double ro = corrOf(y, XB), rb = corrOf(ymL, xbL);
    sc["r2_o"] = ro * ro;
    sc["r2_b"] = rb * rb;
    sc["sigma_e"] = std::sqrt(w.f.rss / dfr);
    sc["sigma"] = std::sqrt(sc["sigma_u"] * sc["sigma_u"] + sc["sigma_e"] * sc["sigma_e"]);
    sc["rho"] = sc["sigma_u"] * sc["sigma_u"] / (sc["sigma"] * sc["sigma"]);
    sc["r2_w"] = w.f.r2;
    sc["df_b"] = w.dfm;
    if (oSmall) scHidden.push_back("df_b");
    sc["df_m"] = ng + w.dfm;
    sc["df_a"] = ng - 1;
    const double dfWald = dfr;
    sc["F_f"] = ((rssR - rssU) / w.f.rss) * (dfWald / (ng - 1));
    sc["F_fp"] = tailF(ng - 1, dfWald, sc["F_f"]);
    if (oLm) {
      sc["lm_u"] = lmU;
      sc["lm_up"] = tailChi2(ng - 1, lmU);
    }
    mac.emplace_back("small", oSmall ? "small" : "");
    mac.emplace_back("vce", tvce);
    mac.emplace_back("ivar", id);
    mac.emplace_back("tvar", tvar);
    mac.emplace_back("model", "fe");
    mac.emplace_back("depvar", lhs);
    mac.emplace_back("predict", "xtivp_1");
    mac.emplace_back("marginsnotok", "ue xbu u e");
    mac.emplace_back("marginsok", "XB default");
    xt["title"] = "Fixed-effects (within) IV regression";
  } else if (model == "be" || model == "re") {
    // the between regression on one row per panel (its panel means)
    std::vector<size_t> firstRows;
    for (const auto& [a, e] : pan) firstRows.push_back(a);
    auto atFirst = [&](const Col& v) {
      Col o;
      for (size_t i : firstRows) o.push_back(v[i]);
      return o;
    };
    const Col ymean = pmean(y);
    std::vector<Col> Xb, Zb;
    std::vector<Col> Enm, Exm, Inm;
    for (const auto& c : En) Enm.push_back(pmean(c));
    for (const auto& c : Ex) Exm.push_back(pmean(c));
    for (const auto& c : In) Inm.push_back(pmean(c));
    for (const auto& c : Enm) Xb.push_back(atFirst(c));
    for (const auto& c : Exm) {
      Xb.push_back(atFirst(c));
      Zb.push_back(atFirst(c));
    }
    for (const auto& c : Inm) Zb.push_back(atFirst(c));
    const Col yb = atFirst(ymean);
    Col clb;
    if (siclust == 1)
      for (size_t i : firstRows) clb.push_back(clv[i]);
    if (siclust == 2)
      for (size_t i : firstRows) clb.push_back(pid[i]);
    const IvFit bf = ivFit(yb, Xb, Zb, true, siclust > 0 ? &clb : nullptr);
    Mat Vb = bf.V;
    if (ng <= std::floor(bf.dfm) + 1) Vb = scaled(Vb, 0.0);
    else Vb = scaled(Vb, bf.dfr / (ng - bf.dfm - 1));
    // the between residuals of every row: ybar_i - xbar_i'b
    Col resB(n);
    for (size_t i = 0; i < n; ++i) {
      double s = ymean[i];
      size_t j = 0;
      for (const auto& c : Enm) s -= c[i] * bf.b[j++];
      for (const auto& c : Exm) s -= c[i] * bf.b[j++];
      s -= bf.b[j];
      resB[i] = s;
    }
    if (model == "be") {
      b = bf.b;
      V = Vb;
      if (siclust > 0) {
        Vmb = bf.Vconv;
        haveVmb = true;
      }
      cnames = names;
      cnames.push_back("_cons");
      sc["df_m"] = bf.dfm;
      sc["rmse"] = bf.rmse;
      const Col XB = fitXb(b, true);
      const double ro = corrOf(XB, y);
      sc["r2_o"] = ro * ro;
      Col xd(n), yd(n);
      const Col xbm = pmean(XB);
      for (size_t i = 0; i < n; ++i) {
        xd[i] = XB[i] - xbm[i];
        yd[i] = y[i] - ymean[i];
      }
      const double rw = corrOf(xd, yd);
      sc["r2_w"] = rw * rw;
      sc["N_g"] = bf.N;
      nClustPosted = siclust == 1 ? clustersAmong(allIdx) : ng;
      sc["df_rz"] = bf.dfr;
      sc["r2_b"] = bf.r2;
      sc["mss"] = bf.mss;
      sc["rss"] = bf.rss;
      sc["rs_a"] = bf.r2a;
      if (oSmall && siclust == 0) {
        sc["df_r"] = bf.dfr;
        sc["F"] = bf.F;
        dfrTable = bf.dfr;
      } else {
        std::vector<size_t> slopes;
        for (size_t j = 0; j < kAll; ++j) slopes.push_back(j);
        const WaldOut t = waldTest(b, V, slopes);
        sc["chi2"] = t.W;
        sc["chi2_p"] = tailChi2(t.df, t.W);
      }
      sc["N"] = N0;
      mac.emplace_back("small", oSmall ? "small" : "");
      mac.emplace_back("ivar", id);
      mac.emplace_back("model", "be");
      mac.emplace_back("predict", "xtivp_1");
      mac.emplace_back("marginsnotok", "ue xbu u e");
      mac.emplace_back("marginsok", "XB default");
      mac.emplace_back("depvar", lhs);
      mac.emplace_back("vce", tvce);
      mac.emplace_back("tvar", tvar);
      xt["title"] = "Between-effects IV regression:";
    } else {
      // ── re: the variance components ──
      const WithinOut w = within();
      const double rssW = w.f.rss, dfrW = w.dfr, Nw = w.f.N;
      const double sE = std::sqrt(rssW / dfrW);
      double sigE2 = 0, sigU2 = 0;
      const double Kxt = static_cast<double>(nExogWords) + 2;  // xtivreg's K before the between fit
      if (!oNosa) sigE2 = Tcon ? rssW / dfrW : rssW / (Nw - ng - Kxt + 1);
      else sigE2 = rssW / (Nw - ng);
      const double Kb = bf.dfm + 1;
      const double sU = std::sqrt(bf.rmse * bf.rmse - sE * sE / tiAvg);
      const double ubPub = dotdd(resB, resB);
      if (!oNosa) {
        if (Tcon) {
          sigU2 = sU * sU;
        } else {
          // r = trace{(sum_i T_i zbar_i zbar_i')^-1 sum_i T_i^2 zbar_i zbar_i'}, z the
          // regressors and a constant
          std::vector<Col> zc;
          for (const auto& c : En) zc.push_back(c);
          for (const auto& c : Ex) zc.push_back(c);
          zc.emplace_back(n, 1.0);
          const size_t q = zc.size();
          Mat P(q, std::vector<double>(q, 0.0)), Q(q, std::vector<double>(q, 0.0));
          for (const auto& [a, e] : pan) {
            const double T = static_cast<double>(e - a);
            std::vector<double> s(q, 0.0);
            for (size_t j = 0; j < q; ++j)
              for (size_t i = a; i < e; ++i) s[j] += zc[j][i];
            for (size_t j = 0; j < q; ++j)
              for (size_t l = 0; l < q; ++l) {
                P[j][l] += s[j] * s[l] / T;
                Q[j][l] += s[j] * s[l];
              }
          }
          const Mat R = mmul(e3::invsym(P), Q);
          double tr = 0;
          for (size_t j = 0; j < q; ++j) tr += R[j][j];
          sigU2 = (ubPub - (ng - Kb) * sigE2) / (Nw - tr);
        }
      } else {
        sigU2 = (ubPub - ng * sigE2) / Nw;
      }
      sigU2 = std::max(0.0, sigU2);
      // theta and the GLS transform
      Col theta(n);
      for (const auto& [a, e] : pan) {
        const double T = static_cast<double>(e - a);
        const double th = 1 - std::sqrt(sigE2 / (sigU2 * T + sigE2));
        for (size_t i = a; i < e; ++i) theta[i] = th;
      }
      std::vector<double> ths(theta.begin(), theta.end());
      std::sort(ths.begin(), ths.end());
      auto gls = [&](const Col& v) {
        const Col m = pmean(v);
        Col o(n);
        for (size_t i = 0; i < n; ++i) o[i] = v[i] - theta[i] * m[i];
        return o;
      };
      Col cons(n);
      for (size_t i = 0; i < n; ++i) cons[i] = 1 - theta[i];
      const Col ys = gls(y);
      std::vector<Col> Xs, Zs;
      std::vector<Col> Ens, Exs, Ins;
      for (const auto& c : En) Ens.push_back(gls(c));
      for (const auto& c : Ex) Exs.push_back(gls(c));
      for (const auto& c : Ens) Xs.push_back(c);
      for (const auto& c : Exs) Xs.push_back(c);
      Xs.push_back(cons);
      if (!oEc2) {
        for (const auto& c : In) Ins.push_back(gls(c));
        for (const auto& c : Exs) Zs.push_back(c);
        for (const auto& c : Ins) Zs.push_back(c);
      } else {
        for (const auto& c : In) Zs.push_back(dmean(c));
        for (const auto& c : In) Zs.push_back(pmean(c));
        for (const auto& c : Ex) Zs.push_back(dmean(c));
        for (const auto& c : Ex) Zs.push_back(pmean(c));
      }
      Zs.push_back(cons);
      // the first-stage regressions of the transformed endogenous variables
      if (oFirst) {
        std::vector<std::string> fnames;
        if (!oEc2) {
          for (const auto& x : exogE) fnames.push_back(x);
          for (const auto& x : inst) fnames.push_back(x);
        } else {
          for (const auto& x : inst) fnames.push_back(x + "_d");
          for (const auto& x : inst) fnames.push_back(x + "_m");
          for (const auto& x : exogE) fnames.push_back(x + "_d");
          for (const auto& x : exogE) fnames.push_back(x + "_m");
        }
        fnames.push_back("_cons");
        for (size_t j = 0; j < Ens.size(); ++j) {
          std::vector<Col> Zf(Zs.begin(), Zs.end());
          // G2SLS's first stage under vce(robust) is heteroskedasticity-robust
          // (`regress, robust`); EC2SLS's clusters on the panel
          IvFit ff;
          if (!oEc2 && siclust == 2) {
            Col idx(n);
            for (size_t i = 0; i < n; ++i) idx[i] = static_cast<double>(i);
            // `regress, robust` (HC1, N/(N-K)): one cluster per row
            ff = ivFit(Ens[j], Zf, Zf, false, &idx, true);
            ff.dfr = ff.N - ff.K;
          } else {
            ff = ivFit(Ens[j], Zf, Zf, false, clp, true);
          }
          ojson fb;
          fb["kind"] = oEc2 ? "ec2sls" : "g2sls";
          fb["depvar"] = endE[j];
          fb["N"] = ff.N;
          const bool fSmall = !oEc2 && oSmall;
          std::vector<size_t> slopes;
          for (size_t q = 0; q + 1 < fnames.size(); ++q) slopes.push_back(q);
          const WaldOut t = waldTest(ff.b, ff.V, slopes);
          if (fSmall) {
            const double fdos = ff.N - ff.dfm, dgfs = ff.dfm - 1;
            const double laF = (ff.mss / dgfs) / (ff.rss / fdos);
            fb["F"] = laF;
            fb["F_df1"] = dgfs;
            fb["F_df2"] = fdos;
            fb["F_p"] = tailF(dgfs, fdos, laF);
          } else {
            fb["chi2"] = t.W;
            fb["chi2_df"] = t.df;
            fb["chi2_p"] = tailChi2(t.df, t.W);
          }
          const double fdfr = fSmall ? ff.dfr : kNaN;
          ojson ct = e3::coeftableFromPosting(fnames, ff.b, ff.V, fdfr);
          est_detail::limitsAtLevelM4(ct, level, fSmall, fdfr);
          fb["coeftable"] = ct;
          if (fSmall) fb["df_r"] = fdfr;
          fb["vcetype"] = siclust > 0 ? "Robust" : "";
          if (siclust == 1) {
            fb["clustvar"] = clustvar;
            fb["N_clust"] = clustersAmong(allIdx);
          } else if (siclust == 2 && oEc2) {
            fb["clustvar"] = id;
            fb["N_clust"] = G0;
          }
          ojson f;
          f["title"] = oEc2 ? "First-stage EC2SLS  regression" : "First-stage G2SLS regression";
          f["g2sls"] = fb;
          firstBlocks.push_back(f);
        }
      }
      const IvFit gf = ivFit(ys, Xs, Zs, false, clp, true);
      b = gf.b;
      V = gf.V;
      if (siclust > 0) {
        Vmb = gf.Vconv;
        haveVmb = true;
      }
      cnames = names;
      cnames.push_back("_cons");
      const double dfr = gf.dfr + 1, dfm = gf.dfm - 1;
      const Col XB = fitXb(b, true);
      const double ro = corrOf(XB, y);
      sc["r2_o"] = ro * ro;
      {
        const Col xbm = pmean(XB);
        Col xl, yl;
        for (const auto& [a, e] : pan) {
          xl.push_back(xbm[a]);
          yl.push_back(ymean[a]);
        }
        const double rb = corrOf(xl, yl);
        sc["r2_b"] = rb * rb;
        Col xd(n), yd(n);
        for (size_t i = 0; i < n; ++i) {
          xd[i] = XB[i] - xbm[i];
          yd[i] = y[i] - ymean[i];
        }
        const double rw = corrOf(xd, yd);
        sc["r2_w"] = rw * rw;
      }
      sc["N"] = N0;
      if (oSmall) {
        sc["df_r"] = dfr;
        dfrTable = dfr;
      }
      std::vector<size_t> slopes;
      for (size_t j = 0; j < kAll; ++j) slopes.push_back(j);
      const WaldOut t = waldTest(b, V, slopes);
      if (oSmall) {
        sc["F"] = t.W / t.df;
        sc["m_p"] = tailF(t.df, dfr, t.W / t.df);
      } else {
        sc["chi2"] = t.W;
        sc["m_p"] = tailChi2(t.df, t.W);
        mac.emplace_back("chi2type", "Wald");
      }
      sc["df_rz"] = dfr;
      sc["df_m"] = dfm;
      sc["N_g"] = ng;
      if (siclust == 1) {
        // the clusters among the if/in rows of the whole dataset
        std::set<double> s;
        for (int64_t r = 0; r < nData; ++r)
          if (mask[static_cast<size_t>(r)]) s.insert(clCol[r]);
        nClustPosted = static_cast<double>(s.size());
      } else {
        nClustPosted = ng;
      }
      sc["sigma_u"] = std::sqrt(sigU2);
      sc["sigma_e"] = std::sqrt(sigE2);
      sc["sigma"] = std::sqrt(sigU2 + sigE2);
      sc["rho"] = sigU2 / (sigU2 + sigE2);
      sc["Tcon"] = Tcon ? 1 : 0;
      if (Tcon) {
        sc["theta"] = pctile(ths, 50);
      } else {
        sc["thta_min"] = ths.front();
        sc["thta_5"] = pctile(ths, 5);
        sc["thta_50"] = pctile(ths, 50);
        sc["thta_95"] = pctile(ths, 95);
        sc["thta_max"] = ths.back();
      }
      mac.emplace_back("ivar", id);
      mac.emplace_back("tvar", tvar);
      mac.emplace_back("model", oEc2 ? "ec2sls" : "g2sls");
      mac.emplace_back("depvar", lhs);
      mac.emplace_back("predict", "xtivp_1");
      mac.emplace_back("marginsnotok", "ue xbu u e");
      mac.emplace_back("marginsok", "XB default");
      if (oSmall) mac.emplace_back("small", "small");
      mac.emplace_back("vce", tvce);
      xt["title"] = std::string(oEc2 ? "EC2SLS" : "G2SLS") + " random-effects IV regression";
      xt["theta_shown"] = oTheta;
    }
  } else {
    // ── fd: first differences within the kept data ──
    const double delta = session.delta.value_or(1.0);
    std::vector<size_t> use;  // rows whose previous period is kept
    for (size_t i = 1; i < n; ++i)
      if (pid[i - 1] == pid[i] && tt[i] - tt[i - 1] == delta) use.push_back(i);
    auto diff = [&](const Col& v) {
      Col o;
      for (size_t i : use) o.push_back(v[i] - v[i - 1]);
      return o;
    };
    const Col dy = diff(y);
    std::vector<Col> X, Z;
    for (const auto& c : En) X.push_back(diff(c));
    for (const auto& c : Ex) {
      X.push_back(diff(c));
      Z.push_back(X.back());
    }
    for (const auto& c : In) Z.push_back(diff(c));
    Col clu;
    if (siclust > 0) {
      const Col src = clusterOf(nullptr);
      for (size_t i : use) clu.push_back(src[i]);
    }
    const IvFit f = ivFit(dy, X, Z, !oNocons, siclust > 0 ? &clu : nullptr);
    b = f.b;
    V = f.V;
    if (siclust > 0) {
      Vmb = f.Vconv;
      haveVmb = true;
    }
    // an omitted term's difference is spelled with the omit mark on the operator,
    // oD.x, as Stata stripes an omitted time-series column (bank: oL.x, oL2.volume)
    for (const auto& nm : names)
      cnames.push_back(nm.rfind("o.", 0) == 0 ? "oD." + nm.substr(2) : "D." + nm);
    if (!oNocons) cnames.push_back("_cons");
    const double Nf = f.N;
    sc["N"] = Nf;
    sc["rss"] = f.rss;
    sc["N_g"] = ng;
    sc["df_rz"] = f.dfr;
    sc["df_m"] = f.dfm;
    if (siclust == 1) {
      // a cluster counts when its last row (panel and time order) is in the
      // differenced sample
      std::map<double, size_t> last;
      for (size_t i = 0; i < n; ++i) last[clv[i]] = i;
      std::set<size_t> used(use.begin(), use.end());
      double cnt = 0;
      for (const auto& [c, i] : last)
        if (used.count(i)) cnt += 1;
      nClustPosted = cnt;
    } else {
      nClustPosted = ng;
    }
    std::vector<size_t> slopes;
    for (size_t j = 0; j < kAll; ++j) slopes.push_back(j);
    if (oSmall) {
      sc["df_r"] = f.dfr;
      sc["F"] = f.F;
      dfrTable = f.dfr;
    } else {
      const WaldOut t = waldTest(b, V, slopes);
      sc["chi2"] = t.W;
      sc["chi2_p"] = tailChi2(t.df, t.W);
    }
    // sigma_u, corr and the R2s: the coefficients of the differenced fit applied to
    // the LEVELS of the regressors (xtivreg labels them with the level names and
    // predicts xb from them), against y in levels, on the differenced sample
    Col XB(n, kNaN);
    std::vector<char> tu(n, 0);
    for (size_t q = 0; q < use.size(); ++q) {
      const size_t i = use[q];
      tu[i] = 1;
      double s = 0;
      for (size_t j = 0; j < En.size(); ++j) s += En[j][i] * b[j];
      for (size_t j = 0; j < Ex.size(); ++j) s += Ex[j][i] * b[En.size() + j];
      if (!oNocons) s += b.back();
      XB[i] = s;
    }
    Col U(n, kNaN), Ub(n, kNaN), cumY(n, kNaN), cumX(n, kNaN), xbBar(n, kNaN);
    for (const auto& [a, e] : pan) {
      double Ti = 0;
      for (size_t i = a; i < e; ++i) Ti += tu[i];
      double sy = 0, sx = 0, sy2 = 0, sx2 = 0;
      Col Ug(e - a, kNaN);
      for (size_t i = a; i < e; ++i) {
        if (!tu[i]) continue;
        sy += y[i];
        sx += XB[i];
        Ug[i - a] = sy / Ti - sx / Ti;
        sy2 += y[i] / Ti;
        sx2 += XB[i] / Ti;
        cumY[i] = sy2;
        cumX[i] = sx2;
      }
      const double uLast = Ug.back();
      U[e - 1] = uLast;
      for (size_t i = a; i < e; ++i) Ub[i] = uLast;
      // the panel mean of the fit, from the running sum at the panel's last row
      const double xbm = tu[e - 1] ? sx / Ti : kNaN;
      for (size_t i = a; i < e; ++i) xbBar[i] = xbm;
    }
    sc["sigma_u"] = std::sqrt(varOf(U));
    {
      Col xa, ua, ya;
      for (size_t i = 0; i < n; ++i)
        if (tu[i]) {
          xa.push_back(XB[i]);
          ua.push_back(Ub[i]);
          ya.push_back(y[i]);
        }
      sc["corr"] = corrOf(xa, ua);
      const double ro = corrOf(ya, xa);
      sc["r2_o"] = ro * ro;
      Col ca, cb;
      for (size_t i = 0; i < n; ++i)
        if (tu[i]) {
          ca.push_back(cumY[i]);
          cb.push_back(cumX[i]);
        }
      const double rb = corrOf(ca, cb);
      sc["r2_b"] = rb * rb;
      // within: the fit less its panel mean against y less its kept-row mean
      Col xd, yd;
      for (const auto& [a, e] : pan) {
        double Ti = 0;
        for (size_t i = a; i < e; ++i) Ti += tu[i];
        double sy2 = 0;
        for (size_t i = a; i < e; ++i)
          if (tu[i]) sy2 += y[i] / Ti;
        const double ymLast = tu[e - 1] ? sy2 : kNaN;
        for (size_t i = a; i < e; ++i)
          if (tu[i]) {
            xd.push_back(XB[i] - xbBar[i]);
            yd.push_back(y[i] - ymLast);
          }
      }
      const double rw = corrOf(xd, yd);
      sc["r2_w"] = rw * rw;
    }
    sc["sigma_e"] = std::sqrt(f.rss / f.dfr);
    sc["sigma"] = std::sqrt(sc["sigma_u"] * sc["sigma_u"] + sc["sigma_e"] * sc["sigma_e"]);
    sc["rho"] = sc["sigma_u"] * sc["sigma_u"] / (sc["sigma"] * sc["sigma"]);
    sc["df_b"] = f.dfm;
    if (oSmall) scHidden.push_back("df_b");
    // e(sample): the kept rows whose difference exists in the whole data
    {
      std::map<std::pair<double, double>, int64_t> at;
      for (int64_t r = 0; r < nData; ++r)
        if (!std::isnan(idCol[r]) && !std::isnan(tCol[r])) at.emplace(std::make_pair(idCol[r], tCol[r]), r);
      std::vector<int64_t> prevRows;
      std::vector<size_t> withPrev;
      for (size_t i = 0; i < n; ++i) {
        auto it = at.find(std::make_pair(pid[i], tt[i] - delta));
        if (it != at.end()) {
          prevRows.push_back(it->second);
          withPrev.push_back(i);
        }
      }
      std::fill(esample.begin(), esample.end(), 0);
      std::vector<char> okPrev(prevRows.size(), 1);
      for (const auto* l : {&lhsE, &endE, &exogE, &inst}) {
        for (const auto& t : *l) {
          if (ivDesignOmitted(t)) continue;
          Col v;
          if (!ivDesignColumn(session, prevRows, t, v)) return notImpl("the term `" + t + "`");
          for (size_t q = 0; q < prevRows.size(); ++q)
            if (std::isnan(v[q])) okPrev[q] = 0;
        }
      }
      for (size_t q = 0; q < withPrev.size(); ++q)
        if (okPrev[q]) esample[static_cast<size_t>(rows[withPrev[q]])] = 1;
    }
    mac.emplace_back("small", oSmall ? "small" : "");
    mac.emplace_back("ivar", id);
    mac.emplace_back("tvar", tvar);
    mac.emplace_back("model", "fd");
    mac.emplace_back("depvar", "d." + lhs);
    mac.emplace_back("predict", "xtivp_2");
    mac.emplace_back("marginsok", "XB default");
    depvarE = "d." + lhs;
    tableDep = "D." + lhs;
    xt["title"] = "First-differenced IV regression";
    (void)Nf;
  }

  if (auto er = runFirstStages()) return *er;

  // ── post ──
  // e(b)'s omitted columns: a coefficient the fit dropped posts as 0 with no
  // variance under its omitted name (findomitted)
  if (model != "fd")
    for (size_t j = 0; j < kAll && j < cnames.size(); ++j)
      if (V[j][j] == 0 && b[j] == 0 && !ivDesignOmitted(names[j])) cnames[j] = ivDesignMarkOmitted(names[j]);
  LastModel lm;
  lm.cobraCmd = "xtivreg";
  lm.stataCmd = "xtivreg";
  lm.y = lhs;
  lm.depvar = depvarE;
  lm.x = names;
  lm.ivEndog = endE;
  lm.ivExog = exogE;
  lm.ivInstruments = inst;
  lm.ivar = id;
  if (!tvar.empty()) lm.timevar = tvar;
  lm.vcov = siclust == 1 ? "cluster(" + clustvar + ")" : siclust == 2 ? "cluster(" + id + ")" : "iid";
  if (siclust == 1) lm.cluster = {clustvar};
  if (siclust == 2) lm.cluster = {id};

  ojson block;
  block["type"] = "estimation";
  block["estimator"] = "xtivreg";
  block["depvar"] = tableDep;
  block["n_obs"] = sc["N"];
  block["level"] = level;
  {
    std::vector<double> bb = b;
    ojson ct = e3::coeftableFromPosting(cnames, bb, V, oSmall ? dfrTable : kNaN);
    est_detail::limitsAtLevelM4(ct, level, std::isfinite(dfrTable) && oSmall, dfrTable);
    for (size_t j = 0; j < cnames.size(); ++j)
      if (ivDesignOmitted(cnames[j].rfind("D.", 0) == 0 ? cnames[j].substr(2) : cnames[j]) ||
          (V[j][j] == 0 && b[j] == 0 && cnames[j] != "_cons")) {
        // e(b) / e(V) hold 0 there, so _b[] and _se[] read 0; drawn as omitted
        ct[j]["b"] = 0.0;
        ct[j]["se"] = 0.0;
        ct[j]["omitted"] = true;
        ct[j]["t"] = nullptr;
        ct[j]["p"] = nullptr;
        ct[j]["ci_lo"] = nullptr;
        ct[j]["ci_hi"] = nullptr;
      }
    // a factor's base level is in e(b) but not drawn; the table with the base levels
    // (marked `base`) is kept for the baselevels / allbaselevels display options
    static const std::regex baseLv(R"((^|#|D\.)-?[0-9.]+b\.)");
    ojson drawn = ojson::array(), withBase = ojson::array();
    bool anyBase = false;
    for (size_t j = 0; j < ct.size(); ++j) {
      const bool base = std::regex_search(cnames[j], baseLv) && ivDesignOmitted(cnames[j]);
      ojson r = ct[j];
      if (base) {
        r["base"] = true;
        anyBase = true;
      } else {
        drawn.push_back(ct[j]);
      }
      withBase.push_back(r);
    }
    ct = drawn;
    block["coeftable"] = ct;
    if (anyBase) block["coeftable_base"] = withBase;
  }
  if (oSmall && std::isfinite(dfrTable)) block["df_r"] = dfrTable;
  block["vcov_type"] = lm.vcov;
  lm.result = block;
  (void)e3::installEsampleMask(session, lm, esample);
  session.setLastModel(lm);
  e3::postBV(session, cnames, b, V);
  if (haveVmb) {
    eval::EvalMatrix m;
    m.data = Vmb;
    m.rownames = cnames;
    m.colnames = cnames;
    session.noteEOnFit("V_modelbased");
    bool done = false;
    for (auto& kv : session.eval.eMatrices)
      if (kv.first == "V_modelbased") {
        kv.second = m;
        done = true;
      }
    if (!done) session.eval.eMatrices.emplace_back("V_modelbased", m);
  }
  // e(rank)
  {
    double rank = 0;
    for (size_t j = 0; j < V.size(); ++j)
      if (V[j][j] != 0) rank += 1;
    sc["rank"] = rank;
  }
  sc["g_min"] = tiMin;
  sc["g_max"] = tiMax;
  sc["g_avg"] = tiAvg;
  sc["N_clust"] = nClustPosted;
  for (const auto& [k, v] : sc) e3::setEScalarOnFit(session, k, v);
  for (const auto& k : scHidden) session.eval.markEHidden(k, session.eval.eScalars.generationOf(k));
  std::string endL, exL;
  for (const auto& x : endE) endL += (endL.empty() ? "" : " ") + x;
  for (const auto& x : exogE) exL += (exL.empty() ? "" : " ") + x;
  for (const auto& x : inst) exL += (exL.empty() ? "" : " ") + x;
  if (siclust == 1) {
    mac.emplace_back("vcetype", "Robust");
    mac.emplace_back("clustvar", clustvar);
  } else if (siclust == 2) {
    mac.emplace_back("vcetype", "Robust");
    mac.emplace_back("clustvar", id);
  }
  mac.emplace_back("endog", endL);
  mac.emplace_back("exog", exL);
  mac.emplace_back("properties", "b V");
  mac.emplace_back("cmd", "xtivreg");
  mac.emplace_back("cmdline", "xtivreg " + cmdRest);
  for (const auto& [k, v] : mac) e3::setEStringOnFit(session, k, v);
  // the hidden macros xtivreg's replay reads
  const std::vector<std::pair<std::string, std::string>> hid = {
      {"instd", endL}, {"insts", exL}, {"clustepg", std::to_string(siclust)}};
  for (const auto& [k, v] : hid) {
    e3::setEStringOnFit(session, k, v);
    session.eval.markEHidden(k, session.eval.eStrings.generationOf(k));
  }
  if (model != "fd") {
    e3::setEStringOnFit(session, "version", "1.1.4");
    session.eval.markEHidden("version", session.eval.eStrings.generationOf("version"));
  }

  // what the app draws
  xt["model"] = model == "re" ? (oEc2 ? "ec2sls" : "g2sls") : model;
  xt["ivar"] = id;
  xt["tvar"] = tvar;
  for (const char* k : {"N", "N_g", "g_min", "g_avg", "g_max", "r2_w", "r2_b", "r2_o", "sigma_u", "sigma_e", "rho",
                        "corr", "chi2", "chi2_p", "F", "F_p", "m_p", "df_m", "df_r", "df_rz", "df_b", "df_a", "F_f",
                        "F_fp", "lm_u", "lm_up", "rmse", "Tcon", "theta", "thta_min", "thta_5", "thta_50", "thta_95",
                        "thta_max", "N_clust"}) {
    const auto it = sc.find(k);
    if (it != sc.end()) xt[k] = std::isfinite(it->second) ? ojson(it->second) : ojson(nullptr);
  }
  // the p-value the header shows beside the model test (each display's own rule)
  {
    auto g = [&](const char* k) {
      const auto it = sc.find(k);
      return it == sc.end() ? kNaN : it->second;
    };
    const bool hasDfr = sc.count("df_r") != 0;
    double p = kNaN;
    if (siclust > 0) {
      const double d1 = model == "fe" ? g("df_b") : g("df_m");
      p = hasDfr ? tailF(g("df_m"), g("df_r"), g("F")) : tailChi2(d1, std::fabs(g("chi2")));
    } else if (model == "fe") {
      p = oSmall ? g("F_p") : g("chi2_p");
    } else if (model == "be") {
      p = oSmall ? tailF(g("df_m"), g("df_rz"), g("F")) : g("chi2_p");
    } else if (model == "fd") {
      p = oSmall ? tailF(g("df_b"), g("df_rz"), g("F")) : g("chi2_p");
    } else {
      p = oSmall ? g("m_p") : tailChi2(g("df_m"), g("chi2"));
    }
    xt["p_shown"] = std::isfinite(p) ? ojson(p) : ojson(nullptr);
  }
  xt["small"] = oSmall;
  xt["vcetype"] = siclust > 0 ? "Robust" : "";
  xt["clustvar"] = siclust == 1 ? clustvar : siclust == 2 ? id : "";
  xt["lm"] = oLm;
  xt["cluster"] = siclust;
  {
    ojson en = ojson::array(), ex = ojson::array();
    for (const auto& x : endE)
      if (!ivDesignOmitted(x)) en.push_back(x);
    for (const auto& x : exogE)
      if (!ivDesignOmitted(x)) ex.push_back(x);
    for (const auto& x : inst)
      if (!ivDesignOmitted(x)) ex.push_back(x);
    xt["endog"] = en;
    xt["exog"] = ex;
  }
  xt["first"] = firstBlocks;
  if (!pre.empty()) {
    ojson w = ojson::array();
    for (const auto& p : pre) w.push_back(p.value("text", std::string()));
    xt["warnings"] = w;
  }
  block["xtivreg"] = xt;
  block["n_clusters"] = siclust > 0 ? nClustPosted : 0.0;
  session.lastEstBlock = block;
  session.patchLastModelResult("xtivreg", xt);
  ojson shown = block;
  applyDiopts(shown, dio);
  return shown;
}

}  // namespace piet::handlers
