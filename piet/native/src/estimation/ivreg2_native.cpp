// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// ivreg2 / xtivreg2 computed in PIET (see ivreg2_native.h).
//
// The estimators and tests are those of ivreg2's help file and the papers it cites:
// Baum, Schaffer and Stillman (2003, 2007), Kleibergen and Paap (2006), Sanderson and
// Windmeijer (2016), Stock and Yogo (2005, the weak-identification critical values) and
// Newey and West (1994, bw(auto)). How ivreg2 4.1.12 and ranktest carry them out (the
// steps of each statistic, the order of the option checks, how duplicate and collinear
// terms are cleaned up, what is stored when) was identified from their ado files, which
// were read for that purpose, and is pinned to the stored results of a bank of Stata
// runs. The code and its names are this project's own. The method:
//  * weights: aweight/pweight rescaled by wf = N/sum(w) so they sum to the row count
//    N; fweight/iweight unscaled, N = sum(w). Every cross product carries wf*w.
//  * estimators on Q = (cross product)/N: IV/2SLS b = (QXZ QZZ^-1 QZX)^-1 QXZ QZZ^-1 QZy;
//    two-step efficient GMM on the moment covariance S of the IV residuals; k-class
//    b = (QXX(1-k) + k QXZ QZZ^-1 QZX)^-1 ((1-k) QXy + k QXZ QZZ^-1 QZy) with LIML's k the
//    smallest eigenvalue of QWW^-1/2 QWW1 QWW^-1/2 (W = [y X1] less its projection on Z,
//    W1 less its projection on the included exogenous X2), Fuller's k = lambda -
//    alpha/(N-L); CUE minimises N gbar(b)' S(b)^-1 gbar(b).
//  * S, the covariance of the moments Z'u/N: homoskedastic sigma2 QZZ (sigma2 =
//    u'u/(N-dofminus)); heteroskedastic sum (wf w_i)^2 u_i^2 z_i z_i' / (N-dofminus)
//    (fweight: w_i u_i^2 z_i z_i'); one-way cluster sum_g h_g h_g'/N with h_g =
//    sum_{i in g} wf w_i u_i z_i; two-way S(1) + S(2) - S(1 and 2); kernel (AC/HAC)
//    Gamma_0 + sum_j k(j/bw) (Gamma_j + Gamma_j'), the lag-j cross products within
//    panel at time distance j, on the clusters' sums when clustering on time
//    (Driscoll-Kraay).
//  * V: efficient estimators (IV under homoskedasticity, two-step GMM, CUE) the
//    inverse of QXZ S^-1 QZX over N; otherwise the sandwich of the estimator's
//    moment weights around S; `small` rescales by (N-dofminus)/(N-K-dofminus-sdofminus)
//    or, under cluster, (N-1)/(N-K-sdofminus) G/(G-1).
//  * Hansen/Sargan J = N gbar' S^-1 gbar at the efficient (two-step) residuals;
//    identification by the Kleibergen-Paap rk statistics (Anderson canonical
//    correlations and Cragg-Donald under homoskedasticity) of the endogenous
//    regressors on the excluded instruments, the included ones partialled out;
//    the first-stage block's F, partial R2, Shea R2, Sanderson-Windmeijer and
//    Angrist-Pischke statistics, Anderson-Rubin and Stock-Wright tests.
#include "ivreg2_native.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <regex>
#include <set>
#include <sstream>

#include "estimation_internal.h"
#include "estimator_command_support.h"  // e3::invsym, e3::postBV
#include "ivreghdfe_residuals.h"        // ivreghdfeLevels, ivreghdfeWithin (absorb())
#include "matrix/lapack_dsyevr.h"
#include "piet/display_hardening.h"  // evalScalarExpr
#include "piet/handlers/estimates_tables.h"
#include "piet/handlers/estimation.h"
#include "piet/handlers/observations.h"  // runDrop (xtivreg2's stored estimates)
#include "piet/strutil.h"
#include <memory>
#include "core/distributions.h"

namespace piet::handlers {

double chi2UpperTailIntegerDf(double df, double x);  // postestimation/likelihood_ratio_test.cpp

namespace {

using ojson = nlohmann::ordered_json;
using Mat = std::vector<std::vector<double>>;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// ── small dense linear algebra ─────────────────────────────────────────────
Mat zeros(size_t r, size_t c) { return Mat(r, std::vector<double>(c, 0.0)); }
size_t nc(const Mat& A) { return A.empty() ? 0 : A[0].size(); }
Mat tr(const Mat& A) {
  Mat T = zeros(nc(A), A.size());
  for (size_t i = 0; i < A.size(); ++i)
    for (size_t j = 0; j < A[i].size(); ++j) T[j][i] = A[i][j];
  return T;
}
Mat mm(const Mat& A, const Mat& B) {
  Mat C = zeros(A.size(), nc(B));
  for (size_t i = 0; i < A.size(); ++i)
    for (size_t k = 0; k < B.size(); ++k) {
      const double a = A[i][k];
      if (a == 0) continue;
      for (size_t j = 0; j < nc(B); ++j) C[i][j] += a * B[k][j];
    }
  return C;
}
Mat scale(Mat A, double s) {
  for (auto& r : A)
    for (auto& v : r) v *= s;
  return A;
}
Mat addm(Mat A, const Mat& B, double s = 1.0) {
  for (size_t i = 0; i < A.size(); ++i)
    for (size_t j = 0; j < A[i].size(); ++j) A[i][j] += s * B[i][j];
  return A;
}
// A' diag(w) B over the rows of the N-row data matrices A and B, accumulated in
// double-double (each product exact by fma, each sum by two-sum): quad precision in
// effect
struct DD {
  double hi = 0, lo = 0;
  void add(double x) {
    const double s = hi + x;
    const double bp = s - hi;
    lo += (hi - (s - bp)) + (x - bp);
    hi = s;
  }
  void addProd(double a, double b) {
    const double p = a * b;
    add(p);
    lo += std::fma(a, b, -p);
  }
  double value() const { return hi + lo; }
};
Mat wcross(const Mat& A, const std::vector<double>& w, const Mat& B) {
  const size_t a = nc(A), b = nc(B);
  std::vector<DD> acc(a * b);
  for (size_t i = 0; i < A.size(); ++i) {
    const double wi = w[i];
    for (size_t p = 0; p < a; ++p) {
      const double x = A[i][p] * wi;
      if (x == 0) continue;
      for (size_t q = 0; q < b; ++q) acc[p * b + q].addProd(x, B[i][q]);
    }
  }
  Mat C = zeros(a, b);
  for (size_t p = 0; p < a; ++p)
    for (size_t q = 0; q < b; ++q) C[p][q] = acc[p * b + q].value();
  return C;
}
Mat colv(const std::vector<double>& v) {
  Mat C(v.size(), std::vector<double>(1));
  for (size_t i = 0; i < v.size(); ++i) C[i][0] = v[i];
  return C;
}
void symmetrize(Mat& A) {
  for (size_t i = 0; i < A.size(); ++i)
    for (size_t j = 0; j < i; ++j) A[i][j] = A[j][i] = 0.5 * (A[i][j] + A[j][i]);
}
Mat inv(const Mat& A) { return e3::invsym(A); }
size_t diag0cnt(const Mat& A) {
  size_t n = 0;
  for (size_t i = 0; i < A.size(); ++i)
    if (A[i][i] == 0) ++n;
  return n;
}
// Cholesky A = L L' (lower); false when A is not positive definite
bool chol(const Mat& A, Mat& L) {
  const size_t n = A.size();
  L = zeros(n, n);
  for (size_t j = 0; j < n; ++j) {
    double d = A[j][j];
    for (size_t k = 0; k < j; ++k) d -= L[j][k] * L[j][k];
    if (!(d > 0)) return false;
    L[j][j] = std::sqrt(d);
    for (size_t i = j + 1; i < n; ++i) {
      double s = A[i][j];
      for (size_t k = 0; k < j; ++k) s -= L[i][k] * L[j][k];
      L[i][j] = s / L[j][j];
    }
  }
  return true;
}
// A^-1 B for symmetric A: Cholesky, the generalised inverse when A is singular
Mat solve(const Mat& A, const Mat& B) {
  Mat L;
  if (!chol(A, L)) return mm(inv(A), B);
  const size_t n = A.size(), m = nc(B);
  Mat X = B;
  for (size_t c = 0; c < m; ++c) {
    for (size_t i = 0; i < n; ++i) {
      double s = X[i][c];
      for (size_t k = 0; k < i; ++k) s -= L[i][k] * X[k][c];
      X[i][c] = s / L[i][i];
    }
    for (size_t i = n; i-- > 0;) {
      double s = X[i][c];
      for (size_t k = i + 1; k < n; ++k) s -= L[k][i] * X[k][c];
      X[i][c] = s / L[i][i];
    }
  }
  return X;
}
// general square inverse (Gauss-Jordan, partial pivoting); empty on singularity
Mat luinv(Mat A) {
  const size_t n = A.size();
  Mat I = zeros(n, n);
  for (size_t i = 0; i < n; ++i) I[i][i] = 1;
  for (size_t c = 0; c < n; ++c) {
    size_t p = c;
    for (size_t r = c + 1; r < n; ++r)
      if (std::fabs(A[r][c]) > std::fabs(A[p][c])) p = r;
    if (A[p][c] == 0) return {};
    std::swap(A[p], A[c]);
    std::swap(I[p], I[c]);
    const double d = A[c][c];
    for (size_t j = 0; j < n; ++j) {
      A[c][j] /= d;
      I[c][j] /= d;
    }
    for (size_t r = 0; r < n; ++r) {
      if (r == c) continue;
      const double f = A[r][c];
      if (f == 0) continue;
      for (size_t j = 0; j < n; ++j) {
        A[r][j] -= f * A[c][j];
        I[r][j] -= f * I[c][j];
      }
    }
  }
  return I;
}
// eigenvalues ascending and eigenvectors (columns) of a symmetric matrix
bool eigsym(const Mat& A, std::vector<double>& w, Mat* vecs) {
  const int n = static_cast<int>(A.size());
  if (n == 0) return false;
  std::vector<double> a(static_cast<size_t>(n) * n), z;
  for (int i = 0; i < n; ++i)
    for (int j = 0; j < n; ++j) a[static_cast<size_t>(j) * n + i] = 0.5 * (A[i][j] + A[j][i]);
  if (piet::lapack::dsyevrVAL(n, std::move(a), 0.0, w, z) != 0 ||
      w.size() != static_cast<size_t>(n))
    return false;
  if (vecs != nullptr) {
    *vecs = zeros(n, n);
    for (int i = 0; i < n; ++i)
      for (int j = 0; j < n; ++j) (*vecs)[i][j] = z[static_cast<size_t>(j) * n + i];
  }
  return true;
}
// A^p for symmetric A, eigenvalues at or below zero left at zero
Mat powsym(const Mat& A, double p) {
  std::vector<double> w;
  Mat V;
  if (!eigsym(A, w, &V)) return {};
  const size_t n = A.size();
  Mat R = zeros(n, n);
  for (size_t k = 0; k < n; ++k) {
    const double l = w[k] > 0 ? std::pow(w[k], p) : 0.0;
    for (size_t i = 0; i < n; ++i)
      for (size_t j = 0; j < n; ++j) R[i][j] += V[i][k] * l * V[j][k];
  }
  return R;
}
double condsym(const Mat& A) {
  std::vector<double> w;
  if (!eigsym(A, w, nullptr) || w.empty()) return kNaN;
  double mx = 0, mn = std::numeric_limits<double>::infinity();
  for (double v : w) {
    mx = std::max(mx, std::fabs(v));
    mn = std::min(mn, std::fabs(v));
  }
  return mn > 0 ? mx / mn : kNaN;
}
Mat kron(const Mat& A, const Mat& B) {
  const size_t ar = A.size(), ac = nc(A), br = B.size(), bc = nc(B);
  Mat K = zeros(ar * br, ac * bc);
  for (size_t i = 0; i < ar; ++i)
    for (size_t j = 0; j < ac; ++j)
      for (size_t k = 0; k < br; ++k)
        for (size_t l = 0; l < bc; ++l) K[i * br + k][j * bc + l] = A[i][j] * B[k][l];
  return K;
}
Mat sub(const Mat& A, size_t r0, size_t r1, size_t c0, size_t c1) {  // [r0,r1) x [c0,c1)
  Mat S = zeros(r1 - r0, c1 - c0);
  for (size_t i = r0; i < r1; ++i)
    for (size_t j = c0; j < c1; ++j) S[i - r0][j - c0] = A[i][j];
  return S;
}
// full SVD of an m x n matrix (m >= n): U (m x m), s (n, descending), V (n x n)
bool fullsvd(const Mat& A, Mat& U, std::vector<double>& s, Mat& V) {
  const size_t m = A.size(), n = nc(A);
  if (m < n || n == 0) return false;
  std::vector<double> w;
  Mat Ev;
  if (!eigsym(mm(tr(A), A), w, &Ev)) return false;
  V = zeros(n, n);
  s.assign(n, 0);
  for (size_t k = 0; k < n; ++k) {
    const size_t src = n - 1 - k;
    s[k] = w[src] > 0 ? std::sqrt(w[src]) : 0.0;
    for (size_t i = 0; i < n; ++i) V[i][k] = Ev[i][src];
  }
  // U: A v / s for the nonzero singular values, completed by the eigenvectors of A A'
  std::vector<double> w2;
  Mat Eu;
  if (!eigsym(mm(A, tr(A)), w2, &Eu)) return false;
  U = zeros(m, m);
  const Mat AV = mm(A, V);
  for (size_t k = 0; k < n; ++k) {
    if (s[k] > 0)
      for (size_t i = 0; i < m; ++i) U[i][k] = AV[i][k] / s[k];
    else
      for (size_t i = 0; i < m; ++i) U[i][k] = Eu[i][m - 1 - k];
  }
  // the complement: eigenvectors of A A' for its m - n smallest eigenvalues, made
  // orthogonal to the columns already placed
  size_t col = n;
  for (size_t e = 0; e < m && col < m; ++e) {
    std::vector<double> v(m);
    for (size_t i = 0; i < m; ++i) v[i] = Eu[i][e];
    for (size_t k = 0; k < col; ++k) {
      double d = 0;
      for (size_t i = 0; i < m; ++i) d += U[i][k] * v[i];
      for (size_t i = 0; i < m; ++i) v[i] -= d * U[i][k];
    }
    double nrm = 0;
    for (double x : v) nrm += x * x;
    nrm = std::sqrt(nrm);
    if (nrm < 1e-8) continue;
    for (size_t i = 0; i < m; ++i) U[i][col] = v[i] / nrm;
    ++col;
  }
  return col == m;
}

// ── the variance of the moments (ivreg2's S) ─────────────────────────────────
struct VceSpec {
  bool robust = false;
  int nclust = 0;
  std::vector<int> c1, c2, c12;  // dense cluster ids per sample row
  int g1 = 0, g2 = 0, g12 = 0;
  std::string kernel;  // canonical kernel name; empty: no kernel
  double bw = 0;
  std::vector<int> panel;   // dense panel id per sample row (0 when not a panel)
  std::vector<double> tm;   // time per sample row
  double tdelta = 1;
  bool clusterOnTime = false;  // kernel with cluster(tvar): Driscoll-Kraay
  bool twoWayKernel = false;   // kernel with cluster(ivar tvar): c1 holds the panels
  bool nonIid() const { return robust || nclust > 0 || !kernel.empty(); }
};

// the kernel weight at lag j (ivreg2's kernels; x = j / bw)
double kernelWeight(const std::string& k, double j, double bw) {
  const double x = j / bw;
  const double pi = M_PI;
  if (k == "Bartlett") return x <= 1 ? 1 - x : 0;
  if (k == "Truncated") return x <= 1 ? 1 : 0;
  if (k == "Parzen") {
    if (x <= 0.5) return 1 - 6 * x * x + 6 * x * x * x;
    return x <= 1 ? 2 * std::pow(1 - x, 3) : 0;
  }
  if (k == "Tukey-Hanning") return x <= 1 ? 0.5 * (1 + std::cos(pi * x)) : 0;
  if (k == "Tukey-Hamming") return x <= 1 ? 0.54 + 0.46 * std::cos(pi * x) : 0;
  if (k == "Quadratic Spectral") {
    if (x == 0) return 1;
    const double a = 6 * pi * x / 5;
    return 25 / (12 * pi * pi * x * x) * (std::sin(a) / a - std::cos(a));
  }
  if (k == "Daniell") return x == 0 ? 1 : std::sin(pi * x) / (pi * x);
  if (k == "Tent") return x == 0 ? 1 : 2 * (1 - std::cos(x)) / (x * x);
  return 0;
}
bool kernelAllLags(const std::string& k) {
  return k == "Quadratic Spectral" || k == "Daniell" || k == "Tent";
}

// S for the residual columns E (N x m) and moments Z (N x L): an (m L) square
// matrix in vec(Z'E) order. `c` holds wf*w per row, `fw` marks frequency weights.
Mat omega(const Mat& E, const Mat& Z, const std::vector<double>& c, bool fw, double N,
          double dofminus, const VceSpec& v) {
  const size_t n = Z.size(), m = nc(E), L = nc(Z), D = m * L;
  auto moment = [&](size_t i, std::vector<double>& g) {
    g.assign(D, 0.0);
    for (size_t a = 0; a < m; ++a)
      for (size_t l = 0; l < L; ++l) g[a * L + l] = E[i][a] * Z[i][l];
  };
  Mat S = zeros(D, D);
  std::vector<double> g;
  if (!v.nonIid()) {
    const Mat sig = scale(wcross(E, c, E), 1.0 / (N - dofminus));
    const Mat QZZ = scale(wcross(Z, c, Z), 1.0 / N);
    return kron(sig, QZZ);
  }
  auto clusterS = [&](const std::vector<int>& id, int G) {
    Mat H = zeros(static_cast<size_t>(G), D);
    for (size_t i = 0; i < n; ++i) {
      moment(i, g);
      for (size_t d = 0; d < D; ++d) H[static_cast<size_t>(id[i])][d] += c[i] * g[d];
    }
    std::vector<DD> acc(D * D);
    for (const auto& h : H)
      for (size_t p = 0; p < D; ++p) {
        if (h[p] == 0) continue;
        for (size_t q = 0; q < D; ++q) acc[p * D + q].addProd(h[p], h[q]);
      }
    Mat C = zeros(D, D);
    for (size_t p = 0; p < D; ++p)
      for (size_t q = 0; q < D; ++q) C[p][q] = acc[p * D + q].value();
    return C;
  };
  if (v.kernel.empty()) {
    if (v.nclust == 0) {
      std::vector<DD> acc(D * D);
      for (size_t i = 0; i < n; ++i) {
        moment(i, g);
        const double s = fw ? c[i] : c[i] * c[i];
        for (size_t p = 0; p < D; ++p) {
          if (g[p] == 0) continue;
          const double sg = s * g[p];
          for (size_t q = 0; q < D; ++q) acc[p * D + q].addProd(sg, g[q]);
        }
      }
      for (size_t p = 0; p < D; ++p)
        for (size_t q = 0; q < D; ++q) S[p][q] = acc[p * D + q].value();
      return scale(S, 1.0 / (N - dofminus));
    }
    S = clusterS(v.c1, v.g1);
    if (v.nclust == 2) {
      S = addm(S, clusterS(v.c2, v.g2));
      S = addm(S, clusterS(v.c12, v.g12), -1.0);
    }
    return scale(S, 1.0 / N);
  }
  // kernel: per unit (an observation, or a time period's cluster sum) its moment
  // vector, a panel and a time; Gamma_j over the pairs at time distance j.
  // `onTime`: the units are the time periods' sums (clustering on time); `het`: the
  // heteroskedastic form (else the AC form). Unscaled.
  auto kernelSum = [&](bool onTime, bool het) -> Mat {
  Mat S = zeros(D, D);
  struct Unit {
    int panel;
    double t;
    std::vector<double> u;
  };
  std::vector<Unit> units;
  if (onTime) {
    std::map<double, size_t> at;
    for (size_t i = 0; i < n; ++i) {
      moment(i, g);
      auto it = at.find(v.tm[i]);
      if (it == at.end()) {
        it = at.emplace(v.tm[i], units.size()).first;
        units.push_back({0, v.tm[i], std::vector<double>(D, 0.0)});
      }
      for (size_t d = 0; d < D; ++d) units[it->second].u[d] += c[i] * g[d];
    }
  } else {
    units.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      moment(i, g);
      for (auto& x : g) x *= c[i];
      units.push_back({v.panel.empty() ? 0 : v.panel[i], v.tm[i], g});
    }
  }
  double tmin = std::numeric_limits<double>::infinity(), tmax = -tmin;
  for (const auto& u : units) {
    tmin = std::min(tmin, u.t);
    tmax = std::max(tmax, u.t);
  }
  const double T = std::round((tmax - tmin) / v.tdelta) + 1;
  std::map<std::pair<int, double>, size_t> byPT;
  for (size_t k = 0; k < units.size(); ++k) byPT.emplace(std::make_pair(units[k].panel, units[k].t), k);
  // the homoskedastic (AC) form: Gamma_j = (sum e_t e_{t-j} / N) (sum z_t z_{t-j}' / N)
  // for one residual column
  const int maxLag = kernelAllLags(v.kernel) ? static_cast<int>(T) - 1
                                             : static_cast<int>(std::min(T - 1, std::floor(v.bw)));
  for (int j = 0; j <= maxLag; ++j) {
    const double kw = j == 0 ? 1.0 : kernelWeight(v.kernel, j, v.bw);
    if (kw == 0) continue;
    Mat G = zeros(D, D);
    if (het) {
      for (const auto& u : units) {
        auto it = byPT.find(std::make_pair(u.panel, u.t - j * v.tdelta));
        if (it == byPT.end()) continue;
        const auto& w = units[it->second].u;
        for (size_t p = 0; p < D; ++p) {
          if (u.u[p] == 0) continue;
          for (size_t q = 0; q < D; ++q) G[p][q] += u.u[p] * w[q];
        }
      }
    } else {
      // AC: the residual autocovariance times the moments' cross product at lag j
      Mat ee = zeros(m, m), zz = zeros(L, L);
      for (size_t i = 0; i < n; ++i) {
        auto it = byPT.find(std::make_pair(v.panel.empty() ? 0 : v.panel[i], v.tm[i] - j * v.tdelta));
        if (it == byPT.end()) continue;
        const size_t k = it->second;
        for (size_t a = 0; a < m; ++a)
          for (size_t b = 0; b < m; ++b) ee[a][b] += c[i] * E[i][a] * c[k] * E[k][b];
        for (size_t p = 0; p < L; ++p)
          for (size_t q = 0; q < L; ++q) zz[p][q] += c[i] * Z[i][p] * c[k] * Z[k][q];
      }
      G = kron(scale(ee, 1.0 / N), scale(zz, 1.0 / N));
      G = scale(G, N);
    }
    if (j == 0) {
      S = addm(S, G);
    } else {
      S = addm(S, G, kw);
      S = addm(S, tr(G), kw);
    }
  }
  return S;
  };
  if (v.clusterOnTime) return scale(kernelSum(true, true), 1.0 / N);
  // two-way clustering on the panel and on time with a kernel (ivreg2's cluster and
  // kernel-robust variance after Thompson 2009): the panel-clustered S, plus the
  // time-clustered kernel S, less the heteroskedastic within-panel kernel S that both
  // count; over N
  if (v.twoWayKernel) {
    Mat S2 = addm(clusterS(v.c1, v.g1), kernelSum(true, true));
    S2 = addm(S2, kernelSum(false, true), -1.0);
    return scale(S2, 1.0 / N);
  }
  return scale(kernelSum(false, v.robust), 1.0 / (N - dofminus));
}

// ── estimation ──────────────────────────────────────────────────────────────
struct Design {
  std::vector<double> y;
  Mat X, Z;      // X: endog, exog, constant; Z: excluded, exog, constant
  size_t K1 = 0, L1 = 0;
  bool cons = true;
  std::vector<double> c;  // wf * w per row
  bool fw = false;
  double N = 0;           // effective N (sum of weights for fw/iw)
};
struct FitOut {
  std::vector<double> b, e;
  Mat V, S, W;
  bool hasW = true;
  double rss = kNaN, sigmasq = kNaN, j = kNaN, lambda = kNaN, k = kNaN;
  double rankS = kNaN, rankV = kNaN;
  int err = 0;  // a Stata refusal code (506: S not of full rank for efficient GMM)
};

struct EstSpec {
  std::string est = "iv";  // iv | gmm2s | liml | kclass | cue
  double fuller = 0, kclass = 0;
  bool coviv = false;
  double dofminus = 0;
  const Mat* smatrix = nullptr;  // a supplied S (the orthog()/endog() recursion)
};

std::vector<double> resid(const Design& d, const std::vector<double>& b) {
  std::vector<double> e(d.y.size());
  for (size_t i = 0; i < d.y.size(); ++i) {
    double xb = 0;
    for (size_t k = 0; k < b.size(); ++k) xb += d.X[i][k] * b[k];
    e[i] = d.y[i] - xb;
  }
  return e;
}
double wss(const std::vector<double>& e, const std::vector<double>& c) {
  DD s;
  for (size_t i = 0; i < e.size(); ++i) s.addProd(c[i] * e[i], e[i]);
  return s.value();
}
std::vector<double> col0(const Mat& A) {
  std::vector<double> v(A.size());
  for (size_t i = 0; i < A.size(); ++i) v[i] = A[i][0];
  return v;
}
size_t rankOf(const Mat& A) { return A.size() - diag0cnt(inv(A)); }

// J = N gbar' S^-1 gbar at the residuals e
double jstat(const Design& d, const std::vector<double>& e, const Mat& S) {
  const Mat gbar = scale(wcross(d.Z, d.c, colv(e)), 1.0 / d.N);
  return d.N * mm(tr(gbar), solve(S, gbar))[0][0];
}

FitOut fitIvreg2(const Design& d, const EstSpec& es, const VceSpec& vs) {
  FitOut f;
  const double N = d.N;
  const size_t K = nc(d.X), L = nc(d.Z);
  const Mat QZZ = scale(wcross(d.Z, d.c, d.Z), 1.0 / N);
  const Mat QXX = scale(wcross(d.X, d.c, d.X), 1.0 / N);
  const Mat QXZ = scale(wcross(d.X, d.c, d.Z), 1.0 / N);
  const Mat QZy = scale(wcross(d.Z, d.c, colv(d.y)), 1.0 / N);
  const Mat QXy = scale(wcross(d.X, d.c, colv(d.y)), 1.0 / N);
  const Mat QZZinv = inv(QZZ);
  // overidentified: rank(Z'Z) > rank(X'X), as ivreg2 counts it (a regressor the absorbed
  // effects annihilate leaves X'X rank-deficient and the model overidentified: bank
  // 073412864 `ivreghdfe fatal unemp (x=spirits), absorb(sid)` with x = sid, J 7.754)
  const bool overIdentified = rankOf(QZZ) > rankOf(QXX);
  auto finish = [&](const std::vector<double>& b) {
    f.b = b;
    f.e = resid(d, b);
    f.rss = wss(f.e, d.c);
    f.sigmasq = f.rss / (N - es.dofminus);
  };
  // efficient GMM with weight S^-1: b = (QXZ S^-1 QZX)^-1 QXZ S^-1 QZy, V = (QXZ S^-1 QZX)^-1 / N
  auto efficientGmm = [&](const Mat& S, std::vector<double>& b, Mat& V) {
    const Mat sInvZX = solve(S, tr(QXZ));
    Mat xsx = mm(QXZ, sInvZX);
    symmetrize(xsx);
    const Mat bb = solve(xsx, mm(QXZ, solve(S, QZy)));
    b = col0(bb);
    V = scale(inv(xsx), 1.0 / N);
  };
  if (es.est == "liml" || es.est == "kclass") {
    // [y X1], its projection residual on Z and on the included exogenous X2
    const size_t K1 = d.K1, K2 = K - K1;
    Mat Y = zeros(d.y.size(), K1 + 1), X2 = zeros(d.y.size(), K2);
    for (size_t i = 0; i < d.y.size(); ++i) {
      Y[i][0] = d.y[i];
      for (size_t k = 0; k < K1; ++k) Y[i][k + 1] = d.X[i][k];
      for (size_t k = 0; k < K2; ++k) X2[i][k] = d.X[i][K1 + k];
    }
    double lambda = kNaN;
    if (es.est == "liml") {
      const Mat QYY = scale(wcross(Y, d.c, Y), 1.0 / N);
      const Mat QZY = scale(wcross(d.Z, d.c, Y), 1.0 / N);
      Mat QWW = addm(QYY, mm(tr(QZY), solve(QZZ, QZY)), -1.0);
      symmetrize(QWW);
      Mat QWW1 = QYY;
      if (K2 > 0) {
        const Mat Q22 = scale(wcross(X2, d.c, X2), 1.0 / N);
        const Mat Q2Y = scale(wcross(X2, d.c, Y), 1.0 / N);
        QWW1 = addm(QYY, mm(tr(Q2Y), solve(Q22, Q2Y)), -1.0);
        symmetrize(QWW1);
      }
      const Mat M = powsym(QWW, -0.5);
      std::vector<double> ev;
      if (M.empty() || !eigsym(mm(M, mm(QWW1, M)), ev, nullptr)) {
        f.err = 498;
        return f;
      }
      lambda = *std::min_element(ev.begin(), ev.end());
      if (L == K) lambda = 1;
    } else if (L == K) {
      lambda = 1;
    }
    double k;
    if (es.fuller > 0) {
      if (es.fuller > N - static_cast<double>(L)) {
        f.err = 3351;
        return f;
      }
      k = lambda - es.fuller / (N - static_cast<double>(L));
    } else if (es.kclass > 0) {
      k = es.kclass;
    } else {
      k = lambda;
    }
    // pzx = QZZ^-1 QZX (X on Z); xkx = (1-k) QXX + k QXZ pzx
    const Mat pzx = solve(QZZ, tr(QXZ));
    Mat xkx = addm(scale(QXX, 1 - k), mm(QXZ, pzx), k);
    symmetrize(xkx);
    const Mat pzy = solve(QZZ, QZy);
    const Mat xkxInvXZ = solve(xkx, QXZ);
    const Mat xkxInvXy = solve(xkx, QXy);
    const Mat bb = addm(scale(xkxInvXy, 1 - k), mm(xkxInvXZ, pzy), k);
    finish(col0(bb));
    f.lambda = lambda;
    f.k = k;
    f.hasW = false;
    f.S = omega(colv(f.e), d.Z, d.c, d.fw, N, es.dofminus, vs);
    if (!vs.nonIid()) {
      if (!es.coviv) {
        f.V = scale(inv(xkx), f.sigmasq / N);
      } else {
        Mat xpx = mm(QXZ, pzx);
        symmetrize(xpx);
        f.V = scale(inv(xpx), f.sigmasq / N);
      }
      f.j = overIdentified ? jstat(d, f.e, f.S) : 0.0;
    } else {
      // the sandwich of the estimator's weights on the moments around S
      if (!es.coviv) {
        const Mat momentWeights = solve(QZZ, tr(xkxInvXZ));
        f.V = scale(mm(tr(momentWeights), mm(f.S, momentWeights)), 1.0 / N);
      } else {
        Mat xpx = mm(QXZ, pzx);
        symmetrize(xpx);
        const Mat ivWeights = solve(xpx, tr(pzx));
        f.V = scale(mm(ivWeights, mm(f.S, tr(ivWeights))), 1.0 / N);
      }
      if (overIdentified) {
        std::vector<double> b2;
        Mat V2;
        efficientGmm(f.S, b2, V2);
        f.j = jstat(d, resid(d, b2), f.S);
      } else {
        f.j = 0;
      }
    }
    symmetrize(f.V);
    f.rankS = static_cast<double>(rankOf(f.S));
    f.rankV = static_cast<double>(rankOf(f.V));
    return f;
  }
  if (es.smatrix != nullptr) {
    // efficient GMM on a supplied S
    std::vector<double> b;
    Mat V;
    efficientGmm(*es.smatrix, b, V);
    finish(b);
    f.S = *es.smatrix;
    f.W = inv(f.S);
    f.V = V;
    f.j = overIdentified ? jstat(d, f.e, f.S) : 0.0;
    f.rankS = static_cast<double>(L - diag0cnt(f.W));
    f.rankV = static_cast<double>(K - diag0cnt(f.V));
    return f;
  }
  // IV (OLS when X = Z)
  const Mat pzx = solve(QZZ, tr(QXZ));
  Mat xpx = mm(QXZ, pzx);
  symmetrize(xpx);
  const Mat ivCoef = solve(xpx, mm(QXZ, solve(QZZ, QZy)));
  finish(col0(ivCoef));
  // 2SLS is the efficient GMM estimator when the errors are i.i.d.
  const bool efficientIv = !vs.nonIid() && es.est == "iv";
  if (efficientIv) {
    f.S = scale(QZZ, f.sigmasq);
    f.W = scale(QZZinv, 1.0 / f.sigmasq);
    f.V = scale(inv(xpx), f.sigmasq / N);
    f.j = overIdentified ? jstat(d, f.e, f.S) : 0.0;
    f.rankS = static_cast<double>(L - diag0cnt(QZZinv));
    f.rankV = static_cast<double>(K - diag0cnt(f.V));
    return f;
  }
  f.W = scale(QZZinv, 1.0 / f.sigmasq);
  f.S = omega(colv(f.e), d.Z, d.c, d.fw, N, es.dofminus, vs);
  if (es.est == "iv") {
    // inefficient IV: the sandwich around S
    const Mat ivWeights = mm(inv(xpx), mm(QXZ, QZZinv));
    f.V = scale(mm(ivWeights, mm(f.S, tr(ivWeights))), 1.0 / N);
    symmetrize(f.V);
    f.rankV = static_cast<double>(rankOf(f.V));
    f.rankS = static_cast<double>(rankOf(f.S));
    if (overIdentified) {
      std::vector<double> b2;
      Mat V2;
      efficientGmm(f.S, b2, V2);
      f.j = jstat(d, resid(d, b2), f.S);
    } else {
      f.j = 0;
    }
    return f;
  }
  // two-step efficient GMM (and CUE's starting point)
  const Mat Wg = inv(f.S);
  const size_t rS = L - diag0cnt(Wg);
  if (rS < L) {
    f.err = 506;
    return f;
  }
  std::vector<double> b;
  Mat V;
  efficientGmm(f.S, b, V);
  finish(b);
  f.W = Wg;
  f.V = V;
  f.rankS = static_cast<double>(rS);
  f.rankV = static_cast<double>(K - diag0cnt(V));
  f.j = overIdentified ? jstat(d, f.e, f.S) : 0.0;
  if (es.est != "cue") return f;
  // CUE: minimise J(b) = N gbar(b)' S(b)^-1 gbar(b), S re-estimated at each b;
  // Newton steps on a numerical gradient and Hessian from the two-step estimate
  // J is invariant to a nonsingular recombination of the instruments: it is evaluated
  // on orthonormalised ones (Z L'^-1, QZZ = L L'), where S is well conditioned
  Design dz = d;
  {
    Mat Lc;
    if (chol(QZZ, Lc)) {
      const Mat LiT = luinv(tr(Lc));
      if (!LiT.empty()) dz.Z = mm(d.Z, LiT);
    }
  }
  auto Jof = [&](const std::vector<double>& bb) {
    const std::vector<double> e = resid(dz, bb);
    const Mat S = omega(colv(e), dz.Z, dz.c, dz.fw, N, es.dofminus, vs);
    return jstat(dz, e, S);
  };
  // the parameters are stepped on the scale of their two-step standard errors, so
  // the difference quotients are well conditioned whatever the regressors' units
  std::vector<double> bc = f.b;
  std::vector<double> sdv(K);
  for (size_t a = 0; a < K; ++a) {
    const double s = V[a][a] > 0 ? std::sqrt(V[a][a]) : 0.0;
    sdv[a] = s > 0 ? s : 1e-4 * std::max(1.0, std::fabs(bc[a]));
  }
  double J0 = Jof(bc);
  for (int it = 0; it < 200; ++it) {
    std::vector<double> gr(K);
    Mat H = zeros(K, K);
    std::vector<double> h(K);
    for (size_t a = 0; a < K; ++a) h[a] = 1e-3 * sdv[a];
    for (size_t a = 0; a < K; ++a) {
      auto bp = bc, bm = bc;
      bp[a] += h[a];
      bm[a] -= h[a];
      const double fp = Jof(bp), fm = Jof(bm);
      H[a][a] = (fp - 2 * J0 + fm) / (h[a] * h[a]);
      // the gradient on a far smaller difference: the criterion bends sharply across
      // its valley, so the wide quotient that serves the Hessian biases the slope
      auto gp = bc, gm = bc;
      const double hg = 1e-6 * sdv[a];
      gp[a] += hg;
      gm[a] -= hg;
      gr[a] = (Jof(gp) - Jof(gm)) / (2 * hg);
      for (size_t c2 = 0; c2 < a; ++c2) {
        auto bpp = bc, bpm = bc, bmp = bc, bmm = bc;
        bpp[a] += h[a]; bpp[c2] += h[c2];
        bpm[a] += h[a]; bpm[c2] -= h[c2];
        bmp[a] -= h[a]; bmp[c2] += h[c2];
        bmm[a] -= h[a]; bmm[c2] -= h[c2];
        H[a][c2] = H[c2][a] = (Jof(bpp) - Jof(bpm) - Jof(bmp) + Jof(bmm)) / (4 * h[a] * h[c2]);
      }
    }
    // the Newton step solved on the standard-error scale
    Mat Hs = H;
    std::vector<double> gs(K);
    for (size_t a = 0; a < K; ++a) {
      gs[a] = gr[a] * sdv[a];
      for (size_t c2 = 0; c2 < K; ++c2) Hs[a][c2] = H[a][c2] * sdv[a] * sdv[c2];
    }
    // a modified Newton step: the Hessian's eigenvalues taken in absolute value (and
    // floored), so the step always descends
    Mat step = zeros(K, 1);
    {
      std::vector<double> ev;
      Mat Ev;
      if (eigsym(Hs, ev, &Ev)) {
        double mx = 0;
        for (double x : ev) mx = std::max(mx, std::fabs(x));
        for (size_t k = 0; k < K; ++k) {
          const double lam = std::max(std::fabs(ev[k]), 1e-8 * mx);
          double proj = 0;
          for (size_t a = 0; a < K; ++a) proj += Ev[a][k] * gs[a];
          for (size_t a = 0; a < K; ++a) step[a][0] += Ev[a][k] * proj / lam;
        }
      } else {
        step = solve(Hs, colv(gs));
      }
    }
    for (size_t a = 0; a < K; ++a) step[a][0] *= sdv[a];
    // the step length minimising the parabola through t = 0, 1, 2 along the
    // Newton direction (the criterion is far from quadratic away from the optimum),
    // halved back while it does not descend
    auto at = [&](double t) {
      std::vector<double> bb = bc;
      for (size_t a = 0; a < K; ++a) bb[a] -= t * step[a][0];
      return bb;
    };
    double t = 1.0, Jn = Jof(at(1.0));
    {
      const double f2 = Jof(at(2.0));
      const double qa = (f2 - 2 * Jn + J0) / 2, qb = Jn - J0 - qa;
      double best = Jn;
      if (f2 < best) {
        best = f2;
        t = 2.0;
      }
      if (qa > 0) {
        const double ts = std::min(10.0, std::max(0.05, -qb / (2 * qa)));
        const double fs = Jof(at(ts));
        if (fs < best) {
          best = fs;
          t = ts;
        }
      }
      Jn = best;
    }
    std::vector<double> bn = at(t);
    for (int ls = 0; ls < 30 && !(Jn <= J0); ++ls) {
      t *= 0.5;
      bn = at(t);
      Jn = Jof(bn);
    }
    if (!(Jn <= J0)) break;
    double rel = 0;
    for (size_t a = 0; a < K; ++a) rel = std::max(rel, std::fabs(bn[a] - bc[a]) / sdv[a]);
    bc = bn;
    J0 = Jn;
    if (rel < 1e-10) break;
  }
  finish(bc);
  f.S = omega(colv(f.e), d.Z, d.c, d.fw, N, es.dofminus, vs);
  f.W = inv(f.S);
  Mat V2;
  std::vector<double> bdummy;
  efficientGmm(f.S, bdummy, V2);
  f.V = V2;
  f.j = jstat(d, f.e, f.S);
  f.rankS = static_cast<double>(L - diag0cnt(f.W));
  f.rankV = static_cast<double>(K - diag0cnt(f.V));
  return f;
}

// ── rank tests: Anderson / Cragg-Donald and Kleibergen-Paap (2006) ───────────
struct RankOut {
  bool ok = false;
  double chi2 = kNaN;
  std::vector<double> ccorr;  // descending
};
// A second-moment matrix Q = L L' (Cholesky) with (L')^-1: multiplying the
// coefficients of Y on Z by Lz' on the left and (Ly')^-1 on the right gives the matrix
// whose singular values are the canonical correlations (Kleibergen and Paap 2006, sec. 2).
struct Whitened {
  Mat root;      // L
  Mat rootInvT;  // (L')^-1
};
bool whiten(const Mat& Q, Whitened& w) {
  if (!chol(Q, w.root)) return false;
  w.rootInvT = luinv(tr(w.root));
  return !w.rootInvT.empty();
}
// Under i.i.d. errors the statistic is N times a sum over the squared canonical
// correlations r (smallest first): r, or r / (1 - r) for the Wald form; the smallest
// one alone for the test of rank K1-1, all of them for the test of rank 0.
double eigenRankSum(const std::vector<double>& s, bool full, bool wald) {
  std::vector<double> ev(s.size());
  for (size_t k = 0; k < s.size(); ++k) ev[k] = s[k] * s[k];
  std::sort(ev.begin(), ev.end());
  double sum = 0;
  if (full) {
    sum = wald ? ev.front() / (1 - ev.front()) : ev.front();
  } else {
    for (double v : ev) sum += wald ? v / (1 - v) : v;
  }
  return sum;
}
// The test of rank 0 under a robust variance: N gbar' momentVar^-1 gbar with
// gbar = vec(Z'Y)/N.
double rankZeroStat(const Mat& Y, const Mat& Z, const std::vector<double>& c, double N,
                    const Mat& momentVar) {
  const size_t n = Y.size(), K1 = nc(Y), L1 = nc(Z);
  std::vector<double> gb(K1 * L1, 0.0);
  for (size_t i = 0; i < n; ++i)
    for (size_t a = 0; a < K1; ++a)
      for (size_t l = 0; l < L1; ++l) gb[a * L1 + l] += c[i] * Y[i][a] * Z[i][l] / N;
  const Mat g = colv(gb);
  return mm(tr(g), mm(inv(momentVar), g))[0][0] * N;
}
// The Kleibergen-Paap rk statistic of rank K1-1 under a robust variance. With the SVD
// Theta = U S V' split after its first K1-1 columns, the paper's A_q and B_q project
// Theta on the directions of its smallest singular value; the statistic is
// N lambda' Omega^-1 lambda with lambda = (B_q kron A_q') vec(Theta) and Omega its
// variance, from the variance of the moments transformed as Theta is. NaN when a block
// of U or V cannot be inverted.
double kpLastRankStat(const Mat& theta, const Mat& U, const Mat& Vsv, const Whitened& wy,
                      const Whitened& wz, const Mat& momentVar, double N) {
  const size_t K1 = nc(theta), L1 = theta.size(), kk = K1 - 1;
  const Mat whitenKron = kron(tr(wy.rootInvT), tr(wz.rootInvT));
  Mat thetaVar = mm(whitenKron, mm(momentVar, tr(whitenKron)));
  symmetrize(thetaVar);
  const Mat uTop = sub(U, 0, kk, kk, L1), uBottom = sub(U, kk, L1, kk, L1);
  const Mat vTop = sub(Vsv, 0, kk, kk, K1), vBottom = sub(Vsv, kk, K1, kk, K1);
  Mat uu = mm(uBottom, tr(uBottom)), vv = mm(vBottom, tr(vBottom));
  const Mat uRoot = powsym(uu, 0.5), vRoot = powsym(vv, 0.5);
  const Mat uBottomInv = luinv(uBottom), vBottomInvT = luinv(tr(vBottom));
  if (uBottomInv.empty() || vBottomInvT.empty()) return kNaN;
  Mat uRight = zeros(L1, L1 - kk), vRight = zeros(K1, K1 - kk);
  for (size_t i = 0; i < kk; ++i) uRight[i] = uTop[i];
  for (size_t i = kk; i < L1; ++i) uRight[i] = uBottom[i - kk];
  for (size_t i = 0; i < kk; ++i) vRight[i] = vTop[i];
  for (size_t i = kk; i < K1; ++i) vRight[i] = vBottom[i - kk];
  const Mat aPerp = mm(uRight, mm(uBottomInv, uRoot));
  const Mat bPerp = mm(vRoot, mm(vBottomInvT, tr(vRight)));
  const Mat proj = kron(bPerp, tr(aPerp));
  std::vector<double> vecTheta(L1 * K1);
  for (size_t a = 0; a < K1; ++a)
    for (size_t l = 0; l < L1; ++l) vecTheta[a * L1 + l] = theta[l][a];
  const Mat lambdaQ = mm(proj, colv(vecTheta));
  Mat lambdaQVar = mm(proj, mm(thetaVar, tr(proj)));
  symmetrize(lambdaQVar);
  return mm(tr(lambdaQ), mm(inv(lambdaQVar), lambdaQ))[0][0] * N;
}
// Y (N x K1) and Z (N x L1, L1 >= K1), the columns of P (and the constant when
// `cons`) partialled out. `full`: the test of rank K1-1 (else rank 0).
// `wald`: residual-based variance. The statistic is normalised by N.
RankOut rankTest(Mat Y, Mat Z, const Mat& P, bool cons, const std::vector<double>& c, bool fw,
                 double N, const VceSpec& vs, bool full, bool wald) {
  RankOut r;
  const size_t n = Y.size(), K1 = nc(Y), L1 = nc(Z);
  if (K1 == 0 || L1 < K1) return r;
  auto partialOut = [&](Mat& A) {
    const size_t a = nc(A);
    if (cons) {
      double sw = 0;
      std::vector<double> mean(a, 0.0);
      for (size_t i = 0; i < n; ++i) {
        sw += c[i];
        for (size_t k = 0; k < a; ++k) mean[k] += c[i] * A[i][k];
      }
      for (auto& v : mean) v /= sw;
      for (size_t i = 0; i < n; ++i)
        for (size_t k = 0; k < a; ++k) A[i][k] -= mean[k];
    }
    if (nc(P) == 0) return;
    Mat Pp = P;
    if (cons) {
      double sw = 0;
      std::vector<double> mean(nc(P), 0.0);
      for (size_t i = 0; i < n; ++i) {
        sw += c[i];
        for (size_t k = 0; k < nc(P); ++k) mean[k] += c[i] * P[i][k];
      }
      for (size_t i = 0; i < n; ++i)
        for (size_t k = 0; k < nc(P); ++k) Pp[i][k] -= mean[k] / sw;
    }
    const Mat coef = solve(wcross(Pp, c, Pp), wcross(Pp, c, A));
    const Mat fit = mm(Pp, coef);
    for (size_t i = 0; i < n; ++i)
      for (size_t k = 0; k < a; ++k) A[i][k] -= fit[i][k];
  };
  partialOut(Y);
  partialOut(Z);
  const Mat Qyy = scale(wcross(Y, c, Y), 1.0 / N), Qzz = scale(wcross(Z, c, Z), 1.0 / N);
  const Mat Qzy = scale(wcross(Z, c, Y), 1.0 / N);
  const Mat coefZY = solve(Qzz, Qzy);  // Y on Z
  Whitened wy, wz;
  if (!whiten(Qyy, wy) || !whiten(Qzz, wz)) return r;
  const Mat theta = mm(tr(wz.root), mm(coefZY, wy.rootInvT));
  Mat U, Vsv;
  std::vector<double> s;
  if (!fullsvd(theta, U, s, Vsv)) return r;
  r.ccorr = s;
  if (!vs.nonIid()) {
    r.chi2 = N * eigenRankSum(s, full, wald);
  } else {
    // the variance of the moments from Y itself (LM) or from Y's residuals on Z (Wald)
    Mat resid = Y;
    if (wald) {
      const Mat fit = mm(Z, coefZY);
      for (size_t i = 0; i < n; ++i)
        for (size_t k = 0; k < K1; ++k) resid[i][k] -= fit[i][k];
    }
    const Mat momentVar = omega(resid, Z, c, fw, N, 0.0, vs);
    r.chi2 = !full || K1 == 1 ? rankZeroStat(Y, Z, c, N, momentVar)
                              : kpLastRankStat(theta, U, Vsv, wy, wz, momentVar, N);
  }
  r.ok = std::isfinite(r.chi2);
  return r;
}

// ── data: names, columns, the design ────────────────────────────────────────
std::string fmtLevel(double v) {
  char b[64];
  std::snprintf(b, sizeof(b), "%.15g", v);
  return b;
}
std::string lowerS(std::string s) { return strutil::lower(s); }

struct Frame {
  SessionState* session = nullptr;
  Datastore* ds = nullptr;
  std::vector<int64_t> rows;
  const double* pv = nullptr;  // panel variable (full data)
  const double* tv = nullptr;  // time variable (full data)
  double delta = 1;
  std::map<std::pair<double, double>, int64_t> pt;  // (panel, time) -> data row
  bool ptBuilt = false;
  const double* col(const std::string& v) {
    return est_detail::f64ColumnM4(*session, v);
  }
  int64_t at(int64_t row, double shift) {  // the row at time t + shift in row's panel
    if (tv == nullptr) return -1;
    if (!ptBuilt) {
      for (int64_t i = 0; i < ds->nRows(); ++i)
        if (!std::isnan(tv[i])) pt.emplace(std::make_pair(pv ? pv[i] : 0.0, tv[i]), i);
      ptBuilt = true;
    }
    if (std::isnan(tv[row])) return -1;
    auto it = pt.find(std::make_pair(pv ? pv[row] : 0.0, tv[row] + shift * delta));
    return it == pt.end() ? -1 : it->second;
  }
};

// One parsed coefficient-style name: time-series operators (outermost first), a
// factor level (or none), base/omitted marks, and the variable.
struct NameParts {
  std::vector<std::pair<char, int>> ops;
  bool factor = false;
  double level = 0;
  bool base = false, omitted = false;
  std::string var;
};
bool parseName(const std::string& nm, NameParts& p) {
  if (nm.find('#') != std::string::npos) return false;
  std::string rest = nm;
  while (true) {
    const size_t dot = rest.find('.');
    if (dot == std::string::npos) break;
    const std::string pre = rest.substr(0, dot);
    rest = rest.substr(dot + 1);
    static const std::regex lvl(R"(^(-?[0-9]+(?:\.[0-9]+)?)(b|o|bn|ob|bo)?$)");
    static const std::regex ts(R"(^(([LlFfDdSs])([0-9]*))+$)");
    std::smatch m;
    if (std::regex_match(pre, m, lvl)) {
      p.factor = true;
      p.level = std::stod(m[1].str());
      const std::string mk = m[2].str();
      p.base = mk.find('b') != std::string::npos && mk != "bn";
      p.omitted = mk.find('o') != std::string::npos;
    } else if (pre == "o" || pre == "O" || pre == "co" || pre == "CO") {
      p.omitted = true;
    } else if (pre == "c" || pre == "C") {
    } else if (std::regex_match(pre, ts)) {
      static const std::regex one(R"(([LlFfDdSs])([0-9]*))");
      for (std::sregex_iterator it(pre.begin(), pre.end(), one), end; it != end; ++it) {
        const char op = static_cast<char>(std::toupper((*it)[1].str()[0]));
        const int k = (*it)[2].str().empty() ? 1 : std::stoi((*it)[2].str());
        p.ops.emplace_back(op, k);
      }
    } else {
      return false;
    }
  }
  p.var = rest;
  return !rest.empty();
}
// the canonical name Stata gives an operator term (L.x, L2.x, D.x, LD.x)
std::string canonOps(const std::vector<std::pair<char, int>>& ops) {
  std::string s;
  for (const auto& [op, k] : ops) {
    if (k == 0) continue;
    s += op;
    if (k != 1) s += std::to_string(k);
  }
  return s;
}

// value of a parsed name at a data row (NaN when missing)
double valueAt(Frame& fr, const NameParts& p, const double* v, int64_t row, size_t opIdx = 0) {
  if (opIdx < p.ops.size()) {
    const auto [op, k] = p.ops[opIdx];
    if (k == 0) return valueAt(fr, p, v, row, opIdx + 1);
    if (op == 'L' || op == 'F') {
      const int64_t r2 = fr.at(row, op == 'L' ? -k : k);
      return r2 < 0 ? kNaN : valueAt(fr, p, v, r2, opIdx + 1);
    }
    if (op == 'S') {
      const int64_t r2 = fr.at(row, -k);
      if (r2 < 0) return kNaN;
      return valueAt(fr, p, v, row, opIdx + 1) - valueAt(fr, p, v, r2, opIdx + 1);
    }
    // D^k: difference k times
    NameParts q = p;
    q.ops[opIdx].second = k - 1;
    const int64_t r2 = fr.at(row, -1);
    if (r2 < 0) return kNaN;
    return valueAt(fr, q, v, row, opIdx) - valueAt(fr, q, v, r2, opIdx);
  }
  const double x = v[row];
  if (p.omitted && !p.factor) return 0.0;
  if (!p.factor) return x;
  if (std::isnan(x)) return kNaN;
  return x == p.level ? 1.0 : 0.0;
}

// a term: its atoms (one, or several joined by '#')
bool parseTerm(const std::string& nm, std::vector<NameParts>& atoms) {
  atoms.clear();
  size_t s = 0;
  while (true) {
    const size_t h = nm.find('#', s);
    NameParts p;
    if (!parseName(nm.substr(s, h == std::string::npos ? std::string::npos : h - s), p)) return false;
    atoms.push_back(std::move(p));
    if (h == std::string::npos) break;
    s = h + 1;
  }
  return true;
}
// a string variable (stored as a factor column in PIET)
bool isStringVar(Frame& fr, const std::string& v) {
  try {
    return fr.ds != nullptr && fr.ds->has(v) && fr.ds->dtype(v) == "factor";
  } catch (const std::exception&) {
    return false;
  }
}
bool termHasString(Frame& fr, const std::string& nm) {
  std::vector<NameParts> a;
  if (!parseTerm(nm, a)) return false;
  for (const auto& p : a)
    if (isStringVar(fr, p.var)) return true;
  return false;
}

// a column over the sample rows for a term (the product of its atoms); false when
// it cannot be read
bool sampleColumn(Frame& fr, const std::string& nm, std::vector<double>& out) {
  std::vector<NameParts> atoms;
  if (!parseTerm(nm, atoms)) return false;
  out.assign(fr.rows.size(), 1.0);
  for (const auto& p : atoms) {
    const double* v = fr.col(p.var);
    if (v == nullptr) return false;
    if (!p.ops.empty() && fr.tv == nullptr) return false;
    for (size_t i = 0; i < fr.rows.size(); ++i) out[i] *= valueAt(fr, p, v, fr.rows[i]);
  }
  return true;
}

// A term the fit does not estimate (one Stata reads as omitted): an omitted mark on any
// atom, a lone factor level at its base, or an interaction whose atoms are all
// factor levels at their base. An interaction cell with a base atom and another atom
// off its base (or continuous) is estimated (bank 177f2363 `fvexpand i.foreign#c.mpg`:
// `0b.foreign#c.mpg 1.foreign#c.mpg`; 96caebe2: e(b) estimates `0b.foreign#c.mpg`).
bool termOmit(const std::string& nm) {
  std::vector<NameParts> a;
  if (!parseTerm(nm, a)) return false;
  bool allBase = true;
  for (const auto& p : a) {
    if (p.omitted) return true;
    if (!(p.factor && p.base)) allBase = false;
  }
  return allBase;
}
// the term without its base/omitted marks (the form ivreg2 matches lists on)
std::string stripTerm(const std::string& nm) {
  std::vector<NameParts> a;
  if (!parseTerm(nm, a)) return nm;
  std::string s;
  for (const auto& p : a) {
    std::string at;
    const std::string ops = canonOps(p.ops);
    if (p.factor) at = fmtLevel(p.level) + "." + p.var;
    else if (a.size() > 1) at = "c." + p.var;
    else at = ops.empty() ? p.var : ops + "." + p.var;
    s += (s.empty() ? "" : "#") + at;
  }
  return s;
}
// the name of a term newly found collinear: `o.x` for a variable (ivreg2 keeps the
// variable's name only), `3o.x` for a level, `0b.a#1o.b` / `1o.a#co.x` in an
// interaction (a base level keeps its mark)
std::string putOmit(const std::string& nm) {
  std::vector<NameParts> a;
  if (!parseTerm(nm, a)) return "o." + nm;
  if (a.size() == 1) {
    const auto& p = a[0];
    if (!p.factor) return "o." + p.var;
    if (p.base) return nm;
    return fmtLevel(p.level) + "o." + p.var;
  }
  std::string s;
  for (const auto& p : a) {
    std::string at;
    if (p.factor) at = fmtLevel(p.level) + (p.base ? "b." : "o.") + p.var;
    else at = "co." + p.var;
    s += (s.empty() ? "" : "#") + at;
  }
  return s;
}

// fvexpand: one atom of a typed term
struct FvAtomSpec {
  bool factor = false;
  std::string var, ops;        // ops: a continuous atom's time-series operators
  std::string rule = "first";  // the base level: first | last | freq | value | none
  double base = 0;
  bool restrict = false;  // i(numlist).x / i#.x: only the listed levels
  std::set<double> only;
  std::string spelling;
};
struct ExpStatus {
  int code = 0;  // 0 expanded, 1 a form not expanded here, 2 Stata's refusal
  std::string msg;
  int rc = 0;
};
ExpStatus expUnsupported(const std::string& tok) {
  return {1, "the term `" + tok + "` is a factor-variable or time-series form not expanded here", 0};
}
bool parseAtom(const std::string& tok, bool inInteraction, FvAtomSpec& a) {
  static const std::regex pre(
      R"(^(i|ib[0-9]+|ibn|ib\(first\)|ib\(last\)|ib\(freq\)|i[0-9]+|i\(([0-9 /]+)\)|c)\.(.+)$)",
      std::regex::icase);
  static const std::regex plain(R"(^[A-Za-z_][A-Za-z0-9_]*$)");
  a = FvAtomSpec();
  a.spelling = tok;
  std::smatch m;
  std::string rest = tok, op;
  if (std::regex_match(tok, m, pre)) {
    op = lowerS(m[1].str());
    rest = m[3].str();
  }
  if (op == "c" || (op.empty() && !inInteraction)) {
    NameParts p;
    if (!parseName(rest, p) || p.factor || p.omitted || (inInteraction && !p.ops.empty())) return false;
    a.var = p.var;
    a.ops = canonOps(p.ops);
    return true;
  }
  if (!std::regex_match(rest, plain)) return false;
  a.factor = true;
  a.var = rest;
  if (op.empty() || op == "i") return true;
  if (op == "ibn") a.rule = "none";
  else if (op == "ib(first)") a.rule = "first";
  else if (op == "ib(last)") a.rule = "last";
  else if (op == "ib(freq)") a.rule = "freq";
  else if (op.compare(0, 2, "ib") == 0) {
    a.rule = "value";
    a.base = std::stod(op.substr(2));
  } else if (op.compare(0, 2, "i(") == 0) {
    a.restrict = true;
    std::string nl = m[2].str();
    std::istringstream is(nl);
    std::string w;
    while (is >> w) {
      const size_t sl = w.find('/');
      if (sl == std::string::npos) {
        a.only.insert(std::stod(w));
      } else {
        const double lo = std::stod(w.substr(0, sl)), hi = std::stod(w.substr(sl + 1));
        for (double x = lo; x <= hi; x += 1) a.only.insert(x);
      }
    }
  } else {  // i#.x
    a.restrict = true;
    a.only.insert(std::stod(op.substr(1)));
  }
  return true;
}
// a factor atom's levels over the sample and its base
ExpStatus factorLevels(Frame& fr, const FvAtomSpec& a, std::vector<double>& lv, double& base,
                       bool& hasBase) {
  const double* v = fr.col(a.var);
  if (v == nullptr) return expUnsupported(a.spelling);
  std::map<double, double> freq;
  for (int64_t r : fr.rows)
    if (!std::isnan(v[r])) freq[v[r]] += 1;
  for (const auto& [l, n] : freq) {
    (void)n;
    if (l != std::floor(l))
      return {2, a.var + ":  factor variables may not contain noninteger values", 452};
  }
  for (const auto& [l, n] : freq) {
    (void)n;
    if (l < 0) return {2, a.var + ":  factor variables may not contain negative values", 452};
  }
  if (freq.empty()) return expUnsupported(a.spelling);
  hasBase = a.rule != "none";
  base = freq.begin()->first;
  if (a.rule == "last") base = freq.rbegin()->first;
  else if (a.rule == "value") base = a.base;
  else if (a.rule == "freq") {
    double best = -1;
    for (const auto& [l, n] : freq)
      if (n > best) {
        best = n;
        base = l;
      }
  }
  lv.clear();
  for (const auto& [l, n] : freq) {
    (void)n;
    if (!a.restrict || a.only.count(l)) lv.push_back(l);
  }
  return {};
}

// a model term's identity (its atoms, in any order): which variables, each a factor
// or continuous
std::string atomKey(const FvAtomSpec& a) {
  return (a.factor ? "F:" : "C:") + (a.ops.empty() ? std::string() : a.ops + ".") + a.var;
}
std::string subtermKey(const std::vector<FvAtomSpec>& atoms, const std::vector<size_t>& sel) {
  std::vector<std::string> k;
  for (size_t i : sel) k.push_back(atomKey(atoms[i]));
  std::sort(k.begin(), k.end());
  std::string s;
  for (const auto& x : k) s += (s.empty() ? "" : "#") + x;
  return s;
}

// fvexpand a typed token over the sample into names (base levels marked `b`). `model`:
// the terms of the list expanded with it; an interaction cell with an atom at its base
// is omitted (`0b.a#co.x`, `0b.a#1o.b`) when the term its other atoms form is in the
// list, as fvexpand marks it (`i.a##c.x` omits `0b.a#co.x`; `i.a#c.x` alone keeps
// `0b.a#c.x`: bank 177f2363). With `keysOut`, only the token's term keys are collected.
ExpStatus expandToken(Frame& fr, const std::string& tok, std::vector<std::string>& out,
                      const std::set<std::string>* model = nullptr,
                      std::set<std::string>* keysOut = nullptr) {
  static const std::regex grp(R"(^([^()#]+)\.\(([^()#]+)\)$)");
  static const std::regex tsr(R"(^([LlFfDdSs])\(([0-9]+)/([0-9]+)\)\.([A-Za-z_][A-Za-z0-9_]*)$)");
  std::smatch m;
  // i.(a b), c.(x y), L.(x y): the operator on each variable
  if (std::regex_match(tok, m, grp)) {
    std::istringstream is(m[2].str());
    std::string w;
    while (is >> w) {
      ExpStatus s = expandToken(fr, m[1].str() + "." + w, out, model, keysOut);
      if (s.code != 0) return s;
    }
    return {};
  }
  if (std::regex_match(tok, m, tsr)) {
    const char op = static_cast<char>(std::toupper(m[1].str()[0]));
    const int a = std::stoi(m[2].str()), b = std::stoi(m[3].str());
    if (fr.col(m[4].str()) == nullptr && !isStringVar(fr, m[4].str())) return expUnsupported(tok);
    for (int k = a; k <= b; ++k) {
      const std::string nm =
          k == 0 ? m[4].str() : std::string(1, op) + (k == 1 ? "" : std::to_string(k)) + "." + m[4].str();
      if (keysOut != nullptr) keysOut->insert("C:" + nm);
      else out.push_back(nm);
    }
    return {};
  }
  const bool inter = tok.find('#') != std::string::npos;
  std::vector<FvAtomSpec> atoms;
  bool factorial = false;
  if (inter) {
    factorial = tok.find("##") != std::string::npos;
    size_t s = 0;
    while (true) {
      const size_t h = tok.find('#', s);
      FvAtomSpec a;
      if (!parseAtom(tok.substr(s, h == std::string::npos ? std::string::npos : h - s), true, a))
        return expUnsupported(tok);
      atoms.push_back(a);
      if (h == std::string::npos) break;
      if (factorial) {
        if (h + 1 >= tok.size() || tok[h + 1] != '#') return expUnsupported(tok);
        s = h + 2;
      } else {
        s = h + 1;
      }
    }
    if (atoms.size() > 8) return expUnsupported(tok);
  } else {
    FvAtomSpec a;
    if (!parseAtom(tok, false, a)) return expUnsupported(tok);
    atoms.push_back(a);
  }
  // the subterms: the term itself, or every combination of its atoms (A##B: A, B, A#B)
  std::vector<std::vector<size_t>> subs;
  if (!factorial) {
    std::vector<size_t> all;
    for (size_t k = 0; k < atoms.size(); ++k) all.push_back(k);
    subs.push_back(all);
  } else {
    std::set<std::vector<std::string>> seen;
    for (unsigned mask = 1; mask < (1u << atoms.size()); ++mask) {
      std::vector<size_t> s;
      std::vector<std::string> id;
      for (size_t k = 0; k < atoms.size(); ++k)
        if (mask & (1u << k)) {
          s.push_back(k);
          id.push_back(atoms[k].spelling);
        }
      if (seen.insert(id).second) subs.push_back(s);
    }
  }
  if (keysOut != nullptr) {
    for (const auto& s : subs) keysOut->insert(subtermKey(atoms, s));
    return {};
  }
  // each factor atom's levels; a continuous atom must be a variable
  std::vector<std::vector<double>> lv(atoms.size());
  std::vector<double> base(atoms.size(), 0);
  std::vector<char> hasBase(atoms.size(), 0);
  for (size_t k = 0; k < atoms.size(); ++k) {
    if (atoms[k].factor) {
      bool hb = false;
      ExpStatus s = factorLevels(fr, atoms[k], lv[k], base[k], hb);
      if (s.code != 0) return s;
      hasBase[k] = hb ? 1 : 0;
    } else if (fr.col(atoms[k].var) == nullptr && !isStringVar(fr, atoms[k].var)) {
      return expUnsupported(tok);
    }
  }
  for (const auto& s : subs) {
    if (s.size() == 1 && !atoms[s[0]].factor) {
      const auto& a = atoms[s[0]];
      out.push_back(a.ops.empty() ? a.var : a.ops + "." + a.var);
      continue;
    }
    // the cells, the first atom's level varying slowest
    std::vector<size_t> pos(s.size(), 0);
    bool empty = false;
    for (size_t q = 0; q < s.size(); ++q)
      if (atoms[s[q]].factor && lv[s[q]].empty()) empty = true;
    if (empty) continue;
    while (true) {
      // an interaction cell with a base atom is omitted when the term of its other
      // atoms is in the list
      bool omitCell = false;
      if (s.size() > 1) {
        std::vector<size_t> rest;
        bool anyBase = false;
        for (size_t q = 0; q < s.size(); ++q) {
          const size_t k = s[q];
          if (atoms[k].factor && hasBase[k] && lv[k][pos[q]] == base[k]) anyBase = true;
          else rest.push_back(k);
        }
        omitCell = anyBase && !rest.empty() && model != nullptr && model->count(subtermKey(atoms, rest)) != 0;
      }
      std::string nm;
      for (size_t q = 0; q < s.size(); ++q) {
        const size_t k = s[q];
        std::string at;
        if (atoms[k].factor) {
          const double l = lv[k][pos[q]];
          const bool isB = hasBase[k] && l == base[k];
          at = fmtLevel(l) + (isB ? "b." : (omitCell ? "o." : ".")) + atoms[k].var;
        } else {
          at = (omitCell ? "co." : "c.") + atoms[k].var;
        }
        nm += (nm.empty() ? "" : "#") + at;
      }
      out.push_back(nm);
      size_t q = s.size();
      bool more = false;
      while (q-- > 0) {
        if (!atoms[s[q]].factor) continue;
        if (++pos[q] < lv[s[q]].size()) {
          more = true;
          break;
        }
        pos[q] = 0;
      }
      if (!more) break;
    }
  }
  return {};
}
// the term keys of a list (the model an expansion checks its cells against)
std::set<std::string> listKeys(Frame& fr, const std::vector<std::string>& toks) {
  std::set<std::string> keys;
  std::vector<std::string> unused;
  for (const auto& t : toks) (void)expandToken(fr, t, unused, nullptr, &keys);
  return keys;
}
ExpStatus expandList(Frame& fr, const std::vector<std::string>& toks, std::vector<std::string>& out,
                     const std::set<std::string>* model = nullptr) {
  std::set<std::string> own;
  if (model == nullptr) {
    own = listKeys(fr, toks);
    model = &own;
  }
  for (const auto& t : toks) {
    ExpStatus s = expandToken(fr, t, out, model);
    if (s.code != 0) return s;
  }
  return {};
}
std::vector<std::string> uniqList(const std::vector<std::string>& v) {
  std::vector<std::string> o;
  for (const auto& x : v)
    if (std::find(o.begin(), o.end(), x) == o.end()) o.push_back(x);
  return o;
}
// the names a list repeats (Stata's `list dups`)
std::vector<std::string> dupsOf(const std::vector<std::string>& v) {
  std::vector<std::string> seen, d;
  for (const auto& x : v) {
    if (std::find(seen.begin(), seen.end(), x) != seen.end()) d.push_back(x);
    else seen.push_back(x);
  }
  return d;
}
std::vector<std::string> minusList(const std::vector<std::string>& a, const std::vector<std::string>& b) {
  std::vector<std::string> o;
  for (const auto& x : a)
    if (std::find(b.begin(), b.end(), x) == b.end()) o.push_back(x);
  return o;
}
std::vector<std::string> interList(const std::vector<std::string>& a, const std::vector<std::string>& b) {
  std::vector<std::string> o;
  for (const auto& x : a)
    if (std::find(b.begin(), b.end(), x) != b.end()) o.push_back(x);
  return o;
}

// The collinearity sweep of a list: the cross products of the
// columns (weighted by the normalised weights, centred when the equation has a
// constant) swept in list order; a column whose pivot drops is collinear with the
// columns before it. Returns the positions newly found collinear (a term already
// marked omitted is not swept). A string variable reads as missing values there, so
// the sweep drops every column of a list that holds one (bank 45f5a010 `ivreg2 price
// make (mpg = length turn)`: collin `mpg make length turn`). `bad`: a column could
// not be read.
// `within` (xtivreg2, fe): the columns are swept after the within transformation, less
// their panel means and with no constant.
std::vector<size_t> collinearNew(Frame& fr, const std::vector<std::string>& names,
                                 const std::vector<double>& c, bool cons, bool within, bool& bad) {
  bad = false;
  std::vector<size_t> live, out;
  bool str = false;
  for (size_t k = 0; k < names.size(); ++k) {
    if (termOmit(names[k])) continue;
    live.push_back(k);
    if (termHasString(fr, names[k])) str = true;
  }
  if (live.empty()) return out;
  if (str) return live;
  const size_t n = fr.rows.size(), m = live.size();
  std::vector<std::vector<double>> X(m);
  for (size_t j = 0; j < m; ++j)
    if (!sampleColumn(fr, names[live[j]], X[j])) {
      bad = true;
      return out;
    }
  double sw = 0;
  for (size_t i = 0; i < n; ++i) sw += c[i];
  if (within && fr.pv != nullptr) {
    std::map<double, std::pair<double, double>> acc;  // panel -> (sum c x, sum c)
    for (auto& col : X) {
      acc.clear();
      for (size_t i = 0; i < n; ++i) {
        auto& a = acc[fr.pv[fr.rows[i]]];
        a.first += c[i] * col[i];
        a.second += c[i];
      }
      for (size_t i = 0; i < n; ++i) {
        const auto& a = acc[fr.pv[fr.rows[i]]];
        col[i] -= a.first / a.second;
      }
    }
    cons = false;
  }
  if (cons)
    for (auto& col : X) {
      double mu = 0;
      for (size_t i = 0; i < n; ++i) mu += c[i] * col[i];
      mu /= sw;
      for (auto& x : col) x -= mu;
    }
  Mat XX = zeros(m, m);
  for (size_t a = 0; a < m; ++a)
    for (size_t b = 0; b <= a; ++b) {
      DD s;
      for (size_t i = 0; i < n; ++i) s.addProd(c[i] * X[a][i], X[b][i]);
      XX[a][b] = XX[b][a] = s.value();
    }
  const Mat XXi = inv(XX);
  for (size_t j = 0; j < m; ++j)
    if (XXi[j][j] == 0) out.push_back(live[j]);
  return out;
}

std::vector<std::string> drop0(const std::vector<std::string>& v) {
  std::vector<std::string> o;
  for (const auto& x : v)
    if (!termOmit(x)) o.push_back(x);
  return o;
}
std::string joinS(const std::vector<std::string>& v) {
  std::string s;
  for (const auto& x : v) s += (s.empty() ? "" : " ") + x;
  return s;
}
std::string num17(double v) {
  char b[64];
  std::snprintf(b, sizeof(b), "%.17g", v);
  return b;
}

}  // namespace

// ── the poster ─────────────────────────────────────────────────────────────
std::optional<ojson> postIvreg2Native(SessionState& session, const Ivreg2NativeIn& in, ojson& block,
                                      bool* posted) {
  *posted = false;
  // a design this module cannot compute is refused: the fit the engine ran first is
  // plain 2SLS and does not stand for what was asked (estimator, weights, variance)
  auto refuse = [&in](const std::string& why) -> std::optional<ojson> {
    return est_detail::engineErrorBlockM4(in.cmd + ": " + why + " (this version of PIET does not compute it; no "
                                  "estimate is posted)",
                              "unsupported_option");
  };
  if (!session.lastModel().has_value()) return refuse("the estimation sample is not available");
  const LastModel lm = *session.lastModel();
  const auto rowsOpt = est_detail::esampleRowsM4(session, lm);
  if (!rowsOpt.has_value() || rowsOpt->empty()) return refuse("the estimation sample is not available");
  Frame fr;
  fr.session = &session;
  fr.ds = session.datastore();
  if (fr.ds == nullptr) return refuse("no data in memory");
  fr.rows = *rowsOpt;
  if (session.timevar.has_value()) fr.tv = fr.col(*session.timevar);
  if (session.panelvar.has_value()) fr.pv = fr.col(*session.panelvar);
  if (session.delta.has_value()) fr.delta = *session.delta;
  const bool xt = in.cmd == "xtivreg2";
  const bool fe = xt && in.xtmodel == "fe";
  // xtivreg2, fe: a panel with one observation in the sample (counted unweighted) is
  // not used by the fit, though it stays in e(sample)
  double singletons = 0;
  if (fe && fr.pv != nullptr) {
    std::map<double, int> cnt;
    for (int64_t r : fr.rows) ++cnt[fr.pv[r]];
    std::vector<int64_t> kept;
    for (int64_t r : fr.rows) {
      if (cnt[fr.pv[r]] == 1) singletons += 1;
      else kept.push_back(r);
    }
    fr.rows = kept;
    if (fr.rows.empty()) return refuse("no observations once singleton panels are dropped");
  }

  // weights
  const size_t n = fr.rows.size();
  std::vector<double> w(n, 1.0);
  const bool weighted = !in.wtype.empty();
  if (weighted) {
    const double* wv = fr.col(in.wexp);
    if (wv == nullptr) return refuse("the weight variable cannot be read");
    for (size_t i = 0; i < n; ++i) w[i] = wv[fr.rows[i]];
  }
  const bool fw = in.wtype == "fweight" || in.wtype == "iweight";
  double sumw = 0;
  for (double x : w) sumw += x;
  const double wf = (weighted && !fw) ? static_cast<double>(n) / sumw : 1.0;
  const double N = fw ? sumw : static_cast<double>(n);
  std::vector<double> c(n);
  for (size_t i = 0; i < n; ++i) c[i] = wf * w[i];

  // Each variable list in three stages. `...Typed`: fvexpanded over the sample (base
  // levels marked `b`), its terms named as in the regressor and instrument lists,
  // duplicates kept. `...Kept`: duplicates removed (a term listed in two roles keeps the
  // higher-ranked one) and collinear terms marked omitted (an endogenous regressor
  // collinear with the instruments moves to the included instruments). `...Used`: the
  // terms the fit estimates, without base and omitted terms. These stages are what
  // e(instd), e(instd0) and e(instd1) (and the inexog/exexog/insts families) report.
  auto expErr = [&](const ExpStatus& s) -> std::optional<ojson> {
    if (s.code == 2)
      return ojson(eval::errorBlock("engine_error", s.msg, std::nullopt, std::nullopt, std::nullopt,
                                    "r(" + std::to_string(s.rc) + ")"));
    return refuse(s.msg);
  };
  std::vector<std::string> depTerms, endogTyped, inexogTyped, exexogTyped, partialTyped, orthogTyped,
      endogTestTyped, redundTyped;
  {
    ExpStatus s = expandList(fr, {in.depvar}, depTerms);
    if (s.code != 0) return expErr(s);
    if (depTerms.size() != 1)
      return ojson(eval::errorBlock("syntax_error",
                                    "one dependent variable is allowed; the model names " + joinS(depTerms),
                                    std::nullopt, std::nullopt, std::nullopt, "r(198)"));
    const std::pair<const std::vector<std::string>*, std::vector<std::string>*> lists[] = {
        {&in.endog, &endogTyped},       {&in.exog, &inexogTyped},     {&in.exexog, &exexogTyped},
        {&in.partial, &partialTyped},   {&in.orthog, &orthogTyped},   {&in.endogtest, &endogTestTyped},
        {&in.redundant, &redundTyped}};
    // the regressors (endogenous and included exogenous) are one list to fvexpand, the
    // excluded instruments another
    std::vector<std::string> rhsToks = in.endog;
    for (const auto& t : in.exog) rhsToks.push_back(t);
    const std::set<std::string> rhsModel = listKeys(fr, rhsToks);
    for (const auto& [src, dst] : lists) {
      s = expandList(fr, *src, *dst, src == &in.exexog ? nullptr : &rhsModel);
      if (s.code != 0) return expErr(s);
    }
    // one set of names: a term takes the marks it carries in the regressor list
    // (endogenous then included exogenous), else in the excluded instruments
    std::map<std::string, std::string> dict;
    for (const auto* l : {&endogTyped, &inexogTyped, &exexogTyped})
      for (const auto& x : *l) dict.emplace(stripTerm(x), x);
    for (auto* l : {&endogTyped, &inexogTyped, &exexogTyped, &partialTyped, &orthogTyped, &endogTestTyped,
                    &redundTyped})
      for (auto& x : *l) {
        const auto it = dict.find(stripTerm(x));
        if (it != dict.end()) x = it->second;
      }
  }
  // Duplicates. Each list keeps a repeated term once. A term in two roles stays in the
  // higher-ranked one: included instruments over endogenous regressors over excluded
  // instruments. e(dups) lists every repeat once, in the order found: the repeats within
  // the endogenous, excluded and included lists, then the terms taken out of a
  // lower-ranked list.
  std::vector<std::string> endogKept = uniqList(endogTyped), inexogKept = uniqList(inexogTyped),
                           exexogKept = uniqList(exexogTyped), partialKept = uniqList(partialTyped),
                           orthogKept = uniqList(orthogTyped), endogTestKept = uniqList(endogTestTyped),
                           redundKept = uniqList(redundTyped);
  std::vector<std::string> dupTerms;
  {
    auto note = [&dupTerms](const std::vector<std::string>& v) {
      dupTerms.insert(dupTerms.end(), v.begin(), v.end());
    };
    for (const auto* typed : {&endogTyped, &exexogTyped, &inexogTyped}) note(dupsOf(*typed));
    // (the lower-ranked list, the list it yields to), settled in this order
    const std::pair<std::vector<std::string>*, const std::vector<std::string>*> yields[] = {
        {&endogKept, &inexogKept}, {&exexogKept, &inexogKept}, {&exexogKept, &endogKept}};
    for (const auto& [lower, higher] : yields) {
      note(interList(*lower, *higher));
      *lower = minusList(*lower, *higher);
    }
    dupTerms = uniqList(dupTerms);
  }
  // collinearities (not under nocollin)
  std::vector<std::string> collin, ecollin;
  if (!in.nocollin) {
    const bool consC = !in.noconstant;
    bool bad = false;
    // sweep `names`; mark what it finds in `names`, add it to collin
    auto sweep = [&](std::vector<std::string>& names) -> std::vector<std::string> {
      const std::vector<size_t> hit = collinearNew(fr, names, c, consC, fe, bad);
      std::vector<std::string> found;
      for (size_t k : hit) {
        found.push_back(names[k]);
        names[k] = putOmit(names[k]);
      }
      return found;
    };
    if (endogKept.empty()) {
      std::vector<std::string> all = inexogKept;
      for (const auto& x : exexogKept) all.push_back(x);
      for (const auto& x : sweep(all)) collin.push_back(x);
      if (bad) return refuse("a regressor or instrument cannot be read over the sample");
      inexogKept.assign(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(inexogKept.size()));
      exexogKept.assign(all.begin() + static_cast<std::ptrdiff_t>(inexogKept.size()), all.end());
    } else {
      // intra-endogenous collinearities first
      for (const auto& x : sweep(endogKept)) collin.push_back(x);
      if (bad) return refuse("a regressor cannot be read over the sample");
      auto joined = [&]() {
        std::vector<std::string> all = inexogKept;
        for (const auto& x : exexogKept) all.push_back(x);
        for (const auto& x : endogKept) all.push_back(x);
        return all;
      };
      std::vector<std::string> all = joined();
      std::vector<std::string> found = sweep(all);
      if (bad) return refuse("a regressor or instrument cannot be read over the sample");
      if (!found.empty()) {
        ecollin = minusList(minusList(found, inexogKept), exexogKept);
        if (!ecollin.empty()) {
          endogKept = minusList(endogKept, ecollin);
          std::vector<std::string> ni = ecollin;
          for (const auto& x : inexogKept) ni.push_back(x);
          inexogKept = ni;
          all = joined();
          found = sweep(all);
          if (bad) return refuse("a regressor or instrument cannot be read over the sample");
        }
        for (const auto& x : found) collin.push_back(x);
        const size_t ni = inexogKept.size(), ne = exexogKept.size();
        inexogKept.assign(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(ni));
        exexogKept.assign(all.begin() + static_cast<std::ptrdiff_t>(ni),
                       all.begin() + static_cast<std::ptrdiff_t>(ni + ne));
      }
    }
  }
  // partial() takes the included instruments' marks
  for (auto& x : partialKept)
    for (const auto& y : inexogKept)
      if (stripTerm(x) == stripTerm(y)) x = y;
  std::vector<std::string> endogUsed = drop0(endogKept), inexogUsed = drop0(inexogKept),
                           exexogUsed = drop0(exexogKept), partialUsed = drop0(partialKept),
                           orthogUsed = drop0(orthogKept), endogTestUsed = drop0(endogTestKept),
                           redundUsed = drop0(redundKept);
  auto inList = [](const std::vector<std::string>& v, const std::string& x) {
    return std::find(v.begin(), v.end(), x) != v.end();
  };
  // A term named in a testing option must have the role that option tests. The options
  // are checked in this order and the first term out of place is reported, r(198).
  struct RoleCheck {
    const std::vector<std::string>* listed;
    const std::vector<std::string>* allowed;
    const std::vector<std::string>* alsoAllowed;  // nullptr: none
    const char* before;                           // the message around the term
    const char* after;
  };
  const RoleCheck roleChecks[] = {
      {&orthogUsed, &inexogUsed, &exexogUsed, "orthog(): ", " is not an instrument of this model"},
      {&endogTestUsed, &endogUsed, nullptr, "endog(): ", " is not an endogenous regressor of this model"},
      {&redundUsed, &exexogUsed, nullptr, "redundant(): ", " is not an excluded instrument of this model"},
      {&partialKept, &inexogKept, nullptr, "Error: ", " listed in partial() but not in list of regressors."}};
  for (const auto& rule : roleChecks)
    for (const auto& x : *rule.listed)
      if (!inList(*rule.allowed, x) && (rule.alsoAllowed == nullptr || !inList(*rule.alsoAllowed, x)))
        return ojson(eval::errorBlock("syntax_error", rule.before + x + rule.after, std::nullopt,
                                      std::nullopt, std::nullopt, "r(198)"));
  if (in.partialCons && in.noconstant)
    return ojson(eval::errorBlock("syntax_error",
                                  "Error: _cons listed in partial() but equation specifies -noconstant-.",
                                  std::nullopt, std::nullopt, std::nullopt, "r(198)"));
  // the included instruments net of the partialled-out terms
  std::vector<std::string> inexogKeptNet = minusList(inexogKept, partialKept),
                           inexogUsedNet = minusList(inexogUsed, partialUsed);

  // columns
  std::map<std::string, std::vector<double>> cols;
  auto need = [&](const std::string& nm) -> bool {
    if (cols.count(nm)) return true;
    std::vector<double> v;
    if (!sampleColumn(fr, nm, v)) return false;
    for (double x : v)
      if (std::isnan(x)) return false;
    cols[nm] = std::move(v);
    return true;
  };
  for (const auto* l : {&depTerms, &endogUsed, &inexogUsed, &exexogUsed, &partialUsed})
    for (const auto& x : *l)
      if (!need(x)) return refuse("the term `" + x + "` cannot be read over the estimation sample");

  bool cons = !in.noconstant && !fe;
  double dofminus = in.dofminus, sdofminus = in.sdofminus;
  // xtivreg2 fe: every variable less its (weighted) panel mean; dofminus = the groups
  double Ng = 0;
  std::vector<int> panelId(n, 0);
  if (xt) {
    if (fr.pv == nullptr) return refuse("the panel variable cannot be read");
    std::map<double, int> ids;
    for (size_t i = 0; i < n; ++i) ids.emplace(fr.pv[fr.rows[i]], 0);
    int k = 0;
    for (auto& kv : ids) kv.second = k++;
    for (size_t i = 0; i < n; ++i) panelId[i] = ids[fr.pv[fr.rows[i]]];
    Ng = static_cast<double>(ids.size());
  }
  if (fe) {
    const size_t G = static_cast<size_t>(Ng);
    std::vector<double> sw(G, 0.0);
    for (size_t i = 0; i < n; ++i) sw[static_cast<size_t>(panelId[i])] += w[i];
    for (auto& [nm, v] : cols) {
      std::vector<double> s(G, 0.0);
      for (size_t i = 0; i < n; ++i) s[static_cast<size_t>(panelId[i])] += w[i] * v[i];
      for (size_t i = 0; i < n; ++i) v[i] -= s[static_cast<size_t>(panelId[i])] / sw[static_cast<size_t>(panelId[i])];
    }
    dofminus += Ng;
  }
  // ivreghdfe, absorb(): the absorbed effects out of every column, weighted
  if (!in.absorb.empty()) {
    IvreghdfeLevels lv;
    std::string badFe;
    if (!ivreghdfeLevels(session, fr.rows, in.absorb, w, lv, &badFe))
      return refuse("the absorbed variable `" + badFe + "` cannot be read over the sample");
    for (auto& kv : cols)
      if (!ivreghdfeWithin(lv, kv.second))
        return refuse("the within transform of `" + kv.first + "` did not converge");
  }
  // partial(): the listed variables (and the constant) out of every other column
  double partialCt = 0, partialCons = 0;
  if (!partialUsed.empty() || in.partialCons) {
    std::vector<std::string> others = depTerms;
    for (const auto* l : {&endogUsed, &inexogUsedNet, &exexogUsed})
      for (const auto& x : *l) others.push_back(x);
    Mat P = zeros(n, partialUsed.size());
    for (size_t k = 0; k < partialUsed.size(); ++k)
      for (size_t i = 0; i < n; ++i) P[i][k] = cols[partialUsed[k]][i];
    Mat A = zeros(n, others.size());
    for (size_t k = 0; k < others.size(); ++k)
      for (size_t i = 0; i < n; ++i) A[i][k] = cols[others[k]][i];
    if (cons) {
      double s = 0;
      for (double x : c) s += x;
      for (Mat* M : {&P, &A})
        for (size_t k = 0; k < nc(*M); ++k) {
          double mu = 0;
          for (size_t i = 0; i < n; ++i) mu += c[i] * (*M)[i][k];
          mu /= s;
          for (size_t i = 0; i < n; ++i) (*M)[i][k] -= mu;
        }
    }
    if (!partialUsed.empty()) {
      const Mat coef = solve(wcross(P, c, P), wcross(P, c, A));
      const Mat fit = mm(P, coef);
      for (size_t i = 0; i < n; ++i)
        for (size_t k = 0; k < others.size(); ++k) A[i][k] -= fit[i][k];
    }
    for (size_t k = 0; k < others.size(); ++k)
      for (size_t i = 0; i < n; ++i) cols[others[k]][i] = A[i][k];
    partialCt = static_cast<double>(partialUsed.size());
    if (cons) {
      partialCt += 1;
      partialCons = 1;
      cons = false;
    }
  }
  if (!in.absorb.empty()) {
    partialCt += in.absorbCt;
    partialCons = in.absorbCt;
  }
  if (!in.nopartialsmall) sdofminus += partialCt;

  // the design
  auto buildDesign = [&](const std::vector<std::string>& xEnd, const std::vector<std::string>& xEx,
                         const std::vector<std::string>& zEx, Design& d) {
    d.y = cols[depTerms[0]];
    d.K1 = xEnd.size();
    d.L1 = zEx.size();
    d.cons = cons;
    d.c = c;
    d.fw = fw;
    d.N = N;
    const size_t K = xEnd.size() + xEx.size() + (cons ? 1 : 0);
    const size_t L = zEx.size() + xEx.size() + (cons ? 1 : 0);
    d.X = zeros(n, K);
    d.Z = zeros(n, L);
    for (size_t i = 0; i < n; ++i) {
      size_t k = 0;
      for (const auto& x : xEnd) d.X[i][k++] = cols[x][i];
      for (const auto& x : xEx) d.X[i][k++] = cols[x][i];
      if (cons) d.X[i][k] = 1.0;
      k = 0;
      for (const auto& x : zEx) d.Z[i][k++] = cols[x][i];
      for (const auto& x : xEx) d.Z[i][k++] = cols[x][i];
      if (cons) d.Z[i][k] = 1.0;
    }
  };
  Design d;
  buildDesign(endogUsed, inexogUsedNet, exexogUsed, d);
  const size_t K = nc(d.X), L = nc(d.Z), K1 = endogUsed.size(), L1 = exexogUsed.size();
  if (N <= static_cast<double>(L))
    return ojson(eval::errorBlock("engine_error",
                                  "too few observations: the sample needs more observations than instruments,\n"
                                  "counting the constant as an instrument",
                                  std::nullopt, std::nullopt, std::nullopt, "r(2001)"));
  if (L < K)
    return ojson(eval::errorBlock("syntax_error",
                                  "equation not identified; must have at least as many instruments not in\n"
                                  "the regression as there are instrumented variables",
                                  std::nullopt, std::nullopt, std::nullopt, "r(481)"));

  // the variance specification
  VceSpec vs;
  vs.robust = in.robust || in.wtype == "pweight";
  std::vector<std::string> clv = in.cluster;
  std::string tvarName = session.timevar.value_or(std::string());
  const std::string ivarName = session.panelvar.value_or(std::string());
  std::string bwChoice;  // e(bwchoice) under bw(auto)
  if (!in.kernel.empty() && !clv.empty()) {
    // a kernel with cluster(): the time variable alone (Driscoll-Kraay), or the panel
    // and the time variable (either order; the two-way cluster-and-kernel variance)
    if (clv.size() == 2) {
      if (clv[0] == tvarName && clv[1] == ivarName) std::swap(clv[0], clv[1]);
      if (clv[0] != ivarName || clv[1] != tvarName)
        return ojson(eval::errorBlock(
            "syntax_error",
            "with a kernel, two cluster() variables must be the panel and the time variable\n"
            "(panel variable: " + ivarName + ", time variable: " + tvarName + ", cluster(): " +
                in.cluster[0] + " " + in.cluster[1] + ")",
            std::nullopt, std::nullopt, std::nullopt, "r(198)"));
    } else if (clv.size() == 1 && clv[0] != tvarName) {
      return ojson(eval::errorBlock("syntax_error",
                                    "with a kernel, a single cluster() variable must be the time variable\n"
                                    "(time variable: " + tvarName + ", cluster(): " + clv[0] + ")",
                                    std::nullopt, std::nullopt, std::nullopt, "r(198)"));
    }
  }
  if (!in.kernel.empty()) {
    vs.kernel = in.kernel;
    vs.bw = in.bw;
    vs.tdelta = fr.delta;
    if (fr.tv == nullptr) return refuse("the time variable cannot be read");
    vs.tm.resize(n);
    for (size_t i = 0; i < n; ++i) vs.tm[i] = fr.tv[fr.rows[i]];
    // kiefer: the truncated kernel at the full time span T = max - min + 1
    if (in.kiefer) {
      const auto [mn, mx] = std::minmax_element(vs.tm.begin(), vs.tm.end());
      vs.bw = *mx - *mn + 1;
    }
    vs.panel = panelId;
    if (!xt && fr.pv != nullptr) {
      std::map<double, int> ids;
      for (size_t i = 0; i < n; ++i) ids.emplace(fr.pv[fr.rows[i]], 0);
      int k = 0;
      for (auto& kv : ids) kv.second = k++;
      for (size_t i = 0; i < n; ++i) vs.panel[i] = ids[fr.pv[fr.rows[i]]];
    }
    if (clv.size() == 1) vs.clusterOnTime = true;  // checked above: the time variable
    if (clv.size() == 2) vs.twoWayKernel = true;   // the panel, then the time variable
    // the bandwidth may not exceed the time span of the sample (T - 1 periods)
    const auto [tmn, tmx] = std::minmax_element(vs.tm.begin(), vs.tm.end());
    const double T = *tmx - *tmn + 1;
    if (!in.kiefer && in.bw > (T - 1) / fr.delta)
      return ojson(eval::errorBlock("syntax_error",
                                    "bw() is longer than the time span of the sample",
                                    std::nullopt, std::nullopt, std::nullopt, "r(198)"));
    // bw(auto): Newey and West's (1994) bandwidth from the first-step (2SLS) residuals
    // and the instruments without the constant. Only the Bartlett, Parzen and
    // Quadratic Spectral kernels have the rule; another kernel gets bw 1. It is
    // computed here for IV and GMM; LIML and k-class are refused.
    if (in.bwAuto) {
      if (in.est == "liml" || in.est == "kclass")
        return refuse("bw(auto) with LIML or k-class estimation (ivreg2 chooses no bandwidth on that path)");
      if (vs.kernel != "Bartlett" && vs.kernel != "Parzen" && vs.kernel != "Quadratic Spectral") {
        vs.bw = 1;
        bwChoice = "Kernel " + vs.kernel + " not compatible with bw(auto); bw=1 (default)";
      } else {
        EstSpec e1;
        e1.dofminus = dofminus;
        const FitOut f1 = fitIvreg2(d, e1, VceSpec());
        if (f1.e.size() != n) return refuse("bw(auto): the first-step residuals could not be computed");
        // f_t = u_t times the sum of the instruments (no constant)
        const size_t nz = L - (cons ? 1 : 0);
        std::vector<double> fv(n);
        std::map<double, size_t> atT;
        for (size_t i = 0; i < n; ++i) {
          double s = 0;
          for (size_t l = 0; l < nz; ++l) s += d.Z[i][l];
          fv[i] = f1.e[i] * s;
          atT[vs.tm[i]] = i;
        }
        double pilotExponent = 2.0 / 9, q = 1, cg = 1.1447;
        if (vs.kernel == "Parzen") pilotExponent = 4.0 / 25, q = 2, cg = 2.6614;
        if (vs.kernel == "Quadratic Spectral") pilotExponent = 2.0 / 25, q = 2, cg = 1.3221;
        const double pilotLags = std::trunc(20 * std::pow(T / 100, pilotExponent));
        std::vector<double> sig(static_cast<size_t>(pilotLags) + 1, 0.0);
        for (size_t j = 0; j < sig.size(); ++j) {
          double s = 0;
          for (size_t i = 0; i < n; ++i) {
            const auto it = atT.find(vs.tm[i] - static_cast<double>(j) * fr.delta);
            if (it != atT.end()) s += fv[i] * fv[it->second];
          }
          sig[j] = s / std::floor(N);
        }
        double spectralQ = 0, spectral0 = sig[0];
        for (size_t j = 1; j < sig.size(); ++j) {
          spectralQ += 2 * sig[j] * std::pow(static_cast<double>(j), q);
          spectral0 += 2 * sig[j];
        }
        const double rateExponent = 1 / (2 * q + 1);
        const double gam = cg * std::pow(std::pow(spectralQ / spectral0, 2), rateExponent);
        const double mm2 = gam * std::pow(T, rateExponent);
        const double lagChoice = vs.kernel == "Quadratic Spectral" ? std::min(mm2, pilotLags)
                                                                : std::min(std::trunc(mm2), pilotLags);
        vs.bw = lagChoice + 1;
        bwChoice = "Automatic bw selection according to Newey-West (1994)";
      }
    }
  }
  if (!clv.empty() && !vs.clusterOnTime) {
    // cluster ids: a numeric or a string cluster variable (each distinct value one
    // cluster; a string's text)
    std::vector<std::vector<std::string>> keys(clv.size(), std::vector<std::string>(n));
    for (size_t v = 0; v < clv.size(); ++v) {
      if (fr.ds == nullptr || !fr.ds->has(clv[v])) return refuse("the cluster variable cannot be read");
      const cecon::Column& col = fr.ds->col(clv[v]);
      const bool isStr = col.dtype == cecon::DType::Factor;
      if (!isStr && col.dtype != cecon::DType::F64) return refuse("the cluster variable cannot be read");
      for (size_t i = 0; i < n; ++i) {
        const int64_t r = fr.rows[i];
        if (isStr) {
          const int32_t code = col.codes()[r];
          keys[v][i] = code < 0 || static_cast<size_t>(code) >= col.levels.size()
                           ? std::string("s")
                           : "s" + std::string(col.levels[static_cast<size_t>(code)]);
        } else {
          double x = col.f64()[r];
          if (x == 0.0) x = 0.0;
          char buf[40];
          std::snprintf(buf, sizeof buf, "n%a", x);
          keys[v][i] = buf;
        }
      }
    }
    auto ids = [&](const std::vector<size_t>& vars, std::vector<int>& out, int& G) {
      std::map<std::vector<std::string>, int> m;
      out.resize(n);
      std::vector<std::vector<std::string>> rowKey(n);
      for (size_t i = 0; i < n; ++i) {
        for (size_t v : vars) rowKey[i].push_back(keys[v][i]);
        m.emplace(rowKey[i], 0);
      }
      int k = 0;
      for (auto& kv : m) kv.second = k++;
      for (size_t i = 0; i < n; ++i) out[i] = m[rowKey[i]];
      G = k;
    };
    vs.nclust = static_cast<int>(clv.size());
    ids({0}, vs.c1, vs.g1);
    if (clv.size() == 2) {
      ids({1}, vs.c2, vs.g2);
      ids({0, 1}, vs.c12, vs.g12);
    }
  }
  double Nclust = 0, Nclust1 = 0, Nclust2 = 0;
  if (!clv.empty()) {
    if (vs.clusterOnTime) {
      std::set<double> ts;
      for (double t : vs.tm) ts.insert(t);
      Nclust = Nclust1 = static_cast<double>(ts.size());
    } else {
      Nclust1 = vs.g1;
      Nclust = vs.g1;
      if (clv.size() == 2) {
        Nclust2 = vs.g2;
        Nclust = std::min(Nclust1, Nclust2);
      }
    }
  }
  const bool clustered = !clv.empty();

  EstSpec es;
  es.est = in.est;
  es.fuller = in.fuller;
  es.kclass = in.kclass;
  es.coviv = in.coviv;
  es.dofminus = dofminus;
  if (in.est == "liml" && in.fuller > 0) es.est = "liml";
  FitOut f = fitIvreg2(d, es, vs);
  if (f.err == 506)
    return ojson(eval::errorBlock(
        "engine_error",
        "the estimated variance of the moment conditions is singular, so the efficient\n"
        "GMM weighting matrix is not unique",
        std::nullopt, std::nullopt, std::nullopt, "r(506)"));
  // fuller(#) beyond N - L: k = lambda - #/(N-L) would fall below lambda - 1
  if (f.err == 3351)
    return ojson(eval::errorBlock("engine_error",
                                  "fuller() may not exceed the number of observations less the number of instruments",
                                  std::nullopt, std::nullopt, std::nullopt, "r(3351)"));
  if (f.err != 0 || f.b.size() != K)
    return refuse("the " + in.est + " estimate could not be computed on this design");

  // cross products and the fit statistics
  const Mat XX = wcross(d.X, c, d.X), ZZ = wcross(d.Z, c, d.Z);
  DD yyA, yycA;
  double ysum = 0;
  for (size_t i = 0; i < n; ++i) {
    yyA.addProd(c[i] * d.y[i], d.y[i]);
    ysum += c[i] * d.y[i];
  }
  const double yy = yyA.value();
  const double ym = ysum / N;
  for (size_t i = 0; i < n; ++i) yycA.addProd(c[i] * (d.y[i] - ym), d.y[i] - ym);
  const double yyc = yycA.value();
  const double rankxx = static_cast<double>(rankOf(XX)), rankzz = static_cast<double>(rankOf(ZZ));
  const double consD = cons ? 1.0 : 0.0;
  const double rss = f.rss;
  double sigmasq = f.sigmasq;
  Mat V = f.V;
  const double Fdf1 = rankxx - consD;
  const double dfm = rankxx - consD + (sdofminus - partialCons);
  const double dfr = clustered ? Nclust - 1 : std::floor(N) - rankxx - dofminus - sdofminus;
  double j = f.j;
  const double jdf = rankzz - rankxx;
  if (jdf == 0) j = 0;
  if (in.small) {
    const double fac = clustered ? (N - 1) / (N - rankxx - sdofminus) * Nclust / (Nclust - 1)
                                 : (N - dofminus) / (N - rankxx - dofminus - sdofminus);
    V = scale(V, fac);
    sigmasq = rss / (N - rankxx - dofminus - sdofminus);
  }
  const double rmse = std::sqrt(sigmasq);
  const double mss = (cons ? yyc : yy) - rss;
  const double r2u = 1 - rss / yy, r2c = 1 - rss / yyc;
  const double r2 = cons ? r2c : r2u;
  const double r2a = 1 - (1 - r2) * (cons ? N - 1 : N) / (N - rankxx - dofminus - sdofminus);

  auto tailF = [&session](double d1, double d2, double x) {
    const auto v = evalScalarExpr("Ftail(" + num17(d1) + "," + num17(d2) + "," + num17(x) + ")", session);
    return v.has_value() ? *v : kNaN;
  };
  auto chi2p = [](double df, double x) { return chi2UpperTailIntegerDf(df, x); };

  // F: the Wald test of every regressor but the constant
  double F = kNaN, Fp = kNaN, modelChi2 = kNaN;
  const size_t nSl = K - (cons ? 1 : 0);
  if (nSl > 0) {
    Mat Vs = sub(V, 0, nSl, 0, nSl), bs = zeros(nSl, 1);
    for (size_t a = 0; a < nSl; ++a) bs[a][0] = f.b[a];
    const double chi2 = mm(tr(bs), mm(inv(Vs), bs))[0][0];
    modelChi2 = chi2;
    if (in.small) F = chi2 / Fdf1;
    else if (clustered) F = chi2 / Fdf1 * (Nclust - 1) / Nclust * (N - rankxx - sdofminus) / (N - 1);
    else F = chi2 / Fdf1 * dfr / (N - dofminus);
    Fp = tailF(Fdf1, dfr, F);
  }
  // S not of full rank under a robust variance: J, F (and C) are meaningless
  const bool nonIidFit = vs.nonIid() || in.est == "gmm2s";
  if (nonIidFit && f.rankS < static_cast<double>(L)) {
    j = kNaN;
  }
  if (std::isnan(j)) {
    F = kNaN;
    Fp = kNaN;
  }

  // ── identification statistics ──
  struct IdOut {
    double idstat = kNaN, idp = kNaN, iddf = kNaN, cd = kNaN, cdf = kNaN, widstat = kNaN, rkf = kNaN;
    std::vector<double> ccev, cdev;
    bool have = false;
  } id;
  auto colsOf = [&](const std::vector<std::string>& names) {
    Mat M = zeros(n, names.size());
    for (size_t k = 0; k < names.size(); ++k)
      for (size_t i = 0; i < n; ++i) M[i][k] = cols[names[k]][i];
    return M;
  };
  // the rank tests' variance: under any kernel() the reported rank tests are the
  // Bartlett-kernel ones at the bandwidth bw(#) (bank 7e23b012 `robust bw(3)
  // kernel(qs)`: idstat 2.8059957 and rkf 1.7591698, the bw(3) Bartlett values). Under
  // kiefer they are the homoskedastic ones (bank db4a8c00 `kiefer`: idstat 3.265082 =
  // N ccev, rkf = cdf 1.6289352).
  VceSpec vsRank = vs;
  if (in.kiefer) {
    vsRank.kernel.clear();
    vsRank.robust = false;
  } else if (!vsRank.kernel.empty()) {
    vsRank.kernel = "Bartlett";
  }
  if (K1 > 0 && !in.noid) {
    const Mat Yd = colsOf(endogUsed), Zd = colsOf(exexogUsed), Pd = colsOf(inexogUsedNet);
    const RankOut lm = rankTest(Yd, Zd, Pd, cons, c, fw, N, vsRank, true, false);
    id.have = true;
    if (lm.ok && !(lm.ccorr.empty() || std::fabs(lm.ccorr[0] - 1) == 0)) {
      id.idstat = clustered ? lm.chi2 : lm.chi2 / N * (N - dofminus);
      for (size_t k = 0; k < K1 && k < lm.ccorr.size(); ++k) {
        const double cc = lm.ccorr[k] * lm.ccorr[k];
        id.ccev.push_back(cc);
        id.cdev.push_back(cc / (1 - cc));
      }
      id.iddf = static_cast<double>(L) - (static_cast<double>(K) - 1);
      id.idp = chi2p(id.iddf, id.idstat);
      id.cd = id.cdev.back();
      id.cdf = id.cd * (N - sdofminus - static_cast<double>(L) - dofminus) / static_cast<double>(L1);
    }
    if (!vs.nonIid()) {
      id.widstat = id.cdf;
    } else {
      const RankOut wd = rankTest(Yd, Zd, Pd, cons, c, fw, N, vsRank, true, true);
      if (wd.ok) {
        id.rkf = clustered ? wd.chi2 / (N - 1) * (N - static_cast<double>(L) - sdofminus) *
                                 (Nclust - 1) / Nclust / static_cast<double>(L1)
                           : wd.chi2 / N * (N - static_cast<double>(L) - sdofminus - dofminus) /
                                 static_cast<double>(L1);
        id.widstat = id.rkf;
      }
    }
  }
  // redundancy: the rank-0 test of the endogenous regressors on the listed
  // instruments, the other instruments partialled out
  double redstat = kNaN, redp = kNaN, reddf = kNaN;
  if (K1 > 0 && !redundUsed.empty() && !in.noid) {
    std::vector<std::string> pv = inexogUsedNet;
    for (const auto& x : exexogUsed)
      if (!inList(redundUsed, x)) pv.push_back(x);
    const RankOut rr = rankTest(colsOf(endogUsed), colsOf(redundUsed), colsOf(pv), cons, c, fw, N, vsRank, false, false);
    if (rr.ok) {
      redstat = clustered ? rr.chi2 : rr.chi2 / N * (N - dofminus);
      reddf = static_cast<double>(K1 * redundUsed.size());
      redp = chi2p(reddf, redstat);
    }
  }
  // orthog(): C = J - J of the model without the listed instruments, on the full S's
  // submatrix
  auto cStat = [&](const Design& full, const FitOut& ff, const std::vector<std::string>& xEnd,
                   const std::vector<std::string>& xEx, const std::vector<std::string>& zEx,
                   const std::vector<std::string>& tested, double fullJ, double fullJdf,
                   double& cs, double& csdf) {
    std::vector<std::string> cex, cin, cend = xEnd;
    for (const auto& x : zEx)
      if (!inList(tested, x)) cex.push_back(x);
    for (const auto& x : xEx) {
      if (inList(tested, x)) cend.push_back(x);
      else cin.push_back(x);
    }
    Design dc;
    buildDesign(cend, cin, cex, dc);
    // S restricted to the remaining instruments: rows/cols of zEx then xEx then _cons
    std::vector<size_t> keep;
    for (size_t k = 0; k < zEx.size(); ++k)
      if (!inList(tested, zEx[k])) keep.push_back(k);
    for (size_t k = 0; k < xEx.size(); ++k)
      if (!inList(tested, xEx[k])) keep.push_back(zEx.size() + k);
    if (full.cons) keep.push_back(zEx.size() + xEx.size());
    Mat Ssub = zeros(keep.size(), keep.size());
    for (size_t a = 0; a < keep.size(); ++a)
      for (size_t b = 0; b < keep.size(); ++b) Ssub[a][b] = ff.S[keep[a]][keep[b]];
    EstSpec e2 = es;
    e2.est = in.est == "gmm2s" || in.est == "cue" ? "gmm2s" : "iv";
    e2.smatrix = &Ssub;
    if (dc.X.empty() || nc(dc.Z) < nc(dc.X)) {
      cs = 0;
      csdf = 0;
      return;
    }
    const FitOut fc = fitIvreg2(dc, e2, vs);
    const double cj = fc.j;
    const double restrictedJdf = static_cast<double>(rankOf(wcross(dc.Z, c, dc.Z))) -
                        static_cast<double>(rankOf(wcross(dc.X, c, dc.X)));
    cs = fullJ - cj;
    csdf = fullJdf - restrictedJdf;
    if (csdf != static_cast<double>(tested.size())) cs = 0;
  };
  double cstat = kNaN, cstatdf = kNaN, cstatp = kNaN;
  if (!orthogUsed.empty()) {
    cStat(d, f, endogUsed, inexogUsedNet, exexogUsed, orthogUsed, j, jdf, cstat, cstatdf);
    cstatp = chi2p(cstatdf, cstat);
    if (nonIidFit && f.rankS < static_cast<double>(L)) cstat = kNaN;
  }
  // endog(): the C statistic of the listed regressors as instruments in the model
  // that treats them as exogenous
  double estat = kNaN, estatdf = kNaN, estatp = kNaN;
  if (!endogTestUsed.empty()) {
    std::vector<std::string> eend, ein = inexogUsedNet;
    for (const auto& x : endogUsed)
      if (!inList(endogTestUsed, x)) eend.push_back(x);
    for (const auto& x : endogTestUsed) ein.push_back(x);
    Design de;
    buildDesign(eend, ein, exexogUsed, de);
    EstSpec e1 = es;
    const FitOut fe2 = fitIvreg2(de, e1, vs);
    const double ejdf = static_cast<double>(rankOf(wcross(de.Z, c, de.Z))) -
                        static_cast<double>(rankOf(wcross(de.X, c, de.X)));
    double ej = fe2.j;
    if (ejdf == 0) ej = 0;
    if (fe2.err == 0) {
      cStat(de, fe2, eend, ein, exexogUsed, endogTestUsed, ej, ejdf, estat, estatdf);
      estatp = chi2p(estatdf, estat);
      if (estatdf != static_cast<double>(endogTestUsed.size())) estat = 0;
    }
    if (nonIidFit && f.rankS < static_cast<double>(L)) estat = kNaN;
  }

  // ── the first-stage block (first, ffirst, savefirst, rf, saverf, sfirst) ──
  // computed whenever there is an endogenous regressor (the drawn block shows each
  // first stage's F); stored and posted only under the options that ask for them
  const bool firstBlock = K1 > 0;
  const bool firstStats = K1 > 0;
  const bool wantFirst = (in.first || in.ffirst || in.savefirst || in.sfirst || in.savesfirst) && K1 > 0;
  Mat firstStageTable;  // 21 x K1
  double arf = kNaN, arfp = kNaN, archi2 = kNaN, archi2p = kNaN, ardf = kNaN, ardfr = kNaN;
  double sstat = kNaN, sstatp = kNaN, sstatdf = kNaN, rmseRf = kNaN;
  std::vector<double> fsRmse;  // each equation's root MSE (reduced form first)
  Mat fsB, fsV, fsS;  // the system: L x (K1+1) coefficients, its V and S
  if (firstBlock) {
    const size_t K2 = K - K1;
    Mat Yall = zeros(n, K1 + 1);
    for (size_t i = 0; i < n; ++i) {
      Yall[i][0] = d.y[i];
      for (size_t k = 0; k < K1; ++k) Yall[i][k + 1] = d.X[i][k];
    }
    const Mat QZZ = scale(ZZ, 1.0 / N), QZZinv = inv(QZZ);
    const Mat ZZinv = inv(ZZ);
    const Mat XZ = wcross(d.X, c, d.Z);
    const Mat xxInverse = inv(XX);
    Mat XPZX = mm(XZ, mm(ZZinv, tr(XZ)));
    symmetrize(XPZX);
    const Mat XPZXinv = inv(XPZX);
    const Mat QZY = scale(wcross(d.Z, c, Yall), 1.0 / N);
    fsB = solve(QZZ, QZY);  // L x (K1+1)
    const Mat Yhat = mm(d.Z, fsB);
    Mat stageResid = Yall;
    for (size_t i = 0; i < n; ++i)
      for (size_t k = 0; k <= K1; ++k) stageResid[i][k] -= Yhat[i][k];
    const Mat ee = wcross(stageResid, c, stageResid);
    const Mat sigall = scale(ee, 1.0 / (N - dofminus));
    std::vector<double> stageRmse(K1 + 1);
    for (size_t k = 0; k <= K1; ++k)
      stageRmse[k] = std::sqrt(ee[k][k] / (N - static_cast<double>(L) - dofminus - sdofminus));
    rmseRf = stageRmse[0];
    fsRmse = stageRmse;
    const Mat Vcl = kron(sigall, ZZinv);
    fsS = omega(stageResid, d.Z, c, fw, N, dofminus, vs);
    const Mat IQ = kron([&] {
      Mat I = zeros(K1 + 1, K1 + 1);
      for (size_t k = 0; k <= K1; ++k) I[k][k] = 1;
      return I;
    }(), QZZinv);
    fsV = scale(mm(IQ, mm(fsS, IQ)), 1.0 / N);
    symmetrize(fsV);
    // Anderson-Rubin from the reduced form
    {
      Mat Rb = zeros(L1, 1);
      for (size_t a = 0; a < L1; ++a) Rb[a][0] = fsB[a][0];
      const Mat RVR = sub(fsV, 0, L1, 0, L1);
      const double arW = mm(tr(Rb), solve(RVR, Rb))[0][0];
      ardf = static_cast<double>(L1);
      if (!clustered) {
        ardfr = N - dofminus - static_cast<double>(L) - sdofminus;
        arf = arW / (N - dofminus) * ardfr / ardf;
      } else {
        ardfr = Nclust - 1;
        arf = arW / (N - 1) * (N - static_cast<double>(L) - sdofminus) / Nclust * ardfr / ardf;
      }
      arfp = tailF(ardf, ardfr, arf);
      archi2 = arW;
      archi2p = chi2p(ardf, archi2);
    }
    // Stock-Wright S: J at a zero coefficient on the endogenous regressors, the
    // included exogenous ones partialled out
    {
      std::vector<double> e = d.y;
      if (K2 > 0) {
        Mat X2 = zeros(n, K2);
        for (size_t i = 0; i < n; ++i)
          for (size_t k = 0; k < K2; ++k) X2[i][k] = d.X[i][K1 + k];
        const Mat by = solve(wcross(X2, c, X2), wcross(X2, c, colv(d.y)));
        for (size_t i = 0; i < n; ++i)
          for (size_t k = 0; k < K2; ++k) e[i] -= X2[i][k] * by[k][0];
      }
      const Mat om = omega(colv(e), d.Z, c, fw, N, dofminus, vs);
      const Mat gbar = scale(wcross(d.Z, c, colv(e)), 1.0 / N);
      sstat = N * mm(tr(gbar), solve(om, gbar))[0][0];
      sstatdf = static_cast<double>(L1);
      sstatp = chi2p(sstatdf, sstat);
    }
    if (firstStats) {
      firstStageTable = zeros(21, K1);
      Mat Xhat = zeros(n, K);
      for (size_t i = 0; i < n; ++i) {
        for (size_t k = 0; k < K1; ++k) Xhat[i][k] = Yhat[i][k + 1];
        for (size_t k = K1; k < K; ++k) Xhat[i][k] = d.X[i][k];
      }
      const Mat QXhXh = scale(wcross(Xhat, c, Xhat), 1.0 / N);
      const Mat QXhX1 = scale(wcross(Xhat, c, d.X), 1.0 / N);
      const bool robustF = vs.nonIid();
      for (size_t i1 = 0; i1 < K1; ++i1) {
        const double rm = stageRmse[i1 + 1];
        const double shea = xxInverse[i1][i1] / XPZXinv[i1][i1];
        Mat Rb = zeros(L1, 1);
        for (size_t a = 0; a < L1; ++a) Rb[a][0] = fsB[a][i1 + 1];
        const size_t off = (i1 + 1) * L;
        Mat RVR = sub(Vcl, off, off + L1, off, off + L1);
        double Wald = mm(tr(Rb), solve(RVR, Rb))[0][0];
        const double pr2 = (Wald / (N - dofminus)) / (1 + Wald / (N - dofminus));
        if (robustF) {
          RVR = sub(fsV, off, off + L1, off, off + L1);
          Wald = mm(tr(Rb), solve(RVR, Rb))[0][0];
        }
        const double df = static_cast<double>(L1);
        double dfr1, Fs;
        if (!clustered) {
          dfr1 = N - dofminus - static_cast<double>(L) - sdofminus;
          Fs = Wald / (N - dofminus) * dfr1 / df;
        } else {
          dfr1 = Nclust - 1;
          Fs = Wald / (N - 1) * (N - static_cast<double>(L) - sdofminus) * (Nclust - 1) / Nclust / df;
        }
        const double pv = tailF(df, dfr1, Fs);
        double Fdf1s, Fdf2s, SWF, SWFp, SWchi2, SWchi2p, SWr2, APF, APFp, APchi2, APchi2p, APr2;
        if (K1 == 1) {
          Fdf1s = df;
          Fdf2s = dfr1;
          SWF = APF = Fs;
          SWFp = APFp = pv;
          SWchi2 = APchi2 = Wald;
          SWchi2p = APchi2p = chi2p(Fdf1s, SWchi2);
          SWr2 = APr2 = pr2;
        } else {
          std::vector<size_t> sel;
          for (size_t k = 0; k < K; ++k)
            if (k != i1) sel.push_back(k);
          Mat Qi = zeros(sel.size(), sel.size()), qi = zeros(sel.size(), 1);
          for (size_t a = 0; a < sel.size(); ++a) {
            for (size_t b = 0; b < sel.size(); ++b) Qi[a][b] = QXhXh[sel[a]][sel[b]];
            qi[a][0] = QXhX1[sel[a]][i1];
          }
          const Mat b1 = mm(inv(Qi), qi);
          auto stage = [&](const Mat& Base, double& WaldOut, double& r2Out) {
            std::vector<double> e1(n);
            for (size_t i = 0; i < n; ++i) {
              double s = d.X[i][i1];
              for (size_t a = 0; a < sel.size(); ++a) s -= Base[i][sel[a]] * b1[a][0];
              e1[i] = s;
            }
            const Mat b2 = solve(QZZ, scale(wcross(d.Z, c, colv(e1)), 1.0 / N));
            std::vector<double> e2(n);
            for (size_t i = 0; i < n; ++i) {
              double s = e1[i];
              for (size_t l = 0; l < L; ++l) s -= d.Z[i][l] * b2[l][0];
              e2[i] = s;
            }
            const double s2 = wss(e2, c) / (N - dofminus);
            const Mat Vi = scale(QZZinv, s2 / N);
            Mat Rb2 = zeros(L1, 1);
            for (size_t a = 0; a < L1; ++a) Rb2[a][0] = b2[a][0];
            WaldOut = mm(tr(Rb2), solve(sub(Vi, 0, L1, 0, L1), Rb2))[0][0];
            r2Out = (WaldOut / (N - dofminus)) / (1 + WaldOut / (N - dofminus));
            if (robustF) {
              const Mat om = omega(colv(e2), d.Z, c, fw, N, dofminus, vs);
              Mat Vr = scale(mm(QZZinv, mm(om, QZZinv)), 1.0 / N);
              symmetrize(Vr);
              WaldOut = mm(tr(Rb2), solve(sub(Vr, 0, L1, 0, L1), Rb2))[0][0];
            }
          };
          double APW, SWW;
          stage(Xhat, APW, APr2);
          stage(d.X, SWW, SWr2);
          Fdf1s = static_cast<double>(L1) - static_cast<double>(K1) + 1;
          if (!clustered) {
            Fdf2s = N - dofminus - static_cast<double>(L) - sdofminus;
            APF = APW / (N - dofminus) * Fdf2s / Fdf1s;
            SWF = SWW / (N - dofminus) * Fdf2s / Fdf1s;
          } else {
            Fdf2s = Nclust - 1;
            APF = APW / (N - 1) * (N - static_cast<double>(L) - sdofminus) * (Nclust - 1) / Nclust / Fdf1s;
            SWF = SWW / (N - 1) * (N - static_cast<double>(L) - sdofminus) * (Nclust - 1) / Nclust / Fdf1s;
          }
          APFp = tailF(Fdf1s, Fdf2s, APF);
          SWFp = tailF(Fdf1s, Fdf2s, SWF);
          APchi2 = APW;
          SWchi2 = SWW;
          APchi2p = chi2p(Fdf1s, APchi2);
          SWchi2p = chi2p(Fdf1s, SWchi2);
        }
        const double colv21[21] = {rm,    shea,  pr2,   Fs,     df,      dfr1,  pv,
                                   SWF,   Fdf1s, Fdf2s, SWFp,   SWchi2,  SWchi2p, SWr2,
                                   APF,   Fdf1s, Fdf2s, APFp,   APchi2,  APchi2p, APr2};
        for (size_t r = 0; r < 21; ++r) firstStageTable[r][i1] = colv21[r];
      }
    }
  }

  // ── post ──
  const bool hasCons = cons;
  // a name list: the leading terms, then the included instruments (net of partial()),
  // then the constant when the equation keeps one
  auto withCons = [&hasCons](std::vector<std::string> lead, const std::vector<std::string>& inexog) {
    lead.insert(lead.end(), inexog.begin(), inexog.end());
    if (hasCons) lead.push_back("_cons");
    return lead;
  };
  // e(b)'s columns with (coefNames) and without (coefNamesUsed) base and omitted terms;
  // e(S)'s rows and columns (instNamesUsed)
  const std::vector<std::string> coefNames = withCons(endogKept, inexogKeptNet),
                                 coefNamesUsed = withCons(endogUsed, inexogUsedNet),
                                 instNamesUsed = withCons(exexogUsed, inexogUsedNet);
  // e(b)/e(V) with the base levels put back at zero
  std::vector<double> b0(coefNames.size(), 0.0);
  Mat V0 = zeros(coefNames.size(), coefNames.size());
  {
    std::vector<int> pos(coefNames.size(), -1);
    for (size_t a = 0; a < coefNames.size(); ++a) {
      auto it = std::find(coefNamesUsed.begin(), coefNamesUsed.end(), coefNames[a]);
      if (it != coefNamesUsed.end()) pos[a] = static_cast<int>(it - coefNamesUsed.begin());
    }
    for (size_t a = 0; a < coefNames.size(); ++a) {
      if (pos[a] < 0) continue;
      b0[a] = f.b[static_cast<size_t>(pos[a])];
      for (size_t bb = 0; bb < coefNames.size(); ++bb)
        if (pos[bb] >= 0) V0[a][bb] = V[static_cast<size_t>(pos[a])][static_cast<size_t>(pos[bb])];
    }
  }
  e3::postBV(session, coefNames, b0, V0);
  // the block's table and the estimates replay read the posted fit
  {
    // the interval at the table's level: level(#) as runIvRegress set it on the block
    // (xtivreg2: `set level`), else `set level`
    const double lev = block.contains("level") && block["level"].is_number()
                           ? block["level"].get<double>()
                           : static_cast<double>(session.level);
    const double alpha = 1.0 - lev / 100.0;
    const double crit = in.small ? cecon::t_critical(alpha, dfr) : cecon::z_critical(alpha);
    ojson ct = ojson::array();
    const ojson old = block.contains("coeftable") && block["coeftable"].is_array() ? block["coeftable"]
                                                                                   : ojson::array();
    for (size_t a = 0; a < coefNames.size(); ++a) {
      const std::string rowName = coefNames[a] == "_cons" ? "(intercept)" : coefNames[a];
      ojson r;
      for (const auto& o : old)
        if (o.is_object() && o.value("name", std::string()) == rowName) r = o;
      r["name"] = rowName;
      const double bj = b0[a], vj = V0[a][a];
      const double se = vj >= 0 ? std::sqrt(vj) : kNaN;
      r["b"] = bj;
      // (a regressor the fit's generalized inverse zeroes -- no variation left once the
      // absorbed effects are partialled out -- is shown omitted as well: bank 073412864)
      if (termOmit(coefNames[a]) || (bj == 0.0 && vj == 0.0)) {
        // a base level or an omitted (collinear) term: e(b) and e(V) hold 0, so _b[]
        // and _se[] read 0; the renderer draws the row as omitted
        r["b"] = 0.0;
        r["se"] = 0.0;
        r["omitted"] = true;
        r["t"] = nullptr;
        r["p"] = nullptr;
        r["ci_lo"] = nullptr;
        r["ci_hi"] = nullptr;
      } else if (std::isfinite(se) && se > 0) {
        const double t = bj / se;
        r["se"] = se;
        r["t"] = t;
        r["p"] = in.small ? cecon::t_twosided_pvalue(t, dfr) : std::erfc(std::fabs(t) / std::sqrt(2.0));
        r["ci_lo"] = bj - crit * se;
        r["ci_hi"] = bj + crit * se;
      } else {
        r["se"] = std::isfinite(se) ? ojson(se) : ojson(nullptr);
        r["t"] = nullptr;
        r["p"] = nullptr;
        r["ci_lo"] = nullptr;
        r["ci_hi"] = nullptr;
      }
      ct.push_back(r);
    }
    // the engine's order: _cons first when it led its table
    if (!old.empty() && old[0].is_object() && old[0].value("name", std::string()) == "(intercept)" &&
        hasCons) {
      ojson re = ojson::array();
      re.push_back(ct.back());
      for (size_t a = 0; a + 1 < ct.size(); ++a) re.push_back(ct[a]);
      ct = re;
    }
    block["coeftable"] = ct;
    block["rmse"] = rmse;
    // the partialled-out variables, as ivreg2's footer lists them
    if (!partialKept.empty() || partialCons > 0) {
      ojson notes = block.contains("warnings") && block["warnings"].is_array() ? block["warnings"]
                                                                               : ojson::array();
      std::string list;
      for (const auto& pv : partialUsed) list += pv + " ";
      notes.push_back("Partialled-out: " + list + (partialCons > 0 ? "_cons " : "") +
                      "(total SS, model F/chi2 and R2s are after partialling-out; small-sample "
                      "adjustments count the partialled-out variables in K)");
      block["warnings"] = notes;
    }
    // the model Wald statistic of the reported slopes
    if (std::isfinite(modelChi2)) {
      block["chi2"] = modelChi2;
      block["chi2_df"] = static_cast<double>(nSl);
    } else {
      block.erase("chi2");
      block.erase("chi2_df");
    }
    if (in.small) block["df_r"] = dfr;
    else block.erase("df_r");
    session.lastEstBlock = block;
  }
  auto put = [&session](const std::string& nm, double v) {
    session.eval.setEScalar(nm, v);
    session.noteEOnFit(nm);
  };
  auto putS = [&session](const std::string& nm, const std::string& v) {
    // an empty macro is not stored (ereturn local with no text)
    if (v.empty()) {
      session.eval.eStrings.erase(nm);
      return;
    }
    session.eval.setEString(nm, v);
    session.noteEOnFit(nm);
  };
  auto putM = [&session](const std::string& nm, const Mat& m, const std::vector<std::string>& rn,
                         const std::vector<std::string>& cn) {
    eval::EvalMatrix em;
    em.data = m;
    em.rownames = rn;
    em.colnames = cn;
    for (auto& kv : session.eval.eMatrices)
      if (kv.first == nm) {
        kv.second = std::move(em);
        session.noteEOnFit(nm);
        return;
      }
    session.eval.eMatrices.emplace_back(nm, std::move(em));
    session.noteEOnFit(nm);
  };
  auto dropE = [&session](const std::string& nm) {
    session.eval.eScalars.erase(nm);
    auto& em = session.eval.eMatrices;
    em.erase(std::remove_if(em.begin(), em.end(), [&](const auto& kv) { return kv.first == nm; }),
             em.end());
  };
  put("N", std::floor(N));
  put("inexog_ct", static_cast<double>(inexogUsedNet.size()));
  put("exexog_ct", static_cast<double>(L1));
  put("endog_ct", static_cast<double>(K1));
  put("partial_ct", partialCt);
  put("df_m", dfm);
  put("sdofminus", sdofminus);
  put("dofminus", dofminus);
  put("center", in.center ? 1.0 : 0.0);
  put("r2", r2);
  put("rmse", rmse);
  put("rss", rss);
  put("mss", mss);
  put("r2_a", r2a);
  put("F", F);
  put("Fp", Fp);
  put("Fdf1", Fdf1);
  put("Fdf2", dfr);
  put("yy", yy);
  put("yyc", yyc);
  put("r2u", r2u);
  put("r2c", r2c);
  put("condzz", condsym(ZZ));
  put("condxx", condsym(XX));
  put("rankzz", rankzz);
  put("rankxx", rankxx);
  put("rankS", f.rankS);
  put("rankV", f.rankV);
  put("ll", -0.5 * (N * std::log(2 * M_PI) + N * std::log(rss / N) + N));
  put("j", j);
  put("jdf", jdf);
  if (j != 0 && std::isfinite(j)) put("jp", chi2p(jdf, j));
  const bool homosk = !vs.robust && !clustered;
  if (homosk) {
    put("sargan", j);
    put("sargandf", jdf);
    if (j != 0 && std::isfinite(j)) put("sarganp", chi2p(jdf, j));
  }
  if (in.est == "liml") {
    const double arubin = (N - dofminus) * std::log(f.lambda);
    const double arubinLin = (N - dofminus) * (f.lambda - 1);
    put("arubin", arubin);
    put("arubin_lin", arubinLin);
    if (j != 0 && std::isfinite(j)) {
      put("arubinp", chi2p(jdf, arubin));
      put("arubin_linp", chi2p(jdf, arubinLin));
    }
    put("arubindf", jdf);
  }
  if (!orthogUsed.empty()) {
    put("cstat", cstat);
    if (cstat != 0 && std::isfinite(cstat)) {
      put("cstatp", cstatp);
      put("cstatdf", cstatdf);
      putS("clist", joinS(orthogUsed));
    }
  }
  if (!endogTestUsed.empty()) {
    put("estat", estat);
    if (estat != 0 && std::isfinite(estat)) {
      put("estatp", estatp);
      put("estatdf", estatdf);
      putS("elist", joinS(endogTestUsed));
    }
  }
  if (id.have) {
    put("idstat", id.idstat);
    put("iddf", id.iddf);
    put("idp", id.idp);
    put("cd", id.cd);
    put("widstat", id.widstat);
    put("cdf", id.cdf);
    if (!id.ccev.empty()) {
      std::vector<std::string> cn;
      for (size_t k = 0; k < id.ccev.size(); ++k) cn.push_back("c" + std::to_string(k + 1));
      putM("ccev", Mat{id.ccev}, {"r1"}, cn);
      putM("cdev", Mat{id.cdev}, {"r1"}, cn);
    } else {
      // not computed (an endogenous regressor with no variation left): none the
      // engine's sample fit left behind may stay
      dropE("ccev");
      dropE("cdev");
    }
    if (vs.nonIid()) put("rkf", id.rkf);
  } else {
    // noid, or no endogenous regressor: ivreg2 posts no identification statistic,
    // so none the engine's fit left behind may stay in e()
    for (const char* nm : {"idstat", "iddf", "idp", "cd", "widstat", "cdf", "ccev", "cdev", "rkf"}) dropE(nm);
  }
  if (!redundUsed.empty() && !in.noid) {
    put("redstat", redstat);
    put("redp", redp);
    put("reddf", reddf);
    putS("redlist", joinS(redundUsed));
  } else if (in.noid) {
    for (const char* nm : {"redstat", "redp", "reddf"}) dropE(nm);
    putS("redlist", "");
  }
  if (wantFirst) {
    if (!firstStageTable.empty())
      putM("first", firstStageTable,
           {"rmse", "sheapr2", "pr2", "F", "df", "df_r", "pvalue", "SWF", "SWFdf1", "SWFdf2", "SWFp",
            "SWchi2", "SWchi2p", "SWr2", "APF", "APFdf1", "APFdf2", "APFp", "APchi2", "APchi2p", "APr2"},
           endogUsed);
    put("arf", arf);
    put("arfp", arfp);
    put("archi2", archi2);
    put("archi2p", archi2p);
    put("ardf", ardf);
    put("ardf_r", ardfr);
    put("sstat", sstat);
    put("sstatp", sstatp);
    put("sstatdf", sstatdf);
  }
  // S and W
  putM("S", f.S, instNamesUsed, instNamesUsed);
  if (f.hasW) putM("W", f.W, instNamesUsed, instNamesUsed);
  if (!vs.kernel.empty()) {
    putS("kernel", vs.kernel);
    put("bw", vs.bw);
    putS("tvar", tvarName);
    if (session.panelvar.has_value() && fr.pv != nullptr) putS("ivar", *session.panelvar);
    putS("bwchoice", bwChoice);
  }
  if (in.small) {
    put("df_r", dfr);
    putS("small", "small");
  }
  if (!in.nopartialsmall) putS("partialsmall", "small");
  else session.eval.eStrings.erase("partialsmall");
  std::string vce;
  // cluster() implies robust (e(vce) `robust cluster`)
  // (dkraay()'s clustering on the time variable does not: bank 8f2605b0 `dkraay(2)`:
  // `cluster ac bartlett bw=2`)
  const bool vceRobust = vs.robust || (clustered && in.dkraay == 0);
  if (vceRobust) vce = "robust";
  if (!clv.empty()) vce += std::string(vce.empty() ? "" : " ") + (clv.size() == 2 ? "two-way cluster" : "cluster");
  if (!vs.kernel.empty())
    vce += std::string(vce.empty() ? "" : " ") + (vceRobust ? "hac " : "ac ") + lowerS(vs.kernel) +
           " bw=" + fmtLevel(vs.bw);
  putS("vce", lowerS(vce));
  if (clustered) {
    put("N_clust", Nclust);
    // e(clustvar) as typed; e(clustvar1)/e(clustvar2) in the order the variance uses
    putS("clustvar", joinS(in.cluster));
  }
  if (clv.size() == 2) {
    put("N_clust1", Nclust1);
    put("N_clust2", Nclust2);
    putS("clustvar1", clv[0]);
    putS("clustvar2", clv[1]);
  }
  if (vs.robust || clustered) putS("vcetype", "Robust");
  // the variable lists
  {
    // e(inexog)/e(insts) keep the partialled-out variables; the 0 and 1 lists lose them
    // e(inexog), e(exexog), e(instd), e(insts): the lists as expanded, duplicates and
    // collinear terms included (bank 45f5a010: e(inexog) `make`, e(inexog0) `o.mpg o.make`)
    std::vector<std::string> instTyped = exexogTyped, instKept = exexogKept, instUsed = exexogUsed;
    for (const auto& x : inexogTyped) instTyped.push_back(x);
    for (const auto& x : inexogKeptNet) instKept.push_back(x);
    for (const auto& x : inexogUsedNet) instUsed.push_back(x);
    if (!partialKept.empty()) {
      putS("partial", joinS(partialKept));
      putS("partial1", joinS(partialUsed));
    }
    putS("inexog1", joinS(inexogUsedNet));
    putS("inexog0", joinS(inexogKeptNet));
    putS("inexog", joinS(inexogTyped));
    putS("exexog1", joinS(exexogUsed));
    putS("exexog0", joinS(exexogKept));
    putS("exexog", joinS(exexogTyped));
    putS("insts1", joinS(instUsed));
    putS("insts0", joinS(instKept));
    putS("insts", joinS(instTyped));
    putS("instd1", joinS(endogUsed));
    putS("instd0", joinS(endogKept));
    putS("instd", joinS(endogTyped));
    putS("ecollin", joinS(ecollin));
    putS("collin", joinS(collin));
    putS("dups", joinS(dupTerms));
    putS("depvar1", depTerms[0]);
    putS("depvar0", depTerms[0]);
    putS("depvar", depTerms[0]);
  }
  const bool mok = partialCt == 0;
  if (mok && K1 > 0) {
    putS("marginsnotok", "Residuals SCores");
    putS("marginsok", "XB default");
  } else if (mok) {
    putS("marginsok", "XB default");
  } else {
    putS("marginsnotok", "Residuals SCores XB default");
  }
  putS("properties", "b V");
  std::string model, title;
  if (in.est == "liml") {
    model = "liml";
    title = "LIML estimation";
    put("kclass", f.k);
    put("lambda", f.lambda);
    if (in.fuller > 0) put("fuller", in.fuller);
  } else if (in.est == "kclass") {
    model = "kclass";
    title = "k-class estimation";
    put("kclass", f.k);
  } else if (in.est == "iv") {
    model = K1 == 0 ? "ols" : "iv";
    title = K1 == 0 ? "OLS estimation" : "IV (2SLS) estimation";
  } else if (in.est == "cue") {
    model = "cue";
    title = "CUE estimation";
  } else {
    model = "gmm2s";
    title = "2-Step GMM estimation";
  }
  putS("model", model);
  putS("title", title);
  if (weighted) {
    putS("wexp", "=" + (in.wexpText.empty() ? in.wexp : in.wexpText));
    putS("wtype", in.wtype);
  }
  putS("ranktestcmd", "ranktest");
  put("nocollin", in.nocollin ? 1.0 : 0.0);
  put("partialcons", partialCons);
  put("cons", consD);
  {
    std::string h1, h3, h4;
    if (vs.robust || clustered) h1 = "heteroskedasticity";
    if (!vs.kernel.empty() && !clustered) h3 = "autocorrelation";
    if (in.kiefer) h3 = "within-cluster autocorrelation (Kiefer)";
    if (clustered) {
      h3 = clv.size() == 2 ? "clustering on " + clv[0] + " and " + clv[1] : "clustering on " + joinS(clv);
      if (!vs.kernel.empty())
        h4 = "and kernel-robust to common correlated disturbances (Driscoll-Kraay)";
    }
    const std::string hac = h1 + (!h1.empty() && !h3.empty() ? " and " : "") + h3;
    if (!hac.empty() && (in.est == "gmm2s" || in.est == "cue"))
      putS("hacsubtitleB", "Estimates efficient for arbitrary " + hac);
    else
      putS("hacsubtitleB", "Estimates efficient for homoskedasticity only");
    putS("hacsubtitleV", hac.empty() ? "Statistics consistent for homoskedasticity only"
                                     : "Statistics robust to " + hac);
    if (!h4.empty()) putS("hacsubtitleV2", h4);
  }
  putS("cmd", xt ? "xtivreg2" : "ivreg2");
  putS("ivreg2cmd", "ivreg2");
  putS("version", xt ? "01.0.17" : "04.1.12");
  putS("predict", xt ? "xtivreg2_p" : "ivreg2_p");
  if (!in.cmdline.empty()) putS("cmdline", in.cmdline);
  ojson xtHead;  // xtivreg2's header lines' numbers (drawn by the frontend)
  if (xt) {
    // xtivreg2's panel results over ivreg2's
    std::map<int, double> sizes;
    for (size_t i = 0; i < n; ++i) sizes[panelId[i]] += fw ? w[i] : 1.0;
    double mn = std::numeric_limits<double>::infinity(), mx = 0;
    for (const auto& [k, s] : sizes) {
      (void)k;
      mn = std::min(mn, s);
      mx = std::max(mx, s);
    }
    put("N_g", Ng);
    put("g_min", mn);
    put("g_max", mx);
    put("g_avg", (fw ? sumw : static_cast<double>(n)) / Ng);
    xtHead = {{"model", in.xtmodel}, {"N_g", Ng}, {"g_min", mn}, {"g_max", mx},
              {"g_avg", (fw ? sumw : static_cast<double>(n)) / Ng}, {"singleton", singletons}};
    put("df_b", dfm);
    put("sigma_e", rmse);
    putS("xtmodel", in.xtmodel);
    if (fe) put("singleton", singletons);
    putS("ivar", session.panelvar.value_or(std::string()));
    putS("tvar", tvarName);
    if (fe) {
      put("df_a", Ng);
      put("df_m", clustered ? dfm : Ng + dfm);
    }
  }
  // after the fit r() describes one name: the last name of the lists the footer shows,
  // in order: instrumented, included and excluded instruments (the "1" lists when
  // there are duplicates, collinearities or partialled-out terms), the partialled-out
  // terms (`_cons` last when the constant is one), duplicates, dropped collinear
  // terms, regressors reclassified as exogenous (bank 8380f82e `partial(weight)`:
  // _cons; 18be4322 xtivreg2 `partial(unemp)`: unemp; c5953547 `red(hours)`, c180566a
  // `orthog(turn)`, 14102e58 `endog(mpg)`: the last excluded instrument; 45f5a010: the
  // reclassified `mpg`)
  {
    const bool one = !collin.empty() || !dupTerms.empty() || partialCt > 0;
    std::vector<std::vector<std::string>> shown;
    if (K1 > 0) shown.push_back(one ? endogUsed : endogTyped);
    if (!inexogUsedNet.empty()) shown.push_back(one ? inexogUsedNet : inexogTyped);
    if (L1 > 0) shown.push_back(one ? exexogUsed : exexogTyped);
    if (partialCt > 0) {
      std::vector<std::string> pl = partialUsed;
      if (partialCons > 0) pl.push_back("_cons");
      shown.push_back(pl);
    }
    shown.push_back(dupTerms);
    shown.push_back(collin);
    shown.push_back(ecollin);
    std::string last;
    for (const auto& l : shown)
      if (!l.empty()) last = l.back();
    if (last.find('#') != std::string::npos) last.clear();  // an interaction: not posted here
    if (!last.empty()) {
      NameParts p;
      parseName(last, p);
      ojson ra;
      ra["scalars"] = {{"omit", (p.base || p.omitted) ? 1.0 : 0.0},
                       {"k_fac", p.factor ? 1.0 : 0.0},
                       {"k_var", p.factor ? 0.0 : 1.0},
                       {"k_Lvar", 0.0},
                       {"k_func", 0.0}};
      ra["macros"] = {{"name", p.var}, {"type", p.factor ? "factor" : "variable"}};
      if (p.factor) ra["scalars"]["level"] = p.level;
      // an operator term: r(op) and r(ts_op) (bank f698ce75 `D.drinkage`: D, D)
      if (!p.ops.empty()) {
        ra["macros"]["op"] = canonOps(p.ops);
        ra["macros"]["ts_op"] = canonOps(p.ops);
      }
      if (block.contains("r_after_fit") && block["r_after_fit"].is_object() &&
          block["r_after_fit"].contains("macros") && block["r_after_fit"]["macros"].contains("names"))
        ra["macros"]["names"] = block["r_after_fit"]["macros"]["names"];
      block["r_after_fit"] = ra;
      if (session.lastEstBlock.has_value() && session.lastEstBlock->is_object())
        (*session.lastEstBlock)["r_after_fit"] = ra;
    }
  }
  // ── the reduced form (rf/saverf) and the first-stage system (sfirst/savesfirst),
  // stored as ivreg2 stores them; ivreg2 stores them before it posts its own results,
  // so the parent's e() is held across the stores and put back ──
  const std::string defPrefix = xt ? "_xtivreg2_" : "_ivreg2_";
  auto eqName = [](std::string s) {
    for (auto& ch : s)
      if (ch == '.') ch = '_';
    return s;
  };
  std::string rfeq, sfirsteq;
  // savefirst: ivreg2 posts every stored stage -- each first stage, the reduced form and
  // the system -- from the one first-stage system it computes (its b, V and S, V under
  // the fit's small-sample factor, dof() N - L - dofminus - sdofminus), so each first
  // stage is stored from this fit's system as well, under the name the engine's stored
  // stage took (the engine's stage is a separate regression: it ran unweighted under
  // fweight/iweight, kept partial() terms, ignored dofminus()/sdofminus(), and carried no
  // e(S)). xtivreg2's stages are ivreg2's on the transformed data (fe: within, fd: first
  // differences).
  // ivreghdfe: its engine sample fit stores no first stage at all (with absorb() it
  // would be the unpartialled one), so every first stage is stored from this fit, with
  // or without absorb() and weights, and named in e(firsteqs)
  const bool hdfeCmd = in.cmd == "ivreghdfe";
  const bool refirst = firstBlock && in.savefirst;
  std::string firsteqs;
  if (firstBlock && (in.rf || in.saverf || in.sfirst || in.savesfirst || refirst)) {
    const LastModel parentLm = *session.lastModel();
    const auto scSnap = session.eval.eScalars;
    const auto stSnap = session.eval.eStrings;
    const auto mxSnap = session.eval.eMatrices;
    const auto onFitSnap = session.eOnFitNames;
    const auto blockSnap = session.lastEstBlock;
    const double L_ = static_cast<double>(L);
    const double vfac = clustered ? (N - 1) / (N - L_ - sdofminus) * Nclust / (Nclust - 1)
                                  : (N - dofminus) / (N - L_ - dofminus - sdofminus);
    const double dofS = N - L_ - dofminus - sdofminus;
    // A stage's e(b) and e(V) carry the base and omitted columns back at zero, in the
    // order the instruments were given (unless bvclean): the excluded instruments, then
    // the included exogenous ones, as instNamesAll lists them; e(S) keeps the columns the
    // fit used. Under ivreghdfe's bvclean, or should a used column not be found in that
    // list, the stage is posted on the used columns alone.
    std::vector<std::string> instNamesAll = withCons(exexogKept, inexogKeptNet);
    std::vector<int> zpos(instNamesAll.size(), -1);
    for (size_t a = 0; a < instNamesAll.size(); ++a) {
      const auto it = std::find(instNamesUsed.begin(), instNamesUsed.end(), instNamesAll[a]);
      if (it != instNamesUsed.end()) zpos[a] = static_cast<int>(it - instNamesUsed.begin());
    }
    bool usedOnly = in.bvclean;
    for (const auto& x : instNamesUsed)
      usedOnly = usedOnly || std::find(instNamesAll.begin(), instNamesAll.end(), x) == instNamesAll.end();
    if (usedOnly) {
      instNamesAll = instNamesUsed;
      zpos.assign(instNamesUsed.size(), 0);
      for (size_t a = 0; a < instNamesUsed.size(); ++a) zpos[a] = static_cast<int>(a);
    }
    // xtivreg2, fe: the stored reduced form and first stages are ivreg2's on the
    // within-transformed data, carrying xtivreg2's panel results, e(cmd) xtivreg2 and an
    // empty title; the stored system is ivreg2's unchanged. Under fd the stored stages
    // are ivreg2's own on the differenced data.
    double gMin = kNaN, gAvg = kNaN, gMax = kNaN;
    if (xtHead.is_object()) {
      gMin = xtHead.value("g_min", kNaN);
      gAvg = xtHead.value("g_avg", kNaN);
      gMax = xtHead.value("g_max", kNaN);
    }
    // eqs: the system's equations (empty: one equation); bv, Vv and Sv on the used
    // columns instNamesUsed, equation by equation
    auto storeOne = [&](const std::string& name, const std::string& title, const std::string& model,
                        const std::string& depvar, const std::vector<std::string>& eqs,
                        const std::vector<double>& bv, const Mat& Vv, const Mat& Sv, double rm) {
      const bool single = eqs.empty();
      const bool repost = xt && fe && single;
      const size_t nEq = single ? 1 : eqs.size();
      const size_t L0 = instNamesAll.size();
      std::vector<std::string> bn, bnS;
      std::vector<int> col;
      for (size_t e = 0; e < nEq; ++e) {
        const std::string eq = single ? std::string() : eqs[e] + ":";
        for (size_t l = 0; l < L; ++l) bnS.push_back(eq + instNamesUsed[l]);
        for (size_t a = 0; a < L0; ++a) {
          bn.push_back(eq + instNamesAll[a]);
          col.push_back(zpos[a] < 0 ? -1 : static_cast<int>(e * L) + zpos[a]);
        }
      }
      std::vector<double> bF(bn.size(), 0.0);
      Mat VF = zeros(bn.size(), bn.size());
      for (size_t a = 0; a < bn.size(); ++a) {
        if (col[a] < 0) continue;
        bF[a] = bv[static_cast<size_t>(col[a])];
        for (size_t c = 0; c < bn.size(); ++c)
          if (col[c] >= 0) VF[a][c] = Vv[static_cast<size_t>(col[a])][static_cast<size_t>(col[c])];
      }
      LastModel f = parentLm;
      f.fitSerial = LastModel().fitSerial;
      f.stataCmd = repost ? "xtivreg2" : "ivreg2";
      f.y = depvar;
      f.depvar = depvar;
      f.x = in.exexog;
      for (const auto& x : in.exog) f.x.push_back(x);
      f.ivEndog.clear();
      f.ivExog.clear();
      f.ivInstruments.clear();
      f.fe.clear();
      f.eVce.reset();
      ojson blk;
      blk["type"] = "estimation";
      blk["estimator"] = "ivreg2";
      blk["depvar"] = depvar;
      blk["n_obs"] = std::floor(N);
      blk["coeftable"] = e3::coeftableFromPosting(bn, bF, VF, dofS);
      // a base level or an omitted term: drawn as omitted, as the fit's own table draws it
      for (size_t a = 0; a < bn.size(); ++a)
        if (col[a] < 0) {
          ojson& r = blk["coeftable"][a];
          r["b"] = 0.0;
          r["se"] = 0.0;
          r["omitted"] = true;
        }
      // Every stored stage (ivreg2, xtivreg2, ivreghdfe) is a posting of b and V (on the
      // fit's own data: within- or first-differenced under xtivreg2, with absorbed effects
      // and partial() terms partialled out, under ivreg2's small-sample factors and the
      // fit's weights), which no least-squares refit of the stored variables on the data
      // in memory reproduces. The model is marked as one the engine cannot refit, so
      // test / lincom / nlcom / testparm read e(b), e(V) and e(df_r) as Stata's do, and
      // the verbs that would need a refit (predict, margins) refuse by name. Its reply is
      // the stage's own (not the parent fit's), which `ereturn list` and _b[] read.
      {
        f.cobraCmd = "ivreg2_stage";
        f.fitWeight.clear();
        f.fitWtype.clear();
        f.fitWexp.clear();
        f.estHandle.clear();
        ojson res = ojson::object();
        res["coeftable"] = blk["coeftable"];
        res["n_obs"] = std::floor(N);
        if (single) {
          res["df_m"] = L_ - consD + sdofminus - partialCons;
          res["rmse"] = rm;
        }
        res["df_r"] = dofS;
        f.result = res;
      }
      session.setLastModel(f);
      session.lastEstBlock = blk;
      e3::postBV(session, bn, bF, VF);
      put("N", std::floor(N));
      if (single) {
        put("rmse", rm);
        put("df_r", dofS);
        put("df_m", L_ - consD + sdofminus - partialCons);
      } else {
        // the system is posted with dof() as well (e(df_r), its t statistics: bank
        // 52039595's sfirst table)
        put("df_r", dofS);
      }
      put("k_eq", static_cast<double>(K1));
      putS("cmd", "ivreg2");
      putS("model", model);
      putS("depvar", depvar);
      putM("S", Sv, bnS, bnS);
      putS("vce", lowerS(vce));
      if (clustered) {
        put("N_clust", Nclust);
        putS("clustvar", joinS(in.cluster));
      }
      if (vs.robust || clustered) putS("vcetype", "Robust");
      if (repost) {
        const double dfb = L_ - consD + sdofminus - partialCons;
        putS("cmd", "xtivreg2");
        put("N_g", Ng);
        put("df_a", Ng);
        put("df_b", dfb);
        // fixed effects with cluster use up no degrees of freedom
        put("df_m", clustered ? dfb : Ng + dfb);
        put("sigma_e", rm);
        put("g_min", gMin);
        put("g_avg", gAvg);
        put("g_max", gMax);
        putS("xtmodel", "fe");
        putS("version", "01.0.17");
        putS("predict", "xtivreg2_p");
        putS("ivar", session.panelvar.value_or(std::string()));
        putS("tvar", tvarName);
      }
      (void)runEststo(name, repost ? std::string() : title, session, "", false);
      // xtivreg2, fe leaves no `_est_NAME` variable on the data for the stored stages
      // (bank 8104e3a5 `xtivreg2 ..., fe saverf saverfp(rf_)`: c(k) 37)
      if (xt && fe) {
        const auto it = session.estimatesModels.find(name);
        if (it != session.estimatesModels.end() && it->second && it->second->esampleVar) {
          auto sm = std::make_shared<SessionState::StoredModel>(*it->second);
          sm->esampleVar = false;
          session.estimatesModelSet(name, std::move(sm));
          (void)runDrop({"_est_" + name}, session);
        }
      }
    };
    if (in.rf || in.saverf) {
      const std::string pre = in.saverfprefix.empty() ? defPrefix : in.saverfprefix;
      rfeq = eqName(pre + depTerms[0]);
      std::vector<double> bv(L);
      for (size_t l = 0; l < L; ++l) bv[l] = fsB[l][0];
      storeOne(rfeq, "Reduced-form regression: " + depTerms[0], "rf", depTerms[0], {}, bv,
               scale(sub(fsV, 0, L, 0, L), vfac), sub(fsS, 0, L, 0, L), rmseRf);
    }
    if (refirst) {
      const std::string pre = in.savefprefix.empty() ? defPrefix : in.savefprefix;
      for (size_t e = 1; e <= K1; ++e) {
        std::vector<double> bv(L);
        for (size_t l = 0; l < L; ++l) bv[l] = fsB[l][e];
        const std::string nm = eqName(pre + endogUsed[e - 1]);
        storeOne(nm, "First-stage regression: " + endogUsed[e - 1], "first", endogUsed[e - 1],
                 {}, bv, scale(sub(fsV, e * L, (e + 1) * L, e * L, (e + 1) * L), vfac),
                 sub(fsS, e * L, (e + 1) * L, e * L, (e + 1) * L), fsRmse[e]);
        firsteqs += (firsteqs.empty() ? "" : " ") + nm;
      }
    }
    if (in.sfirst || in.savesfirst) {
      const std::string pre = in.savesfprefix.empty() ? defPrefix : in.savesfprefix;
      sfirsteq = eqName(pre + "sfirst_" + depTerms[0]);
      std::vector<double> bv;
      std::vector<std::string> eqs = {depTerms[0]};
      for (const auto& x : endogUsed) eqs.push_back(x);
      for (size_t e = 0; e < eqs.size(); ++e)
        for (size_t l = 0; l < L; ++l) bv.push_back(fsB[l][e]);
      storeOne(sfirsteq, "System of first-stage/reduced form regressions", "sfirst", depTerms[0], eqs, bv,
               scale(fsV, vfac), fsS, kNaN);
    }
    session.setLastModel(parentLm);
    session.eval.eScalars = scSnap;
    session.eval.eStrings = stSnap;
    session.eval.eMatrices = mxSnap;
    session.eOnFitNames = onFitSnap;
    session.lastEstBlock = blockSnap;
    // rf and sfirst alone display the stored results and then drop them
    if (!in.saverf && !rfeq.empty()) {
      (void)runEststoManage("drop", rfeq, session);
      rfeq.clear();
    }
    std::string listed = sfirsteq;
    if (!in.savesfirst && !sfirsteq.empty()) {
      (void)runEststoManage("drop", sfirsteq, session);
      sfirsteq.clear();
    }
    if (!rfeq.empty()) putS("rfeq", rfeq);
    if (!sfirsteq.empty()) putS("sfirsteq", sfirsteq);
    if (hdfeCmd && !firsteqs.empty()) putS("firsteqs", firsteqs);
    // sfirst's display of the stored system leaves its name in r(names) (bank 52039595)
    // (xtivreg2's replay passes no sfirst on, so its r() stays ivreg2's: bank 0c870713)
    if (in.sfirst && !listed.empty() && !xt) {
      ojson ra;
      ra["macros"] = {{"names", listed}};
      ra["scalars"] = ojson::object();
      block["r_after_fit"] = ra;
      if (session.lastEstBlock.has_value() && session.lastEstBlock->is_object())
        (*session.lastEstBlock)["r_after_fit"] = ra;
    }
  }

  // ── what the app draws: every number from this fit (the frontend lays out ivreg2's
  // header, the supplementary first-stage / reduced-form tables, the coefficient
  // table and ivreg2's footers from these fields: estimation-format.js) ──
  {
    const double lev = block.contains("level") && block["level"].is_number()
                           ? block["level"].get<double>()
                           : static_cast<double>(session.level);
    auto jnum = [](double v) -> ojson { return std::isfinite(v) ? ojson(v) : ojson(nullptr); };
    // coefficient rows (t with `df` > 0, z otherwise); a base or omitted term drawn as omitted
    auto rowsOf = [&](const std::vector<std::string>& nm, const std::vector<double>& bv, const Mat& Vv,
                      double df) {
      ojson ct = ojson::array();
      const double alpha = 1.0 - lev / 100.0;
      const double crit = df > 0 ? cecon::t_critical(alpha, df) : cecon::z_critical(alpha);
      for (size_t a = 0; a < nm.size(); ++a) {
        ojson r;
        const size_t c2 = nm[a].find(':');
        const std::string term = c2 == std::string::npos ? nm[a] : nm[a].substr(c2 + 1);
        r["name"] = nm[a];
        const double se = Vv[a][a] >= 0 ? std::sqrt(Vv[a][a]) : kNaN;
        if (termOmit(term)) {
          // e(b) and e(V) hold 0 for a base or omitted term, so _b[] and _se[] read 0;
          // the renderer draws the row as omitted
          r["b"] = 0.0;
          r["se"] = 0.0;
          r["omitted"] = true;
          r["t"] = nullptr;
          r["p"] = nullptr;
          r["ci_lo"] = nullptr;
          r["ci_hi"] = nullptr;
        } else {
          r["b"] = jnum(bv[a]);
          r["se"] = jnum(se);
          const double t = se > 0 ? bv[a] / se : kNaN;
          r["t"] = jnum(t);
          r["p"] = jnum(df > 0 ? cecon::t_twosided_pvalue(t, df) : std::erfc(std::fabs(t) / std::sqrt(2.0)));
          r["ci_lo"] = jnum(bv[a] - crit * se);
          r["ci_hi"] = jnum(bv[a] + crit * se);
        }
        ct.push_back(r);
      }
      return ct;
    };
    auto eS = [&session](const std::string& k) { return session.eval.eStrings.get(k); };
    ojson iv;
    iv["title"] = title;
    iv["model"] = model;
    if (xt) iv["xt"] = xtHead;
    if (in.est == "liml" || in.est == "kclass") iv["kclass"] = jnum(f.k);
    if (in.est == "liml") iv["lambda"] = jnum(f.lambda);
    if (in.est == "liml" && in.fuller > 0) iv["fuller"] = in.fuller;
    iv["hac_b"] = eS("hacsubtitleB");
    iv["hac_v"] = eS("hacsubtitleV");
    iv["hac_v2"] = eS("hacsubtitleV2");
    if (!vs.kernel.empty()) {
      iv["kernel"] = vs.kernel;
      iv["bw"] = vs.bw;
      iv["bwchoice"] = bwChoice;
      iv["tvar"] = tvarName;
      if (session.panelvar.has_value() && fr.pv != nullptr) iv["ivar"] = *session.panelvar;
    }
    if (clustered) {
      if (clv.size() == 2) {
        iv["clusters"] = ojson::array({ojson{{"var", clv[0]}, {"n", Nclust1}}, ojson{{"var", clv[1]}, {"n", Nclust2}}});
      } else {
        iv["clusters"] = ojson::array({ojson{{"var", joinS(in.cluster)}, {"n", Nclust}}});
      }
    }
    iv["N"] = std::floor(N);
    // a weighted fit's note "(sum of wgt is ...)", drawn first
    if (weighted) iv["sum_w"] = sumw;
    iv["Fdf1"] = Fdf1;
    iv["Fdf2"] = dfr;
    iv["F"] = jnum(F);
    iv["Fp"] = jnum(Fp);
    iv["yyc"] = yyc;
    iv["yy"] = yy;
    iv["rss"] = rss;
    iv["r2c"] = jnum(r2c);
    iv["r2u"] = jnum(r2u);
    iv["rmse"] = jnum(rmse);
    iv["robust"] = vs.robust || clustered;
    iv["has_kernel"] = !vs.kernel.empty();
    iv["endog_ct"] = static_cast<double>(K1);
    if (id.have) {
      iv["idstat"] = jnum(id.idstat);
      iv["iddf"] = jnum(id.iddf);
      iv["idp"] = jnum(id.idp);
      iv["cdf"] = jnum(id.cdf);
      iv["widstat"] = jnum(id.widstat);
      // the Stock-Yogo critical values listed under the Cragg-Donald F
      ojson sy = ojson::array();
      for (const auto& [lab, cv] : ivreg2StockYogo(model, in.est == "liml" && in.fuller > 0,
                                                   static_cast<int>(L1), static_cast<int>(K1)))
        sy.push_back(ojson{{"label", lab}, {"cv", cv}});
      iv["stock_yogo"] = sy;
    }
    if (!redundUsed.empty() && !in.noid) {
      iv["redstat"] = jnum(redstat);
      iv["reddf"] = jnum(reddf);
      iv["redp"] = jnum(redp);
      iv["redlist"] = drop0(redundUsed);
    }
    iv["j"] = jnum(j);
    iv["jdf"] = jdf;
    iv["jp"] = jnum(j != 0 && std::isfinite(j) ? chi2p(jdf, j) : kNaN);
    iv["nocollin"] = in.nocollin;
    if (!orthogUsed.empty()) {
      iv["cstat"] = jnum(cstat);
      iv["cstatdf"] = jnum(cstatdf);
      iv["cstatp"] = jnum(cstatp);
      iv["cjp"] = jnum(std::isfinite(cstat) ? chi2p(jdf - cstatdf, j - cstat) : kNaN);
      iv["clist"] = orthogUsed;
    }
    if (!endogTestUsed.empty()) {
      iv["estat"] = jnum(estat);
      iv["estatdf"] = jnum(estatdf);
      iv["estatp"] = jnum(estatp);
      iv["elist"] = endogTestUsed;
    }
    if (in.est == "liml" && !vs.robust && !clustered && vs.kernel.empty()) {
      const double arubin = (N - dofminus) * std::log(f.lambda);
      iv["arubin"] = jnum(arubin);
      iv["arubindf"] = jdf;
      iv["arubinp"] = jnum(jdf != 0 ? chi2p(jdf, arubin) : kNaN);
    }
    // the footer's variable lists (base and omitted terms are not shown)
    {
      const bool one = !collin.empty() || !dupTerms.empty() || partialCt > 0;
      ojson lists;
      lists["instd"] = drop0(one ? endogUsed : endogTyped);
      lists["inexog"] = drop0(one ? inexogUsedNet : inexogTyped);
      lists["exexog"] = drop0(one ? exexogUsed : exexogTyped);
      std::vector<std::string> pl = drop0(partialUsed);
      if (partialCons > 0) pl.push_back("_cons");
      lists["partial"] = pl;
      lists["dups"] = drop0(dupTerms);
      lists["collin"] = drop0(collin);
      lists["ecollin"] = drop0(ecollin);
      iv["lists"] = lists;
      // ivreghdfe's nopartialsmall: the partialled-out note says the small-sample
      // adjustments leave them out of K
      if (in.nopartialsmall) iv["nopartialsmall"] = true;
    }
    // the supplementary tables ivreg2 shows above its main output: the reduced form
    // (rf), each first stage (first), the first-stage system (sfirst), then the
    // first-stage summary (first, ffirst, sfirst)
    ojson pre = ojson::array();
    if (K1 > 0 && !fsB.empty()) {
      const double L_ = static_cast<double>(L);
      const double vfac = clustered ? (N - 1) / (N - L_ - sdofminus) * Nclust / (Nclust - 1)
                                    : (N - dofminus) / (N - L_ - dofminus - sdofminus);
      const double dofS = N - L_ - dofminus - sdofminus;
      auto eqTable = [&](size_t e) {  // column e of the system: 0 the depvar, k+1 endog k
        std::vector<double> bv(L);
        for (size_t l = 0; l < L; ++l) bv[l] = fsB[l][e];
        return rowsOf(instNamesUsed, bv, scale(sub(fsV, e * L, (e + 1) * L, e * L, (e + 1) * L), vfac), dofS);
      };
      if (in.rf) {
        ojson t;
        t["kind"] = "rf";
        t["depvar"] = depTerms[0];
        t["coeftable"] = eqTable(0);
        t["df_r"] = dofS;
        pre.push_back(t);
      }
      if (in.first && !firstStageTable.empty()) {
        for (size_t k = 0; k < K1; ++k) {
          ojson t;
          t["kind"] = "first";
          t["depvar"] = endogUsed[k];
          t["coeftable"] = eqTable(k + 1);
          t["df_r"] = dofS;
          t["F"] = jnum(firstStageTable[3][k]);
          t["df"] = jnum(firstStageTable[4][k]);
          t["dfr"] = jnum(firstStageTable[5][k]);
          t["pvalue"] = jnum(firstStageTable[6][k]);
          t["SWF"] = jnum(firstStageTable[7][k]);
          t["SWFdf1"] = jnum(firstStageTable[8][k]);
          t["SWFdf2"] = jnum(firstStageTable[9][k]);
          t["SWFp"] = jnum(firstStageTable[10][k]);
          pre.push_back(t);
        }
      }
      if (in.sfirst) {
        std::vector<std::string> bn, eqs = {depTerms[0]};
        std::vector<double> bv;
        for (const auto& x : endogUsed) eqs.push_back(x);
        for (size_t e = 0; e < eqs.size(); ++e)
          for (size_t l = 0; l < L; ++l) {
            bn.push_back(eqs[e] + ":" + instNamesUsed[l]);
            bv.push_back(fsB[l][e]);
          }
        ojson t;
        t["kind"] = "sfirst";
        t["depvar"] = depTerms[0];
        t["coeftable"] = rowsOf(bn, bv, scale(fsV, vfac), 0);
        pre.push_back(t);
      }
      if ((in.first || in.ffirst || in.sfirst) && !firstStageTable.empty()) {
        ojson ff;
        ojson rows = ojson::array();
        for (size_t k = 0; k < K1; ++k)
          rows.push_back({{"var", endogUsed[k]},
                          {"F", jnum(firstStageTable[3][k])},
                          {"pvalue", jnum(firstStageTable[6][k])},
                          {"SWchi2", jnum(firstStageTable[11][k])},
                          {"SWchi2p", jnum(firstStageTable[12][k])},
                          {"SWF", jnum(firstStageTable[7][k])}});
        ff["rows"] = rows;
        ff["df"] = jnum(firstStageTable[4][0]);
        ff["df_r"] = jnum(firstStageTable[5][0]);
        ff["SWFdf1"] = jnum(firstStageTable[8][0]);
        ff["SWFdf2"] = jnum(firstStageTable[9][0]);
        // the summary under the table: the Stock-Yogo values for one endogenous
        // regressor and for (K1, L1), the identification tests (absent under noid),
        // the weak-instrument-robust tests and the counts
        auto syArr = [&](int nendog) {
          ojson a = ojson::array();
          for (const auto& [lab, cv] : ivreg2StockYogo(model, in.est == "liml" && in.fuller > 0,
                                                       static_cast<int>(L1), nendog))
            a.push_back(ojson{{"label", lab}, {"cv", cv}});
          return a;
        };
        ff["stock_yogo_1"] = syArr(1);
        ff["stock_yogo_k"] = syArr(static_cast<int>(K1));
        if (id.have) {
          ff["idstat"] = jnum(id.idstat);
          ff["iddf"] = jnum(id.iddf);
          ff["idp"] = jnum(id.idp);
          ff["cdf"] = jnum(id.cdf);
          if (vs.nonIid()) ff["rkf"] = jnum(id.rkf);
        }
        ff["arf"] = jnum(arf);
        ff["arfp"] = jnum(arfp);
        ff["archi2"] = jnum(archi2);
        ff["archi2p"] = jnum(archi2p);
        ff["ardf"] = jnum(ardf);
        ff["ardf_r"] = jnum(ardfr);
        ff["sstat"] = jnum(sstat);
        ff["sstatp"] = jnum(sstatp);
        ff["sstatdf"] = jnum(sstatdf);
        ff["N"] = std::floor(N);
        ff["rankxx"] = rankxx;
        ff["rankzz"] = rankzz;
        ff["endog_ct"] = static_cast<double>(K1);
        ff["exexog_ct"] = static_cast<double>(L1);
        if (!partialUsed.empty()) ff["partial_ct"] = partialCt;
        iv["ffirst"] = ff;
      } else if (in.first || in.ffirst || in.sfirst) {
        // no first-stage matrix (missing values in a first stage): ivreg2 says so
        iv["ffirst"] = ojson{{"missing", true}};
      }
      // the main block's first-stage F per endogenous regressor (this fit's statistic)
      ojson fsF = ojson::object();
      if (!firstStageTable.empty())
        for (size_t k = 0; k < K1; ++k) fsF[endogUsed[k]] = jnum(firstStageTable[3][k]);
      block["first_stage_F"] = fsF;
    } else {
      block.erase("first_stage_F");
    }
    iv["pre"] = pre;
    block["ivreg2"] = iv;
    // the generic fields, from this fit
    block["n_obs"] = std::floor(N);
    block["kp_wald_F"] = vs.nonIid() && id.have ? jnum(id.widstat) : ojson(nullptr);
    if (!homosk && jdf > 0 && std::isfinite(j)) {
      block["hansen_j"] = j;
      block["hansen_j_p"] = jnum(chi2p(jdf, j));
    } else {
      block.erase("hansen_j");
      block.erase("hansen_j_p");
    }
    block["n_clusters"] = clustered ? Nclust : 0.0;
    // the engine's first-stage texts and notes are not this fit's: ivreg2's own
    // supplementary tables and footers above replace them
    block.erase("warnings");
    if (session.lastEstBlock.has_value() && session.lastEstBlock->is_object()) {
      ojson& lb = *session.lastEstBlock;
      for (const char* k : {"ivreg2", "n_obs", "kp_wald_F", "first_stage_F", "n_clusters"})
        if (block.contains(k)) lb[k] = block[k];
      for (const char* k : {"hansen_j", "hansen_j_p", "first_stage_F"})
        if (!block.contains(k)) lb.erase(k);
      for (const char* k : {"hansen_j", "hansen_j_p"})
        if (block.contains(k)) lb[k] = block[k];
      lb.erase("warnings");
    }
  }
  *posted = true;
  return std::nullopt;
}

// ── the design machinery, for the official panel IV command (see the header) ──
namespace {
Frame designFrame(SessionState& session, const std::vector<int64_t>& rows) {
  Frame fr;
  fr.session = &session;
  fr.ds = session.datastore();
  fr.rows = rows;
  if (session.timevar.has_value()) fr.tv = fr.col(*session.timevar);
  if (session.panelvar.has_value()) fr.pv = fr.col(*session.panelvar);
  if (session.delta.has_value()) fr.delta = *session.delta;
  return fr;
}
}  // namespace

int ivDesignExpand(SessionState& session, const std::vector<int64_t>& rows,
                   const std::vector<std::string>& toks, std::vector<std::string>& out, std::string* msg,
                   int* rc) {
  Frame fr = designFrame(session, rows);
  if (fr.ds == nullptr) {
    *msg = "no data in memory";
    *rc = 0;
    return 1;
  }
  const ExpStatus s = expandList(fr, toks, out);
  *msg = s.msg;
  *rc = s.rc;
  return s.code;
}

bool ivDesignColumn(SessionState& session, const std::vector<int64_t>& rows, const std::string& term,
                    std::vector<double>& out) {
  Frame fr = designFrame(session, rows);
  if (fr.ds == nullptr) return false;
  return sampleColumn(fr, term, out);
}

std::vector<size_t> ivDesignCollinear(SessionState& session, const std::vector<int64_t>& rows,
                                      const std::vector<std::string>& names, bool cons, bool* bad) {
  Frame fr = designFrame(session, rows);
  const std::vector<double> c(rows.size(), 1.0);
  bool b = false;
  std::vector<size_t> out = collinearNew(fr, names, c, cons, /*within=*/false, b);
  *bad = b || fr.ds == nullptr;
  return out;
}

bool ivDesignOmitted(const std::string& term) { return termOmit(term); }
std::string ivDesignMarkOmitted(const std::string& term) { return putOmit(term); }
bool ivDesignHasString(SessionState& session, const std::string& term) {
  Frame fr = designFrame(session, {});
  return fr.ds != nullptr && termHasString(fr, term);
}

}  // namespace piet::handlers
