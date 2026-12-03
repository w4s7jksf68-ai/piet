// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Multiple imputation: the numerical core of `mi impute pmm`, `logit`,
// `ologit`, `chained` and `mvn` -- see mi_impute_internal.h for the methods
// and their source ([MI] Methods and formulas of each method's entry).
#include "mi_impute_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <numeric>

#include "core/distributions.h"  // normal_icdf

namespace piet::handlers::mi::impute {

namespace {

const double kNaN = std::numeric_limits<double>::quiet_NaN();

Mat zeros(size_t r, size_t c) { return Mat(r, Vec(c, 0.0)); }

// The generalised inverse of a symmetric matrix by sweeping the pivots in the
// order given; a pivot that is not positive relative to its original diagonal
// (collinear with the pivots swept before it) is dropped: its row and column
// are zero. `dropped` receives the flags.
Mat sweepInverse(Mat A, const std::vector<size_t>& order, std::vector<char>* dropped) {
  const size_t k = A.size();
  std::vector<double> d0(k);
  for (size_t i = 0; i < k; ++i) d0[i] = std::fabs(A[i][i]);
  std::vector<char> drop(k, 0);
  for (size_t p : order) {
    const double D = A[p][p];
    if (!(D > 0) || !(D > 1e-13 * d0[p])) {
      drop[p] = 1;
      for (size_t j = 0; j < k; ++j) A[p][j] = A[j][p] = 0;
      continue;
    }
    for (size_t j = 0; j < k; ++j) A[p][j] /= D;
    for (size_t i = 0; i < k; ++i) {
      if (i == p) continue;
      const double B = A[i][p];
      if (B == 0) continue;
      for (size_t j = 0; j < k; ++j) A[i][j] -= B * A[p][j];
      A[i][p] = -B / D;
    }
    A[p][p] = 1.0 / D;
  }
  for (size_t p = 0; p < k; ++p)
    if (drop[p])
      for (size_t j = 0; j < k; ++j) A[p][j] = A[j][p] = 0;
  if (dropped != nullptr) *dropped = drop;
  return A;
}

// Lower Cholesky factor of a symmetric positive-definite matrix; false when
// it is not positive definite.
bool cholesky(const Mat& A, Mat* L) {
  const size_t n = A.size();
  *L = zeros(n, n);
  for (size_t j = 0; j < n; ++j) {
    double s = A[j][j];
    for (size_t k = 0; k < j; ++k) s -= (*L)[j][k] * (*L)[j][k];
    if (!(s > 0)) return false;
    (*L)[j][j] = std::sqrt(s);
    for (size_t i = j + 1; i < n; ++i) {
      double t = A[i][j];
      for (size_t k = 0; k < j; ++k) t -= (*L)[i][k] * (*L)[j][k];
      (*L)[i][j] = t / (*L)[j][j];
    }
  }
  return true;
}

// Inverse of a symmetric positive-definite matrix (via its Cholesky factor).
bool spdInverse(const Mat& A, Mat* out, double* logdet = nullptr) {
  Mat L;
  if (!cholesky(A, &L)) return false;
  const size_t n = A.size();
  Mat Li = zeros(n, n);
  for (size_t j = 0; j < n; ++j) {
    Li[j][j] = 1.0 / L[j][j];
    for (size_t i = j + 1; i < n; ++i) {
      double s = 0;
      for (size_t k = j; k < i; ++k) s += L[i][k] * Li[k][j];
      Li[i][j] = -s / L[i][i];
    }
  }
  *out = zeros(n, n);
  for (size_t i = 0; i < n; ++i)
    for (size_t j = 0; j <= i; ++j) {
      double s = 0;
      for (size_t k = i; k < n; ++k) s += Li[k][i] * Li[k][j];
      (*out)[i][j] = (*out)[j][i] = s;
    }
  if (logdet != nullptr) {
    double ld = 0;
    for (size_t i = 0; i < n; ++i) ld += 2.0 * std::log(L[i][i]);
    *logdet = ld;
  }
  return true;
}

// The submatrix of the kept indices.
Mat sub(const Mat& A, const std::vector<size_t>& idx) {
  Mat S = zeros(idx.size(), idx.size());
  for (size_t i = 0; i < idx.size(); ++i)
    for (size_t j = 0; j < idx.size(); ++j) S[i][j] = A[idx[i]][idx[j]];
  return S;
}

// theta + chol(V restricted to the kept parameters) z, z standard normal.
bool drawNormal(const Vec& theta, const Mat& V, const std::vector<char>& dropped, double scale, Draws& dr,
                Vec* out) {
  std::vector<size_t> keep;
  for (size_t i = 0; i < theta.size(); ++i)
    if (!dropped[i]) keep.push_back(i);
  Mat L;
  if (!keep.empty() && !cholesky(sub(V, keep), &L)) return false;
  Vec z(keep.size());
  for (auto& v : z) v = dr.normal();
  *out = theta;
  for (size_t i = 0; i < keep.size(); ++i) {
    double s = 0;
    for (size_t j = 0; j <= i; ++j) s += L[i][j] * z[j];
    (*out)[keep[i]] += scale * s;
  }
  return true;
}

// The predictor row of observation r: the columns, then the constant.
void zrow(const Columns& X, bool constant, long long r, Vec* z) {
  z->resize(X.size() + (constant ? 1 : 0));
  for (size_t c = 0; c < X.size(); ++c) (*z)[c] = (*X[c])[static_cast<size_t>(r)];
  if (constant) z->back() = 1.0;
}

double dot(const Vec& a, const Vec& b) {
  double s = 0;
  for (size_t i = 0; i < a.size(); ++i) s += a[i] * b[i];
  return s;
}

double invlogit(double x) { return x >= 0 ? 1.0 / (1.0 + std::exp(-x)) : std::exp(x) / (1.0 + std::exp(x)); }

// Cross-product matrix of the fit rows; the collinear columns are found by
// sweeping the constant first, then the predictors in order (so a predictor
// that is constant is the one dropped, not the constant).
Mat crossProduct(const Columns& X, bool constant, const std::vector<long long>& fit) {
  const size_t k = X.size() + (constant ? 1 : 0);
  Mat A = zeros(k, k);
  Vec z;
  for (long long r : fit) {
    zrow(X, constant, r, &z);
    for (size_t i = 0; i < k; ++i)
      for (size_t j = 0; j <= i; ++j) A[i][j] += z[i] * z[j];
  }
  for (size_t i = 0; i < k; ++i)
    for (size_t j = 0; j < i; ++j) A[j][i] = A[i][j];
  return A;
}

std::vector<size_t> sweepOrder(size_t k, bool constant) {
  std::vector<size_t> o;
  if (constant) o.push_back(k - 1);
  for (size_t i = 0; i + (constant ? 1 : 0) < k; ++i) o.push_back(i);
  return o;
}

// ---- regress / pmm --------------------------------------------------------

bool fitOls(const Vec& y, const Columns& X, bool constant, const std::vector<long long>& fit, UvFit* f, int* rc,
            std::string* msg) {
  const size_t k = X.size() + (constant ? 1 : 0);
  const Mat A = crossProduct(X, constant, fit);
  f->ZtZinv = sweepInverse(A, sweepOrder(k, constant), &f->dropped);
  Vec zy(k, 0.0), z;
  for (long long r : fit) {
    zrow(X, constant, r, &z);
    for (size_t i = 0; i < k; ++i) zy[i] += z[i] * y[static_cast<size_t>(r)];
  }
  f->beta.assign(k, 0.0);
  for (size_t i = 0; i < k; ++i)
    for (size_t j = 0; j < k; ++j) f->beta[i] += f->ZtZinv[i][j] * zy[j];
  f->q = 0;
  for (char d : f->dropped) f->q += d ? 0 : 1;
  f->n0 = static_cast<long long>(fit.size());
  if (f->n0 - f->q <= 0) {
    *rc = 2001;
    *msg = "insufficient observations";
    return false;
  }
  double rss = 0;
  for (long long r : fit) {
    zrow(X, constant, r, &z);
    const double e = y[static_cast<size_t>(r)] - dot(z, f->beta);
    rss += e * e;
  }
  f->s2 = rss / static_cast<double>(f->n0 - f->q);
  return true;
}

// sigma*^2 = s^2 (n0-q)/chi2(n0-q), beta* ~ N(b, sigma*^2 (Z'Z)^-1).
bool drawOls(const UvFit& f, Draws& dr, Vec* beta, double* sigma) {
  const double df = static_cast<double>(f.n0 - f.q);
  const double c = dr.chi2(df);
  *sigma = std::sqrt(f.s2 * df / c);
  return drawNormal(f.beta, f.ZtZinv, f.dropped, *sigma, dr, beta);
}

// ---- logit ----------------------------------------------------------------

const char* kNoVary =
    "outcome does not vary; remember:\n                                  0 = negative outcome,\n"
    "        all other nonmissing values = positive outcome";

std::string g17(double v) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "%.17g", v);
  return buf;
}

// logit's perfect-prediction screen ([R] logit, Model identification), the
// rule PIET's `logit` applies (src/estimators/logit.cpp binary_perfect_screen;
// the engine TU is not linked here, it needs LAPACK). Over the rows still in,
// one candidate column at a time, compare the values x takes among failures
// [lo0, hi0] and successes [lo1, hi1] (an empty group's range is missing,
// above every number); a column constant on those rows is left to the
// collinearity step:
//   * failures at one value v that ends the successes' range: x != v predicts
//     success; successes at one value v that ends the failures' range: x != v
//     predicts failure;
//   * hi0 == lo1 (or hi1 == lo0): x > v (x < v) predicts the data except
//     x == v;
//   * hi0 < lo1 (or hi1 < lo0): complete separation, the model cannot be
//     estimated (r(2000) "outcome = x > v predicts data perfectly").
// A rule keeps only the rows with x == v, drops the column, and the scan
// starts again from the first column left.
struct PerfectRule {
  size_t col = 0;
  bool greater = true;  // for the separation message: x > v (else x < v)
  double v = 0;
};
struct PerfectScreen {
  bool separated = false;
  PerfectRule last;
  int rules = 0;
  std::vector<char> keep;
};

PerfectScreen perfectScreen(const std::vector<Vec>& cols, const Vec& y01) {
  PerfectScreen s;
  const size_t n = y01.size();
  s.keep.assign(n, 1);
  std::vector<size_t> cand(cols.size());
  std::iota(cand.begin(), cand.end(), 0);
  const double inf = std::numeric_limits<double>::infinity();
  for (bool again = true; again;) {
    again = false;
    for (size_t pos = 0; pos < cand.size() && !again; ++pos) {
      const Vec& x = cols[cand[pos]];
      double lo0 = inf, hi0 = -inf, lo1 = inf, hi1 = -inf, mn = inf, mx = -inf;
      bool has0 = false, has1 = false;
      for (size_t i = 0; i < n; ++i) {
        if (!s.keep[i]) continue;
        mn = std::min(mn, x[i]);
        mx = std::max(mx, x[i]);
        if (y01[i] != 0) {
          has1 = true;
          lo1 = std::min(lo1, x[i]);
          hi1 = std::max(hi1, x[i]);
        } else {
          has0 = true;
          lo0 = std::min(lo0, x[i]);
          hi0 = std::max(hi0, x[i]);
        }
      }
      if (!(mn < mx)) continue;
      if (!has0) lo0 = hi0 = inf;
      if (!has1) lo1 = hi1 = inf;
      double v = 0;
      if (lo0 == hi0 && (lo0 == lo1 || lo0 == hi1)) {
        v = lo0;
      } else if (lo1 == hi1 && (lo1 == lo0 || lo1 == hi0)) {
        v = lo1;
      } else if (hi0 == lo1) {
        v = hi0;
      } else if (hi1 == lo0) {
        v = hi1;
      } else if (hi0 < lo1 || hi1 < lo0) {
        s.separated = true;
        s.last = {cand[pos], hi0 < lo1, hi0 < lo1 ? hi0 : hi1};
        return s;
      } else {
        continue;
      }
      for (size_t i = 0; i < n; ++i)
        if (s.keep[i] && x[i] != v) s.keep[i] = 0;
      s.last = {cand[pos], true, v};
      ++s.rules;
      cand.erase(cand.begin() + static_cast<std::ptrdiff_t>(pos));
      again = true;
    }
  }
  return s;
}

// Logit on the observed data as PIET's `logit` runs it: the perfect-prediction
// screen over the predictors (a categorical predictor's base level tested at
// its place, the constant never a candidate), then the collinear columns
// dropped (the constant swept first), then the maximum-likelihood fit.
bool fitLogit(const Vec& y, const Columns& X, bool constant, const std::vector<long long>& fit, UvFit* f, int* rc,
              std::string* msg, const ScreenInfo* screen) {
  const size_t k = X.size() + (constant ? 1 : 0);
  f->n0 = static_cast<long long>(fit.size());
  bool any0 = false, any1 = false;
  for (long long r : fit) (y[static_cast<size_t>(r)] != 0 ? any1 : any0) = true;
  if (!any0 || !any1) {
    *rc = 2000;
    *msg = kNoVary;
    return false;
  }
  Vec y01;
  for (long long r : fit) y01.push_back(y[static_cast<size_t>(r)] != 0 ? 1.0 : 0.0);
  {
    std::vector<Vec> cand;
    std::vector<std::string> names;
    auto add = [&](const Vec& col, const std::string& name) {
      Vec v;
      for (long long r : fit) v.push_back(col[static_cast<size_t>(r)]);
      cand.push_back(std::move(v));
      names.push_back(name);
    };
    size_t b = 0;
    for (size_t c = 0; c <= X.size(); ++c) {
      while (screen != nullptr && b < screen->bases.size() && screen->bases[b].before == c) {
        add(screen->bases[b].col, screen->bases[b].name);
        ++b;
      }
      if (c < X.size())
        add(*X[c], screen != nullptr && c < screen->names.size() ? screen->names[c] : "x" + std::to_string(c + 1));
    }
    const PerfectScreen sc = perfectScreen(cand, y01);
    if (sc.separated) {
      *rc = 2000;
      *msg = "outcome = " + names[sc.last.col] + (sc.last.greater ? " > " : " < ") + g17(sc.last.v) +
             " predicts data perfectly";
      return false;
    }
    if (sc.rules > 0) {
      // a perfect predictor: once its rows are out the outcome must still
      // vary (else logit's r(2000)); otherwise it is mi impute's r(498)
      long long left = 0, ones = 0;
      for (size_t i = 0; i < y01.size(); ++i)
        if (sc.keep[i]) {
          ++left;
          ones += y01[i] != 0 ? 1 : 0;
        }
      *rc = left == 0 || ones == 0 || ones == left ? 2000 : 498;
      *msg = *rc == 2000 ? std::string(kNoVary) : std::string("perfect predictor(s) detected");
      return false;
    }
  }
  (void)sweepInverse(crossProduct(X, constant, fit), sweepOrder(k, constant), &f->dropped);
  std::vector<size_t> keep;
  for (size_t i = 0; i < k; ++i)
    if (!f->dropped[i]) keep.push_back(i);
  f->q = static_cast<int>(keep.size());
  std::vector<Vec> Z;
  Vec z;
  for (long long r : fit) {
    zrow(X, constant, r, &z);
    Vec zk;
    for (size_t i : keep) zk.push_back(z[i]);
    Z.push_back(zk);
  }
  const size_t q = keep.size();
  auto loglik = [&](const Vec& bb) {
    double ll = 0;
    for (size_t i = 0; i < Z.size(); ++i) {
      const double eta = dot(Z[i], bb);
      // y log p + (1-y) log(1-p), formed without overflow
      ll += (y01[i] != 0 ? eta : 0.0) - (eta > 0 ? eta + std::log1p(std::exp(-eta)) : std::log1p(std::exp(eta)));
    }
    return ll;
  };
  // gradient and information at bb
  auto derivs = [&](const Vec& bb, Vec* g, Mat* H) {
    g->assign(q, 0.0);
    *H = zeros(q, q);
    for (size_t i = 0; i < Z.size(); ++i) {
      const double p = invlogit(dot(Z[i], bb));
      for (size_t a = 0; a < q; ++a) {
        (*g)[a] += Z[i][a] * (y01[i] - p);
        for (size_t c = 0; c <= a; ++c) (*H)[a][c] += Z[i][a] * Z[i][c] * p * (1 - p);
      }
    }
    for (size_t a = 0; a < q; ++a)
      for (size_t c = 0; c < a; ++c) (*H)[c][a] = (*H)[a][c];
  };
  // Newton to the maximum (relative step below 1e-12). Where the maximum is
  // at infinity (a separation the one-column screen does not see), the run
  // does not settle; it is then judged by ml's default stopping rule, as
  // `logit` would have stopped: a relative step below 1e-6 or a relative
  // log-likelihood change below 1e-7, with g'H^-1 g below 1e-5.
  Vec b(q, 0.0), g;
  Mat H, Vk;
  double ll = loglik(b), dll = 0, dstep = 0;
  bool converged = false;
  for (int it = 0; it < 300; ++it) {
    derivs(b, &g, &H);
    if (!spdInverse(H, &Vk)) break;
    Vec step(q, 0.0);
    for (size_t a = 0; a < q; ++a)
      for (size_t c = 0; c < q; ++c) step[a] += Vk[a][c] * g[c];
    double t = 1.0;
    Vec nb(q);
    double nll = ll;
    for (int h = 0; h < 40; ++h) {
      for (size_t a = 0; a < q; ++a) nb[a] = b[a] + t * step[a];
      nll = loglik(nb);
      if (nll >= ll - 1e-12 * std::fabs(ll)) break;
      t *= 0.5;
    }
    dstep = 0;
    for (size_t a = 0; a < q; ++a) dstep = std::max(dstep, std::fabs(nb[a] - b[a]) / (std::fabs(b[a]) + 1));
    dll = std::fabs(nll - ll) / (std::fabs(ll) + 1);
    b = nb;
    ll = nll;
    f->iterations = it + 1;
    if (dstep < 1e-12) {
      converged = true;
      break;
    }
  }
  derivs(b, &g, &H);
  const bool invertible = spdInverse(H, &Vk);
  if (!converged && invertible) {
    double nr = 0;
    for (size_t a = 0; a < q; ++a)
      for (size_t c = 0; c < q; ++c) nr += g[a] * Vk[a][c] * g[c];
    converged = (dstep < 1e-6 || dll < 1e-7) && nr < 1e-5;
  }
  if (!converged || !invertible) {
    *rc = 430;
    *msg = "logit failed to converge on observed data";
    return false;
  }
  f->beta.assign(k, 0.0);
  f->V = zeros(k, k);
  for (size_t a = 0; a < q; ++a) {
    f->beta[keep[a]] = b[a];
    for (size_t c = 0; c < q; ++c) f->V[keep[a]][keep[c]] = Vk[a][c];
  }
  f->ll = ll;
  return true;
}

// ---- ologit ---------------------------------------------------------------

// The log likelihood, gradient and Hessian of the ordered logit at theta =
// (slopes, cutpoints); cat[i] is observation i's category 0..K-1.
double ologitEval(const std::vector<Vec>& Z, const std::vector<int>& cat, int K, const Vec& th, Vec* g, Mat* H) {
  const size_t q = Z.empty() ? 0 : Z[0].size();
  const size_t n = th.size();
  if (g != nullptr) g->assign(n, 0.0);
  if (H != nullptr) *H = zeros(n, n);
  double ll = 0;
  for (size_t i = 0; i < Z.size(); ++i) {
    double eta = 0;
    for (size_t a = 0; a < q; ++a) eta += Z[i][a] * th[a];
    const int k = cat[i];
    const bool hasUp = k < K - 1, hasLo = k > 0;
    const double Fa = hasUp ? invlogit(th[q + static_cast<size_t>(k)] - eta) : 1.0;
    const double Fb = hasLo ? invlogit(th[q + static_cast<size_t>(k) - 1] - eta) : 0.0;
    // P = Fa - Fb, formed from the smaller tail when both are near 1
    double P = Fa - Fb;
    if (hasUp && hasLo && Fb > 0.5) {
      const double Ua = invlogit(-(th[q + static_cast<size_t>(k)] - eta));
      const double Ub = invlogit(-(th[q + static_cast<size_t>(k) - 1] - eta));
      P = Ub - Ua;
    }
    if (!(P > 0)) P = 1e-300;
    ll += std::log(P);
    if (g == nullptr) continue;
    const double fa = hasUp ? Fa * (1 - Fa) : 0.0, fb = hasLo ? Fb * (1 - Fb) : 0.0;
    const double dfa = hasUp ? fa * (1 - 2 * Fa) : 0.0, dfb = hasLo ? fb * (1 - 2 * Fb) : 0.0;
    // local parameters u = (eta, kappa_k, kappa_{k-1})
    const double dP[3] = {-(fa - fb), fa, -fb};
    const double d2P[3][3] = {{dfa - dfb, -dfa, dfb}, {-dfa, dfa, 0}, {dfb, 0, -dfb}};
    double h[3][3];
    for (int a = 0; a < 3; ++a)
      for (int c = 0; c < 3; ++c) h[a][c] = d2P[a][c] / P - dP[a] * dP[c] / (P * P);
    // Jacobian rows: eta -> z, kappa_k -> unit q+k, kappa_{k-1} -> unit q+k-1
    std::vector<std::pair<int, std::vector<std::pair<size_t, double>>>> J;
    std::vector<std::pair<size_t, double>> je;
    for (size_t a = 0; a < q; ++a) je.emplace_back(a, Z[i][a]);
    J.push_back({0, je});
    if (hasUp) J.push_back({1, {{q + static_cast<size_t>(k), 1.0}}});
    if (hasLo) J.push_back({2, {{q + static_cast<size_t>(k) - 1, 1.0}}});
    for (const auto& [u, row] : J)
      for (const auto& [idx, w] : row) (*g)[idx] += w * dP[u] / P;
    for (const auto& [u, ru] : J)
      for (const auto& [v, rv] : J)
        for (const auto& [ia, wa] : ru)
          for (const auto& [ib, wb] : rv) (*H)[ia][ib] += wa * wb * h[u][v];
  }
  return ll;
}

bool fitOlogit(const Vec& y, const Columns& X, const std::vector<long long>& fit, UvFit* f, int* rc,
               std::string* msg) {
  f->n0 = static_cast<long long>(fit.size());
  std::map<double, long long> freq;
  for (long long r : fit) ++freq[y[static_cast<size_t>(r)]];
  f->levels.clear();
  for (const auto& kv : freq) f->levels.push_back(kv.first);
  const int K = static_cast<int>(f->levels.size());
  if (K < 2) {
    *rc = 2000;
    *msg = "outcome does not vary";
    return false;
  }
  // collinearity among the slopes, with the cutpoints' constant swept first
  const size_t kx = X.size();
  std::vector<char> dropC;
  (void)sweepInverse(crossProduct(X, true, fit), sweepOrder(kx + 1, true), &dropC);
  std::vector<size_t> keep;
  for (size_t i = 0; i < kx; ++i)
    if (!dropC[i]) keep.push_back(i);
  std::vector<Vec> Z;
  std::vector<int> cat;
  for (long long r : fit) {
    Vec zk;
    for (size_t i : keep) zk.push_back((*X[i])[static_cast<size_t>(r)]);
    Z.push_back(zk);
    cat.push_back(static_cast<int>(
        std::lower_bound(f->levels.begin(), f->levels.end(), y[static_cast<size_t>(r)]) - f->levels.begin()));
  }
  const size_t q = keep.size(), n = q + static_cast<size_t>(K) - 1;
  Vec th(n, 0.0);
  {
    double cum = 0;
    for (int k = 0; k + 1 < K; ++k) {
      cum += static_cast<double>(freq[f->levels[static_cast<size_t>(k)]]) / static_cast<double>(f->n0);
      th[q + static_cast<size_t>(k)] = std::log(cum / (1 - cum));
    }
  }
  Vec g;
  Mat H, Vk;
  double ll = ologitEval(Z, cat, K, th, &g, &H);
  bool converged = false;
  for (int it = 0; it < 300; ++it) {
    Mat negH = H;
    for (auto& row : negH)
      for (auto& v : row) v = -v;
    if (!spdInverse(negH, &Vk)) break;
    Vec step(n, 0.0);
    for (size_t a = 0; a < n; ++a)
      for (size_t c = 0; c < n; ++c) step[a] += Vk[a][c] * g[c];
    double t = 1.0, nll = ll;
    Vec nt(n);
    for (int h = 0; h < 40; ++h) {
      for (size_t a = 0; a < n; ++a) nt[a] = th[a] + t * step[a];
      bool ordered = true;
      for (size_t k = q + 1; k < n; ++k) ordered = ordered && nt[k] > nt[k - 1];
      nll = ordered ? ologitEval(Z, cat, K, nt, nullptr, nullptr) : -std::numeric_limits<double>::infinity();
      if (nll >= ll - 1e-12 * std::fabs(ll)) break;
      t *= 0.5;
    }
    double rel = 0;
    for (size_t a = 0; a < n; ++a) rel = std::max(rel, std::fabs(nt[a] - th[a]) / (std::fabs(th[a]) + 1));
    th = nt;
    ll = ologitEval(Z, cat, K, th, &g, &H);
    f->iterations = it + 1;
    if (rel < 1e-12) {
      converged = true;
      break;
    }
  }
  // Completely determined observations (ologit's e(N_cd)): the fitted
  // probability of the observation's own category is 1 to within 1e-6 --
  // PIET's `ologit` posts e(N_cd) 0 exactly when every one is below that.
  // A maximum at infinity (a separating predictor) shows as a Newton run that
  // does not settle, its fitted probabilities pushed to 1, so it is judged at
  // the last iterate.
  double maxOwn = 0;
  for (size_t i = 0; i < Z.size(); ++i) {
    double eta = 0;
    for (size_t a = 0; a < q; ++a) eta += Z[i][a] * th[a];
    const int c = cat[i];
    const double up = c < K - 1 ? invlogit(th[q + static_cast<size_t>(c)] - eta) : 1.0;
    const double lo = c > 0 ? invlogit(th[q + static_cast<size_t>(c) - 1] - eta) : 0.0;
    maxOwn = std::max(maxOwn, up - lo);
  }
  if (maxOwn >= 1 - 1e-6) {
    *rc = 498;
    *msg = "perfect predictor(s) detected";
    return false;
  }
  Mat negH = H;
  for (auto& row : negH)
    for (auto& v : row) v = -v;
  if (!converged || !spdInverse(negH, &Vk)) {
    *rc = 430;
    *msg = "ologit failed to converge on observed data";
    return false;
  }
  // slopes in predictor order (dropped ones 0), then the cutpoints
  const size_t nAll = kx + static_cast<size_t>(K) - 1;
  std::vector<size_t> pos;
  for (size_t i : keep) pos.push_back(i);
  for (int k = 0; k + 1 < K; ++k) pos.push_back(kx + static_cast<size_t>(k));
  f->beta.assign(nAll, 0.0);
  f->V = zeros(nAll, nAll);
  f->dropped.assign(nAll, 1);
  for (size_t a = 0; a < n; ++a) {
    f->beta[pos[a]] = th[a];
    f->dropped[pos[a]] = 0;
    for (size_t c = 0; c < n; ++c) f->V[pos[a]][pos[c]] = Vk[a][c];
  }
  f->q = static_cast<int>(n);
  f->ll = ll;
  return true;
}

}  // namespace

double Draws::normal() { return cecon::normal_icdf(g_.runiform()); }

// chi2(df) = 2 Gamma(df/2): Marsaglia and Tsang's (2000) squeeze for shape
// a >= 1, and Gamma(a+1) U^(1/a) below it.
double Draws::chi2(double df) {
  double a = 0.5 * df, boost = 1.0;
  if (a < 1) {
    boost = std::pow(uniform(), 1.0 / a);
    a += 1;
  }
  const double d = a - 1.0 / 3.0, c = 1.0 / std::sqrt(9.0 * d);
  for (;;) {
    const double x = normal();
    const double v0 = 1 + c * x;
    if (v0 <= 0) continue;
    const double v = v0 * v0 * v0, u = uniform();
    if (u < 1 - 0.0331 * x * x * x * x || std::log(u) < 0.5 * x * x + d * (1 - v + std::log(v)))
      return 2.0 * d * v * boost;
  }
}

bool fitModel(const UvModel& m, const Vec& y, const Columns& X, const std::vector<long long>& fit, UvFit* out,
              int* rc, std::string* msg, const ScreenInfo* screen) {
  *out = UvFit{};
  if (fit.empty()) {
    *rc = 2000;
    *msg = "no observations";
    return false;
  }
  if (m.method == "regress" || m.method == "pmm") return fitOls(y, X, !m.noconstant, fit, out, rc, msg);
  if (m.method == "logit") return fitLogit(y, X, !m.noconstant, fit, out, rc, msg, screen);
  if (m.method == "ologit") return fitOlogit(y, X, fit, out, rc, msg);
  *rc = 198;
  *msg = "method " + m.method + " unknown";
  return false;
}

bool imputeRows(const UvModel& m, const UvFit& f, const Vec& y, const Columns& X,
                const std::vector<long long>& fit, const std::vector<long long>& miss, Draws& dr, Vec* out,
                std::string* msg) {
  out->assign(miss.size(), kNaN);
  const bool constant = !m.noconstant;
  Vec z;
  if (m.method == "regress" || m.method == "pmm") {
    Vec b;
    double sigma = 0;
    if (!drawOls(f, dr, &b, &sigma)) {
      *msg = "the variance of the coefficients is not positive definite";
      return false;
    }
    if (m.method == "regress") {
      for (size_t j = 0; j < miss.size(); ++j) {
        zrow(X, constant, miss[j], &z);
        (*out)[j] = dot(z, b) + sigma * dr.normal();
      }
      return true;
    }
    // pmm: the knn complete observations whose z'beta* is closest
    Vec pf(fit.size());
    for (size_t i = 0; i < fit.size(); ++i) {
      zrow(X, constant, fit[i], &z);
      pf[i] = dot(z, b);
    }
    const size_t k = static_cast<size_t>(m.knn);
    if (k > fit.size()) {
      *msg = "knn() exceeds the number of complete observations";
      return false;
    }
    std::vector<size_t> idx(fit.size());
    for (size_t j = 0; j < miss.size(); ++j) {
      zrow(X, constant, miss[j], &z);
      const double pm = dot(z, b);
      std::iota(idx.begin(), idx.end(), 0);
      std::partial_sort(idx.begin(), idx.begin() + static_cast<long>(k), idx.end(), [&](size_t a, size_t c) {
        const double da = std::fabs(pm - pf[a]), dc = std::fabs(pm - pf[c]);
        return da < dc || (da == dc && a < c);
      });
      size_t pick = static_cast<size_t>(std::floor(dr.uniform() * static_cast<double>(k)));
      if (pick >= k) pick = k - 1;
      (*out)[j] = y[static_cast<size_t>(fit[idx[pick]])];
    }
    return true;
  }
  Vec th;
  if (!drawNormal(f.beta, f.V, f.dropped, 1.0, dr, &th)) {
    *msg = "the variance of the coefficients is not positive definite";
    return false;
  }
  if (m.method == "logit") {
    for (size_t j = 0; j < miss.size(); ++j) {
      zrow(X, constant, miss[j], &z);
      (*out)[j] = dr.uniform() < invlogit(dot(z, th)) ? 1.0 : 0.0;
    }
    return true;
  }
  // ologit: the first category whose cumulative probability reaches u
  const size_t kx = X.size(), K = f.levels.size();
  for (size_t j = 0; j < miss.size(); ++j) {
    double eta = 0;
    for (size_t c = 0; c < kx; ++c) eta += (*X[c])[static_cast<size_t>(miss[j])] * th[c];
    const double u = dr.uniform();
    size_t k = K - 1;
    for (size_t c = 0; c + 1 < K; ++c)
      if (u <= invlogit(th[kx + c] - eta)) {
        k = c;
        break;
      }
    (*out)[j] = f.levels[k];
  }
  return true;
}

// ---- mvn ------------------------------------------------------------------

namespace {

double mreldif(const Mat& a, const Mat& b) {
  double d = 0;
  for (size_t i = 0; i < a.size(); ++i)
    for (size_t j = 0; j < a[i].size(); ++j) d = std::max(d, std::fabs(a[i][j] - b[i][j]) / (std::fabs(b[i][j]) + 1));
  return d;
}

struct MvnData {
  size_t p = 0, q = 0;
  std::vector<Vec> x;  // per sample row, in computation order (NaN missing)
  std::vector<Vec> z;  // per sample row, predictors then constant
};

// Conditional mean and covariance of the missing part of row x given its
// observed part at (Theta, Sigma); false when Sigma_oo is singular.
bool conditional(const Vec& x, const Vec& z, const Mat& Th, const Mat& Sg, std::vector<size_t>* mis, Vec* mu,
                 Mat* C, double* llRow) {
  const size_t p = x.size();
  Vec mean(p, 0.0);
  for (size_t j = 0; j < p; ++j)
    for (size_t a = 0; a < z.size(); ++a) mean[j] += Th[a][j] * z[a];
  std::vector<size_t> obs;
  mis->clear();
  for (size_t j = 0; j < p; ++j) (std::isnan(x[j]) ? mis : &obs)->push_back(j);
  mu->clear();
  *C = Mat();
  if (llRow != nullptr) *llRow = 0;
  if (obs.empty()) {
    for (size_t j : *mis) mu->push_back(mean[j]);
    *C = sub(Sg, *mis);
    return true;
  }
  Mat Soo = sub(Sg, obs), Sinv;
  double ld = 0;
  if (!spdInverse(Soo, &Sinv, &ld)) return false;
  Vec d(obs.size());
  for (size_t a = 0; a < obs.size(); ++a) d[a] = x[obs[a]] - mean[obs[a]];
  Vec w(obs.size(), 0.0);  // Sigma_oo^-1 d
  for (size_t a = 0; a < obs.size(); ++a)
    for (size_t c = 0; c < obs.size(); ++c) w[a] += Sinv[a][c] * d[c];
  if (llRow != nullptr) *llRow = -0.5 * ld - 0.5 * dot(d, w);
  for (size_t m : *mis) {
    double v = mean[m];
    for (size_t a = 0; a < obs.size(); ++a) v += Sg[m][obs[a]] * w[a];
    mu->push_back(v);
  }
  *C = zeros(mis->size(), mis->size());
  for (size_t i = 0; i < mis->size(); ++i)
    for (size_t j = 0; j < mis->size(); ++j) {
      double s = Sg[(*mis)[i]][(*mis)[j]];
      for (size_t a = 0; a < obs.size(); ++a)
        for (size_t c = 0; c < obs.size(); ++c) s -= Sg[(*mis)[i]][obs[a]] * Sinv[a][c] * Sg[obs[c]][(*mis)[j]];
      (*C)[i][j] = s;
    }
  return true;
}

}  // namespace

bool runMvn(const MvnSpec& spec, const std::vector<Vec>& X, const std::vector<Vec>& Zc,
            const std::vector<long long>& sample, Draws& dr, MvnResult* out, int* rc, std::string* msg) {
  const size_t p = X.size();
  const size_t q = Zc.size() + (spec.noconstant ? 0 : 1);
  // computation order: from the most observed to the least observed
  std::vector<long long> nmiss(p, 0);
  for (size_t j = 0; j < p; ++j)
    for (long long r : sample) nmiss[j] += std::isnan(X[j][static_cast<size_t>(r)]) ? 1 : 0;
  out->order.resize(p);
  std::iota(out->order.begin(), out->order.end(), 0);
  std::stable_sort(out->order.begin(), out->order.end(), [&](int a, int b) { return nmiss[a] < nmiss[b]; });
  const auto& ord = out->order;

  MvnData all;
  all.p = p;
  all.q = q;
  for (long long r : sample) {
    Vec x(p), z;
    for (size_t j = 0; j < p; ++j) x[j] = X[static_cast<size_t>(ord[j])][static_cast<size_t>(r)];
    for (const auto& c : Zc) z.push_back(c[static_cast<size_t>(r)]);
    if (!spec.noconstant) z.push_back(1.0);
    all.x.push_back(x);
    all.z.push_back(z);
  }
  const size_t N = sample.size();
  out->nEm = static_cast<long long>(N);
  // missing-value patterns (1 = missing) in computation order
  std::map<std::vector<char>, long long> patterns;
  std::vector<size_t> em;  // rows with an observed imputation variable
  for (size_t i = 0; i < N; ++i) {
    std::vector<char> pat(p);
    bool anyObs = false, anyMis = false;
    for (size_t j = 0; j < p; ++j) {
      pat[j] = std::isnan(all.x[i][j]) ? 1 : 0;
      (pat[j] ? anyMis : anyObs) = true;
    }
    ++patterns[pat];
    if (anyObs) {
      em.push_back(i);
      if (anyMis) ++out->nMisEm;
    } else {
      ++out->omitted;
    }
    if (anyMis) out->rows.push_back(sample[i]);
  }
  out->nEEm = static_cast<long long>(em.size());
  out->nE.clear();
  double pmin = std::numeric_limits<double>::infinity(), pmax = 0, psum = 0;
  long long ns = 0;
  for (const auto& kv : patterns) {
    out->nE.push_back(static_cast<double>(kv.second));
    if (std::all_of(kv.first.begin(), kv.first.end(), [](char c) { return c == 1; })) continue;
    ++ns;
    pmin = std::min(pmin, static_cast<double>(kv.second));
    pmax = std::max(pmax, static_cast<double>(kv.second));
    psum += static_cast<double>(kv.second);
  }
  out->nSEm = ns;
  out->nPat = {ns ? pmin : kNaN, ns ? psum / static_cast<double>(ns) : kNaN, ns ? pmax : kNaN};
  if (em.size() <= q) {
    *rc = 2001;
    *msg = "insufficient observations";
    return false;
  }

  // Z'Z over the EM sample, its inverse
  auto crossZ = [&](const std::vector<size_t>& rows) {
    Mat A = zeros(q, q);
    for (size_t i : rows)
      for (size_t a = 0; a < q; ++a)
        for (size_t c = 0; c < q; ++c) A[a][c] += all.z[i][a] * all.z[i][c];
    return A;
  };
  Mat ZZi;
  if (!spdInverse(crossZ(em), &ZZi)) {
    *rc = 498;
    *msg = "the independent variables are collinear";
    return false;
  }

  // Initial values from all available cases: each variable's own OLS on the
  // rows where it is observed; Sigma diagonal = the residual mean squares.
  Mat Th = zeros(q, p), Sg = zeros(p, p);
  for (size_t j = 0; j < p; ++j) {
    std::vector<size_t> rows;
    for (size_t i : em)
      if (!std::isnan(all.x[i][j])) rows.push_back(i);
    Mat Ai;
    if (rows.size() <= q || !spdInverse(crossZ(rows), &Ai)) {
      *rc = 2001;
      *msg = "insufficient observations";
      return false;
    }
    Vec zy(q, 0.0);
    for (size_t i : rows)
      for (size_t a = 0; a < q; ++a) zy[a] += all.z[i][a] * all.x[i][j];
    for (size_t a = 0; a < q; ++a)
      for (size_t c = 0; c < q; ++c) Th[a][j] += Ai[a][c] * zy[c];
    double rss = 0;
    for (size_t i : rows) {
      double e = all.x[i][j];
      for (size_t a = 0; a < q; ++a) e -= all.z[i][a] * Th[a][j];
      rss += e * e;
    }
    Sg[j][j] = rss / static_cast<double>(rows.size() - q);
  }
  // prior: lambda and Lambda^-1
  double lambda = -(static_cast<double>(p) + 1);
  Mat Linv = zeros(p, p);
  if (spec.prior == "jeffreys") lambda = 0;
  if (spec.prior == "ridge") {
    lambda = spec.priorDf;
    for (size_t j = 0; j < p; ++j) Linv[j][j] = lambda * Sg[j][j];
  }
  auto toGiven = [&](const Mat& M, bool rowsToo) {
    // computation order -> the order of the variables as given
    Mat R = rowsToo ? zeros(p, p) : zeros(M.size(), p);
    for (size_t i = 0; i < R.size(); ++i)
      for (size_t j = 0; j < p; ++j)
        R[rowsToo ? static_cast<size_t>(ord[i]) : i][static_cast<size_t>(ord[j])] = M[i][j];
    return R;
  };
  out->beta0Em = toGiven(Th, false);
  out->sigma0Em = toGiven(Sg, true);

  // EM. Each step: the E step's expected sufficient statistics at the current
  // parameters, the M step's update; it stops when the largest relative
  // difference |new - old| / (|old| + 1) over Theta and Sigma is below the
  // tolerance. Iterations are counted from 0.
  auto logPost = [&](const Mat& T, const Mat& S, double* ll, double* lp) -> bool {
    double s = 0;
    std::vector<size_t> mis;
    Vec mu;
    Mat C;
    for (size_t i : em) {
      double l = 0;
      if (!conditional(all.x[i], all.z[i], T, S, &mis, &mu, &C, &l)) return false;
      s += l;
    }
    *ll = s;
    Mat Si;
    double ld = 0;
    if (!spdInverse(S, &Si, &ld)) return false;
    double tr = 0;
    for (size_t a = 0; a < p; ++a)
      for (size_t c = 0; c < p; ++c) tr += Linv[a][c] * Si[c][a];
    *lp = s - 0.5 * (lambda + static_cast<double>(p) + 1) * ld - 0.5 * tr;
    return true;
  };
  Mat ThPrev = Th, SgPrev = Sg;
  out->converged = false;
  const double denom = static_cast<double>(em.size()) + lambda + static_cast<double>(p) + 1;
  int it = 0;
  for (it = 0;; ++it) {
    Mat T1 = zeros(q, p), T2 = zeros(p, p);
    std::vector<size_t> mis;
    Vec mu;
    Mat C;
    for (size_t i : em) {
      Vec x = all.x[i];
      if (!conditional(x, all.z[i], Th, Sg, &mis, &mu, &C, nullptr)) {
        *rc = 498;
        *msg = "EM: the variance-covariance matrix became not positive definite";
        return false;
      }
      for (size_t a = 0; a < mis.size(); ++a) x[mis[a]] = mu[a];
      for (size_t a = 0; a < q; ++a)
        for (size_t j = 0; j < p; ++j) T1[a][j] += all.z[i][a] * x[j];
      for (size_t j = 0; j < p; ++j)
        for (size_t l = 0; l < p; ++l) T2[j][l] += x[j] * x[l];
      for (size_t a = 0; a < mis.size(); ++a)
        for (size_t c = 0; c < mis.size(); ++c) T2[mis[a]][mis[c]] += C[a][c];
    }
    Mat Tn = zeros(q, p), Sn = zeros(p, p);
    for (size_t a = 0; a < q; ++a)
      for (size_t j = 0; j < p; ++j)
        for (size_t c = 0; c < q; ++c) Tn[a][j] += ZZi[a][c] * T1[c][j];
    for (size_t j = 0; j < p; ++j)
      for (size_t l = 0; l < p; ++l) {
        double s = T2[j][l] + Linv[j][l];
        for (size_t a = 0; a < q; ++a) s -= T1[a][j] * Tn[a][l];
        Sn[j][l] = s / denom;
      }
    for (size_t j = 0; j < p; ++j)
      for (size_t l = 0; l < j; ++l) Sn[j][l] = Sn[l][j] = 0.5 * (Sn[j][l] + Sn[l][j]);
    const double d = std::max(mreldif(Tn, Th), mreldif(Sn, Sg));
    ThPrev = Th;
    SgPrev = Sg;
    Th = Tn;
    Sg = Sn;
    if (d < spec.emTol) {
      out->converged = true;
      break;
    }
    if (it >= spec.emIterate) break;
  }
  out->niter = it;
  if (!logPost(Th, Sg, &out->llobs, &out->lpobs)) {
    *rc = 498;
    *msg = "EM: the variance-covariance matrix is not positive definite";
    return false;
  }
  out->betaEm = toGiven(Th, false);
  out->sigmaEm = toGiven(Sg, true);
  {
    const Mat dT = toGiven(Th, false), pT = toGiven(ThPrev, false);
    const Mat dS = toGiven(Sg, true), pS = toGiven(SgPrev, true);
    out->wlf.clear();
    for (size_t j = 0; j < p; ++j)
      for (size_t a = 0; a < q; ++a) out->wlf.push_back(dT[a][j] - pT[a][j]);
    for (size_t j = 0; j < p; ++j)
      for (size_t l = 0; l <= j; ++l) out->wlf.push_back(dS[j][l] - pS[j][l]);
  }
  if (spec.nImpute <= 0) return true;

  // Data augmentation from the EM estimates.
  std::vector<size_t> allRows(N);
  std::iota(allRows.begin(), allRows.end(), 0);
  Mat ZZiAll, LZ;
  if (!spdInverse(crossZ(allRows), &ZZiAll) || !cholesky(ZZiAll, &LZ)) {
    *rc = 498;
    *msg = "the independent variables are collinear";
    return false;
  }
  const double lamStar = lambda + static_cast<double>(N) - static_cast<double>(q);
  const long long T = spec.burnin + static_cast<long long>(spec.nImpute - 1) * spec.burnbetween;
  std::vector<Vec> xs = all.x;  // current completed data
  out->values.clear();
  // Iteration t: the I step at the current parameters, then the P step. The
  // i-th imputation is the I step of iteration burnin + (i-1)*burnbetween
  // (iterations are counted from 1, from 0 when there is no burn-in).
  for (long long t = spec.burnin == 0 ? 0 : 1; t <= T; ++t) {
    // I step
    std::vector<size_t> mis;
    Vec mu;
    Mat C, L;
    for (size_t i = 0; i < N; ++i) {
      bool any = false;
      for (double v : all.x[i]) any = any || std::isnan(v);
      if (!any) continue;
      if (!conditional(all.x[i], all.z[i], Th, Sg, &mis, &mu, &C, nullptr) || !cholesky(C, &L)) {
        *rc = 498;
        *msg = "Iteration " + std::to_string(t) +
               ": variance-covariance matrix (Sigma) became not positive definite\nposterior distribution is not "
               "proper";
        return false;
      }
      Vec e(mis.size());
      for (auto& v : e) v = dr.normal();
      for (size_t a = 0; a < mis.size(); ++a) {
        double v = mu[a];
        for (size_t c = 0; c <= a; ++c) v += L[a][c] * e[c];
        xs[i][mis[a]] = v;
      }
    }
    if (t >= spec.burnin && (t - spec.burnin) % std::max(1, spec.burnbetween) == 0 &&
        static_cast<int>(out->values.size()) < spec.nImpute) {
      std::vector<Vec> imp(p);
      for (size_t i = 0; i < N; ++i) {
        bool any = false;
        for (double v : all.x[i]) any = any || std::isnan(v);
        if (!any) continue;
        for (size_t j = 0; j < p; ++j)
          imp[static_cast<size_t>(ord[j])].push_back(std::isnan(all.x[i][j]) ? xs[i][j] : kNaN);
      }
      out->values.push_back(std::move(imp));
    }
    // P step
    Mat ZX = zeros(q, p), Thh = zeros(q, p);
    for (size_t i = 0; i < N; ++i)
      for (size_t a = 0; a < q; ++a)
        for (size_t j = 0; j < p; ++j) ZX[a][j] += all.z[i][a] * xs[i][j];
    for (size_t a = 0; a < q; ++a)
      for (size_t j = 0; j < p; ++j)
        for (size_t c = 0; c < q; ++c) Thh[a][j] += ZZiAll[a][c] * ZX[c][j];
    Mat S = Linv;
    for (size_t i = 0; i < N; ++i) {
      Vec e(p);
      for (size_t j = 0; j < p; ++j) {
        e[j] = xs[i][j];
        for (size_t a = 0; a < q; ++a) e[j] -= all.z[i][a] * Thh[a][j];
      }
      for (size_t j = 0; j < p; ++j)
        for (size_t l = 0; l < p; ++l) S[j][l] += e[j] * e[l];
    }
    Mat Lam, LL;
    if (!(lamStar > static_cast<double>(p) - 1) || !spdInverse(S, &Lam) || !cholesky(Lam, &LL)) {
      *rc = 498;
      *msg = "Iteration " + std::to_string(t) +
             ": variance-covariance matrix (Sigma) became not positive definite\nposterior distribution is not "
             "proper";
      return false;
    }
    // Sigma^-1 ~ Wishart(Lambda*, lambda*): LL A A' LL' (Bartlett)
    Mat A = zeros(p, p);
    for (size_t j = 0; j < p; ++j) {
      A[j][j] = std::sqrt(dr.chi2(lamStar - static_cast<double>(j)));
      for (size_t l = 0; l < j; ++l) A[j][l] = dr.normal();
    }
    Mat B = zeros(p, p);  // LL A
    for (size_t j = 0; j < p; ++j)
      for (size_t l = 0; l < p; ++l)
        for (size_t c = 0; c < p; ++c) B[j][l] += LL[j][c] * A[c][l];
    Mat W = zeros(p, p);
    for (size_t j = 0; j < p; ++j)
      for (size_t l = 0; l < p; ++l)
        for (size_t c = 0; c < p; ++c) W[j][l] += B[j][c] * B[l][c];
    Mat Sn, LS;
    if (!spdInverse(W, &Sn) || !cholesky(Sn, &LS)) {
      *rc = 498;
      *msg = "Iteration " + std::to_string(t) +
             ": variance-covariance matrix (Sigma) became not positive definite\nposterior distribution is not "
             "proper";
      return false;
    }
    // vec(Theta) ~ N(vec(Theta_ols), Sigma (x) (Z'Z)^-1): Theta_ols + LZ G LS'
    Mat G = zeros(q, p);
    for (size_t a = 0; a < q; ++a)
      for (size_t j = 0; j < p; ++j) G[a][j] = dr.normal();
    Mat LG = zeros(q, p);
    for (size_t a = 0; a < q; ++a)
      for (size_t j = 0; j < p; ++j)
        for (size_t c = 0; c <= a; ++c) LG[a][j] += LZ[a][c] * G[c][j];
    Th = Thh;
    for (size_t a = 0; a < q; ++a)
      for (size_t j = 0; j < p; ++j)
        for (size_t l = 0; l <= j; ++l) Th[a][j] += LG[a][l] * LS[j][l];
    Sg = Sn;
  }
  out->betaL = toGiven(Th, false);
  out->sigmaL = toGiven(Sg, true);
  return true;
}

}  // namespace piet::handlers::mi::impute
