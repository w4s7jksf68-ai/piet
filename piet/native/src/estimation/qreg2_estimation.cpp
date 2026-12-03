// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 M.K. Kim
// Portions derived from qreg2 4.00 (GPL-3.0).
// See THIRD_PARTY_NOTICES.
//
// qreg2_estimation.cpp -- `qreg2` (Machado, Parente & Santos Silva, SSC; qreg2.ado
// "Version 4.00 - 31 Aug 2020", as identified below), fitted natively and derived from
// the ado. Oracle:
// tests/eval/golden/aer_w2/w2j_e3_qreg2.{do,log}; method notes in
// internal note qreg2/IDENTITY.md.
//
// The ado, in order:
//   * ado `syntax [varlist(fv numeric)] [if] [in] [fweight] [, Quantile(real .5)
//     NOTest mss(string) WLSiter(integer 1) Cluster(string) Epsilon(real 1e-7)
//     Silverman]`: aw/pw/iw are r(101) (the registry's kStataQualifiers row,
//     R01-R03); any other option is r(198) (R04 vce(robust), R05, R07 robust).
//   * ado marksample + `markout touse cluster, s`: an unknown cluster
//     variable is r(111) (R06); a missing (or empty-string) cluster drops the row.
//   * ado: weights together with cluster() print "Options cluster and
//     weights are not compatible" and exit WITHOUT an rc; e() is untouched (R08).
//   * ado `_rmcoll rhs if touse, expand` then `qreg y rhss if touse
//     [fweight=_fw], quantile() wls()` under version 11: b is the LP vertex
//     (on a non-unique optimum PIET's own optimal vertex, with a note; Stata's
//     `_qreg` may pick another), e() is qreg's version<=12 set (qregOldVce below), including
//     _qreg's undocumented r(f_r) (qreg2Fr below; measured on StataBE 19.5).
//   * ado: residuals, zero rule, Hall-Sheather bandwidth x MAD (or the
//     Silverman scale), uniform-kernel density weights, the score stored as float,
//     and V = invsym(D) A invsym(D) with A summed over clusters (myopaccum).
//   * ado: a bandwidth outside (0,1) prints "Cannot compute bandwidth; too
//     few observations?" and exits rc 0 with qreg's e() live (R09, R11).
//   * ado: R-squared, objective function, the MSS (no cluster) and PSS
//     (cluster) tests, and the e() qreg2 adds.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "core/distributions.h"
#include "estimator_command_support.h"
#include "piet/cclass.h"  // kSetMarkerPrefix: `set iterlog`
#include "piet/datastore.h"
#include "piet/eval/errors.h"
#include "piet/handlers/estimation.h"
#include "piet/handlers/observations.h"  // runSort / runDrop (the sort the ado leaves)
#include "piet/handlers/postestimation.h"
#include "piet/inrange_filter.h"
#include "piet/session_state.h"
#include "piet/strmutate.h"
#include "piet/strutil.h"

namespace piet {
namespace handlers {

using e3::ojson;
using e3::rcError;

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
const char* const kOrder = "__qreg2_order";

std::string lowerQ(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::vector<std::string> splitWsQ(const std::string& s) {
  std::istringstream is(s);
  std::vector<std::string> out;
  for (std::string t; is >> t;) out.push_back(t);
  return out;
}

std::string levelText(double v) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.0f", v);
  return buf;
}

double normalden(double x) { return std::exp(-0.5 * x * x) / std::sqrt(2.0 * M_PI); }

// Upper tail of chi2(df) (regularized upper incomplete gamma Q(df/2, x/2)).
double chi2tailQ(double df, double x) {
  if (!(x > 0)) return 1.0;
  const double a = df / 2.0, z = x / 2.0;
  const double gln = std::lgamma(a);
  if (z < a + 1.0) {
    double ap = a, sum = 1.0 / a, del = sum;
    for (int n = 0; n < 1000; ++n) {
      ap += 1.0;
      del *= z / ap;
      sum += del;
      if (std::fabs(del) < std::fabs(sum) * 1e-16) break;
    }
    return 1.0 - sum * std::exp(-z + a * std::log(z) - gln);
  }
  double b = z + 1.0 - a, c = 1.0 / 1e-300, d = 1.0 / b, h = d;
  for (int i = 1; i < 1000; ++i) {
    const double an = -i * (i - a);
    b += 2.0;
    d = an * d + b;
    if (std::fabs(d) < 1e-300) d = 1e-300;
    c = b + an / c;
    if (std::fabs(c) < 1e-300) c = 1e-300;
    d = 1.0 / d;
    const double del = d * c;
    h *= del;
    if (std::fabs(del - 1.0) < 1e-16) break;
  }
  return std::exp(-z + a * std::log(z) - gln) * h;
}

// ---------------------------------------------------------------------------
// The design: Stata's `fvexpand` / `_rmcoll ..., expand` column list.

struct FvAtom {
  std::string var;
  bool factor = false;
  bool hasBase = true;  // i. / ib#.: a base level exists (ibn. has none)
  double base = kNaN;   // ib#.: the requested base level; NaN = the smallest
};
struct FvTerm {
  std::vector<FvAtom> atoms;  // one = a main effect, more = an interaction
};
struct DesignCol {
  std::string name;
  size_t term = 0;
  std::vector<double> lev;  // per atom: the factor level (NaN for a continuous atom)
  int kind = 0;             // 0 estimable, 1 base, 2 omitted (collinear or empty cell)
};

std::string termKey(const std::vector<FvAtom>& atoms) {
  std::vector<std::string> k;
  for (const auto& a : atoms) k.push_back((a.factor ? "i." : "c.") + a.var);
  std::sort(k.begin(), k.end());
  std::string s;
  for (const auto& x : k) s += x + "#";
  return s;
}

bool resolveVarQ(Datastore& ds, const std::string& raw, std::string& out, ojson& err) {
  if (ds.has(raw) && !isHiddenColumn(raw)) {
    out = raw;
    return true;
  }
  std::string hit;
  int hits = 0;
  for (const auto& n : ds.names()) {
    if (isHiddenColumn(n)) continue;
    if (n.size() > raw.size() && n.compare(0, raw.size(), raw) == 0) {
      hit = n;
      ++hits;
    }
  }
  if (hits == 1) {
    out = hit;
    return true;
  }
  err = rcError(hits > 1 ? raw + " ambiguous abbreviation" : "variable " + raw + " not found", 111);
  return false;
}

// One `op.var` atom: i. ib#. ibn. c. or a bare name (`bareFactor` inside `#`).
bool parseAtom(Datastore& ds, const std::string& raw, bool bareFactor, FvAtom& a, ojson& err) {
  const size_t dot = raw.find('.');
  std::string name = raw;
  a.factor = bareFactor;
  a.hasBase = true;
  if (dot != std::string::npos) {
    const std::string op = lowerQ(raw.substr(0, dot));
    name = raw.substr(dot + 1);
    if (op == "c") {
      a.factor = false;
    } else if (op == "i") {
      a.factor = true;
    } else if (op == "ibn") {
      a.factor = true;
      a.hasBase = false;
    } else if (op.size() > 2 && op.compare(0, 2, "ib") == 0 &&
               op.find_first_not_of("0123456789", 2) == std::string::npos) {
      a.factor = true;
      a.base = std::strtod(op.c_str() + 2, nullptr);
    } else {
      err = rcError("qreg2: the factor-variable operator `" + op +
                        ".` is not implemented in this version of PIET; nothing was estimated",
                    198, "unsupported_option");
      return false;
    }
  }
  if (name.empty() || name.find_first_of("()*?~-.#") != std::string::npos) {
    err = rcError("qreg2: the varlist term `" + raw +
                      "` is not implemented in this version of PIET; nothing was estimated",
                  198, "unsupported_option");
    return false;
  }
  if (!resolveVarQ(ds, name, a.var, err)) return false;
  if (ds.dtype(a.var) != "f64") {
    err = rcError("string variables not allowed in varlist", 109);
    return false;
  }
  return true;
}

// A varlist token -> terms (in Stata's fvexpand order).
bool parseTermToken(Datastore& ds, SessionState& session, const std::string& tok,
                    std::vector<FvTerm>& out, ojson& err) {
  if (tok.find('#') != std::string::npos) {
    const bool full = tok.find("##") != std::string::npos;
    std::vector<std::string> parts;
    size_t p = 0;
    while (true) {
      const size_t q = tok.find('#', p);
      parts.push_back(tok.substr(p, q == std::string::npos ? std::string::npos : q - p));
      if (q == std::string::npos) break;
      p = q + 1;
      if (full) {
        if (p >= tok.size() || tok[p] != '#') {
          err = rcError("qreg2: a mixed `#`/`##` interaction is not implemented in this version "
                        "of PIET; nothing was estimated",
                        198, "unsupported_option");
          return false;
        }
        ++p;
      }
    }
    std::vector<FvAtom> atoms;
    for (const auto& part : parts) {
      FvAtom a;
      if (part.empty()) {
        err = rcError("invalid syntax", 198);
        return false;
      }
      if (!parseAtom(ds, part, true, a, err)) return false;
      atoms.push_back(a);
    }
    std::vector<std::vector<FvAtom>> terms;
    if (!full) {
      terms.push_back(atoms);
    } else {
      for (const auto& a : atoms) {
        const size_t n0 = terms.size();
        terms.push_back({a});
        for (size_t i = 0; i < n0; ++i) {
          std::vector<FvAtom> c = terms[i];
          c.push_back(a);
          terms.push_back(std::move(c));
        }
      }
    }
    for (auto& t : terms) out.push_back(FvTerm{t});
    return true;
  }
  if (tok.find('.') != std::string::npos) {
    FvAtom a;
    if (!parseAtom(ds, tok, false, a, err)) return false;
    out.push_back(FvTerm{{a}});
    return true;
  }
  // A plain name, wildcard or range: `syntax varlist`'s own expansion.
  std::vector<std::string> names;
  if (!e3::expandVars(tok, session, &names, &err)) return false;
  for (const auto& nm : names) {
    if (ds.dtype(nm) != "f64") {
      err = rcError("string variables not allowed in varlist", 109);
      return false;
    }
    FvAtom a;
    a.var = nm;
    a.factor = false;
    out.push_back(FvTerm{{a}});
  }
  return true;
}

// The value of one design column in row r: a factor atom is 1 at its level and 0
// elsewhere, a continuous atom its value, the term their product. Each atom's data
// is looked up by name once, not per row.
struct ColReader {
  const DesignCol* c = nullptr;
  const FvTerm* t = nullptr;
  std::vector<const std::vector<double>*> src;
  ColReader(const DesignCol& col, const std::vector<FvTerm>& terms,
            const std::map<std::string, std::vector<double>>& data)
      : c(&col), t(&terms[col.term]) {
    for (const auto& a : t->atoms) src.push_back(&data.at(a.var));
  }
  double operator()(size_t r) const {
    double v = 1.0;
    for (size_t a = 0; a < src.size(); ++a) {
      const double x = (*src[a])[r];
      if (t->atoms[a].factor) {
        if (x != c->lev[a]) return 0.0;
      } else {
        v *= x;
      }
    }
    return v;
  }
};

// ---------------------------------------------------------------------------
// Small dense linear algebra (row-major).

// Gauss-Jordan inverse with partial pivoting; false when singular.
bool invertGJ(std::vector<double> A, size_t p, std::vector<double>& inv) {
  inv.assign(p * p, 0.0);
  for (size_t i = 0; i < p; ++i) inv[i * p + i] = 1.0;
  for (size_t c = 0; c < p; ++c) {
    size_t piv = c;
    double best = std::fabs(A[c * p + c]);
    for (size_t r = c + 1; r < p; ++r)
      if (std::fabs(A[r * p + c]) > best) {
        best = std::fabs(A[r * p + c]);
        piv = r;
      }
    if (!(best > 0)) return false;
    if (piv != c) {
      for (size_t j = 0; j < p; ++j) {
        std::swap(A[c * p + j], A[piv * p + j]);
        std::swap(inv[c * p + j], inv[piv * p + j]);
      }
    }
    const double d = A[c * p + c];
    for (size_t j = 0; j < p; ++j) {
      A[c * p + j] /= d;
      inv[c * p + j] /= d;
    }
    for (size_t r = 0; r < p; ++r) {
      if (r == c) continue;
      const double f = A[r * p + c];
      if (f == 0.0) continue;
      for (size_t j = 0; j < p; ++j) {
        A[r * p + j] -= f * A[c * p + j];
        inv[r * p + j] -= f * inv[c * p + j];
      }
    }
  }
  return true;
}

// Solve A x = b by LU with partial pivoting and one refinement step.
bool solveLU(const std::vector<double>& A0, size_t p, const std::vector<double>& b0,
             std::vector<double>& x) {
  std::vector<double> A = A0;
  std::vector<size_t> perm(p);
  std::iota(perm.begin(), perm.end(), 0);
  for (size_t c = 0; c < p; ++c) {
    size_t piv = c;
    double best = std::fabs(A[c * p + c]);
    for (size_t r = c + 1; r < p; ++r)
      if (std::fabs(A[r * p + c]) > best) {
        best = std::fabs(A[r * p + c]);
        piv = r;
      }
    if (!(best > 0)) return false;
    if (piv != c) {
      for (size_t j = 0; j < p; ++j) std::swap(A[c * p + j], A[piv * p + j]);
      std::swap(perm[c], perm[piv]);
    }
    for (size_t r = c + 1; r < p; ++r) {
      const double f = A[r * p + c] / A[c * p + c];
      A[r * p + c] = f;
      if (f == 0.0) continue;
      for (size_t j = c + 1; j < p; ++j) A[r * p + j] -= f * A[c * p + j];
    }
  }
  auto luSolve = [&](const std::vector<double>& rhs, std::vector<double>& out) {
    std::vector<double> z(p);
    for (size_t i = 0; i < p; ++i) {
      double s = rhs[perm[i]];
      for (size_t j = 0; j < i; ++j) s -= A[i * p + j] * z[j];
      z[i] = s;
    }
    out.assign(p, 0.0);
    for (size_t ii = p; ii-- > 0;) {
      double s = z[ii];
      for (size_t j = ii + 1; j < p; ++j) s -= A[ii * p + j] * out[j];
      out[ii] = s / A[ii * p + ii];
    }
  };
  luSolve(b0, x);
  std::vector<double> r(p), dx;
  for (size_t i = 0; i < p; ++i) {
    double s = b0[i], c = 0;
    for (size_t j = 0; j < p; ++j) {
      // compensated residual b - A x
      const double prod = A0[i * p + j] * x[j];
      const double perr = std::fma(A0[i * p + j], x[j], -prod);
      const double t = s - prod;
      c += (std::fabs(s) >= std::fabs(prod) ? (s - t) - prod : (-prod - t) + s) - perr;
      s = t;
    }
    r[i] = s + c;
  }
  luSolve(r, dx);
  for (size_t i = 0; i < p; ++i) x[i] += dx[i];
  return true;
}

// ---------------------------------------------------------------------------
// The quantile-regression LP, solved to its vertex (what _qreg's simplex
// returns): min sum_i w_i rho_tau(y_i - x_i'b). A basis is p observations with
// zero residual; each pivot moves along the edge that frees one of them, in the
// direction of steepest descent, to the breakpoint where the slope turns
// nonnegative (the weighted-median line search of Barrodale-Roberts /
// Koenker-d'Orey). Every pivot strictly lowers the objective, so it ends.
struct LpResult {
  std::vector<double> b;
  std::vector<size_t> basis;
  bool ok = false;
  bool unique = true;
  // pivots whose line search stopped at the near end of a flat stretch (the slope
  // reached zero): where qreg's iteration log prints "alternate solutions exist."
  size_t flatSteps = 0;
  std::string why;
};

LpResult solveQuantileLp(const std::vector<double>& Xr, size_t n, size_t p,
                         const std::vector<double>& y, const std::vector<double>& w, double tau) {
  LpResult out;
  double ymax = 0;
  for (double v : y) ymax = std::max(ymax, std::fabs(v));
  const double tolR = 1e-11 * (1.0 + ymax);
  // ---- starting basis: the first p linearly independent rows in the order given.
  // The caller hands the rows over in qreg's order (qregStartOrder): Stata's qreg
  // starts its simplex there, and the vertex it ends on when the optimum is not
  // unique depends on that start and on the tie rules below.
  std::vector<double> b(p, 0.0);
  std::vector<double> r(n, 0.0);
  std::vector<size_t> basis;
  {
    std::vector<std::vector<double>> Q;
    for (size_t i = 0; i < n; ++i) {
      if (basis.size() == p) break;
      std::vector<double> v(Xr.begin() + static_cast<std::ptrdiff_t>(i * p),
                            Xr.begin() + static_cast<std::ptrdiff_t>(i * p + p));
      double n0 = 0;
      for (double x : v) n0 += x * x;
      n0 = std::sqrt(n0);
      if (!(n0 > 0)) continue;
      for (int pass = 0; pass < 2; ++pass)
        for (const auto& q : Q) {
          double d = 0;
          for (size_t a = 0; a < p; ++a) d += q[a] * v[a];
          for (size_t a = 0; a < p; ++a) v[a] -= d * q[a];
        }
      double nv = 0;
      for (double x : v) nv += x * x;
      nv = std::sqrt(nv);
      if (nv > 1e-9 * n0) {
        for (auto& x : v) x /= nv;
        Q.push_back(std::move(v));
        basis.push_back(i);
      }
    }
  }
  if (basis.size() != p) {
    out.why = "the design is not of full column rank";
    return out;
  }
  std::vector<char> inB(n, 0);
  for (size_t i : basis) inB[i] = 1;
  std::vector<double> Binv;
  auto refactor = [&]() {
    std::vector<double> XB(p * p);
    for (size_t j = 0; j < p; ++j)
      for (size_t a = 0; a < p; ++a) XB[j * p + a] = Xr[basis[j] * p + a];
    return invertGJ(XB, p, Binv);
  };
  if (!refactor()) {
    out.why = "a singular basis";
    return out;
  }
  const size_t maxIter = 50 * (n + p) + 1000;
  size_t sinceRefactor = 0;
  std::vector<double> col(p), g(p), S(p), Zp(p), Zm(p), m(p), z(n, 0.0);
  std::vector<std::pair<double, size_t>> bp;  // the line search's breakpoints (t, row)
  // A degenerate vertex (non-basic rows at zero residual too) has more edges than
  // the basis's 2p: any p-1 of its zero-residual rows fix a direction d along which
  // their residuals stay 0. When none of the basis's own edges descends, the
  // vertex is optimal only if none of these does either (BUG-1040: on the
  // w2p_estim_ev fixture, tau .45 stopped at a vertex 0.019% above StataBE's
  // optimum). The steepest descending edge is walked to its breakpoint like any
  // pivot, so the loss strictly falls; false = no edge descends (or too many
  // subsets to enumerate, when the vertex is kept as before).
  auto escapeDegenerate = [&]() -> bool {
    std::vector<size_t> Zr(basis.begin(), basis.end());
    for (size_t i = 0; i < n; ++i)
      if (!inB[i] && std::fabs(r[i]) <= tolR) Zr.push_back(i);
    const size_t k = Zr.size(), q = p - 1;
    if (k <= p) return false;
    double subsets = 1;
    for (size_t t = 0; t < q; ++t) subsets = subsets * static_cast<double>(k - t) / static_cast<double>(t + 1);
    if (subsets > 20000) return false;
    std::vector<char> inP(n, 0);
    std::vector<size_t> pick(q);
    std::iota(pick.begin(), pick.end(), 0);
    double best = 0;
    std::vector<size_t> bestP;
    std::vector<double> bestD, d(p), zz(n);
    for (;;) {
      // d: the null direction of the picked rows (Gram-Schmidt on them, then the
      // unit vector with the largest remainder).
      std::vector<std::vector<double>> Q;
      bool independent = true;
      for (size_t t = 0; t < q && independent; ++t) {
        std::vector<double> v(Xr.begin() + static_cast<std::ptrdiff_t>(Zr[pick[t]] * p),
                              Xr.begin() + static_cast<std::ptrdiff_t>(Zr[pick[t]] * p + p));
        double n0 = 0;
        for (double x : v) n0 += x * x;
        for (int pass = 0; pass < 2; ++pass)
          for (const auto& qq : Q) {
            double dt = 0;
            for (size_t a = 0; a < p; ++a) dt += qq[a] * v[a];
            for (size_t a = 0; a < p; ++a) v[a] -= dt * qq[a];
          }
        double nv = 0;
        for (double x : v) nv += x * x;
        if (!(nv > 1e-18 * n0) || !(n0 > 0)) {
          independent = false;
          break;
        }
        nv = std::sqrt(nv);
        for (auto& x : v) x /= nv;
        Q.push_back(std::move(v));
      }
      if (independent) {
        double dn = -1;
        for (size_t a = 0; a < p; ++a) {
          std::vector<double> e(p, 0.0);
          e[a] = 1.0;
          for (int pass = 0; pass < 2; ++pass)
            for (const auto& qq : Q) {
              double s2 = 0;
              for (size_t c = 0; c < p; ++c) s2 += qq[c] * e[c];
              for (size_t c = 0; c < p; ++c) e[c] -= s2 * qq[c];
            }
          double ne = 0;
          for (double x : e) ne += x * x;
          if (ne > dn) {
            dn = ne;
            d = e;
          }
        }
        dn = std::sqrt(dn);
        for (auto& x : d) x /= dn;
        for (size_t t = 0; t < q; ++t) inP[Zr[pick[t]]] = 1;
        for (double sign : {1.0, -1.0}) {
          double D = 0, scale = 0;
          for (size_t i = 0; i < n; ++i) {
            if (inP[i]) continue;
            double s2 = 0;
            for (size_t a = 0; a < p; ++a) s2 += Xr[i * p + a] * d[a];
            const double zi = -sign * s2;  // the residual's rate along sign*d
            const double rr = inB[i] ? 0.0 : r[i];
            const double psi = std::fabs(rr) > tolR ? w[i] * (rr > 0 ? tau : tau - 1.0)
                                                    : w[i] * (zi > 0 ? tau : tau - 1.0);
            D += psi * zi;
            scale += w[i] * std::fabs(zi);
          }
          if (D < -1e-10 * scale && D < best) {
            best = D;
            bestP.assign(pick.size(), 0);
            for (size_t t = 0; t < q; ++t) bestP[t] = Zr[pick[t]];
            bestD = d;
            for (auto& x : bestD) x *= sign;
          }
        }
        for (size_t t = 0; t < q; ++t) inP[Zr[pick[t]]] = 0;
      }
      // the next q-subset of 0..k-1
      size_t t = q;
      while (t > 0 && pick[t - 1] == k - q + (t - 1)) --t;
      if (t == 0) break;
      ++pick[t - 1];
      for (size_t u = t; u < q; ++u) pick[u] = pick[u - 1] + 1;
    }
    if (bestP.empty()) return false;
    // walk the edge to the breakpoint where the slope turns nonnegative
    std::vector<char> keep(n, 0);
    for (size_t i : bestP) keep[i] = 1;
    std::vector<std::pair<double, size_t>> bps;
    for (size_t i = 0; i < n; ++i) {
      if (keep[i]) continue;
      double s2 = 0;
      for (size_t a = 0; a < p; ++a) s2 += Xr[i * p + a] * bestD[a];
      zz[i] = -s2;
      const double rr = inB[i] ? 0.0 : r[i];
      if (std::fabs(rr) > tolR && rr * zz[i] < 0) bps.emplace_back(-rr / zz[i], i);
    }
    std::sort(bps.begin(), bps.end());
    double slope = best;
    size_t enterRow = n;
    for (const auto& [t, i] : bps) {
      slope += w[i] * std::fabs(zz[i]);
      if (slope >= 0) {
        enterRow = i;
        break;
      }
    }
    if (enterRow == n) return false;
    std::fill(inB.begin(), inB.end(), 0);
    basis = bestP;
    basis.push_back(enterRow);
    for (size_t i : basis) inB[i] = 1;
    return true;
  };
  for (size_t iter = 0;; ++iter) {
    if (iter > maxIter) {
      out.why = "the simplex did not converge";
      return out;
    }
    // b = X_B^{-1} y_B and the residuals
    for (size_t a = 0; a < p; ++a) {
      double s = 0;
      for (size_t j = 0; j < p; ++j) s += Binv[a * p + j] * y[basis[j]];
      b[a] = s;
    }
    // and, in the same pass over the rows, the directional derivatives of the 2p edges
    std::fill(g.begin(), g.end(), 0.0);
    std::fill(Zp.begin(), Zp.end(), 0.0);
    std::fill(Zm.begin(), Zm.end(), 0.0);
    // xb_i = x_i'b is summed over a = 0..p-1 for each row on its own; four rows go
    // through the loop together (four independent sums, each in that same order, so
    // every residual is the number the one-row loop gives) and are then taken in
    // row order.
    auto residualRow = [&](size_t i, double xb) {
      if (inB[i]) {
        r[i] = 0;
        return;
      }
      const double* xi = &Xr[i * p];
      r[i] = y[i] - xb;
      if (std::fabs(r[i]) > tolR) {
        const double psi = w[i] * (r[i] > 0 ? tau : tau - 1.0);
        for (size_t a = 0; a < p; ++a) g[a] += psi * xi[a];
      } else {
        for (size_t j = 0; j < p; ++j) {
          double s = 0;
          for (size_t a = 0; a < p; ++a) s += xi[a] * Binv[a * p + j];
          m[j] = s;
        }
        for (size_t j = 0; j < p; ++j) {
          const double am = std::fabs(m[j]);
          Zp[j] += w[i] * (m[j] > 0 ? tau : 1.0 - tau) * am;
          Zm[j] += w[i] * (m[j] < 0 ? tau : 1.0 - tau) * am;
        }
      }
    };
    {
      size_t i = 0;
      for (; i + 4 <= n; i += 4) {
        const double* x0 = &Xr[i * p];
        const double *x1 = x0 + p, *x2 = x1 + p, *x3 = x2 + p;
        double s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        for (size_t a = 0; a < p; ++a) {
          s0 += x0[a] * b[a];
          s1 += x1[a] * b[a];
          s2 += x2[a] * b[a];
          s3 += x3[a] * b[a];
        }
        residualRow(i, s0);
        residualRow(i + 1, s1);
        residualRow(i + 2, s2);
        residualRow(i + 3, s3);
      }
      for (; i < n; ++i) {
        const double* xi = &Xr[i * p];
        double s = 0;
        for (size_t a = 0; a < p; ++a) s += xi[a] * b[a];
        residualRow(i, s);
      }
    }
    for (size_t j = 0; j < p; ++j) {
      double s = 0;
      for (size_t a = 0; a < p; ++a) s += g[a] * Binv[a * p + j];
      S[j] = s;
    }
    // The pivot: the edge with the most negative directional derivative. Edges
    // whose derivatives are equal (up to rounding) go to the LAST basis position
    // among them, as qreg's solver does (bank f862c65a `qreg price i.rep78 mpg`:
    // two edges at -10.5 on the start vertex; Stata's iteration log and its
    // e(basis) 61 24 36 65 22 40 follow the later one).
    size_t jBest = p;
    double sigma = 0, dBest = 0;
    bool flatEdge = false;
    for (size_t j = 0; j < p; ++j) {
      const double wj = w[basis[j]];
      const double dp = S[j] + Zp[j] + wj * tau;
      const double dm = -S[j] + Zm[j] + wj * (1.0 - tau);
      const double tol = 1e-10 * (std::fabs(S[j]) + Zp[j] + Zm[j] + wj);
      if (std::fabs(dp) <= tol || std::fabs(dm) <= tol) flatEdge = true;
      if (dp < -tol) dBest = std::min(dBest, dp);
      if (dm < -tol) dBest = std::min(dBest, dm);
    }
    if (dBest < 0) {
      const double tieTol = 1e-9 * std::fabs(dBest);
      double dChosen = dBest;
      for (size_t j = 0; j < p; ++j) {
        const double wj = w[basis[j]];
        const double dp = S[j] + Zp[j] + wj * tau;
        const double dm = -S[j] + Zm[j] + wj * (1.0 - tau);
        if (dp <= dBest + tieTol) {
          jBest = j;
          sigma = 1.0;
          dChosen = dp;
        } else if (dm <= dBest + tieTol) {
          jBest = j;
          sigma = -1.0;
          dChosen = dm;
        }
      }
      dBest = dChosen;  // the line search starts from the chosen edge's own slope
    }
    if (jBest == p) {
      if (sinceRefactor == 0) {
        if (escapeDegenerate()) {
          if (!refactor()) {
            out.why = "a singular basis";
            return out;
          }
          continue;
        }
        // At an optimum a zero one-sided derivative leaves an interval of
        // equally good vertices. Its b and residual-dependent covariance need
        // the original solver's tie rule; an arbitrary vertex is insufficient.
        out.unique = !flatEdge;
        break;  // optimal on a fresh inverse
      }
      if (!refactor()) {
        out.why = "a singular basis";
        return out;
      }
      sinceRefactor = 0;
      continue;
    }
    // the edge: residual changes z_i = sigma * x_i' Binv e_j
    for (size_t a = 0; a < p; ++a) col[a] = Binv[a * p + jBest];
    bp.clear();
    auto edgeRow = [&](size_t i, double s) {  // four rows at a time, as the residuals
      if (inB[i]) return;
      z[i] = sigma * s;
      if (std::fabs(r[i]) > tolR && r[i] * z[i] < 0) bp.emplace_back(-r[i] / z[i], i);
    };
    {
      size_t i = 0;
      for (; i + 4 <= n; i += 4) {
        const double* x0 = &Xr[i * p];
        const double *x1 = x0 + p, *x2 = x1 + p, *x3 = x2 + p;
        double s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        for (size_t a = 0; a < p; ++a) {
          s0 += x0[a] * col[a];
          s1 += x1[a] * col[a];
          s2 += x2[a] * col[a];
          s3 += x3[a] * col[a];
        }
        edgeRow(i, s0);
        edgeRow(i + 1, s1);
        edgeRow(i + 2, s2);
        edgeRow(i + 3, s3);
      }
      for (; i < n; ++i) {
        double s = 0;
        for (size_t a = 0; a < p; ++a) s += Xr[i * p + a] * col[a];
        edgeRow(i, s);
      }
    }
    // Walk the breakpoints in (t, row) order until the slope turns nonnegative. A
    // slope that reaches zero exactly (up to rounding) is a flat stretch of equally
    // good points -- qreg's "note: alternate solutions exist." -- and the walk stops
    // at its near end, as qreg's solver does (bank 16d5ee8b, 944b8e8a, b64a7419:
    // Stata's iteration logs and e(basis) follow the stop; Stata runs past the end
    // of some flat stretches, as its own rounding decides: see 6eaac02b).
    // The walk usually stops within the first few breakpoints, so they are put in
    // order a batch at a time (the smallest of the rest, then sorted) instead of
    // sorting all of them: the pairs are distinct, so the order walked, the sums and
    // the row that enters are the same as after a full sort.
    double slope = dBest;
    const double slopeTol = 1e-9 * std::fabs(dBest);
    size_t enter = n;
    for (size_t done = 0, batch = 64; done < bp.size() && enter == n; batch *= 2) {
      const auto first = bp.begin() + static_cast<std::ptrdiff_t>(done);
      const size_t end = std::min(bp.size(), done + batch);
      const auto last = bp.begin() + static_cast<std::ptrdiff_t>(end);
      if (end < bp.size()) std::nth_element(first, last, bp.end());
      std::sort(first, last);
      for (auto it = first; it != last; ++it) {
        const size_t i = it->second;
        slope += w[i] * std::fabs(z[i]);
        if (slope >= -slopeTol) {
          enter = i;
          break;
        }
      }
      done = end;
    }
    if (enter == n) {
      if (sinceRefactor > 0 && refactor()) {
        sinceRefactor = 0;
        continue;
      }
      out.why = "the LP is unbounded along an edge";
      return out;
    }
    if (slope <= slopeTol) ++out.flatSteps;
    // Sherman-Morrison: row jBest of X_B becomes x_enter.
    {
      std::vector<double> mk(p);
      for (size_t j = 0; j < p; ++j) {
        double s = 0;
        for (size_t a = 0; a < p; ++a) s += Xr[enter * p + a] * Binv[a * p + j];
        mk[j] = s;
      }
      const double piv = mk[jBest];
      inB[basis[jBest]] = 0;
      basis[jBest] = enter;
      inB[enter] = 1;
      if (std::fabs(piv) < 1e-12 || ++sinceRefactor >= 32) {
        if (!refactor()) {
          out.why = "a singular basis";
          return out;
        }
        sinceRefactor = 0;
      } else {
        mk[jBest] -= 1.0;
        for (size_t a = 0; a < p; ++a) {
          const double f = col[a] / piv;
          if (f == 0.0) continue;
          for (size_t j = 0; j < p; ++j) Binv[a * p + j] -= f * mk[j];
        }
      }
    }
  }
  // The vertex itself, solved directly.
  std::vector<double> XB(p * p), yB(p);
  for (size_t j = 0; j < p; ++j) {
    yB[j] = y[basis[j]];
    for (size_t a = 0; a < p; ++a) XB[j * p + a] = Xr[basis[j] * p + a];
  }
  if (!solveLU(XB, p, yB, out.b)) {
    out.why = "a singular basis";
    return out;
  }
  out.basis = basis;
  out.ok = true;
  return out;
}

// The row order qreg gives its linear program ([R] qreg: the start comes from
// weighted least squares). qreg first fits `wlsiter` rounds of iteratively
// reweighted least squares for the tau-th quantile, then sorts the sample by each
// row's check loss at that fit, rho_tau(y - x'b), ties by the row's position, and
// the simplex starts from the first linearly independent rows of that order. The
// rounds: least squares (weighted as the fit is); then, with r the absolute
// residuals, the rows with r > 1e-10 |y| are refitted on y + r (2 tau - 1) with
// weight (fit weight)/r. When no row is left (a perfect least-squares fit) the
// sort key is r itself. Measured: the start objective and every later iteration
// of Stata's log match on the vs-stata bank's qreg fits (16d5ee8b: 2563.1285 then
// 2556.4521 ... 2474.0163; f862c65a; 01b614cc; 944b8e8a; b64a7419).
std::vector<size_t> qregStartOrder(const std::vector<double>& X, size_t n, size_t p,
                                   const std::vector<double>& y, const std::vector<double>& w,
                                   double tau, int wlsIterations) {
  // weighted least squares over the rows with a positive weight; a collinear
  // column of the reduced design gets coefficient 0, as regress omits it
  auto leastSquares = [&](const std::vector<double>& yy, const std::vector<double>& ww) {
    std::vector<std::vector<double>> XtX(p, std::vector<double>(p, 0.0));
    std::vector<double> Xty(p, 0.0);
    for (size_t i = 0; i < n; ++i) {
      if (!(ww[i] > 0)) continue;
      const double* xi = &X[i * p];
      for (size_t a = 0; a < p; ++a) {
        if (xi[a] == 0.0) continue;
        Xty[a] += ww[i] * xi[a] * yy[i];
        for (size_t c = 0; c < p; ++c) XtX[a][c] += ww[i] * xi[a] * xi[c];
      }
    }
    const auto inv = e3::invsym(XtX);
    std::vector<double> b(p, 0.0);
    for (size_t a = 0; a < p; ++a)
      for (size_t c = 0; c < p; ++c) b[a] += inv[a][c] * Xty[c];
    return b;
  };
  auto residuals = [&](const std::vector<double>& b) {
    std::vector<double> r(n);
    for (size_t i = 0; i < n; ++i) {
      double s = 0;
      for (size_t a = 0; a < p; ++a) s += X[i * p + a] * b[a];
      r[i] = y[i] - s;
    }
    return r;
  };
  const double eps = 1e-10;
  std::vector<double> b = leastSquares(y, w);
  std::vector<double> key;
  double swt = static_cast<double>(n), swtPrev = 0;
  for (int round = -1; round <= wlsIterations;) {
    std::vector<double> r = residuals(b);
    ++round;
    if (round > 0) {
      const bool settled = std::fabs(swt - swtPrev) / (std::fabs(swtPrev) + 1.0) < eps;
      if (round >= wlsIterations || settled) {
        key.resize(n);
        for (size_t i = 0; i < n; ++i) key[i] = r[i] >= 0 ? tau * r[i] : (tau - 1.0) * r[i];
        break;
      }
    }
    std::vector<double> y1(y), wt(n, 0.0);
    double sumInv = 0;
    size_t kept = 0;
    for (size_t i = 0; i < n; ++i) {
      r[i] = std::fabs(r[i]);
      if (!(r[i] > eps * std::fabs(y[i]))) continue;
      ++kept;
      y1[i] = y[i] + r[i] * (2.0 * tau - 1.0);
      wt[i] = 1.0 / r[i];
      sumInv += wt[i];
    }
    if (kept == 0) {  // "note: weighted least squares perfect fit"
      key = r;
      break;
    }
    swtPrev = swt;
    swt = sumInv;
    for (size_t i = 0; i < n; ++i) wt[i] *= w[i];
    b = leastSquares(y1, wt);
  }
  std::vector<size_t> order(n);
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&key](size_t a, size_t c) { return key[a] < key[c]; });
  return order;
}

// The core budget this process was handed: $CECON_NUM_THREADS (> 0), which PIET
// exports from the Settings panel's compute cores (applyComputeCores) and as each
// `parallel` worker's share (parallel.cpp), and which the engine's own pools obey
// (src/core/threads.h default_threads). Read at each call, since the setting can
// change during a session; 0 = none declared.
int computeCoreBudget() {
  const char* v = std::getenv("CECON_NUM_THREADS");
  if (v == nullptr || *v == '\0') return 0;
  char* end = nullptr;
  const long k = std::strtol(v, &end, 10);
  return (end != nullptr && *end == '\0' && k > 0 && k < 1 << 20) ? static_cast<int>(k) : 0;
}

// The sample's rows in `order` (qregStartOrder): what solveQuantileLp starts from.
// The fits at several quantiles of one qreg share one copy.
struct OrderedRows {
  std::vector<double> X, y, w;
  std::vector<size_t> order;
};

OrderedRows orderRows(const std::vector<double>& X, size_t n, size_t p, const std::vector<double>& y,
                      const std::vector<double>& w, const std::vector<size_t>& order) {
  OrderedRows o{std::vector<double>(n * p), std::vector<double>(n), std::vector<double>(n), order};
  for (size_t t = 0; t < n; ++t) {
    const size_t i = order[t];
    std::copy(X.begin() + static_cast<std::ptrdiff_t>(i * p),
              X.begin() + static_cast<std::ptrdiff_t>(i * p + p),
              o.X.begin() + static_cast<std::ptrdiff_t>(t * p));
    o.y[t] = y[i];
    o.w[t] = w[i];
  }
  return o;
}

// solveQuantileLp over the ordered rows; b is the vertex and basis lists the sample
// rows (indices into the unordered X's rows) in basis-position order.
LpResult solveQuantileLpOrdered(const OrderedRows& o, size_t n, size_t p, double tau) {
  LpResult lp = solveQuantileLp(o.X, n, p, o.y, o.w, tau);
  for (auto& bIdx : lp.basis) bIdx = o.order[bIdx];
  return lp;
}

LpResult solveQuantileLpOrdered(const std::vector<double>& X, size_t n, size_t p,
                                const std::vector<double>& y, const std::vector<double>& w,
                                double tau, const std::vector<size_t>& order) {
  return solveQuantileLpOrdered(orderRows(X, n, p, y, w, order), n, p, tau);
}

// ---------------------------------------------------------------------------
// summarize's percentiles ([R] summarize Methods and formulas): P = W p/100 over
// the cumulative weights W(i) of the sorted values; the first i with W(i) > P,
// the average with the previous value when W(i-1) == P.
double pctileW(const std::vector<std::pair<double, double>>& sortedVW, double pct) {
  double W = 0;
  for (const auto& vw : sortedVW) W += vw.second;
  const double P = W * pct / 100.0;
  double cum = 0;
  for (size_t i = 0; i < sortedVW.size(); ++i) {
    const double prev = cum;
    cum += sortedVW[i].second;
    if (cum > P) {
      if (prev == P && i > 0) return (sortedVW[i - 1].first + sortedVW[i].first) / 2.0;
      return sortedVW[i].first;
    }
  }
  return sortedVW.empty() ? kNaN : sortedVW.back().first;
}

// _qreg's r(f_r), the version<=12 "residual density estimate". Measured on
// StataBE 19.5 (impl/qreg2/stata p01-p07: 245 fits, unweighted and fweighted,
// k = 1..21, n = 5..500, q = .05..9): with N = sum w, s = sqrt(N),
//   lo = N q - s + 1,  hi = N q + s,
//   c  = (min(hi, N) - max(lo, 1) - (k - 1)) / N     (k = basis observations),
//   f_r = c / (r[ih] - r[il]),
// where r is the sorted residuals (fweights as frequencies), il the observation
// holding position max(floor(lo), 1) and ih the one holding min(ceil(hi), N). When
// the two order statistics coincide inside the basis-zero block, Stata may use
// neighbouring nonzero residuals or distinguish the ends by solver roundoff
// (w2j F01, -6.5e13). This LP does not reproduce that numerical tie rule, so the
// collapsed window is refused before any e() results are posted.
double qreg2Fr(const std::vector<double>& resid, const std::vector<double>& w,
               const std::vector<char>& isZero, double q, double k) {
  const size_t n = resid.size();
  std::vector<size_t> idx(n);
  std::iota(idx.begin(), idx.end(), 0);
  auto val = [&](size_t i) { return isZero[i] ? 0.0 : resid[i]; };
  std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) { return val(a) < val(b); });
  double N = 0;
  for (double x : w) N += x;
  const double s = std::sqrt(N);
  const double lo = N * q - s + 1.0, hi = N * q + s;
  const double c = (std::min(hi, N) - std::max(lo, 1.0) - (k - 1.0)) / N;
  const double pl = std::max(std::floor(lo), 1.0), ph = std::min(std::ceil(hi), N);
  auto rowAt = [&](double pos) {
    double cum = 0;
    for (size_t t = 0; t < n; ++t) {
      cum += w[idx[t]];
      if (cum >= pos) return t;
    }
    return n - 1;
  };
  size_t I = rowAt(pl), J = rowAt(ph);
  double vI = val(idx[I]), vJ = val(idx[J]);
  if (vI == vJ) return kNaN;
  return c / (vJ - vI);
}


// ---------------------------------------------------------------------------
// The front half qreg2 and the native qreg share: the varlist (depvar, then the
// fv terms), the estimation sample, Stata's fvexpand/_rmcoll design and the
// estimable design matrix.
bool qrFail(ojson& err, ojson e) {
  err = std::move(e);
  return false;
}

bool qrParse(const eval::ParsedCommand& parsed, SessionState& session, std::string& depvar,
             std::vector<FvTerm>& terms, ojson& err) {
  Datastore* ds = session.datastore();
  std::string joined;
  for (const auto& t : parsed.varlist) joined += (joined.empty() ? "" : " ") + t;
  std::vector<std::string> toks = splitWsQ(joined);
  if (toks.empty()) return qrFail(err, rcError("varlist required", 100));
  {
    if (toks[0].find_first_of(".#") != std::string::npos)
      return qrFail(err, rcError("depvar may not be a factor variable", 198));
    std::vector<std::string> dv;
    if (!e3::expandVars(toks[0], session, &dv, &err)) return qrFail(err, err);
    if (dv.empty()) return qrFail(err, rcError("varlist required", 100));
    depvar = dv[0];
    toks.erase(toks.begin());
    if (dv.size() > 1) toks.insert(toks.begin(), dv.begin() + 1, dv.end());
    if (ds->dtype(depvar) != "f64") return qrFail(err, rcError("string variables not allowed in varlist", 109));
  }
  for (const auto& t : toks)
    if (!parseTermToken(*ds, session, t, terms, err)) return qrFail(err, err);

  return true;
}

struct QrData {
  std::map<std::string, std::vector<double>> data;
  std::vector<DesignCol> cols;
  std::vector<std::string> names;
  std::vector<int> estIdx;  // K: index into the estimable design, -1 for base/omitted
  size_t p = 0, K = 0, n = 0, Nall = 0;
  bool fvops = false;
  std::vector<size_t> rows;
  std::vector<double> X, Y, W;
  double N = 0;
};

// extraOk: per-row markout (qreg2's cluster), empty = none; extraVars are read
// into data as well (qreg2's mss()).
bool qrSample(const eval::ParsedCommand& parsed, SessionState& session, const std::string& depvar,
              const std::vector<FvTerm>& terms, const std::string& wvar,
              const std::vector<std::string>& extraVars, const std::vector<char>& extraOk,
              QrData& d, ojson& err, bool frequencyWeights = true) {
  const bool weighted = !wvar.empty();

  // The if/in sample, evaluated by the row evaluator `count if` uses, without
  // dispatching a helper command: a nested command line would make this fit the
  // inner line's container rather than the line's own command, which loses its
  // e(cmdline) and r(table) (bank 191f5cef `qreg2 price mpg weight if foreign==0`,
  // 57f451a6 `... in 1/50`, e7d7713a `qreg ... if foreign==0`).
  Datastore* ds = session.datastore();
  const size_t Nall = static_cast<size_t>(ds->nRows());
  d.Nall = Nall;
  std::vector<char> touse(Nall, 1);
  if (parsed.inRange.has_value()) {
    const InRangeBounds rr = parseInRangeBounds(*parsed.inRange, static_cast<int64_t>(Nall));
    if (!rr.ok)
      return qrFail(err, rcError(rr.refusal.empty() ? "invalid in range" : rr.refusal, 198));
    for (size_t i = 0; i < Nall; ++i) {
      const long long oneBased = static_cast<long long>(i) + 1;
      touse[i] = oneBased >= rr.a && oneBased <= rr.b;
    }
  }
  if (parsed.ifExpr.has_value()) {
    const strmutate::ConditionMaskInstall mask = strmutate::installConditionMask(session, *parsed.ifExpr);
    if (!mask.ok) return qrFail(err, mask.error);
    ds = session.datastore();
    const double* m = ds->col(mask.column).f64();
    for (size_t i = 0; i < Nall; ++i) touse[i] = touse[i] && m[i] != 0.0;
    strmutate::removeConditionMask(session, mask.column);
    ds = session.datastore();
  }
  auto column = [&](const std::string& name) {
    const double* p = ds->col(name).f64();
    return std::vector<double>(p, p + Nall);
  };
  auto& data = d.data;
  data[depvar] = column(depvar);
  for (const auto& t : terms)
    for (const auto& a : t.atoms)
      if (!data.count(a.var)) data[a.var] = column(a.var);
  for (const auto& v : extraVars)
    if (!data.count(v)) data[v] = column(v);
  std::vector<double> fw(Nall, 1.0);
  if (weighted) fw = column(wvar);
  for (size_t i = 0; i < Nall; ++i) {
    if (!touse[i]) continue;
    bool ok = !std::isnan(data[depvar][i]);
    for (const auto& t : terms)
      for (const auto& a : t.atoms) ok = ok && !std::isnan(data[a.var][i]);
    if (weighted) ok = ok && !std::isnan(fw[i]) && fw[i] != 0.0;
    if (!extraOk.empty()) ok = ok && extraOk[i];
    touse[i] = ok;
  }
  for (size_t i = 0; i < Nall; ++i) {
    if (!touse[i]) continue;
    if (weighted) {
      if (fw[i] < 0) return qrFail(err, rcError("negative weights encountered", 402));
      if (frequencyWeights && fw[i] != std::floor(fw[i]))
        return qrFail(err, rcError("may not use noninteger frequency weights", 401));
    }
    for (const auto& t : terms)
      for (const auto& a : t.atoms) {
        if (!a.factor) continue;
        const double v = data[a.var][i];
        if (v < 0) return qrFail(err, rcError(a.var + ":  factor variables may not contain negative values", 452));
        if (v != std::floor(v))
          return qrFail(err, rcError(a.var + ":  factor variables may not contain noninteger values", 452));
      }
  }
  auto& rows = d.rows;
  for (size_t i = 0; i < Nall; ++i)
    if (touse[i]) rows.push_back(i);
  const size_t n = rows.size();
  d.n = n;
  if (n == 0) return qrFail(err, rcError("no observations", 2000));
  if (n <= 2) return qrFail(err, rcError("insufficient observations", 2001));

  // ---- fvexpand + _rmcoll, expand (ado) ----------------------------------------
  std::map<std::string, std::vector<double>> levels;  // factor -> sorted levels in sample
  std::map<std::string, double> baseOf;
  for (const auto& t : terms)
    for (const auto& a : t.atoms) {
      if (!a.factor || levels.count(a.var)) continue;
      std::set<double> s;
      for (size_t r : rows) s.insert(data[a.var][r]);
      levels[a.var] = std::vector<double>(s.begin(), s.end());
    }
  for (const auto& t : terms)
    for (const auto& a : t.atoms) {
      if (!a.factor || baseOf.count(a.var)) continue;
      double base = kNaN;
      if (a.hasBase) {
        const auto& L = levels[a.var];
        base = L.front();
        if (!std::isnan(a.base) && std::find(L.begin(), L.end(), a.base) != L.end()) base = a.base;
      }
      baseOf[a.var] = base;
    }
  std::set<std::string> present;
  for (const auto& t : terms) present.insert(termKey(t.atoms));
  auto& cols = d.cols;
  {
    std::set<std::string> seenTerm;
    for (size_t ti = 0; ti < terms.size(); ++ti) {
      const FvTerm& t = terms[ti];
      const std::string key = termKey(t.atoms);
      if (!seenTerm.insert(key).second) continue;  // a repeated term (`x x`, `a##b a`)
      // all level combinations, the first atom slowest
      std::vector<std::vector<double>> combos{{}};
      for (const auto& a : t.atoms) {
        std::vector<std::vector<double>> next;
        for (const auto& c : combos) {
          if (a.factor) {
            for (double L : levels[a.var]) {
              auto d = c;
              d.push_back(L);
              next.push_back(std::move(d));
            }
          } else {
            auto d = c;
            d.push_back(kNaN);
            next.push_back(std::move(d));
          }
        }
        combos = std::move(next);
      }
      for (const auto& combo : combos) {
        DesignCol dc;
        dc.term = ti;
        dc.lev = combo;
        bool isBaseCell = false;
        bool allBase = true;
        for (size_t a = 0; a < t.atoms.size(); ++a) {
          const FvAtom& at = t.atoms[a];
          allBase = allBase && at.factor && !std::isnan(baseOf[at.var]) &&
                    combo[a] == baseOf[at.var];
          if (!at.factor || std::isnan(baseOf[at.var]) || combo[a] != baseOf[at.var]) continue;
          std::vector<FvAtom> sub;
          for (size_t c = 0; c < t.atoms.size(); ++c)
            if (c != a) sub.push_back(t.atoms[c]);
          if (sub.empty() || present.count(termKey(sub))) isBaseCell = true;
        }
        // A pure factor interaction still has one reference cell when no
        // lower-order effects are written: its all-base cell aliases _cons.
        // Stata keeps the other cells, including those with one base atom.
        isBaseCell = isBaseCell || allBase;
        bool empty = false;
        if (t.atoms.size() > 1) {
          empty = true;
          for (size_t r : rows) {
            bool hit = true;
            for (size_t a = 0; a < t.atoms.size() && hit; ++a)
              if (t.atoms[a].factor && data[t.atoms[a].var][r] != combo[a]) hit = false;
            if (hit) {
              empty = false;
              break;
            }
          }
        }
        dc.kind = isBaseCell ? 1 : (empty ? 2 : 0);
        std::string nm;
        for (size_t a = 0; a < t.atoms.size(); ++a) {
          const FvAtom& at = t.atoms[a];
          if (a > 0) nm += "#";
          if (!at.factor) {
            // a base cell's continuous part is marked omitted: `0b.foreign#co.mpg`
            // (bank 65e3eb97 `qreg price i.foreign##c.mpg weight`)
            nm += (t.atoms.size() > 1 ? (dc.kind != 0 ? "co." : "c.") : "") + at.var;
            continue;
          }
          const bool atBase = !std::isnan(baseOf[at.var]) && combo[a] == baseOf[at.var];
          nm += levelText(combo[a]) + (atBase ? "b" : (dc.kind != 0 ? "o" : "")) + "." + at.var;
        }
        dc.name = nm;
        cols.push_back(std::move(dc));
      }
    }
  }
  // collinearity, the constant first, then the columns in order (sample rows,
  // unweighted: ado calls _rmcoll without the weights)
  {
    std::vector<std::vector<double>> basisQ;  // orthonormal kept columns over the sample
    basisQ.emplace_back(n, 1.0 / std::sqrt(static_cast<double>(n)));
    for (auto& c : cols) {
      if (c.kind != 0) continue;
      std::vector<double> v(n);
      double n0 = 0;
      const ColReader read(c, terms, data);
      for (size_t t = 0; t < n; ++t) {
        v[t] = read(rows[t]);
        n0 += v[t] * v[t];
      }
      if (!(n0 > 0)) {
        c.kind = 2;
        continue;
      }
      for (int pass = 0; pass < 2; ++pass)
        for (const auto& qv : basisQ) {
          double d = 0;
          for (size_t t = 0; t < n; ++t) d += qv[t] * v[t];
          for (size_t t = 0; t < n; ++t) v[t] -= d * qv[t];
        }
      double nv = 0;
      for (double x : v) nv += x * x;
      if (nv <= 1e-13 * n0) {
        c.kind = 2;
        continue;
      }
      nv = std::sqrt(nv);
      for (auto& x : v) x /= nv;
      basisQ.push_back(std::move(v));
    }
    for (auto& c : cols) {
      if (c.kind != 2) continue;
      // an omitted column: `o.x`, `18o.district`, `1o.a#2o.b`
      const FvTerm& t = terms[c.term];
      std::string nm;
      for (size_t a = 0; a < t.atoms.size(); ++a) {
        const FvAtom& at = t.atoms[a];
        if (a > 0) nm += "#";
        if (!at.factor) {
          nm += (t.atoms.size() > 1 ? "co." : "o.") + at.var;
          continue;
        }
        const bool atBase = !std::isnan(baseOf[at.var]) && c.lev[a] == baseOf[at.var];
        nm += levelText(c.lev[a]) + (atBase ? "b" : "o") + "." + at.var;
      }
      c.name = nm;
    }
  }
  auto& names = d.names;
  auto& estIdx = d.estIdx;
  size_t& p = d.p;
  bool& fvops = d.fvops;
  for (const auto& c : cols) {
    names.push_back(c.name);
    if (c.name.find_first_of(".#") != std::string::npos) fvops = true;
    estIdx.push_back(c.kind == 0 ? static_cast<int>(p++) : -1);
  }
  names.push_back("_cons");
  estIdx.push_back(static_cast<int>(p++));
  d.K = names.size();

  // the estimable design over the sample rows (row-major n x p, constant last)
  auto& X = d.X;
  auto& Y = d.Y;
  auto& W = d.W;
  X.assign(n * p, 0.0);
  Y.assign(n, 0.0);
  W.assign(n, 0.0);
  std::vector<ColReader> readers;
  for (const auto& c : cols) readers.emplace_back(c, terms, data);
  const std::vector<double>& yData = data[depvar];
  for (size_t t = 0; t < n; ++t) {
    const size_t r = rows[t];
    Y[t] = yData[r];
    W[t] = fw[r];
    for (size_t c = 0; c < cols.size(); ++c)
      if (estIdx[c] >= 0) X[t * p + static_cast<size_t>(estIdx[c])] = readers[c](r);
    X[t * p + p - 1] = 1.0;
  }
  d.N = 0;
  for (double x : W) d.N += x;

  return true;
}

// The covariance, rank and residual degrees of freedom Stata's qreg posts under
// version 12 or earlier (measured on StataBE).
// resid: the n residuals at the LP vertex; fr: e(f_r) (qreg2Fr).
struct QregOldVce {
  std::vector<double> V;   // K x K row-major; base/omitted rows and columns 0
  double rank = kNaN;      // e(rank); posted only with factor-variable notation
  double dfR = kNaN;       // e(df_r)
  double lincomDof = kNaN; // the dof lincom/test use after this posting
};
QregOldVce qregOldVce(const QrData& d, const std::vector<double>& resid, double tau, double fr) {
  const size_t rowCount = d.n, cols = d.p, posted = d.K;

  // A residual this close to zero, relative to the mean absolute residual over the rows
  // (rows, not weighted observations), scores 0 (measured: oracle Q05, Q06).
  double absTotal = 0.0;
  for (double r : resid) absTotal += std::fabs(r);
  const double zeroBelow = 1e-9 * (absTotal / static_cast<double>(rowCount));
  const double aboveScore = tau / fr, belowScore = (tau - 1.0) / fr;

  // bread = sum w x x', meat = sum w psi^2 x x': the weight enters each once (oracle Q04).
  using Matrix = std::vector<std::vector<double>>;
  Matrix bread(cols, std::vector<double>(cols, 0.0)), meat = bread;
  for (size_t row = 0; row < rowCount; ++row) {
    const double* x = d.X.data() + row * cols;
    const double residual = resid[row];
    const double psi = std::fabs(residual) < zeroBelow ? 0.0 : (residual > 0 ? aboveScore : belowScore);
    const double meatWeight = d.W[row] * psi * psi;
    for (size_t a = 0; a < cols; ++a) {
      for (size_t b = 0; b <= a; ++b) {
        const double outer = x[a] * x[b];
        bread[a][b] += d.W[row] * outer;
        meat[a][b] += meatWeight * outer;
      }
    }
  }
  for (size_t a = 0; a < cols; ++a) {
    for (size_t b = 0; b < a; ++b) {
      bread[b][a] = bread[a][b];
      meat[b][a] = meat[a][b];
    }
  }

  // The sandwich inv(bread) meat inv(bread), symmetric by construction: only one triangle
  // is computed and it is copied across when posted.
  const Matrix inverse = e3::invsym(std::move(bread));
  const auto innerProduct = [cols](const std::vector<double>& left, const std::vector<double>& right) {
    double total = 0.0;
    for (size_t c = 0; c < cols; ++c) total += left[c] * right[c];
    return total;
  };
  Matrix meatTimesInverse(cols, std::vector<double>(cols));  // indexed [column of inverse][row of meat]
  for (size_t c = 0; c < cols; ++c)
    for (size_t r = 0; r < cols; ++r) meatTimesInverse[c][r] = innerProduct(meat[r], inverse[c]);

  // Map onto the posted columns: base and omitted ones stay zero rows and columns.
  QregOldVce out;
  out.V.assign(posted * posted, 0.0);
  for (size_t i = 0; i < posted; ++i) {
    if (d.estIdx[i] < 0) continue;
    const size_t ei = static_cast<size_t>(d.estIdx[i]);
    for (size_t j = 0; j <= i; ++j) {
      if (d.estIdx[j] < 0) continue;
      const double entry = innerProduct(inverse[ei], meatTimesInverse[static_cast<size_t>(d.estIdx[j])]);
      out.V[i * posted + j] = out.V[j * posted + i] = entry;
    }
  }

  // Factor-variable notation: e(rank) is posted, e(df_r) follows it, and lincom/test use N.
  // Without it no e(rank), e(df_r) counts the estimable columns, and lincom/test use e(df_r).
  if (d.fvops) {
    out.rank = static_cast<double>(glmVceRank(out.V, posted));
    out.dfR = d.N - out.rank;
    out.lincomDof = d.N;
  } else {
    out.dfR = d.N - static_cast<double>(cols);
    out.lincomDof = out.dfR;
  }
  return out;
}

// qreg's hidden e(tolerance): the simplex tolerance of its LP, 1e-10 (every qreg and
// qreg2 fit in the vs-stata bank, 113 of 113). Hidden from `ereturn list`, as qreg
// posts it.
void postQregTolerance(SessionState& session) {
  e3::setEScalarOnFit(session, "tolerance", 1e-10);
  session.eval.markEHidden("tolerance", session.eval.eScalars.generationOf("tolerance"));
}

// qreg's hidden e(basis): the observation numbers of the final basis rows, in the
// simplex's basis positions (a row that enters takes the leaving row's position).
// The LP follows qreg's start and pivot rules, so this is Stata's list (bank
// be828335 `qreg price mpg weight, quantile(75)`: 41 57 56; f862c65a: 61 24 36 65
// 22 40).
void postQregBasis(SessionState& session, const LpResult& lp, const QrData& d) {
  std::string list;
  for (size_t bRow : lp.basis) list += (list.empty() ? "" : " ") + std::to_string(d.rows[bRow] + 1);
  e3::setEStringOnFit(session, "basis", list);
  session.eval.markEHidden("basis", session.eval.eStrings.generationOf("basis"));
}

}  // namespace

// Returns an ARRAY of blocks; the dispatcher pushes each element (never the
// array as one block -- the type_error.306 class).
ojson runQreg2(const eval::ParsedCommand& parsed, SessionState& session) {
  ojson blocks = ojson::array();
  auto fail = [&blocks](ojson e) {
    blocks.push_back(std::move(e));
    return blocks;
  };
  if (!session.hasData()) return fail(ojson(eval::noDataLoaded()));

  // ---- ado replay: no varlist redisplays the last estimates (_prefix_display),
  // which without an e(b) is r(111) before any option is read (bank e744ae60
  // `qreg2 , zzabbrprobe` after loading data).
  // e(b) is asked of the one e() resolver every matrix reader uses: a fit's e(b) is
  // built from its result block on demand, not stored in eMatrices.
  if (parsed.varlist.empty() &&
      !session.eval.resolveEMatrixFor("b", eval::EvalSession::EReader::kNames).matrix.has_value())
    return fail(rcError("matrix e(b) not found", 111));

  // ---- ado syntax ------------------------------------------------------------
  static const std::vector<e3::OptSpec> kSpecs = {
      {"quantile", 1, true}, {"notest", 5, false}, {"mss", 3, true},       {"wlsiter", 3, true},
      {"cluster", 1, true},  {"epsilon", 1, true}, {"silverman", 1, false}};
  std::string cluster, mssText;
  double q = 0.5, epsilon = 1e-7;
  std::string qText = ".5";
  bool notest = false, silverman = false;
  int wlsIterations = 1;  // handed to qreg's wls()
  for (const auto& [k, v] : parsed.opts) {
    const int idx = e3::matchOpt(kSpecs, k);
    if (idx < 0) {
      return fail(rcError("option " + lowerQ(k) + (v.isBool ? "" : "()") + " not allowed", 198));
    }
    const e3::OptSpec& s = kSpecs[static_cast<size_t>(idx)];
    if (s.takesArg && v.isBool) return fail(rcError("option " + s.full + "() required", 198));
    const std::string arg = strutil::trim(v.strValue);
    if (s.full == "cluster") {
      cluster = arg;
    } else if (s.full == "quantile") {
      char* end = nullptr;
      q = std::strtod(arg.c_str(), &end);
      if (arg.empty() || end == nullptr || *end != '\0')
        return fail(rcError("option quantile() incorrectly specified", 198));
      qText = arg;
    } else if (s.full == "epsilon") {
      char* end = nullptr;
      epsilon = std::strtod(arg.c_str(), &end);
      if (arg.empty() || end == nullptr || *end != '\0')
        return fail(rcError("option epsilon() incorrectly specified", 198));
    } else if (s.full == "wlsiter") {
      char* end = nullptr;
      const long wl = std::strtol(arg.c_str(), &end, 10);
      if (arg.empty() || end == nullptr || *end != '\0')
        return fail(rcError("option wlsiter() incorrectly specified", 198));
      if (wl < 1) return fail(rcError("wlsiter(" + arg + ") must be a positive integer", 198));
      wlsIterations = static_cast<int>(wl);
    } else if (s.full == "notest") {
      notest = true;
    } else if (s.full == "silverman") {
      silverman = true;
    } else if (s.full == "mss") {
      mssText = arg;
    }
  }
  Datastore* ds = session.datastore();
  ojson err;
  std::string depvar;
  std::vector<FvTerm> terms;
  if (!qrParse(parsed, session, depvar, terms, err)) return fail(err);

  // ---- ado markout touse cluster, s --------------------------------------------
  std::string clusterVar;
  if (!cluster.empty()) {
    std::vector<std::string> cv;
    if (!e3::expandVars(cluster, session, &cv, &err)) return fail(err);
    if (cv.size() != 1) return fail(rcError("too many variables specified", 103));
    clusterVar = cv[0];
  }
  std::vector<std::string> mssVars;
  if (!mssText.empty()) {
    if (!e3::expandVars(mssText, session, &mssVars, &err)) return fail(err);
    for (const auto& v : mssVars)
      if (ds->dtype(v) != "f64") return fail(rcError("string variables not allowed in varlist", 109));
  }

  // ---- ado the weights; weights with cluster: a message and a silent exit ---
  const bool weighted = parsed.weightType.has_value() && parsed.weightVar.has_value() &&
                        !parsed.weightVar->empty();
  std::string wvar, wexpText;
  if (weighted) {
    const std::string wt = lowerQ(*parsed.weightType);
    if (wt.empty() || wt[0] != 'f') return fail(rcError(*parsed.weightType + "s not allowed", 101));
    wvar = strutil::trim(parsed.weightVar.value_or(std::string()));
    wexpText = parsed.weightExp.value_or(wvar);
    std::vector<std::string> wv;
    if (!e3::expandVars(wvar, session, &wv, &err)) return fail(err);
    if (wv.size() != 1) return fail(rcError("invalid weight expression", 198));
    wvar = wv[0];
  }
  if (weighted && !cluster.empty()) {
    blocks.push_back(e3::displayText("Options cluster and weights are not compatible"));
    return blocks;
  }

  // ---- ado qreg's quantile() (QREG:45: >= 1 is a percent) ------------------------
  const double tau = q >= 1 ? q / 100.0 : q;
  if (!(tau > 0 && tau < 1)) return fail(rcError("quantile(" + qText + ") is out of range", 198));

  // ---- the sample ----------------------------------------------------------------
  std::vector<double> clNum;
  std::vector<std::string> clStr;
  bool clIsStr = false;
  std::vector<char> clOk;
  if (!clusterVar.empty()) {
    const size_t Nall0 = static_cast<size_t>(ds->nRows());
    clOk.assign(Nall0, 1);
    if (ds->dtype(clusterVar) == "f64") {
      const double* cp = ds->col(clusterVar).f64();
      clNum.assign(cp, cp + Nall0);
      for (size_t i = 0; i < Nall0; ++i) clOk[i] = !std::isnan(clNum[i]);
    } else {
      clIsStr = true;
      const cecon::Column& c = ds->col(clusterVar);
      const int32_t* codes = c.codes();
      clStr.assign(Nall0, std::string());
      for (size_t i = 0; i < Nall0; ++i)
        if (codes != nullptr && codes[i] >= 0 && static_cast<size_t>(codes[i]) < c.levels.size())
          clStr[i] = c.levels[static_cast<size_t>(codes[i])];
      for (size_t i = 0; i < Nall0; ++i) clOk[i] = !clStr[i].empty();
    }
  }
  QrData d;
  if (!qrSample(parsed, session, depvar, terms, weighted ? wvar : std::string(), mssVars, clOk, d, err))
    return fail(err);
  auto& data = d.data;
  auto& cols = d.cols;
  auto& names = d.names;
  auto& estIdx = d.estIdx;
  auto& rows = d.rows;
  const auto& X = d.X;
  const auto& Y = d.Y;
  const auto& W = d.W;
  const size_t p = d.p, K = d.K, n = d.n, Nall = d.Nall;
  const bool fvops = d.fvops;
  const double N = d.N;

  // ---- qreg (version 11): the LP vertex -------------------------------------------
  const LpResult lp =
      solveQuantileLpOrdered(X, n, p, Y, W, tau, qregStartOrder(X, n, p, Y, W, tau, wlsIterations));
  if (!lp.ok)
    return fail(rcError("qreg2: the quantile regression did not reach its optimum (" + lp.why +
                            "); nothing was estimated",
                        430, "engine_error"));
  // A non-unique optimum (all-factor / all-dummy median designs, w2j M07 and F04)
  // is posted from PIET's own optimal vertex, exactly as a unique one: b, the
  // residuals, f_r, the sandwich V, R-squared and the tests below all come from
  // that vertex (User decision 2026-10-27). Stata's closed-source `_qreg` (AFK
  // simplex) may land on another optimal vertex, so the vertex-dependent results
  // can differ from Stata's; the block's note says so. Records that do not depend
  // on the vertex (w2j M08: margins' metadata, byte-identical to the unique-fit
  // M01) then match.
  const bool nonUnique = !lp.unique;
  const std::vector<double>& bEst = lp.b;
  std::vector<double> e(n), xb(n);
  for (size_t t = 0; t < n; ++t) {
    double s = 0;
    for (size_t a = 0; a < p; ++a) s += X[t * p + a] * bEst[a];
    xb[t] = s;
    e[t] = Y[t] - s;
  }
  std::vector<char> inBasis(n, 0);
  for (size_t i : lp.basis) inBasis[i] = 1;
  double ymax = 0;
  for (double v : Y) ymax = std::max(ymax, std::fabs(v));
  std::vector<char> lpZero(n, 0);
  for (size_t t = 0; t < n; ++t) lpZero[t] = inBasis[t] || std::fabs(e[t]) <= 1e-11 * (1.0 + ymax);
  // e(sum_adev), e(sum_rdev), e(q_v)
  double sumAdev = 0;
  for (size_t t = 0; t < n; ++t)
    if (!lpZero[t]) sumAdev += W[t] * (e[t] >= 0 ? tau * e[t] : (tau - 1) * e[t]);
  double qv = kNaN, sumRdev = 0;
  {
    std::vector<std::pair<double, double>> yw;
    for (size_t t = 0; t < n; ++t) yw.emplace_back(Y[t], W[t]);
    std::stable_sort(yw.begin(), yw.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    double cum = 0;
    for (const auto& v : yw) {
      cum += v.second;
      if (cum >= tau * N) {
        qv = v.first;
        break;
      }
    }
    for (size_t t = 0; t < n; ++t) {
      const double d = Y[t] - qv;
      sumRdev += W[t] * (d >= 0 ? tau * d : (tau - 1) * d);
    }
  }
  const double fr = qreg2Fr(e, W, lpZero, tau, static_cast<double>(p));
  if (!std::isfinite(fr))
    return fail(rcError("qreg2: the residual-density window collapses or its estimate is undefined; "
                        "this version cannot reproduce the solver-dependent covariance and degrees of freedom; "
                        "nothing was estimated",
                        198, "unsupported_option"));
  const QregOldVce oldVce = qregOldVce(d, e, tau, fr);
  const std::vector<double>& Vold = oldVce.V;
  const double dfM = static_cast<double>(p) - 1.0;
  const double rankV = oldVce.rank, dfR = oldVce.dfR;
  std::vector<double> bPost(K, 0.0);
  for (size_t i = 0; i < K; ++i)
    if (estIdx[i] >= 0) bPost[i] = bEst[static_cast<size_t>(estIdx[i])];

  auto installEsample = [&](LastModel& lm) {
    std::vector<char> mask(static_cast<size_t>(session.datastore()->nRows()), 0);
    for (size_t r : rows) mask[r] = 1;
    (void)e3::installEsampleMask(session, lm, mask);
  };
  auto toMat = [K](const std::vector<double>& V) {
    std::vector<std::vector<double>> M(K, std::vector<double>(K));
    for (size_t i = 0; i < K; ++i)
      for (size_t j = 0; j < K; ++j) M[i][j] = V[i * K + j];
    return M;
  };
  // The qreg e() both exits share; qreg2_lincom_dof is read by runLincom.
  auto postQregE = [&](LastModel& lm, ojson& block) {
    block["df_m"] = dfM;
    block["df_r"] = dfR;
    if (fvops) block["k_vars"] = rankV;
    block["qreg2_lincom_dof"] = oldVce.lincomDof;
    lm.result = block;
    installEsample(lm);
    session.setLastModel(lm);
    session.lastEstBlock = block;
    e3::setEScalarOnFit(session, "N", N);
    e3::setEScalarOnFit(session, "df_r", dfR);
    e3::setEScalarOnFit(session, "df_m", dfM);
    if (fvops) e3::setEScalarOnFit(session, "rank", rankV);
    e3::setEScalarOnFit(session, "f_r", fr);
    e3::setEScalarOnFit(session, "sum_w", N);
    e3::setEScalarOnFit(session, "q_v", qv);
    e3::setEScalarOnFit(session, "q", tau);
    e3::setEScalarOnFit(session, "sum_rdev", sumRdev);
    e3::setEScalarOnFit(session, "sum_adev", sumAdev);
    e3::setEScalarOnFit(session, "convcode", 0.0);
    e3::setEScalarOnFit(session, "r2_p", 1.0 - sumAdev / sumRdev);
    e3::setEStringOnFit(session, "predict", "qreg_p");
    e3::setEStringOnFit(session, "properties", "b V");
    e3::setEStringOnFit(session, "marginsnotok", "stdp stddp residuals");
    postQregTolerance(session);
    postQregBasis(session, lp, d);
    // qreg2 calls qreg under version 11, whose standard errors come from a regress of
    // the fitted values on the regressors; that regress leaves its standardized
    // coefficients in e(beta) (1 x regressors, row r1): b_j sd(x_j) / sd(xb), the sds
    // on the fit's frequency weights. Factor-variable designs are not posted here.
    if (!fvops && K >= 2) {
      double sw = 0, mxb = 0;
      for (size_t t = 0; t < n; ++t) {
        sw += W[t];
        mxb += W[t] * xb[t];
      }
      mxb /= sw;
      double sxb = 0;
      for (size_t t = 0; t < n; ++t) sxb += W[t] * (xb[t] - mxb) * (xb[t] - mxb);
      eval::EvalMatrix mb;
      mb.rownames = {"r1"};
      std::vector<double> row;
      for (size_t j = 0; j + 1 < K; ++j) {
        const size_t a = static_cast<size_t>(estIdx[j]);
        double mx = 0;
        for (size_t t = 0; t < n; ++t) mx += W[t] * X[t * p + a];
        mx /= sw;
        double sx = 0;
        for (size_t t = 0; t < n; ++t) sx += W[t] * (X[t * p + a] - mx) * (X[t * p + a] - mx);
        row.push_back(sxb > 0 ? bEst[a] * std::sqrt(sx / sxb) : kNaN);
        mb.colnames.push_back(names[j]);
      }
      mb.data.push_back(row);
      bool replaced = false;
      for (auto& kv : session.eval.eMatrices)
        if (kv.first == "beta") {
          kv.second = mb;
          replaced = true;
        }
      if (!replaced) session.eval.eMatrices.emplace_back("beta", std::move(mb));
    }
  };

  // ---- ado: residuals, zeros, the bandwidth ---------------------------------
  std::vector<double> ez = e;  // _e (predict, res), zeroed below
  double aeP50;
  {
    std::vector<std::pair<double, double>> v;
    for (size_t t = 0; t < n; ++t) v.emplace_back(std::fabs(e[t]), 1.0);
    std::stable_sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    aeP50 = pctileW(v, 50);
  }
  double zeros = 0;
  for (size_t t = 0; t < n; ++t)
    if (std::fabs(e[t]) < aeP50 * epsilon) {
      ez[t] = 0.0;
      zeros += 1;
    }
  const double z975 = cecon::stata_invnormal(0.975);
  const double iq = cecon::stata_invnormal(tau);
  const double hs = std::pow(z975, 2.0 / 3.0) *
                    std::pow((1.5 * std::pow(normalden(iq), 2)) / (2 * std::pow(iq, 2) + 1), 1.0 / 3.0);
  std::vector<std::pair<double, double>> ezW;
  for (size_t t = 0; t < n; ++t) ezW.emplace_back(ez[t], W[t]);
  std::stable_sort(ezW.begin(), ezW.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  double ah;
  if (silverman) {
    double mean = 0;
    for (size_t t = 0; t < n; ++t) mean += W[t] * ez[t];
    mean /= N;
    double ss = 0;
    for (size_t t = 0; t < n; ++t) ss += W[t] * (ez[t] - mean) * (ez[t] - mean);
    const double sd = std::sqrt(ss / (N - 1));
    ah = std::min(sd, (pctileW(ezW, 75) - pctileW(ezW, 25)) / 1.34);
  } else {
    const double med = pctileW(ezW, 50);
    std::vector<std::pair<double, double>> d;
    for (size_t t = 0; t < n; ++t) d.emplace_back(std::fabs(ez[t] - med), W[t]);
    std::stable_sort(d.begin(), d.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    ah = pctileW(d, 50);
  }
  const double hN = hs * std::pow(N, -1.0 / 3.0);
  if ((tau + hN) > 1 || (tau - hN) < 0) {
    // ado: an error message and `exit` without an rc; e() is qreg's (R09/R11:
    // e(cmd) qreg, e(wexp) "= __00000F", qreg2's _fw tempvar).
    LastModel lm;
    lm.cobraCmd = "qreg2";
    lm.stataCmd = "qreg";
    lm.y = depvar;
    lm.depvar = depvar;
    lm.vcov = "";
    lm.fitWeight = "__00000F";
    lm.fitWtype = "fw";
    lm.fitWexp = "__00000F";
    for (size_t i = 0; i + 1 < K; ++i) lm.x.push_back(names[i]);
    ojson block;
    block["type"] = "estimation";
    block["estimator"] = "qreg";
    block["depvar"] = depvar;
    block["n_obs"] = N;
    block["coeftable"] = e3::coeftableFromPosting(names, bPost, toMat(Vold), dfR);
    // BUG-1999: `ereturn display` prints at c(level) (qreg2.ado takes no level())
    est_detail::limitsAtLevelM4(block["coeftable"], static_cast<double>(session.level),
                                std::isfinite(dfR) && dfR > 0, dfR);
    postQregE(lm, block);
    e3::postBV(session, names, bPost, toMat(Vold));
    blocks.push_back(e3::displayText("Cannot compute bandwidth; too few observations?"));
    return blocks;
  }
  const double hsi = ah * (cecon::stata_invnormal(tau + hN) - cecon::stata_invnormal(tau - hN));
  std::vector<double> dens(n), psi(n);
  for (size_t t = 0; t < n; ++t) {
    dens[t] = std::sqrt(W[t] * (std::fabs(ez[t]) < hsi ? 1.0 : 0.0) / (2 * hsi));
    // ado `qui g _w = ...`: an untyped generate, stored as float (c(type))
    psi[t] = e3::toFloat(std::sqrt(W[t]) * (tau - (ez[t] <= 0 ? 1.0 : 0.0)));
  }

  // ---- ado: D, A, V ------------------------------------------------------
  // cluster ids (ado): _n, float(cluster*sqrt(fw)), or encode's codes
  std::vector<double> gid(n);
  if (clusterVar.empty()) {
    for (size_t t = 0; t < n; ++t) gid[t] = static_cast<double>(t);
  } else if (!clIsStr) {
    for (size_t t = 0; t < n; ++t) gid[t] = e3::toFloat(clNum[rows[t]] * std::sqrt(W[t]));
  } else {
    std::set<std::string> distinct;
    for (size_t r : rows) distinct.insert(clStr[r]);
    std::map<std::string, double> code;
    double c = 0;
    for (const auto& s : distinct) code[s] = ++c;
    for (size_t t = 0; t < n; ++t) gid[t] = code[clStr[rows[t]]] * std::sqrt(W[t]);
  }
  std::vector<size_t> ord(n);
  std::iota(ord.begin(), ord.end(), 0);
  std::stable_sort(ord.begin(), ord.end(), [&gid](size_t a, size_t b) { return gid[a] < gid[b]; });
  std::vector<double> Am(p * p, 0.0), Dm(p * p, 0.0);
  {
    size_t s = 0;
    std::vector<double> sg(p), cg(p);
    while (s < n) {
      size_t e2 = s;
      while (e2 < n && gid[ord[e2]] == gid[ord[s]]) ++e2;
      std::fill(sg.begin(), sg.end(), 0.0);
      std::fill(cg.begin(), cg.end(), 0.0);
      for (size_t k2 = s; k2 < e2; ++k2) {
        const size_t t = ord[k2];
        for (size_t a = 0; a < p; ++a) {
          // Neumaier-compensated (quadcross)
          const double term = X[t * p + a] * psi[t];
          const double sum = sg[a] + term;
          cg[a] += std::fabs(sg[a]) >= std::fabs(term) ? (sg[a] - sum) + term : (term - sum) + sg[a];
          sg[a] = sum;
        }
      }
      for (size_t a = 0; a < p; ++a) sg[a] += cg[a];
      for (size_t a = 0; a < p; ++a) {
        if (sg[a] == 0.0) continue;
        for (size_t c = 0; c < p; ++c) Am[a * p + c] += sg[a] * sg[c];
      }
      s = e2;
    }
    for (size_t t = 0; t < n; ++t) {
      if (dens[t] == 0.0) continue;
      for (size_t a = 0; a < p; ++a) {
        const double xa = X[t * p + a] * dens[t];
        if (xa == 0.0) continue;
        for (size_t c = 0; c < p; ++c) Dm[a * p + c] += xa * (X[t * p + c] * dens[t]);
      }
    }
  }
  std::vector<double> Vm(K * K, 0.0);
  {
    std::vector<std::vector<double>> Dd(p, std::vector<double>(p));
    for (size_t a = 0; a < p; ++a)
      for (size_t c = 0; c < p; ++c) Dd[a][c] = Dm[a * p + c];
    const auto Di = e3::invsym(Dd);
    std::vector<double> T(p * p, 0.0), Ve(p * p, 0.0);
    for (size_t a = 0; a < p; ++a)
      for (size_t c = 0; c < p; ++c) {
        double s = 0;
        for (size_t d = 0; d < p; ++d) s += Di[a][d] * Am[d * p + c];
        T[a * p + c] = s;
      }
    for (size_t a = 0; a < p; ++a)
      for (size_t c = 0; c < p; ++c) {
        double s = 0;
        for (size_t d = 0; d < p; ++d) s += T[a * p + d] * Di[d][c];
        Ve[a * p + c] = s;
      }
    for (size_t i = 0; i < K; ++i)
      for (size_t j = 0; j < K; ++j)
        if (estIdx[i] >= 0 && estIdx[j] >= 0)
          Vm[i * K + j] = Ve[static_cast<size_t>(estIdx[i]) * p + static_cast<size_t>(estIdx[j])];
    for (size_t i = 0; i < K; ++i)
      for (size_t j = i + 1; j < K; ++j) Vm[i * K + j] = Vm[j * K + i];
  }

  // ---- ado the number of clusters ---------------------------------------
  double nClust = 0;
  std::map<std::string, std::vector<size_t>> byCluster;  // cluster value -> sample rows
  if (!clusterVar.empty()) {
    for (size_t t = 0; t < n; ++t) {
      std::string key;
      if (clIsStr) {
        key = "s" + clStr[rows[t]];
      } else {
        char buf[40];
        std::snprintf(buf, sizeof(buf), "%a", clNum[rows[t]]);
        key = buf;
      }
      byCluster[key].push_back(t);
    }
    nClust = static_cast<double>(byCluster.size());
  }

  // ---- ado R-squared and the objective function ------------------------
  double r2 = kNaN;
  {
    double mf = 0, my = 0;
    for (size_t t = 0; t < n; ++t) {
      mf += W[t] * xb[t];
      my += W[t] * Y[t];
    }
    mf /= N;
    my /= N;
    double sff = 0, syy = 0, sfy = 0;
    for (size_t t = 0; t < n; ++t) {
      sff += W[t] * (xb[t] - mf) * (xb[t] - mf);
      syy += W[t] * (Y[t] - my) * (Y[t] - my);
      sfy += W[t] * (xb[t] - mf) * (Y[t] - my);
    }
    if (sff > 1e-20 * (mf * mf * N) && syy > 0) {
      const double rho = sfy / std::sqrt(sff * syy);
      r2 = rho * rho;
    }
  }
  std::vector<double> check(n);
  double objFunc = 0;
  for (size_t t = 0; t < n; ++t) {
    check[t] = ez[t] * (tau - (ez[t] <= 0 ? 1.0 : 0.0));
    objFunc += W[t] * check[t];
  }
  objFunc /= N;

  // ---- ado the Machado-Santos Silva test (no cluster) ---------------------
  double mssChi2 = kNaN, mssDf = kNaN;
  if (!notest && clusterVar.empty()) {
    std::vector<std::vector<double>> Z;
    if (mssVars.empty()) {
      std::vector<double> f2(n);
      for (size_t t = 0; t < n; ++t) f2[t] = xb[t] * xb[t];
      Z.push_back(xb);
      Z.push_back(f2);
    } else {
      for (const auto& v : mssVars) {
        std::vector<double> zc(n);
        for (size_t t = 0; t < n; ++t) zc[t] = data[v][rows[t]];
        Z.push_back(zc);
      }
    }
    mssDf = static_cast<double>(Z.size());
    // R^2 of `reg check Z [fw]`: centred cross products, collinear columns dropped
    const size_t m = Z.size();
    double mc = 0;
    for (size_t t = 0; t < n; ++t) mc += W[t] * check[t];
    mc /= N;
    std::vector<double> mz(m, 0.0);
    for (size_t a = 0; a < m; ++a) {
      for (size_t t = 0; t < n; ++t) mz[a] += W[t] * Z[a][t];
      mz[a] /= N;
    }
    std::vector<std::vector<double>> S(m, std::vector<double>(m, 0.0));
    std::vector<double> sc(m, 0.0);
    double tss = 0;
    for (size_t t = 0; t < n; ++t) {
      const double dc = check[t] - mc;
      tss += W[t] * dc * dc;
      for (size_t a = 0; a < m; ++a) {
        const double da = Z[a][t] - mz[a];
        sc[a] += W[t] * da * dc;
        for (size_t c = 0; c < m; ++c) S[a][c] += W[t] * da * (Z[c][t] - mz[c]);
      }
    }
    const auto Si = e3::invsym(S);
    double ess = 0;
    for (size_t a = 0; a < m; ++a)
      for (size_t c = 0; c < m; ++c) ess += sc[a] * Si[a][c] * sc[c];
    const double r2m = tss > 0 ? ess / tss : 0.0;
    mssChi2 = N * r2m;
  }

  // ---- ado the Parente-Santos Silva test (cluster) ------------------------
  double pssT = kNaN;
  if (!notest && !clusterVar.empty() && nClust < N) {
    double sumNum = 0;
    double cnt = 0;
    for (const auto& [key, members] : byCluster) {
      const double ct = static_cast<double>(members.size());
      if (!(ct > 1)) continue;
      double s1 = 0, s2 = 0;
      for (size_t t : members) {
        const double ph = tau - (ez[t] < 0 ? 1.0 : 0.0);
        s1 += ph;
        s2 += ph * ph;
      }
      const double sphi = e3::toFloat(s1), sphi2 = e3::toFloat(s2);  // untyped egen: float
      const double numt =
          (sphi * sphi - sphi2) / std::sqrt(2 * (tau * tau) * ((1 - tau) * (1 - tau)) * ct * (ct - 1));
      sumNum += numt;
      cnt += 1;
    }
    if (cnt > 0) pssT = (sumNum / cnt) * std::sqrt(cnt);
  }

  // ---- ado the sort order the ado leaves --------------------------------------
  // Without a cluster the last sort is `sort _gv` (_gv = _n if touse): the sample
  // rows first in their order, the others after (I02 nid 3). With one the ado
  // restores the original order.
  if (clusterVar.empty() && n < Nall) {
    std::vector<double> key(Nall);
    double k1 = 0, k2 = static_cast<double>(n);
    std::vector<char> inS(Nall, 0);
    for (size_t r : rows) inS[r] = 1;
    for (size_t i = 0; i < Nall; ++i) key[i] = inS[i] ? ++k1 : ++k2;
    // The sort and the drop are called directly, not dispatched as command lines:
    // a nested line would make this fit lose its e(cmdline) and r(table) (bank
    // 191f5cef, 57f451a6).
    if (!e3::writeColumn(session, kOrder, key, &err)) return fail(err);
    if (auto e = e3::firstError(handlers::runSort({kOrder}, session))) return fail(*e);
    SessionState::TempDropScope td(session);
    if (auto e = e3::firstError(handlers::runDrop({kOrder}, session))) return fail(*e);
    for (size_t t = 0; t < n; ++t) rows[t] = t;
  }

  // ---- ado posting ----------------------------------------------------------
  LastModel lm;
  lm.cobraCmd = "qreg2";
  lm.stataCmd = "qreg2";
  lm.y = depvar;
  lm.depvar = depvar;
  lm.vcov = "";
  if (weighted) {
    lm.fitWeight = wvar;
    lm.fitWtype = "fw";
    lm.fitWexp = wexpText;
  }
  for (size_t i = 0; i + 1 < K; ++i) lm.x.push_back(names[i]);
  ojson block;
  block["type"] = "estimation";
  block["estimator"] = "qreg2";
  block["depvar"] = depvar;
  block["n_obs"] = N;
  block["coeftable"] = e3::coeftableFromPosting(names, bPost, toMat(Vm), dfR);
  // BUG-1999: qreg2.ado's `syntax` has no level() (refused above, as Stata does), and its
  // table is `ereturn display`'s, at c(level): `set level` sets the interval.
  est_detail::limitsAtLevelM4(block["coeftable"], static_cast<double>(session.level),
                              std::isfinite(dfR) && dfR > 0, dfR);
  if (std::isfinite(r2)) block["r2"] = r2;
  if (nonUnique)
    block["warnings"] = ojson::array(
        {"the quantile regression has more than one optimal solution; the coefficients are one of "
         "them and may differ from Stata's, and so may e(V), e(f_r), e(r2) and the tests built on "
         "the residuals"});
  // margins after qreg2 reads its dy/dx columns from here (runQreg2Margins)
  {
    ojson fv = ojson::array();
    for (const auto& c : cols) {
      const FvTerm& t = terms[c.term];
      if (t.atoms.size() != 1) {
        fv.push_back(ojson{{"name", c.name}, {"var", ""}, {"factor", false}});
        continue;
      }
      fv.push_back(ojson{{"name", c.name}, {"var", t.atoms[0].var}, {"factor", t.atoms[0].factor}});
    }
    block["qreg2_cols"] = fv;
  }
  postQregE(lm, block);
  e3::postBV(session, names, bPost, toMat(Vm));
  e3::setEScalarOnFit(session, "obj_func", objFunc);
  if (std::isfinite(r2)) e3::setEScalarOnFit(session, "r2", r2);
  e3::setEScalarOnFit(session, "zeros", zeros);
  if (std::isfinite(mssChi2)) {
    e3::setEScalarOnFit(session, "mss_chi2", mssChi2);
    e3::setEScalarOnFit(session, "mss_df", mssDf);
    e3::setEScalarOnFit(session, "mss_p", chi2tailQ(mssDf, mssChi2));
  }
  if (std::isfinite(pssT)) {
    e3::setEScalarOnFit(session, "pss_t", pssT);
    e3::setEScalarOnFit(session, "pss_p", 2 * cecon::stata_normal(-std::fabs(pssT)));
  }

  // ---- the display ------------------------------------------------------------
  {
    std::string text;
    char buf[256];
    if (tau == 0.5) {
      text = "Median regression\n";
    } else {
      std::snprintf(buf, sizeof(buf), "%g Quantile regression\n", tau);
      text = buf;
    }
    std::snprintf(buf, sizeof(buf), "R-squared = %.8g\nNumber of obs = %.0f\nObjective function = %.8g\n",
                  r2, N, objFunc);
    text += buf;
    if (!clusterVar.empty()) {
      std::snprintf(buf, sizeof(buf), "Standard errors adjusted for %.0f clusters in %s", nClust,
                    clusterVar.c_str());
      text += buf;
    } else if (p == 1) {
      text += "                     Standard errors valid with i.i.d. errors";
    } else {
      text += "                     Heteroskedasticity robust standard errors";
    }
    blocks.push_back(e3::displayText(text));
  }
  blocks.push_back(block);
  if (std::isfinite(mssChi2)) {
    char buf[512];
    const std::string vars =
        mssVars.empty() ? "Fitted values of " + depvar + " and its squares" : mssText;
    std::snprintf(buf, sizeof(buf),
                  "Machado-Santos Silva test for heteroskedasticity\n         Ho: Constant variance\n"
                  "         Variables: %s\n\n         chi2(%.0f)      =  %6.3f\n         Prob > chi2  =  %6.3f",
                  vars.c_str(), mssDf, mssChi2, chi2tailQ(mssDf, mssChi2));
    blocks.push_back(e3::displayText(buf));
  }
  if (std::isfinite(pssT)) {
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "Parente-Santos Silva test for intra-cluster correlation\n"
                  "         Ho: No intra-cluster correlation\n\n            T   =  %6.3f\n"
                  "         P>|T|  =  %6.3f",
                  pssT, 2 * cecon::stata_normal(-std::fabs(pssT)));
    blocks.push_back(e3::displayText(buf));
  }
  return blocks;
}

namespace {

// The bandwidth rules of qreg's vce() ([R] qreg, Methods and formulas), with
// u = invnormal(tau), phi the normal density and z = invnormal(1 - alpha/2):
//   hsheather   n^(-1/3) z^(2/3) [1.5 phi(u)^2 / (2u^2 + 1)]^(1/3)
//   bofinger    n^(-1/5) [4.5 phi(u)^4 / (2u^2 + 1)^2]^(1/5)
//   chamberlain z sqrt(tau (1 - tau) / n)
double qregBandwidth(double n, double tau, const std::string& rule, double alpha) {
  const double u = cecon::stata_invnormal(tau);
  if (rule == "bofinger")
    return std::pow(n, -0.2) * std::pow(4.5 * std::pow(normalden(u), 4) / std::pow(2 * u * u + 1, 2), 0.2);
  const double z = cecon::stata_invnormal(1.0 - alpha / 2.0);
  if (rule == "chamberlain") return z * std::sqrt(tau * (1.0 - tau) / n);
  return std::pow(n, -1.0 / 3.0) * std::pow(z, 2.0 / 3.0) *
         std::pow(1.5 * std::pow(normalden(u), 2) / (2 * u * u + 1), 1.0 / 3.0);
}

// The density kernels of qreg's vce(, kernel()) at u = residual / kernel bandwidth,
// in the forms [R] qreg defines them (epanechnikov's support is |u| < sqrt 5).
double qregKernel(const std::string& kernel, double u) {
  const double a = std::fabs(u);
  if (kernel == "biweight") return a < 1 ? (15.0 / 16.0) * (1 - u * u) * (1 - u * u) : 0.0;
  if (kernel == "cosine") return a < 0.5 ? 1 + std::cos(2 * M_PI * u) : 0.0;
  if (kernel == "epanechnikov") return a < std::sqrt(5.0) ? 0.75 * (1 - 0.2 * u * u) / std::sqrt(5.0) : 0.0;
  if (kernel == "epan2") return a < 1 ? 0.75 * (1 - u * u) : 0.0;
  if (kernel == "gaussian") return normalden(u);
  if (kernel == "parzen") {
    if (a <= 0.5) return 4.0 / 3.0 - 8 * u * u + 8 * a * a * a;
    return a <= 1 ? (8.0 / 3.0) * (1 - a) * (1 - a) * (1 - a) : 0.0;
  }
  if (kernel == "rectangle") return a < 1 ? 0.5 : 0.0;
  return a < 1 ? 1 - a : 0.0;  // triangle
}

// Weighted mean and summarize's standard deviation (divisor sum(w) - 1).
void qregMeanSd(const std::vector<double>& x, const std::vector<double>& w, double& mean, double& sd) {
  double W = 0, S = 0;
  for (size_t i = 0; i < x.size(); ++i) {
    W += w[i];
    S += w[i] * x[i];
  }
  mean = S / W;
  double ss = 0;
  for (size_t i = 0; i < x.size(); ++i) ss += w[i] * (x[i] - mean) * (x[i] - mean);
  sd = std::sqrt(ss / (W - 1.0));
}

// A weighted percentile by summarize's / _pctile's definition (pctileW) of the
// values with a positive weight.
double qregPctile(const std::vector<double>& x, const std::vector<double>& w, double pct) {
  std::vector<std::pair<double, double>> vw;
  for (size_t i = 0; i < x.size(); ++i)
    if (w[i] > 0) vw.emplace_back(x[i], w[i]);
  std::stable_sort(vw.begin(), vw.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  return pctileW(vw, pct);
}

// vce() of qreg: `[iid | robust] [, fitted | residual | kernel[(name)]]
// [hsheather | bofinger | chamberlain]`, checked in the order and with the messages
// of qreg's parser (abbreviations as [R] qreg underlines them).
struct QregVceSpec {
  std::string type;                 // "", "iid" or "robust"
  std::string method = "fitted";    // fitted, residual or kernel
  std::string bwidth = "hsheather";
  std::string kernel;               // with method kernel
  bool excluster = false;           // the undocumented experimental cluster form
};

bool abbrevOf(const std::string& word, const char* full, size_t minLen) {
  const std::string f(full);
  return word.size() >= minLen && word.size() <= f.size() && f.compare(0, word.size(), word) == 0;
}

std::optional<ojson> parseQregVce(const std::string& text, QregVceSpec& spec) {
  const size_t comma = text.find(',');
  const std::vector<std::string> head = splitWsQ(lowerQ(text.substr(0, comma)));
  std::string tail = comma == std::string::npos ? std::string() : text.substr(comma + 1);
  auto invalid = [](const std::string& why) { return rcError("invalid vce() specification; " + why, 198); };
  {
    std::vector<std::string> types, rest;
    for (const auto& w : head) {
      if (w == "iid") types.push_back("iid");
      else if (abbrevOf(w, "robust", 1)) types.push_back("robust");
      else if (abbrevOf(w, "excluster", 4)) spec.excluster = true;
      else rest.push_back(w);
    }
    if (spec.excluster) return std::nullopt;
    if (!rest.empty()) {
      std::string t = types.empty() ? std::string() : types.front();
      for (const auto& r : rest) t += " " + r;
      return rcError("option vce(" + strutil::trim(t) + ") is not allowed", 198);
    }
    if (types.size() > 1) return invalid("only one of iid or robust is allowed");
    if (!types.empty()) spec.type = types.front();
  }
  // the suboptions: words, one of them possibly `kernel(...)`
  std::vector<std::string> words;
  std::string kernelArg;
  bool kernelParen = false;
  {
    std::string cur;
    for (size_t i = 0; i < tail.size(); ++i) {
      const char c = tail[i];
      if (c == '(') {
        const size_t close = tail.find(')', i);
        const std::string name = lowerQ(cur);
        if (close == std::string::npos || !abbrevOf(name, "kernel", 3))
          return invalid("suboption " + strutil::trim(tail) + " is not allowed");
        kernelParen = true;
        kernelArg = strutil::trim(tail.substr(i + 1, close - i - 1));
        cur.clear();
        i = close;
        continue;
      }
      if (std::isspace(static_cast<unsigned char>(c))) {
        if (!cur.empty()) words.push_back(lowerQ(cur));
        cur.clear();
      } else {
        cur += c;
      }
    }
    if (!cur.empty()) words.push_back(lowerQ(cur));
  }
  // An empty `kernel()` is a string option left unset in qreg.ado's VCEParse: it
  // counts as not given (the default fitted method), not as kernel(epanechnikov).
  if (kernelParen && kernelArg.empty()) kernelParen = false;
  int fitted = 0, residual = 0;
  std::vector<std::string> rest;
  for (const auto& w : words) {
    if (abbrevOf(w, "fitted", 3)) ++fitted;
    else if (abbrevOf(w, "residual", 3) || w == "residuals") ++residual;
    else rest.push_back(w);
  }
  if ((fitted > 0) + (residual > 0) + (kernelParen ? 1 : 0) > 1)
    return invalid("only one of fitted, residual, or kernel() is allowed");
  bool bareKernel = false;
  if (fitted == 0 && residual == 0 && !kernelParen) {
    std::vector<std::string> keep;
    for (const auto& w : rest) {
      if (abbrevOf(w, "kernel", 1)) bareKernel = true;
      else keep.push_back(w);
    }
    rest = keep;
  }
  if (kernelParen || bareKernel) {
    std::vector<std::string> names;
    for (const auto& k : splitWsQ(lowerQ(kernelArg))) {
      if (k == "epan2") names.push_back("epan2");
      else if (abbrevOf(k, "epanechnikov", 2)) names.push_back("epanechnikov");
      else if (abbrevOf(k, "biweight", 2)) names.push_back("biweight");
      else if (abbrevOf(k, "cosine", 3)) names.push_back("cosine");
      else if (abbrevOf(k, "gaussian", 3)) names.push_back("gaussian");
      else if (abbrevOf(k, "parzen", 3)) names.push_back("parzen");
      else if (abbrevOf(k, "rectangle", 3)) names.push_back("rectangle");
      else if (abbrevOf(k, "triangle", 3)) names.push_back("triangle");
      else return invalid("suboption kernel(" + kernelArg + ") is not allowed");
    }
    if (names.size() > 1)
      return rcError("invalid vce(,kernel()) specification; only one of epanechnikov, epan2, "
                     "biweight, cosine, gaussian, parzen, rectangle, or triangle is allowed",
                     198);
    spec.method = "kernel";
    spec.kernel = names.empty() ? "epanechnikov" : names.front();
  } else if (residual > 0) {
    spec.method = "residual";
  }
  std::vector<std::string> bw;
  for (const auto& w : rest) {
    if (abbrevOf(w, "bofinger", 2)) bw.push_back("bofinger");
    else if (abbrevOf(w, "hsheather", 2)) bw.push_back("hsheather");
    else if (abbrevOf(w, "chamberlain", 2)) bw.push_back("chamberlain");
    else {
      std::string all;
      for (const auto& r : rest) all += (all.empty() ? "" : " ") + r;
      return invalid("suboption " + all + " is not allowed");
    }
  }
  if (bw.size() > 1) return invalid("only one of bofinger, hsheather, or chamberlain is allowed");
  if (!bw.empty()) spec.bwidth = bw.front();
  return std::nullopt;
}

}  // namespace

// Stata 19's `qreg` (the version-13-and-later path), fitted natively: the LP
// vertex Stata's qreg ends on (qregStartOrder, solveQuantileLp's tie rules) and
// every VCE [R] qreg documents (Methods and formulas), as qreg computes them:
//   J = sum w2 x x' (w2 = 1, the fweight, or the iweight squared; a pweight is
//   an iweight here and implies vce(robust)); N = the row count, or sum w for
//   fweights; h = the bandwidth of the chosen rule at N (qregBandwidth).
//   fitted:   the fits at tau -/+ h (the same start order); iid s = (mean xb_u -
//             mean xb_l)/(2h) weighted; robust f_i = 2h/(xb_u - xb_l) (0 when the
//             difference is at most sqrt(epsdouble)) and H = invsym(sum w f x x').
//             tau -/+ h must lie strictly inside (0,1), else r(498).
//   residual: (iid only, r(184) with robust) the residuals off the basis rows (an
//             fweighted basis row counts w - 1 times); h at their count N_r;
//             s = (F_u - F_l)/(2h) from their weighted percentiles at 100(tau -/+ h)
//             (tau -/+ h may touch 0 and 1); s below epsdouble is r(498).
//   kernel:   k = min(sd, iqr/1.34) of the residuals (weighted; summarize's sd),
//             kband = k (invnormal(tau+h) - invnormal(tau-h)), r(498) when tau -/+ h
//             leave (0,1); iid s = kband / mean K(r/kband) (weighted); robust
//             H = invsym(sum w K(r/kband) x x' / kband).
//   V = tau(1-tau) s^2 invsym(J) (iid) or tau(1-tau) H J H (robust, e(sparsity)
//   missing); e(f_r) = 1/s; e(rank) the rank of V; e(df_r) = N - rank.
// Factor-variable designs carry their base/omitted columns (w2j_e3_qreg2.log A01,
// F00 107 columns, rank 105). e(q_v) with weights is the first sorted y whose
// cumulative weight reaches q*sum(w) (StataBE probe, w2p_estim_ev fixture).
// Returns null for options this path does not read (runQreg answers those).
ojson runQregNative(const eval::ParsedCommand& parsed, SessionState& session) {
  const bool weighted = parsed.weightType.has_value() && parsed.weightVar.has_value() &&
                        !parsed.weightVar->empty();
  if (!session.hasData()) return ojson();
  std::string wvar, wexpText, wtype;
  bool importanceWeights = false, pweights = false;
  if (weighted) {
    const std::string wt = lowerQ(*parsed.weightType);
    if (wt != "fw" && wt != "fweight" && wt != "iw" && wt != "iweight" && wt != "pw" &&
        wt != "pweight")
      return ojson();
    pweights = wt == "pw" || wt == "pweight";
    importanceWeights = pweights || wt == "iw" || wt == "iweight";
    wtype = pweights ? "pw" : importanceWeights ? "iw" : "fw";
    wvar = strutil::trim(*parsed.weightVar);
    wexpText = parsed.weightExp.value_or(wvar);
    std::vector<std::string> wvars;
    ojson weightErr;
    if (!e3::expandVars(wvar, session, &wvars, &weightErr)) return ojson::array({weightErr});
    if (wvars.size() != 1) return ojson::array({rcError("invalid weight expression", 198)});
    wvar = wvars.front();
    if (session.datastore()->dtype(wvar) != "f64")
      return ojson::array({rcError("type mismatch", 109)});
  }
  double q = 0.5;
  std::string qText = "0.5";
  double level = static_cast<double>(session.level);
  std::string wlsText;
  std::optional<std::string> vceText;
  bool sawLog = false, sawNolog = false;
  for (const auto& [k, v] : parsed.opts) {
    const std::string key = lowerQ(k);
    const std::string arg = strutil::trim(v.strValue);
    if (!key.empty() && std::string("quantile").compare(0, key.size(), key) == 0) {
      if (v.isBool) return ojson();
      char* end = nullptr;
      q = std::strtod(arg.c_str(), &end);
      if (arg.empty() || end == nullptr || *end != '\0') return ojson();
      qText = arg;
    } else if (key.size() >= 1 && std::string("level").compare(0, key.size(), key) == 0) {
      if (v.isBool) return ojson();
      char* end = nullptr;
      level = std::strtod(arg.c_str(), &end);
      if (arg.empty() || end == nullptr || *end != '\0' || !(level >= 10 && level <= 99.99))
        return ojson();
    } else if (key.size() >= 3 && std::string("wlsiter").compare(0, key.size(), key) == 0) {
      if (v.isBool) return ojson();
      wlsText = arg;
    } else if (key == "nolog" || key == "nolo") {
      sawNolog = true;
    } else if (key == "log") {
      sawLog = true;
    } else if (key == "vce") {
      vceText = v.isBool ? std::string() : arg;
    } else {
      return ojson();
    }
  }
  ojson blocks = ojson::array();
  auto fail = [&blocks](ojson e) {
    blocks.push_back(std::move(e));
    return blocks;
  };
  // The iteration log ([R] set iter, _parse_iterlog): `log` and `nolog` exclude
  // each other (r(198)); either one decides, and without them `set iterlog`
  // does (on by default). Only the log carries the "alternate solutions" note.
  if (sawLog && sawNolog) return fail(rcError("only one of options log or nolog is allowed", 198));
  bool iterationLog = true;
  if (sawLog || sawNolog) {
    iterationLog = sawLog;
  } else if (const std::string* il = session.eval.globals.find(std::string(kSetMarkerPrefix) + "iterlog")) {
    iterationLog = *il != "off";
  }
  const double tau = q >= 1 ? q / 100.0 : q;
  if (!(tau > 0 && tau < 1)) return fail(rcError("quantile(" + qText + ") is out of range", 198));
  int wlsIterations = 1;
  if (!wlsText.empty()) {
    char* end = nullptr;
    const long wl = std::strtol(wlsText.c_str(), &end, 10);
    if (end == nullptr || *end != '\0') return fail(rcError("option wlsiter() incorrectly specified", 198));
    if (wl < 1) return fail(rcError("wlsiter(" + wlsText + ") must be a positive integer", 198));
    wlsIterations = static_cast<int>(wl);
  }
  QregVceSpec vce;
  if (vceText.has_value()) {
    if (auto bad = parseQregVce(*vceText, vce)) return fail(*bad);
    if (vce.excluster) return ojson();  // not implemented: runQreg refuses it by name
  }
  if (vce.type == "robust" && vce.method == "residual")
    return fail(rcError("option vce(robust, residual) is invalid; residual may not be specified as a "
                        "suboption to vce(robust)",
                        184));
  if (vce.type == "iid" && pweights)
    return fail(rcError("option vce(iid) is not possible with pweighted data; pweights imply robust", 404));
  if (vce.type.empty()) {
    if (pweights && vce.method == "residual")
      return fail(rcError("option vce(,residual) is not possible with pweighted data", 404));
    vce.type = pweights ? "robust" : "iid";
  }
  const bool robust = vce.type == "robust";
  ojson err;
  std::string depvar;
  std::vector<FvTerm> terms;
  if (!qrParse(parsed, session, depvar, terms, err)) return fail(err);
  QrData d;
  if (!qrSample(parsed, session, depvar, terms, wvar, {}, {}, d, err, !importanceWeights)) return fail(err);
  const size_t p = d.p, K = d.K, n = d.n;
  const double sumW = d.N;
  const double N = importanceWeights ? static_cast<double>(n) : sumW;
  const std::vector<size_t> startOrder = qregStartOrder(d.X, n, p, d.Y, d.W, tau, wlsIterations);
  const double alpha = 1.0 - level / 100.0;
  // The fitted density method needs the fits at tau -/+ h too. All three LPs start
  // from the same row order and share nothing else, so the two side fits run on
  // their own threads while this one solves tau, within the process's core budget
  // (CECON_NUM_THREADS: the Settings panel's compute cores, a `parallel` worker's
  // share). A side fit the budget leaves no core for runs on this thread when its
  // result is read. Each is the same computation either way, so the vertices do
  // not depend on the threading.
  const OrderedRows rows = orderRows(d.X, n, p, d.Y, d.W, startOrder);
  double hFitted = kNaN;
  std::future<LpResult> sideL, sideU;
  if (vce.method == "fitted") {
    hFitted = qregBandwidth(N, tau, vce.bwidth, alpha);
    if (tau - hFitted > 0 && tau + hFitted < 1) {
      const int cores = computeCoreBudget();
      const int extra = cores == 0 ? 2 : cores - 1;  // threads besides this one
      auto side = [&rows, n, p](double t) { return solveQuantileLpOrdered(rows, n, p, t); };
      sideL = std::async(extra >= 1 ? std::launch::async : std::launch::deferred, side, tau - hFitted);
      sideU = std::async(extra >= 2 ? std::launch::async : std::launch::deferred, side, tau + hFitted);
    }
  }
  const LpResult lp = solveQuantileLpOrdered(rows, n, p, tau);
  if (!lp.ok)
    return fail(rcError("qreg: the quantile regression did not reach its optimum (" + lp.why +
                            "); nothing was estimated",
                        430, "engine_error"));
  // A non-unique optimum is posted from the vertex qreg's own simplex ends on
  // (start order and tie rules as Stata's: bank 16d5ee8b, 01b614cc, f862c65a).
  // Stata says "note: alternate solutions exist." inside its iteration log, once for
  // each pivot whose line search stops on a flat stretch, and not at all under
  // nolog (bank 16d5ee8b, f862c65a); whether the final vertex is flat does not
  // matter. PIET draws no iteration log, so the block carries the note once when
  // the fit at tau had such a pivot (the fits at tau -/+ h run quietly in Stata).
  // Where Stata's rounding runs past a flat stretch that PIET stops at (6eaac02b,
  // 02464d3e) PIET shows the note and Stata does not. The renderer adds "note: ".
  const bool flatNote = iterationLog && lp.flatSteps > 0;
  std::vector<double> resid(n), xbMain(n);
  for (size_t t = 0; t < n; ++t) {
    double s2 = 0;
    for (size_t a = 0; a < p; ++a) s2 += d.X[t * p + a] * lp.b[a];
    xbMain[t] = s2;
    resid[t] = d.Y[t] - s2;
  }
  // J = sum w2 x x'
  using Matrix = std::vector<std::vector<double>>;
  auto accum = [&](const std::vector<double>& wt) {
    Matrix A(p, std::vector<double>(p, 0.0));
    for (size_t t = 0; t < n; ++t) {
      if (wt[t] == 0.0) continue;
      for (size_t a = 0; a < p; ++a) {
        const double xa = d.X[t * p + a];
        if (xa == 0.0) continue;
        for (size_t c = 0; c < p; ++c) A[a][c] += wt[t] * xa * d.X[t * p + c];
      }
    }
    return A;
  };
  std::vector<double> w2(n);
  for (size_t t = 0; t < n; ++t) w2[t] = importanceWeights ? d.W[t] * d.W[t] : d.W[t];
  const Matrix J = accum(w2);
  const char* const kFailBandwidth = "VCE computation failed; try a different bandwidth or bsqreg";
  double s = kNaN, h = kNaN, kband = kNaN;
  Matrix H;  // robust: the inverse density-weighted Gram
  if (vce.method == "fitted") {
    h = hFitted;
    if (!sideL.valid()) return fail(rcError(kFailBandwidth, 498));
    const LpResult lpL = sideL.get();
    const LpResult lpU = sideU.get();
    if (!lpL.ok || !lpU.ok)
      return fail(rcError("VCE computation failed; try increasing the maximum number of iterations or "
                          "try bsqreg",
                          498));
    std::vector<double> xbL(n), xbU(n);
    for (size_t t = 0; t < n; ++t) {
      double sl = 0, su = 0;
      for (size_t a = 0; a < p; ++a) {
        sl += d.X[t * p + a] * lpL.b[a];
        su += d.X[t * p + a] * lpU.b[a];
      }
      xbL[t] = sl;
      xbU[t] = su;
    }
    if (robust) {
      std::vector<double> wf(n);
      const double floorDiff = std::sqrt(std::numeric_limits<double>::epsilon());
      for (size_t t = 0; t < n; ++t) {
        const double diff = xbU[t] - xbL[t];
        wf[t] = d.W[t] * (diff > floorDiff ? 2 * h / diff : 0.0);
      }
      H = e3::invsym(accum(wf));
    } else {
      double FL = 0, FU = 0;
      for (size_t t = 0; t < n; ++t) {
        FL += d.W[t] * xbL[t];
        FU += d.W[t] * xbU[t];
      }
      s = (FU / sumW - FL / sumW) / (2 * h);
    }
  } else if (vce.method == "residual") {
    std::vector<double> wr(d.W);
    std::vector<char> basisRow(n, 0);
    for (size_t bRow : lp.basis) basisRow[bRow] = 1;
    double Nr = 0;
    for (size_t t = 0; t < n; ++t) {
      if (basisRow[t]) wr[t] = importanceWeights || !weighted ? 0.0 : wr[t] - 1.0;
      if (wr[t] > 0) Nr += importanceWeights ? 1.0 : wr[t];
    }
    if (!(Nr > 0))
      return fail(rcError("no observations remain after dropping residuals associated with the linear "
                          "programming basis",
                          2000));
    h = qregBandwidth(Nr, tau, vce.bwidth, alpha);
    const double tauL = tau - h, tauU = tau + h;
    if (tauL < 0 || tauU > 1) return fail(rcError(kFailBandwidth, 498));
    const double FL = qregPctile(resid, wr, 100 * tauL), FU = qregPctile(resid, wr, 100 * tauU);
    s = (FU - FL) / (2 * h);
    if (!(s >= std::numeric_limits<double>::epsilon())) {
      char num[64];
      std::snprintf(num, sizeof(num), "%10.0g", s);
      return fail(rcError(std::string("sparsity estimate of ") + num +
                              " is too small; computation of coefficient standard errors cannot be "
                              "completed",
                          498));
    }
  } else {  // kernel
    const double irq = qregPctile(resid, d.W, 75) - qregPctile(resid, d.W, 25);
    double mean = 0, sd = 0;
    qregMeanSd(resid, d.W, mean, sd);
    h = qregBandwidth(N, tau, vce.bwidth, alpha);
    const double sr = irq / 1.34, k = sd < sr ? sd : sr;
    if (tau - h <= 0 || tau + h >= 1) return fail(rcError(kFailBandwidth, 498));
    kband = k * (cecon::stata_invnormal(tau + h) - cecon::stata_invnormal(tau - h));
    std::vector<double> kv(n);
    for (size_t t = 0; t < n; ++t) kv[t] = qregKernel(vce.kernel, resid[t] / kband);
    if (robust) {
      std::vector<double> wk(n);
      for (size_t t = 0; t < n; ++t) wk[t] = d.W[t] * kv[t] / kband;
      H = e3::invsym(accum(wk));
    } else {
      double S = 0, Wt = 0;
      for (size_t t = 0; t < n; ++t) {
        S += d.W[t] * kv[t];
        Wt += d.W[t];
      }
      s = kband / (S / Wt);
    }
  }
  Matrix Vest(p, std::vector<double>(p, 0.0));
  if (robust) {
    Matrix JH(p, std::vector<double>(p, 0.0));
    for (size_t a = 0; a < p; ++a)
      for (size_t c = 0; c < p; ++c)
        for (size_t e = 0; e < p; ++e) JH[a][c] += J[a][e] * H[e][c];
    for (size_t a = 0; a < p; ++a)
      for (size_t c = 0; c < p; ++c) {
        double v = 0;
        for (size_t e = 0; e < p; ++e) v += H[a][e] * JH[e][c];
        Vest[a][c] = tau * (1 - tau) * v;
      }
  } else {
    const auto Ji = e3::invsym(J);
    const double f = tau * (1 - tau) * s * s;
    for (size_t a = 0; a < p; ++a)
      for (size_t c = 0; c < p; ++c) Vest[a][c] = f * Ji[a][c];
  }
  std::vector<double> V(K * K, 0.0);
  for (size_t i = 0; i < K; ++i)
    for (size_t j = 0; j < K; ++j)
      if (d.estIdx[i] >= 0 && d.estIdx[j] >= 0)
        V[i * K + j] = Vest[static_cast<size_t>(d.estIdx[i])][static_cast<size_t>(d.estIdx[j])];
  for (size_t i = 0; i < K; ++i)
    for (size_t j = i + 1; j < K; ++j) V[i * K + j] = V[j * K + i];
  const double rank = static_cast<double>(glmVceRank(V, K));
  const double dfR = N - rank, dfM = static_cast<double>(p) - 1.0;
  std::vector<double> bPost(K, 0.0);
  for (size_t i = 0; i < K; ++i)
    if (d.estIdx[i] >= 0) bPost[i] = lp.b[static_cast<size_t>(d.estIdx[i])];
  double sumAdev = 0, sumRdev = 0, qv = kNaN;
  {
    double ymax = 0;
    for (double v : d.Y) ymax = std::max(ymax, std::fabs(v));
    for (size_t t = 0; t < n; ++t) {
      double s2 = 0;
      for (size_t a = 0; a < p; ++a) s2 += d.X[t * p + a] * lp.b[a];
      const double e = d.Y[t] - s2;
      if (std::fabs(e) <= 1e-11 * (1.0 + ymax)) continue;
      sumAdev += d.W[t] * (e >= 0 ? tau * e : (tau - 1) * e);
    }
    // _qreg's raw quantile without weights is the order statistic floor(q (n+1))
    // (measured: impl/qreg2/stata p01, 56 constant-only fits; w2j Q04 / M06
    // e(sum_rdev) at q .25 / .37 sit there, not at the LP minimizer).
    // Weighted: the first sorted y whose cumulative weight reaches tau*sum(w)
    // (StataBE fw/iw probe above, 12 of 12 q_v; at q .37 the unweighted
    // floor(q(sum(w)+1)) rule picks the row before).
    if (weighted) {
      std::vector<std::pair<double, double>> yw;
      for (size_t i = 0; i < n; ++i) yw.emplace_back(d.Y[i], d.W[i]);
      std::stable_sort(yw.begin(), yw.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
      const double target = tau * sumW;
      double cumul = 0;
      qv = yw.back().first;
      for (const auto& v : yw) {
        cumul += v.second;
        if (cumul >= target) {
          qv = v.first;
          break;
        }
      }
    } else {
      std::vector<double> ys(d.Y.begin(), d.Y.end());
      std::sort(ys.begin(), ys.end());
      double pos = std::floor(tau * (static_cast<double>(n) + 1.0));
      pos = std::min(std::max(pos, 1.0), static_cast<double>(n));
      qv = ys[static_cast<size_t>(pos) - 1];
    }
    for (size_t t = 0; t < n; ++t) {
      const double dd = d.Y[t] - qv;
      sumRdev += d.W[t] * (dd >= 0 ? tau * dd : (tau - 1) * dd);
    }
  }
  // the coefficient table at `level`, t(df_r)
  ojson ct = ojson::array();
  const double crit = cecon::t_critical(level == 95.0 ? 0.05 : alpha, dfR);
  for (size_t i = 0; i < K; ++i) {
    ojson r;
    r["name"] = d.names[i];
    r["b"] = bPost[i];
    const double v = V[i * K + i];
    const double se = v > 0 ? std::sqrt(v) : 0.0;
    r["se"] = se;
    if (se > 0) {
      const double t = bPost[i] / se;
      r["t"] = t;
      r["p"] = cecon::t_twosided_pvalue(t, dfR);
      r["ci_lo"] = bPost[i] - crit * se;
      r["ci_hi"] = bPost[i] + crit * se;
    } else {
      r["t"] = nullptr;
      r["p"] = nullptr;
      r["ci_lo"] = nullptr;
      r["ci_hi"] = nullptr;
    }
    ct.push_back(r);
  }
  ojson block;
  block["type"] = "estimation";
  block["estimator"] = "qreg";
  block["depvar"] = depvar;
  block["n_obs"] = N;
  block["coeftable"] = ct;
  block["tau"] = tau;
  block["sparsity"] = s;
  block["bwidth"] = h;
  block["sum_adev"] = sumAdev;
  block["df_m"] = dfM;
  block["df_r"] = dfR;
  block["k_vars"] = rank;
  if (robust) block["vcov_type"] = "robust";  // the renderer's lower-case "std. err."
  if (flatNote) block["warnings"] = ojson::array({"alternate solutions exist."});
  // margins after qreg reads its dy/dx columns from the posted copy, as after qreg2
  // (runQreg2Margins); the block drawn keeps its keys (freeze qreg.json).
  ojson posted = block;
  {
    ojson fv = ojson::array();
    for (const auto& c : d.cols) {
      const FvTerm& t = terms[c.term];
      if (t.atoms.size() != 1) {
        fv.push_back(ojson{{"name", c.name}, {"var", ""}, {"factor", false}});
        continue;
      }
      fv.push_back(ojson{{"name", c.name}, {"var", t.atoms[0].var}, {"factor", t.atoms[0].factor}});
    }
    posted["qreg2_cols"] = fv;
  }
  LastModel lm;
  lm.cobraCmd = "qreg";
  lm.stataCmd = "qreg";
  lm.y = depvar;
  lm.depvar = depvar;
  lm.x.assign(parsed.varlist.begin() + 1, parsed.varlist.end());
  // setLastModel publishes "hc1" as e(vce) robust / e(vcetype) Robust
  lm.vcov = robust ? "hc1" : "iid";
  lm.fitWeight = wvar;
  lm.fitWtype = wtype;
  lm.fitWexp = wexpText;
  if (parsed.ifExpr.has_value()) lm.fitKeepif = *parsed.ifExpr;
  lm.result = posted;
  {
    std::vector<char> mask(static_cast<size_t>(session.datastore()->nRows()), 0);
    for (size_t r : d.rows) mask[r] = 1;
    (void)e3::installEsampleMask(session, lm, mask);
  }
  session.setLastModel(lm);
  session.lastEstBlock = posted;
  std::vector<std::vector<double>> Vm(K, std::vector<double>(K));
  for (size_t i = 0; i < K; ++i)
    for (size_t j = 0; j < K; ++j) Vm[i][j] = V[i * K + j];
  e3::postBV(session, d.names, bPost, Vm);
  e3::setEScalarOnFit(session, "N", N);
  e3::setEScalarOnFit(session, "df_r", dfR);
  e3::setEScalarOnFit(session, "df_m", dfM);
  e3::setEScalarOnFit(session, "rank", rank);
  // 1/s, missing where s is (vce(robust)) or zero, as Stata's 1/0
  e3::setEScalarOnFit(session, "f_r", std::isfinite(s) && s != 0.0 ? 1.0 / s : kNaN);
  e3::setEScalarOnFit(session, "sparsity", s);
  e3::setEScalarOnFit(session, "bwidth", h);
  if (vce.method == "kernel") e3::setEScalarOnFit(session, "kbwidth", kband);
  e3::setEScalarOnFit(session, "sum_w", sumW);
  e3::setEScalarOnFit(session, "q_v", qv);
  e3::setEScalarOnFit(session, "q", tau);
  e3::setEScalarOnFit(session, "sum_rdev", sumRdev);
  e3::setEScalarOnFit(session, "sum_adev", sumAdev);
  e3::setEScalarOnFit(session, "convcode", 0.0);
  e3::setEScalarOnFit(session, "r2_p", 1.0 - sumAdev / sumRdev);
  postQregTolerance(session);
  postQregBasis(session, lp, d);
  e3::setEStringOnFit(session, "bwmethod", vce.bwidth);
  e3::setEStringOnFit(session, "denmethod", vce.method);
  if (vce.method == "kernel") e3::setEStringOnFit(session, "kernel", vce.kernel);
  // Under `by KEYS:` each group runs as `qreg ... in FIRST/LAST`; that range is the
  // group's rows, not a qualifier the user typed, and e(cmdline) is the line as
  // typed (bank 0ba52338 `by foreign, sort: qreg price mpg weight`: e(cmdline)
  // "qreg price mpg weight").
  if (session.byGroupRange && parsed.inRange.has_value()) {
    std::string line = session.leafCmdExpanded;
    const std::string injected = " in " + *parsed.inRange;
    const size_t at = line.find(injected);
    if (at != std::string::npos) line.erase(at, injected.size());
    size_t k = line.find_first_not_of(" \t");
    k = k == std::string::npos ? k : line.find_first_of(" \t,", k);
    std::string rest = k == std::string::npos ? std::string() : line.substr(k);
    const size_t r0 = rest.find_first_not_of(" \t");
    rest = r0 == std::string::npos ? std::string() : rest.substr(r0);
    e3::setEStringOnFit(session, "cmdline", rest.empty() ? std::string("qreg") : "qreg " + rest);
  }
  e3::setEStringOnFit(session, "predict", "qreg_p");
  e3::setEStringOnFit(session, "properties", "b V");
  e3::setEStringOnFit(session, "marginsnotok", "stdp stddp residuals");
  {
    char buf[512];
    std::string head = tau == 0.5 ? std::string("Median regression")
                                   : [&] {
                                       char b2[64];
                                       std::snprintf(b2, sizeof(b2), "%g Quantile regression", tau);
                                       return std::string(b2);
                                     }();
    std::snprintf(buf, sizeof(buf),
                  "%-52sNumber of obs = %10.0f\n  Raw sum of deviations %9.6g (about %.8g)\n"
                  "  Min sum of deviations %9.6g%23sPseudo R2     = %10.4f",
                  head.c_str(), N, sumRdev, qv, sumAdev, "", 1.0 - sumAdev / sumRdev);
    blocks.push_back(e3::displayText(buf));
  }
  blocks.push_back(block);
  return blocks;
}

// `margins, dydx(varlist) [post]` after qreg2: qreg_p's default prediction is the
// linear index, so the average marginal effect of a main-effect term is its own
// coefficient (a factor level: its coefficient, the discrete change from the base,
// whose own column is 0) and the delta-method V is e(V)'s block. z statistics
// (margins posts no e(df_r)): w2j M01 `margins|qreg2|241|.|.|delta|Delta-method|||
// 0b.clinic 1.clinic 2.clinic|dy/dx|241|3|...|z|.|.|` (log:2915).
ojson runQreg2Margins(const eval::ParsedCommand& parsed, SessionState& session) {
  ojson blocks = ojson::array();
  auto fail = [&blocks](ojson e) {
    blocks.push_back(std::move(e));
    return blocks;
  };
  const auto& lmOpt = session.lastModel();
  if (!lmOpt.has_value() || !session.lastEstBlock.has_value() ||
      !session.lastEstBlock->contains("qreg2_cols"))
    return fail(rcError("last estimates not found", 301));
  const LastModel lm = *lmOpt;
  const ojson est = *session.lastEstBlock;
  std::string dydxRaw;
  bool post = false;
  for (const auto& [k, v] : parsed.opts) {
    if (k == "dydx" && !v.isBool) {
      dydxRaw = v.strValue;
    } else if (k == "post" && (!v.isBool || v.boolValue)) {
      post = true;
    } else if (k != "level") {  // margins' level(#), read below (BUG-1997)
      return fail(ojson(eval::refusedCommand("margins", "qreg2_margins_" + k)));
    }
  }
  const std::optional<double> level = est_detail::typedLevelOr(parsed.opts, static_cast<double>(session.level));
  if (!level.has_value()) return fail(rcError("level() must be between 10 and 99.99 inclusive", 198));
  if (!parsed.varlist.empty() || strutil::trim(dydxRaw).empty() || parsed.ifExpr.has_value() ||
      parsed.inRange.has_value() || (parsed.weightVar.has_value() && !parsed.weightVar->empty()))
    return fail(ojson(eval::refusedCommand("margins", "qreg2_margins_form")));
  const eval::EvalMatrix* eb = session.eval.findClassMatrix('e', "b");
  const eval::EvalMatrix* eV = session.eval.findClassMatrix('e', "V");
  if (eb == nullptr || eV == nullptr || eb->data.empty())
    return fail(rcError("last estimates not found", 301));
  const auto& cols = est["qreg2_cols"];
  std::vector<size_t> pick;
  std::vector<std::string> xvars;
  bool anyFactor = false;
  // dydx(*): every covariate of the model, in its order (bank b232ee61 `margins,
  // dydx(*)` after `qreg price mpg weight`: r(xvars) "mpg weight"). A model with an
  // interaction is refused below as for a named variable inside one.
  std::vector<std::string> dydxTokens = splitWsQ(dydxRaw);
  if (dydxTokens.size() == 1 && dydxTokens[0] == "*") {
    dydxTokens.clear();
    for (const auto& c : cols) {
      const std::string var = c.value("var", std::string());
      if (var.empty()) return fail(ojson(eval::refusedCommand("margins", "qreg2_margins_interaction")));
      if (std::find(dydxTokens.begin(), dydxTokens.end(), var) == dydxTokens.end()) dydxTokens.push_back(var);
    }
  }
  for (std::string tok : dydxTokens) {
    if (tok.rfind("i.", 0) == 0 || tok.rfind("c.", 0) == 0) tok = tok.substr(2);
    bool found = false;
    for (size_t c = 0; c < cols.size(); ++c) {
      const std::string var = cols[c].value("var", std::string());
      const std::string nm = cols[c].value("name", std::string());
      if (var.empty()) {
        // the variable inside an interaction: its dy/dx is not the coefficient
        if (nm.find("." + tok + "#") != std::string::npos || nm.find("#" + tok) != std::string::npos ||
            (nm.size() > tok.size() && nm.compare(nm.size() - tok.size() - 1, std::string::npos, "." + tok) == 0))
          return fail(ojson(eval::refusedCommand("margins", "qreg2_margins_interaction")));
        continue;
      }
      if (var != tok) continue;
      found = true;
      pick.push_back(c);
      xvars.push_back(nm);
      anyFactor = anyFactor || cols[c].value("factor", false);
    }
    if (!found) return fail(rcError("variable " + tok + " not found in list of covariates", 322));
  }
  const size_t M = pick.size();
  std::vector<std::string> names;
  std::vector<double> b(M);
  std::vector<std::vector<double>> V(M, std::vector<double>(M, 0.0));
  for (size_t a = 0; a < M; ++a) {
    names.push_back(eb->colnames[pick[a]]);
    b[a] = eb->data[0][pick[a]];
    for (size_t c = 0; c < M; ++c) V[a][c] = eV->data[pick[a]][pick[c]];
  }
  const double N = est.value("n_obs", 0.0);
  ojson ct = ojson::array(), tableRows = ojson::array();
  const double crit = cecon::stata_invnormal(0.975);
  for (size_t a = 0; a < M; ++a) {
    const double se = std::sqrt(std::max(0.0, V[a][a]));
    ojson row;
    row["name"] = names[a];
    row["b"] = b[a];
    if (se > 0) {
      const double zst = b[a] / se;
      row["se"] = se;
      row["t"] = zst;
      row["p"] = 2 * cecon::stata_normal(-std::fabs(zst));
      row["ci_lo"] = b[a] - crit * se;
      row["ci_hi"] = b[a] + crit * se;
      est_detail::rowLimitsAtLevelM4(row, *level, false, 0.0);  // BUG-1997: margins' level
    } else {
      row["se"] = nullptr;
      row["t"] = nullptr;
      row["p"] = nullptr;
      row["ci_lo"] = nullptr;
      row["ci_hi"] = nullptr;
    }
    tableRows.push_back(row);
    ojson shown = row;
    if (shown["se"].is_null()) shown["se"] = 0.0;
    ct.push_back(shown);
  }
  ojson block;
  block["type"] = "estimation";
  block["estimator"] = "margins";
  block["depvar"] = lm.depvar;
  block["n_obs"] = N;
  block["coeftable"] = ct;
  {
    std::string wrt;
    for (size_t a = 0; a < M; ++a)
      if (!tableRows[a]["se"].is_null()) wrt += (wrt.empty() ? "" : " ") + names[a];
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%.0f", N);
    blocks.push_back(e3::displayText("Average marginal effects" + std::string(42, ' ') +
                                     "Number of obs = " + buf +
                                     "\n\nExpression: Linear prediction, predict()\ndy/dx wrt:  " + wrt));
  }
  blocks.push_back(block);
  if (anyFactor)
    blocks.push_back(
        e3::displayText("Note: dy/dx for factor levels is the discrete change from the base level."));
  std::string xv;
  for (const auto& s : xvars) xv += (xv.empty() ? "" : " ") + s;
  if (post) {
    LastModel lm2;
    lm2.cobraCmd = "qreg2_margins";
    lm2.stataCmd = "margins";
    lm2.depvar = lm.depvar;
    lm2.dataPath = lm.dataPath;
    lm2.vcov = "delta";
    lm2.result = block;
    lm2.esample = lm.esample;
    lm2.esampleSerial = lm.esampleSerial;
    lm2.esampleInstallPath = lm.esampleInstallPath;
    session.setLastModel(lm2);
    session.lastEstBlock = block;
    session.estAddedClear();
    e3::postBV(session, names, b, V);
    e3::setEStringOnFit(session, "vcetype", "Delta-method");
    e3::setEStringOnFit(session, "est_cmd", lm.stataCmd.empty() ? std::string("qreg2") : lm.stataCmd);
    e3::setEStringOnFit(session, "derivatives", "dy/dx");
    e3::setEStringOnFit(session, "xvars", xv);
    e3::setEScalarOnFit(session, "N", N);
  }
  postGlmDydxRClass(session, block, names, b, V, tableRows, xv, false, *level);
  return blocks;
}

}  // namespace handlers
}  // namespace piet
